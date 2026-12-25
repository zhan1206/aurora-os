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

/* Per-CPU run queues (sched.c).  FIXED (v4.11.0): P2-54 — the timer IRQ
 * only ever touches the current CPU's queue (see the sleep/wake block). */
extern struct run_queue per_cpu_rq[];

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
    (void)__sync_fetch_and_add(&perf.uptime_ticks, 1);

    /* Update RTC uptime counter */
    rtc_tick_update();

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

    /* === Sleep/Wakeup: expired timeout check (every CPU, own run queue) ===
     *
     * FIXED (v4.11.0): P2-54 — the old code did this scan on the BSP only
     * and, for each CPU in turn, acquired that CPU's run-queue lock from
     * timer-IRQ context with interrupts already disabled.  P2-54 suspected
     * an AB-BA between that scan and the two-queue scheduler paths; the
     * current scheduler does take two run-queue locks, always in CPU-id
     * order and with IRQs disabled, while the scan held only one lock at a
     * time, so the AB-BA cycle itself is NOT reachable.  The cross-CPU lock
     * acquisition from an IRQ handler is still unnecessary risk (and the
     * scan is O(num_cpus * queue length) with interrupts off), so each CPU
     * now wakes the sleepers parked on its own queue, exactly like the real
     * per-CPU timer ticks that already drive time-slice accounting.  No
     * other CPU's run-queue lock is ever acquired inside a timer IRQ.
     *
     * The trylock is deliberate: if the local queue is locked (a scheduler
     * critical section on this CPU that the IRQ interrupted), skip this
     * tick and retry on the next one instead of spinning in the handler.
     * A missed tick only delays a timeout wake by the tick period (10 ms at
     * 100 Hz); the task's sleep_until is unchanged.
     */
    if (g_sleeping_tasks > 0 && my_cpu >= 0 && my_cpu < num_cpus &&
        my_cpu < MAX_CPUS) {
        struct run_queue *rq = &per_cpu_rq[my_cpu];
        struct task_struct *wake_list[PIT_WAKE_BATCH];
        int wake_count = 0;
        int bad_ptr = 0;
        /* Read the BSP-maintained global tick.  A slightly stale value on an
         * AP can postpone a wake by a tick, never lose it. */
        uint64_t tick = __atomic_load_n(&perf.uptime_ticks, __ATOMIC_RELAXED);

        if (spin_trylock((spinlock_t *)&rq->lock)) {
            if (rq->head && rq->count > 0) {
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
                        /* The wake itself is deferred until the run-queue
                         * lock is dropped: task_wakeup() is the only legal
                         * wakeup entry (idempotent, takes rq->lock itself). */
                        if (wake_count < PIT_WAKE_BATCH) {
                            t->sleep_until = 0;
                            /* FIXED (v4.14.0): audit P2-23 — pin the task
                             * with a reference taken while rq->lock is held.
                             * The wake itself still happens outside the lock
                             * (task_wakeup() takes rq->lock), and the bare
                             * pointer could otherwise be woken, exited and
                             * reaped by another CPU before we reach it. */
                            task_get(t);
                            wake_list[wake_count++] = t;
                        } else {
                            /* Batch full: retry next tick, count stays. */
                            t->sleep_until = tick + 1;
                        }
                    }
                    t = t->next;
                    scanned++;
                } while (t != rq->head && scanned < rq->count + 1);
            }
            spin_unlock((spinlock_t *)&rq->lock);
        }

        /* Log outside the run-queue lock: printf may take console locks. */
        if (bad_ptr) {
            log_printf(LOG_LEVEL_ERR, "pit: rq scan hit bad task pointer, stopping\n");
        }
        for (int i = 0; i < wake_count; i++) {
            struct task_struct *t = wake_list[i];
            /* Another CPU (signal delivery / pipe wakeup) may have woken
             * the task between our unlock and this loop.  In that case
             * task_wakeup() is a no-op AND the sleepers count must stay
             * untouched: the pairing decrement belongs to whoever actually
             * performed the wake.  A stale positive count is harmless (the
             * scan just runs), while an underflow would disable the sleep
             * scan entirely. */
            if (t->state == TASK_BLOCKED) {
                task_wakeup(t);
                sleepers_dec();  /* FIXED (v4.5.1): PERF-SLEEP-GUARD */
                sched_mark_resched();
            }
            /* FIXED (v4.14.0): audit P2-23 — drop the pin taken under
             * rq->lock.  sched_task_put_irq() decrements synchronously and
             * defers task_free() to task context if this was the last
             * reference; a plain task_put() here could run the whole
             * VFS/page-table teardown inside the timer IRQ. */
            sched_task_put_irq(t);
        }
    }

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

/*
 * FIXED (v4.15.1): P1-D — user-mode return checkpoint, called from
 * irq0_handler (arch: kernel/irq_handler.S) right before the register pops
 * and iretq, only when the interrupted context was ring 3.
 *
 * @f points at the saved GPR block of the IRQ frame; layout (low to high):
 *   f[0..14]  r15 r14 r13 r12 r11 r10 r9 r8 rbp rdi rsi rdx rcx rbx rax
 *   f[15]     RIP        f[16] CS        f[17] RFLAGS
 *   f[18]     RSP        f[19] SS
 *
 * The kernel's only other signal/preemption checkpoint is the tail of
 * syscall_trap(), which a task spinning in user space never reaches.  Here
 * the IRQ frame is published as current->current_tf so check_signals() can
 * do its normal work (default action = termination through
 * do_exit_current(); a user handler redirects RIP/RSP/RDI in the copy,
 * which is written back into the real iret frame).  Afterwards a pending
 * reschedule is honoured; schedule() switches stacks and, when this task
 * is resumed later, returns into this hook and the iretq completes
 * normally.  Interrupts are disabled throughout (interrupt gate), which is
 * the state schedule() saves and restores per task.
 */
void pit_user_return_hook(uint64_t *f) {
    if (!current || !f) return;
    if (current->state != TASK_RUNNING) return;

    struct trapframe tf;
    tf.rsp = f[18];
    tf.rip = f[15];
    tf.rax = f[14];
    tf.rcx = f[15];          /* syscall convention: rcx mirrors rip */
    tf.rdx = f[11];
    tf.rdi = f[9];
    tf.rsi = f[10];
    tf.r8  = f[7];
    tf.r9  = f[6];
    tf.r10 = f[5];
    tf.r11 = f[17];          /* syscall convention: r11 mirrors RFLAGS */
    tf.r12 = f[3];
    tf.r13 = f[2];
    tf.r14 = f[1];
    tf.r15 = f[0];
    tf.rbx = f[13];
    tf.rbp = f[8];

    struct trapframe *saved_tf = current->current_tf;
    current->current_tf = &tf;
    check_signals();
    /* Reaching here means the task survived signal delivery (termination
     * switched away inside do_exit_current and never returns). */
    current->current_tf = saved_tf;

    /* Write the (possibly redirected) context back into the iret frame. */
    f[0]  = tf.r15;
    f[1]  = tf.r14;
    f[2]  = tf.r13;
    f[3]  = tf.r12;
    /* f[4] holds the user R11 GPR, which the syscall-convention tf.r11 slot
     * was borrowed for RFLAGS; leave it untouched. */
    f[5]  = tf.r10;
    f[6]  = tf.r9;
    f[7]  = tf.r8;
    f[8]  = tf.rbp;
    f[9]  = tf.rdi;
    f[10] = tf.rsi;
    f[11] = tf.rdx;
    f[12] = tf.rcx;
    f[13] = tf.rbx;
    f[14] = tf.rax;
    f[15] = tf.rip;
    f[17] = (tf.r11 & 0x3F0CF7ULL) | 0x200ULL;   /* clean IOPL/NT/TF/AC, IF=1 */
    f[18] = tf.rsp;

    /* Preemption checkpoint: the timer tick set need_resched on this CPU. */
    if (current->preempt_count == 0) {
        check_resched();
    }
}
