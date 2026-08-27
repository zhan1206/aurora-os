/*
 * mcs_lock.h - MCS queued spinlock + per-CPU data layout (AuroraOS)
 *
 * FIXED (v4.5.1): MCS-001 — TTAS+backoff spinlock upgraded to an MCS
 * queued lock (FIFO-fair, per-CPU local spinning, direct hand-off).
 *
 * This header is deliberately freestanding (stdint only) so that the
 * low-level memory allocator (mem.c) can use the same lock machinery
 * without pulling in sched.h (which would create a circular include).
 *
 * Per-CPU node storage: each CPU owns a private stack of
 * MCS_SLOTS_PER_CPU nodes in the kernel .bss.  Lock nesting and IRQ
 * re-entry on one CPU consume deeper slots (LIFO discipline), and the
 * slot id of the innermost lock is recovered at unlock by popping the
 * same stack.  A slot id encodes (cpu, depth) and is the only value
 * ever stored in the lock word:
 *
 *   lock->word: 0 = free, else tail node slot id + 1 (9 bits).
 *
 * GS reachability: before BSP's GS is live (cpu_data[0].self == NULL)
 * only the BSP executes C code, so slot (cpu=0, depth) is safe; after
 * the BSP sets cpu_data[0].self (which happens before any AP starts,
 * and each AP sets its own GS before any lock-taking code), every
 * lock taker has a valid GS.  See mcs_lock_cpu_id().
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
 */
#ifndef MCS_LOCK_H
#define MCS_LOCK_H

#include <stdint.h>

#ifndef MAX_CPUS
#define MAX_CPUS            8
#endif

#define MCS_SLOTS_PER_CPU   32
#define MCS_DEPTH_BITS      5
#define MCS_TAIL_MASK       0x1FFUL   /* slot id+1: MAX_CPUS * 32 depth */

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
    /* FIXED (v4.5.1): MCS-002 — pad so sizeof == 4 cache lines (256 B):
     * fields reach exactly 220 bytes, so 36 bytes pad completes the
     * line quartet.  (Previous 40-byte pad rounded sizeof up to 320,
     * defeating the intended 256-byte array stride.) */
    uint8_t _pad[36];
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

/* Logical CPU ID of the current processor.  Returns 0 (BSP) before
 * SMP scheduling is ready; this is also the correct value whenever
 * only the BSP can run. */
static inline int current_cpu_id(void) {
    if (!smp_sched_ready) return 0;
    return this_cpu()->cpu_id;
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
    if (smp_sched_ready || cpu_data[0].self != NULL) {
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

/* Number of pause iterations before mcs_lock_panic() fires.  A legit
 * hand-off takes at most a few thousand iterations (predecessor's
 * release store is already in flight), so 10^7 (~tens of ms on TCG,
 * sub-ms on hardware) is ample and still bounds the worst case. */
#define MCS_WAIT_BUDGET 10000000U

static inline uint32_t mcs_slot_alloc(int cpu) {
    uint32_t d = cpu_data[cpu].mcs_depth;
    if (d >= MCS_SLOTS_PER_CPU) {
        /* Nesting depth invariant violated: park loudly instead of
         * corrupting the node table. */
        mcs_lock_panic(0, d, 3);
    }
    cpu_data[cpu].mcs_depth = d + 1;
    return ((uint32_t)cpu << MCS_DEPTH_BITS) | d;
}

static inline void mcs_slot_free(int cpu) {
    cpu_data[cpu].mcs_depth = cpu_data[cpu].mcs_depth - 1;
}

/* 32-bit lock word: 0 = free, else tail slot id + 1 (see header
 * comment).  Callers that alias integer fields (e.g. task->vma_lock)
 * depend on the single-word layout. */
typedef struct spinlock {
    volatile uint32_t word;
} spinlock_t;

static inline void spin_init(spinlock_t *lock) {
    lock->word = 0;
}

/* Acquire an MCS queued lock (FIFO, local spinning).
 * Uncontended path: one acq_rel xchg on the lock word (same cost as
 * the old cmpxchg).  Contended path: append own node to the tail
 * chain, spin on own cache line, then win the lock race-free. */
static inline void spin_lock(spinlock_t *lock) {
    int cpu = mcs_lock_cpu_id();
    uint32_t my = mcs_slot_alloc(cpu);
    mcs_slot_t *n = mcs_node_of(my);
    __atomic_store_n(&n->next, 0, __ATOMIC_RELAXED);
    /* release: node state visible before we announce ourselves */
    __atomic_store_n(&n->locked, 1, __ATOMIC_RELEASE);
    uint32_t prev = __atomic_exchange_n(&lock->word, my + 1, __ATOMIC_ACQ_REL);
    if (prev == 0) return;                /* uncontended: acquired */
    /* link after predecessor (release: visible before it wakes us) */
    __atomic_store_n(&mcs_node_of(prev - 1)->next, my + 1, __ATOMIC_RELEASE);
    /* spin on our OWN cache line until the predecessor hands the lock */
    unsigned int budget = MCS_WAIT_BUDGET;
    while (__atomic_load_n(&n->locked, __ATOMIC_ACQUIRE) != 0) {
        asm volatile ("pause" ::: "memory");
        if (--budget == 0)
            mcs_lock_panic(__atomic_load_n(&lock->word, __ATOMIC_ACQUIRE),
                           cpu_data[cpu].mcs_depth, 1);
    }
}

/* Release an MCS queued lock.  Popping the per-CPU depth stack yields
 * exactly this lock's slot id (LIFO nesting discipline). */
static inline void spin_unlock(spinlock_t *lock) {
    int cpu = mcs_lock_cpu_id();
    uint32_t d = cpu_data[cpu].mcs_depth;
    uint32_t my = ((uint32_t)cpu << MCS_DEPTH_BITS) | (d - 1);
    mcs_slot_t *n = mcs_node_of(my);

    uint32_t w = __atomic_load_n(&lock->word, __ATOMIC_ACQUIRE);
    if (w == my + 1) {
        /* we are still the tail: clear it; success means no successor */
        if (__sync_bool_compare_and_swap(&lock->word, my + 1, 0)) {
            mcs_slot_free(cpu);
            return;
        }
    }
    /* A successor enqueued after our load: wait until its node is
     * linked, then pass the lock by clearing its wait flag. */
    unsigned int budget = MCS_WAIT_BUDGET;
    while (__atomic_load_n(&n->next, __ATOMIC_ACQUIRE) == 0) {
        asm volatile ("pause" ::: "memory");
        if (--budget == 0)
            mcs_lock_panic(__atomic_load_n(&lock->word, __ATOMIC_ACQUIRE),
                           cpu_data[cpu].mcs_depth, 2);
    }
    __atomic_store_n(&mcs_node_of(n->next - 1)->locked, 0, __ATOMIC_RELEASE);
    mcs_slot_free(cpu);
}

#endif /* MCS_LOCK_H */
