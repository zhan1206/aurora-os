/*
 * smp.c - SMP initialization and management
 *
 * Architecture:
 *   1. BSP parses ACPI MADT table to discover APIC IDs of all CPUs.
 *   2. BSP allocates per-CPU stacks and sets up trampoline code at 0x8000.
 *   3. BSP sends INIT-SIPI-SIPI to each AP.
 *   4. AP starts in real mode at 0x8000, transitions to long mode,
 *      initializes its own LAPIC, GDT, TSS, and enters the scheduler.
 *   5. BSP waits for each AP to signal online via atomic counter.
 *
 * The trampoline code is assembled at runtime (using machine code bytes)
 * because we're in a freestanding environment without an assembler for
 * 16-bit real mode code. The trampoline:
 *   - Loads a temporary GDT (16-bit + 32-bit + 64-bit segments)
 *   - Enters protected mode (32-bit)
 *   - Enables PAE and long mode
 *   - Loads the kernel's PML4 (passed via a data field)
 *   - Jumps to 64-bit AP entry point
 *
 * Spinlock: Upgraded from CLI/STI to atomic lock cmpxchg with pause.
 * The old spinlock_t in mem.h is now a typedef for the new spinlock.
 */

#include "smp.h"
#include "apic.h"
#include "acpi.h"
#include "include/log.h"
#include "include/portio.h"
#include "mem.h"
#include "pagetable.h"
#include <stdint.h>
#include <string.h>

/* ================================================================
 * Global state
 * ================================================================ */
struct cpu_data cpu_data[MAX_CPUS];
int num_cpus = 0;

/* Per-CPU data pointer accessible via GS segment */
/* GS base is set to &cpu_data[cpu_id] during AP initialization */

/* Atomic counter for AP startup synchronization */
static volatile uint32_t ap_online_count = 0;

/* FIXED (v4.6.0): RPT-§8.3 — per-CPU IST stacks for the AP's own TSS.
 * The IDT gates for #DF (IST1), NMI (IST2) and #MC (IST3) switch to the
 * TSS's IST pointers; the per-CPU TSS was zeroed and never programmed, so
 * any of those exceptions on an AP (or after enabling the NMI/#MC IST
 * gates) would load RSP=0 → #TS → triple fault.  One 4 KiB stack per IST
 * per CPU; they are only used by critical exception handlers. */
static uint8_t ap_ist_stacks[MAX_CPUS][3][4096] __attribute__((aligned(16)));

/*
 * FIXED (v4.11.0): P1-3 — dedicated ring-0 (RSP0) interrupt stack for each
 * AP, 16 KiB like the BSP's `int_stack` in arch/x86_64/tss.S.
 *
 * The AP TSS used to point RSP0 and IST1 (#DF) at the SAME 4 KiB stack top
 * in ap_ist_stacks[].  A ring-3 interrupt taken on an AP grows the interrupt
 * frame down from RSP0; if the handler then faults in a way that raises #DF,
 * the CPU switches to IST1 — the same address — and its frame overwrites the
 * in-progress interrupt frame, so the handler returns into a destroyed
 * context.  The 4 KiB size also made an ordinary nested interrupt easily
 * overflow into the neighbouring per-CPU stacks.  RSP0 is now independent
 * and 16 KiB (matches the BSP layout); the IST stacks stay separate and are
 * only used by #DF/NMI/#MC.
 *
 * Static BSS on purpose: the stacks must be valid from the AP's very first
 * ring-0 transition, before any allocator guarantee (smp_init early-boot
 * allocation order must not matter here).
 */
#define AP_RSP0_STACK_SIZE (16 * 1024)
static uint8_t ap_rsp0_stacks[MAX_CPUS][AP_RSP0_STACK_SIZE]
    __attribute__((aligned(16)));

/* Write a 64-bit value at a byte offset in the 104-byte TSS (unaligned
 * offsets are legal on x86; memcpy keeps the store type-safe). */
static void tss_write64(uint8_t *tss, unsigned off, uint64_t value) {
    memcpy(tss + off, &value, sizeof(value));
}

/* MCS-001 (v4.5.1): per-CPU lock-node table.  One node per (cpu,
 * nesting-depth) slot, 64-byte stride; declared in mcs_lock.h. */
mcs_slot_t mcs_nodes[MAX_CPUS][MCS_SLOTS_PER_CPU];

/* MCS-004 (v4.5.2): per-CPU holder stack pairing each acquired lock
 * with the node its spin_lock allocated, so spin_unlock no longer
 * depends on locks being released in strict LIFO order.  See the
 * comment on mcs_holder_t in mcs_lock.h. */
mcs_holder_t mcs_holders[MAX_CPUS][MCS_SLOTS_PER_CPU];

/* FIXED (v4.7.0): per-CPU bitmap of allocated holder slots (see the long
 * comment in mcs_lock.h).  Allocation is independent of release order, so
 * preempted tasks can no longer inflate the lock depth without bound. */
uint32_t mcs_slot_used[MAX_CPUS];

/* Set once the BSP has programmed IA32_GS_BASE.  Until then a `%gs:0`
 * read would dereference whatever the firmware left in GS (under UEFI
 * that is firmware memory, not zero), so the lock layer refuses to touch
 * GS while this is 0. */
volatile int gs_bases_live = 0;

/* Whether APs pull tasks off their run queues.  1 once smp_init() saw more
 * than one CPU online (v4.7.5: APs now really schedule — see ap_idle_loop).
 * Kept as a flag because create_task()/schedule() must still work on a
 * single-CPU boot and because the selftest pins tasks by CPU. */
int smp_ap_sched_enabled = 0;
/* Whether pull-based work stealing is armed (multi-CPU only). */
int smp_balance_enabled = 0;   /* FIXED (v4.7.5): enabled with AP scheduling */

/* Debug breadcrumbs for MCS invariant trips (temporary). */
volatile const void *mcs_dbg_last_lock[MAX_CPUS];
volatile uint32_t mcs_dbg_last_op[MAX_CPUS];

/* FIXED (v4.5.1): MCS-003 — MCS lock waits are bounded: a stuck wait
 * (lost hand-off, depth underflow, slot exhaustion) now panics with
 * the full lock state instead of hanging the whole system silently
 * (first hit in QEMU: smp_init's spin_unlock spun forever waiting for
 * a successor that never enqueued). */
/* DBG-WATCHDOG: BSP AP-start progress (defined in apic.c) */
extern volatile int g_apic_step;
extern volatile uint64_t g_ap_stack_top;
extern volatile uint64_t g_ap_entry_stored;

/* FIXED (v4.7.0): this used to call log_printf() from the lock-failure
 * path.  log_printf() takes the console lock, which on a saturated slot
 * table fails to allocate a holder slot again -> mcs_lock_panic() again,
 * recursively, ~512 bytes of stack per round until the bootstrap stack
 * hit its guard page and the machine double-faulted (#DF) with the MCS
 * message half printed (1 boot in 8, seen right after the DHCP give-up
 * path).  The reporter now goes through the same lock-free serial path
 * as mcs_lock_panic_at(), which by construction cannot recurse. */
void mcs_lock_panic(unsigned int word, unsigned int depth, int stage) {
    mcs_lock_panic_at(word, depth, stage, NULL,
                      __builtin_return_address(0));
}

/* Lock-free decimal/hex append used by the panic reporter below: it must
 * not call log_printf(), which reaches the console and its lock. */
static int mcs_panic_put(char *b, int n, const char *s, int max) {
    while (*s && n < max - 1) b[n++] = *s++;
    return n;
}

static int mcs_panic_num(char *b, int n, uint64_t v, int base, int min_digits,
                         int max) {
    char tmp[24];
    int t = 0;
    const char *digits = "0123456789abcdef";
    if (v == 0) tmp[t++] = '0';
    while (v && t < (int)sizeof(tmp)) {
        tmp[t++] = digits[v % (uint64_t)base];
        v /= (uint64_t)base;
    }
    while (t < min_digits && t < (int)sizeof(tmp)) tmp[t++] = '0';
    while (t > 0 && n < max - 1) b[n++] = tmp[--t];
    return n;
}

void mcs_lock_panic_at(unsigned int word, unsigned int depth, int stage,
                       const void *lock, const void *caller) {
    /* serial_trace(), never log_printf(): this runs on the lock-failure
     * path, so the interrupted frame may still hold console_out_lock and
     * any console write here would deadlock instead of reporting the
     * fault.  All formatting is done into a stack buffer here. */
    char b[768];
    int n = 0;
    n = mcs_panic_put(b, n, "MCS LOCK PANIC: stage=", (int)sizeof(b));
    n = mcs_panic_num(b, n, (uint64_t)(unsigned)stage, 10, 1, (int)sizeof(b));
    n = mcs_panic_put(b, n, " lock=0x", (int)sizeof(b));
    n = mcs_panic_num(b, n, (uint64_t)(uintptr_t)lock, 16, 1, (int)sizeof(b));
    n = mcs_panic_put(b, n, " caller=0x", (int)sizeof(b));
    n = mcs_panic_num(b, n, (uint64_t)(uintptr_t)caller, 16, 1, (int)sizeof(b));
    n = mcs_panic_put(b, n, " word=0x", (int)sizeof(b));
    n = mcs_panic_num(b, n, (uint64_t)word, 16, 1, (int)sizeof(b));
    n = mcs_panic_put(b, n, " cpu=", (int)sizeof(b));
    n = mcs_panic_num(b, n, (uint64_t)(unsigned)current_cpu_id(), 10, 1, (int)sizeof(b));
    n = mcs_panic_put(b, n, " owner=0x", (int)sizeof(b));
    n = mcs_panic_num(b, n,
                      (uint64_t)(uintptr_t)mcs_current_owner(current_cpu_id()),
                      16, 1, (int)sizeof(b));
    n = mcs_panic_put(b, n, " depth=", (int)sizeof(b));
    n = mcs_panic_num(b, n, (uint64_t)depth, 10, 1, (int)sizeof(b));
    n = mcs_panic_put(b, n, "\n", (int)sizeof(b));
    b[n] = '\0';
    serial_trace(b);

    /* Per-CPU lock state, so the wedge is diagnosable from the log.
     * FIXED (v4.7.0): dump every allocated slot (bitmap + frame), not just
     * index 0 — when the table really is full, the output names all 32
     * holders (lock, caller, owner) instead of a single stale frame. */
    for (int i = 0; i < MAX_CPUS; i++) {
        uint32_t used = __atomic_load_n(&mcs_slot_used[i], __ATOMIC_RELAXED);
        n = 0;
        n = mcs_panic_put(b, n, "  cpu", (int)sizeof(b));
        n = mcs_panic_num(b, n, (uint64_t)(unsigned)i, 10, 1, (int)sizeof(b));
        n = mcs_panic_put(b, n, ": online=", (int)sizeof(b));
        n = mcs_panic_num(b, n, (uint64_t)(unsigned)cpu_data[i].online, 10, 1, (int)sizeof(b));
        n = mcs_panic_put(b, n, " held=", (int)sizeof(b));
        unsigned held = 0;
        for (uint32_t s2 = 0; s2 < MCS_SLOTS_PER_CPU; s2++) {
            if (used & (1u << s2)) held++;
        }
        n = mcs_panic_num(b, n, (uint64_t)held, 10, 1, (int)sizeof(b));
        n = mcs_panic_put(b, n, "\n", (int)sizeof(b));
        b[n] = '\0';
        serial_trace(b);

        for (uint32_t s = 0; s < MCS_SLOTS_PER_CPU; s++) {
            if (!(used & (1u << s))) continue;
            mcs_holder_t *h = &mcs_holders[i][s];
            n = 0;
            n = mcs_panic_put(b, n, "    slot", (int)sizeof(b));
            n = mcs_panic_num(b, n, (uint64_t)s, 10, 1, (int)sizeof(b));
            n = mcs_panic_put(b, n, " lock=0x", (int)sizeof(b));
            n = mcs_panic_num(b, n, (uint64_t)(uintptr_t)h->lock, 16, 1, (int)sizeof(b));
            n = mcs_panic_put(b, n, " caller=0x", (int)sizeof(b));
            n = mcs_panic_num(b, n, (uint64_t)(uintptr_t)h->caller, 16, 1, (int)sizeof(b));
            n = mcs_panic_put(b, n, " node=", (int)sizeof(b));
            n = mcs_panic_num(b, n, (uint64_t)h->node, 10, 1, (int)sizeof(b));
            n = mcs_panic_put(b, n, " enq=", (int)sizeof(b));
            n = mcs_panic_num(b, n, (uint64_t)h->enqueued, 10, 1, (int)sizeof(b));
            n = mcs_panic_put(b, n, " owner=0x", (int)sizeof(b));
            n = mcs_panic_num(b, n, (uint64_t)(uintptr_t)h->owner, 16, 1, (int)sizeof(b));
            n = mcs_panic_put(b, n, "\n", (int)sizeof(b));
            b[n] = '\0';
            serial_trace(b);
        }
    }
    for (;;) asm volatile ("cli; hlt" ::: "memory");
}

/* Spinlock for SMP initialization */
static spinlock_t smp_init_lock;
static int smp_initialized = 0;

/* ================================================================
 * Forward declarations
 * ================================================================ */
static void smp_init_percpu(int cpu_id);
static void ap_idle_loop(void);
static void smp_set_gs_bases(struct cpu_data *cpu);
extern void ap_entry(void);

/* ================================================================
 * Trampoline code (loaded at TRAMPOLINE_ADDR = 0x8000 physical)
 *
 * The trampoline runs in 16-bit real mode, transitions to 32-bit
 * protected mode, then to 64-bit long mode.
 *
 * Layout at 0x8000:
 *   [0x0000] 16-bit real-mode startup code
 *   [0x0100] 32-bit protected-mode code (GDT, CR0, CR4, EFER setup)
 *   [0x0200] 64-bit long-mode code (load PML4, jump to ap_entry)
 *   [0x0300] Temporary GDT (null, 16-bit code, 32-bit code, 64-bit code)
 *   [0x03F0] Data fields: PML4 pointer, stack pointer, cpu_id, entry point
 * ================================================================ */

/* Offsets for data fields in trampoline page */
#define TRAMP_DATA_PML4     0x03F0
#define TRAMP_DATA_STACK    0x03F8
#define TRAMP_DATA_ENTRY    0x03E8  /* ap_entry address (before PML4, no overlap) */

/*
 * FIXED (v4.12.0): §6.B B9 — a `static const uint8_t trampoline_code[]` used
 * to sit here: a hand-assembled prototype of the AP startup code that nothing
 * ever read (build_trampoline() emits the real bytes below, one opcode at a
 * time, because the variable fields are patched at runtime).  It carried an
 * __attribute__((unused)) and a long, half-written commentary about an
 * approach that was abandoned ("Let's just hardcode... Skip this for now.").
 * A reader could not tell which of the two representations was authoritative,
 * and the dead one contained an lgdt that was never correct.  Deleted; the
 * live builder's comments describe the layout.
 */

/*
 * Build and copy the trampoline to physical address 0x8000.
 * The trampoline does:
 *   1. 16-bit real mode: disable interrupts, load GDT, enable PE, jump to 32-bit
 *   2. 32-bit protected mode: set up segments, enable PAE, enable long mode,
 *      load PML4, enable paging, jump to 64-bit
 *   3. 64-bit long mode: set up GDT, IDT, LAPIC, GS base, jump to ap_entry
 *
 * Variable fields filled at runtime:
 *   0x03F0: PML4 physical address (8 bytes)
 *   0x03F8: Stack pointer (8 bytes)   [unused: AP uses its own stack]
 *   0x03F8: GDT descriptor (6 bytes: limit 2 + base 4)
 *   0x83FE: 64-bit entry point (4 bytes offset from 0x8000)
 */
static uint64_t ap_stack_top;

/* Per-AP stack tops (0 = not allocated yet).  Index 0 unused: the BSP
 * runs on the kernel stack from the linker script. */
#define AP_STACK_SIZE   (16 * 1024)
static uint64_t ap_stack_tops[MAX_CPUS];

/* Boot handshake between the BSP's start_ap loop and the AP that is
 * climbing through the trampoline:
 *   ap_boot_slot — which cpu_data[] slot this AP owns.
 *   ap_gs_base   — &cpu_data[ap_boot_slot], programmed into
 *                  IA32_GS_BASE by the trampoline before C code runs.
 * Both are written by the BSP before the SIPI and read by the AP. */
static volatile uint32_t ap_boot_slot;
static uint64_t ap_gs_base;

/* Allocator used to give each AP its own stack (see smp_init). */
extern void *alloc_pages(uint32_t order);

static void build_trampoline(uint64_t pml4_phys) {
    uint8_t *tramp = (uint8_t *)TRAMPOLINE_ADDR;

    /* Fill with NOPs first */
    memset(tramp, 0x90, TRAMPOLINE_SIZE);

    /* ============================================
     * 16-bit real mode code at offset 0x00
     * ============================================ */
    int off = 0;

    /* cli */
    tramp[off++] = 0xFA;
    /* cld */
    tramp[off++] = 0xFC;
    /* xor %ax, %ax */
    tramp[off++] = 0x31; tramp[off++] = 0xC0;
    /* mov %ax, %ds */
    tramp[off++] = 0x8E; tramp[off++] = 0xD8;
    /* mov %ax, %es */
    tramp[off++] = 0x8E; tramp[off++] = 0xC0;
    /* mov %ax, %ss */
    tramp[off++] = 0x8E; tramp[off++] = 0xD0;

    /* DBG-MARKER-1: entered 16-bit trampoline (marker = 1).
     * FIXED (v4.11.0): P2-10 — the progress marker used to live at physical
     * 0x4F4, inside the BIOS Data Area (a firmware-reserved region on real
     * hardware).  It now lives in this trampoline page's own data area at
     * offset 0x03D8, which every mode can address directly. */
    tramp[off++] = 0xC6; tramp[off++] = 0x06; tramp[off++] = 0xD8; tramp[off++] = 0x83; tramp[off++] = 0x01;

    /* Enable A20 via fast method (port 0x92) */
    tramp[off++] = 0xE4; tramp[off++] = 0x92;  /* in $0x92, %al */
    tramp[off++] = 0x0C; tramp[off++] = 0x02;  /* or $2, %al */
    tramp[off++] = 0xE6; tramp[off++] = 0x92;  /* out %al, $0x92 */

    /* DBG-MARKER-2: A20 done, about to load GDT + set PE (marker = 2) */
    tramp[off++] = 0xC6; tramp[off++] = 0x06; tramp[off++] = 0xD8; tramp[off++] = 0x83; tramp[off++] = 0x02;

    /* Load GDT descriptor: lgdt [cs:0x83F8] — 0x66 0x0F 0x01 0x16 0xF8 0x83 */
    /* Actually, in 16-bit mode: 0F 01 /2 = lgdt m16&32 */
    tramp[off++] = 0x0F; tramp[off++] = 0x01;
    tramp[off++] = 0x16;  /* mod=00, r/m=110 (direct address) */
    /* 16-bit address of GDT descriptor: 0x83F8 (relative to DS=0, CS=0x8000) */
    tramp[off++] = 0xF8; tramp[off++] = 0x83;

    /* Set PE bit in CR0 */
    tramp[off++] = 0x0F; tramp[off++] = 0x20; tramp[off++] = 0xC0;  /* mov %cr0, %eax */
    tramp[off++] = 0x66; tramp[off++] = 0x83; tramp[off++] = 0xC8; tramp[off++] = 0x01;  /* or $1, %eax */
    tramp[off++] = 0x0F; tramp[off++] = 0x22; tramp[off++] = 0xC0;  /* mov %eax, %cr0 */

    /* ljmp $0x0010, $prot32 (far jump to 32-bit code selector)
     * In 16-bit mode with 32-bit operand prefix: 66 EA oooooooo ssss */
    tramp[off++] = 0x66; tramp[off++] = 0xEA;
    /* offset = PHYSICAL address of the 32-bit entry: GDT entry 2 has
     * base=0, so the target must be 0x8100 (not 0x0100) — the old
     * value jumped into the low IVT area and #UD'd. (FIXED SMP-FARJMP) */
    tramp[off++] = 0x00; tramp[off++] = 0x81; tramp[off++] = 0x00; tramp[off++] = 0x00;
    /* selector = 0x0010 (32-bit code) */
    tramp[off++] = 0x10; tramp[off++] = 0x00;

    /* Pad to 0x0100 */
    while (off < 0x0100) tramp[off++] = 0x90;

    /* ============================================
     * 32-bit protected mode code at offset 0x0100
     * ============================================ */
    off = 0x0100;

    /* DBG-MARKER-3: entered 32-bit protected mode (marker = 3).
     * mov byte ptr [0x83D8], 3 — absolute addressing is valid in 32-bit
     * compatibility mode (the 64-bit RIP-relative form only starts after
     * the far jump below). */
    tramp[off++] = 0xC6; tramp[off++] = 0x05;   /* mov byte ptr [disp32], imm8 */
    tramp[off++] = 0xD8; tramp[off++] = 0x83; tramp[off++] = 0x00; tramp[off++] = 0x00;  /* addr 0x83D8 */
    tramp[off++] = 0x03;  /* imm8 = 3 */

    /* Load data segments with 32-bit data selector (0x18) */
    tramp[off++] = 0xB8; tramp[off++] = 0x18; tramp[off++] = 0x00; tramp[off++] = 0x00; tramp[off++] = 0x00;  /* mov $0x18, %eax */
    tramp[off++] = 0x8E; tramp[off++] = 0xD8;  /* mov %ax, %ds */
    tramp[off++] = 0x8E; tramp[off++] = 0xC0;  /* mov %ax, %es */
    tramp[off++] = 0x8E; tramp[off++] = 0xD0;  /* mov %ax, %ss */

    /* Set PAE bit in CR4 */
    tramp[off++] = 0x0F; tramp[off++] = 0x20; tramp[off++] = 0xE0;  /* mov %cr4, %eax */
    tramp[off++] = 0x83; tramp[off++] = 0xC8; tramp[off++] = 0x20;  /* or $0x20, %eax */
    tramp[off++] = 0x0F; tramp[off++] = 0x22; tramp[off++] = 0xE0;  /* mov %eax, %cr4 */

    /* Load PML4 into CR3 (read from 0x83F0) */
    tramp[off++] = 0xA1;  /* movl (0x83F0), %eax */
    tramp[off++] = 0xF0; tramp[off++] = 0x83; tramp[off++] = 0x00; tramp[off++] = 0x00;
    tramp[off++] = 0x0F; tramp[off++] = 0x22; tramp[off++] = 0xD8;  /* mov %eax, %cr3 */

    /* Set LME (bit 8) AND NXE (bit 11) in EFER.
     *
     * FIXED (v4.5.2): SMP-AP-NXE — this only set LME.  A CPU started by
     * the kernel via INIT-SIPI comes out of reset with EFER = 0, so
     * EFER.NXE was cleared on every AP even though the BSP had it set
     * (the bootloader or page_table_init enables it).  The kernel maps
     * pages with PTE_NX (bit 63); with NXE=0 that bit is a *reserved*
     * bit, and the AP took a reserved-bit page fault the first time it
     * touched such a page — e.g. the LAPIC mapping, whose PTE is
     * 0x80000000fee00063.  QEMU reported exactly this:
     *     v=0e e=0008 ... CR2=ffff8000fee00020  (e=8 -> RSVD violation)
     * followed by #DF because the AP had no IDT yet, then a triple fault.
     * That is why the whole system died the moment the AP entered C.
     *
     *   or $0x900, %eax : 0D 00 09 00 00   (LME=0x100 | NXE=0x800)
     */
    tramp[off++] = 0xB9;  /* mov $0xC0000080, %ecx */
    tramp[off++] = 0x80; tramp[off++] = 0x00; tramp[off++] = 0x00; tramp[off++] = 0xC0;
    tramp[off++] = 0x0F; tramp[off++] = 0x32;  /* rdmsr */
    tramp[off++] = 0x0D; tramp[off++] = 0x00; tramp[off++] = 0x09; tramp[off++] = 0x00; tramp[off++] = 0x00;  /* or $0x900, %eax */
    tramp[off++] = 0x0F; tramp[off++] = 0x30;  /* wrmsr */

    /* Enable paging (set PG bit in CR0) */
    tramp[off++] = 0x0F; tramp[off++] = 0x20; tramp[off++] = 0xC0;  /* mov %cr0, %eax */
    tramp[off++] = 0x0D;  /* or $0x80000000, %eax */
    tramp[off++] = 0x00; tramp[off++] = 0x00; tramp[off++] = 0x00; tramp[off++] = 0x80;
    tramp[off++] = 0x0F; tramp[off++] = 0x22; tramp[off++] = 0xC0;  /* mov %eax, %cr0 */

    /* DBG-MARKER-4: paging enabled, long mode active (marker = 4).
     * Still 32-bit compatibility mode here, so C6 05 disp32 imm8 is an
     * absolute store to the trampoline page's marker slot (0x83D8). */
    tramp[off++] = 0xC6; tramp[off++] = 0x05;
    tramp[off++] = 0xD8; tramp[off++] = 0x83; tramp[off++] = 0x00; tramp[off++] = 0x00;
    tramp[off++] = 0x04;

    /* Far jump to 64-bit code (selector 0x20 = 64-bit code) */
    /* In 32-bit mode: 0xEA = ljmp ptr16:32; with 0x66 prefix = 16:32
     * Target is the PHYSICAL 64-bit entry (0x8200): GDT entry 4 also
     * has base=0 (base is ignored in long mode), so 0x0200 would land
     * in low memory. (FIXED SMP-FARJMP64) */
    tramp[off++] = 0xEA;
    tramp[off++] = 0x00; tramp[off++] = 0x82; tramp[off++] = 0x00; tramp[off++] = 0x00;  /* offset = 0x8200 */
    tramp[off++] = 0x20; tramp[off++] = 0x00;  /* selector = 0x20 */

    /* Pad to 0x0200 */
    while (off < 0x0200) tramp[off++] = 0x90;

    /* ============================================
     * 64-bit long mode code at offset 0x0200
     * ============================================ */
    off = 0x0200;

    /* FIXED (v4.5.2): SMP-APSTACK-REAL — the AP needs a real stack before
     * it calls C code.
     *
     * This used to read `movabs $0x83D0, %rsp`, which loads the IMMEDIATE
     * 0x83D0 into RSP — not the stack top stored at that physical
     * address.  The AP therefore ran on a stack inside the trampoline
     * page itself (RSP observed in QEMU as 0x8338), with only ~200 bytes
     * before it grew down into the temporary GDT at 0x8300 and destroyed
     * it.  Any non-trivial C call (memset of cpu_data, smp_init_percpu,
     * lapic_init) overflowed it; the resulting #GP/#DF then used a
     * destroyed GDT/IDT and triple-faulted the machine.
     *
     * The fix loads the value from memory instead:
     *   mov 0x83D0, %rsp : 48 8B 24 25 D0 83 00 00
     *   xor %ebp, %ebp   : 31 ED
     *   and $~0xF, %rsp  : 48 83 E4 F0
     */
    tramp[off++] = 0x48; tramp[off++] = 0x8B; tramp[off++] = 0x24; tramp[off++] = 0x25;
    tramp[off++] = 0xD0; tramp[off++] = 0x83; tramp[off++] = 0x00; tramp[off++] = 0x00;
    tramp[off++] = 0x31; tramp[off++] = 0xED;
    tramp[off++] = 0x48; tramp[off++] = 0x83; tramp[off++] = 0xE4; tramp[off++] = 0xF0;

    /* FIXED (v4.5.2): SMP-APGS — program IA32_GS_BASE (0xC0000101) from
     * the per-CPU data pointer at physical 0x83E0 before entering C.
     *
     * The AP's first spin_lock()/current_cpu_id() reads %gs:0, and until
     * now GS base was still 0 when ap_entry started: the read went to a
     * wild address, the #GP/#PF used an IDT the AP had not installed
     * yet, and the resulting double fault triple-faulted the CPU and
     * reset the machine (observed in QEMU as `check_exception old: 0x8
     * new 0xd` immediately after the SIPI; audit finding R-07).
     *
     *   mov $0xC0000101, %ecx    B9 01 01 00 C0
     *   movabs 0x83E0, %rax      48 A1 E0 83 00 00 00 00 00 00
     *   mov %rax, %rdx           48 89 C2
     *   shr $32, %rdx            48 C1 EA 20
     *   wrmsr                    0F 30
     */
    tramp[off++] = 0xB9;
    tramp[off++] = 0x01; tramp[off++] = 0x01; tramp[off++] = 0x00; tramp[off++] = 0xC0;
    tramp[off++] = 0x48; tramp[off++] = 0xA1;
    tramp[off++] = 0xE0; tramp[off++] = 0x83; tramp[off++] = 0x00; tramp[off++] = 0x00;
    tramp[off++] = 0x00; tramp[off++] = 0x00; tramp[off++] = 0x00; tramp[off++] = 0x00;
    tramp[off++] = 0x48; tramp[off++] = 0x89; tramp[off++] = 0xC2;
    tramp[off++] = 0x48; tramp[off++] = 0xC1; tramp[off++] = 0xEA; tramp[off++] = 0x20;
    tramp[off++] = 0x0F; tramp[off++] = 0x30;

    /* Load 64-bit entry point address from 0x83E8 and jump to it.
     * Note: 32-bit code loads PML4 from 0x83F0 first; the 64-bit code
     * reads the ap_entry pointer from 0x83E8 (the low byte is patched
     * from 0xF0 to 0xE8 later in smp_init).
     *
     * movabs 0x83E8, %rax: 48 A1 E8 83 00 00 00 00 00 00
     */
    tramp[off++] = 0x48; tramp[off++] = 0xA1;
    tramp[off++] = 0xE8; tramp[off++] = 0x83; tramp[off++] = 0x00; tramp[off++] = 0x00;
    tramp[off++] = 0x00; tramp[off++] = 0x00; tramp[off++] = 0x00; tramp[off++] = 0x00;
    tramp[off++] = 0xFF; tramp[off++] = 0xE0;  /* jmp *%rax */

    /* Pad to 0x0300 */
    while (off < 0x0300) tramp[off++] = 0x90;

    /* ============================================
     * Temporary GDT at offset 0x0300
     * (6 entries × 8 bytes = 48 bytes)
     * ============================================ */
    off = 0x0300;
    /* Entry 0: null descriptor */
    for (int i = 0; i < 8; i++) tramp[off++] = 0x00;
    /* Entry 1: 16-bit code (selector 0x08) — unused by trampoline */
    /* Base=0, Limit=0xFFFF, G=0, D=0, P=1, DPL=0, S=1, Type=0xA (code, exec/read) */
    tramp[off++] = 0xFF; tramp[off++] = 0xFF;  /* limit 0:15 */
    tramp[off++] = 0x00; tramp[off++] = 0x00;  /* base 0:15 */
    tramp[off++] = 0x00;                        /* base 16:23 */
    tramp[off++] = 0x9A;                        /* access: P=1, DPL=0, S=1, Type=0xA */
    tramp[off++] = 0x00;                        /* flags + limit 16:19 */
    tramp[off++] = 0x00;                        /* base 24:31 */
    /* Entry 2: 32-bit code (selector 0x10) */
    /* Base=0, Limit=0xFFFFF, G=1, D=1, P=1, DPL=0, S=1, Type=0xA */
    tramp[off++] = 0xFF; tramp[off++] = 0xFF;  /* limit 0:15 */
    tramp[off++] = 0x00; tramp[off++] = 0x00;  /* base 0:15 */
    tramp[off++] = 0x00;                        /* base 16:23 */
    tramp[off++] = 0x9A;                        /* access */
    tramp[off++] = 0xCF;                        /* G=1, D=1, limit 16:19 = F */
    tramp[off++] = 0x00;                        /* base 24:31 */
    /* Entry 3: 32-bit data (selector 0x18) */
    tramp[off++] = 0xFF; tramp[off++] = 0xFF;  /* limit 0:15 */
    tramp[off++] = 0x00; tramp[off++] = 0x00;  /* base 0:15 */
    tramp[off++] = 0x00;                        /* base 16:23 */
    tramp[off++] = 0x92;                        /* access: P=1, DPL=0, S=1, Type=0x2 (data, r/w) */
    tramp[off++] = 0xCF;                        /* G=1, D=1, limit 16:19 = F */
    tramp[off++] = 0x00;                        /* base 24:31 */
    /* Entry 4: 64-bit code (selector 0x20) */
    /* Base=0, Limit=0, G=0, L=1, D=0, P=1, DPL=0, S=1, Type=0xA */
    tramp[off++] = 0x00; tramp[off++] = 0x00;  /* limit 0:15 (ignored in 64-bit) */
    tramp[off++] = 0x00; tramp[off++] = 0x00;  /* base 0:15 */
    tramp[off++] = 0x00;                        /* base 16:23 */
    tramp[off++] = 0x9A;                        /* access */
    tramp[off++] = 0x20;                        /* L=1, D=0 */
    tramp[off++] = 0x00;                        /* base 24:31 */
    /* Entry 5: 64-bit data (selector 0x28) */
    tramp[off++] = 0x00; tramp[off++] = 0x00;  /* limit (ignored) */
    tramp[off++] = 0x00; tramp[off++] = 0x00;  /* base 0:15 */
    tramp[off++] = 0x00;                        /* base 16:23 */
    tramp[off++] = 0x92;                        /* access */
    tramp[off++] = 0x00;                        /* L=0, D=0 */
    tramp[off++] = 0x00;                        /* base 24:31 */

    /* Pad to 0x03F0 */
    while (off < 0x03F0) tramp[off++] = 0x00;

    /* ============================================
     * Data fields at offset 0x03F0
     * ============================================ */
    /* 0x83D0: AP stack top (physical; set in smp_init. FIXED SMP-APSTACK) */
    *(uint64_t *)(tramp + 0x03D0) = ap_stack_top;
    g_ap_stack_top = ap_stack_top;
    g_ap_entry_stored = (uint64_t)(uintptr_t)&ap_entry;

    /* 0x83E0: GS base for the AP — its cpu_data.  Programmed by the
     * trampoline into IA32_GS_BASE before it enters C code. */
    *(uint64_t *)(tramp + 0x03E0) = ap_gs_base;

    /* 0x03F0: PML4 physical address (8 bytes) */
    *(uint64_t *)(tramp + 0x03F0) = pml4_phys;

    /* 0x03F8: GDT descriptor (limit 2 bytes + base 4 bytes)
     * Base = 0x8000 + 0x0300 = 0x8300 (linear address of GDT)
     * Limit = 6 * 8 - 1 = 47 = 0x2F */
    tramp[0x03F8] = 0x2F; tramp[0x03F9] = 0x00;  /* limit = 0x002F */
    /* Base = 0x00008300 */
    tramp[0x03FA] = 0x00; tramp[0x03FB] = 0x83;
    tramp[0x03FC] = 0x00; tramp[0x03FD] = 0x00;
}

/* ================================================================
 * ACPI MADT parsing (uses shared acpi.h definitions)
 * ACPI (v4.2.6)
 *
 * The RSDP/MADT discovery is handled by acpi_init() in acpi.c.
 * smp_init() uses acpi_get_rsdp() and acpi_get_madt() to access
 * the cached tables.
 * ================================================================ */

/* ================================================================
 * AP entry point (called from trampoline in 64-bit mode)
 *
 * The trampoline jumps here with:
 *   - Identity-mapped paging enabled (kernel PML4)
 *   - 64-bit mode active
 *   - GDT from the trampoline (temporary)
 *   - GS base not yet set
 *
 * This function:
 *   1. Sets up this CPU's entry in cpu_data
 *   2. Sets up a proper per-CPU GDT and TSS
 *   3. Initializes the local APIC
 *   4. Sets GS base to point to this CPU's cpu_data
 *   5. Jumps into the scheduler
 * ================================================================ */


/* ================================================================
 * FIXED (v4.7.5): task stealing lives in sched.c (rq_take_ready /
 * smp_schedule).  This file used to carry a second, independent stealer
 * (SMP-002) that walked only the circular list, did not check the victim's
 * state or tree membership, and skipped the donor's `current` by assuming
 * it sat at the head.  It was never wired to anything, so it never ran; it
 * is deleted rather than kept as a second source of truth for run-queue
 * mutation.
 * ================================================================ */

/* ================================================================
 * FIXED (v4.3.4): SMP-001 — AP core idle loop with scheduling
 *
 * Each AP core runs this idle loop after initialization.
 * The loop checks the per-CPU run queue for ready tasks,
 * calls schedule() when tasks are available, attempts to
 * steal tasks from CPU 0 when idle, and halts to save power
 * when no work is available.
 * ================================================================ */
static void ap_idle_loop(void) {
    int cpu_id = (int)this_cpu()->cpu_id;

    /* Phase 1: wait for the BSP to finish bring-up (the per-CPU blocks and
     * the run queues are only consistent once smp_sched_ready is set). */
    while (!smp_sched_ready) {
        asm volatile ("sti; hlt; cli" ::: "memory");
    }

    /*
     * FIXED (v4.7.4): the AP now becomes a real scheduler owner.
     *
     * It used to park here with `sti; hlt; cli` forever, so every task on
     * its run queue starved (and task placement was forced onto the BSP to
     * compensate).  `current` is per-CPU now and each CPU has its own idle
     * task, so the AP can simply adopt its idle context and enter the same
     * schedule() loop the BSP uses: pick the local rb-tree minimum, switch
     * to it, and sleep in hlt when there is nothing to run.
     */
    /*
     * FIXED (v4.7.4): the AP builds its own idle context here (the BSP only
     * creates CPU 0's).  This runs on the AP after the heap and the GS base
     * are live, and it is the last piece needed before schedule() can be
     * called with a valid per-CPU `current`.
     */
    struct task_struct *idle = sched_idle_task(cpu_id);
    if (!idle) {
        /*
         * FIXED (v4.7.4): do NOT allocate here.  sched_create_idle() maps and
         * unmaps the guard page, and unmap_page() issues a TLB shootdown that
         * waits for every other CPU's ACK.  When all APs did that at the same
         * moment they waited on each other (and the BSP), producing the
         * "tlb: mailbox CPU N busy" + "ACK timeout" storm seen on the first
         * -smp 4 boot.  The BSP creates every CPU's idle task before starting
         * the APs (see smp_init), so this path is only a hard failure.
         */
        for (;;) asm volatile ("sti; hlt; cli" ::: "memory");
    }

    sched_set_current(idle);
    idle->state = TASK_RUNNING;
    log_printf(LOG_LEVEL_INFO, "smp: CPU %d entering scheduler loop (idle context)\n",
               cpu_id);

    for (;;) {
        /* Returns only when this CPU is scheduled again (or when there was
         * nothing else to run).  hlt sleeps until the timer/IPI wakes us. */
        schedule();
        asm volatile ("sti; hlt; cli" ::: "memory");
    }
}

void ap_entry(void) {
    /* Which slot the BSP reserved for us before the SIPI.  It must be
     * published by the BSP rather than claimed with an atomic increment
     * of ap_online_count: the AP only gets here after the trampoline,
     * by which time the BSP has already set that counter to 1 (it does
     * so immediately before the start loop), so the increment handed
     * cpu_id 1 to every AP — they all trampled cpu_data[1], and with a
     * stale GS base they faulted before reaching the scheduler.
     * (audit finding R-07) */
    int cpu_id = (int)ap_boot_slot;
    uint64_t my_cr3;

    asm volatile ("mov %%cr3, %0" : "=r"(my_cr3));
    log_trace("AP: entered ap_entry slot=%d cr3=0x%x\n", cpu_id,
              (unsigned)my_cr3);

    if (cpu_id < 1 || cpu_id >= MAX_CPUS) {
        log_printf(LOG_LEVEL_ERR, "smp: AP got invalid slot=%d, halting\n", cpu_id);
        for (;;) asm volatile ("cli; hlt");
    }

    /* Initialize our cpu_data.
     *
     * The hardware LAPIC id comes from the value lapic_init() already
     * cached, not from a fresh LAPIC MMIO read: that read page-faulted
     * here on an AP (CR2=0xffff8000fee00020, from lapic_read_id) before
     * the AP could install its own IDT, turning into a double fault and
     * a triple fault that reset the machine.  The AP reaches
     * lapic_init() a few lines below anyway. */
    struct cpu_data *cpu = &cpu_data[cpu_id];
    /* FIXED (v4.7.0): do NOT memset the whole slot.  The BSP publishes
     * self/cpu_id/lapic_id for this CPU before the SIPI; wiping them threw
     * away the MADT LAPIC id and then re-read the *global* lapic id cache,
     * which holds whichever CPU last ran lapic_init() — the BSP.  Every AP
     * therefore advertised the BSP's LAPIC id, every IPI (including TLB
     * shootdown) was delivered to CPU 0, and no AP ever acknowledged a
     * shootdown: SMP boots wedged at 43% with "tlb: ACK timeout ...
     * ack=0" forever.  Field-by-field init also removes the window in
     * which the BSP's pre-published self pointer disappeared. */
    int my_lapic_id = cpu->lapic_id;
    if (my_lapic_id == 0) my_lapic_id = lapic_get_cached_id();
    cpu->self = cpu;  /* FIXED (v4.3.9): BOOT-02 — set self pointer at GS:0 */
    cpu->cpu_id = cpu_id;
    cpu->lapic_id = my_lapic_id;
    cpu->current_task = NULL;
    cpu->online = 0;
    cpu->mcs_depth = 0;
    cpu->kernel_stack = 0;
    cpu->user_rsp_save = 0;
    memset(cpu->gdt, 0, sizeof(cpu->gdt));
    memset(cpu->tss, 0, sizeof(cpu->tss));
    smp_set_gs_bases(cpu);

    /*
     * FIXED (v4.7.5): per-core SYSCALL/SYSRET and SSE enable.
     *
     * EFER, STAR, LSTAR, FMASK, CR0 and CR4 are all per-core registers, and
     * an AP comes out of INIT-SIPI with EFER.SCE = 0 and CR4.OSFXSR = 0
     * (the trampoline only sets CR4.PAE).  The first user syscall executed
     * on an AP therefore raised #UD and the task was killed with SIGILL
     * ("signal: terminating pid=2 on sig=4"), and the first fxrstor64 of a
     * context switch there would have done the same.  Mirror the BSP setup
     * from entry.S/syscall_init().
     */
    {
        extern void syscall_init_cpu(void);
        syscall_init_cpu();
        uint64_t cr0, cr4;
        asm volatile ("mov %%cr0, %0" : "=r"(cr0));
        cr0 = (cr0 & ~0x4ULL) | 0x2ULL;   /* EM=0, MP=1 */
        asm volatile ("mov %0, %%cr0" :: "r"(cr0) : "memory");
        asm volatile ("mov %%cr4, %0" : "=r"(cr4));
        cr4 |= 0x600ULL;                  /* OSFXSR | OSXMMEXCPT */
        /* SMEP/SMAP are CR4 bits too: enable them per core when supported,
         * otherwise a user task scheduled on this AP runs without the
         * ret2usr / user-page protections the BSP enabled. */
        {
            uint32_t eax = 7, ebx = 0, ecx = 0, edx = 0;
            asm volatile ("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                          : "0"(eax), "2"(ecx) : "memory");
            if (ebx & (1U << 7))  cr4 |= (1ULL << 20);   /* SMEP */
            if (ebx & (1U << 20)) cr4 |= (1ULL << 21);   /* SMAP */
        }
        asm volatile ("mov %0, %%cr4" :: "r"(cr4) : "memory");
        asm volatile ("fninit");
    }

    /* Set up our own GDT and TSS */
    smp_init_percpu(cpu_id);

    /* FIXED (v4.5.2): SMP-AP-IDT — install the kernel IDT before
     * enabling interrupts.
     *
     * Until now the AP kept the IDT the firmware left behind (in QEMU:
     * base 0, limit 0xffff — the real-mode IVT).  ap_entry() then did
     * `sti`, the first timer interrupt read a bogus gate out of that
     * table, and the resulting #GP escalated to #DF and a triple fault
     * that reset the machine.  QEMU showed exactly that:
     *     IDT=0000000000000000 0000ffff ... e=0102 (#GP, selector
     *     decoded from the IVT bytes) at the instruction after `sti`.
     * The BSP loads this IDT in irq_init(); the AP must load it too. */
    extern void load_idt(void);
    load_idt();

    /* Initialize LAPIC for this CPU (enables interrupts, sets SVR).
     * lapic_vbase is already mapped by the BSP; this just enables
     * the LAPIC for this specific CPU. */
    lapic_init();

    /* FIXED (v4.7.0): record the hardware id this CPU actually read, so
     * cpu_data[].lapic_id is authoritative (the pre-SIPI value comes from
     * the MADT and the global cache is only a fallback). */
    {
        int hw_lapic_id = (int)lapic_read_id();
        if (hw_lapic_id != 0 || my_lapic_id == 0) cpu->lapic_id = hw_lapic_id;
    }

    /* Initialize LAPIC timer for this CPU */
    lapic_timer_init(100);  /* 100 Hz */

    /*
     * FIXED (v4.6.0): RPT-§6.2 — publish liveness AFTER the IDT is loaded
     * and the LAPIC/timer are configured.  The BSP keys its "AP is online"
     * wait off ap_online_count and then sends IPI_RESCHED to every AP; when
     * the counter was bumped before load_idt(), the BSP could deliver that
     * IPI through the firmware's stale real-mode IDT (base 0/limit 0xffff)
     * → #GP → #DF → triple-fault reset (intermittent multi-core boot
     * resets).  cpu_data[i].online now also only becomes 1 once the CPU can
     * actually take an interrupt.
     */
    cpu->online = 1;
    __sync_fetch_and_add(&ap_online_count, 1);

    /* Enable interrupts */
    asm volatile ("sti" ::: "memory");

    log_printf(LOG_LEVEL_INFO, "smp: CPU %d (LAPIC id=%d) online\n",
               cpu_id, cpu->lapic_id);

    /* FIXED (v4.3.4): SMP-001 — AP cores now participate in per-CPU scheduling.
 * Previously AP cores spun in HLT after initialization and never
 * participated in scheduling.  Now each AP core runs its own idle
 * loop and participates in per-CPU run queue scheduling.
 *
 * Architecture:
 *   - Each CPU has its own per_cpu_rq[cpu_id] run queue
 *   - Tasks are created on CPU0 and distributed via IPI
 *   - Each CPU runs schedule() independently
 *   - Load balancing is simple: steal tasks from busiest CPU
 *
 * Enter the per-CPU idle loop — this CPU is now ready to schedule tasks */
    ap_idle_loop();
    /* NOTREACHED */
}

/* ================================================================
 * smp_init_percpu: Set up per-CPU GDT and TSS
 *
 * Each CPU needs its own GDT (because the TSS descriptor is per-CPU)
 * and its own TSS (for IST stack pointers).
 * ================================================================ */

/* ================================================================
 * AP-startup progress marker (trampoline page, offset 0x03D8)
 *
 * Written by the 16/32-bit trampoline as it climbs through real mode,
 * protected mode and long mode, then read by the BSP to see how far an
 * AP got.
 *
 * FIXED (v4.11.0): P2-10 — the marker used to be physical 0x4F4, which is
 * inside the BIOS Data Area (EBDA/low-memory firmware state).  Writing
 * there can corrupt firmware-owned data on real hardware and is outside the
 * trampoline block this kernel owns.  The marker now lives in the
 * trampoline page itself (TRAMPOLINE_ADDR + 0x03D8, the 8 spare bytes
 * between the AP stack-top field at 0x03D0 and the GS-base field at
 * 0x03E0), so the trampoline no longer touches firmware memory at all.
 *
 * The address is routed through a volatile integer before the dereference
 * for the same -Warray-bounds reason as before.
 * ================================================================ */
#define AP_MARKER_PHYS (TRAMPOLINE_ADDR + 0x03D8ULL)

static uint8_t ap_marker_get(void) {
    volatile uintptr_t a = (uintptr_t)AP_MARKER_PHYS;
    return *(volatile uint8_t *)a;
}

static void ap_marker_set(uint8_t v) {
    volatile uintptr_t a = (uintptr_t)AP_MARKER_PHYS;
    *(volatile uint8_t *)a = v;
}

static void smp_init_percpu(int cpu_id) {
    struct cpu_data *cpu = &cpu_data[cpu_id];

    /* DBG-MARKER-5: AP reached 64-bit C code (smp_init_percpu) */
    ap_marker_set(5);

    /* FIXED (v4.6.0): RPT-§8.3 — program this CPU's TSS before it is
     * loaded with `ltr`: RSP0 (ring-0 stack for privilege transitions),
     * IST1 (#DF), IST2 (NMI) and IST3 (#MC).  All four point into the
     * per-CPU stack block; the AP runs no user task today, but a
     * ring-3 interrupt (or any IST exception) must never load RSP=0.
     *
     * FIXED (v4.11.0): P1-3 — RSP0 gets its OWN 16 KiB stack.  It used to
     * share ap_ist_stacks[cpu_id][0] with IST1 (#DF), so a #DF raised while
     * an interrupt frame was being built on RSP0 overwrote that frame (and
     * 4 KiB was easy to overflow).  RSP0 is re-programmed per task by
     * schedule() once this CPU runs user code; this is the safe value for
     * the window before the first task switch. */
    tss_write64(cpu->tss, 0x04,
                (uint64_t)(uintptr_t)&ap_rsp0_stacks[cpu_id][0] +
                AP_RSP0_STACK_SIZE); /* RSP0 */
    tss_write64(cpu->tss, 0x24,
                (uint64_t)(uintptr_t)&ap_ist_stacks[cpu_id][0][0] + 4096); /* IST1 (#DF) */
    tss_write64(cpu->tss, 0x2C,
                (uint64_t)(uintptr_t)&ap_ist_stacks[cpu_id][1][0] + 4096); /* IST2 (NMI) */
    tss_write64(cpu->tss, 0x34,
                (uint64_t)(uintptr_t)&ap_ist_stacks[cpu_id][2][0] + 4096); /* IST3 (#MC) */

    /* Build per-CPU GDT (copy from kernel's GDT layout, but with our TSS) */
    /* Per-CPU GDT layout:
     *   0: null
     *   1: kernel code (64-bit, DPL=0)
     *   2: kernel data (64-bit, DPL=0)
     *   3: user data (64-bit, DPL=3)   ← FIXED v4.5.1 P0-SYSRET-SWAP
     *   4: user code (64-bit, DPL=3)
     *   5: TSS low (16 bytes for long mode TSS, split into 2 entries)
     *   6: TSS high
     */

    uint64_t *gdt = cpu->gdt;

    /* Entry 0: null */
    gdt[0] = 0;

    /* Entry 1: 64-bit kernel code (selector 0x08) */
    /* Base=0, Limit=0, L=1, D=0, P=1, DPL=0, S=1, Type=0xA */
    gdt[1] = 0x00209A0000000000ULL;

    /* Entry 2: 64-bit kernel data (selector 0x10) */
    gdt[2] = 0x0000920000000000ULL;

    /* Entry 3: 64-bit user data (selector 0x18)
     * FIXED (v4.5.1): P0-SYSRET-SWAP — data must sit 8 bytes below code
     * so SYSRET (CS=STAR+16, SS=STAR+8, STAR[63:48]=0x10) loads
     * CS=0x23 (user code) and SS=0x1B (user data). */
    gdt[3] = 0x0000F20000000000ULL;

    /* Entry 4: 64-bit user code (selector 0x20) */
    gdt[4] = 0x0020FA0000000000ULL;

    /* Entry 5 & 6: TSS (16 bytes)
     * TSS base = &cpu->tss[0], limit = 103 = 0x67
     * TSS descriptor format (low 8 bytes):
     *   [15:0]   = limit 15:0
     *   [23:16]  = base 15:0
     *   [31:24]  = base 23:16
     *   [39:32]  = base 31:24
     *   [43:40]  = type = 0x9 (available 64-bit TSS)
     *   [44]     = 0 (system)
     *   [45:46]  = DPL = 0
     *   [47]     = P = 1
     *   [51:48]  = limit 19:16
     *   [55:52]  = flags = 0
     *   [63:56]  = base 39:32
     */
    uint64_t tss_base = (uint64_t)(uintptr_t)cpu->tss;
    uint64_t tss_limit = 103;  /* sizeof(TSS) - 1 = 104 - 1 */

    gdt[5] = (tss_limit & 0xFFFF)
           | ((tss_base & 0xFFFF) << 16)
           | (((tss_base >> 16) & 0xFF) << 32)
           | (0x9ULL << 40)      /* type = 0x9 (available 64-bit TSS) */
           | (1ULL << 47)        /* P = 1 */
           | (((tss_limit >> 16) & 0xF) << 48)
           | (((tss_base >> 24) & 0xFF) << 56);

    gdt[6] = (tss_base >> 32);

    /* Load the per-CPU GDT using lgdt */
    struct {
        uint16_t limit;
        uint64_t base;
    } __attribute__((packed)) gdtr;

    gdtr.limit = (uint16_t)(sizeof(cpu->gdt) - 1);
    gdtr.base = (uint64_t)(uintptr_t)cpu->gdt;

    asm volatile (
        "lgdt %0\n"
        /* Reload segment registers.
         *
         * Do NOT load %gs here: in long mode loading a segment selector
         * also loads that descriptor's base, which would overwrite the
         * per-CPU GS base we programmed through IA32_GS_BASE.  Selector
         * 0x10 has base 0, so the AP's next `%gs:0` read went to address
         * zero — the real-mode IVT, still holding f000:ff53 — and the
         * lock/log path dereferenced that as a cpu_data pointer:
         *   #GP at `movslq 0x8(%rax)` with RAX=0xf000ff53f000ff53
         * (audit finding V-03: the AP died on its first console/log
         * write, tearing the system down with it).  GS is MSR-based on
         * x86_64; the selector value is irrelevant and must not be
         * reloaded. */
        "mov $0x10, %%ax\n"
        "mov %%ax, %%ds\n"
        "mov %%ax, %%es\n"
        "mov %%ax, %%fs\n"
        "mov %%ax, %%ss\n"
        /* Reload CS via far return */
        "pushq $0x08\n"
        "leaq 1f(%%rip), %%rax\n"
        "pushq %%rax\n"
        "lretq\n"
        "1:\n"
        :
        : "m"(gdtr)
        : "rax", "memory"
    );

    /* Belt and braces: re-program both GS-base MSRs so the per-CPU
     * pointer survives any earlier segment reload. */
    smp_set_gs_bases(cpu);

    /* Load TSS (selector = 5 * 8 = 0x28) */
    asm volatile ("ltr %%ax" :: "a"(0x28) : "memory");

    log_printf(LOG_LEVEL_DEBUG, "smp: CPU %d GDT+TSS initialized\n", cpu_id);
}

/* ================================================================
 * smp_init: Initialize SMP subsystem
 *
 * Called once by the BSP during kernel initialization.
 * Parses ACPI MADT to find all CPUs, sets up per-CPU data,
 * builds trampoline, and starts APs.
 * ================================================================ */

/*
 * smp_set_gs_bases: Program both GS-base MSRs for the current CPU.
 *
 *   IA32_GS_BASE        (0xC0000101) — GS base in user mode
 *   IA32_KERNEL_GS_BASE (0xC0000102) — GS base swapped in by swapgs
 *
 * Both are set to the per-CPU cpu_data so that GS-relative accesses
 * (this_cpu(), syscall.S's GS:200/GS:208, pf_handler.S's conditional
 * swapgs) work in every context.  swapgs therefore exchanges two
 * identical values — an effective no-op — which is what the rest of
 * the codebase assumes.
 *
 * FIXED (v4.5.0): P0-2 — The single-CPU paths only set IA32_GS_BASE,
 * leaving IA32_KERNEL_GS_BASE = 0 (from syscall_init).  The first
 * user syscall then swapped GS to 0 and page-faulted on the very
 * first GS-relative access.  All paths must set BOTH MSRs.
 */
static void smp_set_gs_bases(struct cpu_data *cpu) {
    uint64_t gs = (uint64_t)(uintptr_t)cpu;
    uint32_t lo = (uint32_t)(gs & 0xFFFFFFFF);
    uint32_t hi = (uint32_t)(gs >> 32);
    asm volatile (
        "mov $0xC0000101, %%ecx\n"
        "mov %0, %%eax\n"
        "mov %1, %%edx\n"
        "wrmsr\n"
        :: "r"(lo), "r"(hi) : "eax", "ecx", "edx", "memory"
    );
    asm volatile (
        "mov $0xC0000102, %%ecx\n"
        "mov %0, %%eax\n"
        "mov %1, %%edx\n"
        "wrmsr\n"
        :: "r"(lo), "r"(hi) : "eax", "ecx", "edx", "memory"
    );
    /* Only now is `%gs:0` guaranteed to point at a cpu_data.  See
     * gs_bases_live in mcs_lock.h: code must not dereference GS before
     * this flag is up.  Under UEFI the firmware leaves a non-zero GS
     * base behind, and an unconditional `%gs:0` read there dereferenced
     * firmware memory (audit finding V-04: #PF on a garbage pointer from
     * the lock path during early boot). */
    gs_bases_live = 1;
}

void smp_init(void *mb_info) {
    if (smp_initialized) return;
    /* FIXED (v4.5.1): MCS-004 — memset() must run BEFORE spin_lock().
     * It previously ran after the lock was taken, which wiped the
     * mcs_depth=1 that spin_lock() had just written on the BSP; the
     * matching spin_unlock() then computed a stale slot id and spun
     * forever waiting for a successor that never enqueued (first hit
     * in QEMU: "MCS LOCK PANIC: stage=2 lock_word=0x1 cpu=0 depth=0"). */
    memset(cpu_data, 0, sizeof(cpu_data));
    /*
     * FIXED (v4.7.5): republish the BSP's current task/stack immediately.
     *
     * The MCS lock derives its owner identity from cpu_data[0].current_task
     * while GS is not yet programmed (mcs_owner() falls back to the array
     * slot).  The memset above clears that slot, so locking smp_init_lock
     * with owner == NULL and then unlocking it after the BSP's identity was
     * published makes spin_unlock() look up a frame for a different owner —
     * the stage-7 "unbalanced unlock" panic that killed the first -smp 4
     * boot right after "4 CPUs participating in scheduling".  Restoring the
     * slot before the lock is taken keeps acquire and release consistent
     * (the restore is idempotent and runs again once GS is live).
     */
    sched_bsp_restore();
    spin_init(&smp_init_lock);
    spin_lock(&smp_init_lock);

    if (smp_initialized) {
        spin_unlock(&smp_init_lock);
        return;
    }

    log_printf(LOG_LEVEL_INFO, "smp: initializing SMP...\n");

    /* Initialize cpu_data array */
    num_cpus = 0;

    /* Get RSDP and MADT from the ACPI subsystem (acpi_init must be called first).
     * Also try to extract RSDP from Multiboot2 tags if acpi_init didn't find it. */
    struct rsdp_descriptor *rsdp = acpi_get_rsdp();

    if (!rsdp && mb_info) {
        /* Fallback: try Multiboot2 ACPI tags.
         * FIXED (v4.6.0): RPT-§6.2 — every tag is bounds-checked against
         * the Multiboot2 total size.  The old loop trusted tag->size: a
         * size of 0 never advanced `offset` (infinite loop) and an
         * over-long size walked off the mapped information block. */
        struct mb2_tag {
            uint32_t type;
            uint32_t size;
        };

        uint32_t *ptr = (uint32_t *)mb_info;
        uint32_t total_size = ptr[0];

        if (total_size >= 16 && total_size <= 0x100000u) {
            for (uint32_t offset = 8; offset + 8 <= total_size; ) {
                struct mb2_tag *tag = (struct mb2_tag *)((uint8_t *)mb_info + offset);
                if (tag->type == 0) break;
                if (tag->size < 8 || tag->size > total_size - offset) break;

                if ((tag->type == 14 || tag->type == 15) &&
                    tag->size >= 8 + 20 /* min RSDP v1 size */) {
                    rsdp = (struct rsdp_descriptor *)((uint8_t *)mb_info + offset + 8);
                    log_printf(LOG_LEVEL_INFO, "smp: found RSDP via Multiboot2 tag\n");
                    break;
                }

                uint32_t advance = (tag->size + 7u) & ~7u;
                if (advance == 0) break;   /* defensive: cannot loop forever */
                offset += advance;
            }
        }
    }

    if (!rsdp) {
        log_printf(LOG_LEVEL_INFO, "smp: no ACPI RSDP found, single-CPU mode\n");
        num_cpus = 1;
        cpu_data[0].cpu_id = 0;
        cpu_data[0].lapic_id = (int)lapic_read_id();
        cpu_data[0].online = 1;
        /*
         * FIXED (v4.7.6): do NOT clear current_task here.
         *
         * `current` is per-CPU (this_cpu()->current_task) since v4.7.5, and
         * MCS validates the unlock owner against it.  Clearing the field
         * between spin_lock(&smp_init_lock) and spin_unlock() made the
         * unlock see owner=NULL while the recorded frame owner was the real
         * task -> "MCS LOCK PANIC: stage=7".  UEFI boots took exactly this
         * path (no RSDP found), so both UEFI boot paths panicked at 40%
         * (audit v4.7.5 P0).  Re-publish the BSP identity instead.
         */
        smp_set_gs_bases(&cpu_data[0]);
        cpu_data[0].self = &cpu_data[0];
        sched_bsp_restore();
        smp_initialized = 1;
        spin_unlock(&smp_init_lock);
        return;
    }

    struct acpi_madt *madt = acpi_get_madt();
    /*
     * FIXED (v4.7.6): the RSDP usually arrives in a Multiboot2 tag under
     * GRUB-EFI, but acpi_init() only scans the legacy BIOS areas, so its
     * MADT cache stayed empty and a -smp 4 UEFI boot silently ran on one
     * CPU.  Adopt the RSDP we already have and parse the tables from it.
     */
    if (!madt && rsdp) {
        madt = acpi_adopt_rsdp(rsdp);
        if (madt) {
            log_printf(LOG_LEVEL_INFO, "smp: MADT adopted from the Multiboot2 RSDP\n");
        }
    }
    if (!madt) {
        log_printf(LOG_LEVEL_INFO, "smp: no MADT found, single-CPU mode\n");
        num_cpus = 1;
        cpu_data[0].cpu_id = 0;
        cpu_data[0].lapic_id = (int)lapic_read_id();
        cpu_data[0].online = 1;
        /*
         * FIXED (v4.7.6): do NOT clear current_task here.
         *
         * `current` is per-CPU (this_cpu()->current_task) since v4.7.5, and
         * MCS validates the unlock owner against it.  Clearing the field
         * between spin_lock(&smp_init_lock) and spin_unlock() made the
         * unlock see owner=NULL while the recorded frame owner was the real
         * task -> "MCS LOCK PANIC: stage=7".  UEFI boots took exactly this
         * path (no RSDP found), so both UEFI boot paths panicked at 40%
         * (audit v4.7.5 P0).  Re-publish the BSP identity instead.
         */
        smp_set_gs_bases(&cpu_data[0]);
        cpu_data[0].self = &cpu_data[0];
        sched_bsp_restore();
        smp_initialized = 1;
        spin_unlock(&smp_init_lock);
        return;
    }

    uint64_t ioapic_base = 0;

    log_printf(LOG_LEVEL_INFO, "smp: MADT at %p, LAPIC base=0x%x\n",
               (void *)madt, madt->lapic_address);

    /* Parse MADT entries.
     * FIXED (v4.6.0): RPT-§6.2 — bound every entry against the table end
     * and require a plausible entry length.  A firmware/malicious MADT with
     * length=0 previously made `entry += hdr->length` loop forever, and an
     * over-long length walked outside the mapped summary. */
    int lapic_count = 0;
    int apic_ids[MAX_CPUS];
    uint8_t *entry = (uint8_t *)madt->entries;
    uint32_t madt_len = madt->h.length;
    if (madt_len < sizeof(struct acpi_sdt_header) + 8) madt_len = 0;
    if (madt_len > 0x100000u) madt_len = 0;
    uint8_t *madt_end = (uint8_t *)madt + madt_len;

    while (madt_len != 0 && (uintptr_t)entry + sizeof(struct madt_entry_hdr) <= (uintptr_t)madt_end) {
        struct madt_entry_hdr *hdr = (struct madt_entry_hdr *)entry;
        uint32_t remaining = (uint32_t)(madt_end - entry);
        if (hdr->length < sizeof(struct madt_entry_hdr)) break;
        if (hdr->length > remaining) break;

        if (hdr->type == ACPI_MADT_TYPE_LAPIC) {
            if (hdr->length < sizeof(struct madt_lapic_entry)) {
                entry += hdr->length;
                continue;
            }
            struct madt_lapic_entry *lapic = (struct madt_lapic_entry *)entry;
            /* Check if enabled (flags bit 0) or if it's the BSP */
            if ((lapic->flags & 1) || lapic_count == 0) {
                if (lapic_count < MAX_CPUS) {
                    apic_ids[lapic_count] = (int)lapic->apic_id;
                    /* Initialize cpu_data */
                    cpu_data[lapic_count].cpu_id = lapic_count;
                    cpu_data[lapic_count].lapic_id = (int)lapic->apic_id;
                    /* FIXED (v4.7.5): do NOT clear current_task here.
                     * The memset above already zeroed the array, and sched_bsp_restore()
                     * published CPU 0's running task before this loop ran.  Wiping the
                     * BSP slot again made the owner recorded by smp_init_lock's spin_lock
                     * differ from the owner seen by its spin_unlock (stage-7 panic). */
                    cpu_data[lapic_count].online = 0;
                    log_printf(LOG_LEVEL_INFO, "smp: found CPU %d (LAPIC id=%d, flags=0x%x)\n",
                               lapic_count, lapic->apic_id, lapic->flags);
                    lapic_count++;
                }
            }
        } else if (hdr->type == ACPI_MADT_TYPE_IOAPIC) {
            if (hdr->length >= sizeof(struct madt_ioapic_entry)) {
                struct madt_ioapic_entry *ioapic = (struct madt_ioapic_entry *)entry;
                ioapic_base = ioapic->ioapic_address;
                log_printf(LOG_LEVEL_INFO, "smp: found IOAPIC id=%d at 0x%x\n",
                           ioapic->ioapic_id, ioapic->ioapic_address);
            }
        }

        entry += hdr->length;
    }

    num_cpus = lapic_count;
    if (num_cpus == 0) {
        log_printf(LOG_LEVEL_INFO, "smp: no APs found, single-CPU mode\n");
        num_cpus = 1;
        cpu_data[0].cpu_id = 0;
        cpu_data[0].lapic_id = (int)lapic_read_id();
        cpu_data[0].online = 1;
    }

    log_printf(LOG_LEVEL_INFO, "smp: detected %d CPU(s)\n", num_cpus);

    /* FIXED (v4.3.9): RUN-05 — Always initialize I/O APIC, even in single-CPU mode.
     * I/O APIC is needed for IRQ routing (e.g., keyboard IRQ) even with 1 CPU. */
    if (ioapic_base) {
        ioapic_init(ioapic_base);
    } else {
        log_printf(LOG_LEVEL_WARN, "IOAPIC: no I/O APIC found, using PIC fallback\n");
    }

    /* If only one CPU, we're done */
    if (num_cpus <= 1) {
        cpu_data[0].online = 1;
        /* FIXED (v4.3.9): BOOT-02 — Initialize GS base in single-CPU mode
         * FIXED (v4.5.0): P0-2 — also set IA32_KERNEL_GS_BASE (both MSRs) */
        smp_set_gs_bases(&cpu_data[0]);
        cpu_data[0].self = &cpu_data[0];
        /* FIXED (v4.7.6): re-publish the BSP identity once GS is live (the
         * scheduler reads it through GS from now on). */
        sched_bsp_restore();
        smp_initialized = 1;
        spin_unlock(&smp_init_lock);
        return;
    }

    /* Build trampoline code at 0x8000 */
    /* FIXED (v4.3.0): NEW-28 TRAMPOLINE-ADDR — AP trampoline at 0x8000
     * must be below 1MB and not conflict with kernel (loaded at 0x100000).
     * This is guaranteed by the linker script and real-mode addressing. */
    uint64_t pml4 = get_kernel_cr3();

    /* FIXED (v4.5.2): SMP-APSTACK-PERCPU — one stack per AP.
     *
     * This used to allocate a single stack once and give every AP the
     * same RSP.  With -smp 2 the second core merely clobbered a halted
     * core's stack, but with -smp 8 the APs tore each other's frames
     * apart and the boot wedged as soon as AP 2 started (observed:
     * "AP: entered ap_entry slot=2" then silence).  Each AP now gets its
     * own allocation, published in the trampoline immediately before its
     * SIPI, exactly like ap_boot_slot and ap_gs_base. */
    for (int i = 1; i < num_cpus && i < MAX_CPUS; i++) {
        if (ap_stack_tops[i] == 0) {
            void *pages = alloc_pages(2);            /* 16 KiB */
            if (!pages) {
                log_printf(LOG_LEVEL_ERR, "smp: no stack for CPU %d\n", i);
                continue;
            }
            ap_stack_tops[i] = (uint64_t)(uintptr_t)pages + AP_STACK_SIZE;
        }
    }

    build_trampoline(pml4);

    /* Write the 64-bit entry point address to the trampoline data field */
    /* 0x83F0 already contains the PML4 pointer. We need to put the
     * ap_entry address at 0x83F0 too (it replaces the PML4 which is
     * already in the 32-bit code's load path). Wait — the 32-bit code
     * reads 0x83F0 for PML4, and the 64-bit code reads 0x83F0 for
     * the entry point. Since the 32-bit code runs first, we need to
     * keep PML4 at 0x83F0. After the 32-bit code loads CR3, the
     * 64-bit code reads 0x83F0 for the entry point.
     *
     * But the 64-bit code is at 0x8200 and reads from 0x83F0 using
     * movabs. After the 32-bit code loads CR3 and enables paging,
     * the 64-bit code will read from 0x83F0 (which is still identity-mapped).
     * So we need to write the entry point BEFORE the 32-bit code runs,
     * but the 32-bit code needs the PML4 at 0x83F0 too.
     *
     * Solution: Use a different offset for entry point. Let's put
     * the entry point at 0x83E8 instead, and update the 64-bit code.
     * Actually, let's restructure: the 32-bit code loads PML4 from 0x83F0.
     * Then the 64-bit code reads the entry point from 0x83F8.
     * We need to update the trampoline to read from 0x83F8 instead.
     *
     * Actually, the simplest fix: the 32-bit code reads PML4 from 0x83F0,
     * then the 64-bit code can read the entry point from 0x83F8.
     * We need to change the movabs address in the 64-bit code from 0x83F0 to 0x83F8.
     */

    /* Fix the 64-bit trampoline code to read from 0x83E8 instead of 0x83F0 */
    /* The 64-bit code at offset 0x0200 has: 48 A1 [8 bytes] FF E0 */
    /* Change the address bytes from 0x83F0 to 0x83E8 */
    uint8_t *tramp = (uint8_t *)TRAMPOLINE_ADDR;
    if (tramp[0x0200] == 0x48 && tramp[0x0201] == 0xA1) {
        tramp[0x0202] = 0xE8;  /* was 0xF0, change to 0x83E8 */
        /* 0x83E8 = E8 83 00 00 00 00 00 00 (little-endian) */
    }

    /* Write the ap_entry address at 0x83E8 (not overlapping with GDT descriptor at 0x83F8) */
    *(uint64_t *)(tramp + 0x03E8) = (uint64_t)(uintptr_t)&ap_entry;

    log_printf(LOG_LEVEL_INFO, "smp: ap_entry stored at 0x83E8 = 0x%llx\n",
               (unsigned long long)(uintptr_t)&ap_entry);

    /* Mark BSP as online */
    cpu_data[0].online = 1;
    ap_online_count = 1;  /* BSP is already online */

    /* Set GS base for BSP */
    cpu_data[0].self = &cpu_data[0];  /* FIXED (v4.3.9): BOOT-02 — set self pointer at GS:0 */
    smp_set_gs_bases(&cpu_data[0]);
    sched_bsp_restore();  /* FIXED (v4.7.5): idempotent; re-publish after GS */

    /*
     * FIXED (v4.7.4): create every CPU's idle task here, on the BSP, before
     * any AP starts.  Doing it from the AP itself deadlocked the TLB
     * shootdown protocol (sched_create_idle -> kernel_stack_guard ->
     * unmap_page -> smp_tlb_shootdown waiting for APs that were all doing
     * the same thing), which showed up as "tlb: mailbox busy" / "ACK timeout"
     * storms on the first -smp 4 boot.
     */
    for (int i = 1; i < num_cpus && i < MAX_CPUS; i++) {
        if (!sched_idle_task(i) && !sched_create_idle(i)) {
            log_printf(LOG_LEVEL_ERR, "smp: cannot create idle task for CPU %d\n", i);
        }
    }

    /* Start each AP */
    for (int i = 1; i < num_cpus; i++) {
        log_printf(LOG_LEVEL_INFO, "smp: starting CPU %d (LAPIC id=%d)...\n",
                   i, apic_ids[i]);

        g_apic_step = 10;
        ap_marker_set(0);
        /* Publish this AP's slot and its future GS base *before* the
         * SIPI: the AP programs IA32_GS_BASE from 0x83E0 as its very
         * first action in long mode, and reads ap_boot_slot to know
         * which cpu_data[] entry is its own. */
        ap_boot_slot = (uint32_t)i;
        ap_gs_base = (uint64_t)(uintptr_t)&cpu_data[i];

        /* FIXED (v4.5.2): SMP-CPUID-EARLY — make the AP identifiable as
         * soon as its GS base is live.
         *
         * mcs_lock_cpu_id() only trusts GS when the pointed-to cpu_data
         * has self == &itself.  Until ap_entry set that field, every lock
         * the AP took was attributed to CPU 0: it pushed frames onto
         * CPU 0's holder stack and bumped CPU 0's mcs_depth, corrupting
         * the BSP's lock bookkeeping.  The visible symptom was
         *   MCS LOCK PANIC: stage=5 lock=console_out_lock ... cpu=0 depth=1
         * on the AP's very first console write (stage 5 = "recursion
         * detected for a lock whose word is free", i.e. a bookkeeping
         * mismatch rather than a real deadlock).
         * Pre-initialising the slot from the BSP removes the window. */
        cpu_data[i].self = &cpu_data[i];
        cpu_data[i].cpu_id = i;
        cpu_data[i].online = 0;
        cpu_data[i].mcs_depth = 0;

        /* Publish this AP's own stack top (see SMP-APSTACK-PERCPU). */
        ap_stack_top = ap_stack_tops[i];
        if (ap_stack_top == 0) {
            log_printf(LOG_LEVEL_ERR, "smp: CPU %d has no stack, skipping\n", i);
            continue;
        }
        *(uint64_t *)((uint8_t *)TRAMPOLINE_ADDR + 0x03D0) = ap_stack_top;

        *(uint64_t *)((uint8_t *)TRAMPOLINE_ADDR + 0x03E0) = ap_gs_base;
        log_trace("SMPS: ap_boot_slot=%d gs_base=0x%x stack=0x%x\n",
                  i, (unsigned)ap_gs_base, (unsigned)ap_stack_top);
        lapic_start_ap(apic_ids[i], (uint32_t)TRAMPOLINE_ADDR);
        g_apic_step = 11;
        log_trace("SMPS: lapic_start_ap returned, marker=0x%x\n",
                  (unsigned)ap_marker_get());
        log_printf(LOG_LEVEL_INFO, "smp: lapic_start_ap returned (step=%d)\n", g_apic_step);

        /* Wait for AP to come online (with timeout).
         * FIXED (v4.3.0): NEW-27 AP-TIMEOUT — timeout prevents infinite
         * hang if AP never starts.
         * FIXED (v4.11.0): P2-6 — 10,000 (a debug leftover from
         * v4.10.x, originally 1,000,000) is far too short under TCG or on a
         * slow machine: the AP has to climb the real-mode/protected-mode/
         * long-mode trampoline and initialise its LAPIC/IDT first, so a
         * healthy but slow AP could be misreported as "failed to start".
         * Restore the 1,000,000-iteration budget (still bounded, so a truly
         * dead AP only delays boot instead of hanging it). */
        int timeout = 1000000;  /* bounded; was reduced to 10000 for debug */
        while (ap_online_count <= (uint32_t)i && timeout > 0) {
            timeout--;
            /* Small delay */
            for (volatile int d = 0; d < 1000; d++) {
                asm volatile ("" ::: "memory");
            }
            if (timeout == 5000) {
                g_apic_step = 12;
                log_printf(LOG_LEVEL_INFO, "smp: online-wait halfway, marker=0x%x\n",
                           ap_marker_get());
            }
        }
        g_apic_step = 13;
        log_printf(LOG_LEVEL_INFO, "smp: online-wait done, count=%u marker=0x%x\n",
                   (unsigned int)ap_online_count, ap_marker_get());

        if (timeout <= 0) {
            log_printf(LOG_LEVEL_WARN, "smp: CPU %d failed to start (timeout)\n", i);
            log_printf(LOG_LEVEL_WARN,
                       "smp: trampoline phase marker at 0x%llx = %d\n",
                       (unsigned long long)AP_MARKER_PHYS, ap_marker_get());
        }
    }

    log_printf(LOG_LEVEL_INFO, "smp: %d CPU(s) online\n", (int)ap_online_count);

    smp_sched_ready = 1;  /* Allow GS-based current_cpu_id() */

    /*
     * FIXED (v4.7.5): enable real AP scheduling and pull-based balancing
     * when more than one CPU is online.  create_task() then spreads new
     * tasks over the online CPUs, task_wakeup() enqueues on the owner's
     * queue with an IPI, and every CPU that is about to go idle may steal
     * one READY task from a busier queue (smp_schedule from schedule()).
     */
    if (ap_online_count > 1) {
        smp_ap_sched_enabled = 1;
        smp_balance_enabled = 1;
    }

    /* FIXED (v4.7.4): APs really do enter the scheduler loop now; the IPI
     * only kicks them out of `hlt` so they re-enter schedule(). */
    if (smp_ap_sched_enabled) {
        for (int i = 1; i < num_cpus; i++) {
            smp_send_ipi(i, IPI_RESCHED_VECTOR);
            log_printf(LOG_LEVEL_INFO, "smp: CPU %d started scheduling\n", i);
        }
    } else {
        log_printf(LOG_LEVEL_INFO,
                   "smp: single CPU online, AP scheduling not needed\n");
    }

    smp_initialized = 1;  /* FIXED (v4.3.4): SMP-001 */
    log_printf(LOG_LEVEL_INFO, "smp: %d CPUs participating in scheduling\n",
               num_cpus);
    spin_unlock(&smp_init_lock);
}

/* ================================================================
 * get_cpu_count: Return the number of detected CPUs
 * ================================================================ */

int get_cpu_count(void) {
    return num_cpus;
}

/* ================================================================
 * smp_send_ipi: Send an IPI to a specific CPU
 * ================================================================ */

void smp_send_ipi(int cpu_id, int vector) {
    if (cpu_id < 0 || cpu_id >= num_cpus) return;
    if (!cpu_data[cpu_id].online) return;

    int lapic_id = cpu_data[cpu_id].lapic_id;
    lapic_send_ipi(lapic_id, vector);

    /*
     * Memory fence: ensure the ICR write is globally visible before
     * the caller proceeds.  Without this, a subsequent write to shared
     * memory (e.g. a TLB shootdown flag) could be reordered ahead of
     * the IPI delivery on weakly-ordered architectures or by the CPU
     * store buffer.  __sync_synchronize() emits a full memory barrier.
     */
    __sync_synchronize();
}

/* ================================================================
 * FIXED (v4.6.0): RPT-§4.4 — real TLB shootdown protocol.
 *
 * The previous implementation sent an IPI that carried no address at all:
 * the remote handler read a file-static `shootdown_vaddr` in irq.c that was
 * never written, so every cross-CPU invalidation was a no-op (14+ call
 * sites in pagetable.c/swap.c relied on it, including "invalidate before
 * freeing").  The address is now delivered through a per-CPU mailbox:
 *
 *   sender:  acquire mailbox CPU i (busy CAS)
 *            publish vaddr/flags  --release barrier-->  gen[i]++
 *            send IPI_TLB_VECTOR to i
 *            (repeat for every online target; invalidate locally)
 *            wait until ack[i] == gen[i] (with a bounded timeout)
 *            release mailbox i
 *
 *   remote:  smp_tlb_handle_ipi() (irq.c): read gen, invlpg (or reload
 *            CR3 for the all-flush variant), publish ack = gen, EOI.
 *            It takes NO lock, so it can always run and acknowledge even
 *            when the sending CPU is spinning with locks held.
 *
 * Deadlock safety: the sender keeps interrupts disabled while waiting for
 * the ACKs (v4.14.0: forcing them on while pt_lock is held was a same-CPU
 * IRQ re-entry hole) and polls its own mailbox with smp_tlb_handle_ipi()
 * instead, so a symmetric shootdown from the target CPU can still be
 * acknowledged.  The remote handler never acquires the mailbox spin or any
 * other lock, and every wait is bounded: if a target is wedged the sender
 * gives up (and logs) instead of hanging the whole machine.
 * ================================================================ */

/* One mailbox per target CPU.  64-byte stride: no false sharing between
 * the sender waiting on one mailbox and a remote CPU acking another. */
struct tlb_mailbox {
    volatile uint64_t vaddr;
    volatile uint32_t flags;     /* bit0: full flush */
    volatile uint32_t gen;       /* request generation */
    volatile uint32_t ack;       /* generation the target has processed */
    volatile uint32_t busy;      /* sender serialisation for this target */
    uint8_t _pad[40];
} __attribute__((aligned(64)));

static struct tlb_mailbox tlb_mbox[MAX_CPUS];
#define TLB_FLAG_ALL      1u
/*
 * FIXED (v4.11.0): P0-5 — the busy-acquire budget is now the same order of
 * magnitude as the ACK budget.  An in-flight request only holds a mailbox
 * for the duration of one remote flush plus its own ACK wait, so giving up
 * after ~1/10 of the ACK budget was far too eager: two CPUs doing page-table
 * work could occupy each other's mailboxes for a moment and the loser
 * silently skipped the invalidation (audit finding: "mailbox CPU N busy,
 * skip").  A skipped target can never be confirmed, so it now also feeds the
 * deferred-free queue instead of freeing the page.
 */
#define TLB_BUSY_SPINS    20000000u  /* same order as TLB_ACK_SPINS */
#define TLB_ACK_SPINS     20000000u  /* bounded wait so a wedged CPU cannot hang us */

/*
 * FIXED (v4.11.0): P0-5 — highest request generation this CPU is known to
 * have executed as a FULL TLB flush.  A full flush is a superset of any
 * single-page invalidation, so it also retires every deferred page whose
 * failed request targeted this CPU with an older generation.
 *
 * Written in two places:
 *   - the remote IPI handler, after it actually performed the flush (this
 *     also covers a late ACK of a request the sender already abandoned);
 *   - the sender, after it observed the ACK (covers a handler that ran
 *     before this bookkeeping existed in the sender path).
 */
static volatile uint32_t tlb_full_gen[MAX_CPUS];

static int tlb_mbox_acquire(int cpu) {
    uint32_t spins = 0;
    while (__sync_lock_test_and_set(&tlb_mbox[cpu].busy, 1u)) {
        asm volatile ("pause" ::: "memory");
        if (++spins > TLB_BUSY_SPINS) return -1;
    }
    return 0;
}

static void tlb_mbox_release(int cpu) {
    __sync_lock_test_and_set(&tlb_mbox[cpu].busy, 0u);
}

static void tlb_flush_local(int all, uint64_t vaddr) {
    if (all) {
        asm volatile (
            "mov %%cr3, %%rax\n\t"
            "mov %%rax, %%cr3\n\t"
            ::: "rax", "memory"
        );
    } else {
        if (vaddr) asm volatile ("invlpg (%0)" :: "r"(vaddr) : "memory");
    }
}

/*
 * smp_tlb_fullflush_gen: newest FULL TLB flush this CPU is known to have
 * executed (see the tlb_full_gen comment above).  Read by the deferred-free
 * drain in the page-table layer.
 */
uint32_t smp_tlb_fullflush_gen(int cpu) {
    if (cpu < 0 || cpu >= MAX_CPUS) return 0;
    return __atomic_load_n(&tlb_full_gen[cpu], __ATOMIC_ACQUIRE);
}

/*
 * Common implementation of both public entry points.  @all: flush the whole
 * TLB on every CPU; otherwise invalidate the single page @vaddr.
 * @vaddr == 0 means "nothing to do locally" for the single-page case.
 * @fail (optional): receives the set of CPUs whose invalidation could not be
 * confirmed plus the generation a later full flush must reach for each.
 * Returns 0 when every online target confirmed the invalidation, -1
 * otherwise.
 */
static int tlb_shootdown_common(int all, uint64_t vaddr,
                                struct tlb_flush_fail *fail) {
    int my_cpu = smp_get_cpu_id();
    if (my_cpu < 0 || my_cpu >= MAX_CPUS) my_cpu = 0;

    if (fail) {
        fail->mask = 0;
        for (int c = 0; c < TLB_FLUSH_FAIL_MAX_CPUS; c++) fail->gen[c] = 0;
    }

    if (num_cpus <= 1) {
        tlb_flush_local(all, vaddr);
        return 0;
    }

    int targets = 0;
    int unconfirmed = 0;
    int cpus[MAX_CPUS];
    uint32_t gens[MAX_CPUS];
    int was_all[MAX_CPUS];

    /* Publish requests and send IPIs with interrupts disabled so this CPU
     * cannot be preempted between the mailbox write and the IPI. */
    uint64_t flags = irq_save();
    for (int i = 0; i < num_cpus && i < MAX_CPUS; i++) {
        if (i == my_cpu) continue;
        if (!cpu_data[i].online) continue;
        if (tlb_mbox_acquire(i) != 0) {
            /*
             * Another shootdown has been in flight on that target for an
             * implausibly long time (the budget now matches the ACK budget):
             * skip it rather than deadlock, but mark the target UNCONFIRMED —
             * the caller must not release a page on the strength of this
             * call.  The in-flight request has generation g and was
             * published before this CPU needed the invalidation, and it may
             * already have been executed earlier; only a strictly newer FULL
             * flush proves the target re-executed the invalidation after our
             * need, hence g + 1.
             */
            uint32_t g = __atomic_load_n(&tlb_mbox[i].gen, __ATOMIC_ACQUIRE);
            if (fail) {
                fail->mask |= (1u << i);
                fail->gen[i] = g + 1u;
            }
            unconfirmed = 1;
            log_printf(LOG_LEVEL_WARN, "tlb: mailbox CPU %d busy, skip\n", i);
            continue;
        }
        tlb_mbox[i].vaddr = vaddr;
        tlb_mbox[i].flags = all ? TLB_FLAG_ALL : 0u;
        __sync_synchronize();                    /* publish before gen */
        gens[targets] = __sync_add_and_fetch(&tlb_mbox[i].gen, 1u);
        was_all[targets] = all;
        cpus[targets] = i;
        targets++;
        smp_send_ipi(i, IPI_TLB_VECTOR);
    }
    /* Local invalidation happens before waiting for the ACKs.  It runs even
     * when every mailbox acquisition failed above, so this CPU's own view is
     * never stale. */
    tlb_flush_local(all, vaddr);

    /*
     * FIXED (v4.14.0): audit P1 (TLB ACK wait / pt_lock IRQ re-entry).
     *
     * v4.7.5 used to force interrupts ON here (`sti`) to let this CPU service
     * other CPUs' TLB IPIs.  That opened a same-CPU re-entry hole: the caller
     * (page-table layer) enters with pt_lock held and IF=0, and an IRQ taken
     * in this window runs on the same `current` task.  The MCS lock identifies
     * the holder by task, so a handler that reaches map_page()/unmap_page()/
     * pagetable_* (for example an allocation that takes the swap-out path
     * under memory pressure) is treated as a *recursive* pt_lock acquisition
     * and walks straight into the critical section this CPU is still inside.
     * This is the same failure mechanism as the v4.12.0 buddy_lock fix, just
     * in the opposite direction.
     *
     * Interrupts now stay DISABLED for the whole ACK wait, so no IRQ can
     * re-enter the page-table code.  What the forced-sti window was actually
     * needed for — two CPUs in tlb_shootdown_common() each waiting for the
     * other's ACK — is preserved by polling our own mailbox from the wait
     * loop: smp_tlb_handle_ipi() takes no lock and only performs invlpg/CR3
     * reload plus the ack store, so it is safe to call with pt_lock held.
     * Other IPIs are asynchronous and remain pending until the caller
     * restores its interrupt flag (irq_restore(caller_flags) below).
     *
     * A target that is genuinely not servicing interrupts still hits the
     * bounded retry / give-up path; v4.11.0's P0-5 deferred-release protocol
     * then keeps any page whose invalidation was not confirmed out of the
     * buddy allocator instead of freeing a possibly still-translated page.
     */
    uint64_t caller_flags = flags;

    /* Answer any TLB request addressed to this CPU before spinning. */
    smp_tlb_handle_ipi();

    for (int k = 0; k < targets; k++) {
        int cpu = cpus[k];
        uint32_t spins = 0;
        int retry = 0;
        int gave_up = 0;
        while (__atomic_load_n(&tlb_mbox[cpu].ack, __ATOMIC_ACQUIRE) != gens[k]) {
            asm volatile ("pause" ::: "memory");
            ++spins;
            /* FIXED (v4.14.0): audit P1 — with interrupts kept off, poll our
             * own mailbox so a peer waiting for our ACK can make progress.
             * Every 256 pauses keeps the poll cheap while making a symmetric
             * shootdown resolve in well under a microsecond. */
            if ((spins & 0xFFu) == 0) smp_tlb_handle_ipi();
            if (spins > TLB_ACK_SPINS) {
                /*
                 * FIXED (v4.10.1): when a target fails to ACK, say what it
                 * was doing.  The v4.10.0 acceptance runs could show
                 * "CPU N never acknowledged a full flush" without any clue
                 * whether the target was wedged in a lock or simply deaf;
                 * the per-CPU current task and the MCS lock breadcrumbs
                 * (mcs_dbg_last_lock/op) make the difference visible in the
                 * boot log and in the saved transcripts.
                 */
                struct task_struct *tgt = cpu_data[cpu].current_task;
                int tgt_pid = tgt ? (int)tgt->pid : -1;
                int tgt_state = tgt ? (int)tgt->state : -1;
                unsigned tgt_depth = (unsigned)cpu_data[cpu].mcs_depth;
                void *tgt_lock = (void *)(uintptr_t)mcs_dbg_last_lock[cpu];
                unsigned tgt_op = (unsigned)mcs_dbg_last_op[cpu];
                /*
                 * FIXED (v4.7.2): do not simply walk away on a lost ACK.
                 * The target then keeps a stale translation and may read a
                 * page that has already been unmapped and reused (privilege
                 * violation, not just corruption).  Re-issue the request as
                 * a full flush — a full invalidation is always a superset of
                 * the page request — and only give up after three attempts,
                 * loudly (audit S-C4).
                 */
                if (retry < 2) {
                    retry++;
                    log_printf(LOG_LEVEL_WARN,
                               "tlb: ACK timeout from CPU %d (sender CPU %d, "
                               "gen=%u ack=%u), retrying as full flush (%d/2) "
                               "[target: online=%d pid=%d state=%d "
                               "mcs_depth=%u last_lock=%p last_op=%u]\n",
                               cpu, my_cpu, (unsigned)gens[k],
                               (unsigned)tlb_mbox[cpu].ack, retry,
                               (int)cpu_data[cpu].online, tgt_pid, tgt_state,
                               tgt_depth, tgt_lock, tgt_op);
                    tlb_mbox[cpu].vaddr = 0;
                    tlb_mbox[cpu].flags = TLB_FLAG_ALL;
                    was_all[k] = 1;      /* retries are always full flushes */
                    __sync_synchronize();
                    gens[k] = __sync_add_and_fetch(&tlb_mbox[cpu].gen, 1u);
                    smp_send_ipi(cpu, IPI_TLB_VECTOR);
                    spins = 0;
                    continue;
                }
                log_printf(LOG_LEVEL_ERR,
                           "tlb: CPU %d never acknowledged a full flush "
                           "(sender CPU %d, gen=%u ack=%u) — its TLB may be "
                           "stale [target: online=%d pid=%d state=%d "
                           "mcs_depth=%u last_lock=%p last_op=%u]\n",
                           cpu, my_cpu, (unsigned)gens[k],
                           (unsigned)tlb_mbox[cpu].ack,
                           (int)cpu_data[cpu].online, tgt_pid, tgt_state,
                           tgt_depth, tgt_lock, tgt_op);
                /*
                 * FIXED (v4.10.1): dump the target's held MCS frames too.
                 * The "mcs_depth=1 while waiting for pt_lock" case is a
                 * lock-order window between a page-table critical section and
                 * another subsystem lock; the caller addresses identify the
                 * exact nested acquisition so it can be reordered instead of
                 * only waited out.
                 */
                {
                    uint32_t used = __atomic_load_n(&mcs_slot_used[cpu],
                                                    __ATOMIC_ACQUIRE);
                    int printed = 0;
                    for (int si = 0; si < MCS_SLOTS_PER_CPU; si++) {
                        if (!(used & (1u << si))) continue;
                        /* FIXED (v4.12.0): §11.2 — suppress the all-zero line.
                         * mcs_slot_alloc() now publishes lock/caller before the
                         * used bit, so a fully-zero frame can no longer be a
                         * normal transient; if one is seen it is a real
                         * corruption report, not breadcrumb noise.  Mapping
                         * the slot index to its node also tells the reader
                         * whether it was still queued or already handed over. */
                        if (mcs_holders[cpu][si].lock == 0 &&
                            mcs_holders[cpu][si].caller == 0) continue;
                        log_printf(LOG_LEVEL_ERR,
                                   "tlb:  target CPU %d slot %d holds lock %p "
                                   "(caller %p, enqueued=%u)\n",
                                   cpu, si,
                                   (void *)(uintptr_t)mcs_holders[cpu][si].lock,
                                   mcs_holders[cpu][si].caller,
                                   (unsigned)mcs_holders[cpu][si].enqueued);
                        printed = 1;
                    }
                    if (!printed) {
                        int nslots = 0;
                        for (uint32_t m = used; m; m >>= 1) nslots += (int)(m & 1u);
                        log_printf(LOG_LEVEL_ERR,
                                   "tlb:  target CPU %d has %d holder slot(s) "
                                   "but none identify a lock (frames being "
                                   "released)\n",
                                   cpu, nslots);
                    }
                }
                /*
                 * FIXED (v4.11.0): P0-5 — record the give-up.  The last
                 * request published to this target was a FULL flush with
                 * generation gens[k]; if the target ever executes it (its
                 * ACK may simply be late) the remote handler publishes
                 * tlb_full_gen = gens[k], which retires the deferred page.
                 * A later full flush with a newer generation also retires it.
                 */
                if (fail) {
                    fail->mask |= (1u << cpu);
                    fail->gen[cpu] = gens[k];
                }
                unconfirmed = 1;
                gave_up = 1;
                break;
            }
        }
        if (!gave_up) {
            /*
             * FIXED (v4.11.0): P0-5 — remember that this CPU completed a
             * FULL flush at this generation, so deferred pages that were
             * waiting on an older full-flush request can be released.
             */
            if (was_all[k]) {
                __atomic_store_n(&tlb_full_gen[cpu], gens[k], __ATOMIC_RELEASE);
            }
        }
        tlb_mbox_release(cpu);
    }

    /*
     * FIXED (v4.11.0): P0-5 — retry deferred page releases.
     *
     * A confirmed full flush obviously retires entries for that CPU.  But a
     * target can also execute an abandoned FULL-flush request LATE: its IPI
     * handler publishes tlb_full_gen then, yet no sender observes that ACK,
     * so a "drain only when this call confirmed a full flush" rule would
     * leave those entries queued indefinitely (bounded leak; never a UAF).
     * tlb_shootdown_common() runs in task context with no mailbox held, so
     * it is a safe place to retry: the drain is O(queue length) and the
     * queue is almost always empty.
     */
    pagetable_tlb_deferred_drain();

    /* Restore the caller's original interrupt state. */
    irq_restore(caller_flags);
    return unconfirmed ? -1 : 0;
}

/*
 * smp_tlb_shootdown: Invalidate one page on every online CPU.
 *
 * FIXED (v4.11.0): P0-5 — returns 0 only when every online target confirmed
 * the invalidation.  A negative return means at least one CPU may still hold
 * the stale translation; callers that are about to release the old physical
 * page must not do so (the page-table layer queues such releases and retires
 * them through pagetable_tlb_deferred_drain()).
 */
int smp_tlb_shootdown(uint64_t vaddr) {
    return tlb_shootdown_common(0, vaddr, NULL);
}

/* FIXED (v4.3.9): BUILD-06 — full TLB flush on every online CPU, with the
 * same real delivery + ACK barrier as the single-page variant.
 * FIXED (v4.11.0): same confirmed/unconfirmed status as above. */
int smp_tlb_shootdown_all(void) {
    return tlb_shootdown_common(1, 0, NULL);
}

/* FIXED (v4.11.0): P0-5 — variant that reports which CPUs missed the
 * invalidation, for the deferred-release queue. */
int smp_tlb_shootdown_ex(int all, uint64_t vaddr, struct tlb_flush_fail *fail) {
    return tlb_shootdown_common(all, vaddr, fail);
}

/*
 * smp_tlb_handle_ipi: remote half of the protocol, called from the
 * IPI_TLB_VECTOR handler in irq.c.  Must not take any lock: the sender may
 * be spinning for this ACK while holding arbitrary page-table locks.
 */
void smp_tlb_handle_ipi(void) {
    /* current_cpu_id() insists on smp_sched_ready, which is only set after
     * every AP is online; a shootdown can arrive earlier (e.g. page-table
     * work between AP bring-up and the BSP finishing smp_init()).  Read the
     * per-CPU slot directly once GS is trustworthy, and fall back to CPU 0
     * otherwise. */
    int cpu = 0;
    if (mcs_gs_is_live()) cpu = this_cpu()->cpu_id;
    if (cpu < 0 || cpu >= MAX_CPUS) cpu = 0;

    /*
     * FIXED (v4.11.0): P2-5 — use an explicit acquire load for the request
     * generation.  The previous "volatile load, full barrier, payload
     * load" sequence happens to be correct on x86-TSO (loads are not
     * reordered with loads) but relies on that accident; the acquire load
     * orders the payload reads after the generation on every architecture
     * the port targets (the riscv64 skeleton in this tree has a weak memory
     * model).  Reads of the payload are plain: the acquire already orders
     * them against gen.
     */
    uint32_t gen = __atomic_load_n(&tlb_mbox[cpu].gen, __ATOMIC_ACQUIRE);
    if (gen == __atomic_load_n(&tlb_mbox[cpu].ack, __ATOMIC_ACQUIRE)) return;

    uint32_t mflags = __atomic_load_n(&tlb_mbox[cpu].flags, __ATOMIC_RELAXED);
    if (mflags & TLB_FLAG_ALL) {
        tlb_flush_local(1, 0);
        /*
         * FIXED (v4.11.0): P0-5 — publish the confirmed full flush on this
         * CPU.  The sender may already have given up on this ACK, in which
         * case the deferred page release waits for exactly this value.
         */
        __atomic_store_n(&tlb_full_gen[cpu], gen, __ATOMIC_RELEASE);
    } else {
        uint64_t va = __atomic_load_n(&tlb_mbox[cpu].vaddr, __ATOMIC_RELAXED);
        if (va) asm volatile ("invlpg (%0)" :: "r"(va) : "memory");
    }
    /* Release: the payload reads above must not be reordered after the ACK. */
    __atomic_store_n(&tlb_mbox[cpu].ack, gen, __ATOMIC_RELEASE);
}

/* FIXED (v4.3.9): BUILD-06 — smp_get_cpu_id implementation */
int smp_get_cpu_id(void) {
    return current_cpu_id();
}

void ap_startup(void) {
    ap_entry();
}
