/*
 * tss.S - Task State Segment for x86_64
 *
 * Provides IST (Interrupt Stack Table) entries for critical exceptions and
 * the ring-0 stack pointer (RSP0) used by ring-3 -> ring-0 transitions.
 *
 * IST wiring (kernel/irq.c irq_init):
 *   IST1 -> #DF  (vector 8,  idt_set_gate(..., ist=1))
 *   IST2 -> NMI  (vector 2,  idt_set_gate(..., ist=2))
 *   IST3 -> #MC  (vector 18, idt_set_gate(..., ist=3))
 * FIXED (v4.6.0): RPT-§8.3 — IST2/IST3 used to be dead configuration
 * (no IDT gate referenced them, so NMI and #MC ran on whatever stack was
 * current).  The gates now select them; this file keeps them programmed.
 * NMI-on-IST2 is also what makes the syscall.S exit window safe: an NMI
 * taken while the kernel is restoring a user RSP switches to IST2 instead
 * of pushing a frame onto that RSP.
 *
 * NOTE: the per-CPU TSS copies used by APs are programmed by
 * kernel/smp.c smp_init_percpu() (RSP0/IST1/IST2/IST3) and TSS.RSP0 is
 * switched per task by kernel/sched.c schedule(); this file only owns the
 * BSP's TSS.
 *
 * TSS layout (long mode, 104 bytes + IST + IOPB):
 *   [0x00] reserved  (4 bytes)
 *   [0x04] RSP0      (8 bytes) — stack for ring 0 transitions
 *   [0x0C] RSP1      (8 bytes)
 *   [0x14] RSP2      (8 bytes)
 *   [0x1C] reserved  (8 bytes)
 *   [0x24] IST1      (8 bytes) — stack for IST index 1
 *   [0x2C] IST2      (8 bytes)
 *   [0x34] IST3      (8 bytes)
 *   [0x3C] IST4      (8 bytes)
 *   [0x44] IST5      (8 bytes)
 *   [0x4C] IST6      (8 bytes)
 *   [0x54] IST7      (8 bytes)
 *   [0x5C] reserved  (8 bytes)
 *   [0x64] reserved  (2 bytes)
 *   [0x66] IOPB offset (2 bytes)
 */

    .section .data
    .align 16
    .global tss
    .type tss, @object
tss:
    /*
     * FIXED (v4.1.8): TSS body is exactly 104 bytes.  The IOPB offset
     * field at byte 0x66 is already zeroed by .skip, which means "no
     * IOPB bitmap".  The extra .quad 0 was outside the TSS and wasted
     * 8 bytes.  (L-1: TSS .quad 0超出104字节)
     */
    .skip 104                /* TSS body, zero-initialized (IOPB offset=0) */
tss_end:

    .section .bss
    .align 16
    /*
     * IST stacks: 4 KiB each for critical exception handlers.
     * IST1: Double Fault (#DF, vector 8)
     * IST2: NMI (vector 2)
     * IST3: Machine Check (#MC, vector 18)
     */
ist1_stack:
    .skip 4096
ist1_stack_top:

ist2_stack:
    .skip 4096
ist2_stack_top:

ist3_stack:
    .skip 4096
ist3_stack_top:

    /*
     * FIXED (v4.5.1): P0-IRQ-STACK — dedicated 16 KiB kernel stack for
     * ring-3 -> ring-0 interrupts (TSS.RSP0).  Previously RSP0 pointed
     * at the boot stack top — the SAME stack kernel_main's idle loop
     * runs on.  A timer tick taken while a user task ran pushed the
     * interrupt frame onto the dormant idle-task context and corrupted
     * it; the next switch to idle then resumed garbage (observed: the
     * CPU re-entered ring 3 at a stale user RIP with the kernel CR3 and
     * current==idle, faulting at a user stack address and then #GP'ing
     * out of the page-fault iretq with a garbage selector).  Interrupt
     * gates keep IF=0 while executing, so no nesting occurs on this
     * stack.
     */
int_stack:
    .skip 16384
int_stack_top:

    .section .text
    .global tss_init
    .type tss_init, @function

    .extern stack_top

/*
 * tss_init: Initialize the TSS with IST stack pointers.
 *
 * Must be called after memory management is set up.
 * The TSS descriptor in GDT must already be loaded.
 */
tss_init:
    /* Set RSP0 (kernel stack for ring 0 transitions).
     * FIXED (v4.5.1): P0-IRQ-STACK — use the dedicated interrupt stack,
     * NOT the boot stack (see the comment on int_stack above). */
    lea int_stack_top(%rip), %rax
    mov %rax, tss + 0x04

    /* Set IST1 (Double Fault stack) */
    lea ist1_stack_top(%rip), %rax
    mov %rax, tss + 0x24

    /* Set IST2 (NMI stack) */
    lea ist2_stack_top(%rip), %rax
    mov %rax, tss + 0x2C

    /* Set IST3 (Machine Check stack) */
    lea ist3_stack_top(%rip), %rax
    mov %rax, tss + 0x34

    /* Load TSS via LTR instruction.
     * TSS selector must be in GDT. Our GDT has 6 entries:
     *   0: null, 1: kernel code, 2: kernel data,
     *   3: user data, 4: user code, 5: TSS (2 slots in long mode)
     * TSS selector = 5 * 8 = 0x28
     * FIXED (v4.1.8): Comment said 5 entries, actual is 6. (L-2)
     * FIXED (v4.6.0): RPT-§8.3 — entry 3/4 labels were swapped (entry 3
     * is user DATA, entry 4 is user CODE; see gdt.S and include/gdt.h). */
    mov $0x28, %ax
    ltr %ax

    ret

    /* Mark stack as non-executable */
    .section .note.GNU-stack,"",@progbits
