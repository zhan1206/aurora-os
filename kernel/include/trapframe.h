#ifndef TRAPFRAME_H
#define TRAPFRAME_H

#include <stdint.h>

/*
 * Layout matches the pushes in arch/x86_64/syscall.S (lowest address
 * first).  The stack grows DOWN, so the LAST push (user RSP) ends up
 * at offset 0 and the FIRST push (RBP) at offset 0x80:
 *
 *   offset  field
 *   0x00    user RSP          (pushed last)
 *   0x08    user RIP          (pushed second-to-last)
 *   0x10    rax  syscall number on entry, return value on exit
 *   0x18    rcx  contains user RIP for SYSCALL (sysretq reuses it)
 *   0x20    rdx
 *   0x28    rdi
 *   0x30    rsi
 *   0x38    r8
 *   0x40    r9
 *   0x48    r10
 *   0x50    r11  user RFLAGS (restored by sysretq)
 *   0x58    r12
 *   0x60    r13
 *   0x68    r14
 *   0x70    r15
 *   0x78    rbx
 *   0x80    rbp               (pushed first)
 *
 * FIXED (v4.5.0): P0-1 — The field order was previously the reverse of
 * the assembly layout, so tf->rax read the r13 slot, tf->rdi read r10,
 * tf->rsi read r9, and the syscall return value was written to the r15
 * slot (verified empirically with a compiler-out layout probe).
 *
 * FIXED (v4.9.3): C-SIG-REGS — rbx and rbp are part of the frame now.
 * sigreturn() has to restore every register a user signal handler may
 * clobber; rbx and rbp are callee-saved and ordinary compiled code keeps
 * live values in them, so a handler that used either one made the
 * interrupted code resume with the handler's values (undefined behaviour
 * for anything built with a frame pointer or -fPIC-style GPR usage).
 * arch/x86_64/syscall.S pushes them first (highest slots) and pops them
 * last; the frame is 17 slots / 136 bytes.
 */
struct trapframe {
    uint64_t rsp; /* user RSP (for signal delivery) */
    uint64_t rip; /* user RIP (for signal delivery) */
    uint64_t rax; /* syscall number on entry, return value on exit */
    uint64_t rcx; /* contains user RIP for SYSCALL */
    uint64_t rdx;
    uint64_t rdi;
    uint64_t rsi;
    uint64_t r8;
    uint64_t r9;
    uint64_t r10;
    uint64_t r11;
    uint64_t r12;
    uint64_t r13;
    uint64_t r14;
    uint64_t r15;
    uint64_t rbx;
    uint64_t rbp;
};

/* FIXED (v4.1.4): current_tf moved to task_struct->current_tf for
 * SMP safety.  The global was shared across all CPUs, causing signal
 * delivery to the wrong task on SMP systems. (BUG 4.4) */

#endif
