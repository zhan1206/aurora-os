    .text
    .global syscall_entry
    .global syscall_return_point
    .type syscall_entry,@function

.extern syscall_trap

/* syscall_entry: entry point for SYSCALL (from user) */
syscall_entry:
/* swapgs to use kernel GS base if needed */
swapgs

/*
 * BUGFIX: Switch to per-CPU kernel stack before pushing the trapframe.
 * The user-controlled RSP must not be used as the kernel stack, as it
 * allows user-space to write arbitrary data into kernel memory.
 *
 * After swapgs, GS points to the per-CPU cpu_data struct.
 *   GS:200 = kernel_stack (uint64_t)  — FIXED (v4.5.0): P0-2, was GS:192 (inside tss[])
 *   GS:208 = user_rsp_save (uint64_t) — FIXED (v4.5.0): P0-2, was GS:200 (= kernel_stack)
 *
 * Both offsets match kernel/smp.h struct cpu_data (verified empirically:
 * kernel_stack at offset 0xC8=200, user_rsp_save at 0xD0=208).
 *
 * We save the user RSP, then load the kernel RSP before pushing.
 * Before returning to user mode, we restore the user RSP.
 */
mov %rsp, %gs:208    /* save user RSP */
mov %gs:200, %rsp    /* load kernel stack pointer */

/* save registers into a trapframe on kernel stack (order must be consistent with struct) */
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
 * Push user RIP and RSP for trapframe struct completeness.
 * FIXED (v4.1.4): The trapframe struct has 15 fields but previously
 * only 13 registers were pushed.  rip and rsp were never populated,
 * causing signal delivery to restore garbage addresses.  (BUG-003)
 * User RIP is already in RCX (pushed above), and user RSP was saved
 * to %gs:208 at entry.  We push them again as the rip/rsp fields.
 */
push %rcx          /* user RIP (redundant with rcx field, needed for signal delivery) */
push %gs:208       /* user RSP */

/* rdi = pointer to trapframe (current rsp) */
mov %rsp, %rdi
/* call C handler which will set return value in the trapframe->rax */
call syscall_trap

/* syscall_return_point: fork children return here to go through normal return */
syscall_return_point:

/*
 * FIXED (v4.5.1): P0-FORK-RSP — re-capture the user RSP from the
 * trapframe (slot 7, per-task) into GS:208.  GS:208 is a per-CPU slot
 * overwritten by EVERY task's syscall entry: when the shell blocked in
 * waitpid and the fork child ran its exit syscall, GS:208 held the
 * CHILD's user RSP, so the shell's sysretq resumed user code with the
 * child's stack pointer (observed: the shell ret'ed into its own stack
 * and faulted on NX at 0x7fffffffea38).  The frame value is always the
 * right task's own saved RSP; sys_fork copies it into the child's
 * frame explicitly.
 */
movq (%rsp), %rax      /* user RSP from slot 7 */
movq %rax, %gs:208     /* re-capture into the per-CPU scratch */

/* restore registers (pop in reverse).
 * The 2 extra fields (user RSP, user RIP) are on top of stack,
 * so skip them first, then pop the 13 original registers.
 * FIXED (v4.1.4): 15-field trapframe now correctly populated (BUG-003). */
add $16, %rsp    /* skip user RSP and user RIP (extra fields) */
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

/* Restore user RSP before returning to user mode */
mov %gs:208, %rsp

/* swap back */
swapgs

/* return to user via sysretq (rax already contains return value)
   RCX and R11 hold user RIP and RFLAGS as restored above
*/
sysretq

    /* Mark stack as non-executable */
    .section .note.GNU-stack,"",@progbits
