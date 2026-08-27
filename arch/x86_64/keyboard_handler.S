/*
 * keyboard_handler.S - IRQ1 (keyboard) entry/exit wrapper (FIXED v2)
 *
 * Runs in kernel context — no swapgs needed.
 * swapgs is only for user↔kernel transitions via syscall/sysret.
 */
    .text
    .global irq1_handler
    .type irq1_handler,@function

    .extern keyboard_c_handler

irq1_handler:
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
     * ISR — removed. */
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
