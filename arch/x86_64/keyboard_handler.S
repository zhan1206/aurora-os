/*
 * keyboard_handler.S - IRQ1 (keyboard) entry/exit wrapper (FIXED v2)
 *
 * GS DISCIPLINE (documented in v4.6.0, RPT-§8.4 — design invariant, not a
 * bug in the current configuration):
 *
 *   This IRQ stub deliberately does NOT execute swapgs, and it is correct
 *   only because of one invariant established by kernel/smp.c
 *   smp_set_gs_bases(): MSR_GS_BASE (the "user" base) and
 *   MSR_KERNEL_GS_BASE (the "kernel" base) are BOTH programmed with the
 *   same per-CPU `struct cpu_data` address.
 *
 *   Consequences:
 *     - swapgs anywhere (syscall.S, pf_handler.S) exchanges two identical
 *       values, i.e. it is a no-op;
 *     - ring 3 runs with the kernel per-CPU GS base, so a ring-3 -> ring-0
 *       interrupt gate (this stub) can use `%gs:`-relative per-CPU state
 *       without any GS transition;
 *     - the kernel never relies on a distinct user GS base, so there is no
 *       "forgot to swapgs" leak today.
 *
 *   If user-space TLS is ever implemented (a real per-thread GS base), ALL
 *   of the following must change together, otherwise the whole swapgs
 *   discipline is inverted and user GS state corrupts kernel per-CPU
 *   accesses:
 *     1. smp_set_gs_bases() must stop writing MSR_GS_BASE (it currently
 *        writes both); user tasks then own MSR_GS_BASE.
 *     2. Every ring-3 entry must swapgs first: syscall.S (already does),
 *        this IRQ stub, arch/x86_64/exception_handlers.S (exc_common, which
 *        currently needs none), pf_handler.S (already conditional), and
 *        the timer/IPI stubs in kernel/irq_handler.S.
 *     3. GS:200 (kernel_stack) / GS:208 (user_rsp) accesses must only
 *        happen after swapgs and must not be issued between the user-RSP
 *        restore and sysretq (see the exit-window note in syscall.S).
 *   Until then, "no swapgs in IRQ stubs" is the documented, intended
 *   contract — not an oversight.
 */
    .text
    .global irq1_handler
    .type irq1_handler,@function

    .extern keyboard_c_handler
    .extern g_lapic_vbase

irq1_handler:
    /* FIXED (v4.13.0): AUDIT-P1-2 — kernel entries must clear DF: a
     * user task that ran `std` would otherwise make every kernel string
     * primitive (rep movsb/movsq, memcpy) run backwards on this path. */
    cld
    /* FIXED (v4.5.0): P1-KBD-CTX — save callee-saved registers as well,
     * matching the irq0_handler fix (v4.4.4 P0-4).  Previously rbx/rbp/
     * r12-r15 were clobberable across the C handler call, corrupting the
     * interrupted context. */
    push %rax
    push %rbx
    push %rcx
    push %rdx
    push %rsi
    push %rdi
    push %rbp
    push %r8
    push %r9
    push %r10
    push %r11
    push %r12
    push %r13
    push %r14
    push %r15

    /* Call C handler */
    mov %rsp, %rdi
    call keyboard_c_handler

    /* FIXED (v4.5.0): P0-IRQ-RAX — send the EOI BEFORE restoring
     * registers.  The old order popped rax first and then executed
     * `mov $0x20,%al`, clobbering the interrupted context's rax on every
     * keystroke (same defect class the timer handler had).  IRQ1 lives on
     * the master PIC; the previous build also sent a spurious EOI to the
     * slave PIC (0xA0), which could prematurely end an in-service IRQ8-15
     * ISR — removed.
     *
     * FIXED (v4.7.0): after ACPI setup the keyboard line is delivered by
     * the IOAPIC (the 8259 is masked).  An IOAPIC interrupt is completed
     * with a LAPIC EOI, not a PIC EOI; without it the first keystroke left
     * the LAPIC's in-service bit set and every later interrupt was
     * blocked.  Both EOIs are issued: the PIC one is a harmless no-op
     * while masked, and keeps the PIC path working if ACPI is absent. */
    mov g_lapic_vbase(%rip), %rax
    test %rax, %rax
    je 1f
    movl $0, 0xB0(%rax)      /* LAPIC EOI register */
1:
    mov $0x20, %al
    outb %al, $0x20

    /* Restore registers */
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %r11
    pop %r10
    pop %r9
    pop %r8
    pop %rbp
    pop %rdi
    pop %rsi
    pop %rdx
    pop %rcx
    pop %rbx
    pop %rax

    iretq

    /* Mark stack as non-executable */
    .section .note.GNU-stack,"",@progbits
