/*
 * smp.h - Symmetric Multi-Processing support for AuroraOS
 *
 * Provides:
 *   - Per-CPU data structure (cpu_data) with current task, LAPIC ID, etc.
 *   - SMP initialization via ACPI MADT parsing
 *   - AP startup trampoline
 *   - Per-CPU TSS and GDT setup
 *   - IPI (Inter-Processor Interrupt) sending
 *   - TLB shootdown for cross-CPU page table invalidation
 *   - Atomic spinlock (upgraded from CLI/STI)
 */
#ifndef SMP_H
#define SMP_H

#include <stdint.h>
#include "sched.h"
#include "mcs_lock.h"

/* ================================================================
 * Constants
 * ================================================================ */
#ifndef MAX_CPUS
#define MAX_CPUS            8
#endif
#define TRAMPOLINE_ADDR     0x8000ULL     /* AP startup trampoline (physical) */
#define TRAMPOLINE_SIZE     4096           /* one page for trampoline code */

/* GDT entry count for per-CPU GDT (same layout as global GDT) */
#define PERCPU_GDT_ENTRIES  7              /* null, kcode, kdata, ucode, udata, tss_lo, tss_hi */

/* ================================================================
 * SMP API
 * ================================================================ */

void smp_init(void *mb_info);
void ap_startup(void);
int get_cpu_count(void);
void smp_send_ipi(int cpu_id, int vector);

/*
 * FIXED (v4.6.0): RPT-§6.1 — true SMP flag shared by the scheduler tick
 * path and smp.c (previously only a file-local symbol in smp.c, so other
 * translation units could not test it).
 */
extern int smp_ap_sched_enabled;
/* FIXED (v4.7.5): pull-based work stealing is armed together with AP
 * scheduling; smp_schedule() checks this flag before touching another
 * CPU's run queue. */
extern int smp_balance_enabled;

/*
 * FIXED (v4.11.0): P0-5 — the shootdown now reports whether the
 * invalidation was CONFIRMED on every online CPU.
 *
 * The old void signature hid the two give-up paths (mailbox busy skip,
 * ACK timeout after the retry budget).  Callers that free a physical page
 * after invalidating its last translation treated "gave up" as "flushed"
 * and handed a page back to the buddy allocator while a remote CPU could
 * still use its stale TLB entry (cross-process UAF).
 *
 * @fail, when non-NULL, is filled on failure with the CPUs whose ACK could
 * not be confirmed (mask) and, per such CPU, the generation of the last
 * FULL-flush request published to it.  A later full flush whose ACK (or
 * late IPI service) advances that CPU's confirmed-flush generation past the
 * recorded value proves the CPU no longer holds the stale translation.
 * See pagetable_tlb_deferred_free().
 *
 * Return: 0 = every online target confirmed the invalidation;
 *        -1 = at least one target may still hold a stale translation.
 */
#define TLB_FLUSH_FAIL_MAX_CPUS MAX_CPUS
struct tlb_flush_fail {
    uint32_t mask;                       /* bit i: CPU i is not confirmed */
    uint32_t gen[TLB_FLUSH_FAIL_MAX_CPUS]; /* required full-flush generation */
};

/* Invalidate one page on every other online CPU (0 = confirmed, <0 = not). */
int smp_tlb_shootdown(uint64_t vaddr);

/* Invalidate the whole TLB on every online CPU (0 = confirmed, <0 = not). */
int smp_tlb_shootdown_all(void);

/*
 * FIXED (v4.11.0): P0-5 — same operation with failure details; @all selects
 * the full-flush variant (@vaddr is ignored then).  Declared in smp.h so the
 * page-table layer can defer a release that depends on this flush.
 */
int smp_tlb_shootdown_ex(int all, uint64_t vaddr, struct tlb_flush_fail *fail);

/*
 * FIXED (v4.11.0): P0-5 — generation of the newest FULL TLB flush that this
 * CPU is known to have executed (either its own IPI handler published it, or
 * a sender observed the ACK).  pagetable_tlb_deferred_drain() releases a
 * deferred page only when this value has advanced past the recorded
 * requirement for every CPU that missed its ACK.
 */
uint32_t smp_tlb_fullflush_gen(int cpu);

/*
 * smp_tlb_handle_ipi: Remote side of the TLB-shootdown protocol, called
 * from the IPI_TLB_VECTOR handler in irq.c.  Performs only invlpg / CR3
 * reload + ACK publish; it must never take a lock (the sender may be
 * spinning while holding one).
 */
void smp_tlb_handle_ipi(void);

/* FIXED (v4.3.9): BUILD-06 — Add declarations for smp_get_cpu_id */
int smp_get_cpu_id(void);

/* ================================================================
 * Unified Lock Abstraction (v4.0.9)
 *
 * MANDATORY LOCKING RULES:
 *   1. spin_lock_irqsave() / spin_unlock_irqrestore():
 *      MUST be used when the critical section is accessed from BOTH
 *      interrupt and non-interrupt context (e.g., run queue lock,
 *      buddy allocator, slab allocator). Stores flags in a CALLER-LOCAL
 *      variable to prevent SMP races.
 *
 *   2. spin_lock() / spin_unlock():
 *      Only safe when the lock is NEVER accessed from interrupt context.
 *      Use spin_lock_irqsave() if unsure.
 *
 *   3. All spin_lock operations must be paired with spin_unlock on
 *      every code path (including error returns).
 *
 *   4. Lock ordering: VFS lock → signal lock → scheduler lock.
 *      Never acquire a lock that is already held in the current context.
 *
 * Error Handling Convention:
 *   - Functions return 0 on success, negative value on error.
 *   - Use goto-based cleanup labels for resource deallocation.
 *   - Example:
 *       int foo(void) {
 *           void *a = kmalloc(N); if (!a) return -ENOMEM;
 *           void *b = kmalloc(N); if (!b) { ret = -ENOMEM; goto out_a; }
 *           ret = 0;
 *       out_b: kfree(b);
 *       out_a: kfree(a);
 *           return ret;
 *       }
 *
 * User Space API Stability:
 *   - Syscall numbers are defined in kernel/syscall.h.
 *   - Once a syscall number is assigned, do NOT reuse or renumber.
 *   - New syscalls should be appended to the end of the enum.
 *
 * Code Review Checklist (v4.1.1):
 *   [ ] All user input is bounds-checked (buffer sizes, indices, lengths)
 *   [ ] All user memory access uses copy_from_user/copy_to_user
 *   [ ] All SMP paths use atomic operations or spinlocks
 *   [ ] All spin_lock calls have matching spin_unlock on every path
 *   [ ] All integer arithmetic involving user-controlled values has overflow checks
 *   [ ] All kmalloc/kzalloc results are checked for NULL
 *   [ ] All error paths free allocated resources (goto cleanup pattern)
 *   [ ] No kernel pointer addresses leaked in log messages
 *   [ ] New syscall numbers appended to end of enum (never reused)
 * ================================================================ */

/*
 * NOTE: spinlock_t / spin_lock / spin_unlock / spin_init live in
 * mcs_lock.h (MCS-001, v4.5.1), included at the top of this file so
 * the lock machinery is shared with low-level allocators that cannot
 * include sched.h.  The ticket lock below is kept as a documented
 * alternative; the MCS lock is the default for all spin_lock users.
 *
 * irq_save / irq_restore: Save and restore the interrupt flag (IF).
 * Used to protect spinlock critical sections that may be accessed
 * from both interrupt and non-interrupt context (e.g., run queue lock).
 *
 * irq_save: saves RFLAGS and disables interrupts (CLI).
 * irq_restore: restores the saved RFLAGS, which may re-enable interrupts.
 *
 * Nested calls are safe: each irq_save must be paired with irq_restore.
 */
static inline uint64_t irq_save(void) {
    uint64_t flags;
    asm volatile (
        "pushfq\n\t"
        "popq %0\n\t"
        "cli"
        : "=r"(flags)
        :
        : "memory"
    );
    return flags;
}

static inline void irq_restore(uint64_t flags) {
    asm volatile (
        "pushq %0\n\t"
        "popfq"
        :
        : "r"(flags)
        : "memory", "cc"
    );
}

/*
 * FIXED (v4.10.1): explicit interrupt enable, used by handlers that are
 * entered through an interrupt gate (IF=0) but may have to wait on a lock
 * whose holder is itself waiting for this CPU to acknowledge a TLB
 * shootdown.  The #PF handler is the case in point: waiting for pt_lock
 * with IF=0 while the current pt_lock holder spins on a TLB ACK from this
 * CPU deadlocks both sides for the sender's full retry budget.  This
 * removes the page-fault class of that window (a separate one remains in
 * map_page, tracked in LIMITATIONS); page-fault handling is safe with
 * interrupts enabled because the pt_lock critical sections still disable
 * them, and Linux handles faults the same way.
 */
static inline void irq_enable(void) {
    asm volatile ("sti" ::: "memory");
}

/* ================================================================
 * Ticket spinlock (fair, scalable alternative)
 * ================================================================ */

typedef struct ticket_lock {
    volatile uint32_t next_ticket;
    volatile uint32_t now_serving;
} ticket_lock_t;

static inline void ticket_lock_init(ticket_lock_t *lock) {
    lock->next_ticket = 0;
    lock->now_serving = 0;
}

static inline void ticket_lock(ticket_lock_t *lock) {
    uint32_t my_ticket;
    asm volatile (
        "lock xaddl %0, %1"
        : "=r"(my_ticket), "+m"(lock->next_ticket)
        : "0"(1)
        : "memory"
    );
    while (lock->now_serving != my_ticket) {
        asm volatile ("pause" ::: "memory");
    }
}

static inline void ticket_unlock(ticket_lock_t *lock) {
    asm volatile ("lock incl %0" : "+m"(lock->now_serving) : : "memory");
}

#endif /* SMP_H */