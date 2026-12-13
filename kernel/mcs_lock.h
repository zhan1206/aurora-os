/*
 * mcs_lock.h - MCS queued spinlock + per-CPU data layout (AuroraOS, x86-64)
 *
 * FIXED (v4.5.1): MCS-001 — TTAS+backoff spinlock upgraded to an MCS
 * queued lock (FIFO-fair, per-CPU local spinning, direct hand-off).
 *
 * SCOPE NOTE (v4.6.0): despite living in a header that used to claim to be
 * architecture-neutral, this lock uses x86-64 %gs-relative per-CPU access,
 * PAUSE, CLI/STI and popfq.  It is x86-64-only, like the rest of this
 * kernel; the claim has been removed rather than kept as a lie.
 *
 * Per-CPU node storage: each CPU owns a private stack of
 * MCS_SLOTS_PER_CPU nodes in the kernel .bss.  Lock nesting (including
 * IRQ re-entry) consumes deeper slots (LIFO discipline), and the slot id of
 * the innermost lock is recovered at unlock by popping the holder stack.
 * A slot id encodes (cpu, depth) and is the only value ever stored in the
 * lock word:
 *
 *   lock->word: 0 = free, else tail node slot id + 1 (9 bits).
 *
 * Task-aware recursion (FIXED (v4.6.0): RPT-§5.5): a lock is only "already
 * held" if the CURRENT TASK owns a frame for it.  The previous check was
 * per-CPU, so after task A was preempted while holding a lock, task B on the
 * same CPU was misclassified as a recursive acquisition and entered the
 * critical section WITHOUT joining the queue — breaking mutual exclusion
 * against A and every queued CPU.  Preemption can also make the release
 * order differ from the LIFO holder order: when that happens (task A resumes
 * and unlocks while task B's frames are above A's), the matching frame is
 * found by (lock, owner) and marked "closed"; its node is handed over
 * immediately and the bookkeeping frame is reclaimed when it reaches the top
 * of the stack.
 *
 * Correctness notes (x86-64 strong ordering + __atomic builtins):
 *  - acquire: pop own node, init it (release), xchg lock word
 *    (acq_rel); uncontended when the old value is 0.  Contended:
 *    store own id into the predecessor's ->next (release), spin on
 *    own ->locked (acquire).
 *  - release: if we are still the tail (word == my id+1), clear it
 *    with CAS; success means no successor.  Otherwise wait for the
 *    successor's link in our ->next, then clear its ->locked
 *    (release), which hands the lock over without any shared-line
 *    spinning.
 *  - wait budgets are diagnostic only: exhausting one logs a breadcrumb and
 *    keeps waiting instead of panicking the whole machine
 *    (FIXED (v4.6.0): RPT-§5.5 — the old behaviour halted on a long critical
 *    section or a preempted holder, i.e. a transient delay killed the box).
 */
#ifndef MCS_LOCK_H
#define MCS_LOCK_H

#include <stdint.h>

/* Declared here so this header stays self-contained: the debug
 * breadcrumbs below call log_trace(), which lives in log.c. */
void log_trace(const char *fmt, ...);

#ifndef MAX_CPUS
#define MAX_CPUS            8
#endif

#define MCS_SLOTS_PER_CPU   32
#define MCS_DEPTH_BITS      5

/* Slot ids are (cpu << MCS_DEPTH_BITS) | depth and the decoder masks with
 * MAX_CPUS-1 / MCS_SLOTS_PER_CPU-1, so those must be powers of two. */
#if (MAX_CPUS & (MAX_CPUS - 1))
#error "MAX_CPUS must be a power of two (mcs_node_of uses a bit mask)"
#endif
#if (MCS_SLOTS_PER_CPU & (MCS_SLOTS_PER_CPU - 1)) || (MCS_SLOTS_PER_CPU > 32)
#error "MCS_SLOTS_PER_CPU must be a power of two <= 32 (5 depth bits)"
#endif

/* ================================================================
 * Lock-word layout
 * ----------------------------------------------------------------
 * The single 32-bit word holds the queue tail: 0 = free, otherwise the
 * tail's slot id + 1.  Slot ids are (cpu << 5) | depth, so they stay
 * below MAX_CPUS * 32 and fit comfortably in 32 bits.
 *
 * An earlier revision packed the tail holder's recursion depth into the
 * same word.  That was unsound for MCS — the word's tail is the *last
 * enqueuer*, not necessarily the current owner — so the bits were
 * removed and recursion is tracked in the per-CPU holder stack instead
 * (see mcs_holders).  Callers that alias integer fields (e.g.
 * task->vma_lock) still depend on the single-word layout.
 * ================================================================ */

static inline uint32_t mcs_tail(uint32_t word) {
    return word;    /* whole word is the slot id + 1 */
}

/* ================================================================
 * Per-CPU data structure
 * ================================================================ */

struct task_struct;   /* forward declaration only (pointer field) */

typedef struct __attribute__((aligned(64))) cpu_data {
    struct cpu_data *self;              /* pointer to self at GS:0 (BOOT-02) */
    int cpu_id;                          /* logical CPU number (0..MAX_CPUS-1) */
    int lapic_id;                        /* local APIC ID from hardware */
    struct task_struct *current_task;    /* currently running task on this CPU */
    uint64_t tsc_freq;                   /* TSC frequency in Hz */
    int online;                          /* 1 = CPU is online, 0 = not yet */
    uint64_t gdt[7];                     /* per-CPU GDT (TSS descriptor differs) */
    uint8_t tss[104];                    /* per-CPU TSS (IST stack pointers) */
    /* FIXED (v4.5.0): P0-2 — Offsets below are load-bearing:
     * arch/x86_64/syscall.S reads GS:200 (kernel_stack) and
     * writes/reads GS:208 (user_rsp_save) directly.  Keep these two
     * fields in this position and size.  (Verified: kernel_stack=0xC8,
     * user_rsp_save=0xD0.)  kernel_stack is kept in sync with the
     * current task by schedule() in sched.c.  New fields MUST be
     * appended after these two. */
    uint64_t kernel_stack;               /* kernel stack pointer for syscall entry */
    uint64_t user_rsp_save;              /* saved user RSP during syscall */
    uint32_t mcs_depth;                  /* MCS-001: per-CPU lock nesting depth */
    /* FIXED (v4.7.5): per-CPU reschedule request.
     *
     * need_resched used to be one global int: an AP timer tick or an
     * IPI_RESCHED addressed to CPU N set the same flag the BSP consumed on
     * its next syscall return, so the wrong CPU rescheduled while the CPU
     * that actually had new work kept running.  Every CPU now owns its
     * request bit and only reads/clears the bit of the CPU that is about to
     * return to user mode (see check_resched() in sched.c). */
    volatile int resched_pending;
    /* FIXED (v4.5.1): MCS-002 — keep sizeof == 4 cache lines (256 B):
     * fields reach 224 bytes, so this 32-byte pad completes the line
     * quartet (GS:200 kernel_stack / GS:208 user_rsp_save offsets above are
     * unchanged — they precede this field). */
    uint8_t _pad[32];
} cpu_data_t;  /* alias; existing code uses `struct cpu_data` */

extern struct cpu_data cpu_data[MAX_CPUS];
extern int num_cpus;

static inline struct cpu_data *this_cpu(void) {
    struct cpu_data *ptr;
    asm volatile ("mov %%gs:0, %0" : "=r"(ptr));
    return ptr;
}

/* Set to 1 once every CPU has a live GS and sched_init finished. */
extern int smp_sched_ready;

/* Set once the kernel itself has programmed IA32_GS_BASE.  Before that,
 * %gs:0 must not be dereferenced at all. */
extern volatile int gs_bases_live;

/* Is the GS base of the current CPU actually pointing at a cpu_data?
 *
 * An AP reaches its first spin_lock() from the trampoline, whose GS base
 * is still 0 (the MSR is only programmed later, by smp_set_gs_bases()).
 * Dereferencing GS:0 there read wild memory and faulted; the fault
 * fetched a handler from an IDT the AP had not installed yet, became a
 * double fault, then a triple fault that reset the machine (observed:
 * QEMU `check_exception old: 0x8 new: 0xd` right after the SIPI).
 * Validate the self pointer before trusting it and fall back to CPU 0,
 * which is the correct answer while only the BSP runs C code. */
/* Is the GS base of the current CPU actually pointing at a cpu_data?
 *
 * The flag is checked BEFORE the `%gs:0` read on purpose.  Under UEFI the
 * firmware leaves a non-zero GS base behind, so "read %gs:0 and validate
 * the result" is itself already a page fault on firmware memory — that is
 * exactly the early UEFI crash in the v3 audit (V-04: #PF on a garbage
 * pointer reached from the lock path).  Once the kernel has programmed
 * GS itself (gs_bases_live), the read is safe.
 *
 * An AP reaches its first spin_lock() from the trampoline: the BSP's
 * flag is already up and the trampoline programmed the AP's GS base, and
 * the BSP pre-set that slot's self pointer before the SIPI, so the AP is
 * identified correctly instead of being accounted to CPU 0. */
static inline int mcs_gs_is_live(void) {
    struct cpu_data *p;
    if (!gs_bases_live) return 0;
    asm volatile ("mov %%gs:0, %0" : "=r"(p));
    if (!p) return 0;
    return p->self == p;
}

/* Logical CPU ID of the current processor.  Returns 0 (BSP) before
 * SMP scheduling is ready; this is also the correct value whenever
 * only the BSP can run.  Also falls back to 0 when GS is not yet live
 * (an AP inside its trampoline), instead of dereferencing a null GS. */
static inline int current_cpu_id(void) {
    /*
     * FIXED (v4.7.2): no longer gated on smp_sched_ready.
     *
     * APs arm their LAPIC timer and `sti` long before the BSP sets
     * smp_sched_ready (it waits for every AP to come online), so during that
     * window this function returned 0 on every AP: their timer ticks
     * incremented the *BSP's* uptime, touched the BSP's time slice without
     * atomicity and bumped the BSP's load-balance counter — exactly the
     * cross-CPU crosstalk the scheduler was supposed to be free of
     * (audit S-C2).  Once GS is programmed the per-CPU block is authoritative
     * (self-pointer verified), and cpu_id is written by ap_entry before any
     * interrupt is enabled, so the identity is valid from the first tick.
     */
    if (!mcs_gs_is_live()) return 0;
    struct cpu_data *me = this_cpu();
    if (me->self != me) return 0;              /* GS base not fully set up yet */
    int id = me->cpu_id;
    if (id < 0 || id >= MAX_CPUS) return 0;
    return id;
}

/* ================================================================
 * MCS queued lock
 * ================================================================ */

typedef struct __attribute__((aligned(64))) mcs_slot {
    volatile uint32_t next;      /* successor slot id+1 once linked, else 0 */
    volatile uint32_t locked;    /* 1 while this acquirer waits for predecessor */
    uint8_t _pad[56];            /* 64-byte stride: no cross-CPU false sharing */
} mcs_slot_t;

extern mcs_slot_t mcs_nodes[MAX_CPUS][MCS_SLOTS_PER_CPU];

/* Lock taker's CPU id.  Pre-smp_sched_ready: GS is already live on
 * any CPU running C code once cpu_data[0].self is set (BSP sets it
 * before starting APs; each AP sets its own GS before taking any
 * lock).  Before that only the BSP runs and uses cpu 0. */
static inline int mcs_lock_cpu_id(void) {
    if (mcs_gs_is_live()) {
        return this_cpu()->cpu_id;
    }
    return 0;
}

static inline mcs_slot_t *mcs_node_of(uint32_t id) {
    return &mcs_nodes[(id >> MCS_DEPTH_BITS) & (MAX_CPUS - 1)]
                     [id & (MCS_SLOTS_PER_CPU - 1)];
}

/* Fatal MCS deadlock / invariant failure: print state and halt.
 * Lives in smp.c (not here, to keep this header freestanding). */
void mcs_lock_panic(unsigned int word, unsigned int depth, int stage) __attribute__((noreturn));
void mcs_lock_panic_at(unsigned int word, unsigned int depth, int stage,
                       const void *lock, const void *caller) __attribute__((noreturn));

/* Number of pause iterations before a diagnostic breadcrumb is printed.
 *
 * FIXED (v4.6.0): RPT-§5.5 — this used to be a PANIC budget: a holder that
 * was preempted, or a long critical section (e.g. a 2MB copy), exhausted it
 * and halted the machine.  It is now purely diagnostic: one log line per
 * MCS_WAIT_WARN_LIMIT expirations, then the wait continues.  A genuine
 * deadlock still hangs (there is no safe recovery from one inside the lock
 * primitive), but a transient delay no longer kills the kernel. */
#define MCS_WAIT_BUDGET 10000000U
#define MCS_WAIT_WARN_LIMIT 8U

/* Wait for a predicate with a bounded-diagnostic spin.  Returns when the
 * predicate (re-evaluated by the caller's loop) stops being true. */
static inline void mcs_backoff(void) {
    asm volatile ("pause" ::: "memory");
}

/* ================================================================
 * Holder stack: (lock, node, owner-task) frames
 * ================================================================ */

/* 32-bit lock word: 0 = free, else tail slot id + 1.  Callers that alias
 * integer fields (e.g. task->vma_lock) depend on the single-word layout. */
typedef struct spinlock {
    volatile uint32_t word;
} spinlock_t;

typedef struct mcs_holder {
    spinlock_t *lock;
    uint32_t    node;      /* slot id + 1; only valid when enqueued != 0 */
    uint32_t    enqueued;  /* 1 = this frame owns the node in the chain */
    uint32_t    closed;    /* preserved for diagnostics/back-compat: always 0 */
    void       *owner;     /* task that pushed this frame (NULL before per-CPU
                            * current_task tracking is live) */
    void       *caller;    /* return address in the acquiring caller */
} mcs_holder_t;

extern mcs_holder_t mcs_holders[MAX_CPUS][MCS_SLOTS_PER_CPU];

/* Per-CPU bitmap of allocated holder slots.
 *
 * FIXED (v4.7.0): the previous design used cpu_data[cpu].mcs_depth as a
 * LIFO stack top and allocated slot #depth.  That is only correct while
 * every unlock happens before any newer lock on the same CPU is released.
 * Preemption breaks that assumption: task A takes L1 (slot 0), is
 * preempted; task B takes L2 (slot 1) and unlocks it (slot 1 is "closed"
 * but not at the top once A takes another lock); A then takes L3 (slot 2)
 * and so on.  A closed frame can only be reclaimed when it reaches the
 * top, so two interleaving tasks push the depth upward forever.  Net
 * effect observed on real boots: the DHCP give-up path (net_poll called
 * from several tasks) exhausted all 32 slots after a few seconds, called
 * mcs_lock_panic(), which called log_printf() -> console lock -> another
 * allocation failure -> recursive panic until the bootstrap stack hit
 * its guard page (#DF, ~1 in 8 boots).
 *
 * Slots are now allocated from a bitmap and freed individually at unlock,
 * independent of release order, so the only way to exhaust them is to
 * genuinely hold 32 locks at once (which the panic reporter now proves
 * by dumping every frame). */
extern uint32_t mcs_slot_used[MAX_CPUS];

/* Debug breadcrumb: last lock entered/left per CPU.  -- */
extern volatile const void *mcs_dbg_last_lock[MAX_CPUS];
extern volatile uint32_t mcs_dbg_last_op[MAX_CPUS];   /* 1=lock 2=unlock */

/* Task identity used for recursion detection.  cpu_data[cpu].current_task is
 * maintained by schedule() and is the runner on that CPU; before the
 * scheduler starts there is exactly one execution context, so NULL is a
 * valid identity too. */
static inline void *mcs_current_owner(int cpu) {
    if (mcs_gs_is_live()) {
        return (void *)this_cpu()->current_task;
    }
    return (void *)cpu_data[cpu].current_task;   /* early boot: usually NULL */
}

/* FIXED (v4.7.0): allocate ANY free holder slot instead of slot #depth.
 * The bitmap CAS keeps two contexts (nested IRQ) from claiming the same
 * slot; mcs_depth is now only a diagnostic count of held slots. */
static inline uint32_t mcs_slot_alloc(int cpu, spinlock_t *lock,
                                       void *caller) {
    void *owner = mcs_current_owner(cpu);
    for (;;) {
        uint32_t used = __atomic_load_n(&mcs_slot_used[cpu], __ATOMIC_ACQUIRE);
        int idx = -1;
        for (uint32_t i = 0; i < MCS_SLOTS_PER_CPU; i++) {
            if (!(used & (1u << i))) { idx = (int)i; break; }
        }
        if (idx < 0) {
            /* Genuinely 32 held locks: dump the holders and stop.  This
             * path must not log through the console (see smp.c). */
            mcs_lock_panic(0, __atomic_load_n(&cpu_data[cpu].mcs_depth,
                                              __ATOMIC_ACQUIRE), 3);
        }
        if (__atomic_compare_exchange_n(&mcs_slot_used[cpu], &used,
                                        used | (1u << idx), 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            (void)__atomic_add_fetch(&cpu_data[cpu].mcs_depth, 1,
                                     __ATOMIC_RELAXED);
            /* FIXED (v4.12.0): §11.2 — stamp the identifying fields the
             * instant this slot is ours, not later in mcs_holder_push().
             *
             * The used bitmap is what the lock-stall diagnostics (smp.c's TLB
             * give-up path) iterate; the frame used to stay all-zero until
             * the acquisition finished, so a reader arriving in between
             * printed "target CPU 3 holds lock 0x0 (caller 0x0, enqueued=0)",
             * which identifies nothing.  The stamp must happen AFTER the CAS:
             * writing it before would let an IRQ that claimed the slot in
             * between (the allocator runs with interrupts enabled, so this is
             * reachable) have its already-published frame overwritten by our
             * losing candidate — exactly the corruption that made
             * spin_unlock() see a node==0 frame and panic (stage 8).  node and
             * enqueued are filled by mcs_holder_push() below.
             */
            mcs_holder_t *h = &mcs_holders[cpu][idx];
            h->lock     = lock;
            h->node     = 0;
            h->enqueued = 0;
            h->closed   = 0;
            h->owner    = owner;
            h->caller   = caller;
            return ((uint32_t)cpu << MCS_DEPTH_BITS) | (uint32_t)idx;
        }
    }
}

/* Release a holder slot (successful or failed acquisition). */
static inline void mcs_slot_free(int cpu, uint32_t id) {
    uint32_t idx = id & (MCS_SLOTS_PER_CPU - 1);
    (void)__atomic_and_fetch(&mcs_slot_used[cpu], ~(1u << idx),
                             __ATOMIC_RELEASE);
    (void)__atomic_sub_fetch(&cpu_data[cpu].mcs_depth, 1, __ATOMIC_RELAXED);
}

/* Back-compat name used by the trylock failure path. */
static inline void mcs_slot_release(int cpu, uint32_t id) {
    mcs_slot_free(cpu, id);
}

/* Push the bookkeeping frame for the given slot index (slot id & mask). */
static inline void mcs_holder_push(int cpu, spinlock_t *lock, uint32_t node,
                                   uint32_t enqueued, void *owner,
                                   uint32_t depth_idx, void *caller) {
    if (depth_idx >= MCS_SLOTS_PER_CPU) {
        mcs_lock_panic_at(node, depth_idx, 4, lock, caller);
    }
    mcs_holder_t *h = &mcs_holders[cpu][depth_idx];
    h->lock      = lock;
    h->node      = node;
    h->enqueued  = enqueued;
    h->closed    = 0;
    h->owner     = owner;
    h->caller    = caller;
}

/* Drop a frame when its slot is released.  The slot index is authoritative
 * (it is allocated per acquisition), so no stack ordering is involved. */
static inline void mcs_holder_clear(int cpu, uint32_t id) {
    mcs_holder_t *h = &mcs_holders[cpu][id & (MCS_SLOTS_PER_CPU - 1)];
    h->lock     = 0;
    h->node     = 0;
    h->enqueued = 0;
    h->closed   = 0;
    h->owner    = 0;
    h->caller   = 0;
}

static inline void spin_init(spinlock_t *lock) {
    lock->word = 0;
}

/* Interrupt-state helpers.
 *
 * A plain spin_lock() is only safe when the lock is never acquired in
 * interrupt context.  Taking it from an IRQ handler while the
 * interrupted frame holds it means the handler spins for a hand-off
 * that cannot happen until it returns: a self-deadlock.  Locks reached
 * from both contexts must either be taken with interrupts disabled
 * (spin_lock_irqsave below) or, when the work is deferrable, attempted
 * with spin_trylock so an interrupt can skip it and retry next tick. */
static inline uint64_t mcs_irq_save(void) {
    uint64_t flags;
    asm volatile ("pushfq\n\tpopq %0\n\tcli" : "=r"(flags) :: "memory");
    return flags;
}

static inline void mcs_irq_restore(uint64_t flags) {
    asm volatile ("pushq %0\n\tpopfq" :: "r"(flags) : "memory", "cc");
}

/* Does the CURRENT TASK already own this lock on this CPU?
 *
 * FIXED (v4.6.0): RPT-§5.5 — owner-aware.  Only frames enqueued by the task
 * that is running right now count; a lock held by a preempted task on the
 * same CPU is NOT recursive for the new task (which must queue). */
static inline int mcs_held_by_this_context(int cpu, const spinlock_t *lock) {
    void *owner = mcs_current_owner(cpu);
    uint32_t used = __atomic_load_n(&mcs_slot_used[cpu], __ATOMIC_ACQUIRE);
    if (!used) return 0;
    for (uint32_t i = 0; i < MCS_SLOTS_PER_CPU; i++) {
        if (!(used & (1u << i))) continue;
        mcs_holder_t *h = &mcs_holders[cpu][i];
        if (h->lock == lock && h->enqueued && h->owner == owner) {
            return 1;
        }
    }
    return 0;
}

/* Acquire an MCS queued lock (FIFO, local spinning).
 *
 * Textbook MCS with the queue stored as slot ids: the lock word holds the
 * tail's slot id + 1 (0 = free).  The acquirer publishes itself with one
 * xchg, links behind the previous tail, then spins on its own cache line
 * until the predecessor hands the lock over.
 *
 * Recursive acquisition by the same TASK is satisfied with a bookkeeping
 * frame only (enqueued = 0): it never touches the chain, so the matching
 * unlock just pops the frame.
 */
static inline void spin_lock(spinlock_t *lock) {
    int cpu = mcs_lock_cpu_id();
    mcs_dbg_last_op[cpu] = 1;
    mcs_dbg_last_lock[cpu] = lock;

    void *owner = mcs_current_owner(cpu);
    void *caller = __builtin_return_address(0);

    if (mcs_held_by_this_context(cpu, lock)) {
        /* Recursion: one bookkeeping frame, no chain node. */
        uint32_t my = mcs_slot_alloc(cpu, lock, caller);
        mcs_holder_push(cpu, lock, my + 1, 0, owner,
                        my & (MCS_SLOTS_PER_CPU - 1), caller);
        return;
    }

    uint32_t my = mcs_slot_alloc(cpu, lock, caller);
    uint32_t depth_idx = my & (MCS_SLOTS_PER_CPU - 1);
    mcs_slot_t *n = mcs_node_of(my);
    __atomic_store_n(&n->next, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&n->locked, 1, __ATOMIC_RELEASE);

    uint32_t prev = __atomic_exchange_n(&lock->word, my + 1, __ATOMIC_ACQ_REL);
    if (prev != 0) {
        /* Queue behind the previous tail (release: it must see the link
         * before it hands the lock to us). */
        __atomic_store_n(&mcs_node_of(prev - 1)->next, my + 1, __ATOMIC_RELEASE);
        unsigned int budget = MCS_WAIT_BUDGET;
        unsigned int warnings = 0;
        while (__atomic_load_n(&n->locked, __ATOMIC_ACQUIRE) != 0) {
            mcs_backoff();
            if (--budget == 0) {
                if (warnings < MCS_WAIT_WARN_LIMIT) {
                    log_trace("MCS: lock %p wait exceeded budget (word=0x%x depth=%u, holder may be preempted)\n",
                              (void *)lock,
                              __atomic_load_n(&lock->word, __ATOMIC_ACQUIRE),
                              (unsigned)cpu_data[cpu].mcs_depth);
                    warnings++;
                }
                budget = MCS_WAIT_BUDGET;   /* keep waiting, do not panic */
            }
        }
    }
    mcs_holder_push(cpu, lock, my + 1, 1, owner, depth_idx, caller);
}

/* Release an MCS queued lock.
 *
 * FIXED (v4.6.0): RPT-§5.5 — the frame is located by (lock, current task)
 * instead of assuming it is the top frame.  Preemption can put frames of
 * another task above ours; that is a valid situation and must not panic or
 * corrupt the holder stack. */
static inline void spin_unlock(spinlock_t *lock) {
    int cpu = mcs_lock_cpu_id();
    mcs_dbg_last_op[cpu] = 2;
    mcs_dbg_last_lock[cpu] = lock;

    void *owner = mcs_current_owner(cpu);
    uint32_t used = __atomic_load_n(&mcs_slot_used[cpu], __ATOMIC_ACQUIRE);
    if (!used) {
        mcs_lock_panic_at(__atomic_load_n(&lock->word, __ATOMIC_ACQUIRE), 0, 6,
                          lock, __builtin_return_address(0));
    }

    /* Find this task's frame for this lock.  Slots are allocated from a
     * bitmap (not a LIFO stack), so scan every used slot.  A recursive
     * acquisition (enqueued == 0) must be released before the real chain
     * node, otherwise an unlock could hand the lock over while a
     * bookkeeping frame for it still exists. */
    int idx = -1;
    int rec_idx = -1;
    for (int i = 0; i < MCS_SLOTS_PER_CPU; i++) {
        if (!(used & (1u << i))) continue;
        mcs_holder_t *h = &mcs_holders[cpu][i];
        if (h->lock != lock || h->owner != owner) continue;
        /* FIXED (v4.12.0): §11.2 — a frame whose node is not yet published
         * belongs to an acquisition still in flight (mcs_slot_alloc() stamps
         * lock/owner before mcs_holder_push() assigns the node).  Treating it
         * as this task's frame made unlock read node==0 and panic (stage 8).
         * It cannot be ours: we must already have completed the acquisition
         * to be releasing it. */
        if (h->node == 0) continue;
        if (!h->enqueued) { rec_idx = i; break; }
        if (idx < 0) idx = i;
    }
    if (rec_idx >= 0) idx = rec_idx;
    if (idx < 0) {
        /* Unbalanced unlock (releasing a lock this task does not hold): a
         * caller bug, named precisely. */
        mcs_lock_panic_at(__atomic_load_n(&lock->word, __ATOMIC_ACQUIRE),
                          __atomic_load_n(&cpu_data[cpu].mcs_depth,
                                          __ATOMIC_ACQUIRE),
                          7, lock, __builtin_return_address(0));
    }

    mcs_holder_t *h = &mcs_holders[cpu][idx];
    uint32_t my = h->node;                  /* slot id + 1 */
    if (my == 0) {
        mcs_lock_panic_at(__atomic_load_n(&lock->word, __ATOMIC_ACQUIRE),
                          (unsigned)idx, 8, lock,
                          __builtin_return_address(0));
    }
    mcs_slot_t *n = mcs_node_of(my - 1);

    if (!h->enqueued) {
        /* Recursive frame: it never owned a chain node. */
        mcs_holder_clear(cpu, my - 1);
        mcs_slot_free(cpu, my - 1);
        return;
    }

    /* Fast path: still the tail and nobody queued behind us -> free. */
    if (__sync_bool_compare_and_swap(&lock->word, my, 0)) {
        mcs_holder_clear(cpu, my - 1);
        mcs_slot_free(cpu, my - 1);
        return;
    }

    /* A successor enqueued behind us.  Wait for it to publish its link,
     * then hand the lock over by clearing its wait flag.  Note that the
     * *tail* is not us in this case — that is normal for MCS and is not
     * an error (the old code panicked on it, killing a 2-CPU boot). */
    unsigned int budget = MCS_WAIT_BUDGET;
    unsigned int warnings = 0;
    uint32_t succ;
    while ((succ = __atomic_load_n(&n->next, __ATOMIC_ACQUIRE)) == 0) {
        mcs_backoff();
        if (--budget == 0) {
            if (warnings < MCS_WAIT_WARN_LIMIT) {
                log_trace("MCS: unlock %p hand-off waiting (word=0x%x depth=%u)\n",
                          (void *)lock,
                          __atomic_load_n(&lock->word, __ATOMIC_ACQUIRE),
                          (unsigned)__atomic_load_n(&cpu_data[cpu].mcs_depth,
                                                    __ATOMIC_ACQUIRE));
                warnings++;
            }
            budget = MCS_WAIT_BUDGET;   /* keep waiting, do not panic */
        }
    }
    __atomic_store_n(&mcs_node_of(succ - 1)->locked, 0, __ATOMIC_RELEASE);
    mcs_holder_clear(cpu, my - 1);
    mcs_slot_free(cpu, my - 1);
}

/* Non-blocking acquire: 1 on success, 0 if anyone (including this task)
 * holds the lock.  Used by deferrable IRQ-context work so an interrupt
 * can skip a tick instead of deadlocking on a lock it interrupted. */
static inline int spin_trylock(spinlock_t *lock) {
    int cpu = mcs_lock_cpu_id();
    if (mcs_held_by_this_context(cpu, lock)) return 0;

    void *caller = __builtin_return_address(0);
    uint32_t my = mcs_slot_alloc(cpu, lock, caller);
    uint32_t depth_idx = my & (MCS_SLOTS_PER_CPU - 1);
    mcs_slot_t *n = mcs_node_of(my);
    __atomic_store_n(&n->next, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&n->locked, 0, __ATOMIC_RELEASE);
    if (!__sync_bool_compare_and_swap(&lock->word, 0, my + 1)) {
        mcs_slot_release(cpu, my);
        return 0;
    }
    mcs_holder_push(cpu, lock, my + 1, 1, mcs_current_owner(cpu), depth_idx,
                    caller);
    return 1;
}

/* Interrupt-safe wrappers: use for any lock an IRQ handler may also take
 * (console/log output is the main one). */
static inline uint64_t spin_lock_irqsave_ex(spinlock_t *lock) {
    uint64_t flags = mcs_irq_save();
    spin_lock(lock);
    return flags;
}

static inline void spin_unlock_irqrestore_ex(spinlock_t *lock, uint64_t flags) {
    spin_unlock(lock);
    mcs_irq_restore(flags);
}

#endif /* MCS_LOCK_H */
