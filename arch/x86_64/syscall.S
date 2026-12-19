/*
 * syscall.S - SYSCALL/SYSRET entry and exit for x86_64
 *
 * Frame contract (MUST stay in sync with kernel/include/trapframe.h):
 *   entry: RSP is loaded from GS:200 (this task's kernel stack top), then
 *   17 slots are pushed (lowest address first):
 *     [0] user RSP, [1] user RIP, [2..16] rax rcx rdx rsi rdi r8 r9 r10
 *     r11 r12 r13 r14 r15 rbx rbp.
 *   syscall_trap() receives RSP+0 as `struct trapframe *`.
 *   exit: 13 pops, add $16 (drops the two extra slots), then sysretq with
 *   RCX = user RIP and R11 = user RFLAGS.
 *
 * FIXED (v4.9.3): C-SIG-REGS — rbp and rbx are now saved in the frame.  The
 * signal layer restores the whole user register set on sigreturn(), and both
 * of these are callee-saved registers that compiled user code keeps live
 * across a delivered signal; leaving them out of the frame made every
 * handler that used them corrupt the interrupted code on return.
 *
 * FIXED (v4.6.0): RPT-§8.1 — the exit path used to load the user RSP into
 * RSP *before* swapgs/sysretq and left interrupts enabled.  Between that
 * load and sysretq the CPU was in ring 0 with a user RSP, so an IRQ taken
 * in that window pushed a complete ring-0 interrupt frame (kernel RIP/CS/
 * RFLAGS + 15 registers) into user stack memory.  The path was reachable:
 * syscall_trap() may context-switch (check_resched) and resume with IF=1.
 * The user RSP is now restored as the last step before sysretq with IF=0.
 * NMI cannot reopen the window either: IDT vector 2 uses IST2 (see
 * kernel/irq.c), so an NMI always switches to its own stack and never
 * pushes onto the RSP that is being restored.  Only the kernel stack is
 * read after the swapgs (slot 0 of the frame below the kernel stack top).
 *
 * NOTE: swapgs is defensive only.  Both MSR_GS_BASE and MSR_KERNEL_GS_BASE
 * are programmed with the same per-CPU cpu_data address (kernel/smp.c
 * smp_set_gs_bases); see the GS-discipline note in keyboard_handler.S.
 */
    .text
    .global syscall_entry
    .global syscall_return_point
    .type syscall_entry,@function

.extern syscall_trap
.extern do_exit_current

/* Bytes of the 17-slot trapframe.  The exit path uses it to find slot 0
 * (user RSP) relative to the kernel stack top after the register pops. */
    .set TF_BYTES, 136
/* After one 8-byte push below the stack top, slot 0 (user RSP) sits at
 * 8 - TF_BYTES relative to the new RSP. */
    .set TF_USER_RSP_PUSHED, 8 - TF_BYTES

syscall_entry:
    /* FIXED (v4.13.0): AUDIT-P1-2 — kernel entries must clear DF: a
     * user task that ran `std` would otherwise make every kernel string
     * primitive (rep movsb/movsq, memcpy) run backwards on this path. */
    cld
    /* swapgs to use kernel GS base (both bases hold the same per-CPU
     * address today, so this neither helps nor hurts; it is kept so the
     * GS:200/GS:208 accesses below use the documented per-CPU layout). */
    swapgs

    /*
     * Switch to the per-CPU kernel stack before pushing the trapframe.
     * The user-controlled RSP must not be used as the kernel stack, as it
     * allows user space to write arbitrary data into kernel memory.
     *
     * After swapgs, GS points to the per-CPU cpu_data struct:
     *   GS:200 = kernel_stack (uint64_t)  — FIXED (v4.5.0): P0-2, was GS:192
     *   GS:208 = user_rsp_save (uint64_t) — FIXED (v4.5.0): P0-2, was GS:200
     * Both offsets match struct cpu_data in kernel/smp.h.
     */
    mov %rsp, %gs:208    /* save user RSP */
    mov %gs:200, %rsp    /* load kernel stack pointer */

    /* Save registers into a trapframe on the kernel stack (order must be
     * consistent with struct trapframe). */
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
    push %rsi
    push %rdi
    push %rdx
    push %rcx
    push %rax

    /*
     * Push user RIP and RSP so the frame is exactly `struct trapframe`
     * (17 slots; the struct has 17 fields and slot 0 is the user RSP).
     */
    push %rcx          /* user RIP (also kept in the rcx field) */
    push %gs:208       /* user RSP */

    /* rdi = pointer to trapframe (current rsp) */
    mov %rsp, %rdi

    /*
     * FIXED (v4.6.0): RPT-§8.1 — SysV requires RSP % 16 == 0 immediately
     * before `call` (the callee then runs with the ABI's 8 mod 16).  The
     * kernel stack top is 16-byte aligned and the frame is 17*8 = 136
     * bytes, i.e. 8 mod 16, so the call used to be made with a
     * misaligned stack.  It was latent (kernel is built with -mno-sse)
     * but would #GP on the first aligned SSE spill.  The padding is
     * popped before syscall_return_point so fork children (which enter at
     * that label with their own 15-slot frame at RSP) are unaffected.
     */
    sub $8, %rsp
    call syscall_trap
    add $8, %rsp

    /* syscall_return_point: fork children return here to go through the
     * normal syscall return path.  At this label RSP points at the
     * 17-slot trapframe (slot 0 = this task's user RSP). */
syscall_return_point:

    /*
     * Re-capture slot 0 (this task's own user RSP) into the per-CPU
     * scratch GS:208 kept for coherence with kernel/signal.c and the
     * execve path (both write it when they redirect the return).  RAX is
     * still restored from the frame by the `pop %rax` below, so using it
     * as scratch here is safe.
     * FIXED (v4.5.1): P0-FORK-RSP — GS:208 is a per-CPU slot overwritten
     * by every task's syscall entry; the authoritative value is always
     * this frame's slot 0 (sys_fork copies it into the child's frame).
     */
    movq (%rsp), %rax
    movq %rax, %gs:208

    /*
     * FIXED (v4.7.0): skip the two tail slots BEFORE restoring the
     * registers.  This was the actual return-value corruption: the pops
     * started at slot 0 (user RSP), so RAX came back as the user stack
     * pointer instead of the syscall result, RDX got the result, and
     * R11 (SYSRET's RFLAGS source) got the user's R9.  Every syscall
     * whose return value userspace looked at was wrong while its side
     * effects were correct — getpid() returned the stack address,
     * mkdir()/gettimeofday() looked non-zero on success, errno was
     * never set (the value was below -4095), and mmap() "succeeded" with
     * the stack pointer as the mapping address (first write -> SIGSEGV).
     * The `add $16` used to sit after the pops, where it only fixed the
     * final stack pointer, not the register slots.
     */
    add $16, %rsp

    /* Restore the 15 general-purpose registers (pop in reverse push
     * order).  Push order at entry was ... rdi, rdx, rcx, rax, so the
     * pops must be rax, rcx, rdx, then RDI, then RSI (the old sequence
     * popped rsi before rdi and silently swapped the two).  rbx/rbp are
     * the last two pushes, so they pop last (FIXED (v4.9.3): C-SIG-REGS). */
    pop %rax
    pop %rcx
    pop %rdx
    pop %rdi
    pop %rsi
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

    /*
     * FIXED (v4.6.0): RPT-§8.1 — close the exit window:
     *   cli                      : no maskable interrupt can observe a
     *                              user RSP in ring 0 (NMI is on IST2).
     *   swapgs                   : restore the user GS base.
     *   mov -TF_BYTES(%rsp),rsp  : RSP is back at the kernel stack top,
     *                              so slot 0 of this task's frame (the
     *                              user RSP) is exactly TF_BYTES below.
     *                              Only kernel stack memory is read here,
     *                              which is why the load must come after
     *                              the pops but *after* swapgs it may not
     *                              use a GS-relative operand.
     *   sysretq                  : immediately follows; RCX = user RIP
     *                              and R11 = user RFLAGS were restored
     *                              from the frame above.
     */
    /*
     * FIXED (v4.14.0): P2-24 — the ordinary SYSRET exit used to consume the
     * user-controlled RSP without any canonicality check (the signal return
     * paths validate RCX/RIP/RSP via signal_user_addr_ok).  Check the exact
     * frame slot the sysretq setup below is about to load, plus RCX (the RIP
     * SYSRET will load), using the same policy as the signal path: the
     * address must be in the canonical lower half (< 0x0000800000000000).
     * RAX (the syscall return value) is saved on the kernel stack only for
     * the duration of the test.  A bad context is terminated in the kernel
     * instead of executing SYSRET with a non-canonical register: no ring-0
     * #GP, and the task dies with SIGSEGV.
     */
    push %rax
    movq TF_USER_RSP_PUSHED(%rsp), %rax   /* frame slot 0: user RSP */
    shr $47, %rax
    jnz .Lbad_user_ctx
    mov %rcx, %rax                        /* user RIP for SYSRET */
    shr $47, %rax
    jnz .Lbad_user_ctx
    pop %rax

    cli
    swapgs
    movq -TF_BYTES(%rsp), %rsp
    sysretq

.Lbad_user_ctx:
    /* RSP = kernel_stack_top - 8 here (the saved RAX).  Drop it so the call
     * sees the ABI's 16-byte-aligned stack.  We have not executed swapgs, so
     * GS is still the kernel GS, and interrupts are as syscall_trap() left
     * them.  do_exit_current() does not return; halt if it ever does. */
    add $8, %rsp
    mov $139, %edi                        /* 128 + SIGSEGV */
    call do_exit_current
.Lbad_user_halt:
    cli
    hlt
    jmp .Lbad_user_halt

    /* Mark stack as non-executable */
    .section .note.GNU-stack,"",@progbits
