/*
 * sleep_mutex.h - Blocking mutex for critical sections that perform I/O
 *
 * FIXED (v4.12.0): P1-20 (FAT32 half) / P1-1 (discipline) — a spinlock may
 * only guard a critical section that does not sleep.  Once block_dev's
 * request slot became a *blocking* mutex (v4.11.0), every filesystem lock
 * that spans a read_sectors()/write_sectors() call became "a spinlock held
 * across a sleep": the other CPUs burn their time spinning on a lock word
 * whose holder cannot run, and MCS's budget-expiry yield is the only thing
 * preventing a livelock.  That is precisely the pattern mcs_lock.h forbids.
 *
 * sleep_mutex_t is the correct primitive for those sections.  It is the
 * same wait-list protocol block_dev.c uses (park in a FIFO list, block in
 * the scheduler with task_block_current(), get ownership transferred by the
 * unlocker through task_wakeup()), promoted to a reusable object so every
 * long critical section uses one implementation instead of a private copy.
 *
 * Contract
 *   - task context only (a syscall, a kernel thread, or boot context).
 *     IRQ context must never take a sleep_mutex_t: it cannot block.
 *   - NEVER call sleep_mutex_lock() while holding a spinlock (the caller
 *     would sleep with interrupts disabled).  The locks it replaces were all
 *     acquired at filesystem entry points, above the buffer/block layer.
 *   - recursion is not supported (a driver that needs it must be split).
 *   - fairness: waiters are granted in arrival order (FIFO).  block_dev's
 *     original head-insertion list was LIFO while its comment promised "the
 *     oldest waiter", so a stream of new arrivals could starve an old one
 *     (§8 #11); both that list and this one are FIFO.
 *
 * Before the scheduler is able to switch contexts (boot, idle) there is
 * nobody to wake the waiter, so the lock degrades to a plain spin.  That is
 * safe because those contexts are single-threaded with respect to I/O.
 */
#ifndef KERNEL_SLEEP_MUTEX_H
#define KERNEL_SLEEP_MUTEX_H

#include "mcs_lock.h"

struct sleep_mutex_waiter;

typedef struct sleep_mutex {
    spinlock_t                 guard;   /* protects held/head/tail only */
    int                        held;
    struct sleep_mutex_waiter *head;    /* oldest waiter (granted next) */
    struct sleep_mutex_waiter *tail;    /* newest waiter */
    const char                *name;    /* diagnostics only */
} sleep_mutex_t;

/* Static initialiser: SLEEP_MUTEX_INIT("name") or sleep_mutex_init(). */
#define SLEEP_MUTEX_INIT(nm) { {0}, 0, 0, 0, (nm) }

void sleep_mutex_init(sleep_mutex_t *m, const char *name);

/*
 * Acquire /release.  lock() blocks (scheduler sleep) when contended and
 * returns holding the mutex; unlock() hands ownership to the oldest waiter
 * or releases the mutex.
 */
void sleep_mutex_lock(sleep_mutex_t *m);
void sleep_mutex_unlock(sleep_mutex_t *m);

/*
 * Non-blocking acquire: 1 on success, 0 if another task holds it.
 * Usable from any context (it never sleeps), including IRQ context.
 */
int sleep_mutex_trylock(sleep_mutex_t *m);

/*
 * Diagnostics: number of waiters currently parked (for /proc and selftests).
 */
int sleep_mutex_waiters(sleep_mutex_t *m);

/*
 * Boot-time regression test (registered through kernel/selftest.c):
 * exercises uncontended acquire, trylock failure, and verifies the FIFO
 * invariant of the wait list bookkeeping.  Returns 0 on success.
 */
int sleep_mutex_selftest(void);

#endif /* KERNEL_SLEEP_MUTEX_H */
