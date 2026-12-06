/*
 * signal.c - POSIX signal framework (Phase 1: complete handler delivery)
 */
#include "sched.h"
#include "signal.h"
#include "syscall.h"
#include "pagetable.h"
#include "include/log.h"
#include "include/userspace.h"
/* FIXED (v4.3.6): UA-001 */
#include "include/user_access.h"
#include "include/errno.h"    /* FIXED (v4.6.0): RPT-§4.17 — signal_raise_current() error codes */
#include "include/trapframe.h"
#include "smp.h"
#include "mem.h"
#include <string.h>
#include <stdint.h>

static spinlock_t signal_lock = {0};

/*
 * FIXED (v4.7.2): signal_lock is reachable from IRQ context (the keyboard
 * Ctrl+C path calls do_sys_kill() from the IRQ1 handler).  MCS identifies a
 * holder by the current *task*, which an interrupt does not change, so an
 * IRQ that interrupted a task holding this lock was treated as a recursive
 * acquisition and walked straight into the critical section (audit S-C3).
 * Every acquisition now masks interrupts on the local CPU; a small per-CPU
 * stack of saved flags keeps the plain lock/unlock call sites unchanged.
 */
static uint32_t sig_lock_depth[MAX_CPUS];
static uint64_t sig_lock_flags[MAX_CPUS][8];

static inline void sig_lock(void) {
    int c = current_cpu_id();
    if (c < 0 || c >= MAX_CPUS) c = 0;
    uint32_t d = sig_lock_depth[c];
    if (d >= 8) d = 7;
    sig_lock_flags[c][d] = mcs_irq_save();
    sig_lock_depth[c] = d + 1;
    spin_lock(&signal_lock);
}

static inline void sig_unlock(void) {
    int c = current_cpu_id();
    if (c < 0 || c >= MAX_CPUS) c = 0;
    uint32_t d = sig_lock_depth[c];
    if (d == 0) d = 1;
    sig_lock_depth[c] = d - 1;
    spin_unlock(&signal_lock);
    mcs_irq_restore(sig_lock_flags[c][d - 1]);
}

struct signal_state *signal_alloc(void) {
    struct signal_state *s = (struct signal_state *)kmalloc(sizeof(*s));
    if (!s) return NULL;
    memset(s, 0, sizeof(*s));
    return s;
}

/* ================================================================
 * do_sys_kill
 * ================================================================ */
/*
 * FIXED (1.0): THREAD-GROUP — post one signal to one task.
 *
 * Extracted from do_sys_kill() so a group-wide delivery can call it per
 * thread.  Every rule (blocked mask, default-ignored SIGCHLD, SIGCONT
 * resuming a stopped task, wakeup through task_wakeup) stays in one place.
 */
static int signal_post(struct task_struct *target, int sig) {
    int wake = 0;
    int resume_stopped = 0;

    sig_lock();

    if (target->sig) {
        target->sig->pending |= (1ULL << sig);
    } else {
        target->sig = signal_alloc();
        if (!target->sig) {
            sig_unlock();
            return -1;
        }
        target->sig->pending |= (1ULL << sig);
    }

    /* FIXED (v4.6.0): RPT-§7.3 — SIGCONT resumes a SIGSTOP-stop task even
     * if the signal itself is blocked; clear the job-control stop flag. */
    if (sig == SIGCONT && target->stopped) {
        target->stopped = 0;
        resume_stopped = 1;
    }

    /* A SIGSTOP-stopped task is in TASK_BLOCKED (with task->stopped set),
     * so one test covers both blocking and job-control stops. */
    if (target->state == TASK_BLOCKED) {
        /* Don't wake a blocked task if the signal is in its blocked mask */
        if (!(target->sig->blocked & (1ULL << sig))) {
            /* FIXED (v4.6.0): RPT-§7.3 — default-ignored SIGCHLD must not
             * wake a blocked task (signal_would_deliver() already had this
             * rule; do_sys_kill did not, so an orphaned SIGCHLD turned
             * legitimate blocking waits into spurious wakeups). */
            int default_ignored = (sig == SIGCHLD &&
                                   target->sig->actions[sig].sa_handler == SIG_DFL);
            if (sig == SIGKILL || sig == SIGCONT ||
                (target->sig->actions[sig].sa_handler != SIG_IGN &&
                 !default_ignored)) {
                wake = 1;
            }
        }
    }
    if (resume_stopped) wake = 1;

    sig_unlock();

    if (wake) {
        /* FIXED (v4.5.1): P0-SIG-WAKE — wake through task_wakeup(): it
         * re-READYs the task AND re-inserts it into its run queue's RB
         * tree (a blocked task's node is erased by task_block_current). */
        task_wakeup(target);
    }
    return 0;
}

/*
 * FIXED (1.0): THREAD-GROUP — per-thread signal delivery (tkill/tgkill).
 *
 * do_sys_kill() now broadcasts to the whole thread group, which is right for
 * kill(2) but wrong for pthread_kill(): POSIX says that one targets a single
 * thread.  This entry point posts to exactly one task, with the same rule
 * set as signal_post().
 */
int do_sys_tkill(int tid, int sig) {
    if (sig < 1 || sig >= NSIG) {
        if (current) current->t_errno = EINVAL;
        return -1;
    }
    struct task_struct *t = task_get_by_pid(tid);
    if (!t) {
        if (current) current->t_errno = ESRCH;
        return -1;
    }
    int ret = signal_post(t, sig);
    task_put(t);
    return ret;
}

int do_sys_kill(int pid, int sig) {
    /* FIXED (v4.6.0): RPT-§7.3 — the internal helper used to return -1
     * without setting the caller's errno, so POSIX callers (and the stricter
     * selftests) could not distinguish ESRCH from EINVAL.  Set the standard
     * errors on every rejection path. */
    if (sig < 1 || sig >= NSIG) {
        if (current) current->t_errno = EINVAL;
        return -1;
    }
    if (pid < 0) {
        if (current) current->t_errno = EINVAL;
        return -1;
    }

    struct task_struct *target = task_get_by_pid(pid);
    if (!target) {
        if (current) current->t_errno = ESRCH;
        return -1;
    }

    /* Permission checks:
     *   - Sending to self
     *   - Sending SIGCONT within the same session (session_id is
     *     tracked since v4.5.1 P0-PGID)
     *   - Sending any signal if the real/effective UID matches
     *   - SIGKILL/SIGSTOP/SIGCHLD: always allowed within the same UID
     * The syscall layer (wrap_sys_kill / sys_tgkill) applies the full
     * cap_can_kill() gate before calling do_sys_kill(); this internal
     * helper stays permission-neutral for kernel-internal senders
     * (page-fault SIGSEGV, keyboard SIGINT, selftest).
     * Protect init (pid=1) from arbitrary signals.  (BUG 3.6)
     */
    /* FIXED (v4.3.9): RUN-01 — Protect init (PID=1) from all signals except SIGCHLD */
    if (target->pid == 1) {
        /* Init process is protected from all signals except SIGCHLD */
        if (sig == SIGCHLD) {
            /* Allow SIGCHLD if init has a handler installed */
            if (!target->sig || target->sig->actions[sig].sa_handler == SIG_DFL) {
                task_put(target);
                return 0;
            }
        } else {
            /* Ignore all other signals for init */
            task_put(target);
            return -1;
        }
    }

    log_printf(LOG_LEVEL_DEBUG, "signal: kill(pid=%d, sig=%d)\n", pid, sig);

    /*
     * FIXED (1.0): THREAD-GROUP — deliver to every thread of the process.
     *
     * The old code resolved exactly one task and posted the signal there, so
     * SIGTERM to a process left its pthreads running and a signal aimed at a
     * non-leader thread never reached the rest of the group.  POSIX signal
     * delivery is per process.  Each thread keeps its own pending/blocked
     * masks, so posting to each is the correct per-thread part of that
     * contract.
     */
    {
        int members[16];
        int n = sched_collect_thread_group(target->tgid, members, 16);
        if (n > 1) {
            task_put(target);
            for (int i = 0; i < n; i++) {
                struct task_struct *m = task_get_by_pid(members[i]);
                if (!m) continue;
                (void)signal_post(m, sig);
                task_put(m);
            }
            return 0;
        }
    }

    int ret = signal_post(target, sig);

    /* REFCOUNT (v4.2.6): Release reference held by task_get_by_pid */
    task_put(target);
    return ret;
}

/* ================================================================
 * do_sys_sigaction
 * ================================================================ */
int do_sys_sigaction(int signo, const struct sigaction *act,
                      struct sigaction *oldact) {
    if (signo < 1 || signo >= NSIG) return -1;
    /* FIXED (v4.6.0): RPT-§7.3 — SIGSTOP cannot be caught or ignored. */
    if (signo == SIGKILL || signo == SIGSTOP) return -1;

    /* FIXED (v4.6.0): RPT-§7.3 — copy the new action into a kernel-local
     * first.  The old code copied the old action out to user memory before
     * reading the new one, so sigaction(sig, &act, &act) (act == oldact,
     * a legal POSIX alias) installed the OLD action back instead of the
     * requested one. */
    struct sigaction newact;
    int have_new = 0;
    if (act) {
        if (copy_from_user(&newact, act, sizeof(newact)) != 0) return -1;
        have_new = 1;
    }

    if (!current->sig) {
        current->sig = signal_alloc();
        if (!current->sig) return -1;
    }

    sig_lock();
    struct sigaction old = current->sig->actions[signo];
    if (have_new) current->sig->actions[signo] = newact;
    sig_unlock();

    if (oldact) {
        /* FIXED (v4.6.0): RPT-§7.3 — oldact write is lock-free (local copy). */
        if (copy_to_user(oldact, &old, sizeof(old)) != 0) return -1;
    }

    return 0;
}

/* ================================================================
 * do_sys_sigreturn: Restore user context from sigframe
 *
 * When a user signal handler returns, it calls the sigreturn syscall.
 * The sigframe is at the top of the user stack (RSP when sigreturn
 * was invoked). We read it and restore the trapframe so that
 * syscall.S's iretq/sysretq returns to the original user context.
 * ================================================================ */
void do_sys_sigreturn(void) {
    if (!current->current_tf) {
        log_printf(LOG_LEVEL_ERR, "signal: sigreturn with no trapframe\n");
        do_exit_current(1);
        return;
    }

    if (!current->sig) {
        log_printf(LOG_LEVEL_WARN, "signal: sigreturn with no signal state\n");
        return;
    }

    if (current->sig->saved_rip) {
        /*
         * Restore the sigframe from the user stack. The sigframe was
         * placed at user_rsp - sizeof(struct sigframe) by check_signals(),
         * where user_rsp is the original RSP before signal delivery.
         *
         * Stack layout (low to high):
         *   [new_rsp]         = return addr (8 bytes) → consumed by handler's ret
         *   [new_rsp+8]       = trampoline (16 bytes)
         *   [new_rsp+24]      = sigframe (sizeof(struct sigframe) bytes)
         *   [orig user_rsp]   = original stack top
         *
         * new_rsp = user_rsp - (sizeof(sigframe) + 8 + TRAMPOLINE_SIZE)
         * sigframe is at: user_rsp - sizeof(sigframe)
         */
        uint64_t user_rsp = current->sig->saved_rsp;
        uint64_t frame_addr = user_rsp - sizeof(struct sigframe);

        struct sigframe frame;
        /* FIXED (v4.6.0): RPT-§7.3 — zero the local before copy_from_user:
         * the failure path used to restore ->blocked from uninitialised
         * stack memory (arbitrary signal masks, including unblocking
         * SIGKILL-adjacent state). */
        memset(&frame, 0, sizeof(frame));
        if (copy_from_user(&frame, (void *)(uintptr_t)frame_addr,
                           sizeof(frame)) == 0 &&
            frame.signo > 0 && frame.signo < NSIG) {
            /* Restore all general-purpose registers from the sigframe */
            current->current_tf->r15 = frame.r15;
            current->current_tf->r14 = frame.r14;
            current->current_tf->r13 = frame.r13;
            current->current_tf->r12 = frame.r12;
            /*
             * FIXED (v4.1.4): Preserve IF bit (0x200) in RFLAGS during
             * sigreturn.  The previous mask 0x3F7FD7 cleared bit 9 (IF),
             * disabling interrupts for user processes after signal handler
             * return.  New mask 0x3F7FF7 preserves IF.
             * FIXED (v4.2.4): Also mask IOPL bits (12-13, 0x3000).
             * The previous mask 0x3F7FF7 did not clear IOPL, allowing a
             * signal handler to elevate I/O privilege.  New mask 0x3F4FF7
             * clears IOPL, NT, TF, and AC while preserving IF.  (BUG-IOPL)
             * FIXED (v4.2.5): BUG-SIG-RFLAGS — The mask 0x3F4FF7 incorrectly
             * preserved TF (bit 8, 0x100), NT (bit 14, 0x4000), and AC
             * (bit 18, 0x40000).  Corrected mask 0x3F0CF7 clears these bits
             * while preserving IF (bit 9). */
            /* FIXED (v4.2.7): BUG-SIG-RFLAGS-IF — When returning to user
             * mode to run a signal handler, IF (bit 9) must be set (1)
             * because user-space always runs with interrupts enabled.
             * The previous mask 0x3F0CF7 incorrectly cleared IF.
             * New mask 0x3F0EF7 additionally sets IF while clearing
             * IOPL, NT, TF, and AC. */
            current->current_tf->r11 = (frame.rflags & 0x3F0CF7) | 0x200;  /* mask IOPL/NT/TF/AC, set IF */
            current->current_tf->r10 = frame.r10;
            current->current_tf->r9  = frame.r9;
            current->current_tf->r8  = frame.r8;
            current->current_tf->rsi = frame.rsi;
            current->current_tf->rdi = frame.rdi;
            current->current_tf->rdx = frame.rdx;
            current->current_tf->rcx = frame.rcx;
            current->current_tf->rax = frame.rax;
            current->current_tf->rip = frame.rip;
            current->current_tf->rsp = frame.rsp;
            /* FIXED (v4.9.3): C-SIG-REGS — the interrupted code must resume
             * with its own rbx/rbp, not the handler's. */
            current->current_tf->rbx = frame.rbx;
            current->current_tf->rbp = frame.rbp;
        } else {
            /* Fallback: restore RIP/RSP from saved context only */
            current->current_tf->rip = current->sig->saved_rip;
            current->current_tf->rsp = current->sig->saved_rsp;
        }

        current->sig->saved_rip = 0;
        current->sig->saved_rsp = 0;

        /* FIXED (v4.5.0): P1-SIGRETURN-RSP — restore the user RSP slot at
         * %gs:208 as well.  syscall.S:85 reloads the user stack pointer
         * from %gs:208 on the sysretq path, NOT from tf->rsp.  Previously
         * only tf->rsp was written, so after a signal return the CPU
         * restored the stale (trampoline-frame) RSP and the process ran
         * with a corrupted stack.  exec does this correctly (syscall.c),
         * which is the pattern followed here. */
        asm volatile ("mov %0, %%gs:208" :: "r"(current->current_tf->rsp) : "memory");

        /* FIXED (v4.2.8): BUG-SIGRETURN-MASK — Restore saved signal mask from sigframe.
         * FIXED (v4.6.0): RPT-§7.3 — if the sigframe could not be read back
         * (copy_from_user failure / bad signo) the delivery-time mask saved
         * in signal_state is authoritative; never restore stack garbage.
         * SIGKILL/SIGSTOP can never be blocked. */
        if (frame.signo > 0 && frame.signo < NSIG) {
            current->sig->blocked = frame.blocked &
                                    ((1ULL << NSIG) - 1) &
                                    ~((1ULL << SIGKILL) | (1ULL << SIGSTOP));
        } else {
            current->sig->blocked = current->sig->saved_blocked;
        }
        current->sig->saved_blocked = 0;

        log_printf(LOG_LEVEL_DEBUG, "signal: sigreturn restored RIP=%p RSP=%p\n",
                   (void *)current->current_tf->rip, (void *)current->current_tf->rsp);
    } else {
        log_printf(LOG_LEVEL_WARN, "signal: sigreturn with no saved context\n");
    }
}

/* ================================================================
 * do_signal_default
 * ================================================================ */
int signal_would_deliver(const struct task_struct *t) {
    /* FIXED (v4.5.1): SIG-EINTR — a pending signal only interrupts a
     * blocking wait if it would actually be delivered: ignored
     * handlers and default-ignored signals (SIGCHLD) must not turn a
     * timed wait into EINTR.  Observed in QEMU: bootstrap's orphan
     * SIGCHLD (from early create_task children) forced futex WAIT to
     * EINTR even though the timeout had legitimately expired.
     * FIXED (v4.6.0): RPT-§7.3 — the pending/blocked masks and the action
     * table are read under signal_lock (do_sys_kill modifies them from
     * other CPUs). */
    if (!t->sig) return 0;
    int result = 0;
    sig_lock();
    uint64_t pend = t->sig->pending & ~t->sig->blocked;
    for (int s = 1; s < NSIG; s++) {
        if (!(pend & (1ULL << s))) continue;
        const struct sigaction *a = &t->sig->actions[s];
        if (a->sa_handler == SIG_IGN) continue;
        if (s == SIGCHLD && a->sa_handler == SIG_DFL) continue;
        result = 1;
        break;
    }
    sig_unlock();
    return result;
}

void do_signal_default(int sig) {
    switch (sig) {
        case SIGKILL:
        case SIGTERM:
        case SIGINT:
            log_printf(LOG_LEVEL_INFO, "signal: terminating pid=%d on sig=%d\n",
                       current->pid, sig);
            do_exit_current(128 + sig);
            break;
        case SIGCHLD:
            break;
        case SIGCONT:
            /* FIXED (v4.6.0): RPT-§7.3 — default SIGCONT action: resume a
             * stopped task.  do_sys_kill() already cleared `stopped` before
             * waking us; nothing else to do. */
            break;
        case SIGSTOP:
            /*
             * FIXED (v4.6.0): RPT-§7.3 — SIGSTOP used to fall into the
             * "default" branch and TERMINATE the process.  POSIX says the
             * default action of SIGSTOP is to stop the process until
             * SIGCONT.  Stop here until SIGCONT (or a fatal signal) is
             * pending; the task is out of the ready tree while stopped.
             */
            /* If SIGCONT is already pending, it wins (POSIX: a process with
             * a pending SIGCONT is not stopped). */
            {
                int have_cont = 0;
                sig_lock();
                if (current->sig && (current->sig->pending & (1ULL << SIGCONT))) {
                    current->sig->pending &= ~(1ULL << SIGCONT);
                    have_cont = 1;
                }
                sig_unlock();
                if (have_cont) break;
            }
            log_printf(LOG_LEVEL_INFO, "signal: stopping pid=%d on SIGSTOP\n",
                       current->pid);
            current->stopped = 1;
            while (current->stopped) {
                /* A fatal pending signal must be able to kill a stopped
                 * task: let check_signals() continue with it. */
                if (current->sig && (current->sig->pending & (1ULL << SIGKILL)))
                    break;
                task_block_current();
                /* The `stopped` flag, not a distinct task_state, models the
                 * POSIX stop: task_wakeup() only knows TASK_BLOCKED, and
                 * SIGCONT clears `stopped` in do_sys_kill() before waking
                 * us, so the loop above terminates. */
                schedule();
                /* Woken (SIGCONT/SIGKILL): loop re-checks stopped. */
            }
            break;
        default:
            log_printf(LOG_LEVEL_INFO, "signal: terminating pid=%d on sig=%d\n",
                       current->pid, sig);
            do_exit_current(128 + sig);
            break;
    }
}

/* ================================================================
 * check_signals: Deliver pending signals
 *
 * Now with full user-handler support: pushes a sigframe onto the
 * user stack and redirects RIP/RSP in the trapframe.
 * ================================================================ */
void check_signals(void) {
    if (!current) return;
    if (!current->sig) return;
    if (current->sig->pending == 0) return;
    if (!current->current_tf) return;  /* no trapframe = kernel context, defer */

    struct signal_state *sig = current->sig;

    for (int s = 1; s < NSIG; ++s) {
        /* FIXED (v4.4.4): P1-10 — Signal pending: hold signal_lock for
         * pending bit operations.  Without the lock, concurrent signal
         * delivery from different CPUs can miss pending signals or
         * corrupt the bitmask.
         * FIXED (v4.6.0): RPT-§7.3 — use 1ULL shifts (1U << 31 is UB) and
         * copy the handler out under the same lock (the SIG_DFL/ignore
         * disposition cannot change under our feet mid-delivery). */
        sig_lock();
        if (!(sig->pending & (1ULL << s))) {
            sig_unlock();
            continue;
        }
        if (sig->blocked & (1ULL << s)) {
            sig_unlock();
            continue;
        }

        sig->pending &= ~(1ULL << s);
        sighandler_t handler = sig->actions[s].sa_handler;
        uint64_t sa_mask = sig->actions[s].sa_mask;
        sig_unlock();

        if (handler == SIG_DFL) {
            do_signal_default(s);
            return;
        }

        if (handler == SIG_IGN) {
            continue;
        }

        /*
         * User-defined handler: push sigframe onto user stack
         * and redirect execution to the handler.
         *
         * FIXED (v4.1.4): Prevent signal nesting.  If a signal handler is
         * already in progress (saved_rip != 0), defer delivery of new signals
         * until the current handler returns via sigreturn.  This prevents
         * the saved_rip/saved_rsp (the original user context) from being
         * overwritten, which would permanently lose the return context for
         * the first signal handler.  (BUG 4.9)
         */
        if (sig->saved_rip != 0) {
            /* Signal already being handled — defer this signal */
            /* FIXED (v4.4.4): P1-10 — hold signal_lock for re-queue */
            sig_lock();
            sig->pending |= (1ULL << s);  /* re-queue */
            sig_unlock();
            continue;
        }

        /*
         * User stack layout after setup (grows downward):
         *   [original RSP]      ← original top
         *   [sigframe]          ← saved registers
         *   [trampoline code]   ← mov eax, SYS_SIGRETURN; syscall (8 bytes)
         *   [return addr]       ← pointer to trampoline code
         *   [new RSP]           ← trapframe->rsp points here
         *
         * The handler is called with (signo) in RDI.
         * When it returns (ret), it pops the return address which
         * points to the trampoline code that calls syscall(SYS_SIGRETURN).
         *
         * Saved context is stored in per-task signal_state,
         * not in globals (fixes thread-safety issue).
         */
        uint64_t user_rsp = current->current_tf->rsp;

        /* Trampoline code: mov eax, SYS_SIGRETURN; syscall (7 bytes)
         * Named SIG_TRAMPOLINE_SIZE to avoid conflict with smp.h's TRAMPOLINE_SIZE */
        #define SIG_TRAMPOLINE_SIZE 16  /* 16-byte aligned for safety */
        uint64_t frame_size = sizeof(struct sigframe) + 8 + SIG_TRAMPOLINE_SIZE;

        /* Check user stack bounds */
        if (user_rsp < frame_size + 0x1000) {
            log_printf(LOG_LEVEL_ERR, "signal: user stack too small for sigframe\n");
            do_signal_default(s);
            return;
        }

        uint64_t new_rsp = user_rsp - frame_size;

        /* Validate new_rsp is still in user address space (not wrapped to kernel) */
        if (new_rsp > user_rsp) {
            log_printf(LOG_LEVEL_ERR, "signal: stack underflow detected\n");
            do_signal_default(s);
            return;
        }

        /*
         * FIXED (v4.1.4): Check that the signal frame falls within a
         * registered VMA.  Without this check, a signal frame could be
         * placed below the stack VMA boundary, overwriting the syscall
         * return address or other critical data on the stack.  (BUG 4.8)
         */
        if (!vma_find(current, new_rsp)) {
            log_printf(LOG_LEVEL_ERR, "signal: sigframe at %p outside VMA bounds\n",
                       (void *)(uintptr_t)new_rsp);
            do_signal_default(s);
            return;
        }

        /* Validate the entire trampoline + sigframe region is in valid user memory */
        size_t frame_total = 8 + SIG_TRAMPOLINE_SIZE + sizeof(struct sigframe);
        if (!user_addr_range_ok((const void *)(uintptr_t)new_rsp, frame_total) ||
            !user_pages_mapped((const void *)(uintptr_t)new_rsp, frame_total)) {
            log_printf(LOG_LEVEL_ERR, "signal: user stack region invalid at %p\n",
                       (void *)(uintptr_t)new_rsp);
            do_signal_default(s);
            return;
        }

        /* FIXED (v4.2.9): BUG-SIGNAL-SMAP — Enable SMAP only around
         * actual memcpy operations to user space, not the entire
         * frame/trampoline setup.  This minimizes the SMAP-disabled
         * window and prevents accidental kernel writes to user memory. */

        /* Build trampoline code in a kernel buffer */
        uint8_t tramp_buf[SIG_TRAMPOLINE_SIZE];
        memset(tramp_buf, 0, sizeof(tramp_buf));
        tramp_buf[0] = 0xB8;                        /* mov eax, imm32 */
        {
            uint32_t sigret = (uint32_t)SYS_SIGRETURN;
            tramp_buf[1] = (uint8_t)(sigret);
            tramp_buf[2] = (uint8_t)(sigret >> 8);
            tramp_buf[3] = (uint8_t)(sigret >> 16);
            tramp_buf[4] = (uint8_t)(sigret >> 24);
        }
        tramp_buf[5] = 0x0F;                        /* syscall */
        tramp_buf[6] = 0x05;

        /* Build sigframe on kernel stack */
        struct sigframe frame;
        memset(&frame, 0, sizeof(frame));
        frame.signo  = s;
        frame.r15    = current->current_tf->r15;
        frame.r14    = current->current_tf->r14;
        frame.r13    = current->current_tf->r13;
        frame.r12    = current->current_tf->r12;
        frame.r11    = current->current_tf->r11;
        frame.r10    = current->current_tf->r10;
        frame.r9     = current->current_tf->r9;
        frame.r8     = current->current_tf->r8;
        frame.rsi    = current->current_tf->rsi;
        frame.rdi    = current->current_tf->rdi;
        frame.rdx    = current->current_tf->rdx;
        frame.rcx    = current->current_tf->rcx;
        frame.rax    = current->current_tf->rax;
        frame.rip    = current->current_tf->rip;
        frame.rflags = current->current_tf->r11;  /* R11 holds RFLAGS from syscall entry */
        frame.rsp    = user_rsp;
        frame.blocked = sig->blocked;
        /* FIXED (v4.9.3): C-SIG-REGS — preserve the callee-saved registers
         * the handler is allowed to clobber. */
        frame.rbx    = current->current_tf->rbx;
        frame.rbp    = current->current_tf->rbp;

        /* Store saved context in per-task signal_state (thread-safe) */
        sig->saved_rsp = frame.rsp;
        sig->saved_rip = frame.rip;
        /* FIXED (v4.6.0): RPT-§7.3 — remember the mask to restore if the
         * sigframe cannot be read back on sigreturn. */
        sig->saved_blocked = sig->blocked;

        /* Copy sigframe to user stack with SMAP temporarily disabled.
         * FIXED (v4.6.0): the raw `stac`/`clac` instructions are #UD on CPUs
         * without SMAP; use the pagetable.h helpers, which CPUID-check first
         * and are no-ops when SMAP is unavailable. */
        {
            uint64_t frame_addr = new_rsp + 8 + SIG_TRAMPOLINE_SIZE;
            stac();
            memcpy((void *)(uintptr_t)frame_addr, &frame, sizeof(frame));
            clac();
        }

        /*
         * Modify trapframe: redirect to handler.
         *
         * FIXED (v4.6.0): RPT-§4.17 — the syscall return path is sysretq,
         * which takes the user RIP from RCX and the user RFLAGS from R11
         * (both popped from the trapframe in arch/x86_64/syscall.S).  The
         * old code only wrote ->rip and ->rsp, so the CPU returned to the
         * ORIGINAL user RIP with the new (lower) RSP: user signal handlers
         * never ran, the process faulted on a corrupted stack, and the
         * non-zero saved_rip then defered every later custom signal
         * forever.  The execve fix (syscall.c) documents the required
         * three-field contract: rcx = RIP, rip = RIP (signal context),
         * rsp = new user RSP.  gs:208 is updated as well for coherence
         * (syscall.S re-captures it from trapframe->rsp on the way out).
         */
        current->current_tf->rcx = (uint64_t)(uintptr_t)handler; /* sysretq RIP */
        current->current_tf->rip = (uint64_t)(uintptr_t)handler; /* signal-delivery context */
        current->current_tf->rsp = new_rsp;                      /* sysretq user RSP */
        current->current_tf->rdi = (uint64_t)s;  /* arg0 = signo */
        asm volatile ("mov %0, %%gs:208" :: "r"(new_rsp) : "memory");

        /* Write return address and trampoline to user stack with SMAP temporarily disabled.
         * FIXED (v4.6.0): checked stac()/clac() (SMAP-less CPUs are #UD on
         * the raw instructions). */
        {
            uint64_t ret_addr = new_rsp + 8;
            stac();
            memcpy((void *)(uintptr_t)new_rsp, &ret_addr, sizeof(ret_addr));
            memcpy((void *)(uintptr_t)(new_rsp + 8), tramp_buf, SIG_TRAMPOLINE_SIZE);
            clac();
        }

        /*
         * Block the signal being delivered AND any additional signals
         * specified in sa_mask during handler execution.
         * FIXED (v4.2.3): Previously only the delivered signal was blocked,
         * ignoring sa_mask which allows users to specify additional signals
         * to be blocked during handler execution (POSIX requirement).
         */
        /*
         * FIXED (v4.7.2): SIGKILL and SIGSTOP can never be blocked.  A
         * handler whose sa_mask named them made the process immune to
         * SIGKILL for the duration of the handler (audit S-A8); sigreturn
         * already strips them, so the two paths disagreed.
         */
        sig->blocked |= (1ULL << s) |
                        (sa_mask & ~((1ULL << SIGKILL) | (1ULL << SIGSTOP)));

        log_printf(LOG_LEVEL_DEBUG, "signal: delivering sig=%d handler=%p\n",
                   s, (void *)handler);
        return;
    }
}

/* ================================================================
 * signal_raise_current — Lead-frozen interface (RPT-§8.2/§4.17)
 *
 * Queue @signo on the current task and deliver it immediately through the
 * normal signal machinery (including the SYSRET RCX contract).  Used by
 * the exception dispatcher (boot-arch, kernel/exception.c) to turn
 * user-mode #DE/#UD/#GP/#NP/#SS into SIGFPE/SIGILL/SIGSEGV instead of
 * panicking the whole machine.
 *
 * Return value:
 *    0  signal was queued and handled now (a user handler was entered, or
 *       the default action was SIG_IGN/SIGCONT-type).
 *   <0  cannot be delivered right now (invalid signal, no memory, blocked
 *       by the signal mask, or a kernel context without a trapframe).  The
 *       signal stays queued in that case and will be delivered by
 *       check_signals() at the next syscall-return point.
 * ================================================================ */
int signal_raise_current(int signo) {
    if (!current) return -EINVAL;
    if (signo < 1 || signo >= NSIG) return -EINVAL;

    if (!current->sig) {
        current->sig = signal_alloc();
        if (!current->sig) return -ENOMEM;
    }

    sig_lock();
    current->sig->pending |= (1ULL << signo);
    int blocked = (current->sig->blocked & (1ULL << signo)) != 0;
    sighandler_t handler = current->sig->actions[signo].sa_handler;
    sig_unlock();

    if (blocked) return -EAGAIN;

    if (!current->current_tf) {
        /* No trapped user frame to redirect (kernel thread or exception
         * context).  If the disposition is the default action, the signal
         * semantics are still meaningful — apply them here; a user handler
         * needs a trapframe and stays pending. */
        if (handler == SIG_DFL) {
            sig_lock();
            current->sig->pending &= ~(1ULL << signo);
            sig_unlock();
            do_signal_default(signo);
            return 0;
        }
        if (handler == SIG_IGN) {
            sig_lock();
            current->sig->pending &= ~(1ULL << signo);
            sig_unlock();
            return 0;
        }
        return -EAGAIN;
    }

    check_signals();

    /* If it is still pending, the delivery was deferred (already inside a
     * handler, or another signal was delivered first). */
    sig_lock();
    int delivered = (current->sig->pending & (1ULL << signo)) == 0;
    sig_unlock();
    return delivered ? 0 : -EAGAIN;
}

/* ================================================================
 * signal_child_event
 * ================================================================ */
void signal_child_event(struct task_struct *child, int event) {
    (void)event;
    /*
     * FIXED (v4.2.3): Protect child->parent access with child_lock
     * to prevent UAF if the parent is being freed concurrently.
     * (BUG-PROC-08)
     */
    spin_lock((spinlock_t*)&child->child_lock);
    struct task_struct *parent = child->parent;
    if (!parent || parent->state == TASK_DEAD) {
        spin_unlock((spinlock_t*)&child->child_lock);
        return;
    }
    int parent_pid = parent->pid;
    spin_unlock((spinlock_t*)&child->child_lock);
    do_sys_kill(parent_pid, SIGCHLD);
}

/*
 * FIXED (v4.1.4): Reset caught signals to SIG_DFL on exec.
 * POSIX requires that signals with custom handlers (not SIG_DFL or
 * SIG_IGN) are reset to SIG_DFL, and pending signals are cleared.
 * (BUG 4.5)
 */
void signal_reset_on_exec(struct task_struct *task) {
    if (!task || !task->sig) return;

    for (int i = 1; i < NSIG; i++) {
        /* Skip SIGKILL and SIGSTOP — they can't be caught */
        if (i == SIGKILL || i == SIGSTOP) continue;

        if (task->sig->actions[i].sa_handler != SIG_DFL &&
            task->sig->actions[i].sa_handler != SIG_IGN) {
            task->sig->actions[i].sa_handler = SIG_DFL;
            task->sig->actions[i].sa_flags = 0;
        }
    }

    /* FIXED (v4.4.4): P1-10 — hold signal_lock for clearing pending/blocked
     * bitmasks to prevent race with concurrent do_sys_kill from another CPU.
     * FIXED (v4.6.0): RPT-§7.3 — also drop stale handler-return context:
     * after execve there is no in-flight handler, and a stale saved_rip
     * would defer every future custom signal indefinitely. */
    sig_lock();
    task->sig->pending = 0;
    task->sig->blocked = 0;
    task->sig->saved_rip = 0;
    task->sig->saved_rsp = 0;
    task->sig->saved_blocked = 0;
    sig_unlock();
}
