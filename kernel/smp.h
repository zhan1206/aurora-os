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
 * smp_tlb_shootdown: Invalidate a TLB entry on all other CPUs.
 * Sends IPI_TLB_VECTOR to every online CPU except self.
 */
void smp_tlb_shootdown(uint64_t vaddr);

/* FIXED (v4.3.9): BUILD-06 — Add declarations for smp_get_cpu_id and smp_tlb_shootdown_all */
int smp_get_cpu_id(void);
void smp_tlb_shootdown_all(void);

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