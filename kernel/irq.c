#include "include/log.h"
#include "include/portio.h"
#include "apic.h"
#include "sched.h"
#include "smp.h"
#include <stdint.h>

extern void load_idt(void);

/* IDT table: 256 entries × 16 bytes, defined in idt.S */
extern uint64_t idt[];

void pic_remap(void) {
    outb(0x20, 0x11);
    outb(0xA0, 0x11);
    outb(0x21, 0x20);
    outb(0xA1, 0x28);
    outb(0x21, 0x04);
    outb(0xA1, 0x02);
    outb(0x21, 0x01);
    outb(0xA1, 0x01);
    outb(0x21, 0x0);
    outb(0xA1, 0x0);
}

/*
 * Disable legacy PIC by masking all interrupts.
 * Called when IOAPIC is available to take over interrupt routing.
 */
void pic_disable(void) {
    outb(0x21, 0xFF);  /* mask all on master PIC */
    outb(0xA1, 0xFF);  /* mask all on slave PIC */
    log_printf(LOG_LEVEL_INFO, "IRQ: legacy PIC disabled\n");
}

/*
 * Fill a 16-byte IDT gate at the given vector index.
 * type_attr: 0x8E = interrupt gate (P=1, DPL=0), 0xEE = DPL=3
 */
static void idt_set_gate(int vector, uint64_t offset, uint16_t selector,
                         uint8_t ist, uint8_t type_attr) {
    uint64_t *entry = &idt[vector * 2]; /* each entry is 16 bytes = 2 × uint64_t */

    entry[0] = (offset & 0xFFFF)
             | ((uint64_t)selector << 16)
             | (((uint64_t)ist & 0x7) << 32)
             | ((uint64_t)type_attr << 40)
             | (((offset >> 16) & 0xFFFF) << 48);

    entry[1] = (offset >> 32);
}

/* Exception handler symbols (from exception_handlers.S) */
extern void exc_handler_0(void);
extern void exc_handler_1(void);
extern void exc_handler_2(void);
extern void exc_handler_3(void);

/* KGDB (v4.2.6) - KGDB-specific exception handlers */
extern void kgdb_exc_handler_1(void);
extern void kgdb_exc_handler_3(void);
/* KGDB_RSP (S2, v4.8.0): COM2 RX interrupt entry (kernel/kgdb.c) */
extern void kgdb_serial_irq(void *frame);
extern void exc_handler_4(void);
extern void exc_handler_5(void);
extern void exc_handler_6(void);
extern void exc_handler_7(void);
extern void exc_handler_8(void);
extern void exc_handler_9(void);
extern void exc_handler_10(void);
extern void exc_handler_11(void);
extern void exc_handler_12(void);
extern void exc_handler_13(void);
extern void exc_handler_16(void);
extern void exc_handler_17(void);
extern void exc_handler_18(void);
extern void exc_handler_19(void);
extern void exc_handler_20(void);
extern void exc_handler_21(void);
extern void exc_handler_22(void);
extern void exc_handler_23(void);
extern void exc_handler_24(void);
extern void exc_handler_25(void);
extern void exc_handler_26(void);
extern void exc_handler_27(void);
extern void exc_handler_28(void);
extern void exc_handler_29(void);
extern void exc_handler_30(void);
extern void exc_handler_31(void);
extern void pf_handler(void);
extern void irq0_handler(void);
extern void irq1_handler(void);
/* S1 (1.0 backlog): PS/2 auxiliary-port mouse, IRQ12 -> vector 0x2C. */
extern void irq12_handler(void);

/* ================================================================
 * IPI handlers (SMP Inter-Processor Interrupts)
 *
 * Vector 0xFE (IPI_RESCHED_VECTOR): Reschedule IPI
 *   - Sent by smp_send_ipi() to trigger a reschedule on another CPU.
 *   - Marks the receiving CPU's reschedule request and sends EOI to the
 *     local APIC.
 *
 * Vector 0xFD (IPI_TLB_VECTOR): TLB shootdown IPI
 *   - Sent by smp_tlb_shootdown() to invalidate a TLB entry on
 *     other CPUs. The target address is passed via a shared variable.
 *   - Flushes the TLB entry and sends EOI.
 * ================================================================ */

/*
 * ipi_resched_handler: Handler for reschedule IPI (vector 0xFE).
 * Uses GCC's __attribute__((interrupt)) which automatically saves/restores
 * all registers and uses iretq to return.
 */
__attribute__((interrupt))
static void ipi_resched_handler(void *frame) {
    (void)frame;
    /* FIXED (v4.7.5): request a reschedule on the CPU that received the IPI
     * (the old code set a single global flag, which the BSP consumed even
     * when the IPI was aimed at an AP). */
    sched_mark_resched();
    lapic_eoi();
}

/*
 * ipi_tlb_handler: Handler for TLB shootdown IPI (vector 0xFD).
 *
 * FIXED (v4.6.0): RPT-§4.4 — the old handler read a file-static
 * `shootdown_vaddr` that NOBODY ever wrote (no writer existed anywhere in
 * the tree), so every remote invalidation was a silent no-op: page-table
 * changes (COW write-protect, unmap, permission change) left stale
 * translations on other CPUs.  The address now travels in a per-CPU
 * mailbox owned by smp.c; the handler performs only invlpg / CR3-reload
 * plus the ACK publication (never a lock — the sender may be spinning
 * while holding locks).
 */
__attribute__((interrupt))
static void ipi_tlb_handler(void *frame) {
    (void)frame;
    smp_tlb_handle_ipi();
    lapic_eoi();
}

extern void keyboard_init(void);

/* FIXED (v4.4.5): P2-03 — IDT: default handler for unregistered IRQ vectors
 * Unregistered IRQ vectors can cause triple faults if the hardware
 * delivers an unexpected interrupt. This handler logs the event and
 * sends EOI to prevent an interrupt storm. */
__attribute__((interrupt))
static void irq_default_handler(void *frame) {
    (void)frame;
    log_printf(LOG_LEVEL_WARN, "irq: unexpected interrupt on unregistered vector\n");
    /* FIXED (v4.7.0): a legacy PIC interrupt stays in service until the
     * PIC receives its own EOI; sending only the LAPIC EOI left the line
     * asserted and produced an interrupt storm.  Vector 0x20-0x27 is the
     * master PIC, 0x28-0x2F the slave. */
    lapic_eoi();
    outb(0x20, 0x20);
    outb(0xA0, 0x20);
}

/*
 * FIXED (v4.11.0): P1-30 — LAPIC spurious-interrupt vector.
 *
 * lapic_init() programs SVR.SV = 0xFF, so a spurious interrupt is delivered
 * on vector 0xFF.  Per the x86 architectural definition a spurious interrupt
 * is not in service: writing EOI for it can drop a lower-priority real
 * interrupt out of the ISR and lose it (a level-triggered keyboard/mouse
 * line then never re-delivers).  The old code routed 0xFF to
 * irq_default_handler, which EOI'd both the LAPIC and the 8259s.
 *
 * A separate handler now discards the event without any EOI.  It logs the
 * first few occurrences only: a legitimately spurious interrupt is harmless
 * and must not turn into a console storm.
 */
static volatile unsigned int irq_spurious_count = 0;

__attribute__((interrupt))
static void irq_spurious_handler(void *frame) {
    (void)frame;
    unsigned int n = __sync_fetch_and_add(&irq_spurious_count, 1) + 1U;
    if (n <= 4U) {
        log_printf(LOG_LEVEL_DEBUG,
                   "irq: spurious LAPIC interrupt (vector 0xFF, n=%u) — no EOI\n",
                   n);
    }
    /* Deliberately NO lapic_eoi(): the spurious interrupt is not in service. */
}

void irq_init(void) {
    /* Fill IDT gates at runtime (avoids assembler relocation issues) */
    idt_set_gate(0,  (uint64_t)(uintptr_t)exc_handler_0,  0x08, 0, 0x8E);
    /* KGDB (v4.2.6) - #DB (vector 1) handled by kgdb for single-step */
    idt_set_gate(1,  (uint64_t)(uintptr_t)kgdb_exc_handler_1, 0x08, 0, 0x8E);
    /* FIXED (v4.6.0): RPT-§8.3 — NMI must run on its own IST stack
     * (ist2_stack_top is programmed by tss_init for the BSP and by
     * smp_init_percpu for every AP).  Without IST an NMI taken on a
     * corrupt stack cannot even dump. */
    idt_set_gate(2,  (uint64_t)(uintptr_t)exc_handler_2,  0x08, 2, 0x8E);
    /* KGDB (v4.2.6) - #BP (vector 3) handled by kgdb for breakpoints */
    idt_set_gate(3,  (uint64_t)(uintptr_t)kgdb_exc_handler_3, 0x08, 3, 0xEE); /* #BP DPL=3 */
    idt_set_gate(4,  (uint64_t)(uintptr_t)exc_handler_4,  0x08, 0, 0x8E);
    idt_set_gate(5,  (uint64_t)(uintptr_t)exc_handler_5,  0x08, 0, 0x8E);
    idt_set_gate(6,  (uint64_t)(uintptr_t)exc_handler_6,  0x08, 0, 0x8E);
    idt_set_gate(7,  (uint64_t)(uintptr_t)exc_handler_7,  0x08, 0, 0x8E);
    idt_set_gate(8,  (uint64_t)(uintptr_t)exc_handler_8,  0x08, 1, 0x8E); /* #DF IST=1 */
    idt_set_gate(9,  (uint64_t)(uintptr_t)exc_handler_9,  0x08, 0, 0x8E);
    idt_set_gate(10, (uint64_t)(uintptr_t)exc_handler_10, 0x08, 0, 0x8E);
    idt_set_gate(11, (uint64_t)(uintptr_t)exc_handler_11, 0x08, 0, 0x8E);
    idt_set_gate(12, (uint64_t)(uintptr_t)exc_handler_12, 0x08, 0, 0x8E);
    idt_set_gate(13, (uint64_t)(uintptr_t)exc_handler_13, 0x08, 0, 0x8E);
    /* Vector 14: Page Fault */
    idt_set_gate(14, (uint64_t)(uintptr_t)pf_handler,      0x08, 0, 0x8E);
    /* Vector 15: Reserved (leave zeroed) */
    idt_set_gate(16, (uint64_t)(uintptr_t)exc_handler_16,  0x08, 0, 0x8E);
    idt_set_gate(17, (uint64_t)(uintptr_t)exc_handler_17,  0x08, 0, 0x8E);
    /* FIXED (v4.6.0): RPT-§8.3 — #MC runs on IST3 (ist3_stack_top). */
    idt_set_gate(18, (uint64_t)(uintptr_t)exc_handler_18,  0x08, 3, 0x8E);
    idt_set_gate(19, (uint64_t)(uintptr_t)exc_handler_19,  0x08, 0, 0x8E);
    idt_set_gate(20, (uint64_t)(uintptr_t)exc_handler_20,  0x08, 0, 0x8E);
    idt_set_gate(21, (uint64_t)(uintptr_t)exc_handler_21,  0x08, 0, 0x8E);
    idt_set_gate(22, (uint64_t)(uintptr_t)exc_handler_22,  0x08, 0, 0x8E);
    idt_set_gate(23, (uint64_t)(uintptr_t)exc_handler_23,  0x08, 0, 0x8E);
    idt_set_gate(24, (uint64_t)(uintptr_t)exc_handler_24,  0x08, 0, 0x8E);
    idt_set_gate(25, (uint64_t)(uintptr_t)exc_handler_25,  0x08, 0, 0x8E);
    idt_set_gate(26, (uint64_t)(uintptr_t)exc_handler_26,  0x08, 0, 0x8E);
    idt_set_gate(27, (uint64_t)(uintptr_t)exc_handler_27,  0x08, 0, 0x8E);
    idt_set_gate(28, (uint64_t)(uintptr_t)exc_handler_28,  0x08, 0, 0x8E);
    idt_set_gate(29, (uint64_t)(uintptr_t)exc_handler_29,  0x08, 0, 0x8E);
    idt_set_gate(30, (uint64_t)(uintptr_t)exc_handler_30,  0x08, 0, 0x8E);
    idt_set_gate(31, (uint64_t)(uintptr_t)exc_handler_31,  0x08, 0, 0x8E);
    /* IRQ0 (PIT) at vector 32 */
    idt_set_gate(32, (uint64_t)(uintptr_t)irq0_handler,    0x08, 0, 0x8E);
    /* IRQ1 (Keyboard) at vector 33 */
    idt_set_gate(33, (uint64_t)(uintptr_t)irq1_handler,    0x08, 0, 0x8E);
    /* IPI: TLB shootdown (vector 0xFD) */
    idt_set_gate(IPI_TLB_VECTOR, (uint64_t)(uintptr_t)&ipi_tlb_handler, 0x08, 0, 0x8E);
    /* IPI: Reschedule (vector 0xFE) */
    idt_set_gate(IPI_RESCHED_VECTOR, (uint64_t)(uintptr_t)&ipi_resched_handler, 0x08, 0, 0x8E);

    /* FIXED (v4.4.5): P2-03 — Register default handler for all unused IRQ vectors (32-255)
     * Unregistered IRQ vectors can cause triple faults if the hardware
     * delivers an unexpected interrupt. */
    {
        /* Vectors already registered: 0-31 (exceptions), 32 (IRQ0), 33 (IRQ1),
         * 0x2C (IRQ12 PS/2 mouse), 0xFD (IPI_TLB), 0xFE (IPI_RESCHED).
         * IRQ3/COM2 KGDB (vector 35) is installed after this sweep. */
        for (int i = 34; i < 0xFD; i++) {
            if (i == 0x2C) continue;   /* IRQ12 stub, set below */
            idt_set_gate(i, (uint64_t)(uintptr_t)&irq_default_handler, 0x08, 0, 0x8E);
        }
        idt_set_gate(0xFF, (uint64_t)(uintptr_t)&irq_spurious_handler, 0x08, 0, 0x8E);
    }

    /* S1 (1.0 backlog): IRQ12 (PS/2 auxiliary mouse) at vector 44 (0x2C).
     * The gate is installed at boot; ps2_mouse_init() only enables the
     * controller's IRQ12 line after its bounded probe succeeds. */
    idt_set_gate(0x2C, (uint64_t)(uintptr_t)irq12_handler, 0x08, 0, 0x8E);

    /*
     * KGDB_RSP (S2, v4.8.0): COM2 receive interrupt at IRQ3 -> vector 0x23.
     * Registered AFTER the default-handler sweep above (that loop covers
     * every vector 34..0xFC and would otherwise overwrite this gate with
     * irq_default_handler).  The 16550 only asserts the line once the stub
     * arms it (kgdb_init() enables IER bit0 when the `kgdb` cmdline option
     * is present), so normal boots never take this interrupt.  The handler
     * drains the RX FIFO into the debugger's ring buffer.
     */
    idt_set_gate(35, (uint64_t)(uintptr_t)kgdb_serial_irq, 0x08, 0, 0x8E);

    /*
     * P0-2 (1.0): COM1 receive interrupt at IRQ4 -> vector 0x24 (the 8259
     * remap puts IRQ<n> at 0x20+n).  Installed after the default-handler
     * sweep for the same reason as the KGDB gate above.  The UART only
     * asserts the line once console_serial_irq_init() enables IER bit0, so
     * early boot (before the I/O APIC exists) does not take it; the handler
     * drains the FIFO into the console line editor.
     */
    {
        extern void com1_serial_irq(void *frame);
        idt_set_gate(36, (uint64_t)(uintptr_t)com1_serial_irq, 0x08, 0, 0x8E);
    }

    load_idt();
    pic_remap();
    keyboard_init();
    log_printf(LOG_LEVEL_INFO, "IRQ/IDT initialized\n");

    /* Initialize LAPIC and APIC timer as per-CPU timer source.
     * This replaces the PIT for scheduling ticks on SMP systems.
     * On single-core (no APIC), the PIT continues to work. */
    lapic_init();
    lapic_timer_init(100);  /* 100 Hz timer */

    /* Enable interrupts — IDT and PIC are now configured, so it's safe.
     * Before this point, interrupts were disabled (from cli in entry.S)
     * to prevent crashes on the garbage IDT. */
    asm volatile ("sti" ::: "memory");
    log_printf(LOG_LEVEL_DEBUG, "IRQ: interrupts enabled (sti)\n");
}
