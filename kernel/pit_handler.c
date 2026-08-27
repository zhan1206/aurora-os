/*
 * pit_handler.c - PIT/APIC timer interrupt handler (UPDATED for SMP)
 *
 * Fix: Instead of calling schedule() directly from interrupt context
 * (which breaks the iretq return path), set a need_resched flag.
 * The flag is checked at safe points: after iretq returns to the
 * interrupted context, and in yield() / explicit reschedule points.
 *
 * SMP: Periodically triggers load balancing (every ~1 second, i.e.,
 * every 100 ticks at 100 Hz).
 *
 * PREEMPTIVE SCHEDULING: Each tick decrements the current task's
 * time_slice. When time_slice reaches 0, need_resched is set and
 * the task is preempted at the next safe point. The task's vruntime
 * is updated to account for the consumed CPU time.
 */
#include "include/log.h"
#include "sched.h"
#include "smp.h"
#include "perf.h"
#include "rtc.h"

/* DBG-WATCHDOG (temporary): BSP progress + AP trampoline marker from timer IRQ */
extern volatile int g_apic_step;
static volatile uint64_t g_wd_tick = 0;

/* FIXED (v4.2.8): BUG-TCP-RETRANSMIT — TCP retransmit timer */
extern void tcp_retransmit_timer(void);

/* Reschedule flag: set by interrupt handlers, checked at safe points.
 * SMP: use atomic operations to ensure visibility across cores. */
volatile int need_resched = 0;

/* SMP load balancing counter — atomic increment for correctness */
static volatile int smp_balance_counter = 0;
#define SMP_BALANCE_INTERVAL 100  /* every 100 ticks (~1 sec at 100 Hz) */

/* Preemption tick counter for time slice accounting */
static volatile int preempt_tick = 0;

/* FIXED (v4.5.1): PERF-SLEEP-GUARD — number of tasks blocked on a
 * sleep_until timeout (see sched.h).  On ticks where nothing is
 * sleeping, the per-run-queue wake scan below is skipped entirely,
 * avoiding up to num_cpus spin-lock/unlock cycles per tick for no
 * work.  sleepers_inc() runs before every sleep_until assignment;
 * sleepers_dec() here when the scan actually wakes a task.  The
 * guard read is plain (non-atomic): a task incrementing the count
 * concurrently may postpone its wakeup by at most one tick, never
 * lose it (increments are atomic and monotone for sleeps). */
static volatile int g_sleeping_tasks = 0;

void sleepers_inc(void) { __sync_fetch_and_add(&g_sleeping_tasks, 1); }
void sleepers_dec(void) { __sync_fetch_and_add(&g_sleeping_tasks, -1); }

void pit_irq_c_handler(void *rsp) {
    (void)rsp;
    /* Performance counter: count each timer interrupt */
    perf_inc(PERF_IRQ_COUNT);

    /* Update uptime ticks */
    uint64_t tick = __sync_fetch_and_add(&perf.uptime_ticks, 1);

    /* DBG-WATCHDOG every ~1s */
    g_wd_tick++;
    if ((g_wd_tick % 100) == 0) {
        extern volatile uint64_t g_ap_stack_top, g_ap_entry_stored;
        uint64_t *t = (uint64_t *)0x83D0;
        log_printf(LOG_LEVEL_INFO, "DBG-WD tick=%llu step=%d marker=0x%x "
                   "stack=0x%llx ent=0x%llx slot=0x%llx\n",
                   (unsigned long long)tick, g_apic_step,
                   *(volatile uint8_t *)0x4F4,
                   (unsigned long long)g_ap_stack_top,
                   (unsigned long long)g_ap_entry_stored,
                   (unsigned long long)t[0]);
    }


    /* Update RTC uptime counter */
    rtc_tick_update();

    /* === Sleep/Wakeup: Check all tasks for timeout ===
     * Walk the run queue and wake up any task whose sleep_until
     * has expired. This is a simple O(n) scan; for production
     * use a timer wheel or priority queue would be better.
     */
    {
        /* NOTE: This code runs in interrupt context (PIT/APIC timer IRQ),
         * so interrupts are already disabled on this CPU. The spin_lock
         * here is safe because the target CPU cannot hold the rq lock
         * with IRQs enabled while we are in our IRQ handler. If the
         * target CPU holds the lock, it will release it without needing
         * IRQs to be enabled on our side. */
        extern struct run_queue per_cpu_rq[];
        extern int num_cpus;
        if (g_sleeping_tasks <= 0) {
            /* FIXED (v4.5.1): PERF-SLEEP-GUARD — nothing is blocked on a
             * sleep timeout; skip the walk over every run queue. */
        } else {
        for (int cpu = 0; cpu < num_cpus && cpu < MAX_CPUS; cpu++) {
            struct run_queue *rq = &per_cpu_rq[cpu];
            spin_lock((spinlock_t*)&rq->lock);  /* FIXED: protect run queue traversal */
            if (!rq->head || rq->count == 0) {
                spin_unlock((spinlock_t*)&rq->lock);
                continue;
            }
            struct task_struct *t = rq->head;
            int scanned = 0;
            do {
                /* FIXED (v4.5.1): P0-RQ-SCAN — validate the node pointer
                 * before dereferencing.  A corrupted next-pointer in the
                 * circular list previously took the whole tick handler
                 * down with a #GP.  Task structs live in the identity-
                 * mapped kernel region (1MB..1GB); anything outside is
                 * definitively bogus — stop the scan. */
                if ((uintptr_t)t < 0x100000ULL ||
                    (uintptr_t)t >= 0x40000000ULL) {
                    log_printf(LOG_LEVEL_ERR, "pit: rq scan hit bad task pointer %p, stopping\n",
                               (void *)t);
                    break;
                }
                if (t->state == TASK_BLOCKED && t->sleep_until > 0 &&
                    t->sleep_until <= tick) {
                    /* FIXED (v4.5.1): WAKE-REINSERT — schedule() erases a
                     * BLOCKED task from rq->ready_tree (P2-13), so the wake
                     * scan must re-insert it or the task never becomes
                     * pickable again (observed in QEMU: the futex WAIT fell
                     * asleep forever with the boot CPU spinning in its idle
                     * loop).  The lock is held and the node is not in the
                     * tree, so re-key + insert is safe here. */
                    rb_insert(&rq->ready_tree, &t->rb_node);
                    t->sleep_until = 0;
                    t->state = TASK_READY;
                    sleepers_dec();  /* FIXED (v4.5.1): PERF-SLEEP-GUARD */
                    __sync_lock_test_and_set(&need_resched, 1);
                }
                t = t->next;
                scanned++;
            } while (t != rq->head && scanned < rq->count + 1);
            spin_unlock((spinlock_t*)&rq->lock);  /* FIXED: release run queue lock */
        }
        }
    }

    /* === Preemptive Scheduling: Time Slice Accounting ===
     * Delegates to schedule_tick() in sched.c which decrements
     * the current task's time_slice and sets need_resched when
     * the time slice is exhausted.
     */
    schedule_tick();

    /* Set flag instead of calling schedule() directly.
     * The interrupted code will check need_resched at its next
     * safe point (iretq return path in the IRQ wrapper).
     * Use atomic store for SMP visibility. */
    __sync_lock_test_and_set(&need_resched, 1);

    /* Periodically run SMP load balancing */
    int count = __sync_fetch_and_add(&smp_balance_counter, 1);
    if (count + 1 >= SMP_BALANCE_INTERVAL) {
        __sync_lock_test_and_set(&smp_balance_counter, 0);
        smp_schedule(current_cpu_id());
    }

    /* FIXED (v4.2.8): BUG-TCP-RETRANSMIT — Call TCP retransmit timer
     * on each tick so that timed-out TCP segments get retransmitted. */
    tcp_retransmit_timer();
}
