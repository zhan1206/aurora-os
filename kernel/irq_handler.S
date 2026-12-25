/*
 * irq_handler.S - IRQ0 (PIT timer) entry/exit wrapper (FIXED v3)
 *
 * This handler runs in KERNEL context (interrupts kernel code).
 * Do NOT use swapgs — that is only for user↔kernel transitions
 * via syscall/sysret or iretq from user mode.
 *
 * Fixes v3:
 *   - Removed incorrect swapgs (caused triple fault in kernel context)
 *   - EOI to master PIC only (IRQ0 is on master)
 *   - need_resched flag set by C handler, checked at safe points
 */
    .text
    .global irq0_handler
    .type irq0_handler,@function

    .extern pit_irq_c_handler
    .extern lapic_eoi  /* FIXED (v4.5.0): P1-TIMER-EOI */

irq0_handler:
    /* FIXED (v4.13.0): AUDIT-P1-2 — kernel entries must clear DF: a
     * user task that ran `std` would otherwise make every kernel string
     * primitive (rep movsb/movsq, memcpy) run backwards on this path. */
    cld
    /* FIXED (v4.4.4): P0-4 — Save/restore callee-saved registers (rbx, rbp, r12-r15)
     * in addition to caller-saved.  If an IRQ fires while a C function is using
     * these registers, the C handler can clobber them, corrupting the interrupted
     * code's state.  Saving all 15 GPRs prevents this. */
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

    /* Call C handler (sets need_resched flag) */
    mov %rsp, %rdi
    call pit_irq_c_handler

    /* FIXED (v4.5.0): P0-IRQ-RAX — send EOIs BEFORE restoring registers.
     * The old order was: pop all 15 regs, then `mov $0x20,%al` — which
     * clobbered the just-restored interrupted-context RAX on every tick
     * (the v4.4.4 P0-4 save/restore fix restored rax and then immediately
     * overwrote it).  EOI first, then the pops restore the true rax.
     *
     * FIXED (v4.5.0): P1-TIMER-EOI — the LAPIC timer is armed on vector 32
     * (apic.c lapic_timer_init); without lapic_eoi() the local APIC never
     * got an EOI for vector 32 and the first LAPIC timer tick wedged the
     * interrupt line.  Send both EOIs; lapic_eoi() is a no-op when no
     * LAPIC is mapped. */
    /* FIXED (v4.7.0): no stack padding.  15 saved registers (120 bytes)
     * plus the CPU's 5-qword frame (40) already leave RSP 16-byte aligned
     * before the call; the old `sub $8` actively broke the SysV
     * requirement (it only stayed harmless because lapic_eoi() emits no
     * aligned SSE access). */
    call lapic_eoi

    /* Send EOI to master PIC */
    mov $0x20, %al
    outb %al, $0x20

    /*
     * FIXED (v4.15.1): P1-D — user-mode return checkpoint.
     *
     * A task spinning in user space never returns through the syscall exit
     * path, so the only reschedule/signal checkpoint in the kernel (the tail
     * of syscall_trap) was never reached for it: a pure `for(;;);` user loop
     * could not be preempted on a uniprocessor and could not be killed even
     * by root (SIGKILL stayed pending forever).  When the interrupted
     * context is ring 3 (CS RPL == 3), hand the saved register frame to
     * pit_user_return_hook(), which delivers pending signals (termination,
     * STOP/CONT or a user handler redirected through the same frame the
     * iretq will restore) and honours a pending reschedule.  The frame
     * pointer is at offset 16*8 = 128 from RSP (15 pushed GPRs + RIP
     * precede CS).  RSP is 16-byte aligned here, as the C ABI requires.
     */
    testb $3, 128(%rsp)
    jz 1f
    mov %rsp, %rdi
    call pit_user_return_hook
1:

    /* Restore registers (true interrupted-context values) */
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
