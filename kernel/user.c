/*
 * user.c - User-space task creation (FIXED: resource leak on error)
 */
#include "user.h"
#include "sched.h"
#include "mem.h"
#include "include/log.h"
#include "pagetable.h"
#include "aslr.h"
#include <string.h>

/* Safety-net trampoline: create_user_task_from_entry() rewrites the
 * task's context frame (frame[6..8]) to ret into start_user before this
 * body ever executes, so the halt loop below is unreachable while the
 * frame rewrite is correct (v4.5.0 P0-3). It exists only so the task
 * entry pointer is never NULL. */
static void user_trampoline(void) {
    for (;;) asm volatile ("hlt");
}

extern void enter_user(void *entry, void *stack_top);

int create_user_task_from_entry(void (*entry)(void), uint64_t pml4_phys,
                                 uint64_t user_stack) {
    if (!entry || !pml4_phys) return -1;

    uint64_t USER_STACK_TOP = user_stack;
    void *p1 = NULL;
    void *p2 = NULL;

    if (user_stack == 0) {
        /* Allocate a small 2-page stack for simple tasks */
        p1 = alloc_page();
        p2 = alloc_page();
        if (!p1 || !p2) {
            if (p1) free_page(p1);
            if (p2) free_page(p2);
            return -1;
        }

        USER_STACK_TOP = aslr_randomize_stack();
        const int pages = 2;
        uint64_t stack_base_v = USER_STACK_TOP - pages * 4096;

        uint64_t phys_p1 = (uint64_t)(uintptr_t)p1;
        uint64_t phys_p2 = (uint64_t)(uintptr_t)p2;

        if (map_user_page(pml4_phys, stack_base_v, phys_p1, PTE_RW) != 0) {
            /* Neither page is mapped: drop the segments' allocation refs
             * and hand the (caller-owned) page table back to the teardown
             * path so the already-loaded ELF image pages are released too. */
            page_ref_dec(phys_p1);
            page_ref_dec(phys_p2);
            free_pagetable(pml4_phys);
            return -1;
        }
        if (map_user_page(pml4_phys, stack_base_v + 4096, phys_p2, PTE_RW) != 0) {
            /* FIXED (v4.6.0): RPT-§4.5/§6.3 — unmap the first page and drop
             * BOTH allocation references (the mapping itself owns the
             * reference; page_ref_dec returns the page to the buddy
             * allocator).  The old code free_page()d a page that was still
             * mapped and leaked the page table. */
            extern void unmap_page(uint64_t pml4_phys, uint64_t vaddr);
            unmap_page(pml4_phys, stack_base_v);
            page_ref_dec(phys_p1);
            page_ref_dec(phys_p2);
            free_pagetable(pml4_phys);
            return -1;
        }
    }

    /*
     * FIXED (v4.6.0): RPT-§6.3 — create_task() publishes the new task on a
     * run queue immediately, so on SMP (or from a timer tick) the child
     * could start running with its default context frame before the lines
     * below rewrite frame[6..8], its cr3 and its VMAs: the child would ret
     * into user_trampoline (an endless hlt loop) or run in the old address
     * space.  Disable preemption across the hand-off window; the child is
     * only runnable once everything is consistent.
     */
    preempt_disable();

    struct task_struct *t = create_task(user_trampoline);
    if (!t) {
        preempt_enable();
        /* FIXED (v4.6.0): RPT-§4.5/§6.3 — the user stack pages (if we
         * allocated them) are mapped in pml4_phys and their reference is
         * owned by that mapping; free_pagetable() releases them (plus the
         * whole ELF image).  The old code free_page()d them directly,
         * double-decrementing their refcount, and leaked the page table. */
        free_pagetable(pml4_phys);
        return -1;
    }

    /* FIXED (v4.5.2): R-03 — create_task() zero-fills task->name, which is
     * what made `ps` print "-" for launched programs.  Give the task a real
     * default here; exec_elf() overwrites it with the program's basename as
     * soon as this call returns. */
    if (t->name[0] == '\0') {
        strncpy(t->name, "user", sizeof(t->name) - 1);
        t->name[sizeof(t->name) - 1] = '\0';
    }

    /*
     * FIXED (v4.5.0): P0-3 — The task's kernel stack already contains
     * create_task()'s context_switch frame at t->rsp:
     *   [0..5] = 0 (r15, r14, r13, r12, rbx, rbp)
     *   [6]    = fn  (ret address for context_switch's ret)
     *
     * Previously this function pushed entry / USER_STACK_TOP / start_user
     * BELOW that frame, so context_switch popped them into r15/r14/r13
     * and then ret jumped to frame[3] = 0x0 (verified with a simulation
     * probe).  Instead, redirect the ret address to start_user and place
     * the two values it pops (stack top first, then entry) right after:
     *   [6] = start_user  (ret jumps here)
     *   [7] = USER_STACK_TOP  (popped into %rsi by start_user)
     *   [8] = entry           (popped into %rdi by start_user)
     * start_user then jumps to enter_user(entry, USER_STACK_TOP).
     */
    uint64_t *frame = (uint64_t *)t->rsp;
    extern void start_user(void);
    frame[6] = (uint64_t)(uintptr_t)start_user;
    frame[7] = (uint64_t)USER_STACK_TOP;
    frame[8] = (uint64_t)entry;

    t->cr3 = pml4_phys;
    /* FIXED (v4.6.0): RPT-§4.7/§6.1 — this task owns the address space;
     * task_free() is allowed to free it. */
    t->cr3_owned = 1;
    /* FIXED (v4.5.0): P0-2 — stack_phys holds the KERNEL stack page
     * (allocated by create_task, used to set cpu_data.kernel_stack on
     * syscall entry).  User stack pages now go to user_stack_phys
     * (page 1) and stack_phys2 (page 2), so the kernel stack page is
     * no longer clobbered and is finally freed at task exit. */
    t->user_stack_phys  = p1;
    t->stack_phys2      = p2;

    /* FIXED (v4.1.4): Reset signal handlers on exec (BUG 4.5).
     * POSIX requires caught signals to reset to SIG_DFL on exec. */
    extern void signal_reset_on_exec(struct task_struct *task);
    signal_reset_on_exec(t);

    /* FIXED (v4.1.4): Transfer VMAs from the calling task (current) to
     * the new task.  The VMAs were registered during elf_load_core for
     * each PT_LOAD segment.  This ensures the page fault handler can
     * validate lazy allocations.  (BUG 3.1)
     *
     * FIXED (v4.6.0): RPT-§6.3 — move the list under current->vma_lock
     * (the list is normally protected by that lock; an unsynchronised
     * pointer steal races with a concurrent page-fault/VMA update on the
     * same task's mm).  The new task is not yet runnable (preemption is
     * disabled around this whole hand-off), so only the source lock is
     * needed. */
    extern void vma_free_all(struct task_struct *task);
    spin_lock(&current->vma_lock);
    t->vm_areas = current->vm_areas;
    current->vm_areas = NULL;
    spin_unlock(&current->vma_lock);

    /* Register VMA for the user stack (if we allocated one) */
    if (p1 && p2 && user_stack == 0) {
        extern int vma_register(struct task_struct *task, uint64_t start, uint64_t end, uint64_t flags);
        uint64_t stack_base = USER_STACK_TOP - 2 * 4096;
        vma_register(t, stack_base, USER_STACK_TOP, VM_READ | VM_WRITE | VM_GROWSDOWN);
    }

    log_printf(LOG_LEVEL_INFO, "Created user task pid=%d entry=%p cr3=%p\n",
               t->pid, entry, (void *)(uintptr_t)pml4_phys);
    /* FIXED (v4.6.0): RPT-§6.3 — the hand-off is complete; the child may
     * now be scheduled. */
    preempt_enable();
    return t->pid;
}
