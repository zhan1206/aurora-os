/*
 * sleep_mutex.c - Blocking mutex implementation (see sleep_mutex.h)
 *
 * FIXED (v4.12.0): P1-20 (FAT32 half) — turns the four FAT32 "spinlock held
 * across disk I/O" critical sections into real blocking mutexes, and gives
 * block_dev.c's private copy a shared home (§8 #11 also fixed here: the
 * wait list is FIFO, so an old waiter can no longer be starved by arrivals).
 *
 * Protocol (identical to block_dev.c's, which is proven in the I/O path):
 *   lock:   guard → while held: enqueue self, task_block_current(), drop
 *           guard, schedule(); on wake either ownership was transferred
 *           (granted) or it was a spurious wake — unlink and retry.
 *   unlock: guard → if a waiter exists, pop the oldest, mark granted, wake
 *           it (ownership transferred, held stays 1); else held = 0.
 *
 * Why this cannot lose a wakeup: task_block_current() publishes TASK_BLOCKED
 * and removes the task from its run queue *while* guard is held, and the
 * unlocker's task_wakeup() runs after it takes guard — so the unlocker either
 * sees the waiter on the list (and wakes it) or the waiter has not blocked
 * yet (and re-reads `held`).  There is no third interleaving.
 */

#include <stdint.h>
#include "sleep_mutex.h"
#include "sched.h"
#include "smp.h"
#include "include/log.h"
#include "include/selftest.h"

struct sleep_mutex_waiter {
    struct task_struct       *task;
    struct sleep_mutex_waiter *next;
    int                       granted;
};

/* Set by smp_init once the scheduler can switch contexts. */
extern int smp_sched_ready;

static inline int sm_can_block(void) {
    /* No current task (early boot) or the idle task: nobody could wake us. */
    if (!current || current->pid == 0) return 0;
    /* Before the per-CPU scheduler is installed, schedule() would not swap
     * to another task; spinning is the only correct behaviour. */
    if (!smp_sched_ready) return 0;
    return 1;
}

/* Caller holds m->guard. */
static inline void sm_unlink_locked(sleep_mutex_t *m,
                                    struct sleep_mutex_waiter *w) {
    struct sleep_mutex_waiter **pp = &m->head;
    struct sleep_mutex_waiter *prev = NULL;
    while (*pp) {
        if (*pp == w) {
            *pp = w->next;
            if (m->tail == w) m->tail = prev;
            w->next = NULL;
            return;
        }
        prev = *pp;
        pp = &(*pp)->next;
    }
    /* Not on the list (already granted-and-removed by the unlocker). */
}

void sleep_mutex_init(sleep_mutex_t *m, const char *name) {
    if (!m) return;
    m->guard = (spinlock_t){0};
    m->held  = 0;
    m->head  = NULL;
    m->tail  = NULL;
    m->name  = name;
}

int sleep_mutex_trylock(sleep_mutex_t *m) {
    if (!m) return 0;
    uint64_t flags = mcs_irq_save();
    spin_lock(&m->guard);
    int ok = 0;
    if (!m->held) {
        m->held = 1;
        ok = 1;
    }
    spin_unlock(&m->guard);
    mcs_irq_restore(flags);
    return ok;
}

void sleep_mutex_lock(sleep_mutex_t *m) {
    if (!m) return;

    if (!sm_can_block()) {
        /*
         * Boot / idle context.  There is no scheduler hand-off available, so
         * spin.  With interrupts left enabled the holder still makes
         * progress, so this converges; it cannot be reached on a hot path.
         */
        uint64_t flags = mcs_irq_save();
        spin_lock(&m->guard);
        while (m->held) {
            spin_unlock(&m->guard);
            mcs_irq_restore(flags);
            flags = mcs_irq_save();
            spin_lock(&m->guard);
        }
        m->held = 1;
        spin_unlock(&m->guard);
        mcs_irq_restore(flags);
        return;
    }

    struct sleep_mutex_waiter w;
    w.task = current;
    w.next = NULL;
    w.granted = 0;

    uint64_t flags = mcs_irq_save();
    spin_lock(&m->guard);
    while (m->held) {
        /* FIFO enqueue so the oldest waiter is served first. */
        if (m->tail) m->tail->next = &w;
        else         m->head = &w;
        m->tail = &w;

        /* Publish TASK_BLOCKED while the list is locked: the unlocker cannot
         * both miss us on the list and find us runnable.
         * FIXED (v4.15.0): P2-4 — uninterruptible-except-SIGKILL block: a
         * pending catchable / default-fatal non-SIGKILL signal must not make
         * task_block_current() refuse to sleep (that turned every such
         * signal into a 100% kernel spin until the holder released). */
        task_block_current_killable();
        spin_unlock(&m->guard);
        mcs_irq_restore(flags);        /* sleep with interrupts enabled */
        schedule();
        flags = mcs_irq_save();
        spin_lock(&m->guard);

        if (w.granted) {
            /* Ownership was transferred to us; m->held stays 1. */
            spin_unlock(&m->guard);
            mcs_irq_restore(flags);
            return;
        }
        /* Spurious wake (signal delivery): drop from the queue and retry. */
        sm_unlink_locked(m, &w);

        /*
         * FIXED (v4.14.0): P2-7 — SIGKILL must actually terminate a task
         * waiting on this mutex.  The signal wakes the blocked task, but
         * ownership is not transferred; the old loop dropped it from the
         * queue and immediately blocked again, so a task waiting behind a
         * holder stuck in long I/O was unkillable.  A pending SIGKILL is
         * fatal and cannot be caught or blocked: leave the wait queue and
         * terminate instead of parking again.
         */
        if (current->sig && (current->sig->pending & (1ULL << SIGKILL))) {
            spin_unlock(&m->guard);
            mcs_irq_restore(flags);
            do_exit_current(128 + SIGKILL);
            return;  /* do_exit_current() does not return */
        }
    }
    m->held = 1;
    spin_unlock(&m->guard);
    mcs_irq_restore(flags);
}

void sleep_mutex_unlock(sleep_mutex_t *m) {
    if (!m) return;
    struct task_struct *to_wake = NULL;

    uint64_t flags = mcs_irq_save();
    spin_lock(&m->guard);
    struct sleep_mutex_waiter *w = m->head;
    if (w) {
        m->head = w->next;
        if (!m->head) m->tail = NULL;
        w->next = NULL;
        w->granted = 1;            /* ownership handed over, held stays 1 */
        to_wake = w->task;
    } else {
        m->held = 0;
    }
    spin_unlock(&m->guard);
    mcs_irq_restore(flags);

    /* Wake outside the critical section: task_wakeup() takes the target's
     * rq->lock, which must never nest inside our guard. */
    if (to_wake) task_wakeup(to_wake);
}

int sleep_mutex_waiters(sleep_mutex_t *m) {
    if (!m) return 0;
    uint64_t flags = mcs_irq_save();
    spin_lock(&m->guard);
    int n = 0;
    for (struct sleep_mutex_waiter *w = m->head; w; w = w->next) n++;
    spin_unlock(&m->guard);
    mcs_irq_restore(flags);
    return n;
}

/*
 * ================================================================
 * Boot-time regression test
 * ================================================================
 * A single-threaded test cannot exercise the blocking path (nothing else
 * runs, and contending with ourselves would deadlock by design), so it
 * checks the invariants that a broken implementation would violate even
 * without contention: the state machine, trylock, FIFO list bookkeeping and
 * the "ownership is transferred, not released" rule.
 */
int sleep_mutex_selftest(void) {
    int ok = 1;
    sleep_mutex_t m;
    sleep_mutex_init(&m, "selftest");

    /* 1) initially free */
    if (m.held != 0 || m.head || m.tail) ok = 0;

    /* 2) trylock succeeds exactly once */
    if (sleep_mutex_trylock(&m) != 1) ok = 0;
    if (sleep_mutex_trylock(&m) != 0) ok = 0;
    if (m.held != 1) ok = 0;

    /* 3) waiter bookkeeping is FIFO: simulate four parked waiters by
     *    linking them by hand (the real path requires other tasks). */
    struct sleep_mutex_waiter w[4];
    for (int i = 0; i < 4; i++) {
        w[i].task = NULL; w[i].next = NULL; w[i].granted = 0;
        if (m.tail) m.tail->next = &w[i]; else m.head = &w[i];
        m.tail = &w[i];
    }
    if (sleep_mutex_waiters(&m) != 4) ok = 0;

    /* 4) unlock transfers ownership to the FIRST waiter and leaves held=1.
     *    w[].task is NULL, and task_wakeup(NULL) is a no-op, so this runs the
     *    REAL unlock path with the wake degraded to nothing. */
    {
        struct sleep_mutex_waiter *first = m.head;
        sleep_mutex_unlock(&m);
        if (m.held != 1) ok = 0;                    /* still owned */
        if (!first->granted) ok = 0;
        if (first->next != NULL) ok = 0;
        if (sleep_mutex_waiters(&m) != 3) ok = 0;
    }

    /* 5) draining the list and releasing sets held = 0 */
    m.head = NULL; m.tail = NULL;
    sleep_mutex_unlock(&m);
    if (m.held != 0) ok = 0;
    if (m.head || m.tail) ok = 0;

    /* 6) unlock with no waiters is idempotent on a free mutex (held stays 0) */
    sleep_mutex_unlock(&m);
    if (m.held != 0) ok = 0;

    return selftest_check("P1-20: sleep mutex protocol (held/transfer/FIFO)", ok);
}
