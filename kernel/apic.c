/*
 * apic.c - Local APIC and I/O APIC initialization and management
 *
 * LAPIC is memory-mapped at 0xFEE00000 (physical). We map it into
 * kernel virtual address space via page tables.
 * All register access is 32-bit, aligned. ICR is special: write
 * high 32 bits first, then low 32 bits (which triggers the IPI).
 */
#include "apic.h"
#include "include/log.h"
#include "include/portio.h"
#include "mem.h"
#include "pagetable.h"
#include <stdint.h>

/* ================================================================
 * Globals — LAPIC virtual base
 * ================================================================ */
static volatile uint32_t *lapic_vbase = NULL;
/* FIXED (v4.7.0): exported so the IRQ1 stub can send a LAPIC EOI when the
 * keyboard interrupt arrives through the IOAPIC (the PIC is masked then). */
volatile uint32_t *g_lapic_vbase = NULL;

void ioapic_route(int irq, int vector, int dest);

/* LAPIC ID of the CPU that ran lapic_init().  Read from the MMIO ID
 * register once, so code paths that must not touch MMIO early (an AP
 * still setting up its per-CPU state and page-table expectations) can
 * still know their hardware id. */
static int lapic_id_cached = -1;

int lapic_get_cached_id(void) {
    return lapic_id_cached;
}
static volatile uint32_t *ioapic_base_v = NULL;  /* FIXED (v4.3.9): RUN-06/RUN-07 — for ioapic_route */
static int ioapic_max_redir = -1;                /* highest valid redirection entry */
static int lapic_timer_divisor = 0;
static uint32_t lapic_timer_calib_count = 0;
static int bsp_lapic_id = -1;

/* ================================================================
 * LAPIC MMIO helpers
 * ================================================================ */

static inline uint32_t lapic_read(uint32_t offset) {
    return *(volatile uint32_t *)((uintptr_t)lapic_vbase + offset);
}

/* DBG-WATCHDOG (temporary): BSP progress step counter, read by timer IRQ */
volatile int g_apic_step = 0;
volatile uint64_t g_ap_stack_top = 0;
volatile uint64_t g_ap_entry_stored = 0;

static inline void lapic_write(uint32_t offset, uint32_t val) {
    *(volatile uint32_t *)((uintptr_t)lapic_vbase + offset) = val;
}

/* ================================================================
 * Wall-clock bounded waits
 *
 * FIXED (v4.11.0): P2-51 — the calibration wait and the INIT-SIPI delay
 * loops in lapic_start_ap() were bounded by fixed iteration counts
 * ("50000000" / "100000" loops).  That is CPU-speed dependent: on a slow CPU
 * or emulator the loop can run far longer than the intended delay, and on a
 * fast one the PIT-based delay could be skipped early.  All of those waits
 * are now bounded by the invariant TSC, using the same 4 GHz upper bound as
 * the NVMe/virtio drivers (a cycle budget of ms * 4e6 therefore corresponds
 * to at least ms/4 of real time on a 1 GHz TSC and exactly ms on a 4 GHz
 * one, so the bound can never be too short on real hardware).
 * ================================================================ */
#define APIC_TSC_CYCLES_PER_MS  4000000ULL
#define APIC_PIT_WAIT_TIMEOUT_MS 100U   /* safety cap for PIT-based waits */

static inline uint64_t apic_rdtsc(void) {
    uint32_t lo, hi;
    asm volatile ("rdtsc" : "=a"(lo), "=d"(hi) : : "memory");
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static int apic_deadline_expired(uint64_t start_tsc, uint32_t timeout_ms) {
    uint64_t budget = (uint64_t)timeout_ms * APIC_TSC_CYCLES_PER_MS;
    if (budget == 0U) budget = APIC_TSC_CYCLES_PER_MS;
    return (apic_rdtsc() - start_tsc) >= budget;
}

/* Busy-wait for a wall-clock duration (see the TSC reasoning above). */
static void apic_delay_us(uint64_t us) {
    uint64_t budget = us * APIC_TSC_CYCLES_PER_MS / 1000ULL;
    if (budget == 0U) budget = 1U;
    uint64_t start = apic_rdtsc();
    while ((apic_rdtsc() - start) < budget) {
        asm volatile ("pause" ::: "memory");
    }
}

/* ================================================================
 * lapic_init: Map LAPIC base, enable LAPIC, detect BSP
 * ================================================================ */

void lapic_init(void) {
    /* Map LAPIC MMIO region (one page = 4KB covers all LAPIC registers).
     * If already mapped, map_page handles the idempotent re-mapping safely. */
    uint64_t lapic_phys = LAPIC_BASE_PHYS;
    uint64_t lapic_virt = 0xFFFF8000FEE00000ULL; /* canonical kernel address */

    if (!lapic_vbase) {
        int ret = map_page(get_kernel_cr3(), lapic_virt, lapic_phys,
                           PTE_PRESENT | PTE_RW | PTE_NX);
        if (ret != 0) {
            log_printf(LOG_LEVEL_ERR, "apic: failed to map LAPIC at %p -> %p\n",
                       (void *)lapic_virt, (void *)lapic_phys);
            return;
        }
        lapic_vbase = (volatile uint32_t *)(uintptr_t)lapic_virt;
        g_lapic_vbase = lapic_vbase;
    }

    /* Read LAPIC ID */
    uint32_t id_reg = lapic_read(LAPIC_ID);
    if (bsp_lapic_id < 0) {
        bsp_lapic_id = (int)(id_reg >> 24);
    }
    int my_id = (int)(id_reg >> 24);
    lapic_id_cached = my_id;
    log_printf(LOG_LEVEL_INFO, "apic: LAPIC mapped at %p, CPU ID=%d, version=0x%x\n",
               (void *)lapic_vbase, my_id,
               lapic_read(LAPIC_VERSION) & 0xFF);
    /* Enable LAPIC via Spurious Interrupt Vector Register.
     * Spurious vector = 0xFF (must be 0x0F upper nibble).
     * Software enable bit = 0x100.
     * Focus processor checking disabled (bit 9 = 0). */
    uint32_t svr = lapic_read(LAPIC_SVR);
    svr |= LAPIC_SVR_ENABLE;
    svr = (svr & ~0xFFU) | 0xFF;  /* spurious vector = 0xFF */
    lapic_write(LAPIC_SVR, svr);

    /* Set Task Priority Register to 0 (accept all interrupts) */
    lapic_write(LAPIC_TPR, 0);

    log_printf(LOG_LEVEL_INFO, "apic: LAPIC enabled (SVR=0x%x)\n",
               lapic_read(LAPIC_SVR));
}

/* ================================================================
 * lapic_eoi: Send End-Of-Interrupt
 * ================================================================ */

void lapic_eoi(void) {
    if (lapic_vbase) {
        lapic_write(LAPIC_EOI, 0);
    }
}

/* ================================================================
 * lapic_read_id: Return this CPU's LAPIC ID
 * ================================================================ */

uint32_t lapic_read_id(void) {
    if (!lapic_vbase) return 0;
    return lapic_read(LAPIC_ID) >> 24;
}

/* ================================================================
 * lapic_is_bsp: Check if this CPU is the BSP
 * ================================================================ */

int lapic_is_bsp(void) {
    return (int)lapic_read_id() == bsp_lapic_id;
}

/* ================================================================
 * lapic_timer_calibrate: Measure the LAPIC timer rate
 *
 * Uses PIT channel 2 in mode 0 as a 10 ms time reference and counts how
 * many LAPIC timer ticks elapse in that interval.
 * ================================================================ */

/* PIT channel 2 gate/speaker control lives in port 0x61:
 *   bit 0 = GATE2, bit 1 = SPEAKER DATA (keep it 0), bit 5 = OUT2 (read). */
#define PIT_PORT_61     0x61
#define PIT61_GATE2     0x01
#define PIT61_SPEAKER   0x02
#define PIT61_OUT2      0x20

static void lapic_timer_calibrate(void) {
    if (!lapic_vbase) return;

    /* Set timer divide to 16 (divider value = 3) */
    lapic_write(LAPIC_TIMER_DIV, 3);
    lapic_timer_divisor = 16;

    /* Calibrate over APIC_TIMER_CALIB_MS using PIT channel 2 in mode 0.
     * PIT frequency = 1193182 Hz. */
    uint32_t pit_count = (uint32_t)((1193182ULL * APIC_TIMER_CALIB_MS) / 1000ULL);
    if (pit_count == 0 || pit_count > 0xFFFF) pit_count = 11932;

    uint8_t p61 = inb(PIT_PORT_61);

    /*
     * FIXED (v4.6.0): RPT-§11.3 — PIT channel 2 is gated by port 0x61
     * bit 0 and its output is visible in port 0x61 bit 5.  The old code
     * never opened the gate, so OUT2 never changed and the read-back
     * polling loop always timed out, leaving the LAPIC timer driven by a
     * hard-coded fallback constant.  Sequence: gate low, program count,
     * start LAPIC, then a gate rising edge starts the countdown; poll
     * OUT2 for terminal count and measure the LAPIC ticks counted.
     */
    outb(PIT_PORT_61, (uint8_t)(p61 & ~(PIT61_GATE2 | PIT61_SPEAKER)));

    outb(0x43, 0xB0);  /* channel 2, lobyte/hibyte, mode 0, binary */
    outb(0x42, (uint8_t)(pit_count & 0xFF));
    outb(0x42, (uint8_t)((pit_count >> 8) & 0xFF));

    /* Start the LAPIC timer at its maximum count. */
    lapic_write(LAPIC_TIMER_INIT, 0xFFFFFFFFU);

    /* Gate rising edge starts the PIT countdown. */
    outb(PIT_PORT_61, (uint8_t)((p61 & ~PIT61_SPEAKER) | PIT61_GATE2));

    /* Wait for OUT2 to go high (mode 0 terminal count).  FIXED (v4.11.0):
     * P2-51 — wall-clock bound instead of a fixed 50,000,000-iteration
     * count (10 ms elapse long before this on real hardware; the TSC cap
     * only protects against a missing/broken PIT). */
    int reached = 0;
    uint64_t out_start = apic_rdtsc();
    while (!apic_deadline_expired(out_start, APIC_PIT_WAIT_TIMEOUT_MS)) {
        if (inb(PIT_PORT_61) & PIT61_OUT2) { reached = 1; break; }
        asm volatile ("pause" ::: "memory");
    }

    uint32_t elapsed = 0xFFFFFFFFU - lapic_read(LAPIC_TIMER_CURRENT);

    /* Stop the timer so the calibration run does not fire an interrupt. */
    lapic_write(LAPIC_TIMER_INIT, 0);

    /* Restore the gate/speaker state we found. */
    outb(PIT_PORT_61, p61);

    /* Sanity: 10 ms must have counted a plausible, non-wrapped amount. */
    if (!reached || elapsed == 0 || elapsed > 0x7FFFFFFFU) {
        log_printf(LOG_LEVEL_WARN,
                   "apic: timer calibration failed (reached=%d, elapsed=%u)\n",
                   reached, elapsed);
        /* Conservative fallback: ~2.5M ticks per 10 ms. */
        lapic_timer_calib_count = 25000000U;
        return;
    }

    lapic_timer_calib_count = elapsed;

    log_printf(LOG_LEVEL_INFO, "apic: timer calibrated: %u ticks in %d ms "
               "(~%u ticks/ms)\n",
               elapsed, APIC_TIMER_CALIB_MS,
               elapsed / APIC_TIMER_CALIB_MS);
}

/* ================================================================
 * lapic_timer_init: Set up per-CPU timer interrupt
 *
 * @freq_hz: desired frequency in Hz (e.g., 100 for 100 Hz)
 * ================================================================ */

void lapic_timer_init(uint32_t freq_hz) {
    if (!lapic_vbase) return;

    if (lapic_timer_calib_count == 0) {
        lapic_timer_calibrate();
    }

    if (freq_hz == 0) freq_hz = 100;  /* default 100 Hz */

    /* Calculate initial count: ticks_per_ms * 1000 / freq_hz.
     * FIXED (v4.6.0): RPT-§11.3 — 64-bit intermediate math and clamping;
     * ticks_per_ms * 1000 overflowed uint32_t for fast timer inputs. */
    uint64_t ticks_per_ms = (uint64_t)lapic_timer_calib_count /
                            (uint64_t)APIC_TIMER_CALIB_MS;
    if (ticks_per_ms == 0) ticks_per_ms = 1;
    uint64_t init_count64 = ticks_per_ms * 1000ULL / (uint64_t)freq_hz;
    if (init_count64 == 0) init_count64 = 1;
    if (init_count64 > 0xFFFFFFFFULL) init_count64 = 0xFFFFFFFFULL;
    uint32_t init_count = (uint32_t)init_count64;

    /* Set timer divider (already set during calibration) */
    lapic_write(LAPIC_TIMER_DIV, 3);  /* divide by 16 */

    /* Set LVT Timer entry:
     * Vector = 32 (same as PIT IRQ0), periodic mode */
    uint32_t lvt = 32 | LAPIC_TIMER_PERIODIC;
    lapic_write(LAPIC_LVT_TIMER, lvt);

    /* Set initial count */
    lapic_write(LAPIC_TIMER_INIT, init_count);

    log_printf(LOG_LEVEL_INFO, "apic: LAPIC timer started at %u Hz "
               "(init_count=%u, divisor=%d)\n",
               freq_hz, init_count, lapic_timer_divisor);
}

/* ================================================================
 * lapic_send_ipi: Send an inter-processor interrupt
 *
 * @lapic_id: target CPU's LAPIC ID
 * @vector:   interrupt vector to deliver
 * ================================================================ */

void lapic_send_ipi(int lapic_id, int vector) {
    if (!lapic_vbase) return;

    /* Wait for previous IPI to complete */
    /* FIXED (v4.5.1): SMP-DELIVERY — bounded wait: a lost ICR delivery
     * must never wedge the BSP inside AP startup. */
    {
        int icr_timeout = 1000000;
        while ((lapic_read(LAPIC_ICR_LO) & (1 << 12)) && icr_timeout-- > 0) {
            asm volatile ("pause" ::: "memory");
        }
    }

    /*
     * NOTE: The ICR high/low write sequence is NOT atomic.  Between
     * setting ICR_HI and writing ICR_LO, the destination field could
     * theoretically be clobbered by another CPU writing to the same
     * local APIC.  This is acceptable on single-socket / single-APIC
     * systems where only one CPU's LAPIC is accessed at a time.
     * Multi-socket systems with x2APIC should use the 64-bit MSR write
     * (wrmsr 0x830) which is atomic.
     */
    /* Set destination in ICR high */
    lapic_write(LAPIC_ICR_HI, (uint32_t)lapic_id << 24);
    /* FIXED (v4.3.0): NEW-29 ICR-ATOMIC — ensure ICR high write is
     * globally visible before ICR low write triggers the IPI. */
    __asm__ volatile("sfence" ::: "memory");

    /* Write ICR low: fixed delivery, physical destination, edge,
     * assert, no shorthand, vector */
    uint32_t icr_lo = (uint32_t)(vector & 0xFF)
                    | ICR_DSH_DEST
                    | LAPIC_DM_FIXED;
    lapic_write(LAPIC_ICR_LO, icr_lo);
}

/* ================================================================
 * lapic_start_ap: Send INIT-SIPI-SIPI sequence to start an AP
 *
 * @lapic_id:   target AP's LAPIC ID
 * @entry_addr: physical address of trampoline code (must be 4KB-aligned)
 *              -> value is the page number (entry_addr >> 12)
 * ================================================================ */

void lapic_start_ap(int lapic_id, uint32_t entry_addr) {
    if (!lapic_vbase) return;

    uint32_t vector = entry_addr >> 12;  /* SIPI vector = physical address / 4096 */

    log_printf(LOG_LEVEL_INFO, "apic: starting AP id=%d, trampoline@0x%x "
               "(vector=0x%x)\n", lapic_id, entry_addr, vector);
    g_apic_step = 1;
    log_printf(LOG_LEVEL_INFO, "apic: step1 INIT assert (0xC500)\n");

    /* Step 1: Send INIT IPI (INIT level-assert: DM=0x500 | trigger=level |
     * assert=1 -> 0xC500; the old 0x0C00 bits never assert the INIT level,
     * so the AP never left SeaBIOS's protected-mode wait and never saw the
     * SIPIs). */
    lapic_write(LAPIC_ICR_HI, (uint32_t)lapic_id << 24);
    lapic_write(LAPIC_ICR_LO, (uint32_t)(LAPIC_DM_INIT | 0x4000 | 0x8000));

    /* Wait for delivery */
    /* FIXED (v4.5.1): SMP-DELIVERY — bounded wait: a lost ICR delivery
     * must never wedge the BSP inside AP startup. */
    {
        int icr_timeout = 1000000;
        while ((lapic_read(LAPIC_ICR_LO) & (1 << 12)) && icr_timeout-- > 0) {
            asm volatile ("pause" ::: "memory");
        }
    }

    /* 10 ms wall-clock delay between INIT assert and deassert.
     * FIXED (v4.11.0): P2-51 — this used to program PIT channel 2 and poll
     * its counter with a fixed 100000-iteration cap.  The channel-2 gate is
     * not opened here, so on machines where the countdown does not start the
     * "delay" was really "100000 port I/O operations": CPU-speed dependent.
     * A TSC-bounded delay is a real wall-clock wait on every CPU and still
     * bounds a broken TSC. */
    apic_delay_us(10000);

    g_apic_step = 2;
    log_printf(LOG_LEVEL_INFO, "apic: step2 INIT deassert (0xD00)\n");
    /* Send deassert INIT (level trigger, assert cleared) */
    lapic_write(LAPIC_ICR_HI, (uint32_t)lapic_id << 24);
    lapic_write(LAPIC_ICR_LO, (uint32_t)(LAPIC_DM_INIT | 0x8000));
    /* FIXED (v4.5.1): SMP-DELIVERY — bounded wait: a lost ICR delivery
     * must never wedge the BSP inside AP startup. */
    {
        int icr_timeout = 1000000;
        while ((lapic_read(LAPIC_ICR_LO) & (1 << 12)) && icr_timeout-- > 0) {
            asm volatile ("pause" ::: "memory");
        }
    }

    /* 200 us wall-clock delay after the INIT deassert.
     * FIXED (v4.11.0): P2-51 — TSC-bounded instead of a fixed iteration
     * count (see the 10 ms delay above). */
    apic_delay_us(200);

    g_apic_step = 3;
    log_printf(LOG_LEVEL_INFO, "apic: step3 SIPI x2 (vector 0x%x)\n", vector);

    /* Send two STARTUP IPIs: the first can be dropped if the AP is still
     * finishing BIOS POST after the INIT, so it is followed by a short
     * delay (200us) and a retry.  No ICR busy-wait: QEMU clears the bit
     * promptly and the online-wait in smp.c handles timeouts. */
    for (int i = 0; i < 2; i++) {
        lapic_write(LAPIC_ICR_HI, (uint32_t)lapic_id << 24);
        g_apic_step = 4;
        log_trace("APIC: step4a iteration=%d ICR_HI\n", i);
        lapic_write(LAPIC_ICR_LO, (uint32_t)(vector | LAPIC_DM_STARTUP | ICR_DSH_DEST));
        g_apic_step = 5;
        log_trace("APIC: step4b iteration=%d ICR_LO readback=0x%x\n", i,
                  (unsigned int)lapic_read(LAPIC_ICR_LO));

        /* ~200 us between the two STARTUP IPIs.
         * FIXED (v4.11.0): P2-51 — TSC-bounded wall-clock delay instead of a
         * fixed iteration count (see the 10 ms delay above). */
        apic_delay_us(200);
        log_trace("APIC: step4c iteration=%d delay done\n", i);
    }

    g_apic_step = 6;
    log_printf(LOG_LEVEL_INFO, "apic: INIT-SIPI sent to AP id=%d\n", lapic_id);

    g_apic_step = 7;
    log_printf(LOG_LEVEL_INFO, "apic: lapic_start_ap returning\n");
}

/* ================================================================
 * ioapic_init: Remap I/O APIC, replace legacy PIC
 *
 * @ioapic_base: physical address of I/O APIC (usually 0xFEC00000)
 * ================================================================ */

void ioapic_init(uint64_t ioapic_base) {
    /* Map I/O APIC MMIO region */
    uint64_t ioapic_virt = 0xFFFF8000FEC00000ULL;

    int ret = map_page(get_kernel_cr3(), ioapic_virt, ioapic_base,
                       PTE_PRESENT | PTE_RW | PTE_NX);
    if (ret != 0) {
        log_printf(LOG_LEVEL_ERR, "apic: failed to map IOAPIC at %p\n",
                   (void *)ioapic_base);
        return;
    }

    ioapic_base_v = (volatile uint32_t *)(uintptr_t)ioapic_virt;

    /* Read IOAPIC version */
    *(volatile uint32_t *)((uintptr_t)ioapic_base_v + IOAPIC_REGSEL) = IOAPIC_VER;
    uint32_t ver = *(volatile uint32_t *)((uintptr_t)ioapic_base_v + IOAPIC_IOWIN);
    int max_redir = (int)((ver >> 16) & 0xFF);

    log_printf(LOG_LEVEL_INFO, "apic: IOAPIC at %p, version=0x%x, max_redir=%d\n",
               (void *)ioapic_base, ver, max_redir);

    /* Disable legacy PIC: mask all interrupts on both master and slave */
    outb(0x21, 0xFF);  /* mask all on master PIC */
    outb(0xA1, 0xFF);  /* mask all on slave PIC */

    /*
     * Mask all I/O APIC redirection entries.
     * FIXED (v4.6.0): RPT-§11.3 — the mask bit is bit 16 of the LOW 32-bit
     * half of a redirection entry.  The old code selected the high half and
     * OR'ed 0x10000 there (a reserved bit), so no entry was ever masked.
     */
    for (int i = 0; i <= max_redir; i++) {
        uint32_t regsel = IOAPIC_REDTBL_BASE + (uint32_t)(2 * i);
        *(volatile uint32_t *)((uintptr_t)ioapic_base_v + IOAPIC_REGSEL) = regsel;
        uint32_t low = *(volatile uint32_t *)((uintptr_t)ioapic_base_v + IOAPIC_IOWIN);
        low |= (1U << 16);   /* mask */
        *(volatile uint32_t *)((uintptr_t)ioapic_base_v + IOAPIC_IOWIN) = low;
    }
    ioapic_max_redir = max_redir;

    /*
     * FIXED (v4.7.0): route the PS/2 keyboard line.
     *
     * ioapic_init() masks the 8259 PIC and every IOAPIC redirection entry,
     * but ioapic_route() had no caller anywhere in the tree.  IRQ1 therefore
     * had no delivery path at all after ACPI/IOAPIC initialisation: real
     * key presses (QEMU monitor sendkey) did nothing, while serial polling
     * kept the shell usable and hid the defect.
     *
     * FIXED (v4.11.0): P3 — the comment here used to claim IRQ1 is
     * "level-triggered, active-low on the ISA bus", contradicting
     * ioapic_route(), which programs fixed delivery / active-high / edge
     * (the IOAPIC default and the ISA convention: legacy ISA IRQ lines are
     * edge-triggered, active-high; level/active-low entries only arise from
     * an ACPI MADT IRQ source override, and this tree does not consume MADT
     * overrides).  The comment now matches the code instead of the code
     * being changed to a polarity nothing here configures.
     */
    if (bsp_lapic_id >= 0 && max_redir >= 1) {
        ioapic_route(1, 0x21, bsp_lapic_id);
        log_printf(LOG_LEVEL_INFO, "apic: IRQ1 (PS/2 keyboard) routed via IOAPIC\n");
    }

    log_printf(LOG_LEVEL_INFO, "apic: IOAPIC initialized, legacy PIC disabled\n");
}

/*
 * Route one I/O APIC pin to a vector.
 *
 * FIXED (v4.6.0): RPT-§11.3 — four defects in one function:
 *   1. re-routing OR'ed the new vector into the old low dword (only bits
 *      8-15 were cleared, so the old vector in bits 7:0 and the delivery
 *      mode survived), producing a combined/garbage entry;
 *   2. the "logical broadcast" path cleared the destination-mode bit and
 *      wrote 0xFF as a physical destination;
 *   3. `irq` had no upper bound check against the redirection table size;
 *   4. the `dest` argument was ignored.
 * The entry is now rebuilt explicitly (fixed delivery, physical
 * destination, active-high, edge-triggered), masked while it is updated and
 * unmasked afterwards.  `dest` is the destination LAPIC ID; dest < 0 means
 * physical broadcast (0xFF).
 */
void ioapic_route(int irq, int vector, int dest) {
    if (!ioapic_base_v) return;
    if (irq < 0 || (ioapic_max_redir >= 0 && irq > ioapic_max_redir)) {
        log_printf(LOG_LEVEL_WARN, "apic: ioapic_route: IRQ %d out of range\n", irq);
        return;
    }
    if (vector < 0x20 || vector > 0xFF) {
        log_printf(LOG_LEVEL_WARN, "apic: ioapic_route: bad vector %d\n", vector);
        return;
    }

    uint32_t regsel = IOAPIC_REDTBL_BASE + (uint32_t)(2 * irq);
    uint8_t destination = (dest < 0 || dest > 0xFF) ? 0xFF : (uint8_t)dest;

    volatile uint32_t *regsel_reg =
        (volatile uint32_t *)((uintptr_t)ioapic_base_v + IOAPIC_REGSEL);
    volatile uint32_t *iowin_reg =
        (volatile uint32_t *)((uintptr_t)ioapic_base_v + IOAPIC_IOWIN);

    /* High dword: destination in bits 31:24 (all other bits reserved). */
    *regsel_reg = regsel + 1;
    *iowin_reg = (uint32_t)destination << 24;

    /* Low dword, masked while it is reprogrammed. */
    uint32_t low = (uint32_t)(vector & 0xFF)   /* vector */
                 | (0U << 8)                    /* fixed delivery */
                 | (0U << 11)                   /* physical destination */
                 | (0U << 13)                   /* active high */
                 | (0U << 15)                   /* edge triggered */
                 | (1U << 16);                  /* masked */
    *regsel_reg = regsel;
    *iowin_reg = low;
    __sync_synchronize();

    /* Unmask. */
    low &= ~(1U << 16);
    *regsel_reg = regsel;
    *iowin_reg = low;
}
