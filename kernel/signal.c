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
#include "user_copy.h"       /* FIXED (v4.12.0): P2-15 — protected sigframe copy */
#include "capability.h"      /* FIXED (v4.12.0): §6.A A3 — per-target kill authority */
#include "smp.h"
#include "mem.h"
#include <string.h>
#include <stdint.h>

static spinlock_t signal_lock = {0};

/*
 * FIXED (v4.13.0): AUDIT-P1-3 — user-mode return targets (sa_handler and the
 * sigreturn frame's RIP/RCX/RSP) must be canonical low-half addresses.
 * SYSRET loads RIP from RCX at CPL0; a non-canonical value raises #GP in
 * ring 0 and panics the machine (the CVE-2014-4699 failure class).  A user
 * task can install any handler via sigaction and writes its own sigframe,
 * so both the install point and the restore point validate.
 */
static inline int signal_user_addr_ok(uint64_t addr) {
    return addr < 0x0000800000000000ULL;
}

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

/*
 * FIXED (v4.15.0): P2-3 — lazy allocation of task->sig must happen under
 * signal_lock.  sys_sigaction() and signal_raise_current() used to allocate
 * outside the lock while signal_post() on another CPU installed its own
 * allocation under the lock: the loser's allocation leaked, the pending bit
 * it had set (SIGKILL included) vanished with the replaced structure, and
 * the task could miss the signal entirely.  Caller holds sig_lock.
 */
static struct signal_state *signal_ensure_locked(struct task_struct *t) {
    if (!t->sig) t->sig = signal_alloc();
    return t->sig;
}

/*
 * FIXED (v4.15.1): P1-A — atomic sigprocmask support for syscall.c.
 * The v4.15.0 fix routed sigaction() and signal_raise_current() through
 * signal_ensure_locked(), but sys_sigprocmask() still allocated current->sig
 * outside the lock: a signal posted on another CPU in that window was stored
 * into an allocation this CPU then replaced, losing the pending bit (SIGKILL
 * included) and leaking the old structure.  The allocation AND the mask
 * update now happen under the same signal_lock that signal_post() takes.
 */
int signal_procmask_apply(int how, int has_new, uint64_t new_set,
                          uint64_t *old_out) {
    if (!current) return -1;
    sig_lock();
    if (!signal_ensure_locked(current)) {
        sig_unlock();
        return -1;
    }
    uint64_t old = current->sig->blocked;
    if (has_new) {
        uint64_t nb = old;
        switch (how) {
        case 0: nb |= new_set; break;        /* SIG_BLOCK */
        case 1: nb &= ~new_set; break;       /* SIG_UNBLOCK */
        case 2: nb = new_set; break;         /* SIG_SETMASK */
        default: break;
        }
        /* SIGKILL and SIGSTOP cannot be blocked (POSIX). */
        nb &= ~((1ULL << SIGKILL) | (1ULL << SIGSTOP));
        current->sig->blocked = nb;
    }
    sig_unlock();
    if (old_out) *old_out = old;
    return 0;
}

/* ================================================================
 * FIXED (v4.11.0): P2-17 — read-only/executable signal trampoline page.
 *
 * A user signal handler returns by `ret`-ing to a tiny trampoline that
 * executes `mov eax, SYS_SIGRETURN; syscall`.  That trampoline used to be
 * COPIED ONTO THE USER STACK and executed from there, so every signal
 * required an executable stack:
 *   - it is a W^X violation (the stack is user-writable and executable at
 *     the same time), and
 *   - it broke as soon as the stack really carries NX: the ELF loader maps
 *     the user stack PTE_NX (elfloader.c), so returning from a handler in an
 *     exec'd program would #PF on the trampoline.  Only the two-page
 *     fallback stack (mapped without NX) kept this working, which is why the
 *     in-kernel signal self-tests passed.
 *
 * The trampoline now lives in a dedicated, lazily-mapped page: read-only +
 * executable, no VMA (so munmap/mprotect cannot touch it, and it is not
 * inherited as data).  The stack only receives the sigframe (data) and the
 * handler return address, so a NX stack is fine.  The first signal delivery
 * in an address space maps it; fork inherits the read-only COW mapping and
 * exec builds a fresh address space, so it is mapped again on demand.
 *
 * SIG_TRAMP_VA is the last page of the canonical user range: above the
 * stack ASLR region (ASLR_STACK_BASE..+1GiB) and above ASLR_MMAP_LIMIT, so
 * no in-tree allocator can ever place a mapping there.
 * ================================================================ */
#define SIG_TRAMP_VA   0x00007FFFFFFFF000ULL
static spinlock_t sig_tramp_lock = {0};

/* Fill one page with: mov eax, SYS_SIGRETURN ; syscall ; rest zeros. */
static void sig_tramp_fill(uint8_t *p) {
    memset(p, 0, PAGE_SIZE);
    uint32_t nr = (uint32_t)SYS_SIGRETURN;
    p[0] = 0xB8;                       /* mov eax, imm32 */
    p[1] = (uint8_t)(nr);
    p[2] = (uint8_t)(nr >> 8);
    p[3] = (uint8_t)(nr >> 16);
    p[4] = (uint8_t)(nr >> 24);
    p[5] = 0x0F;                       /* syscall */
    p[6] = 0x05;
}

/*
 * sig_trampoline_addr: return the user VA of the trampoline page, mapping it
 * on first use.  Returns 0 when no user address space is active (the
 * bootstrap/kernel context used by the in-kernel self-tests) or when the page
 * cannot be allocated; the caller then falls back to the historical
 * stack-resident trampoline, which is correct for the kernel-CR3 case (those
 * pages are mapped without NX) and at worst reproduces the old W^X weakness
 * on OOM.
 */
static uint64_t sig_trampoline_addr(void) {
    if (!current || !current->cr3) return 0;
    if (current->cr3 == get_kernel_cr3()) return 0;

    spin_lock(&sig_tramp_lock);
    uint64_t pte = pagetable_get_pte(current->cr3, SIG_TRAMP_VA);
    if (pte & PTE_PRESENT) {
        spin_unlock(&sig_tramp_lock);
        return SIG_TRAMP_VA;
    }

    void *phys = alloc_page();
    if (!phys) {
        spin_unlock(&sig_tramp_lock);
        log_printf(LOG_LEVEL_WARN,
                   "signal: no page for RO trampoline, using the stack copy\n");
        return 0;
    }

    /* alloc_page() returns an identity-mapped address on this kernel, but
     * large-memory machines can hand out pages above the 1 GiB identity map;
     * reach those through the kernel window instead. */
    uint64_t pa = (uint64_t)(uintptr_t)phys;
    uint8_t *kva;
    if (pa < KERNEL_PHYS_MAX) {
        kva = (uint8_t *)(uintptr_t)pa;
    } else {
        kva = (uint8_t *)kernel_window_ptr(pa);
    }
    if (!kva) {
        free_page(phys);
        spin_unlock(&sig_tramp_lock);
        log_printf(LOG_LEVEL_WARN,
                   "signal: trampoline page not reachable, using the stack copy\n");
        return 0;
    }
    sig_tramp_fill(kva);

    /* PTE_USER + PRESENT, no PTE_RW and no PTE_NX: read-only executable. */
    if (map_user_page(current->cr3, SIG_TRAMP_VA, pa, PTE_PRESENT) != 0) {
        free_page(phys);
        spin_unlock(&sig_tramp_lock);
        log_printf(LOG_LEVEL_WARN,
                   "signal: cannot map RO trampoline, using the stack copy\n");
        return 0;
    }
    spin_unlock(&sig_tramp_lock);
    return SIG_TRAMP_VA;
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

    if (!signal_ensure_locked(target)) {
        sig_unlock();
        return -1;
    }
    __atomic_fetch_or(&target->sig->pending, (uint64_t)(1ULL << sig), __ATOMIC_SEQ_CST);
    /* FIXED (v4.13.0): AUDIT-P1-10 — publish the pending bit before reading
     * target->state (Dekker pairing with task_block_current's re-test). */
    __sync_synchronize();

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
     * errors on every rejection path.
     * FIXED (v4.12.0): §6.A A3 — sig == 0 is not "invalid", it is the POSIX
     * existence/permission probe: kill(pid, 0) delivers nothing and reports
     * whether the target exists and may be signalled.  Rejecting it (the old
     * behaviour) broke every shell and library that asks "is this process
     * still alive?" that way. */
    if (sig < 0 || sig >= NSIG) {
        if (current) current->t_errno = EINVAL;
        return -1;
    }
    /*
     * FIXED (v4.12.0): §6.A A3 — process-group signalling.
     *
     * kill(-pgid) and kill(0) used to be rejected with EINVAL, so POSIX job
     * control could not work at all: the shell's ^C could only reach the
     * foreground process itself, never the pipeline it started, and there was
     * no way to terminate a group.  Negative pids are now resolved as process
     * groups, and pid == -1 is the POSIX "every process I may signal" case
     * (init stays protected by the check below).
     *
     * Delivery goes through do_sys_kill() on each group leader so the
     * per-thread fan-out and the init/capability rules are unchanged.  An
     * empty group set is ESRCH, also per POSIX.
     */
    if (pid <= 0) {
        int pgid = (pid == 0) ? (current ? current->pgid : 1) : -pid;

        if (pid == -1) {
            /* Broadcast: every live process except init (protected below).
             * Only group LEADERS (pid == tgid) are targeted so the per-thread
             * fan-out inside do_sys_kill() does not post the same signal once
             * per thread of a group. */
            int found = 0, delivered = 0, denied = 0, orphan_live = 0;
            for (int p = 2; p < 8192; p++) {
                struct task_struct *t = task_get_by_pid(p);
                if (!t) continue;
                int is_leader = (t->pid == t->tgid);
                /* FIXED (v4.15.1): P3-4 — zombies are dead for signalling
                 * purposes: a group of reaped-but-not-yet-waited tasks used
                 * to count as found/delivered, so kill(-pgid) reported
                 * success for a group with no live process left. */
                int dead = (t->state == TASK_ZOMBIE || t->state == TASK_DEAD);
                task_put(t);
                if (dead) continue;
                if (!is_leader) { if (!orphan_live) orphan_live = p; continue; }
                found++;
                if (sig == 0) continue;      /* liveness probe: no delivery */
                if (!cap_can_kill(current, p)) { denied++; continue; }
                if (do_sys_kill(p, sig) == 0) delivered++;
            }
            /* A thread group whose leader already exited but whose threads
             * are still alive: deliver through a live member (its tgid
             * fan-out reaches the group). */
            if (found == 0 && orphan_live) {
                found = 1;
                if (sig != 0) {
                    if (!cap_can_kill(current, orphan_live)) denied++;
                    else if (do_sys_kill(orphan_live, sig) == 0) delivered++;
                }
            }
            if (found == 0) {
                if (current) current->t_errno = ESRCH;
                return -1;
            }
            if (sig == 0) return 0;
            if (delivered == 0) {
                /* FIXED (v4.13.0): AUDIT §7 #1 — "exists but not permitted"
                 * is EPERM, not ESRCH. */
                if (current) current->t_errno = (denied > 0) ? EPERM : ESRCH;
                return -1;
            }
            return 0;
        }

        /* FIXED (v4.13.0): AUDIT §7 #1 — per-group leader scan with no fixed
         * 64-entry buffer: a process group with more than 64 leaders used to
         * be silently truncated while kill() still returned 0. */
        int found = 0, delivered = 0, denied = 0, orphan_live = 0;
        for (int p = 2; p < 8192; p++) {
            struct task_struct *t = task_get_by_pid(p);
            if (!t) continue;
            int member = (t->pgid == pgid);
            int is_leader = (t->pid == t->tgid && member);
            /* FIXED (v4.15.1): P3-4 — skip zombies (dead, awaiting reap). */
            int dead = (t->state == TASK_ZOMBIE || t->state == TASK_DEAD);
            task_put(t);
            if (dead || !member) continue;
            if (!is_leader) { if (!orphan_live) orphan_live = p; continue; }
            found++;
            if (sig == 0) continue;
            /* Same per-target authority check the single-pid path gets from
             * wrap_sys_kill(); without it a group kill would bypass euid. */
            if (!cap_can_kill(current, p)) { denied++; continue; }
            if (do_sys_kill(p, sig) == 0) delivered++;
        }
        /* Live threads of a group whose leader already exited (zombie/reaped):
         * still part of the group — deliver through a live member. */
        if (found == 0 && orphan_live) {
            found = 1;
            if (sig != 0) {
                if (!cap_can_kill(current, orphan_live)) denied++;
                else if (do_sys_kill(orphan_live, sig) == 0) delivered++;
            }
        }
        if (found == 0) {
            if (current) current->t_errno = ESRCH;
            return -1;
        }
        if (sig == 0) return 0;              /* liveness probe: the group exists */
        if (delivered == 0) {
            if (current) current->t_errno = (denied > 0) ? EPERM : ESRCH;
            return -1;
        }
        return 0;
    }

    struct task_struct *target = task_get_by_pid(pid);
    if (!target) {
        if (current) current->t_errno = ESRCH;
        return -1;
    }

    /* FIXED (v4.12.0): §6.A A3 — the probe returns here, before the init
     * protection and the delivery path: existence is all sig==0 asks about. */
    if (sig == 0) {
        task_put(target);
        return 0;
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
        /* FIXED (v4.13.0): AUDIT-P1-11 — 16-slot buffer silently signalled
         * only the first 16 threads of a group while MAX_THREADS_PER_GROUP
         * is 64; size it to the real per-group limit. */
        int members[MAX_THREADS_PER_GROUP + 1];
        int n = sched_collect_thread_group(target->tgid, members,
                                           MAX_THREADS_PER_GROUP + 1);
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
    /* FIXED (v4.11.0): P1-14 — every failure path now sets the caller's
     * errno.  The old code returned -1 without touching t_errno, so
     * syscall_trap() (which only converts a non-zero errno) handed user
     * space a bare -1 and libc reported a stale errno value. */
    if (signo < 1 || signo >= NSIG) {
        if (current) current->t_errno = EINVAL;
        return -1;
    }
    /* FIXED (v4.6.0): RPT-§7.3 — SIGSTOP cannot be caught or ignored. */
    if (signo == SIGKILL || signo == SIGSTOP) {
        if (current) current->t_errno = EINVAL;
        return -1;
    }

    /* FIXED (v4.6.0): RPT-§7.3 — copy the new action into a kernel-local
     * first.  The old code copied the old action out to user memory before
     * reading the new one, so sigaction(sig, &act, &act) (act == oldact,
     * a legal POSIX alias) installed the OLD action back instead of the
     * requested one. */
    struct sigaction newact;
    int have_new = 0;
    if (act) {
        if (copy_from_user(&newact, act, sizeof(newact)) != 0) {
            if (current) current->t_errno = EFAULT;
            return -1;
        }
        /* FIXED (v4.13.0): AUDIT-P1-3 — reject a non-canonical handler
         * address at installation (SIG_DFL=0 and SIG_IGN=1 are the
         * distinguished non-address values). */
        if (newact.sa_handler != SIG_DFL && newact.sa_handler != SIG_IGN &&
            !signal_user_addr_ok((uint64_t)(uintptr_t)newact.sa_handler)) {
            if (current) current->t_errno = EINVAL;
            return -1;
        }
        have_new = 1;
    }

    /* FIXED (v4.15.0): P2-3 — allocate under signal_lock (see helper). */
    sig_lock();
    if (!signal_ensure_locked(current)) {
        sig_unlock();
        current->t_errno = ENOMEM;
        return -1;
    }
    struct sigaction old = current->sig->actions[signo];
    if (have_new) current->sig->actions[signo] = newact;
    sig_unlock();

    if (oldact) {
        /* FIXED (v4.6.0): RPT-§7.3 — oldact write is lock-free (local copy). */
        if (copy_to_user(oldact, &old, sizeof(old)) != 0) {
            current->t_errno = EFAULT;
            return -1;
        }
    }

    return 0;
}

/* ================================================================
 * FIXED (v4.14.0): P2-5 — signal frame placement and SysV stack alignment
 *
 * The AMD64 SysV ABI promises a handler RSP % 16 == 8 on entry (as if a
 * CALL had just pushed the return address; the handler's own push then
 * makes it 16-byte aligned so aligned SSE accesses work).  The old code
 * used new_rsp = user_rsp - frame_size with frame_size = sizeof(sigframe)
 * + 8 + 16 = 192 (0 mod 16), so an interrupted context whose RSP was
 * 16-byte aligned entered the handler with RSP % 16 == 0 and a movaps on
 * its stack raised #GP.  Round down to an RSP that is 8 mod 16 while
 * keeping new_rsp <= user_rsp - frame_size (return slot, trampoline slot
 * and frame all live above it).  That may leave an 8-byte alignment gap
 * directly below user_rsp, so do_sys_sigreturn() must derive the frame
 * address through the same helper rather than assuming
 * "user_rsp - sizeof(sigframe)".
 *
 * Layout (low to high):
 *   [new_rsp]                         return address (8)
 *   [new_rsp + 8]                     trampoline slot (16)
 *   [new_rsp + 8 + 16]                struct sigframe (168)
 *   [user_rsp]                        original interrupted RSP (saved in frame.rsp)
 * ================================================================ */
#define SIG_TRAMPOLINE_SIZE 16
_Static_assert((sizeof(struct sigframe) & 0xF) == 8,
               "sigframe size must be 8 mod 16 for the handler-ABI formula");
static uint64_t sigframe_new_rsp(uint64_t user_rsp) {
    uint64_t frame_size = sizeof(struct sigframe) + 8 + SIG_TRAMPOLINE_SIZE;
    return ((user_rsp - frame_size - 8) & ~0xFULL) + 8;
}
static uint64_t sigframe_addr_for(uint64_t user_rsp) {
    return sigframe_new_rsp(user_rsp) + 8 + SIG_TRAMPOLINE_SIZE;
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
         * Restore the sigframe from the user stack.  check_signals()
         * placed it at new_rsp + 8 + SIG_TRAMPOLINE_SIZE, where new_rsp is
         * the 16-byte-ABI-aligned frame base derived from the original RSP
         * (user_rsp) by sigframe_new_rsp().  FIXED (v4.14.0): P2-5 — the
         * frame is NOT always at user_rsp - sizeof(sigframe) any more
         * because an alignment gap may sit below it; use the same helper.
         *
         * Stack layout (low to high):
         *   [new_rsp]         = return addr (8 bytes) → consumed by handler's ret
         *   [new_rsp+8]       = trampoline (16 bytes)
         *   [new_rsp+24]      = sigframe (sizeof(struct sigframe) bytes)
         *   (optional 8-byte alignment gap)
         *   [orig user_rsp]   = original stack top
         */
        uint64_t user_rsp = current->sig->saved_rsp;
        uint64_t frame_addr = sigframe_addr_for(user_rsp);

        struct sigframe frame;
        /* FIXED (v4.6.0): RPT-§7.3 — zero the local before copy_from_user:
         * the failure path used to restore ->blocked from uninitialised
         * stack memory (arbitrary signal masks, including unblocking
         * SIGKILL-adjacent state). */
        memset(&frame, 0, sizeof(frame));
        if (copy_from_user(&frame, (void *)(uintptr_t)frame_addr,
                           sizeof(frame)) == 0 &&
            frame.signo > 0 && frame.signo < NSIG &&
            /* FIXED (v4.13.0): AUDIT-P1-3 — only restore a user-mode context
             * whose SYSRET targets (RCX=RIP and RSP) are canonical user
             * addresses; a forged frame must not panic ring 0. */
            signal_user_addr_ok(frame.rcx) &&
            signal_user_addr_ok(frame.rip) &&
            signal_user_addr_ok(frame.rsp)) {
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
            /*
             * Fallback: restore RIP/RSP from saved context only.
             * FIXED (v4.15.0): P2-1 — SYSRET takes the user RIP from RCX
             * (syscall.S pops it from the trapframe), not from ->rip.  The
             * old fallback left RCX holding the SYS_SIGRETURN argument, so
             * the CPU returned to the sigreturn trampoline's tail (`00 00`
             * = add %al,(%rax)) and the task died on a user-mode fault.
             * Mirror the full-context path: rcx = RIP, rip = RIP.
             */
            current->current_tf->rcx = current->sig->saved_rip;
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

/*
 * FIXED (v4.15.0): P2-4 — SIGKILL-only pending test for uninterruptible waits
 * (kernel mutexes).  Reads the pending mask under signal_lock; SIGKILL cannot
 * be blocked, so no blocked-mask test is needed.
 */
int signal_kill_pending(const struct task_struct *t) {
    if (!t || !t->sig) return 0;
    int result;
    sig_lock();
    result = (t->sig->pending & (1ULL << SIGKILL)) != 0;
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
                 * task: let check_signals() continue with it.
                 * FIXED (v4.13.0): AUDIT-P2-11 — only SIGKILL was checked,
                 * so SIGTERM/SIGINT/SIGHUP... (default-terminate) left a
                 * stopped process stopped forever (POSIX: a pending fatal
                 * signal resumes the process). */
                int leave = 0;
                if (current->sig) {
                    sig_lock();
                    uint64_t pend = current->sig->pending & ~current->sig->blocked;
                    for (int s = 1; s < NSIG; s++) {
                        if (!(pend & (1ULL << s))) continue;
                        if (s == SIGKILL) { leave = 1; break; }
                        const struct sigaction *sa = &current->sig->actions[s];
                        if (sa->sa_handler == SIG_DFL &&
                            s != SIGCHLD && s != SIGCONT && s != SIGSTOP) {
                            leave = 1; break;
                        }
                    }
                    sig_unlock();
                }
                if (leave) break;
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

        /* FIXED (v4.13.0): AUDIT-P1-3 — defence in depth: never program a
         * non-canonical handler into the SYSRET RIP slot.  The action table
         * is only reachable through do_sys_sigaction(), which now rejects
         * such values; treat anything else as the default action. */
        if (!signal_user_addr_ok((uint64_t)(uintptr_t)handler)) {
            do_signal_default(s);
            return;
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
        /*
         * NOTE (a6 audit): the report's P1-10 ("SIGKILL deferred while a user
         * handler runs") does NOT reproduce: SIGKILL can never acquire a user
         * handler (do_sys_sigaction rejects it with EINVAL, the action table
         * therefore always holds SIG_DFL for it) and sigprocmask strips
         * SIGKILL/SIGSTOP from the blocked mask, so the SIG_DFL branch above
         * always terminates the process immediately — even when saved_rip is
         * non-zero.  The re-queue branch below is only reachable for
         * catchable signals.  No code change is needed here.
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
        uint64_t frame_size = sizeof(struct sigframe) + 8 + SIG_TRAMPOLINE_SIZE;

        /* Check user stack bounds */
        if (user_rsp < frame_size + 0x1000) {
            log_printf(LOG_LEVEL_ERR, "signal: user stack too small for sigframe\n");
            do_signal_default(s);
            return;
        }

        /*
         * FIXED (v4.14.0): P2-5 — place the handler stack so that its
         * entry RSP % 16 == 8 (SysV AMD64 ABI).  This can be up to 8
         * bytes lower than the old user_rsp - frame_size; the frame
         * address is computed with sigframe_addr_for() below and on
         * sigreturn.  frame.rsp still records the ORIGINAL user_rsp so
         * rt_sigreturn restores the interrupted stack exactly.
         */
        uint64_t new_rsp = sigframe_new_rsp(user_rsp);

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

        /* FIXED (v4.11.0): P2-17 — resolve (and lazily map) the read-only
         * executable trampoline page.  Non-zero: the handler's return address
         * points into that page and NOTHING executable is written to the user
         * stack, which keeps working on the NX user stacks the ELF loader
         * maps.  Zero: no user address space / OOM -> fall back to the
         * historical stack-resident copy below. */
        uint64_t tramp_va = sig_trampoline_addr();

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
         * and are no-ops when SMAP is unavailable.
         *
         * FIXED (v4.12.0): P2-15 (residual half) — this was the last raw
         * `stac(); memcpy(); clac();` user write in the tree.  The region was
         * validated with user_pages_mapped() above, but a CLONE_VM sibling
         * thread can munmap()/mremap() the stack between that validation and
         * this memcpy — and between the validation and here there is even a
         * trampoline-page allocation.  The resulting KERNEL-mode not-present
         * #PF is not in the user-copy exception table, so pf_handler_c()
         * treated it as a kernel bug and panicked.  Routing the write through
         * ucopy_to_user() puts it behind __ex_table: a vanished mapping now
         * returns -EFAULT and we fail closed through the same path as the
         * other "stack unusable" branches above. */
        {
            /* FIXED (v4.14.0): P2-5 — same placement helper as sigreturn. */
            uint64_t frame_addr = sigframe_addr_for(user_rsp);
            if (ucopy_to_user((void *)(uintptr_t)frame_addr, &frame,
                              sizeof(frame)) != 0) {
                log_printf(LOG_LEVEL_ERR,
                           "signal: sigframe write faulted at %p (signal %d)\n",
                           (void *)(uintptr_t)frame_addr, (int)s);
                do_signal_default(s);
                return;
            }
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

        /*
         * Write the handler return address (and, on the fallback path, the
         * trampoline bytes) to the user stack with SMAP temporarily disabled.
         * FIXED (v4.6.0): checked stac()/clac() (SMAP-less CPUs are #UD on
         * the raw instructions).
         * FIXED (v4.11.0): P2-17 — with a mapped RO trampoline page the
         * stack slot at new_rsp+8 stays unused padding: the page layout is
         * kept (8 + SIG_TRAMPOLINE_SIZE reserved) so do_sys_sigreturn()'s
         * frame-address arithmetic is unchanged.
         * FIXED (v4.12.0): P2-15 — the raw stac/memcpy/clac writes are gone;
         * every user write here goes through the exception-table primitive,
         * so a stack mapping that disappears under us is an -EFAULT and not a
         * kernel #PF panic.  A failed return-address write also unwinds the
         * sigframe we already published (best effort: the process is being
         * killed through do_signal_default(s) anyway, but a stale frame must
         * not make a later sigreturn resume the wrong context).
         */
        {
            uint64_t ret_addr = (tramp_va != 0) ? tramp_va : (new_rsp + 8);
            int wr_ok = (ucopy_to_user((void *)(uintptr_t)new_rsp, &ret_addr,
                                       sizeof(ret_addr)) == 0);
            if (wr_ok && tramp_va == 0) {
                uint8_t tramp_buf[SIG_TRAMPOLINE_SIZE];
                memset(tramp_buf, 0, sizeof(tramp_buf));
                uint32_t sigret = (uint32_t)SYS_SIGRETURN;
                tramp_buf[0] = 0xB8;            /* mov eax, imm32 */
                tramp_buf[1] = (uint8_t)(sigret);
                tramp_buf[2] = (uint8_t)(sigret >> 8);
                tramp_buf[3] = (uint8_t)(sigret >> 16);
                tramp_buf[4] = (uint8_t)(sigret >> 24);
                tramp_buf[5] = 0x0F;            /* syscall */
                tramp_buf[6] = 0x05;
                wr_ok = (ucopy_to_user((void *)(uintptr_t)(new_rsp + 8),
                                       tramp_buf, SIG_TRAMPOLINE_SIZE) == 0);
            }
            if (!wr_ok) {
                log_printf(LOG_LEVEL_ERR,
                           "signal: handler return slot unwritable at %p (signal %d)\n",
                           (void *)(uintptr_t)new_rsp, (int)s);
                /* Forget the half-built frame so sigreturn cannot resume it. */
                sig_lock();
                sig->saved_rip = 0;
                sig->saved_rsp = 0;
                sig_unlock();
                do_signal_default(s);
                return;
            }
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
         * FIXED (v4.11.0): P2-19 — the update runs under signal_lock: the old
         * code wrote sig->blocked outside the critical section while
         * signal_post()/signal_would_deliver() read it under the lock on
         * other CPUs, so a concurrently delivered signal could be missed (or
         * a wakeup decision made on a torn mask).
         */
        sig_lock();
        sig->blocked |= (1ULL << s) |
                        (sa_mask & ~((1ULL << SIGKILL) | (1ULL << SIGSTOP)));
        sig_unlock();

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

    /* FIXED (v4.15.0): P2-3 — allocate under signal_lock (see helper). */
    sig_lock();
    if (!signal_ensure_locked(current)) {
        sig_unlock();
        return -ENOMEM;
    }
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
