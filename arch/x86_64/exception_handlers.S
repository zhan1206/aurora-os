/*
 * exception_handlers.S - Exception entry wrappers for x86_64
 *
 * Each exception handler:
 *   1. Saves caller-saved registers
 *   2. If the fault came from ring 3, dispatches it to the C signal layer
 *      (exception_user_dispatch) and returns to user mode on success.
 *      Otherwise it calls the generic handler, which panics.
 *
 * Vectors with error code: 8 (#DF), 10 (#TS), 11 (#NP), 12 (#SS),
 *                           13 (#GP), 14 (#PF), 17 (#AC), 30 (#SX)
 * Vectors without error code: all others
 *
 * Raw frame layout built here (byte offsets from RSP, which is also the
 * pointer handed to the C dispatcher):
 *      0 rax     8 rcx    16 rdx    24 rsi    32 rdi
 *     40 r8     48 r9     56 r10    64 r11    72 r12
 *     80 r13    88 r14    96 r15   104 rbx   112 rbp
 *    120 vector 128 error 136 rip  144 cs    152 rflags
 *    160 rsp   168 ss        (CPU-pushed only when CS.RPL changed to 0,
 *                             i.e. only for a ring-3 fault)
 *
 * FIXED (v4.9.3): C-SIG-REGS — rbx and rbp are now part of the saved frame.
 * sigreturn() restores everything a signal handler may clobber, and rbx/rbp
 * are callee-saved registers that ordinary compiled code keeps live across a
 * signal (frame pointer + GPR allocation).  Without them in the frame a
 * handler that used either register silently corrupted the interrupted
 * code, and there was no way to reconstruct them on the way back.
 */

    .text

    .extern generic_exception_handler
    .extern exception_user_dispatch

/* Offsets of the raw frame (bytes). */
    .set EXC_CS,     18*8
    .set EXC_VECTOR, 15*8
    .set EXC_ERROR,  16*8
    .set EXC_RIP,    17*8

/*
 * Macro: EXC_HANDLER_NOERR(vector)
 * Handler for exceptions that do NOT push an error code.
 * We push a zero into the error-code slot to keep the stack frame
 * uniform (CPU pushes none for these vectors).
 */
.macro EXC_HANDLER_NOERR vector
    .global exc_handler_\vector
    .type exc_handler_\vector, @function
exc_handler_\vector:
    pushq $0                    /* zero-filled error-code slot */
    pushq $\vector              /* vector number */
    jmp exc_common
.endm

/*
 * Macro: EXC_HANDLER_ERR(vector)
 * Handler for exceptions that DO push an error code.
 */
.macro EXC_HANDLER_ERR vector
    .global exc_handler_\vector
    .type exc_handler_\vector, @function
exc_handler_\vector:
    pushq $\vector              /* vector number */
    jmp exc_common
.endm

/* ================================================================
 * Common exception entry point
 *
 * Stack layout on entry:
 *   [RSP+16] = original RIP (from CPU interrupt frame)
 *   [RSP+8]  = error code (pushed by CPU, or the zero slot)
 *   [RSP+0]  = vector number (pushed by macro)
 *
 * FIXED (v4.6.0): RPT-§8.2 — exceptions taken in ring 3 used to be
 * funneled into generic_exception_handler() unconditionally, i.e. a user
 * program executing `div $0` or `ud2` panicked the whole machine (and
 * with panic=reboot, rebooted it).  The frame's CS.RPL now selects the
 * path:
 *   RPL == 3 : exception_user_dispatch() maps the vector to SIGFPE/
 *              SIGILL/SIGSEGV and hands it to the signal layer.  When it
 *              can return to user mode (task terminated by the default
 *              action, or a user handler was installed) it returns 0 and
 *              we restore the (possibly redirected) frame and iretq.
 *              A return value != 0 means "this vector is a kernel-class
 *              failure" (#DF/#TS/#MC/NMI/...): fall through to the
 *              generic panic path with the frame still intact.
 *   RPL == 0 : unchanged kernel-mode panic path.
 *
 * iretq return path: the 15 GPRs are popped first, then vector/error are
 * skipped (16 bytes) so RSP points at the CPU frame (rip/cs/rflags/rsp/ss)
 * and iretq returns to ring 3 with the user RSP restored from the frame.
 * No swapgs is needed on either edge: both GS bases hold the same per-CPU
 * address (see the GS-discipline note in keyboard_handler.S).
 * ================================================================ */
exc_common:
    /* FIXED (v4.13.0): AUDIT-P1-2 — kernel entries must clear DF: a
     * user task that ran `std` would otherwise make every kernel string
     * primitive (rep movsb/movsq, memcpy) run backwards on this path. */
    cld
    /* Save caller-saved registers */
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

    /* Ring-3 fault?  CS is the CPU-pushed code selector. */
    testb $3, EXC_CS(%rsp)
    jz exc_common_kernel

    /*
     * Arguments for exception_user_dispatch:
     *   %rdi = vector number
     *   %rsi = error code
     *   %rdx = pointer to the raw frame (see the layout above)
     * Stack alignment: the kernel stack top is 16-byte aligned; a ring-3
     * fault pushes 5 qwords + 2 (vector/error) + 15 = 176 bytes, so RSP is
     * 16-byte aligned here and RSP%16 == 0 at the `call` (SysV ABI).
     */
    mov EXC_VECTOR(%rsp), %rdi
    mov EXC_ERROR(%rsp), %rsi
    mov %rsp, %rdx
    call exception_user_dispatch

    test %rax, %rax
    jnz exc_common_kernel      /* kernel-class vector: panic instead */

    /* Return to ring 3 through the (possibly redirected) frame. */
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
    add $16, %rsp              /* drop vector + error-code slots */
    iretq

exc_common_kernel:
    /*
     * Arguments for generic_exception_handler:
     *   %rdi = vector number   (at RSP + 15*8)
     *   %rsi = error code      (at RSP + 16*8)
     *   %rdx = RIP             (at RSP + 17*8)
     */
    mov EXC_VECTOR(%rsp), %rdi
    mov EXC_ERROR(%rsp), %rsi
    mov EXC_RIP(%rsp), %rdx

    call generic_exception_handler

    /* NOTREACHED: panic halts */
    cli
1:  hlt
    jmp 1b

/* ================================================================
 * Generate handlers for all 32 exception vectors
 * ================================================================ */

/* Vector 0: Divide Error (no error code) */
    EXC_HANDLER_NOERR 0

/* Vector 1: Debug (no error code) */
    EXC_HANDLER_NOERR 1

/* Vector 2: NMI (no error code) — IDT gate uses IST2 */
    EXC_HANDLER_NOERR 2

/* Vector 3: Breakpoint (no error code) */
    EXC_HANDLER_NOERR 3

/* Vector 4: Overflow (no error code) */
    EXC_HANDLER_NOERR 4

/* Vector 5: Bound Range (no error code) */
    EXC_HANDLER_NOERR 5

/* Vector 6: Invalid Opcode (no error code) */
    EXC_HANDLER_NOERR 6

/* Vector 7: Device Not Available (no error code) */
    EXC_HANDLER_NOERR 7

/* Vector 8: Double Fault (has error code, always 0) — IDT gate uses IST1 */
    EXC_HANDLER_ERR 8

/* Vector 9: Coprocessor Segment Overrun (no error code) */
    EXC_HANDLER_NOERR 9

/* Vector 10: Invalid TSS (has error code) */
    EXC_HANDLER_ERR 10

/* Vector 11: Segment Not Present (has error code) */
    EXC_HANDLER_ERR 11

/* Vector 12: Stack Fault (has error code) */
    EXC_HANDLER_ERR 12

/* Vector 13: General Protection (has error code) */
    EXC_HANDLER_ERR 13

/* Vector 14: Page Fault — handled separately in pf_handler.S */
/* Vector 15: Reserved by Intel */

/* Vector 16: x87 FPU Error (no error code) */
    EXC_HANDLER_NOERR 16

/* Vector 17: Alignment Check (has error code) */
    EXC_HANDLER_ERR 17

/* Vector 18: Machine Check (no error code) — IDT gate uses IST3 */
    EXC_HANDLER_NOERR 18

/* Vector 19: SIMD Exception (no error code) */
    EXC_HANDLER_NOERR 19

/* Vector 20: Virtualization (no error code) */
    EXC_HANDLER_NOERR 20

/* Vectors 21-29: Reserved */
    EXC_HANDLER_NOERR 21
    EXC_HANDLER_NOERR 22
    EXC_HANDLER_NOERR 23
    EXC_HANDLER_NOERR 24
    EXC_HANDLER_NOERR 25
    EXC_HANDLER_NOERR 26
    EXC_HANDLER_NOERR 27
    EXC_HANDLER_NOERR 28
    EXC_HANDLER_NOERR 29

/* Vector 30: Security Exception (has error code) */
    EXC_HANDLER_ERR 30

/* Vector 31: Reserved */
    EXC_HANDLER_NOERR 31

/* ================================================================
 * KGDB (v4.2.6) - Separate INT3 / #DB handlers
 *
 * These handlers save ALL registers (including RBX, RBP) so the
 * debugger can do a full register dump and stack backtrace.
 * They call kgdb_handle_exception / kgdb_handle_debug with the
 * stack frame pointer, then restore and iretq.
 * ================================================================ */

    .extern kgdb_handle_exception
    .extern kgdb_handle_debug

/*
 * KGDB (v4.2.6) - Common entry for kgdb INT3 (#BP) and #DB handlers.
 * Saves all registers including RBX, RBP, then calls the C handler that
 * matches the vector number in the frame.
 *
 * FIXED (v4.6.0): RPT-§8.2 — the two stubs used to do
 *     movabs $kgdb_handle_exception, %r12
 * *before* the register save, so every single-step/breakpoint silently
 * replaced the interrupted code's R12 with the address of the kgdb
 * handler.  The address is now selected in the common path *after* R12
 * has been pushed: R12 is read-only there and is restored by the final
 * `pop %r12`, and RAX (also already saved) is free for the comparison.
 * The frame layout below is unchanged, so struct kgdb_exc_frame in
 * kernel/kgdb.h keeps matching it.
 *
 * Stack layout after all pushes:
 *   [RSP + 0]  = rax
 *   [RSP + 8]  = rcx
 *   [RSP + 16] = rdx
 *   [RSP + 24] = rsi
 *   [RSP + 32] = rdi
 *   [RSP + 40] = r8
 *   [RSP + 48] = r9
 *   [RSP + 56] = r10
 *   [RSP + 64] = r11
 *   [RSP + 72] = r12
 *   [RSP + 80] = r13
 *   [RSP + 88] = r14
 *   [RSP + 96] = r15
 *   [RSP + 104] = rbx
 *   [RSP + 112] = rbp
 *   [RSP + 120] = vector
 *   [RSP + 128] = error_code
 *   [RSP + 136] = rip
 *   [RSP + 144] = cs
 *   [RSP + 152] = rflags
 *   [RSP + 160] = rsp (if ring change)
 *   [RSP + 168] = ss  (if ring change)
 * ================================================================ */
kgdb_exc_common:
    /* FIXED (v4.13.0): AUDIT-P1-2 — kernel entries must clear DF: a
     * user task that ran `std` would otherwise make every kernel string
     * primitive (rep movsb/movsq, memcpy) run backwards on this path. */
    cld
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

    /* Pass stack frame pointer in %rdi */
    mov %rsp, %rdi

    /* Select the C handler by vector (R12/RAX are saved on the stack).
     * FIXED (v4.14.0): P2-19 (DT_TEXTREL) — these two `movabs $sym,%r12`
     * put absolute R_X86_64_64 relocations in the read-only .text section
     * (the last source of "creating DT_TEXTREL in a PIE").  RIP-relative
     * lea is position independent, resolves at link time and is equivalent
     * here: R12 is pushed before this block and restored after the call. */
    lea kgdb_handle_debug(%rip), %r12
    cmpq $3, 15*8(%rsp)              /* vector == 3 (#BP/INT3)? */
    jne 1f
    lea kgdb_handle_exception(%rip), %r12
1:
    /* Call the handler stored in %r12 */
    call *%r12

    /* Restore all registers */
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

    /* Skip vector + error code (16 bytes) */
    add $16, %rsp

    iretq

/*
 * KGDB (v4.2.6) - INT3 handler (vector 3, no error code).
 * Replaces the original exc_handler_3 for breakpoint support.
 */
    .global kgdb_exc_handler_3
    .type kgdb_exc_handler_3, @function
kgdb_exc_handler_3:
    pushq $0                        /* zero-filled error-code slot */
    pushq $3                        /* vector number */
    jmp kgdb_exc_common

/*
 * KGDB (v4.2.6) - #DB handler (vector 1, no error code).
 * Used for single-step (TF) after stepping over breakpoints.
 */
    .global kgdb_exc_handler_1
    .type kgdb_exc_handler_1, @function
kgdb_exc_handler_1:
    pushq $0                        /* zero-filled error-code slot */
    pushq $1                        /* vector number */
    jmp kgdb_exc_common

    /* Mark stack as non-executable */
    .section .note.GNU-stack,"",@progbits
