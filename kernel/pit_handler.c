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
#include "pagetable.h"   /* FIXED (v4.6.0): RPT-§15.4 — KERNEL_PHYS_MAX */

/* FIXED (v4.6.0): RPT-§15.4 — named bounds for the run-queue pointer
 * sanity check (was the magic pair 1MB / 1GB inline).  Task structures
 * live in the identity-mapped kernel image/heap window. */
#define PIT_TASK_PTR_MIN  0x100000ULL
#define PIT_TASK_PTR_MAX  KERNEL_PHYS_MAX

/* Maximum number of expired sleepers woken per tick; the rest are
 * deferred to the next tick so the IRQ handler stays bounded. */
#define PIT_WAKE_BATCH    16

/* FIXED (v4.2.8): BUG-TCP-RETRANSMIT — TCP retransmit timer */
extern void tcp_retransmit_timer(void);

/* Reschedule requests are PER-CPU: sched_mark_resched() (sched.h) writes
 * this_cpu()->resched_pending and check_resched() consumes it on the CPU
 * that is returning to user mode.  The old global `need_resched` let an AP
 * tick or a cross-CPU IPI wake the BSP instead of the CPU it was aimed at. */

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
    /* Performance counter: count each timer interrupt (per-CPU slot). */
    perf_inc(PERF_IRQ_COUNT);
    /* FIXED (v4.7.3): per-vector counter for /proc/interrupts.  Without this
     * the file always printed "No interrupts recorded" while perf's aggregate
     * counter kept climbing (audit B-07). */
    perf_irq_inc(32, "timer");

    /*
     * FIXED (v4.6.0): RPT-§6.1/§15.4 — the LAPIC timer is armed on every
     * CPU with LVT vector 32, i.e. the SAME vector as the PIT IRQ0, so
     * this handler also runs on APs.  `current` is a single global that
     * points at the BSP's running task, so an AP tick used to:
     *   - advance perf.uptime_ticks / RTC (wall clock ran N× fast on an
     *     N-CPU machine),
     *   - run schedule_tick() against the BSP task from another CPU
     *     (concurrent time-slice decrement / need_resched cross-talk),
     *   - re-arm TCP retransmit timers once per CPU.
     * FIXED (v4.7.4): `current` is per-CPU now, so the split is explicit:
     * global, once-per-system work (uptime, RTC, sleepers, load balance,
     * TCP retransmit) runs on the BSP only, while every CPU accounts the
     * time slice of the task IT is running (see the tail of this function).
     */
    int my_cpu = current_cpu_id();

    if (my_cpu == 0) {

    /* Update uptime ticks.
     * FIXED (v4.6.0): RPT-§15.4 — the old code kept the value from BEFORE
     * the increment, so every `sleep_until <= tick` comparison woke a
     * task one tick late.  Use the post-increment tick number. */
    uint64_t tick = __sync_fetch_and_add(&perf.uptime_ticks, 1) + 1;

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
        struct task_struct *wake_list[PIT_WAKE_BATCH];
        int wake_count = 0;
        int bad_ptr = 0;

        if (g_sleeping_tasks > 0) {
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
                    /* FIXED (v4.5.1): P0-RQ-SCAN — validate the node
                     * pointer before dereferencing.  A corrupted
                     * next-pointer in the circular list previously took
                     * the whole tick handler down with a #GP.
                     * FIXED (v4.6.0): RPT-§15.4 — named bounds instead of
                     * the magic 1MB/1GB pair. */
                    if ((uintptr_t)t < PIT_TASK_PTR_MIN ||
                        (uintptr_t)t >= PIT_TASK_PTR_MAX) {
                        bad_ptr = 1;
                        break;
                    }
                    if (t->state == TASK_BLOCKED && t->sleep_until > 0 &&
                        t->sleep_until <= tick) {
                        /* FIXED (v4.6.0): RPT-§15.4 — the wake itself is
                         * deferred until the run-queue lock is dropped:
                         * task_wakeup() is the only legal wakeup entry
                         * (idempotent, takes rq->lock itself), so the
                         * old inline rb_insert protocol is gone. */
                        if (wake_count < PIT_WAKE_BATCH) {
                            t->sleep_until = 0;
                            wake_list[wake_count++] = t;
                        } else {
                            /* Batch full: retry next tick, count stays. */
                            t->sleep_until = tick + 1;
                        }
                    }
                    t = t->next;
                    scanned++;
                } while (t != rq->head && scanned < rq->count + 1);
                spin_unlock((spinlock_t*)&rq->lock);  /* FIXED: release run queue lock */
            }
        }

        /* Log outside the run-queue lock: printf may take console locks. */
        if (bad_ptr) {
            log_printf(LOG_LEVEL_ERR, "pit: rq scan hit bad task pointer, stopping\n");
        }
        for (int i = 0; i < wake_count; i++) {
            /* Another CPU (signal delivery / pipe wakeup) may have woken
             * the task between our unlock and this loop.  In that case
             * task_wakeup() is a no-op AND the sleepers count must stay
             * untouched: the pairing decrement belongs to whoever actually
             * performed the wake.  A stale positive count is harmless (the
             * scan just runs), while an underflow would disable the sleep
             * scan entirely. */
            if (wake_list[i]->state != TASK_BLOCKED) continue;
            task_wakeup(wake_list[i]);
            sleepers_dec();  /* FIXED (v4.5.1): PERF-SLEEP-GUARD */
            sched_mark_resched();
        }
    }

    /* FIXED (v4.5.2): SMP-TICK-GUARD — only the CPU that actually runs
     * the scheduler may do scheduling work from the timer tick.
     *
     * With more than one CPU this handler runs on every core, but the
     * APs currently park after bring-up and never install a `current`
     * task.  Running schedule_tick()/load balancing there locked a
     * run queue that has no scheduler owner and panicked:
     *   MCS LOCK PANIC: stage=7 lock=per_cpu_rq[1].lock caller=smp_schedule
     * (cpu1, depth=2) — an unbalanced unlock inside smp_schedule's
     * two-queue acquire path, reached from IRQ context.
     *
     * The scheduler core runs on the BSP, so gate all per-task work on
     * `current` being valid, and restrict load balancing to CPU 0 until
     * AP scheduling is re-enabled. */
    }  /* my_cpu == 0: global tick work */

    /* === Preemptive Scheduling: Time Slice Accounting (every CPU) ===
     * Each CPU charges the task it actually runs; `current` is GS-relative
     * now, so an AP tick can no longer decrement the BSP task's slice.
     * Delegates to schedule_tick() in sched.c which decrements
     * the current task's time_slice and sets need_resched when
     * the time slice is exhausted.
     */
    /*
     * FIXED (v4.7.7): drive alarm()/setitimer(ITIMER_REAL).  Every CPU
     * counts down the task it is running; when the counter reaches zero the
     * task gets SIGALRM, exactly like a POSIX real-time alarm.
     */
    if (current && current->cpu_id == my_cpu && current->alarm_ticks > 0) {
        if (--current->alarm_ticks == 0) {
            extern int do_sys_kill(int pid, int sig);
            (void)do_sys_kill(current->pid, 14 /* SIGALRM */);
        }
    }

    if (current && current->cpu_id == my_cpu) {
        schedule_tick();

        /* Request a reschedule ON THIS CPU; check_resched() consumes it on
         * the next syscall return of the task that is running here. */
        sched_mark_resched();

        /*
         * FIXED (v4.7.5): the periodic load-balancing call was removed.
         *
         * It ran smp_schedule(0) from the timer IRQ on the BSP — interrupt
         * context, where the MCS run-queue lock acquisition/ownership did not
         * match the interrupted task (the v4.5.2 "stage=7" panic).
         * Load balancing is pull-based now: every CPU that is about to go
         * idle calls smp_schedule() from schedule() itself, with the local
         * run-queue lock dropped and interrupts in their normal state.
         */
    }

    /* FIXED (v4.2.8): BUG-TCP-RETRANSMIT — Call TCP retransmit timer
     * on each tick so that timed-out TCP segments get retransmitted.
     * FIXED (v4.7.4): BSP only — the timer is global state, and running it
     * once per CPU would retransmit N times faster on an N-core machine. */
    if (my_cpu == 0) {
        tcp_retransmit_timer();
    }
}
