/*
 * pf_handler.S - Page fault (#PF, vector 14) entry/exit wrapper
 *
 * Fixes:
 *   - Conditional swapgs: only swap if fault was in user mode
 *     (error code bit 2 = U/S). Kernel-mode faults skip swapgs.
 *   - pf_handler_c now handles COW faults (in pagetable.c).
 *     If it returns (COW resolved), we restore and iretq normally.
 *     If it panics, we never reach iretq.
 *   - FIXED (v4.5.3) audit V-07: freeze the complete #PF context
 *     (CS/RIP/RSP/RFLAGS/SS + all GPRs + CR2/CR3) into a struct
 *     panic_frame via pf_register_panic_frame() before pf_handler_c()
 *     runs, so a panic from the page-fault path prints the faulting
 *     context instead of the panic handler's own registers.  The stub
 *     does not spill rbx/r12-r15, so they are passed in registers while
 *     they still hold the fault-time values.
 *   - FIXED (v4.5.3) audit V-02: after pf_handler_c() returns, call
 *     pf_handler_tail().  pf_handler_c() converts unresolvable faults
 *     (SMAP violations, faults outside every VMA, OOM) into a SIGSEGV
 *     and returns; iretq'ing back to the faulting instruction retried it
 *     forever because signal delivery only runs on the syscall return
 *     path.  The tail hook terminates the faulting task instead.
 */
    .text
    .global pf_handler
    .type pf_handler,@function

    .extern pf_handler_c
    .extern pf_handler_tail
    .extern pf_register_panic_frame
    .extern user_copy_fault_fixup

pf_handler:
    /* FIXED (v4.13.0): AUDIT-P1-2 — kernel entries must clear DF: a
     * user task that ran `std` would otherwise make every kernel string
     * primitive (rep movsb/movsq, memcpy) run backwards on this path. */
    cld
    /*
     * Check if fault was in user mode (error code bit 2 = U/S).
     * The error code is at the top of the stack (pushed last by CPU).
     * If kernel-mode fault, skip swapgs to avoid corrupting GS base.
     */
    testb $4, (%rsp)            /* test bit 2 (U/S) of error code */
    jz 1f                       /* kernel mode → skip swapgs */
    swapgs                      /* user mode → switch to kernel GS base */
1:
    push %rbp
    mov %rsp, %rbp

    /* Save caller-saved registers */
    push %rax
    push %rcx
    push %rdx
    push %rsi
    push %rdi
    push %r8
    push %r9
    push %r10
    push %r11

    /*
     * FIXED (v4.11.0): P2-15 — user-copy exception-table fixup.
     *
     * A kernel-mode NOT-PRESENT fault (error code bit 2 == 0, bit 0 == 0)
     * whose RIP is one of the protected user-copy instructions is a user
     * mapping that disappeared between userspace.h's validation and the
     * copy; it is not a kernel bug.  Ask user_copy_fault_fixup() for the
     * resume address BEFORE pf_handler_c() runs (pf_handler_c panics on
     * kernel-mode not-present faults at CR2, and pf_handler_tail would kill
     * the faulting task), rewrite the saved RIP to the fixup label, leave
     * RAX = -1 and iretq straight to the common restore path, so the copy
     * primitive returns -EFAULT instead of taking the machine down.
     *
     * Only the not-present kernel-mode class is intercepted:
     *   - user-mode faults (bit 2 == 1) keep the original path;
     *   - present-page faults (bit 0 == 1: COW, SMAP) keep the original
     *     path, so COW resolution and SMAP enforcement are untouched;
     *   - kernel not-present faults outside the table still panic exactly
     *     as before.
     *
     * Frame offsets are the layout documented above the V-07 block:
     * [64]=saved rax, [80]=error_code, [88]=saved RIP.  The 16-byte
     * temporary keeps the stack 16-byte aligned at the call.
     */
    testb $4, 80(%rsp)          /* U/S: user-mode fault -> original path */
    jnz .Lpf_normal
    testb $1, 80(%rsp)          /* P: present (COW/SMAP) -> original path */
    jnz .Lpf_normal

    mov 88(%rsp), %rdi          /* faulting RIP */
    sub $16, %rsp               /* [rsp+8] = fixup output, 16-byte aligned */
    lea 8(%rsp), %rsi
    call user_copy_fault_fixup
    testl %eax, %eax
    jz .Lpf_fixup_miss

    mov 8(%rsp), %rax           /* fixup address from the exception table */
    mov %rax, 104(%rsp)         /* saved RIP      = 88 + 16 */
    movq $-1, 80(%rsp)          /* saved RAX      = 64 + 16 (EFAULT) */
    add $16, %rsp
    jmp .Lpf_fault_return       /* skip pf_handler_c and pf_handler_tail */

.Lpf_fixup_miss:
    add $16, %rsp
.Lpf_normal:

    /*
     * V-07: publish the fault context for the panic dumper.
     * rdi = &saved-r11 slot; rbx/r12-r15 arrive in registers because the
     * compiler prologue of pf_handler_c() would preserve (not expose)
     * them.  Layout expected by pf_register_panic_frame():
     *   [rsp+0]=r11 [8]=r10 [16]=r9 [24]=r8 [32]=rdi [40]=rsi [48]=rdx
     *   [56]=rcx [64]=rax [72]=saved rbp
     *   [80]=error_code [88]=RIP [96]=CS [104]=RFLAGS [112]=RSP [120]=SS
     */
    mov %rsp, %rdi
    mov %rbx, %rsi
    mov %r12, %rdx
    mov %r13, %rcx
    mov %r14, %r8
    mov %r15, %r9
    call pf_register_panic_frame

    /*
     * Push error_code as first argument to pf_handler_c.
     * After 10 pushes (rbp + 9 regs = 80 bytes), error_code is at RSP+80.
     * FIXED (v4.5.0): P1-PF-RIP — also pass the faulting RIP (RSP+88) and
     * the faulting RSP (RSP+112, CPU frame: err/RIP/CS/RFLAGS/RSP) so the
     * C handler can log the exact faulting instruction and its caller.
     *
     * FIXED (v4.6.0): RPT-§8.2 (Medium) — for a SAME-PRIVILEGE fault the
     * CPU does not push RSP/SS, so the word at RSP+112 is the value that
     * happened to sit just above the interrupted stack pointer, not a
     * stack pointer.  Passing it made every kernel-mode #PF log a bogus
     * "fault_rsp".  For CS.RPL == 0 the fault-time RSP is exactly
     * RSP+112 (the address one word above the pushed RFLAGS after the
     * 80-byte save area), which is what the LEA below passes instead.
     * The panic frame published by pf_register_panic_frame() already
     * performs the same RPL split in kernel/panic.c, so we only fix the
     * C-handler argument here. 
     */
    mov 80(%rsp), %rdi
    mov 88(%rsp), %rsi
    mov 112(%rsp), %rdx
    testb $3, 96(%rsp)          /* CS.RPL: 0 = kernel-mode fault */
    jnz 1f
    lea 112(%rsp), %rdx         /* same-privilege: computed fault RSP */
1:
    /* Call C handler (may return for COW faults, or panic) */
    call pf_handler_c

    /*
     * V-02: if pf_handler_c() could not resolve the fault it has already
     * raised SIGSEGV for the current task; terminate it here instead of
     * returning to the faulting instruction (which would retry the fault
     * forever).  This never returns when it kills.  The V-07 frame is
     * owned by this hook from now on: it clears it on every path that
     * returns, but keeps it published for the panic paths that dump it.
     */
    mov 80(%rsp), %rdi
    call pf_handler_tail

.Lpf_fault_return:
    /* Restore registers */
    pop %r11
    pop %r10
    pop %r9
    pop %r8
    pop %rdi
    pop %rsi
    pop %rdx
    pop %rcx
    pop %rax

    leave

    /*
     * Conditional swapgs on exit: only swap back if fault was in user mode.
     * Re-check error code (still on stack under the pushed frame).
     * After leave (pop %rbp), RSP points to the CPU-pushed error code.
     */
    testb $4, (%rsp)            /* test bit 2 (U/S) of error code */
    jz 2f                       /* kernel mode → skip swapgs */
    swapgs                      /* user mode → restore user GS base */
2:
    /*
     * FIXED (v4.5.1): P0-PF-IRETQ — skip the CPU-pushed error code
     * before iretq.  Previously the epilogue left RSP at the error-code
     * word, so iretq popped the error code as RIP and the RIP word as
     * CS: the first ring-3 page fault to ever return (fork + stack COW)
     * faulted out of iretq with #GP(selector = RIP & 0xFFFF).
     */
    add $8, %rsp
    iretq

    /* Mark stack as non-executable */
    .section .note.GNU-stack,"",@progbits
