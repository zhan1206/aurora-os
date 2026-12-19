    .text
    .global context_switch
    .type context_switch,@function

/*
 * context_switch(old_rsp_ptr, new_rsp)
 * old_rsp_ptr: pointer to where to store current RSP (uint64_t*)
 * new_rsp: new RSP value to load
 */
context_switch:
    /* FIXED (v4.3.9): BOOT-08 — Remove pushfq/popfq from context_switch.
     * Rely on the caller's interrupt state. The task frame already has
     * rflags at the correct position, pushed by the caller or set at
     * task creation time. pushfq/popfq would corrupt the interrupt flag
     * state if the caller had interrupts disabled. */

    /* Save registers callee-saved (rbx, rbp, r12-r15) */
    push %rbp
    push %rbx
    push %r12
    push %r13
    push %r14
    push %r15

    /* Save current stack pointer into *old_rsp_ptr */
    mov %rdi, %rax
    mov %rsp, (%rax)
    /* Load new stack pointer */
    mov %rsi, %rsp

    /* Restore registers from new stack (pop in reverse) */
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbx
    pop %rbp

    /* Return to new context (ret will pop RIP from new stack) */
    ret

    /* Mark stack as non-executable */
    .section .note.GNU-stack,"",@progbits

    .text
    .global task_first_run
    .type task_first_run,@function
/*
 * FIXED (v4.13.0): AUDIT-P1-8 — entry point of a task that has never run
 * (create_task stores the task body in the r15 slot and this symbol as the
 * return address).  context_switch() pops r15 (the body) and returns here,
 * so this is the exact analogue of the post-context_switch resume path in
 * schedule(): publish `current` (sched_finish_switch), enable interrupts
 * (new tasks inherit IF=1 as before), drop the outgoing task's reference,
 * then call the task body.
 */
task_first_run:
    call sched_finish_switch
    mov %rax, %rdi
    /* FIXED (v4.14.0): AUDIT-P0-4 — restore current->fpu_state before the
     * task body can execute.  sched_finish_switch() has just published
     * `current` on this stack; sched_first_run_fpu() performs the
     * fxrstor64 and returns the outgoing task pointer so %rdi still
     * carries it for sched_release_prev().  RSP is already 16-byte
     * aligned on this path (frame[7] == stack_top - 16), so no extra
     * padding is needed around the calls. */
    call sched_first_run_fpu
    mov %rax, %rdi
    sti
    call sched_release_prev
    call *%r15
    /* FIXED (v4.14.0): AUDIT-P2-6 — a kernel thread body that returns
     * must leave the scheduler, not park this CPU in a cli/hlt loop
     * forever.  do_exit_current() is noreturn (it context-switches away
     * in schedule()); the hlt loop below is only a defensive fallback. */
    xor %edi, %edi
    call do_exit_current
1:  cli
    hlt
    jmp 1b

    .text
    .global syscall_first_run
    .type syscall_first_run,@function
/*
 * FIXED (v4.13.0): AUDIT-P1-8 — first-run entry for a fork/clone child.
 * Its 24-slot frame has the 17-slot trapframe starting at [7]; after the
 * context_switch pops and ret, RSP points there (8 mod 16, so pad around
 * the two C calls to keep the SysV alignment).  Finish the switch protocol
 * and fall into the normal syscall-return path.
 */
syscall_first_run:
    sub $8, %rsp
    call sched_finish_switch
    mov %rax, %rdi
    /* FIXED (v4.14.0): AUDIT-P0-4 — first-run FPU restore (see
     * task_first_run).  Returns the outgoing task pointer in %rax. */
    call sched_first_run_fpu
    mov %rax, %rdi
    sti
    call sched_release_prev
    add $8, %rsp
    jmp syscall_return_point

    .text
    .global user_first_run
    .type user_first_run,@function
/*
 * FIXED (v4.13.0): AUDIT-P1-8 — first-run entry for a brand-new user task
 * (create_user_task_from_entry).  Frame layout at RSP after context_switch
 * is [7]=USER_STACK_TOP, [8]=entry consumed by start_user; finish the
 * switch protocol first (publish current, clear the outgoing task's on_cpu,
 * drop its reference), then jump to start_user.
 */
user_first_run:
    sub $8, %rsp
    call sched_finish_switch
    mov %rax, %rdi
    /* FIXED (v4.14.0): AUDIT-P0-4 — first-run FPU restore (see
     * task_first_run).  Returns the outgoing task pointer in %rax. */
    call sched_first_run_fpu
    mov %rax, %rdi
    sti
    call sched_release_prev
    add $8, %rsp
    jmp start_user
