/*
 * sched.c - Process scheduler with full lifecycle management
 *
 * Key design:
 *   - waitpid: true blocking via TASK_BLOCKED + child exit wakes parent.
 *   - schedule(): if no runnable task, switch to idle (pid=0) with HLT.
 *   - PID allocation: O(1) bitmap-based, no linear scan.
 *   - Per-task errno (t_errno) for thread safety.
 */

#include "sched.h"
#include "smp.h"
#include "apic.h"    /* FIXED (v4.6.0): RPT-§6.1 — IPI_RESCHED_VECTOR for cross-CPU wakeup */
#include "include/log.h"
#include "include/assert.h"
#include "include/errno.h"  /* FIXED (v4.3.7): BUG-08 */
#include "rbtree.h"
#include "mem.h"
#include "pagetable.h"
#include "perf.h"
#include "syscall.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

extern int num_cpus;

/* ================================================================
 * FIXED (v4.11.0): P2-18 — global task-count ceiling.
 *
 * There was no limit on the number of live tasks: a fork bomb could create
 * tasks until the PID bitmap (8192 entries) or — long before that — the
 * kernel heap ran out (each task pins a 32 KiB kernel stack, a task_struct,
 * a signal state, ...; 8192 x ~40 KiB would need ~320 MiB of kernel memory
 * that does not exist on the supported configurations).  The exhaustion
 * happened inside the allocator and surfaced as unrelated kernel panics
 * instead of a clean fork() failure.  Refuse new tasks above MAX_TASKS so
 * the caller gets ENOMEM (and the system stays usable); create_task() and
 * task_free() keep the counter balanced.
 * ================================================================ */
#define MAX_TASKS 256
static volatile int g_task_count = 0;

/*
 * FIXED (v4.12.0): §8 #8 — failure reason for the last create_task().
 *
 * The global ceiling is shared by kernel worker threads and user processes,
 * so "the table is full" is a transient admission-control decision, not
 * memory exhaustion.  Reporting ENOMEM for it (the pre-v4.12.0 behaviour)
 * told callers to expect a permanent failure and made heavy-but-legitimate
 * thread loads look like an OOM.  EAGAIN is the retryable answer.
 */
/* FIXED (v4.13.0): verification report §7 #2 — one per CPU: two CPUs
 * failing create_task() concurrently used to overwrite each other's reason,
 * so fork() could report ENOMEM for an admission-control EAGAIN. */
static volatile int g_create_task_errno[MAX_CPUS];

int sched_create_task_errno(void) {
    int c = current_cpu_id();
    if (c < 0 || c >= MAX_CPUS) c = 0;
    return g_create_task_errno[c];
}


/* ================================================================
 * Task kernel-stack guard page (audit finding V-01)
 *
 * Each task's kernel stack is KERNEL_STACK_SIZE bytes (order 3).  The
 * first page of the allocation is left UNMAPPED so that a stack overflow
 * faults at the guard instead of silently writing into whatever object
 * happens to sit below the stack — the v3 audit measured the exec path at
 * ~20KB against a 16KB stack, and the overflow was corrupting adjacent
 * kernel pages (a bare `hello` command ended in a #UD at RIP=0x3).
 *
 * The guard is unmapped when the stack is handed out and re-mapped before
 * the pages go back to the buddy allocator, so page identity mappings are
 * never left dangling.
 * ================================================================ */
static void kernel_stack_guard(void *stack_base, int enable) {
    uint64_t va = (uint64_t)(uintptr_t)stack_base;
    if (!va) return;
    if (enable) {
        unmap_page(get_kernel_cr3(), va);
    } else {
        /* Restore the identity mapping (physical == virtual here). */
        (void)map_page(get_kernel_cr3(), va, va, PTE_PRESENT | PTE_RW | PTE_NX);
    }
}

/* ================================================================
 * External declarations
 * ================================================================ */
extern void context_switch(uint64_t **old_rsp_ptr, uint64_t *new_rsp);

/* FIXED (v4.13.0): AUDIT-P1-8 — per-CPU slot holding the (prev, next) pair
 * across context_switch; consumed by sched_finish_switch() on the incoming
 * task's stack.  See the long note at the switch site in schedule(). */
static struct task_struct *sched_switch_prev[MAX_CPUS];
static struct task_struct *sched_switch_next[MAX_CPUS];
struct task_struct *sched_finish_switch(void);
void sched_release_prev(struct task_struct *old);

/* ================================================================
 * FIXED (v4.6.0): RPT-§6.1 — FPU/SSE state preservation.
 *
 * The old code only ran fxrstor64 when the incoming task's fpu_used was
 * set, and schedule_tick()/context switches cleared that flag after the
 * first save.  A task that used FPU/SSE was therefore correctly saved on
 * its first switch-out but never restored on its second switch-in: every
 * later context switch silently ran on the previous task's registers.
 *
 * The kernel cannot detect FPU usage cheaply (there is no CR0.TS/#NM
 * machinery wired up yet), so save/restore is now unconditional.  That is
 * both correct and simple: each task owns a 512-byte FXSAVE64 image, and
 * each image must start out as a *valid* FPU state — fxrstor64 raises
 * #GP if the MXCSR reserved bits (7..15) in the image are not all set,
 * so a zeroed image cannot be loaded.  fpu_state_init() writes the
 * architectural reset values (FCW=0x037F, MXCSR=0x1F80; all other
 * fields zero is fine).
 * ================================================================ */
static void fpu_state_init(struct task_struct *t) {
    if (!t) return;
    memset(t->fpu_state, 0, sizeof(t->fpu_state));
    /* x87 control word: all exceptions masked, extended precision. */
    t->fpu_state[0] = 0x7F;
    t->fpu_state[1] = 0x03;
    /* MXCSR at byte offset 24 in the FXSAVE area. */
    t->fpu_state[24] = 0x80;  /* 0x1F80 little-endian */
    t->fpu_state[25] = 0x1F;
    t->fpu_used = 1;          /* kept for compatibility; save is unconditional */
}

static inline void fpu_save(struct task_struct *t) {
    asm volatile ("fxsave64 %0" :: "m"(t->fpu_state) : "memory");
}

static inline void fpu_restore(struct task_struct *t) {
    asm volatile ("fxrstor64 %0" :: "m"(t->fpu_state) : "memory");
}

/*
 * FIXED (v4.14.0): AUDIT-P0-4 — first-run FPU restore.
 *
 * The context-switch resume path restores the incoming task's FPU image
 * only after context_switch() returns inside schedule().  A task that has
 * never run takes the first-run trampolines instead (task_first_run /
 * syscall_first_run / user_first_run in arch/x86_64/context.S) and never
 * executes that resume path, so its XMM/YMM registers used to hold
 * whatever the previous task on this CPU left behind (a cross-process
 * information leak, and a broken FXSAVE image for the new task).
 *
 * Those trampolines call this helper after sched_finish_switch() has
 * published `current` and with interrupts still disabled, before the task
 * body runs / before the syscall or user return path.  fpu_state_init()
 * and create_task() guarantee a valid 512-byte FXSAVE64 image, so the
 * unconditional fxrstor64 is always architecturally legal.  The helper
 * returns the outgoing-task pointer it was given (caller-saved %rdi is
 * clobbered by the call, and the trampolines still need that pointer for
 * sched_release_prev()).  A task takes exactly one of the two paths, so
 * the restore is not duplicated.
 */
struct task_struct *sched_first_run_fpu(struct task_struct *old) {
    if (current) fpu_restore(current);
    return old;
}

/* ================================================================
 * FIXED (v4.14.0): audit P2-23 — deferred final task_put from IRQ context.
 *
 * pit_handler.c now takes a task_get() reference on every waiter it
 * collects under rq->lock, so the bare pointer cannot be freed between
 * dropping the lock and task_wakeup().  The matching put, however, runs
 * in timer-IRQ context; if it were the last reference (the task ran,
 * exited and was reaped on another CPU in that window) task_put() would
 * call task_free() from the IRQ handler, which takes VFS / page-table /
 * heap locks and must never run there.
 *
 * sched_task_put_irq() therefore drops the reference exactly like
 * task_put(); if it was the final reference of a ZOMBIE/DEAD task, the
 * task_struct is parked on this small queue instead and task_free() is
 * run later from task context by sched_task_put_drain() (called at every
 * schedule() and check_resched() entry with interrupts enabled).  The
 * queue can only fill if more than 32 final references pile up without
 * any scheduling round or syscall return; in that practically
 * unreachable case the already-dead task is leaked (safe) rather than
 * freed from IRQ context.
 * ================================================================ */
#define SCHED_DEFER_PUT_MAX 32
static struct task_struct *sched_defer_put_q[SCHED_DEFER_PUT_MAX];
static int sched_defer_put_n;
static spinlock_t sched_defer_put_lock = {0};

static inline int sched_irqs_enabled(void) {
    uint64_t f;
    asm volatile ("pushfq\n\tpopq %0" : "=r"(f) :: "memory");
    return (f & 0x200ULL) != 0;
}

void sched_task_put_irq(struct task_struct *t) {
    if (!t) return;
    if (__sync_sub_and_fetch(&t->ref_count, 1) != 0) return;
    if (t->state != TASK_ZOMBIE && t->state != TASK_DEAD) return;

    int queued = 0;
    /* IRQ context: mask interrupts before taking the lock (cli-first). */
    uint64_t flags = irq_save();
    spin_lock(&sched_defer_put_lock);
    if (sched_defer_put_n < SCHED_DEFER_PUT_MAX) {
        sched_defer_put_q[sched_defer_put_n++] = t;
        queued = 1;
    }
    spin_unlock(&sched_defer_put_lock);
    irq_restore(flags);

    if (!queued) {
        log_printf(LOG_LEVEL_ERR,
                   "sched: deferred-put queue full, leaking dead pid=%d\n",
                   t->pid);
    }
}

/* Task context only: runs task_free() for final references dropped in IRQ. */
void sched_task_put_drain(void) {
    if (!sched_irqs_enabled()) return;

    struct task_struct *batch[SCHED_DEFER_PUT_MAX];
    int n;
    uint64_t flags = irq_save();
    spin_lock(&sched_defer_put_lock);
    n = sched_defer_put_n;
    for (int i = 0; i < n; i++) {
        batch[i] = sched_defer_put_q[i];
        sched_defer_put_q[i] = NULL;
    }
    sched_defer_put_n = 0;
    spin_unlock(&sched_defer_put_lock);
    irq_restore(flags);

    for (int i = 0; i < n; i++) task_free(batch[i]);
}

/* ================================================================
 * Ready-tree helpers (all of these run with rq->lock held)
 * ================================================================ */
static inline void rq_tree_insert(struct run_queue *rq, struct task_struct *t) {
    if (t->in_ready_tree) return;   /* never link the same node twice */
    t->rb_node.key = t->vruntime;
    rb_insert(&rq->ready_tree, &t->rb_node);
    t->in_ready_tree = 1;
}

static inline void rq_tree_erase(struct run_queue *rq, struct task_struct *t) {
    if (!t->in_ready_tree) return;  /* never erase an unlinked node */
    rb_erase(&rq->ready_tree, &t->rb_node);
    t->in_ready_tree = 0;
}

static inline int rq_has_runnable(struct run_queue *rq) {
    return rb_find_min(&rq->ready_tree) != NULL;
}

/*
 * FIXED (v4.7.5): "does this CPU have a runnable task other than @self?"
 *
 * rq_has_runnable() cannot answer that: the per-CPU idle task lives in the
 * same RB tree (vruntime UINT64_MAX) and schedule() leaves the calling task
 * linked while it decides.  Work stealing must only kick in when nothing
 * else on this CPU can run, otherwise every blocking syscall would migrate a
 * task and churn the queues.
 */
static int rq_has_runnable_other(struct run_queue *rq, struct task_struct *self) {
    struct rb_node *node = rb_find_min(&rq->ready_tree);
    while (node) {
        struct task_struct *t =
            (struct task_struct *)((uintptr_t)node - offsetof(struct task_struct, rb_node));
        if (t != self && t->pid != 0 &&
            (t->state == TASK_READY || t->state == TASK_RUNNING)) {
            return 1;
        }
        node = rb_next(node);
    }
    return 0;
}

/*
 * rq_runnable_count: number of stealable (READY, not on a CPU) non-idle
 * tasks in @rq.  Caller holds rq->lock.
 *
 * Used to keep the stealer from taking a donor's *last* runnable task: the
 * donor would then go idle and steal it right back on its next schedule(),
 * which on -smp 4 produced a permanent ping-pong between two idle CPUs
 * (thousands of "stole task hello" lines, no progress).  Leaving at least
 * one task behind guarantees the donor makes progress on its own.
 */
static int rq_runnable_count(struct run_queue *rq) {
    int n = 0;
    struct rb_node *node = rb_find_min(&rq->ready_tree);
    while (node) {
        struct task_struct *t =
            (struct task_struct *)((uintptr_t)node - offsetof(struct task_struct, rb_node));
        if (t->pid != 0 && t->state == TASK_READY && t->on_cpu == 0 &&
            t->in_ready_tree) {
            n++;
        }
        node = rb_next(node);
    }
    return n;
}

/* Unlink @t from @rq's circular list.  Caller holds rq->lock. */
static void rq_list_unlink(struct run_queue *rq, struct task_struct *t) {
    if (!rq->head || !t) return;
    if (rq->head == t && t->next == t) {
        rq->head = NULL;
        t->next = t;
        return;
    }
    struct task_struct *scan = rq->head;
    int guard = rq->count + 1;
    while (guard-- > 0 && scan->next != t) scan = scan->next;
    if (scan->next != t) return;          /* not a member: nothing to do */
    scan->next = t->next;
    if (rq->head == t) rq->head = t->next;
    t->next = t;
}

/* Link @t into @rq's circular list.  Caller holds rq->lock. */
static void rq_list_link(struct run_queue *rq, struct task_struct *t) {
    if (!rq->head) {
        t->next = t;
        rq->head = t;
        return;
    }
    t->next = rq->head->next;
    rq->head->next = t;
}

/* ================================================================
 * FIXED (v4.6.0): RPT-§4.7 — deferred release of the running reference.
 *
 * do_exit_current() installs the departing task in rq->exit_pending just
 * before its final schedule().  The next task that schedules on this CPU
 * (and is therefore running on a different kernel stack) drops that
 * reference.  This closes the reference-count leak that kept every exited
 * task at ref_count 2 forever (task_free unreachable, PID space exhausts)
 * without ever allowing waitpid() to free a ZOMBIE that is still running
 * on its own kernel stack.
 * ================================================================ */
static void sched_process_exit_pending(int cpu_id) {
    if (cpu_id < 0 || cpu_id >= MAX_CPUS) return;
    struct run_queue *rq = &per_cpu_rq[cpu_id];
    struct task_struct *dead = NULL;

    uint64_t flags = irq_save();
    spin_lock(&rq->lock);
    if (rq->exit_pending && rq->exit_pending != current) {
        dead = rq->exit_pending;
        rq->exit_pending = NULL;
    }
    spin_unlock(&rq->lock);
    irq_restore(flags);

    if (dead) {
        /* FIXED (v4.13.0): AUDIT-P1-8 — the running reference of a task
         * switched out (including an exiting one) is now released by
         * sched_finish_switch() on the incoming task's stack, at the moment
         * the outgoing task is truly off the CPU.  The old deferred release
         * here would put it a second time.  Nothing left to do: just clear
         * the slot (done above). */
        (void)dead;
    }
}

/* ================================================================
 * Global state
 * ================================================================ */
/*
 * FIXED (v4.7.4): `current` is a macro over this_cpu()->current_task (see
 * sched.h).  boot_current is only the pre-GS fallback used by
 * scheduler_init() before smp_init() programs the GS base.
 */
struct task_struct *boot_current = NULL;
static struct task_struct *init_task = NULL;  /* pid=1, reaper for orphans */
/* One idle task per CPU: an AP must never resume the BSP's idle context. */
struct task_struct *idle_tasks[MAX_CPUS];

struct task_struct *sched_idle_task(int cpu) {
    if (cpu < 0 || cpu >= MAX_CPUS) return NULL;
    return idle_tasks[cpu];
}

/*
 * FIXED (v4.7.5): republish the BSP's per-CPU scheduler identity.
 *
 * smp_init() memsets cpu_data[] (it must start from a known state before the
 * MADT is parsed), and kernel_main()/the BSP keeps executing in the idle
 * task's context across that call.  Up to v4.7.4 `current` was only
 * published inside schedule(), so after the memset cpu_data[0].current_task
 * and .kernel_stack were zero and `current` became NULL for the rest of the
 * boot: every syscall returned early, the first exec'd user task could not
 * be scheduled, and the machine wedged with an endless MCS budget warning
 * (seen in QEMU on -smp 1 as well as -smp 4).  smp_init() calls this
 * immediately after it (re)programs IA32_GS_BASE for CPU 0.
 */
void sched_bsp_restore(void) {
    struct task_struct *t = boot_current;
    cpu_data[0].current_task = t;
    if (t && t->stack_phys) {
        cpu_data[0].kernel_stack =
            (uint64_t)(uintptr_t)t->stack_phys + KERNEL_STACK_SIZE;
    }
}

/* Per-CPU run queues (SMP)
 * FIXED (v4.7.5): each online CPU owns one queue and drains it with its own
 * schedule() loop (the BSP from kernel_main(), APs from ap_idle_loop()).
 * Tasks are spread over the online CPUs at creation, woken on the CPU that
 * owns them (IPI_RESCHED), and migrated either by affinity (smp_migrate_task)
 * or by pull-based stealing when a CPU is about to go idle (smp_schedule). */
struct run_queue per_cpu_rq[MAX_CPUS];

/* Global minimum virtual runtime for vruntime-based fair scheduling.
 * Initialized to 0 so that the first task gets vruntime=0.
 * Updated in schedule() to track the minimum vruntime among all
 * ready tasks. New tasks start at min_vruntime to ensure fairness. */
uint64_t min_vruntime = 0;

/* smp_init() sets this to 1 after GS is configured for the BSP */
int smp_sched_ready = 0;

/*
 * FIXED (v4.1.6): current_cpu_id() moved to smp.h as a static inline
 * that uses this_cpu()->cpu_id.  The previous version in sched.c read
 * an int from GS:0, which was incorrect (GS:0 stores a pointer to
 * struct cpu_data, not a raw cpu_id int).  (BUG 6.5)
 */

/* ================================================================
 * PID bitmap allocator — O(1) lookup, O(1) alloc
 * ================================================================ */
#define MAX_PID           8192
#define PID_BITMAP_WORDS  (MAX_PID / 64)  /* 128 uint64_t entries */
static uint64_t pid_bitmap[PID_BITMAP_WORDS];
static int next_pid = 2;  /* 0=idle, 1=init, user tasks start at 2 */
static spinlock_t pid_lock = {0};  /* protects PID bitmap allocation */

/*
 * FIXED (v4.7.2): task_get_by_pid() (pid_lock) is called from the keyboard
 * IRQ path via do_sys_kill().  An interrupt does not change current_task,
 * so MCS classified the IRQ's acquisition as recursion by the interrupted
 * holder and let both run inside the critical section (audit S-C3, W-1).
 * Mask interrupts on every acquisition; per-CPU flag stack keeps the call
 * sites unchanged.
 */
static uint32_t pid_lock_depth[MAX_CPUS];
static uint64_t pid_lock_flags[MAX_CPUS][8];

static inline void pid_lock_acq(void) {
    int c = current_cpu_id();
    if (c < 0 || c >= MAX_CPUS) c = 0;
    uint32_t d = pid_lock_depth[c];
    if (d >= 8) d = 7;
    pid_lock_flags[c][d] = mcs_irq_save();
    pid_lock_depth[c] = d + 1;
    spin_lock(&pid_lock);
}

static inline void pid_lock_rel(void) {
    int c = current_cpu_id();
    if (c < 0 || c >= MAX_CPUS) c = 0;
    uint32_t d = pid_lock_depth[c];
    if (d == 0) d = 1;
    pid_lock_depth[c] = d - 1;
    spin_unlock(&pid_lock);
    mcs_irq_restore(pid_lock_flags[c][d - 1]);
}

/* PID → task_struct lookup table (O(1) instead of O(n) scan) */
static struct task_struct *pid_table[MAX_PID];

/*
 * FIXED (v4.12.0): §8 #8 — threads currently alive in a thread group.
 *
 * Zombies are counted: an unreaped thread still occupies a task slot, so
 * excluding it would let `while (clone(), don't reap)` bypass the ceiling.
 * Linear in MAX_PID under pid_lock; clone() calls it once per thread, which
 * is negligible next to the page-table/frame setup it guards.
 */
int sched_thread_count(int tgid) {
    int n = 0;
    pid_lock_acq();
    for (int pid = 0; pid < MAX_PID; pid++) {
        struct task_struct *t = pid_table[pid];
        if (t && t->tgid == tgid) n++;
    }
    pid_lock_rel();
    return n;
}

/*
 * FIXED (v4.15.1): P0-A — live peers of this task in its thread group.
 *
 * `exit()` of a CLONE_VM thread must not tear down process-wide resources
 * (fd table, IPC attaches, VMAs, address space) while any sibling thread is
 * still alive.  This counts the other tasks of @tgid that are still
 * non-zombie/non-dead (an already-exited zombie no longer executes nor
 * needs resources; its task_free only drops references).  pid_lock keeps
 * the count consistent with task_free's removal of the pid_table slot.
 */
int sched_group_live_peers(int tgid, int exclude_pid) {
    int n = 0;
    pid_lock_acq();
    for (int pid = 0; pid < MAX_PID; pid++) {
        struct task_struct *t = pid_table[pid];
        if (!t || t->pid == exclude_pid) continue;
        if (t->tgid != tgid) continue;
        if (t->state == TASK_DEAD || t->state == TASK_ZOMBIE) continue;
        n++;
    }
    pid_lock_rel();
    return n;
}

static inline void pid_set_bit(int pid) {
    pid_bitmap[pid / 64] |= (1ULL << (pid % 64));
}

static inline void pid_clear_bit(int pid) {
    pid_bitmap[pid / 64] &= ~(1ULL << (pid % 64));
}

static inline int pid_test_bit(int pid) {
    return (pid_bitmap[pid / 64] >> (pid % 64)) & 1;
}

static int alloc_pid(void) {
    pid_lock_acq();

    /* Reserve pid 0 and 1 */
    pid_set_bit(0);
    pid_set_bit(1);

    /* Scan for a free PID using rotating next_pid cursor */
    for (int attempt = 0; attempt < MAX_PID; ++attempt) {
        int pid = next_pid;
        next_pid = (pid + 1 >= MAX_PID) ? 2 : pid + 1;
        if (!pid_test_bit(pid)) {
            pid_set_bit(pid);
            pid_lock_rel();
            return pid;
        }
    }
    pid_lock_rel();
    return -1;  /* PID space exhausted */
}

static void free_pid(int pid) {
    pid_lock_acq();
    if (pid >= 2 && pid < MAX_PID) {
        pid_clear_bit(pid);
        pid_table[pid] = NULL;  /* clear O(1) lookup entry */
    }
    pid_lock_rel();
}

/* Register a task in the O(1) lookup table */
static inline void pid_register(int pid, struct task_struct *t) {
    if (pid >= 0 && pid < MAX_PID) {
        pid_table[pid] = t;
    }
}

/* ================================================================
 * Task lookup — O(1) via PID table
 * ================================================================ */

struct task_struct *find_task_by_pid(int pid) {
    if (pid < 0 || pid >= MAX_PID) return NULL;
    /*
     * FIXED (v4.1.4): Hold pid_lock while reading pid_table and checking
     * task state.  Without the lock, the task could be freed between the
     * pid_table read and the state check (TOCTOU race), leading to UAF.
     * (BUG 4.3)
     *
     * FIXED (v4.2.4): Returned pointer is still valid only until the
     * caller releases the lock.  Callers must increment the task's
     * reference count if they need to hold the pointer beyond the
     * lock scope.  (BUG-FIND-UAF)
     *
     * DEPRECATED (v4.2.6): Use task_get_by_pid() instead.  This function
     * is kept for backward compatibility but all new callers should use
     * the task_get_by_pid() / task_put() API. */
    pid_lock_acq();
    struct task_struct *t = pid_table[pid];
    if (t && t->state != TASK_DEAD && t->state != TASK_ZOMBIE) {
        /* Increment ref_count so the task won't be freed while
         * the caller holds the pointer */
        __sync_fetch_and_add(&t->ref_count, 1);
        pid_lock_rel();
        return t;
    }
    pid_lock_rel();
    return NULL;
}

/* REFCOUNT (v4.2.6): task_get_by_pid — preferred API for task lookup.
 * Returns a task with ref_count incremented, or NULL if not found.
 * Includes ZOMBIE tasks (unlike find_task_by_pid which skips them)
 * so that waitpid() can collect them. */

/*
 * FIXED (1.0): THREAD-GROUP — collect every live task of a thread group.
 *
 * Signal delivery is per process, not per thread: kill(tid) or kill(tgid)
 * must reach all threads of the group, otherwise SIGTERM to a process leaves
 * its pthreads running (and a signal targeted at a non-leader thread reaches
 * only that thread).  Returns the number of task ids written to @out.
 */
int sched_collect_thread_group(int tgid, int *out, int max) {
    if (!out || max <= 0 || tgid <= 0) return 0;
    int n = 0;
    pid_lock_acq();
    for (int pid = 0; pid < MAX_PID && n < max; pid++) {
        struct task_struct *t = pid_table[pid];
        if (!t || t->state == TASK_DEAD) continue;
        if (t->tgid == tgid || t->pid == tgid) out[n++] = t->pid;
    }
    pid_lock_rel();
    return n;
}

/*
 * FIXED (v4.12.0): §6.A A3 — process-group selection for kill().
 *
 * Returns the pid of the leader (pid == tgid) of every thread group whose
 * pgid matches, one entry per group.  The signal is then delivered through
 * do_sys_kill(leader) which fans the post out to that group's threads, so a
 * group kill delivers exactly one signal per *process*, as POSIX requires
 * (iterating raw tasks would deliver it once per thread of any group).
 *
 * Dead/zombie entries are skipped; a group whose leader is gone but whose
 * members remain is reported through its lowest-pid member.
 */
int sched_collect_pgid_groups(int pgid, int *out, int max) {
    if (!out || max <= 0) return 0;
    int n = 0;
    pid_lock_acq();
    for (int pid = 0; pid < MAX_PID && n < max; pid++) {
        struct task_struct *t = pid_table[pid];
        if (!t || t->state == TASK_DEAD || t->pgid != pgid) continue;
        /* Already represented by an earlier member of the same group? */
        int seen = 0;
        for (int i = 0; i < n; i++) {
            struct task_struct *rep = pid_table[out[i]];
            if (rep && rep->tgid == t->tgid) { seen = 1; break; }
        }
        if (seen) continue;
        /* Prefer the leader when it is still alive. */
        struct task_struct *rep = (t->tgid == t->pid) ? t : NULL;
        if (!rep) {
            struct task_struct *lead = (t->tgid >= 0 && t->tgid < MAX_PID)
                                       ? pid_table[t->tgid] : NULL;
            if (lead && lead->state != TASK_DEAD && lead->pgid == pgid) rep = lead;
        }
        out[n++] = rep ? rep->pid : t->pid;
    }
    pid_lock_rel();
    return n;
}

/*
 * FIXED (v4.9.3): B-EXEC-THREADS — count the tasks that still reference an
 * address space (@cr3), excluding @exclude_pid.  exec() must not free the
 * page table of the image it is replacing while a CLONE_VM sibling thread is
 * still scheduled with it: the sibling would walk freed page tables on its
 * next syscall/return (use-after-free).  The caller uses this to decide
 * whether the old PML4 can be released.
 */
int sched_vm_users(uint64_t cr3, int exclude_pid) {
    if (!cr3) return 0;
    int users = 0;
    pid_lock_acq();
    for (int pid = 0; pid < MAX_PID; ++pid) {
        struct task_struct *t = pid_table[pid];
        if (!t || t->pid == exclude_pid) continue;
        if (t->state == TASK_DEAD) continue;
        if (t->cr3 == cr3) users++;
    }
    pid_lock_rel();
    return users;
}

struct task_struct *task_get_by_pid(int pid) {
    if (pid < 0 || pid >= MAX_PID) return NULL;
    pid_lock_acq();
    struct task_struct *t = pid_table[pid];
    if (t && t->state != TASK_DEAD) {
        __sync_fetch_and_add(&t->ref_count, 1);
        pid_lock_rel();
        return t;
    }
    pid_lock_rel();
    return NULL;
}

/* REFCOUNT (v4.2.6): task_free — actually free all task resources.
 * Called automatically by task_put() when ref_count reaches 0 and
 * the task is in ZOMBIE or DEAD state.
 *
 * Frees in order: kernel stack, page tables, file descriptors,
 * signal state, VMAs, PID, and finally the task_struct itself. */
void task_free(struct task_struct *t) {
    if (!t) return;
    /* FIXED (v4.6.0): RPT-§4.7 — defensive: freeing the task that is still
     * executing would free the very kernel stack we are running on.  With
     * the corrected reference accounting this cannot happen; if it does,
     * leak instead of taking the machine down and leave a breadcrumb. */
    if (t == current) {
        log_printf(LOG_LEVEL_ERR, "task_free: refusing to free running task pid=%d\n", t->pid);
        return;
    }

    /* FIXED (v4.13.0): AUDIT-P1-9 — publish TASK_DEAD and detach the
     * pid_table slot BEFORE tearing anything down.  The old code set
     * TASK_DEAD at the very end, so for the whole (millisecond-scale)
     * teardown task_get_by_pid() could still hand the task out with a
     * reference; kill()/tgkill()/Ctrl+C used such a reference after
     * task_free() had kfree'd the task_struct.  From here on, lookups see
     * an empty slot, and the refcount path in task_put() is the only door
     * left into task_free(). */
    if (t->pid >= 0 && t->pid < MAX_PID) {
        pid_lock_acq();
        if (pid_table[t->pid] == t) pid_table[t->pid] = NULL;
        t->state = TASK_DEAD;
        pid_lock_rel();
    }

    /* FIXED (v4.11.0): P2-18 — release the create_task() slot (balanced with
     * the gate at the top of create_task). */
    if (__sync_sub_and_fetch(&g_task_count, 1) < 0) {
        log_printf(LOG_LEVEL_ERR, "task_free: task count underflow (pid=%d)\n", t->pid);
        g_task_count = 0;
    }

    /* FIXED (v4.6.0): RPT-§11.6 — let the net stack unlink/free any blocked
     * AF_UNIX queue nodes owned by this task before its task_struct (and
     * the task pointer they hold) is released.  Declared locally to keep
     * this core scheduler file free of the net/vfs header dependency
     * (net/unix.h pulls in fs.h); the definition lives in kernel/net/unix.c. */
    extern void unix_task_exit(struct task_struct *t);
    unix_task_exit(t);

    log_printf(LOG_LEVEL_DEBUG, "task_free: freeing pid=%d (%s)\n", t->pid, t->name);

    /* 1. Close all file descriptors.
     *
     * FIXED (1.0): CLONE_FILES — a thread's descriptors belong to the whole
     * process.
     * FIXED (v4.15.1): P0-A — closing them is the job of the LAST member of
     * the thread group (this task has already been removed from pid_table,
     * so peers == 0 means nobody else is left).  A leader reaped while its
     * threads are still alive must leave the shared descriptors open; a task
     * with a private (unshared) table can always close its own.  The table
     * reference is dropped by every task. */
    if (sched_group_live_peers(t->tgid, t->pid) == 0 || !t->fd_shared) fd_close_all(t);
    fd_table_release(t);

    /* 2. Free all VMAs */
    vma_free_all(t);

    /* 3. Free signal state */
    if (t->sig) {
        kfree(t->sig);
        t->sig = NULL;
    }

    /* 3b. Free the seccomp filter.
     * FIXED (v4.11.0): P1-13 — task_free() never released t->seccomp, so
     * every task that installed a BPF filter leaked its whole program
     * (up to SECCOMP_MAX_BPF_LEN * sizeof(struct sock_filter) bytes) and a
     * filter-inheriting fork leaked a copy per child.  Since v4.11.0 a
     * filter is one exact-size allocation owned by the task (see seccomp.h),
     * so this single kfree() releases it. */
    if (t->seccomp) {
        kfree(t->seccomp);
        t->seccomp = NULL;
    }

    /* 4. Free kernel stack
     * FIXED (v4.5.0): P0-TASK-STACK — order-2 allocation now.
     * FIXED (v4.5.2): V-01 — order 3 (32KB) with a guard page; restore
     * the guard's identity mapping before returning the pages. */
    if (t->stack_phys) {
        kernel_stack_guard(t->stack_phys, 0);
        free_pages(t->stack_phys, KERNEL_STACK_ORDER);
        t->stack_phys = NULL;
    }

    /* FIXED (v4.5.0): P0-2 — User stack pages were previously stored in
     * stack_phys/stack_phys2, clobbering the kernel stack page pointer
     * (create_task allocated it) and leaking it forever.  User pages now
     * live in their own fields.
     *
     * FIXED (v4.6.0): RPT-§4.5 — the user stack pages are MAPPED in t->cr3
     * and their reference is owned by that mapping: free_pagetable() below
     * walks the leaf PTEs and does the page_ref_dec (returning them to the
     * buddy allocator).  Freeing them here first would double-decrement the
     * page reference (buddy reuse while a child still maps it → cross-process
     * UAF).  Only the field bookkeeping remains. */
    t->user_stack_phys = NULL;
    t->stack_phys2 = NULL;

    /* 5. Free page tables.
     * FIXED (v4.15.1): P0-A — the old rule "free only when cr3_owned" broke a
     * thread group whose LEADER exits first: the leader owned the PML4, the
     * surviving CLONE_VM threads still run on it with cr3_owned = 0, and
     * freeing it here handed the page-table pages back to the buddy allocator
     * under live threads (kernel UAF).  Ownership is now decided by actual
     * use: release the address space when no other task in pid_table
     * references this CR3 (the leader was already unlinked at the top of this
     * function, so sched_vm_users sees the survivors).  A CLONE_VM thread
     * that happens to be the last one out frees the group's PML4 here even
     * though cr3_owned is 0.  The kernel CR3 is never freed. */
    if (t->cr3 && t->cr3 != get_kernel_cr3() && sched_vm_users(t->cr3, t->pid) == 0) {
        extern void free_pagetable(uint64_t pml4_phys);
        free_pagetable(t->cr3);
    }
    t->cr3 = 0;
    t->cr3_owned = 0;

    /* 6. Free PID.
     * FIXED (v4.6.0): RPT-§6.1 — free_pid() clears the pid_table entry under
     * pid_lock.  The old code then wrote pid_table[t->pid] = NULL *without*
     * the lock, which could erase a new task that had just reused the PID:
     * a classic PID-reuse race.  The unlocked write is gone; the state
     * change to TASK_DEAD happens first so no lookup can hand the task out
     * while the PID is being recycled. */
    t->state = TASK_DEAD;
    free_pid(t->pid);

    /* 7. Free the task_struct itself */
    kfree(t);

    log_printf(LOG_LEVEL_DEBUG, "task_free: done\n");
}

/* ================================================================
 * Children list management
 * ================================================================ */

static void add_child(struct task_struct *parent, struct task_struct *child) {
    struct child_node *node = (struct child_node *)kmalloc(sizeof(*node));
    if (!node) {
        /* FIXED (v4.6.0): RPT-§6.1 — no longer silently drops the parent
         * link: the child would have been invisible to waitpid() and its
         * zombies uncollectable.  The child still has parent set, so
         * reparent_children_to_init() on parent exit still finds it. */
        log_printf(LOG_LEVEL_ERR, "add_child: kmalloc failed for pid=%d (child stays unlinked)\n",
                   child ? child->pid : -1);
        return;
    }
    spin_lock((spinlock_t*)&parent->child_lock);
    node->child = child;
    node->next = parent->children;
    parent->children = node;
    child->parent = parent;
    spin_unlock((spinlock_t*)&parent->child_lock);
}

void reparent_children_to_init(struct task_struct *task) {
    if (!task || !task->children) return;
    if (!init_task) return;

    /*
     * FIXED (v4.1.4): Hold both the task's child_lock and init_task's
     * child_lock to prevent concurrent modification of the children
     * linked lists.  Without locks, concurrent exits on SMP can corrupt
     * the init_task->children list.  (BUG 4.2)
     */
    spin_lock((spinlock_t*)&task->child_lock);
    spin_lock((spinlock_t*)&init_task->child_lock);

    struct child_node *node = task->children;
    while (node) {
        if (node->child) {
            node->child->parent = init_task;
        }
        struct child_node *next = node->next;
        node->next = init_task->children;
        init_task->children = node;
        node = next;
    }
    task->children = NULL;

    spin_unlock((spinlock_t*)&init_task->child_lock);
    spin_unlock((spinlock_t*)&task->child_lock);
}

/* FIXED (v4.5.0): P2-INIT-REAP — init never runs (rsp=NULL, never
 * scheduled) and has no waitpid loop, so orphans reparented to it stayed
 * ZOMBIE forever and leaked their task resources (audit finding).  Reap
 * init's zombie children from schedule(), which runs on every CPU.
 * task_put() frees the task when ref_count hits 0 in ZOMBIE state. */
void reap_init_zombies(void) {
    if (!init_task) return;

    spin_lock((spinlock_t*)&init_task->child_lock);
    struct child_node **pp = &init_task->children;
    while (*pp) {
        struct child_node *node = *pp;
        struct task_struct *child = node->child;
        if (child && (child->state == TASK_ZOMBIE || child->state == TASK_DEAD)) {
            *pp = node->next;
            kfree(node);
            task_put(child);
        } else {
            pp = &node->next;
        }
    }
    spin_unlock((spinlock_t*)&init_task->child_lock);
}

/* ================================================================
 * Scheduler initialization
 * ================================================================ */

/* ================================================================
 * sched_create_idle: build the idle task for one CPU.
 *
 * FIXED (v4.7.4): the idle task used to be a single global created by
 * scheduler_init().  With real AP scheduling each CPU needs its own idle
 * context (own stack, own cr3, own run-queue slot) — resuming the BSP's
 * idle on another core would switch to a stack that is live elsewhere.
 * PID 0 belongs to the BSP's idle; AP idles are named idle1..idleN and are
 * not reachable through the PID table (they never run user code).
 * ================================================================ */
struct task_struct *sched_create_idle(int cpu) {
    if (cpu < 0 || cpu >= MAX_CPUS) return NULL;

    struct task_struct *t = (struct task_struct *)kmalloc(sizeof(*t));
    if (!t) return NULL;
    memset(t, 0, sizeof(*t));

    void *stack = alloc_pages(KERNEL_STACK_ORDER);
    if (!stack) { kfree(t); return NULL; }
    kernel_stack_guard(stack, 1);

    t->rsp        = (uint64_t *)((uintptr_t)stack + KERNEL_STACK_SIZE);
    t->stack_phys = stack;
    t->cr3        = get_kernel_cr3();
    t->pid        = 0;
    t->state      = TASK_RUNNING;
    t->priority   = 0;                 /* lowest priority */
    t->time_slice = 1;
    t->vruntime   = UINT64_MAX;        /* only runs when nothing else is ready */
    t->cpu_mask   = 0xFF;
    t->cpu_id     = cpu;
    t->next       = t;
    t->parent     = NULL;
    t->children   = NULL;
    t->pgid       = 0;
    t->session_id = 0;
    t->t_errno    = 0;
    t->ref_count  = 1;
    t->in_ready_tree = 0;
    t->umask_value = 022;    /* FIXED (v4.7.7): per-CPU idle needs it too */
    fpu_state_init(t);
    if (cpu == 0) {
        strncpy(t->name, "idle", sizeof(t->name) - 1);
        pid_register(0, t);
    } else {
        t->name[0] = 'i'; t->name[1] = 'd'; t->name[2] = 'l';
        t->name[3] = 'e'; t->name[4] = (char)('0' + (cpu % 10));
        t->name[5] = '\0';
    }
    fd_table_init(t);

    struct run_queue *rq = &per_cpu_rq[cpu];
    uint64_t f = irq_save();
    spin_lock(&rq->lock);
    rq->head  = t;
    rq->count = 1;
    t->rb_node.key = t->vruntime;
    rb_insert(&rq->ready_tree, &t->rb_node);
    t->in_ready_tree = 1;
    spin_unlock(&rq->lock);
    irq_restore(f);

    idle_tasks[cpu] = t;
    return t;
}

void scheduler_init(void) {
    /*
     * FIXED (v4.3.2): BSS-001 — Check kernel stack canary before scheduler init.
     * The stack canary (0xDEAD0000BEEFCAFE) is written at __stack_bottom by
     * entry.S.  If it's been overwritten, the stack overflowed past its 64KB
     * boundary.  We log the error and attempt to continue, but the kernel
     * may be unstable.  Previously this corruption silently zeroed 'current'
     * and 'idle_task' (BUG-CURRENT-NULL) and corrupted 'kernel_cr3'
     * (BUG-CR3-CACHE), causing the scheduler to deadlock.
     */
    extern uint64_t __stack_bottom;
    volatile uint64_t *canary = (volatile uint64_t *)&__stack_bottom;
    /*
     * FIXED (v4.7.6): only report a canary mismatch when a canary was
     * actually planted.  entry.S writes it on the Multiboot path; a UEFI
     * handoff (uefi_kernel_entry) never runs that code, so __stack_bottom
     * is 0 and the old check printed "STACK OVERFLOW DETECTED! canary=0x0"
     * on every UEFI boot — a scary, false corruption report (audit v4.7.5).
     * 0 means "not initialised"; plant it and continue silently.
     */
    if (*canary == 0) {
        *canary = 0xDEAD0000BEEFCAFEULL;
    } else if (*canary != 0xDEAD0000BEEFCAFEULL) {
        log_printf(LOG_LEVEL_ERR, "sched: STACK OVERFLOW DETECTED! "
                   "canary=%p (expected 0xDEAD0000BEEFCAFE)\n", (void*)*canary);
        log_printf(LOG_LEVEL_ERR, "sched: BSS may be corrupted. Restoring canary.\n");
        *canary = 0xDEAD0000BEEFCAFEULL;
    }

    /*
     * Initialize PID bitmap — reserve 0 (idle) and 1 (init).
     * page_table_init() is already called in kernel_main() before
     * scheduler_init(). get_kernel_cr3() returns the cached CR3.
     */
    memset(pid_bitmap, 0, sizeof(pid_bitmap));
    memset(pid_table, 0, sizeof(pid_table));
    memset(per_cpu_rq, 0, sizeof(per_cpu_rq));
    pid_set_bit(0);
    pid_set_bit(1);

    /* Initialize per-CPU run queues */
    for (int i = 0; i < MAX_CPUS; i++) {
        per_cpu_rq[i].head = NULL;
        per_cpu_rq[i].count = 0;
        spin_init(&per_cpu_rq[i].lock);  /* FIXED (v4.1.6): use spin_init for spinlock_t */
        rb_init(&per_cpu_rq[i].ready_tree);
    }

    /* Create the BSP idle task (pid=0) via the shared per-CPU factory. */
    sched_set_current(sched_create_idle(0));
    ASSERT(current != NULL);
    idle_tasks[0] = current;

    /* Create init task (pid=1) */
    struct task_struct *init = (struct task_struct *)kmalloc(sizeof(*init));
    if (init) {
        memset(init, 0, sizeof(*init));
        init->rsp        = NULL;
        init->cr3        = get_kernel_cr3();
        init->pid        = 1;
        /* FIXED (v4.5.1): P0-PGID — init leads its own group/session. */
        init->pgid       = 1;
        init->session_id = 1;
        init->state      = TASK_RUNNING;
        init->parent     = current;
        init->children   = NULL;
        init->t_errno    = 0;
        init->ref_count  = 1;         /* REFCOUNT (v4.2.6) */
        init->vruntime   = 0;
        /* FIXED (v4.6.0): RPT-§4.2 — only the init task (pid 1) keeps the
         * full capability set.  Every other task starts with an EMPTY
         * capability set (see create_task); capabilities are raised by
         * the credential model (setuid(0) + capability.c) instead of
         * being granted to every new process on creation. */
        init->cap_effective = 0xFFFFFFFFFFFFFFFFULL;
        init->cap_permitted = 0xFFFFFFFFFFFFFFFFULL;
        strncpy(init->name, "init", sizeof(init->name) - 1);
        init->tgid = init->pid;   /* FIXED (1.0): THREAD-GROUP — leader of its own group */
    fd_table_init(init);

        /* Do NOT add init to the circular run queue — it has no stack
         * and never runs.  Children are reparented here on exit. */
        init->next = init;   /* self-loop, outside the run queue */
        pid_register(1, init);
        init_task = init;
        log_printf(LOG_LEVEL_INFO, "sched: init task created pid=1\n");
    }
}

/* ================================================================
 * Task creation
 * ================================================================ */

/*
 * syscall_return_point is the address in syscall_entry right after
 * "call syscall_trap".  Fork children return here to go through the
 * normal syscall return path (pop regs → swapgs → sysretq).
 */
extern void syscall_return_point(void);

/*
 * FIXED (v4.14.0): AUDIT-P1-7 — destination-queue vruntime inheritance.
 *
 * FIXED (1.0): SCHED-VRUNTIME-INHERIT joined the destination queue's own
 * vruntime scale inside create_task()'s enqueue block.  Since
 * create_task(NULL) no longer enqueues at all, that adjustment moved here
 * so a fork/clone child is still initialised against the queue it is about
 * to join (sched_start_task() is now the first enqueue for those tasks).
 * Caller holds rq->lock.  Skips the idle sentinel (pid 0 / UINT64_MAX) and
 * leaves t->vruntime at the global floor when the queue has no other task.
 */
static void rq_inherit_vruntime(struct run_queue *rq, struct task_struct *t) {
    struct rb_node *mn = rb_find_min(&rq->ready_tree);
    while (mn) {
        struct task_struct *mt =
            (struct task_struct *)((uintptr_t)mn - offsetof(struct task_struct, rb_node));
        if (mt->pid != 0 && mt->vruntime != UINT64_MAX) {
            t->vruntime = mt->vruntime;
            break;
        }
        mn = rb_next(mn);
    }
}

struct task_struct *create_task(void (*fn)(void)) {
    /* FIXED (v4.11.0): P2-18 — fail closed once the task ceiling is reached
     * instead of letting the heap/PID space run out in the middle of a task
     * creation.  Balanced in task_free(). */
    if (__sync_fetch_and_add(&g_task_count, 1) >= MAX_TASKS) {
        __sync_fetch_and_sub(&g_task_count, 1);
        { int _c = current_cpu_id(); if (_c < 0 || _c >= MAX_CPUS) _c = 0;
          g_create_task_errno[_c] = EAGAIN; }   /* FIXED (v4.12.0): §8 #8 */
        log_printf(LOG_LEVEL_WARN,
                   "create_task: task limit %d reached, refusing new task\n",
                   MAX_TASKS);
        return NULL;
    }

    /* Allow fn==NULL for fork children */
    struct task_struct *t = (struct task_struct *)kmalloc(sizeof(*t));
    if (!t) {
        __sync_fetch_and_sub(&g_task_count, 1);
        { int _c = current_cpu_id(); if (_c < 0 || _c >= MAX_CPUS) _c = 0;
          g_create_task_errno[_c] = ENOMEM; }
        return NULL;
    }
    memset(t, 0, sizeof(*t));

    /* Initialize default resource limits */
    t->rlimit_cur[RLIMIT_CPU]    = 0xFFFFFFFFFFFFFFFFULL;  /* unlimited */
    t->rlimit_max[RLIMIT_CPU]    = 0xFFFFFFFFFFFFFFFFULL;
    t->rlimit_cur[RLIMIT_DATA]   = 0xFFFFFFFFFFFFFFFFULL;  /* unlimited */
    t->rlimit_max[RLIMIT_DATA]   = 0xFFFFFFFFFFFFFFFFULL;
    t->rlimit_cur[RLIMIT_STACK]  = 8 * 1024 * 1024;        /* 8 MB */
    t->rlimit_max[RLIMIT_STACK]  = 8 * 1024 * 1024;
    t->rlimit_cur[RLIMIT_NOFILE] = MAX_FDS;
    t->rlimit_max[RLIMIT_NOFILE] = MAX_FDS;
    t->rlimit_cur[RLIMIT_AS]     = 0xFFFFFFFFFFFFFFFFULL;  /* unlimited */
    t->rlimit_max[RLIMIT_AS]     = 0xFFFFFFFFFFFFFFFFULL;

    /* Initialize per-process brk (heap start) */
    t->brk = 0x70000000ULL;

    /* Set default working directory */
    t->cwd[0] = '/';
    t->cwd[1] = '\0';

    /* Allocate the task kernel stack.
     * FIXED (v4.5.0): P0-TASK-STACK — was a single 4KB page; the selftest
     * running on the bootstrap task overflows that (see sched.h).
     * FIXED (v4.5.2): V-01 — 32KB (order 3) with an unmapped guard page at
     * the bottom (see kernel_stack_guard). */
    void *stack_page = alloc_pages(KERNEL_STACK_ORDER);
    if (!stack_page) {
        kfree(t);
        __sync_fetch_and_sub(&g_task_count, 1);
        return NULL;
    }

    /* Stack grows downward: top of the region.  The lowest page is the
     * guard and stays unmapped. */
    uint8_t *stack_top = (uint8_t *)stack_page + KERNEL_STACK_SIZE;
    kernel_stack_guard(stack_page, 1);
    uint64_t *sp = (uint64_t *)stack_top;

    /*
     * FIXED (v4.3.9): BOOT-08 — context_switch pushes 6 registers (rbp, rbx, r12-r15)
     * then saves RSP.  On restore, it pops 6 values then rets.  The stack
     * must have exactly 7 slots (6 registers + 1 ret addr) below stack_top.
     *
     * FIXED (v4.5.1): P0-USER-FRAME — create_user_task_from_entry() writes
     * two MORE slots after the ret address (frame[7] = user stack top,
     * frame[8] = user entry, popped by start_user).  With only 7 slots
     * reserved those two qwords land at stack_top and stack_top+8 —
     * OUTSIDE the 16 KiB kernel stack.  The buddy allocator later hands
     * the page above stack_top to another consumer (observed: order=1
     * block at 0x74c000 clobbering /hello's entry to 0x192000), so the
     * first iretq into user mode fetched a kernel pml4 page
     * (PF code 0x15 at RIP=0x192000).  Reserve 9 slots instead; for
     * plain kernel tasks frame[7]/frame[8] are simply unused zeros.
     */
    if (fn) {
        uint64_t *frame = sp - 9;
        /* FIXED (v4.13.0): AUDIT-P1-8 — the first-run trampoline pops the
         * task body from the r15 slot and returns into task_first_run, which
         * finishes the switch protocol before calling the body (see
         * context.S and the switch note in schedule()). */
        extern void task_first_run(void);
        frame[0] = (uint64_t)fn;            /* r15 = task body */
        frame[1] = 0;              /* r14 */
        frame[2] = 0;              /* r13 */
        frame[3] = 0;              /* r12 */
        frame[4] = 0;              /* rbx */
        frame[5] = 0;              /* rbp */
        frame[6] = (uint64_t)(uintptr_t)task_first_run; /* return address */
        frame[7] = 0;              /* user stack top (start_user, unused for kernel tasks) */
        frame[8] = 0;              /* user entry (start_user, unused for kernel tasks) */
        sp = frame;
    } else {
        /*
         * FIXED (v4.3.9): BOOT-08 — Fork child: 22 slots = 7 context_switch
         * + 2 user_rsp/rip + 13 syscall trapframe.
         *
         * Layout at RSP (lowest → highest address):
         *   [0..6]   context_switch frame (r15..ret_addr) — 7 slots
         *   [7..8]   user_rsp, user_rip — skipped by add $16, %rsp
         *   [9..23]  syscall regs — SAME order as arch/x86_64/syscall.S
         *            pushes: [9]=rax, [10]=rcx, [11]=rdx, [12]=rdi,
         *            [13]=rsi, [14]=r8, [15]=r9, [16]=r10, [17]=r11,
         *            [18]=r12, [19]=r13, [20]=r14, [21]=r15, [22]=rbx,
         *            [23]=rbp.
         *
         * FIXED (v4.5.0): P0-1 — RFLAGS and user RIP were previously
         * written to [13] and [20] (the rsi/r14 slots of the assembly
         * layout), so a fork child resumed with rsi=RFLAGS and
         * r14=0x400000.  sys_fork() overwrites [9..23] from the
         * parent's trapframe anyway; these are sane defaults for a
         * child that runs before sys_fork fills the frame.
         *
         * FIXED (v4.9.3): C-SIG-REGS — the frame grew from 22 to 24 slots
         * when rbx/rbp were added to struct trapframe.
         */
        uint64_t *frame_start = sp - 24;
        for (int i = 0; i < 24; i++) frame_start[i] = 0;

        /* --- context_switch frame at [0..6] --- */
        /* [0]=r15, [1]=r14, [2]=r13, [3]=r12, [4]=rbx, [5]=rbp — already zeroed */
        extern void syscall_first_run(void);
        frame_start[6] = (uint64_t)(uintptr_t)&syscall_first_run;  /* FIXED (v4.13.0): P1-8 */

        /* --- user RSP/RIP at [7..8] (skipped by add $16, %rsp) --- */
        frame_start[7] = 0;          /* user RSP (will be set by fork) */
        frame_start[8] = 0x400000;   /* user RIP = default entry */

        /* --- syscall regs at [9..23] --- */
        /* [9]=rax (=0, return value), [11]=rdx, [12]=rdi, [13]=rsi,
           [14]=r8, [15]=r9, [16]=r10 — already zeroed */
        frame_start[10] = 0x400000;  /* RCX = user RIP */
        frame_start[17] = 0x202;     /* R11 = user RFLAGS (IF=1) */
        /* [18]=r12, [19]=r13, [20]=r14, [21]=r15, [22]=rbx, [23]=rbp */

        sp = frame_start;
    }

    t->rsp         = sp;
    t->cr3         = get_kernel_cr3();
    t->stack_phys  = stack_page;
    t->stack_phys2 = NULL;
    t->user_stack_phys = NULL;
    /*
     * FIXED (v4.14.0): AUDIT-P1-7 — a create_task(NULL) child (fork/clone or
     * create_user_task_from_entry) is never advertised as runnable until its
     * caller has finished building the frame and calls sched_start_task().
     * Keeping it TASK_BLOCKED from the very start (instead of READY followed
     * by an enqueue/dequeue dance) is what closes the steal window.
     */
    t->state       = fn ? TASK_READY : TASK_BLOCKED;
    t->priority    = 128;        /* default medium priority */
    t->time_slice  = BASE_SLICE * (256 - t->priority) / 256;
    if (t->time_slice < 1) t->time_slice = 1;
    /*
     * FIXED (1.0): SCHED-VRUNTIME-INHERIT — the starting vruntime is chosen
     * after the destination queue is known (see below).
     *
     * The old code always used the GLOBAL min_vruntime.  On SMP each CPU
     * accounts vruntime at its own scale, and that global is simply whichever
     * CPU switched last, so a fresh task could inherit a foreign debt it can
     * never repay: on -smp 2 the selftest showed a worker starting at
     * vruntime 34385 while its destination CPU was running at 3403.  The
     * worker therefore never became the tree minimum, never ran, and the
     * parent spun in waitpid until the selftest timed out.
     *
     * A new task must start at the minimum of the queue it is about to join
     * (or at the global floor when that queue is empty).
     */
    t->vruntime    = min_vruntime;  /* provisional; refined below */
    t->cpu_mask    = 0xFF;       /* allow all CPUs */
    t->parent      = current;
    t->children    = NULL;
    t->t_errno     = 0;
    t->ref_count   = 1;         /* REFCOUNT (v4.2.6): one reference for existence */
    /* FIXED (v4.2.8): BUG-FPU-USED
     * fpu_used was never set to 1, so SSE/FPU registers were silently
     * corrupted on every context switch.  Since we cannot easily detect
     * FPU usage at runtime, assume every task uses FPU. */
    t->fpu_used    = 1;
    fpu_state_init(t);         /* FIXED (v4.6.0): RPT-§6.1 — valid initial FXSAVE image */
    /*
     * FIXED (v4.14.0): AUDIT-P0-4 — fork/clone children must inherit the
     * creator's FPU/SSE image as it was at fork time.  sys_fork() only
     * copies the GP trapframe and the scheduler's normal fpu_save() runs
     * only when the *parent* next switches out, so without this snapshot a
     * child would start with the reset image (losing x87/SSE state across
     * fork).  Capture the live registers now (fxsave64 is non-destructive)
     * and copy the 512-byte FXSAVE64 image.  create_user_task_from_entry()
     * also calls create_task(NULL); there the creating (exec'ing) task's
     * image is a valid FXSAVE64 state too and POSIX keeps the FPU
     * environment across exec, so the same copy is harmless.  Kernel
     * threads (fn != NULL) keep the clean reset image from
     * fpu_state_init(). */
    if (!fn && current) {
        fpu_save(current);
        memcpy(t->fpu_state, current->fpu_state, sizeof(t->fpu_state));
    }
    /* FIXED (v4.6.0): RPT-§4.2 — a new task starts with NO capabilities.
     * The old code granted 0xFFFF... to every task, which made every
     * capability check (setuid(0), chown, ...) succeed for unprivileged
     * processes: one setuid(0) call away from root.  init (pid 1) is the
     * only task that keeps the full set (scheduler_init). */
    t->cap_effective = 0;
    t->cap_permitted = 0;
    /* FIXED (v4.7.7): POSIX defaults for the per-process state that used to
     * be global or missing.  umask 022 is the conventional default; the
     * file-system ids track the effective ids until setfsuid/setfsgid. */
    t->umask_value = 022;
    t->fsuid = t->euid;
    t->fsgid = t->egid;
    t->pid         = alloc_pid();
    if (t->pid < 0) {
        kernel_stack_guard(stack_page, 0);
        free_pages(stack_page, KERNEL_STACK_ORDER);
        kfree(t);
        __sync_fetch_and_sub(&g_task_count, 1);
        return NULL;
    }

    /* FIXED (v4.5.1): P0-PGID — default: own process group/session.
     * (fork() overrides pgid inheritance in its child setup path where
     * POSIX requires the child to join the parent's group.) */
    t->pgid       = t->pid;
    t->session_id = t->pid;

    /* FIXED (1.0): THREAD-GROUP — a fresh task leads its own group until
     * clone() decides otherwise (sys_fork inherits the creator's tgid for
     * threads). */
    t->tgid = t->pid;
    fd_table_init(t);
    pid_register(t->pid, t);

    /* Choose a CPU for this task.
     *
     * FIXED (v4.7.4): placement is spread over the online CPUs once AP
     * scheduling is enabled (smp_init sets smp_ap_sched_enabled when more
     * than one CPU came up), so a new task starts on a queue that has its
     * own scheduler loop behind it instead of queueing behind the BSP. */
    extern int smp_ap_sched_enabled;
    if (num_cpus == 0) num_cpus = 1;
    int target_cpu = 0;
    if (smp_ap_sched_enabled) {
        /*
         * FIXED (v4.7.4): only place tasks on CPUs that are actually online.
         * num_cpus comes from the MADT at boot, so `pid % num_cpus` could
         * target a CPU that has not finished ap_entry yet — the task would
         * sit in that queue with nobody to run it (the old "selftest never
         * ran on -smp 2" failure).  Walk the online mask instead.
         * FIXED (v4.7.5): and only place it where affinity allows it.
         */
        int online[MAX_CPUS], n = 0;
        for (int c = 0; c < num_cpus && c < MAX_CPUS; c++) {
            if (c == 0 || cpu_data[c].online) online[n++] = c;
        }
        if (n <= 0) { online[0] = 0; n = 1; }
        uint64_t aff = t->cpu_affinity ? t->cpu_affinity : ~0ULL;
        target_cpu = -1;
        for (int k = 0; k < n; k++) {
            int c = online[(t->pid + k) % n];
            if (aff & (1ULL << c)) { target_cpu = c; break; }
        }
        if (target_cpu < 0) target_cpu = online[t->pid % n];
    }
    t->cpu_id = target_cpu;  /* FIXED (v4.3.4): SMP-001 — track assigned CPU */

    /*
     * FIXED (v4.14.0): AUDIT-P1-7 — only a fully formed task (fn != NULL) is
     * linked into the run queue here.  A fork/clone child is created with
     * fn == NULL and its kernel frame still holds the placeholder return
     * values (user RIP 0x400000, user RSP 0) until sys_fork() fills them
     * from the parent's trapframe *after* create_task() returns.  Such a
     * child must not be visible to any scheduler until its caller calls
     * sched_start_task().
     *
     * FIXED (1.0): FORK-FRAME-RACE introduced "enqueue now, dequeue below";
     * that left a steal window between the two rq->lock critical sections
     * in which the child sat in the ready tree (TASK_READY, on_cpu == 0)
     * with the placeholder frame and a work-stealing CPU could pick it up.
     * The dequeue is gone: for fn == NULL the enqueue block is never
     * executed at all, the task has been TASK_BLOCKED since creation and
     * remains off every queue.  sched_start_task() is the single
     * publication point (it links the task and sets TASK_READY under the
     * same rq->lock), so the window is exactly zero and create_task(NULL)'s
     * documented contract is now what the code actually does.
     */
    if (fn) {
        /* Add to the target CPU's run queue.
         * CRITICAL: Acquire rq->lock with IRQ disabled to prevent races
         * with the timer interrupt handler which also modifies the queue. */
        struct run_queue *rq = &per_cpu_rq[target_cpu];
        uint64_t create_irq_flags = irq_save();
        spin_lock(&rq->lock);
        /* FIXED (1.0): SCHED-VRUNTIME-INHERIT — join the destination queue's
         * own vruntime scale instead of a possibly unrelated global floor
         * (see rq_inherit_vruntime() for the idle-sentinel rationale). */
        rq_inherit_vruntime(rq, t);
        if (rq->head == NULL) {
            t->next = t;
            rq->head = t;
        } else {
            t->next = rq->head->next;
            rq->head->next = t;
        }
        rq->count++;
        /* Also insert into red-black tree for O(log n) scheduling */
        rq_tree_insert(rq, t);   /* FIXED (v4.6.0): RPT-§6.1 — tracks tree membership */
        spin_unlock(&rq->lock);
        irq_restore(create_irq_flags);

        /*
         * FIXED (v4.7.4): the target CPU may be parked in `hlt` inside its
         * idle loop; without an IPI the task would wait for the next timer
         * tick.  The reschedule IPI wakes it out of hlt and it re-enters
         * schedule().  A fork child is not on any queue yet, so its caller
         * sends the IPI from sched_start_task() instead.
         */
        if (target_cpu != current_cpu_id()) {
            smp_send_ipi(target_cpu, IPI_RESCHED_VECTOR);
        }
    }

    add_child(current, t);

    /*
     * FIXED (1.0): PS-NAME — give kernel-created tasks a name.
     *
     * create_task() zero-fills ->name and only exec() fills it in, so every
     * task that never exec'd (kernel threads, most zombies) showed a blank
     * NAME column in /proc/ps.  A placeholder that says what the task is beats
     * an empty column.
     */
    if (t->name[0] == '\0' && fn) {
        strncpy(t->name, "kthread", sizeof(t->name) - 1);
    }

    /* FIXED (v4.3.7): BUG-1G — reduce debug output spam */
    log_printf(LOG_LEVEL_DEBUG, "Created task pid=%d on CPU %d\n", t->pid, target_cpu);
    return t;
}

/*
 * FIXED (1.0): FORK-FRAME-RACE — publish a fully initialized fork/clone
 * child.
 *
 * create_task(NULL) leaves the child TASK_BLOCKED and off every run queue so
 * that no CPU can run it while sys_fork() is still writing its trapframe.
 * This is the "commit" step: link it into its CPU's run queue and wake that
 * CPU.
 */
void sched_start_task(struct task_struct *t) {
    if (!t) return;
    int cpu = t->cpu_id;
    if (cpu < 0 || cpu >= MAX_CPUS) cpu = 0;
    struct run_queue *rq = &per_cpu_rq[cpu];

    uint64_t f = irq_save();
    spin_lock(&rq->lock);
    if (!t->in_ready_tree) {
        /* FIXED (v4.14.0): AUDIT-P1-7 — this is the first enqueue for a
         * create_task(NULL) child (create_task skipped it entirely), so the
         * destination-queue vruntime inheritance that used to happen in
         * create_task()'s enqueue block has to run here, under rq->lock. */
        rq_inherit_vruntime(rq, t);
        if (rq->head == NULL) {
            t->next = t;
            rq->head = t;
        } else {
            t->next = rq->head->next;
            rq->head->next = t;
        }
        rq->count++;
        t->state = TASK_READY;
        rq_tree_insert(rq, t);
    }
    spin_unlock(&rq->lock);
    irq_restore(f);

    if (cpu != current_cpu_id()) smp_send_ipi(cpu, IPI_RESCHED_VECTOR);
}

/* ================================================================
 * Scheduler core — VRFair (CFS/EEVDF-inspired)
 *
 * Selects the task with the smallest vruntime among READY tasks.
 * When a task is preempted (time slice exhausted), its vruntime
 * is increased by its time_slice. Blocked tasks keep their low
 * vruntime so they get scheduled quickly when they wake up.
 *
 * Falls back to simple round-robin if vruntime tracking is not
 * practical (all tasks have same vruntime, e.g., at boot).
 * ================================================================ */

/*
 * Per-CPU "the next schedule() call comes from yield()" flag (v4.9.0).
 * See the comment at the top of schedule(): an explicit yield must still be
 * allowed to hand the CPU to the idle task, otherwise a yield-loop starves
 * the idle loop that polls serial/NIC/USB input.
 */
static volatile int sched_yield_pending[MAX_CPUS];

/*
 * P0-2 (1.0): poll-liveness budget for the "keep current running" shortcut
 * (see the M3 block in schedule()).
 *
 * The shortcut exists so that a task which calls schedule() without
 * blocking does not pay a pointless double context switch (to idle and
 * straight back).  FIXED (1.0): it now applies on every CPU, not just the
 * single-core configuration — see the P0-1 note in schedule().
 *
 * The budget is what keeps the idle task — this kernel's device poller
 * (console RX, net_poll, USB HID and the compositor are all driven from the
 * idle loop) — alive.  A kernel task that keeps the CPU busy (the in-guest
 * echo server's net_poll() loop is the reproducer) used to keep the
 * shortcut forever, so the idle task never ran again and terminal input
 * stopped dead: S10 failed on `-smp 1` and passed on `-smp 2` only because
 * the second CPU's idle task did the polling.
 *
 * The budget bounds how many shortcuts a CPU may take back-to-back.  When
 * it is exhausted the CPU hands itself to the idle task for one round,
 * which (after the idle loop reorder in main.c) services every poller and
 * then re-picks the busy task.  The counter is reset by that round
 * (sched_note_poll_run()), so the cost is one switch pair per
 * SCHED_SHORTCUT_BUDGET schedule() calls — negligible for a syscall loop
 * (tens of microseconds) while input/network polling keeps running.
 *
 * FIXED (v4.10.1): this budget is now the ONLY bound on the shortcut — the
 * v4.10.0 "no other runnable task on this CPU" gate was removed because it
 * is always false on a single CPU (the echo kthread is permanently READY)
 * and turned every syscall back into a full 10 ms tick; see the note at the
 * shortcut itself.
 */
#define SCHED_SHORTCUT_BUDGET 64
static int sched_shortcut_run[MAX_CPUS];

/*
 * FIXED (1.0): per-CPU re-key counter for the shortcut path.  It used to be a
 * function-static shared by every CPU, so on SMP the "every 16th call" rate
 * became "every 16th call system-wide", and the non-atomic ++ could miss
 * updates.  Per-CPU keeps the rate exactly what the single-core measurements
 * calibrated.
 */
static unsigned sched_rekey_tick[MAX_CPUS];

/* Called by the idle loop once it has serviced the device pollers. */
void sched_note_poll_run(int cpu) {
    if (cpu >= 0 && cpu < MAX_CPUS) sched_shortcut_run[cpu] = 0;
}

void schedule(void) {
    if (!current) return;

    /* FIXED (v4.14.0): audit P2-23 — run task_free() for final references
     * dropped by the timer IRQ (see sched_task_put_irq).  schedule() is
     * task context; the drain itself checks that interrupts are enabled. */
    sched_task_put_drain();

    /* FIXED (v4.5.0): P2-INIT-REAP — reap init's orphan zombies on every
     * scheduling round so reparented children cannot leak.  Must run
     * before rq->lock is taken (no lock nesting with child_lock). */
    reap_init_zombies();

    int cpu_id = current_cpu_id();
    if (cpu_id < 0 || cpu_id >= MAX_CPUS) cpu_id = 0;
    struct run_queue *rq = &per_cpu_rq[cpu_id];

    /*
     * FIXED (v4.9.0): was this schedule() entered from yield()?
     *
     * The single-core "keep current running instead of handing the CPU to
     * idle" shortcut below must NOT apply to an explicit yield: yield() is
     * how a kernel task says "let someone else run", and on a single core
     * with nothing else runnable the only possible "someone else" is the
     * idle task.  Without this distinction yield() became a no-op, and any
     * yield-loop deadlocked everything behind it because the idle loop is
     * what polls the serial port (console_poll_serial()), the NIC
     * (net_poll()), USB HID and the compositor.  Observed: the login prompt
     * appeared on serial and then never accepted a single keystroke
     * (scripts/interactive_shell_test.py could not type "guest"), which in
     * turn broke scripts/verify_m1_m5.sh and verify_m6_fat32.sh.
     */
    int voluntary_yield = sched_yield_pending[cpu_id];
    sched_yield_pending[cpu_id] = 0;

    /* FIXED (v4.6.0): RPT-§4.7 — release the running reference of a task
     * that exited on this CPU earlier.  Runs before rq->lock is taken
     * because task_put() may reach task_free(), which takes VFS/heap
     * locks.  Skipped for the exiting task itself (== current), which is
     * still executing on its own kernel stack. */
    sched_process_exit_pending(cpu_id);

    /*
     * Acquire the run queue lock to protect against concurrent
     * modifications from work stealing (smp_schedule) or other
     * CPUs accessing this queue. The lock is released before
     * context_switch to avoid holding it across stack switches.
     *
     * CRITICAL: Disable interrupts before acquiring the lock.
     * pit_irq_c_handler() also acquires rq->lock from timer interrupt
     * context. If we hold the lock and a timer interrupt fires on the
     * same CPU, the interrupt handler will spin forever waiting for
     * the lock we already hold — a self-deadlock.
     */
    uint64_t irq_flags = irq_save();
    spin_lock(&rq->lock);

    struct task_struct *local_idle = idle_tasks[cpu_id];
    int tried_steal = 0;

retry_pick:
    /*
     * FIXED (v4.7.5): pull-based load balancing.
     *
     * If this CPU has nothing else to run and is about to settle on its idle
     * task, try to take one READY task from a busier CPU first.  The local
     * rq lock must be dropped for that (smp_schedule() locks the donor queue
     * in CPU-id order), and since this is the CPU going idle — not an IRQ
     * context — the acquisition follows the normal lock discipline.
     *
     * `tried_steal` bounds this to one attempt per schedule() round: if a
     * concurrent wakeup already filled the queue, retry_pick sees it and
     * proceeds without stealing again.
     */
    {
        int going_idle = (current == local_idle) ||
                         (current->state != TASK_RUNNING &&
                          current->state != TASK_READY);
        if (!tried_steal && smp_balance_enabled && going_idle &&
            !rq_has_runnable_other(rq, current)) {
            tried_steal = 1;
            spin_unlock(&rq->lock);
            irq_restore(irq_flags);
            smp_schedule(cpu_id);
            irq_flags = irq_save();
            spin_lock(&rq->lock);
            goto retry_pick;
        }
    }

    /*
     * FIXED (v4.5.0): P0-STALE-KEY / FIXED (v4.6.0): RPT-§6.1
     *
     * The halt path must only be taken when there is genuinely nothing
     * runnable: rq->count counts *linked-list* members, which includes
     * BLOCKED tasks, so the old `if (rq->count > 0) break;` spun instead
     * of sleeping (and recursed into schedule() until the stack died).
     * Here the CPU really sleeps (sti; hlt) and re-checks the RB tree.
     */
    if (rq->head == NULL && !rq_has_runnable(rq)) {
        spin_unlock(&rq->lock);
        irq_restore(irq_flags);
        log_printf(LOG_LEVEL_ERR, "schedule: CPU %d has no tasks, halting\n", cpu_id);
        for (;;) {
            asm volatile ("sti; hlt");
            uint64_t hf = irq_save();
            spin_lock(&rq->lock);
            int have = rq_has_runnable(rq);
            spin_unlock(&rq->lock);
            irq_restore(hf);
            if (have) break;
        }
        irq_flags = irq_save();
        spin_lock(&rq->lock);
        goto retry_pick;   /* iterative re-entry: no unbounded recursion */
    }

    /*
     * FIXED (v4.4.4): P2-13 — RB tree scheduler: use O(log n) min-node lookup.
     * FIXED (v4.6.0): RPT-§6.1 — purge non-runnable residues first.  A
     * node whose task is neither READY nor RUNNING can only be the
     * leftover of a blocking transition that was still in flight when
     * this CPU scheduled again (e.g. a legacy caller that set
     * TASK_BLOCKED before calling schedule()).  Leaving it in the tree
     * would let rb_find_min() return a task that must not run.
     */
    struct task_struct *next = NULL;
    struct rb_node *min_node;
    while ((min_node = rb_find_min(&rq->ready_tree)) != NULL) {
        struct task_struct *candidate = (struct task_struct *)((uintptr_t)min_node - offsetof(struct task_struct, rb_node));
        if (candidate->state != TASK_READY && candidate->state != TASK_RUNNING) {
            rq_tree_erase(rq, candidate);
            continue;
        }
        if (candidate != current) next = candidate;
        break;
    }

    /* If no runnable task found (or only current), fall back to idle or round-robin */
    if (!next) {
        /*
         * Keep the current task running instead of handing the CPU to the
         * idle task when it is itself the tree's minimum.
         *
         * 诊断（临时日志）显示：这里 cur=4 st=READY idle_st=READY cnt=3，
         * 而 rb_find_min() 返回的 key 正是 current 自己的 vruntime ——
         * 树里最小的就是它，于是 next 保持 NULL，旧代码把 CPU 交给 idle，
         * idle 在 sti;hlt 上等下一个 tick 才切回来。结果**每次系统调用
         * 固定损耗 10 ms**（TSC 实测 getpid 32,045,016 cycles ≈ 10 ms，
         * pipe+close×2 ≈ 96,165,914 cycles ≈ 30 ms）。
         *
         * 三件事缺一不可：
         *   1. 判据接受 TASK_READY —— check_resched() 在调用 schedule()
         *      之前就把任务从 RUNNING 改成了 READY；只认 RUNNING 的话
         *      这个分支永远不成立（第一版修复"无效"正是这个原因）。
         *   2. 记账 —— 给 current 累加它消费的 tick，否则它永远是最小
         *      vruntime，其它任务（bootstrap_task）饿死。
         *   3. 重键回树 —— 任务必须留在公平队列里；"摘出树"的写法会让
         *      它再也回不来（SMP 上表现为 rq_has_runnable() 恒假）。
         *
         * FIXED (1.0): 多核推广（P0-1）。
         *
         * v4.9.3 把这段限制在 `idle_tasks[1] == NULL`（即只有单核），
         * 理由是"记账/重键与跨核偷任务的交互未验证，4 核会 panic"。
         * 代价是所有 ≥2 核机器上每次系统调用固定多等一个时钟节拍：
         * -smp 2 实测 getpid 32,024,056 cycles（10.0 ms），pipe×300 慢 91 倍。
         * 真实机器都是多核，所以这是唯一的功能性硬伤。
         *
         * 现在取消该门限。跨核交互逐项核对如下（全部在 rq->lock 内）：
         *   - 记账/erase/insert 都在本地 rq->lock 里，偷任务的
         *     rq_take_ready() 必须同时持有源/目的两把锁，所以不可能
         *     在本临界区内把 current 摘走；
         *   - current 的 on_cpu 非 0 且 state 为 RUNNING/READY，偷取
         *     条件（state==READY && on_cpu==0）永不成立，不会把正在本核
         *     执行的栈迁到别的核上；
         *   - rekey 计数改为每 CPU 独立（原来是跨核共享的 static，
         *     自增非原子，会把重键频次算乱）；
         *   - 预算用尽后交还 idle 一轮，并在交还时复位预算 —— 复位放在
         *     这里而不是只放在 BSP 的 poller 里，因为 AP 的空闲循环不跑
         *     设备轮询；否则 AP 上预算耗尽后每次都会立刻回到 idle，即使
         *     有可运行任务，形成永久空转。
         */
        {
            if (!voluntary_yield &&
                current != local_idle &&
                /*
                 * FIXED (v4.10.1): do NOT require "no other runnable task
                 * here".
                 *
                 * v4.10.0 added that condition to chase an occasional failed
                 * loopback handshake, but it is always false on a single-CPU
                 * boot: echo_server_task is a net_poll()+schedule() loop and
                 * sits READY on the same run queue, so the shortcut never ran
                 * and every syscall paid a full 10 ms tick.  The v4.10.0
                 * acceptance report measured the regression on the released
                 * tag (-smp 1 getpid: 190 -> 31,596,845 cycles, `mstress pipe
                 * 300`: 0.10 s -> 8.22 s) and identified this exact line.
                 *
                 * The correct precondition is simply "current is the tree
                 * minimum" (next == NULL), which is what this branch already
                 * means: a woken task whose vruntime is lower becomes the
                 * minimum and is switched to below, and a task that is behind
                 * on vruntime keeps running by design.  Fairness against a
                 * busy neighbour is provided by SCHED_SHORTCUT_BUDGET, which
                 * hands the CPU to the idle/poller task at least once every
                 * 64 shortcuts; the idle loop then services every device
                 * poller (main.c) and hands the CPU back.
                 *
                 * Measured after the fix (scripts/verify_p01_latency.py,
                 * KVM, 1000 getpid calls per run): 193 / 191 / 192 / 192
                 * cycles/op on -smp 1/2/4/8, and `mstress pipe 300`
                 * 0.053-0.100 s — i.e. single-core is back in the same order
                 * of magnitude as multi-core, and both are back at the
                 * v4.9.3 single-core baseline.
                 */
                (current->state == TASK_RUNNING ||
                 current->state == TASK_READY)) {
                /*
                 * P0-2 (1.0): the shortcut may not be taken forever.  Once
                 * the per-CPU budget is exhausted this CPU is handed to the
                 * idle task for one round so the device pollers run.
                 */
                if (sched_shortcut_run[cpu_id] < SCHED_SHORTCUT_BUDGET) {
                    sched_shortcut_run[cpu_id]++;
                } else if (local_idle && local_idle != current) {
                    sched_shortcut_run[cpu_id] = 0;
                    next = local_idle;
                    goto switch_to_next;
                }
                uint64_t full = (uint64_t)(BASE_SLICE *
                                           (256 - current->priority) / 256);
                if (full < 1) full = 1;
                int64_t consumed = (int64_t)full - (int64_t)current->time_slice;
                if (consumed <= 0) consumed = 1;
                uint64_t weight = (uint64_t)(current->priority + 1);
                uint64_t inc = ((uint64_t)consumed * 128u + weight - 1) / weight;
                if (inc == 0) inc = 1;
                current->vruntime += inc;
                current->time_slice = (int)full;
                /*
                 * 重键降频：每 16 次才做一次 erase+insert。
                 *
                 * 每次都重键意味着"一次系统调用 = 一次红黑树删除+插入"，
                 * M3 的 10 万次 socketpair（约 30 万次 syscall）就是 30 万次
                 * 树操作 —— 实测跑到 10 万规模时崩掉，而 stress=10000 时
                 * 300 项全过。vruntime 仍然每次都记账，树里的 key 最多滞后
                 * 15 次；任务被抢占切换时那段路径还会再重键一次。
                 *
                 * FIXED (1.0): 每 CPU 独立计数。原来的 static 是跨核共享的，
                 * 四个核一起自增既非原子也把"每 16 次"算成"全局每 16 次"，
                 * 单核上的降频实测数据在多核下不成立。
                 */
                if ((++sched_rekey_tick[cpu_id] & 15u) == 0u) {
                    rq_tree_erase(rq, current);
                    rq_tree_insert(rq, current);
                }
                current->state = TASK_RUNNING;
                spin_unlock(&rq->lock);
                irq_restore(irq_flags);
                return;
            }
        }
        if (local_idle && local_idle != current && local_idle->state == TASK_READY) {
            next = local_idle;
        } else if (current->state == TASK_RUNNING || current == local_idle) {
            /*
             * Only one runnable task — keep it running.
             *
             * FIXED (v4.7.5): `current == local_idle` is now an explicit
             * condition.  The idle task is the fallback context: it cannot
             * "block" and must never reach the halt path below.  A stale
             * per-task need_resched made preempt_enable() mark the BSP idle
             * TASK_READY and call schedule(); with no other runnable task
             * this branch used to fall through to the halt loop, so the BSP
             * stopped scheduling right after the first user task was created
             * ("schedule: CPU 0 no runnable tasks, halting" forever).
             *
             * FIXED (v4.5.0): P0-STALE-KEY — vruntime accumulated via
             * yield() was never written back to the tree when the task
             * kept winning the pick, so the tree key stayed stale and
             * equal-key tasks starved forever (selftest waitpid child
             * never ran; observed in QEMU).  Re-key current here. */
            rq_tree_erase(rq, current);
            rq_tree_insert(rq, current);
            current->state = TASK_RUNNING;
            spin_unlock(&rq->lock);
            irq_restore(irq_flags);
            return;
        } else {
            spin_unlock(&rq->lock);
            irq_restore(irq_flags);
            log_printf(LOG_LEVEL_ERR, "schedule: CPU %d no runnable tasks, halting\n", cpu_id);
            for (;;) {
                asm volatile ("sti; hlt");
                uint64_t hf = irq_save();
                spin_lock(&rq->lock);
                int have = rq_has_runnable(rq);
                spin_unlock(&rq->lock);
                irq_restore(hf);
                if (have) break;
            }
            irq_flags = irq_save();
            spin_lock(&rq->lock);
            goto retry_pick;   /* iterative re-entry: no unbounded recursion */
        }
    }

    if (next == current) {
        /* FIXED (v4.5.0): P0-STALE-KEY — same re-key as the fallback
         * path above (covers the direct candidate==current case). */
        rq_tree_erase(rq, current);
        rq_tree_insert(rq, current);
        current->state = TASK_RUNNING;
        spin_unlock(&rq->lock);
        irq_restore(irq_flags);
        return;
    }

switch_to_next:
    ;
    struct task_struct *prev = current;

    /*
     * VRFair vruntime update:
     * - If the task was preempted (still TASK_RUNNING), add its time_slice
     *   to vruntime to account for the CPU time it consumed.
     * - If the task blocked (TASK_BLOCKED), don't penalize it — keep
     *   vruntime low so it gets scheduled quickly when it wakes up.
     * - Zombie tasks don't get vruntime updates.
     *
     * FIXED (v4.1.2): vruntime is now weight-normalized (NM3).
     *   Higher-priority tasks get LESS vruntime per tick consumed,
     *   lower-priority tasks get MORE, ensuring true CFS fairness.
     *   Formula: vruntime += consumed * NICE_0_WEIGHT / task_weight
     *   where task_weight = priority + 1 (1..256).
     */
    int prev_state = prev->state;
    if (prev_state == TASK_RUNNING) {
        prev->state = TASK_READY;
        /* FIXED (v4.5.0): P0-IDLE-STARVE — idle's vruntime is UINT64_MAX;
         * adding a time-slice penalty would wrap it back to a tiny value
         * and make idle win every subsequent pick.  Never age idle. */
        if (prev != idle_tasks[cpu_id]) {
            /* Task was preempted or yielded: add actual consumed ticks to vruntime */
            uint64_t full_slice = (uint64_t)(BASE_SLICE * (256 - prev->priority) / 256);
            if (full_slice < 1) full_slice = 1;
            int64_t consumed = (int64_t)full_slice - (int64_t)prev->time_slice;
            if (consumed <= 0) consumed = 1;  /* at least 1 tick */
            /* Weight normalization: high priority = smaller vruntime increment.
             * FIXED (v4.5.0): P0-VRUNTIME-ZERO — round up (same fix as
             * yield()); the old formula could produce 0 increments and
             * permanent vruntime ties. */
            uint64_t weight = (uint64_t)(prev->priority + 1);
            uint64_t nice0_weight = 128;
            uint64_t inc = ((uint64_t)consumed * nice0_weight + weight - 1) / weight;
            if (inc == 0) inc = 1;
            prev->vruntime += inc;
            perf_inc(PERF_VRUNTIME_UPDATES);
        }

        /* FIXED (v4.2.8): BUG-VRUNTIME-REINSERT
         * After updating vruntime, re-key the task in the RB tree so the
         * tree stays correctly ordered.  Without this, the RB tree key is
         * stale and vruntime-based scheduling degenerates to the order
         * tasks were created.
         * FIXED (v4.6.0): RPT-§6.1 — use the tracked insert/erase helpers
         * (idempotent, keeps in_ready_tree coherent). */
        rq_tree_erase(rq, prev);
        rq_tree_insert(rq, prev);
        /* FIXED (v4.6.0): RPT-§6.1 — a preempted task gets a fresh time
         * slice.  The old code refilled time_slice inside schedule_tick()
         * the moment it hit 0, so by the time schedule() ran the charge
         * "full_slice - time_slice" was always 0/1 tick: every task was
         * charged the same minimal cost no matter how long it had run,
         * which made vruntime (and thus CFS fairness) meaningless.  The
         * slice is now refilled exactly when the task is switched in. */
    } else if (prev_state == TASK_READY && prev != idle_tasks[cpu_id]) {
        /* FIXED (v4.5.0): P0-STALE-KEY-READY — yield() already added
         * vruntime and set TASK_READY; the RUNNING branch above (the
         * only re-key site) is skipped for READY tasks, so the tree key
         * stayed stale forever.  With equal keys the pointer tiebreak
         * favors the lower-address (older) node, starving new tasks
         * (selftest waitpid child never ran; observed in QEMU).  Re-key
         * READY tasks here too. */
        rq_tree_erase(rq, prev);
        rq_tree_insert(rq, prev);
    }
    /* FIXED (v4.4.4): P2-13 — remove blocked tasks from the RB tree so
     * the tree only contains runnable tasks.  This makes rb_find_min()
     * return the correct next task in O(log n).  Blocked tasks keep
     * their vruntime and are re-inserted when they wake up.
     * FIXED (v4.6.0): RPT-§6.1 — the erase is a no-op for tasks that
     * task_block_current() already unlinked (in_ready_tree == 0). */
    if (prev_state == TASK_BLOCKED) {
        /* FIXED (v4.7.5): re-check under the lock.  With per-CPU queues a
         * wakeup from another CPU (or an IPI-driven wake) can land after
         * task_block_current() returned but before this point; erasing the
         * task then would silently drop that wakeup — the task would be
         * TASK_READY yet absent from every ready tree until something woke
         * it again.  task_wakeup() only mutates state/tree under rq->lock,
         * which we hold here, so this check is race-free. */
        if (prev->state == TASK_BLOCKED) rq_tree_erase(rq, prev);
    }
    /* ZOMBIE tasks are removed from the tree in do_exit_current(). */


    /* Update min_vruntime: track the minimum vruntime across all ready tasks.
     * The scheduled task (next) has the minimum vruntime among ready tasks
     * (we selected it that way). But don't let min_vruntime decrease — use
     * max() to ensure monotonic progression.
     *
     * NOTE: min_vruntime is updated atomically via CAS loop for SMP safety.
     * The read at line 345 (new task vruntime init) is a single 64-bit load
     * and is naturally atomic on x86_64 where 64-bit aligned reads are atomic. */
    /*
     * FIXED (v4.7.3): min_vruntime must track the tree's real minimum.
     *
     * The v4.4.5 version only ever moved it UP: whenever the picked task's
     * vruntime was <= min_vruntime it did min_vruntime + 1.  Since the picked
     * task is normally the minimum, every single schedule bumped the global
     * floor by one.  With ~300 schedules/s the floor ran away from the real
     * keys (audit S-01 measured min_vruntime 18420 vs a tree minimum of
     * 9467), and every new task is initialised to that floor — so a freshly
     * exec'd program sat ~9000 vruntime units behind and waited 25-60 s for
     * the running task to catch up one tick at a time.
     *
     * next is the rb-tree minimum, i.e. the true minimum of the ready set,
     * so the floor is set to it in BOTH directions (the +1 on equality was
     * the compounding term and is gone: a new task placed exactly at the
     * current minimum is standard fairness, it simply ties with the current
     * task and is picked first because it is inserted at the left edge).
     * idle is skipped: its UINT64_MAX vruntime would poison the floor.
     */
    if (next != idle_tasks[cpu_id]) {
        for (;;) {
            uint64_t old = min_vruntime;
            uint64_t new_val = next->vruntime;
            if (new_val == old) break;                    /* already exact */
            if (__sync_bool_compare_and_swap(&min_vruntime, old, new_val))
                break;
        }
    }

    next->state = TASK_RUNNING;
    /* FIXED (v4.7.5): claim the incoming task for this CPU *before* the
     * run-queue lock is dropped.  A cross-CPU stealer must never relocate a
     * task whose context is about to be resumed here (see on_cpu in sched.h). */
    next->on_cpu = cpu_id + 1;
    /* FIXED (v4.6.0): RPT-§6.1 — refill the incoming task's time slice
     * here (not in schedule_tick()), so schedule() can charge the task
     * for the ticks it actually consumed before being switched out. */
    {
        int slice = BASE_SLICE * (256 - next->priority) / 256;
        next->time_slice = (slice < 1) ? 1 : slice;
    }
    task_get(next);              /* REFCOUNT (v4.2.6): hold ref while running */

    /* FIXED (v4.6.0): RPT-§5.5 — do NOT reassign `current` before dropping
     * rq->lock.  MCS lock ownership is tracked by the current-task pointer:
     * spin_lock() pushes a frame owned by `prev`, so switching `current` to
     * `next` mid-critical-section made spin_unlock() look up a frame for the
     * wrong owner and raise the stage-7 "unbalanced unlock" panic right after
     * boot.  All state below is updated through the `next` local; `current`
     * is committed with interrupts still disabled, immediately after the
     * unlock. */

    /* Update per-CPU kernel stack/TSS slots for the incoming task.  NOTE:
     * cpu_data[cpu].current_task is deliberately NOT updated here — the MCS
     * lock owner identity is this_cpu()->current_task, so changing it while
     * still holding rq->lock would make spin_unlock() see a different owner
     * ("unbalanced unlock" stage-7 panic).  It is published after the
     * unlock, together with the global `current`. */
    if (cpu_id >= 0 && cpu_id < MAX_CPUS) {
        /* FIXED (v4.5.0): P0-2 — Keep the per-CPU kernel_stack slot
         * (GS:200) in sync with the task we are switching to.  syscall.S
         * loads it on syscall entry; it was never initialized anywhere,
         * so the first user syscall pushed its trapframe at RSP=0 and
         * the kernel crashed on the first GS-relative store.
         * stack_phys is the kernel stack page (create_task); user stacks
         * are tracked separately in user_stack_phys/stack_phys2. */
        if (next->stack_phys) {
            uint64_t kstk = (uint64_t)(uintptr_t)next->stack_phys +
                            KERNEL_STACK_SIZE;
            cpu_data[cpu_id].kernel_stack = kstk;

            /* FIXED (v4.5.1): P0-RSP0-PER-TASK — TSS.RSP0 must be the
             * RUNNING task's own kernel stack, not the shared int_stack.
             * A task suspended by a ring-3 interrupt keeps its saved
             * context on the interrupt stack; when another task then
             * takes a ring-3 interrupt, the CPU pushes the new frame at
             * the same shared top and silently overwrites the suspended
             * task's frame.  The resumed task then iretq's with garbage
             * (observed: fork + stack-COW fault → #GP error 0x1c68 in
             * the page-fault handler's iretq).  With RSP0 per-task, a
             * suspended task lives on its own stack where nothing else
             * can touch it. */
            /*
             * FIXED (v4.7.4): RSP0 must be programmed in the TSS that this
             * CPU actually loaded with `ltr`.  The BSP still uses the
             * boot-time TSS body (tss.S); each AP loads its own GDT/TSS
             * from cpu_data[cpu] in ap_entry().  Writing the global `tss`
             * from an AP did nothing, so a ring-3 interrupt taken on an AP
             * would have pushed its frame at a stale RSP0.
             */
            if (cpu_id == 0) {
                extern uint8_t tss[];
                *(uint64_t *)(tss + 0x04) = kstk;
            } else {
                *(uint64_t *)(cpu_data[cpu_id].tss + 0x04) = kstk;
            }
        }
    }

    /*
     * Release the run queue lock before context switch.
     * The lock must not be held across context_switch because
     * the new task won't know to release it, causing a deadlock.
     */
    spin_unlock(&rq->lock);

    /*
     * FIXED (v4.3.2): BSS-001 — Stack canary check before context switch.
     * If the canary is corrupted, log a warning and restore it. The stack
     * overflow may have corrupted other data, but the canary gives us an
     * early warning signal.
     */
    {
        extern uint64_t __stack_bottom;
        volatile uint64_t *canary = (volatile uint64_t *)&__stack_bottom;
        if (*canary != 0xDEAD0000BEEFCAFEULL) {
            log_printf(LOG_LEVEL_ERR, "sched: stack overflow in schedule()! canary=%p\n",
                       (void*)*canary);
            *canary = 0xDEAD0000BEEFCAFEULL;
        }
    }

    /* Save the outgoing task's FPU state while it is still `current` on this
     * CPU (this used to run after interrupts were re-enabled). */
    fpu_save(prev);

    /* Load the incoming task's address space while interrupts are still
     * disabled, so no interrupt can observe `current`/CR3 disagreeing. */
    uint64_t new_cr3 = next->cr3;
    asm volatile ("mov %0, %%cr3" :: "r"(new_cr3) : "memory");

    /* Performance counter: context switch */
    perf_inc(PERF_CTX_SWITCHES);
    /* Per-process perf counters.
     * FIXED (v4.11.0): P1-15 — cpu_ticks is now advanced per timer tick in
     * schedule_tick() (real CPU time); counting context switches here made
     * getrusage()/times()/RLIMIT_CPU measure syscall/blocking frequency
     * instead of consumed CPU.  cswitch_count remains the switch counter. */
    next->cswitch_count++;

    /*
     * FIXED (v4.11.0): P2-11 — publish the incoming task as LATE as possible
     * and keep interrupts disabled across the CR3 reload / counter / FPU
     * update above.  The old order re-enabled interrupts first, so a timer
     * tick landing in that window ran with current == next while the CPU was
     * still executing the outgoing task: schedule_tick() charged next for
     * ticks it had not run and could set its need_resched, producing a
     * spurious extra switch on resumption.  Only the context_switch call
     * itself remains between irq_restore and the actual stack switch.
     */
    /* FIXED (v4.13.0): AUDIT-P1-8 — paged in Linux's finish_task_switch
     * pattern (and fixes AUDIT-P2-7 at the same time).
     *
     * The old code published `current = next` and `cpu_data[].current_task
     * = next` BEFORE context_switch(), then re-enabled interrupts, and only
     * then let context_switch() save prev->rsp.  In that window:
     *   - prev (already READY and linked in the ready tree) was the only
     *     task whose on_cpu still marked it as running, and the role of
     *     `current` was the ONLY thing keeping a stealer away from it
     *     (avoid = cpu_data[src].current_task).  Publishing next removed
     *     that shield before prev's RSP was actually saved, so a stealer
     *     that observed prev could resume its stale RSP on another CPU;
     *   - an IRQ landing in the window ran with current == next on prev's
     *     stack.
     * Additionally, the post-switch `prev->on_cpu = 0` cleared the *resumed*
     * task's own flag (prev == this task after resuming), so a running
     * task always had on_cpu == 0 and the declared invariant never held.
     *
     * Now: the (prev, next) pair is parked in per-CPU scratch, interrupts
     * stay DISABLED across the entire switch, `current` keeps pointing at
     * prev until the switch completes, and the first thing the incoming
     * task executes (resume path or task_first_run trampoline for a newly
     * created task) is sched_finish_switch(), which publishes `current =
     * next` on the new stack and clears the outgoing task's on_cpu / drops
     * its reference.  A stealer can then only take prev after its RSP is
     * saved, and only after it is really off the CPU. */
    int cid = (cpu_id >= 0 && cpu_id < MAX_CPUS) ? cpu_id : 0;
    sched_switch_prev[cid] = prev;
    sched_switch_next[cid] = next;
    context_switch(&prev->rsp, next->rsp);

    /* --- running on the incoming task's kernel stack now --- */
    {
        struct task_struct *old = sched_finish_switch();
        fpu_restore(current);
        irq_restore(irq_flags);
        if (old) task_put(old);
    }
}

/*
 * FIXED (v4.13.0): AUDIT-P1-8 — runs on the incoming task's stack as the
 * very first action after context_switch().  Called from schedule()'s
 * resume path and, for a task that has never run, from task_first_run
 * (arch/x86_64/context.S).  Interrupts are still disabled here.
 * Returns the outgoing task whose reference the caller must drop once
 * interrupts are enabled.
 */
struct task_struct *sched_finish_switch(void) {
    int c = current_cpu_id();
    if (c < 0 || c >= MAX_CPUS) c = 0;
    struct task_struct *me  = sched_switch_next[c];
    struct task_struct *old = sched_switch_prev[c];
    if (me) sched_set_current(me);
    if (old && old != me) old->on_cpu = 0;   /* now truly off this CPU */
    return old;
}

/* Separate from sched_finish_switch() so the call happens with interrupts
 * enabled (task_put may run task_free, which takes VFS/heap locks). */
void sched_release_prev(struct task_struct *old) {
    if (old) task_put(old);
}

void yield(void) {
    if (current) {
        /*
         * FIXED (v4.11.0): P2-12 — do NOT mark the task TASK_READY here.
         *
         * This used to update vruntime and write current->state = TASK_READY
         * outside rq->lock and then call schedule().  On SMP a work stealer on
         * another CPU could see a READY task with on_cpu == 0 and in the ready
         * tree in that window and migrate it while its kernel stack was still
         * executing here — exactly the cross-CPU resume this scheduler's
         * on_cpu protocol exists to prevent.  schedule() now performs the
         * RUNNING->READY transition and the vruntime charge inside its
         * rq->lock critical section (the RUNNING branch, which also re-keys
         * the tree), so yield() only has to record "this is voluntary".
         *
         * FIXED (v4.9.0): tell schedule() that this is a voluntary yield,
         * so the "keep current running" optimisation does not apply.
         * Without it yield() could not reach the idle task, and everything
         * the idle loop services (serial input, net_poll, USB HID,
         * compositor) stopped as soon as a kernel task yielded in a loop --
         * the login prompt accepted no keystrokes at all.
         */
        int cpu = current_cpu_id();
        if (cpu < 0 || cpu >= MAX_CPUS) cpu = 0;
        sched_yield_pending[cpu] = 1;
    }
    schedule();
}

void check_resched(void) {
    /* FIXED (v4.14.0): audit P2-23 — syscall-return path: also a safe
     * task-context point to finish deferred IRQ frees even when no
     * reschedule is pending (see sched_task_put_irq). */
    sched_task_put_drain();
    if (!current) return;
    /* FIXED (v4.7.5): consume THIS CPU's request, not a global flag. */
    int pending = sched_take_resched();
    int per_task = current->need_resched;
    if (!pending && !per_task) return;

    current->need_resched = 0;
    /*
     * FIXED (v4.6.0): RPT-§6.1 — only a task that is actually RUNNING may be
     * preempted here.
     * FIXED (v4.11.0): P2-12 — leave the state as TASK_RUNNING and let
     * schedule() perform the RUNNING->READY transition (and the vruntime
     * charge + re-key) under rq->lock.  Writing TASK_READY out here made the
     * task stealable by another CPU before it had actually left this one.
     */
    if (current->state == TASK_RUNNING) {
        schedule();
    }
}

/* ================================================================
 * Preemptive scheduling — tick handler
 * ================================================================ */

/*
 * schedule_tick: Called from the timer interrupt handler on each tick.
 * Implements preemptive scheduling by decrementing the current task's
 * time_slice. When the time slice is exhausted, the task is marked for
 * preemption via need_resched. The actual context switch happens at the
 * next safe point (iretq return or syscall return).
 */
/*
 * FIXED (v4.11.0): P1-15 — RLIMIT_CPU enforcement.
 *
 * setrlimit()/prlimit64() used to store the limits and nothing ever
 * consumed them, so RLIMIT_CPU was a fake implementation.  The timer tick is
 * the natural place to charge CPU time: it runs once per task per tick, and
 * the soft limit raises SIGXCPU while the hard limit raises the uncatchable
 * SIGKILL (POSIX semantics; the process may catch SIGXCPU and continue until
 * the hard limit).  cpu_ticks is now advanced per tick instead of per
 * context switch (see schedule()/schedule_tick()), so "CPU seconds" really
 * means consumed ticks / 100.
 */
#define SCHED_TICKS_PER_SEC 100u

/* signal.h does not enumerate SIGXCPU; POSIX value 24 (x86/asm-generic). */
#ifndef SIGXCPU
#define SIGXCPU 24
#endif

static void sched_check_cpu_limit(void) {
    if (!current) return;
    /*
     * FIXED (v4.11.0): boot-regression fix — the idle/boot task (pid 0) uses a
     * statically allocated struct task_struct that never goes through
     * create_task(), so its rlimit_*[] fields are 0 rather than RLIM_INFINITY.
     * Interpreting that as a hard RLIMIT_CPU of 0 seconds made every timer tick
     * "kill" pid 0 (which cannot die), spamming the console and wedging the
     * boot before the self-tests.  Kernel tasks have no user rlimits to
     * enforce at all; only user-visible tasks (pid != 0) are checked.
     */
    if (current->pid == 0) return;
    uint64_t cur = current->rlimit_cur[RLIMIT_CPU];
    uint64_t max = current->rlimit_max[RLIMIT_CPU];
    if (cur == 0xFFFFFFFFFFFFFFFFULL && max == 0xFFFFFFFFFFFFFFFFULL) return;
    /* Defensive: an uninitialised limit (0 from a zeroed task struct) is
     * "unlimited", not "zero seconds" — create_task() always sets the real
     * value, so this only catches a task that bypassed it. */
    if (cur == 0 && max == 0) return;

    uint64_t secs = current->cpu_ticks / SCHED_TICKS_PER_SEC;
    /*
     * FIXED (v4.11.0): AUDIT-P1-15-FU — the comparison used to be true on all
     * 100 ticks of the second in which the limit was reached, so a limited
     * process got up to 100 SIGXCPU (and 100 WARN lines) per second.  Fire
     * only on the tick that opens the second: exactly one delivery per limit
     * crossing, while a still-alive task is still re-killed once per second.
     */
    int second_boundary = (current->cpu_ticks % SCHED_TICKS_PER_SEC) == 0;
    if (cur != 0xFFFFFFFFFFFFFFFFULL && secs == cur && second_boundary) {
        extern int do_sys_kill(int pid, int sig);
        log_printf(LOG_LEVEL_WARN,
                   "rlimit: pid=%d CPU soft limit %llu s reached, sending SIGXCPU\n",
                   current->pid, (unsigned long long)cur);
        (void)do_sys_kill(current->pid, SIGXCPU);
    }
    if (max != 0xFFFFFFFFFFFFFFFFULL && secs >= max && second_boundary) {
        extern int do_sys_kill(int pid, int sig);
        log_printf(LOG_LEVEL_WARN,
                   "rlimit: pid=%d CPU hard limit %llu s reached, sending SIGKILL\n",
                   current->pid, (unsigned long long)max);
        (void)do_sys_kill(current->pid, SIGKILL);
    }
}

void schedule_tick(void) {
    if (!current) return;

    /*
     * FIXED (v4.7.5): every CPU now accounts the task IT is running.
     *
     * Up to v4.7.4 APs were parked, so schedule_tick() bailed out unless the
     * caller was the BSP (smp_ap_sched_enabled == 0).  APs own their run
     * queue and their `current` now, so the only remaining check is
     * ownership: a task linked to another CPU must never be charged here.
     */
    {
        int my_cpu = current_cpu_id();
        if (current->cpu_id != my_cpu) return;
    }

    /* Preemption is disabled — don't preempt */
    if (current->preempt_count > 0) return;

    if (current->state == TASK_RUNNING) {
        /* FIXED (v4.11.0): P1-15 — charge one real run tick (the old code
         * only counted context switches in schedule(), which made CPU time
         * meaningless and left RLIMIT_CPU unenforceable), then apply the
         * CPU-time resource limits. */
        current->cpu_ticks++;
        sched_check_cpu_limit();
        if (current->time_slice > 0) {
            current->time_slice--;
        }
        if (current->time_slice <= 0) {
            /* Time slice exhausted — mark for preemption.  The slice is
             * refilled on the next switch-in in schedule(), NOT here: see
             * the RPT-§6.1 fix there (refilling here made the vruntime
             * charge degenerate to a constant 1 tick per slice). */
            current->need_resched = 1;
            /* FIXED (v4.7.5): request the reschedule on THIS CPU only. */
            sched_mark_resched();
        }
    }
}

/* ================================================================
 * Preemption control
 * ================================================================ */

/*
 * preempt_disable: Increment the preemption counter.
 * While preempt_count > 0, schedule_tick() will not set need_resched
 * and the task cannot be preempted.
 */
void preempt_disable(void) {
    if (current) current->preempt_count++;
}

/* FIXED (v4.5.1): P1-CONSOLE-WAKE — re-READY a blocked task and put it
 * back into its CPU's RB tree so the scheduler can run it again.
 *
 * FIXED (v4.6.0): RPT-§6.1 — this is the ONLY legal wakeup entry point.
 * The old version checked t->state outside the run-queue lock, so two
 * concurrent wakeups (e.g. pipe writer + signal delivery on another CPU)
 * both saw TASK_BLOCKED and both called rb_insert() on the same node —
 * the RB tree has no "already linked" guard, so the tree was corrupted.
 * Now the state transition and the tree insertion happen in one rq->lock
 * critical section: exactly one caller wins, and in_ready_tree keeps the
 * insertion idempotent even if a legacy path re-READYs the task.
 *
 * Wakeups for a task owned by a different CPU send an IPI_RESCHED to that
 * CPU: if it is sleeping in hlt it must be kicked, and if it is running
 * another task it needs a reschedule to notice the newly runnable one. */
void task_wakeup(struct task_struct *t) {
    if (!t) return;

    /* FIXED (v4.7.5): honor CPU affinity on wake.
     *
     * A task parked on a CPU that its mask no longer allows is moved before
     * it rejoins a ready tree (smp_migrate_task() rebuilds the queue links
     * under both rq locks).  t->cpu_id still names the queue whose
     * circular list holds the blocked task, so that is where we start. */
    uint64_t aff = t->cpu_affinity ? t->cpu_affinity : ~0ULL;
    int cpu = t->cpu_id;
    if (cpu < 0 || cpu >= MAX_CPUS || cpu >= num_cpus ||
        !cpu_data[cpu].online) {
        cpu = 0;
    }
    int target = cpu;
    if (!(aff & (1ULL << cpu))) {
        for (int c = 0; c < num_cpus && c < MAX_CPUS; c++) {
            if ((aff & (1ULL << c)) && cpu_data[c].online) { target = c; break; }
        }
    }

    struct run_queue *rq = &per_cpu_rq[cpu];

    uint64_t flags = irq_save();
    spin_lock(&rq->lock);
    if (t->state != TASK_BLOCKED) {
        spin_unlock(&rq->lock);
        irq_restore(flags);
        return;   /* already runnable/running/zombie: idempotent no-op */
    }
    t->state = TASK_READY;

    if (target != cpu) {
        spin_unlock(&rq->lock);
        irq_restore(flags);
        if (smp_migrate_task(t, target) == 0) {
            if (target != current_cpu_id()) {
                smp_send_ipi(target, IPI_RESCHED_VECTOR);
            }
            return;
        }
        /* Migration refused (target went offline): fall back to this CPU. */
        rq = &per_cpu_rq[cpu];
        flags = irq_save();
        spin_lock(&rq->lock);
        if (t->state != TASK_READY || t->cpu_id != cpu || t->in_ready_tree) {
            spin_unlock(&rq->lock);
            irq_restore(flags);
            return;
        }
    }

    rq_tree_insert(rq, t);
    spin_unlock(&rq->lock);
    irq_restore(flags);

    if (cpu != current_cpu_id()) {
        smp_send_ipi(cpu, IPI_RESCHED_VECTOR);
    }
}

/* FIXED (v4.6.0): RPT-§6.1 — atomic block protocol (Lead-frozen API).
 *
 * Removes the current task from its run queue's ready tree and marks it
 * TASK_BLOCKED in a single rq->lock critical section.  Previously every
 * blocking site wrote `current->state = TASK_BLOCKED` and only later let
 * schedule() erase the task from the tree; a wakeup arriving in that
 * window re-READY'd the task and rb_insert()ed it, after which schedule()
 * rb_erase()d it again (double insertion / corrupted tree).  With this
 * helper there is no window: after it returns the task is unlinked and
 * BLOCKED, so a wakeup can only be a clean task_wakeup().
 *
 * Callers must call schedule() themselves afterwards (a blocking syscall
 * does so directly; other paths return to a reschedule point).
 */
/*
 * FIXED (v4.15.0): P2-4 — @killable_only selects the wakeup-blocking rule of
 * the Dekker re-test below.  task_block_current() (killable_only == 0) refuses
 * to sleep when any deliverable signal is pending; that is right for syscall
 * waits (EINTR) but wrong for kernel-mutex waiters, which must sleep through
 * ordinary signals and be terminated only by SIGKILL.  The old code used the
 * syscall rule there, so a waiter behind a stuck holder that had received a
 * catchable / default-fatal non-SIGKILL signal re-blocked, was immediately
 * re-queued as runnable, and spun at 100% CPU in the kernel.
 */
static void task_block_current_mode(int killable_only) {
    struct task_struct *t = current;
    if (!t) return;
    int cpu = current_cpu_id();
    if (cpu < 0 || cpu >= MAX_CPUS) cpu = 0;
    struct run_queue *rq = &per_cpu_rq[cpu];

    uint64_t flags = irq_save();
    spin_lock(&rq->lock);
    if (t->state == TASK_RUNNING || t->state == TASK_READY) {
        task_state_t prev_state = t->state;
        rq_tree_erase(rq, t);
        t->state = TASK_BLOCKED;
        /*
         * FIXED (v4.13.0): AUDIT-P1-10 — a SIGKILL (or any deliverable
         * signal) that arrives after signal_post() read state==RUNNING but
         * before we publish TASK_BLOCKED was lost: the sender does not wake
         * a RUNNING task, and the target then slept with the pending signal
         * never checked again.  Re-test the deliverable-signal condition
         * under rq->lock after publishing BLOCKED; the sender stores pending
         * (with a barrier in signal_post) before checking our state, so the
         * Dekker pattern guarantees one side sees the other.
         */
        __sync_synchronize();
        int sig_blocks = killable_only ? signal_kill_pending(t)
                                       : signal_would_deliver(t);
        if (sig_blocks) {
            t->state = prev_state;
            rq_tree_insert(rq, t);
        }
    }
    spin_unlock(&rq->lock);
    irq_restore(flags);
}

void task_block_current(void) {
    task_block_current_mode(0);
}

/*
 * FIXED (v4.15.0): P2-4 — uninterruptible-except-SIGKILL block, used by
 * sleep_mutex.  A pending non-SIGKILL signal does not keep the task runnable;
 * signal_post() still wakes it once (spurious wake), after which the waiter
 * parks again until ownership is handed over, and the signal is delivered on
 * the normal return-to-user path.
 */
void task_block_current_killable(void) {
    task_block_current_mode(1);
}

/*
 * FIXED (v4.12.0): P1-9 — condition-tested block (closes the lost wakeup).
 *
 * Same protocol as task_block_current(), with the caller's wakeup condition
 * re-tested inside the rq->lock critical section.  See sched.h for why this
 * is race-free: the producer's task_wakeup() takes rq->lock too, so either
 * the producer's flag store happens-before our test, or our TASK_BLOCKED
 * store happens-before the producer's state probe.
 */
int task_block_current_unless(int *flag) {
    struct task_struct *t = current;
    if (!t || !flag) return 1;
    int cpu = current_cpu_id();
    if (cpu < 0 || cpu >= MAX_CPUS) cpu = 0;
    struct run_queue *rq = &per_cpu_rq[cpu];

    uint64_t flags = irq_save();
    spin_lock(&rq->lock);
    int already = __atomic_load_n(flag, __ATOMIC_ACQUIRE) != 0;
    if (!already && (t->state == TASK_RUNNING || t->state == TASK_READY)) {
        rq_tree_erase(rq, t);
        t->state = TASK_BLOCKED;
    }
    spin_unlock(&rq->lock);
    irq_restore(flags);
    return already;
}

/*
 * FIXED (v4.12.0): §6.B B7 — a bounded kernel-context sleep.
 *
 * The only timed wait in the tree was open-coded inside nanosleep()/poll()
 * (sleep_until + sleepers_inc + task_block_current + schedule + deadline
 * cancel).  Non-syscall callers that need to wait a tick or two — the
 * blocking-entropy path of /dev/random is the first — had no primitive at
 * all and would have had to busy-spin in kernel mode, which is exactly the
 * defect v4.6.0 removed from that device.  This is the same sequence, in one
 * place, with the pairing rules the deadline bookkeeping requires.
 */
void sched_sleep_ticks(uint64_t ticks) {
    if (!current || current->pid == 0) return;      /* idle/boot: nothing to wait for */
    if (ticks == 0) ticks = 1;
    if (!smp_sched_ready) return;                   /* pre-scheduler: cannot block */

    current->sleep_until = perf.uptime_ticks + ticks;
    sleepers_inc();
    task_block_current();
    schedule();
    /* The wake may have been a signal rather than the timer; cancel the
     * still-armed absolute deadline so a later unrelated block is not woken
     * early by the tick scan (same rule as syscall.c's sleep_deadline_cancel). */
    if (current->sleep_until != 0) {
        current->sleep_until = 0;
        sleepers_dec();
    }
}

/*
 * preempt_enable: Decrement the preemption counter.
 * If preempt_count reaches 0 and need_resched is set, trigger a
 * reschedule immediately by calling schedule().
 */
void preempt_enable(void) {
    if (!current) return;
    if (current->preempt_count > 0) current->preempt_count--;
    if (current->preempt_count == 0 && current->need_resched) {
        current->need_resched = 0;
        /* FIXED (v4.6.0): RPT-§6.1 — only a running task may be preempted.
         * FIXED (v4.11.0): P2-12 — schedule() owns the RUNNING->READY
         * transition (under rq->lock) and the vruntime charge; writing
         * TASK_READY here made the task stealable before the switch. */
        if (current->state == TASK_RUNNING) {
            schedule();
        }
    }
}

/* ================================================================
 * Process exit
 * ================================================================ */

void do_exit_current(int code) {
    if (!current) return;
    if (current->pid == 0) {
        log_printf(LOG_LEVEL_ERR, "do_exit_current: idle task attempted exit\n");
        for (;;) asm volatile ("cli; hlt");
    }

    log_printf(LOG_LEVEL_INFO, "Task pid=%d exiting with code=%d\n", current->pid, code);

    /* Record explainability event */
    extern void explain_exit(int pid, int code, int signal);
    explain_exit(current->pid, code, 0);


    /*
     * L8 (v4.9.0): join 契约 —— 在地址空间可能消失之前把 set_tid_address() /
     * clone(CLONE_CHILD_CLEARTID) 记下的 tid 字清零并 futex 唤醒等待者。
     * 对**线程**同样必须执行（pthread_join 就是等这个字变成 0）。
     */
    {
        extern void sys_clear_child_tid(struct task_struct *t);
        sys_clear_child_tid(current);
    }

    /*
     * L8 (v4.9.0): 线程退出**不得**拆除进程级资源。
     *
     * FIXED (v4.15.1): P0-A — the old code gated this on `!current->is_thread`
     * only.  A thread GROUP LEADER that returns from main() while worker
     * threads are still alive therefore closed the shared fd table, freed the
     * process VMAs, detached shared memory and freed the address space
     * (task_free) under its live siblings: the workers resumed on a CR3 whose
     * page-table pages were back in the buddy allocator (kernel UAF / panic).
     *
     * POSIX/Linux semantics: process-wide teardown happens exactly once, when
     * the LAST live task of the thread group exits.  The leader's exit with
     * surviving threads just makes the leader a zombie (its task_struct is
     * reaped by the parent; task_free drops references and does not close
     * shared descriptors or free a still-referenced PML4).  The last surviving
     * thread — whatever its is_thread flag — performs the teardown below.
     *
     * Children are ALWAYS reparented to init on any task exit (FIXED
     * (v4.15.1): P1-E): a thread may have forked a child; when the thread is
     * freed, that child's parent pointer must not dangle (its exit would
     * dereference freed memory), and the orphan must be reapable by init.
     */
    int group_last = (sched_group_live_peers(current->tgid, current->pid) == 0);
    if (group_last) {
        /* L3: tear down every window this process created before its address
         * space (and the mapped client buffers) disappears.  FIXED (v4.15.1):
         * P0-A/P3-30 — only the last member of the thread group releases the
         * group's windows (matched by tgid, the stored owner id). */
        {
            extern void gui_release_pid(int pid);
            gui_release_pid(current->tgid);
        }

        /* Close all fds */
        fd_close_all(current);

        /* FIXED (1.0): CLONE_FILES — drop the table reference after the
         * descriptors are closed. */
        fd_table_release(current);

        /* System V IPC cleanup: drop shared-memory attaches (v4.5.1).
         * Must run before vma_free_all/free_pagetable so the shared pages'
         * PTEs are cleared and not double-freed. */
        extern void sysv_ipc_exit(struct task_struct *t);
        sysv_ipc_exit(current);

        /* FIXED (v4.1.4): Free all VMAs on exit (BUG 3.1) */
        vma_free_all(current);
    } else if (!current->fd_shared) {
        /* Not sharing the descriptor table with anyone: safe to close now. */
        fd_close_all(current);
    }

    /* Reparent children to init (always, see P1-E note above) */
    reparent_children_to_init(current);

    /* Notify parent via SIGCHLD only when the whole group is gone. */
    if (group_last) {
        extern void signal_child_event(struct task_struct *child, int event);
        signal_child_event(current, 0);
    }

    /* REFCOUNT (v4.2.6): Protect state transition with state_lock */
    spin_lock((spinlock_t*)&current->state_lock);
    current->exit_code = code;
    current->state = TASK_ZOMBIE;
    spin_unlock((spinlock_t*)&current->state_lock);

    /*
     * Wake parent: if parent is blocked in waitpid(), re-READY it so it can
     * collect this ZOMBIE.
     *
     * FIXED (v4.6.0): RPT-§6.1/§4.7 — the wake goes through task_wakeup()
     * (atomic state check + RB insertion under rq->lock) instead of writing
     * state and rb_insert()ing by hand.  The state probe runs under the
     * parent's state_lock, which is the same lock waitpid() holds across its
     * "re-check children → task_block_current()" window: that serialisation
     * is what makes the wakeup impossible to lose.
     */
    if (current->parent) {
        struct task_struct *parent = current->parent;
        spin_lock((spinlock_t*)&parent->state_lock);
        int parent_blocked = (parent->state == TASK_BLOCKED);
        spin_unlock((spinlock_t*)&parent->state_lock);
        if (parent_blocked) {
            log_printf(LOG_LEVEL_DEBUG, "exit: waking parent pid=%d\n", parent->pid);
            task_wakeup(parent);
        }
    }

    /*
     * FIXED (v4.2.8): BUG-VFORK-WAKE
     * Only vfork children should wake the parent via vfork_done.
     * A normal fork child's parent is NOT blocked in vfork, so
     * setting vfork_done here would be a no-op/wrong.  Additionally,
     * the parent must be re-enqueued into the run queue (via state
     * change to TASK_READY) so the scheduler can resume it.
     * The parent is already in the run queue's linked list and RB
     * tree; setting state to TASK_READY is sufficient for the
     * scheduler to find it on the next schedule() call.
     */
    /* FIXED (v4.3.0): NEW-9 VFORK-LOCK — protect vfork_done with lock.
     * FIXED (v4.6.0): RPT-§6.1 — a vfork parent blocked in sys_fork() was
     * removed from the ready tree by task_block_current(); setting the flag
     * alone left it unqueueable.  Wake it through task_wakeup(). */
    if (current->vfork_child && current->parent) {
        struct task_struct *vp = current->parent;
        int need_wake = 0;
        spin_lock((spinlock_t*)&vp->state_lock);
        /* FIXED (v4.12.0): P1-9 — identity, not just value.  See sched.h's
         * vfork_wait_pid comment: a stale child from an earlier vfork must
         * not satisfy the gate of the vfork the parent is waiting on now. */
        if (__atomic_load_n(&vp->vfork_done, __ATOMIC_ACQUIRE) == 0 &&
            vp->vfork_wait_pid == current->pid) {
            __atomic_store_n(&vp->vfork_done, 1, __ATOMIC_RELEASE);
            need_wake = 1;
        }
        spin_unlock((spinlock_t*)&vp->state_lock);
        if (need_wake) task_wakeup(vp);
    }

    /* Remove from run queue (SMP-safe: acquire run queue lock to prevent
     * races with smp_schedule() which may try to steal tasks from this CPU).
     * CRITICAL: Disable interrupts to prevent self-deadlock with
     * pit_irq_c_handler() which also acquires rq->lock.
     *
     * FIXED (v4.6.0): RPT-§6.1/§4.7 — the list walk is bounded (a corrupt
     * list previously spun forever with rq->lock held and IRQs disabled),
     * the tree node is removed through the tracked helper, and the
     * departing task publishes itself in exit_pending so the running
     * reference is released by the next task that schedules here. */
    int cpu_id = current_cpu_id();
    if (cpu_id < 0 || cpu_id >= MAX_CPUS) cpu_id = 0;
    struct run_queue *rq = &per_cpu_rq[cpu_id];

    /* FIXED (v4.6.0): RPT-§4.7 — if a previous exit on this CPU left its
     * deferred running-reference release unprocessed (the incoming task
     * exited again before scheduling), drain it now so installing ours
     * cannot drop that reference on the floor. */
    sched_process_exit_pending(cpu_id);

    uint64_t exit_irq_flags = irq_save();
    spin_lock(&rq->lock);

    /* Locate the predecessor in the circular list; bounded scan. */
    if (rq->head == current && current->next == current) {
        /* Only task in the list. */
        rq->head = NULL;
        rq->count = 0;
    } else if (rq->head) {
        struct task_struct *scan = rq->head;
        int guard = rq->count + 1;
        while (guard-- > 0 && scan->next != current) scan = scan->next;
        if (scan->next == current) {
            scan->next = current->next;
            if (rq->head == current) rq->head = current->next;
            if (rq->count > 0) rq->count--;
        }
    }
    rq_tree_erase(rq, current);
    /* Deferred running-reference release (see sched_process_exit_pending). */
    rq->exit_pending = current;
    spin_unlock(&rq->lock);
    irq_restore(exit_irq_flags);

    /*
     * FIXED (v4.6.0): RPT-§4.7 — reference-count accounting for exit:
     *   create_task:            existence reference        +1 → 1
     *   schedule() task_get():  running reference          +1 → 2
     *   this exit path:         running ref released by the NEXT schedule()
     *                           on this CPU (exit_pending)  -1 → 1
     *   waitpid()/reaper:       existence ref released      -1 → 0 → task_free
     * The old code relied on schedule()'s post-context_switch task_put(prev)
     * to drop the running reference — but that code only runs when prev is
     * resumed, and an exiting task never is; every zombie therefore stayed
     * at ref_count 2 forever, task_free() was unreachable and the PID
     * space (8192) leaked.  The release now happens from another task's
     * kernel stack, so waitpid() can never free a zombie that is still
     * executing on its own stack.
     */
    schedule();
    /* NOTREACHED — schedule() context_switches away and never returns here */
}

/* ================================================================
 * waitpid: True blocking wait for child exit (FIXED)
 *
 * If no ZOMBIE child exists, blocks current task (TASK_BLOCKED)
 * and calls schedule(). The child's do_exit_current will set
 * parent back to READY, and schedule() will resume this task
 * on the next timer tick or yield.
 * ================================================================ */

int waitpid(int pid, int *status, int options) {
    if (!current) return -1;

    /* FIXED (v4.3.5): BUG-NEW-01 — Idle task must never block in waitpid.
     * The idle task (pid=0) has no children and blocking here would
     * deadlock the entire scheduler.  If WNOHANG is set, the idle task
     * can scan for zombies without blocking; otherwise return -ECHILD. */
    if (current->pid == 0 && !(options & WNOHANG)) {
        log_printf(LOG_LEVEL_WARN, "waitpid: idle task cannot wait, returning -ECHILD\n");
        return -ECHILD;
    }

    for (;;) {
retry:
        /* FIXED: acquire child_lock to prevent concurrent waitpid races */
        spin_lock((spinlock_t*)&current->child_lock);

        /* Scan children for ZOMBIE */
        struct child_node *prev = NULL;
        struct child_node *node = current->children;

        while (node) {
            struct task_struct *child = node->child;

            if (!child) {
                /* Skip orphaned child nodes (should not happen, but guard against it) */
                prev = node;
                node = node->next;
                continue;
            }

            /* FIXED (v4.4.4): P2-14 — waitpid/exit: use child->state_lock
             * to check state and read exit_code.  do_exit_current() sets
             * TASK_ZOMBIE and exit_code under state_lock, so waitpid must
             * use the same lock to avoid lost wakeups. */
            spin_lock((spinlock_t*)&child->state_lock);
            if ((pid == -1 || child->pid == pid) &&
                child->state == TASK_ZOMBIE) {

                /* FIXED (v4.6.0): RPT-§4.7 — a ZOMBIE can only be collected
                 * by its parent (this task), and the child list node is
                 * removed under child_lock below, so no other collector can
                 * drop the existence reference concurrently.  The old
                 * task_get()/task_put() pair was a net no-op and must not
                 * be paired with the existence-reference put below. */

                /* Found ZOMBIE child — collect it. */
                int collected_pid   = child->pid;
                int collected_code  = child->exit_code;
                /* P2-TIMES-REAL: fold the child's CPU time into our
                 * cutime accumulator (times(2)). */
                uint64_t collected_ticks = child->cpu_ticks;

                spin_unlock((spinlock_t*)&child->state_lock);

                if (status) *status = collected_code;

                /* P2-TIMES-REAL: accumulate into the parent's cutime
                 * (child list node removal below also happens here). */
                current->child_ticks += collected_ticks;

                if (prev)
                    prev->next = node->next;
                else
                    current->children = node->next;
                kfree(node);

                spin_unlock((spinlock_t*)&current->child_lock);

                /* FIXED (v4.6.0): RPT-§4.7 — release the child's EXISTENCE
                 * reference (creation: +1; running ref was released by the
                 * exit path's deferred put).  This is the put that brings
                 * ref_count to 0 and runs task_free() (kernel stack, page
                 * tables, fds, signal state, VMAs, PID, task_struct).
                 * It is safe now: the child is a ZOMBIE whose own kernel
                 * stack is no longer in use (its running reference was
                 * dropped from a different task's stack by schedule()). */
                task_put(child);

                log_printf(LOG_LEVEL_INFO, "waitpid: collected pid=%d exit_code=%d\n",
                           collected_pid, collected_code);

                return collected_pid;
            }

            spin_unlock((spinlock_t*)&child->state_lock);

            prev = node;
            node = node->next;
        }

        spin_unlock((spinlock_t*)&current->child_lock);  /* FIXED: unlock before block */

        /*
         * No ZOMBIE child found.
         *
         * FIXED (v4.2.3): If a specific pid was requested (not -1),
         * verify it's actually a child before blocking.  Waiting for
         * a non-child pid would block the caller forever.  (BUG-PROC-07)
         */
        if (pid != -1) {
            int is_child = 0;
            struct child_node *node3 = current->children;
            while (node3) {
                if (node3->child && node3->child->pid == pid) {
                    is_child = 1;
                    break;
                }
                node3 = node3->next;
            }
            if (!is_child) {
                /* FIXED (v4.2.4): Set errno to ECHILD before returning.
                 * Previously, waitpid returned -1 without setting errno,
                 * causing the caller to see a stale errno value.
                 * (BUG-WAITPID-ERRNO) */
                current->t_errno = ECHILD;
                return -1;  /* errno ECHILD set by caller */
            }
        } else {
            /*
             * FIXED (v4.7.2): waitpid(-1) with no children at all must fail
             * with ECHILD instead of blocking forever.
             *
             * The v4.2.3 guard above only covered a *named* pid.  The shell's
             * `wait` builtin calls waitpid(-1, ...) unconditionally, and the
             * shell is a permanent kernel task: one `wait` with no children
             * parked the only console task in TASK_BLOCKED for good
             * (observed by the 2026-10-30 audit, D-2).  Nothing can wake it
             * because no child exists to exit, and even SIGINT could not
             * help: the loop re-blocks without checking pending signals.
             */
            if (!current->children) {
                current->t_errno = ECHILD;
                return -1;
            }
        }

        /* If WNOHANG is set, return 0 immediately (non-blocking).
         * Otherwise block until a child exits. */
        if (options & WNOHANG) {
            return 0;
        }

        /*
         * FIXED (v4.1.4): Set TASK_BLOCKED atomically with the child
         * scan to prevent a wakeup-loss race.
         *
         * FIXED (v4.6.0): RPT-§6.1 — the old sequence (re-check, then
         * current->state = TASK_BLOCKED, unlock, schedule()) still had a
         * window: the child could exit and its task_wakeup() could run
         * before the parent was marked BLOCKED, losing the wakeup
         * forever.  do_exit_current() wakes the parent under the *parent's
         * state_lock*, so taking that lock around the re-check + the
         * atomic block closes the window: either the child's wakeup runs
         * first (and the re-check then sees the ZOMBIE), or the parent is
         * already BLOCKED when the child takes the lock (and task_wakeup()
         * re-queues it).
         */
        spin_lock((spinlock_t*)&current->state_lock);
        spin_lock((spinlock_t*)&current->child_lock);
        /* Re-check: a child might have become ZOMBIE between unlock and re-lock */
        {
            struct child_node *node2 = current->children;
            while (node2) {
                struct task_struct *child2 = node2->child;
                /* FIXED (v4.4.4): P2-14 — use state_lock for re-check */
                if (child2) {
                    spin_lock((spinlock_t*)&child2->state_lock);
                    int is_zombie = (child2->state == TASK_ZOMBIE);
                    spin_unlock((spinlock_t*)&child2->state_lock);
                    if (is_zombie) {
                        spin_unlock((spinlock_t*)&current->child_lock);
                        spin_unlock((spinlock_t*)&current->state_lock);
                        goto retry;  /* retry the outer loop to collect the zombie */
                    }
                }
                node2 = node2->next;
            }
        }
        /* FIXED (v4.6.0): RPT-§6.1 — unlink from the ready tree and mark
         * BLOCKED as one atomic operation under rq->lock. */
        task_block_current();
        spin_unlock((spinlock_t*)&current->child_lock);
        spin_unlock((spinlock_t*)&current->state_lock);
        schedule();

        /*
         * FIXED (v4.7.2): EINTR on a pending signal.
         *
         * After being woken (a child exited, or Ctrl+C delivered SIGINT) the
         * old loop simply re-scanned and blocked again.  A signal that has a
         * handler, or that arrives while another child keeps the loop alive,
         * stayed pending forever: the process could not be interrupted from
         * waitpid (audit S-A7/D-2).  POSIX requires EINTR here.
         */
        if (signal_would_deliver(current)) {
            current->t_errno = EINTR;
            return -1;
        }

        /* Resumed: re-scan children (the ZOMBIE should now be there) */
    }
}

/* ================================================================
 * SMP scheduling functions — per-CPU queues, migration, work stealing
 * ================================================================ */

/*
 * rq_take_ready: move the "least urgent" runnable task from @src to @dst.
 *
 * Both run-queue locks are held and interrupts are off.  Only TASK_READY
 * tasks that are actually linked in the ready tree are eligible:
 *   - a TASK_RUNNING task is executing (or being switched to) on its own
 *     CPU, so resuming its stack anywhere else would corrupt it;
 *   - a TASK_BLOCKED task is inside a block/wakeup protocol and rejoins a
 *     queue through task_wakeup() on the CPU that owns it;
 *   - the donor's `current` is skipped even when its state says READY
 *     (yield() marks a task READY before schedule() runs, so state alone
 *     does not prove it has left the CPU).
 * The victim is the READY task with the largest vruntime — the one that
 * would wait longest on the donor — so the donor's fair ordering survives
 * the move.  Tasks whose affinity mask excludes @dst_cpu are left alone.
 */
static struct task_struct *rq_take_ready(struct run_queue *src, int src_cpu,
                                         struct run_queue *dst, int dst_cpu) {
    struct task_struct *avoid = NULL;
    if (src_cpu >= 0 && src_cpu < MAX_CPUS) avoid = cpu_data[src_cpu].current_task;

    struct task_struct *best = NULL;
    uint64_t best_vr = 0;
    struct task_struct *t = src->head;
    int guard = src->count + 1;
    while (t && guard-- > 0) {
        /* on_cpu != 0: still executing (or already committed to run) on
         * another CPU; resuming its stack here would corrupt it. */
        if (t->pid != 0 && t->state == TASK_READY && t->in_ready_tree &&
            t->on_cpu == 0 && t->cpu_id == src_cpu && t != avoid) {
            uint64_t aff = t->cpu_affinity ? t->cpu_affinity : ~0ULL;
            if (aff & (1ULL << dst_cpu)) {
                if (!best || t->vruntime > best_vr) {
                    best = t;
                    best_vr = t->vruntime;
                }
            }
        }
        t = t->next;
        if (t == src->head) break;
    }
    if (!best) return NULL;

    rq_list_unlink(src, best);
    rq_tree_erase(src, best);
    if (src->count > 0) src->count--;
    rq_list_link(dst, best);
    rq_tree_insert(dst, best);
    dst->count++;
    best->cpu_id = dst_cpu;
    return best;
}

/*
 * smp_migrate_task: move a READY task to @dst_cpu's run queue.
 *
 * Used by sched_setaffinity() (a task pinned away from the CPU it sits on)
 * and by task_wakeup() (a woken task whose mask no longer allows its old
 * CPU).  The old sched_setaffinity() called smp_enqueue_task() without
 * dequeuing first, which linked the same task into two run queues at once.
 *
 * A running task is refused: its kernel stack is live on the source CPU,
 * and there is no stop-the-world protocol here to move a live context.  The
 * caller keeps the affinity change; the task is migrated the next time it
 * becomes READY (wakeup path).
 */
int smp_migrate_task(struct task_struct *t, int dst_cpu) {
    if (!t) return -1;
    if (dst_cpu < 0 || dst_cpu >= MAX_CPUS || dst_cpu >= num_cpus) return -1;
    if (!cpu_data[dst_cpu].online) return -1;

    int src_cpu = t->cpu_id;
    if (src_cpu < 0 || src_cpu >= MAX_CPUS) return -1;
    if (src_cpu == dst_cpu) return 0;

    struct run_queue *src_rq = &per_cpu_rq[src_cpu];
    struct run_queue *dst_rq = &per_cpu_rq[dst_cpu];
    /* Deterministic lock order (lower CPU id first) prevents AB-BA between
     * two CPUs migrating in opposite directions at the same time. */
    struct run_queue *first  = (src_cpu < dst_cpu) ? src_rq : dst_rq;
    struct run_queue *second = (src_cpu < dst_cpu) ? dst_rq : src_rq;

    uint64_t irq = irq_save();
    spin_lock(&first->lock);
    spin_lock(&second->lock);

    int ok = 0;
    if (t->state == TASK_READY && t->on_cpu == 0 && t->cpu_id == src_cpu &&
        cpu_data[src_cpu].current_task != t) {
        rq_list_unlink(src_rq, t);
        rq_tree_erase(src_rq, t);       /* no-op if it is not linked yet */
        if (src_rq->count > 0) src_rq->count--;
        rq_list_link(dst_rq, t);
        rq_tree_insert(dst_rq, t);
        dst_rq->count++;
        t->cpu_id = dst_cpu;
        ok = 1;
    }

    spin_unlock(&second->lock);
    spin_unlock(&first->lock);
    irq_restore(irq);

    if (ok && dst_cpu != current_cpu_id()) {
        smp_send_ipi(dst_cpu, IPI_RESCHED_VECTOR);
    }
    return ok ? 0 : -1;
}

/*
 * smp_schedule: pull-based load balancing — steal one READY task.
 *
 * Called by schedule() on the CPU that is about to go idle, after it drops
 * the local run-queue lock and before it settles on its idle task.  That
 * placement is deliberate: the old version was driven from the timer IRQ on
 * the BSP, which is the path that produced "MCS LOCK PANIC stage=7" in v4.5.2
 * (a queued-lock acquisition/ownership mismatch from interrupt context).
 *
 * Strategy: the donor is the busiest other online CPU; the victim is its
 * READY task with the largest vruntime (see rq_take_ready).  Both queues are
 * locked in CPU-id order, and the destination is re-checked under the lock
 * so two CPUs never steal into the same queue at once.
 */
void smp_schedule(int my_cpu_id) {
    if (!smp_balance_enabled) return;
    if (my_cpu_id < 0 || my_cpu_id >= MAX_CPUS || my_cpu_id >= num_cpus) return;

    struct run_queue *dst_rq = &per_cpu_rq[my_cpu_id];

    /* Sample the queue sizes without a lock: this only picks the donor and
     * a stale value costs at most one failed attempt (the real decision is
     * made under both locks below). */
    int src_cpu = -1;
    int best_count = 1;   /* a donor needs at least idle + one task */
    for (int i = 0; i < num_cpus && i < MAX_CPUS; i++) {
        if (i == my_cpu_id || !cpu_data[i].online) continue;
        if (per_cpu_rq[i].count > best_count) {
            best_count = per_cpu_rq[i].count;
            src_cpu = i;
        }
    }
    if (src_cpu < 0) return;

    struct run_queue *src_rq = &per_cpu_rq[src_cpu];
    struct run_queue *first  = (src_cpu < my_cpu_id) ? src_rq : dst_rq;
    struct run_queue *second = (src_cpu < my_cpu_id) ? dst_rq : src_rq;

    uint64_t irq = irq_save();
    spin_lock(&first->lock);
    spin_lock(&second->lock);

    struct task_struct *moved = NULL;
    if (!rq_has_runnable_other(dst_rq, NULL) && src_rq->count > 1 &&
        rq_runnable_count(src_rq) >= 2) {
        moved = rq_take_ready(src_rq, src_cpu, dst_rq, my_cpu_id);
    }

    spin_unlock(&second->lock);
    spin_unlock(&first->lock);
    irq_restore(irq);

    if (moved) {
        log_printf(LOG_LEVEL_DEBUG,
                   "smp: stole task %s (pid=%d) from CPU %d to CPU %d\n",
                   moved->name, moved->pid, src_cpu, my_cpu_id);
    }
}

/* ================================================================
 * Process-list rendering for /proc/ps (1.0 backlog S10)
 *
 * The userspace shell's `ps` command needs a REAL system-wide process
 * list.  Before this item the only enumeration walked the ready-queue
 * link from the kernel shell, and userspace could see nothing but its own
 * getpid()/getppid() numbers.  This helper snapshots the bidirectional PID
 * table (the scheduler's single source of truth) under the pid lock into a
 * bounded array, then formats it after the lock is released: formatting
 * under the lock would hold off every fork/exit for the duration of the
 * procfs read, and copying the raw task pointers out would risk a UAF.
 * ================================================================ */
#define SCHED_TASK_LIST_MAX 64

struct sched_task_entry {
    int  pid;
    int  state;
    int  is_current;
    char name[32];
};

static const char *sched_state_name(int state) {
    switch (state) {
    case TASK_RUNNING: return "RUNNING";
    case TASK_READY:   return "READY";
    case TASK_BLOCKED: return "BLOCKED";
    case TASK_ZOMBIE:  return "ZOMBIE";
    case TASK_DEAD:    return "DEAD";
    default:           return "?";
    }
}

int sched_render_task_list(char *buf, size_t size) {
    if (!buf || size < 64) return -1;

    struct sched_task_entry snap[SCHED_TASK_LIST_MAX];
    int n = 0;

    pid_lock_acq();
    for (int pid = 0; pid < MAX_PID && n < SCHED_TASK_LIST_MAX; pid++) {
        struct task_struct *t = pid_table[pid];
        if (!t || t->state == TASK_DEAD) continue;
        snap[n].pid = t->pid;
        snap[n].state = (int)t->state;
        snap[n].is_current = (t == current);
        size_t k = 0;
        for (; t->name[k] && k < sizeof(snap[n].name) - 1; k++)
            snap[n].name[k] = t->name[k];
        snap[n].name[k] = '\0';
        n++;
    }
    pid_lock_rel();

    int len = 0;
    {
        const char *hdr = "  PID  STATE    NAME\n";
        for (const char *p = hdr; *p && (size_t)len + 1 < size; p++)
            buf[len++] = *p;
    }
    for (int i = 0; i < n; i++) {
        char line[96];
        int m = snprintf(line, sizeof(line), "%5d  %-8s %s%s\n",
                         snap[i].pid, sched_state_name(snap[i].state),
                         snap[i].name, snap[i].is_current ? " *" : "");
        if (m < 0) m = 0;
        if ((size_t)m >= sizeof(line)) m = (int)sizeof(line) - 1;
        for (int j = 0; j < m && (size_t)len + 1 < size; j++)
            buf[len++] = line[j];
    }
    if (len >= (int)size) len = (int)size - 1;
    buf[len] = '\0';
    return len;
}
