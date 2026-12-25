/*
 * signal.h - POSIX signal framework (Phase 1)
 */
#ifndef SIGNAL_H
#define SIGNAL_H

#include <stdint.h>
#include <stddef.h>

/* Forward declaration for struct task_struct (defined in sched.h) */
struct task_struct;

/* Signal numbers */
#define SIGHUP    1
#define SIGINT    2
#define SIGQUIT   3
#define SIGILL    4
#define SIGTRAP   5
#define SIGABRT   6
#define SIGBUS    7
#define SIGFPE    8
#define SIGKILL   9
/* FIXED (v4.1.8): Added SIGUSR1 and SIGUSR2 (L-28) */
#define SIGUSR1   10
#define SIGSEGV   11
#define SIGUSR2   12
#define SIGPIPE   13
#define SIGALRM   14
#define SIGTERM   15
#define SIGCHLD   17
/* FIXED (v4.6.0): RPT-§7.3 — SIGCONT is needed by the job-control
 * SIGSTOP/SIGCONT state machine (SIGSTOP was already defined). */
#define SIGCONT   18
#define SIGSTOP   19
#define NSIG      32

/* Signal actions */
#define SIG_DFL  ((void *)0)
#define SIG_IGN  ((void *)1)
#define SIG_ERR  ((void *)-1)

/* sigaction flags */
#define SA_NOCLDSTOP  1
#define SA_RESTART    2

typedef void (*sighandler_t)(int);

struct sigaction {
    sighandler_t sa_handler;
    uint64_t     sa_flags;
    uint64_t     sa_mask;
};

struct sigframe {
    uint64_t ret_addr;
    uint64_t signo;      /* uint64_t for 8-byte alignment of subsequent fields */
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rsi, rdi, rdx, rcx, rax;
    uint64_t rip, rflags, rsp;
    uint64_t blocked;    /* FIXED (v4.2.8): BUG-SIGRETURN-MASK — saved signal mask */
    /* FIXED (v4.9.3): C-SIG-REGS — rbx/rbp are callee-saved and were never
     * part of the frame, so a handler that used them made the interrupted
     * code resume with the handler's values (see arch/x86_64/syscall.S). */
    uint64_t rbx, rbp;
};

struct signal_state {
    struct sigaction actions[NSIG];
    /* FIXED (v4.2.4): Use uint64_t for pending/blocked bitmasks.
     * With NSIG=32, bit 31 (1<<31) is within uint32_t range, but
     * the expression (1U << 31) is undefined behavior in C (shifting
     * into sign bit).  Using uint64_t avoids this UB and allows
     * future expansion beyond 32 signals.  (BUG-SIG-UB) */
    uint64_t         pending;
    uint64_t         blocked;
    uint64_t         saved_rsp;  /* for sigreturn: original user RSP */
    uint64_t         saved_rip;  /* for sigreturn: original user RIP */
    /* FIXED (v4.6.0): RPT-§7.3 — the mask to restore if the sigframe on
     * the user stack cannot be read back (sigreturn failure path used to
     * restore uninitialised stack garbage into ->blocked). */
    uint64_t         saved_blocked;
};

/* Signal API — implementation in signal.c */

/* Send a signal to a process */
int do_sys_kill(int pid, int sig);
/* FIXED (1.0): THREAD-GROUP — single-thread delivery for tkill/tgkill. */
int do_sys_tkill(int tid, int sig);

/* Set signal handler */
int do_sys_sigaction(int signo, const struct sigaction *act,
                      struct sigaction *oldact);

/* Return from signal handler */
void do_sys_sigreturn(void);

/* Check and deliver pending signals at safe points */
void check_signals(void);

/*
 * FIXED (v4.6.0): RPT-§8.2/§4.17 — queue a signal on the current task
 * and deliver it immediately into current->current_tf (honouring the
 * SYSRET contract: rip/rsp/rdi and rcx are all updated).  Used by the
 * exception dispatcher to turn user-mode #DE/#UD/#GP into SIGFPE/SIGILL/
 * SIGSEGV instead of panicking the whole machine.  Returns 0 if the
 * signal was queued, <0 if it cannot be delivered (kernel thread, no
 * trapframe, invalid signal).
 */
int signal_raise_current(int signo);

/* Execute default action for a signal */
void do_signal_default(int sig);

/* Notify parent about child state change */
void signal_child_event(struct task_struct *child, int event);

/* Allocate a new signal_state (lazy allocation) */
struct signal_state *signal_alloc(void);

/* FIXED (v4.1.4): Reset caught signals to SIG_DFL on exec (BUG 4.5).
 * POSIX requires that signals with handlers set to SIG_DFL or SIG_IGN
 * remain unchanged, but signals with custom handlers are reset to
 * SIG_DFL.  Also clear pending signals. */
void signal_reset_on_exec(struct task_struct *task);

/* FIXED (v4.5.1): SIG-EINTR — true if a pending signal would actually
 * be delivered (not SIG_IGN, not default-ignored SIGCHLD, not in the
 * blocked mask).  Blocking syscalls (console read, poll, futex WAIT)
 * should EINTR only for these. */
int signal_would_deliver(const struct task_struct *task);
int signal_kill_pending(const struct task_struct *task);

/*
 * FIXED (v4.15.1): P1-A — sigprocmask's mask read/modify/write and the lazy
 * allocation of current->sig run entirely under signal_lock inside signal.c.
 * Doing the allocation or the mask update outside the lock raced with
 * signal_post() on another CPU (a signal posted between the allocation and
 * the install was lost, including SIGKILL).  @how: 0 BLOCK, 1 UNBLOCK,
 * 2 SETMASK; @has_new == 0 leaves the mask untouched (query only).
 * Returns 0 on success (previous mask stored in *@old_out when non-NULL),
 * -1 on allocation failure.
 */
int signal_procmask_apply(int how, int has_new, uint64_t new_set,
                          uint64_t *old_out);

#endif /* SIGNAL_H */
