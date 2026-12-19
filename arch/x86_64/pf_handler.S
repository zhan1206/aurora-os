/*
 * pf_handler.S - Page fault (#PF, vector 14) entry/exit wrapper
 *
 * FIXED (v4.15.0): P0-1 / P1-G / P2-5 — the #PF stub now builds the exact
 * same raw frame as exc_common (15 GPRs + vector + error + CPU frame), so
 * the generic user-exception dispatcher can deliver a user-installed
 * SIGSEGV handler straight from this frame, and pf_handler_c() receives
 * pointers to the saved RAX/RIP slots for the user-copy EFAULT fixup.
 *
 * Raw frame layout (byte offsets from RSP, identical to exc_common):
 *      0 rax     8 rcx    16 rdx    24 rsi    32 rdi
 *     40 r8     48 r9     56 r10    64 r11    72 r12
 *     80 r13    88 r14    96 r15   104 rbx   112 rbp
 *    120 vector 128 error 136 rip  144 cs    152 rflags
 *    160 rsp   168 ss        (CPU-pushed only when CS.RPL changed to 0)
 *
 * Fixes carried in this file over time:
 *   - Conditional swapgs: only swap if fault was in user mode
 *     (error code bit 2 = U/S). Kernel-mode faults skip swapgs.
 *   - pf_handler_c handles COW/lazy/swap faults (in pagetable.c).  When it
 *     returns 1 the fault was resolved (or the copy primitive was resumed at
 *     its fixup label) and the wrapper iretq's normally; when it returns 0
 *     the tail hook delivers a user signal / terminates the task instead of
 *     retrying the faulting instruction forever (V-02, FIXED v4.5.3).
 *   - V-07 (FIXED v4.5.3): the complete #PF context is frozen into a struct
 *     panic_frame via pf_register_panic_frame() before pf_handler_c() runs,
 *     so a panic from the page-fault path prints the faulting context.
 *   - FIXED (v4.13.0): AUDIT-P1-2 — clear DF on entry (a user task that ran
 *     `std` would otherwise reverse every kernel string primitive here).
 */
    .text
    .global pf_handler
    .type pf_handler,@function

    .extern pf_handler_c
    .extern pf_handler_tail
    .extern pf_register_panic_frame

/* Raw-frame offsets (must match EXC_RAW_* in kernel/exception.c). */
    .set PF_RAX,      0
    .set PF_RCX,      8
    .set PF_RDX,     16
    .set PF_RSI,     24
    .set PF_RDI,     32
    .set PF_R8,      40
    .set PF_R9,      48
    .set PF_R10,     56
    .set PF_R11,     64
    .set PF_R12,     72
    .set PF_R13,     80
    .set PF_R14,     88
    .set PF_R15,     96
    .set PF_RBX,    104
    .set PF_RBP,    112
    .set PF_VECTOR, 120
    .set PF_ERROR,  128
    .set PF_RIP,    136
    .set PF_CS,     144
    .set PF_RFLAGS, 152
    .set PF_RSP,    160
    .set PF_SS,     168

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
    jz 1f                       /* kernel mode -> skip swapgs */
    swapgs                      /* user mode -> switch to kernel GS base */
1:
    pushq $14                   /* vector slot, keeps the exc_common layout */
    push %rbp
    push %rbx
    push %r15
    push %r14
    push %r13
    push %r12
    push %r11
    push %r10
    push %r9
    push %r8
    push %rdi
    push %rsi
    push %rdx
    push %rcx
    push %rax

    /*
     * V-07: publish the fault context for the panic dumper.
     * rdi = pointer to the raw frame (PF_RAX slot).
     */
    mov %rsp, %rdi
    call pf_register_panic_frame

    /*
     * pf_handler_c(error_code, fault_rip, fault_rsp, &saved_rax, &saved_rip)
     *
     * FIXED (v4.6.0): RPT-§8.2 — for a SAME-PRIVILEGE fault the CPU does not
     * push RSP/SS, so the PF_RSP slot does not exist (it would read whatever
     * happens to sit above RFLAGS).  For CS.RPL == 0 the fault-time RSP is
     * exactly the address one word above the pushed RFLAGS.
     *
     * FIXED (v4.15.0): return value 1 = resolved (retry the instruction, or
     * a copy primitive resumes at its fixup label with RAX = -1); 0 =
     * unresolved, pf_handler_tail delivers a user signal or kills the task.
     */
    mov PF_ERROR(%rsp), %rdi
    mov PF_RIP(%rsp), %rsi
    mov PF_RSP(%rsp), %rdx
    testb $3, PF_CS(%rsp)       /* CS.RPL: 0 = kernel-mode fault */
    jnz 1f
    lea (PF_RFLAGS + 8)(%rsp), %rdx
1:
    lea PF_RAX(%rsp), %rcx      /* saved-RAX slot (user-copy fixup) */
    lea PF_RIP(%rsp), %r8       /* saved-RIP slot (user-copy fixup) */
    call pf_handler_c
    testl %eax, %eax
    jnz .Lpf_fault_return

    /*
     * V-02: pf_handler_c() could not resolve the fault.  The tail hook
     * either delivers a user-installed signal handler (updating the raw
     * frame in place so the iretq below enters it) or terminates the task.
     * This never returns when it kills; the V-07 frame is cleared on every
     * path that returns, and kept published for the panic paths that dump.
     */
    mov %rsp, %rdi
    call pf_handler_tail

.Lpf_fault_return:
    pop %rax
    pop %rcx
    pop %rdx
    pop %rsi
    pop %rdi
    pop %r8
    pop %r9
    pop %r10
    pop %r11
    pop %r12
    pop %r13
    pop %r14
    pop %r15
    pop %rbx
    pop %rbp
    add $8, %rsp                /* skip the vector slot */

    /*
     * Conditional swapgs on exit: only swap back if fault was in user mode.
     * The error code is now at (%rsp); RSP then points at RIP for iretq.
     */
    testb $4, (%rsp)            /* test bit 2 (U/S) of error code */
    jz 2f                       /* kernel mode -> skip swapgs */
    swapgs                      /* user mode -> restore user GS base */
2:
    /*
     * FIXED (v4.5.1): P0-PF-IRETQ — skip the CPU-pushed error code before
     * iretq so RIP/CS/RFLAGS/RSP/SS line up for the return.
     */
    add $8, %rsp
    iretq

    /* Mark stack as non-executable */
    .section .note.GNU-stack,"",@progbits
