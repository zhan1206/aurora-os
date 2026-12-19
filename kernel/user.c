/*
 * user.c - User-space task creation (FIXED: resource leak on error)
 */
#include "user.h"
#include "sched.h"
#include "vfs.h"
#include "mem.h"
#include "include/log.h"
#include "pagetable.h"
#include "aslr.h"
#include <string.h>

/* FIXED (v4.10.1): EXEC-FRAME-RACE — this file no longer passes a
 * placeholder entry to create_task().  The task is created TASK_BLOCKED
 * (create_task(NULL)) and published only after its user frame, cr3 and VMAs
 * are complete, so the old user_trampoline() safety net (an endless hlt loop
 * a child could ret into if it ran too early) is not needed at all.  The
 * race that net was hiding used to lose a whole CPU on SMP; see the long
 * comment in create_user_task_from_entry(). */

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
     * FIXED (v4.10.1): EXEC-FRAME-RACE — the exec path must not publish the
     * child before its context frame is rewritten.
     *
     * create_task() with a non-NULL entry enqueues the task on its target
     * CPU's run queue and sends a reschedule IPI from inside the call.  On
     * SMP that CPU can switch to the child before the lines below rewrite
     * frame[6..8], its cr3 and its VMAs: the child then `ret`s into the
     * placeholder entry (the old user_trampoline(), now removed) and spins
     * in an hlt loop with interrupts still disabled.  That CPU never
     * services another IPI or timer tick again — it is lost for the rest of
     * the boot.  Observed exactly this way on -smp 4: roughly 1 in 4 boots
     * lost the CPU that pid 2 (the boot-time /hello exec) was placed on;
     * the symptom was the TLB shootdown message "CPU N never acknowledged a
     * full flush" repeating forever (the LIMITATIONS.md TLB-flush jitter),
     * and a QEMU monitor dump showed RIP=user_trampoline+9, RFLAGS.IF=0,
     * HLT=1.
     *
     * The v4.6.0 preempt_disable() below only stops preemption on *this*
     * CPU; it cannot stop another CPU from picking the task up.  The fix is
     * the same contract v4.10.0 gave fork(): create_task(NULL) returns a
     * TASK_BLOCKED task that is on no run queue, the frame is completed
     * here, and sched_start_task() publishes it as the last step.
     */
    preempt_disable();
    struct task_struct *t = create_task(NULL);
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
     * FIXED (v4.14.0): P0-3 - create_task() zero-fills the new task_struct,
     * so every task it produced started with euid == 0.  This entry point is
     * the one used by exec_elf_argv()/elf_load_pie()+sh_spawn(), and it never
     * copied the caller's credentials: a guest logging in and running
     * `exec /shell` therefore became full root.  Copy the complete
     * credential set from the creating task BEFORE the child is published
     * (sched_start_task() below is the first point at which it can run, so
     * it can never be scheduled with the zero-filled euid == 0).
     *
     * The kernel shell temporarily applies the logged-in session identity to
     * `current` (sh_cred_enter_session()/sh_cred_restore_session() in
     * shell.c): for guest sessions all three uid values, all three gid
     * values and fsuid/fsgid are 1000 and the capability sets are 0.  Thus
     * the child inherits a fully non-privileged identity - not merely a
     * non-zero euid with a saved uid of 0 that seteuid(0) could restore.
     * Boot-time callers (fs.c exec_elf("/hello")) run in the root bootstrap
     * context and keep inheriting uid 0 exactly as before.
     *
     * Deliberately NOT inherited (create_task() left them zeroed, so the
     * child starts clean): the seccomp filter, signal dispositions/pending
     * signals (signal_reset_on_exec() also runs below), the fd table and
     * spawn_stdin/spawn_stdout (only the explicit redirection hand-off
     * below installs descriptors), t_errno, exit state, pgid/session_id and
     * scheduling state.  NOTE: struct task_struct has no cap_inheritable
     * field (only cap_effective and cap_permitted) - those two are the
     * complete kernel capability state copied here.
     */
    if (current) {
        t->uid           = current->uid;
        t->euid          = current->euid;
        t->suid          = current->suid;
        t->gid           = current->gid;
        t->egid          = current->egid;
        t->sgid          = current->sgid;
        t->fsuid         = current->fsuid;
        t->fsgid         = current->fsgid;
        t->cap_effective = current->cap_effective;
        t->cap_permitted = current->cap_permitted;
        t->umask_value   = current->umask_value;
        int ng = current->ngroups;
        if (ng < 0) ng = 0;
        if (ng > 16) ng = 16;
        t->ngroups = ng;
        memcpy(t->groups, current->groups, sizeof(t->groups));
    }
    /* current->spawn_stdin/spawn_stdout are consumed below, never copied. */
    t->seccomp = NULL;
    t->sig     = NULL;

    /*
     * FIXED (v4.5.0): P0-3 — The task's kernel stack already contains
     * create_task()'s context_switch frame at t->rsp:
     *   [0..5] = 0 (r15, r14, r13, r12, rbx, rbp)
     *   [6]    = ret address for context_switch's ret.  For a fork child
     *            (create_task(NULL), which is what this path uses since
     *            v4.10.1) it holds &syscall_return_point; for a kernel
     *            task it holds the task entry.  It is overwritten here.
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
    extern void user_first_run(void);
    /* FIXED (v4.13.0): AUDIT-P1-8 — first run goes through the switch
     * finisher (sched_finish_switch) before start_user: `current` is no
     * longer published before context_switch(). */
    frame[6] = (uint64_t)(uintptr_t)user_first_run;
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

    /* FIXED (v4.13.0): AUDIT-P2-37 — apply pending redirection fds now,
     * while the task is still TASK_BLOCKED and unpublished. */
    if (current->spawn_stdin || current->spawn_stdout) {
        struct file *fi = current->spawn_stdin;
        struct file *fo = current->spawn_stdout;
        current->spawn_stdin = NULL;
        current->spawn_stdout = NULL;
        if (fi) {
            int fd = fd_file_install(t, fi);
            if (fd >= 0) { fd_dup2(t, fd, 0); fd_close(t, fd); }
            else vfs_close(fi);
        }
        if (fo) {
            int fd = fd_file_install(t, fo);
            if (fd >= 0) { fd_dup2(t, fd, 1); fd_close(t, fd); }
            else vfs_close(fo);
        }
    }

    log_printf(LOG_LEVEL_INFO, "Created user task pid=%d entry=%p cr3=%p\n",
               t->pid, entry, (void *)(uintptr_t)pml4_phys);
    /*
     * FIXED (v4.10.1): the hand-off is complete — NOW publish the task.
     * create_task(NULL) left it TASK_BLOCKED and off every run queue, so
     * this is the only point at which the child can start running; by here
     * its frame entry/cr3/VMAs/stack pages are all final.
     */
    sched_start_task(t);
    preempt_enable();
    return t->pid;
}
