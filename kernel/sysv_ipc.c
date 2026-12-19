/*
 * sysv_ipc.c - System V IPC subsystem (full implementation)
 *
 * Implements the three classic System V IPC mechanisms with a shared
 * resource model (key -> id, per-type id allocator, ipc_perm checks):
 *
 *   1. shared memory  — shmget / shmat / shmdt / shmctl
 *        Segments own their physical pages (alloc_page at shmget,
 *        freed at IPC_RMID when nattch drops to 0).  shmat maps those
 *        pages into the caller's address space via map_page() (which
 *        bumps the page ref_count); shmdt only clears the PTEs, never
 *        frees the pages.  A per-process attach list lets shmdt find
 *        the region by its address.
 *
 *   2. semaphores     — semget / semop / semctl
 *        Each set is an array of uint16 values.  semop atomically
 *        attempts a whole op batch; if it cannot succeed it blocks
 *        (unless IPC_NOWAIT) on a heap-allocated pending node, and is
 *        re-woken once another semop makes the batch satisfiable.
 *
 *   3. message queues — msgget / msgsnd / msgrcv / msgctl
 *        A FIFO of variable-size messages (long mtype + payload).
 *        msgrcv selects by type (0 = first, >0 = exact, <0 = lowest
 *        mtype <= -typ).  Senders block when the queue is full,
 *        receivers block when empty, unless IPC_NOWAIT.
 *
 * Concurrency: three independent MCS spinlocks (shm/sem/msg) guard the
 * three resource lists.  Blocking paths release the lock, set
 * TASK_BLOCKED, schedule(), then re-acquire and re-check.  Signal
 * wakeups are honoured via signal_would_deliver().
 *
 * Known limitation (documented, safe): SEM_UNDO is accepted and the
 * operation is applied, but no undo bookkeeping is maintained, so an
 * abnormal process exit does not auto-roll-back semaphore values.
 * Message queues support a single blocked sender and a single blocked
 * receiver (a full multi-waiter queue is future work).
 */

#include "syscall.h"           /* struct ipc_perm, struct sembuf, IPC_* */
#include "include/errno.h"
#include "include/userspace.h"  /* copy_from_user/copy_to_user + stac/clac */
#include "include/user_access.h"
#include "include/log.h"
#include "sysv_ipc.h"
#include "mem.h"
#include "pagetable.h"
#include "smp.h"               /* FIXED (v4.11.0): P0-5 — smp_tlb_shootdown_ex */
#include "aslr.h"              /* ASLR_MMAP_BASE / ASLR_MMAP_LIMIT */
#include "signal.h"
#include "perf.h"
#include <string.h>

/* ================================================================
 * Global resource tables
 * ================================================================ */

/* MCS lock word 0 == free, so static zero-init is a valid unlocked lock. */
static spinlock_t shm_lock = {0};
static spinlock_t sem_lock = {0};
static spinlock_t msg_lock = {0};

static struct shm_segment *shm_list = NULL;
static struct sem_array    *sem_list = NULL;
static struct msg_queue    *msg_list = NULL;
static struct shm_attach   *shm_attach_list = NULL;

static int next_shmid = 0;
static int next_semid = 0;
static int next_msqid = 0;

/* ================================================================
 * Permission check (POSIX ipc_perm semantics)
 * ================================================================ */

/*
 * requested is a bitmask over {4=read, 2=write}.  Owner bits match on
 * euid == uid || euid == cuid; group bits on egid == gid || cgid;
 * otherwise "other" bits.  euid==0 bypasses (root).
 */
static int ipc_check_perm(struct ipc_perm *perm, int requested) {
    if (current->euid == 0) return 0;
    uint16_t mode = perm->mode & 0777;
    int granted = mode & 07;                     /* other */
    if (current->euid == perm->uid || current->euid == perm->cuid)
        granted |= (mode >> 6) & 07;             /* owner */
    if (current->egid == perm->gid || current->egid == perm->cgid)
        granted |= (mode >> 3) & 07;             /* group */
    return (granted & requested) == requested ? 0 : -1;
}

static void ipc_perm_init(struct ipc_perm *perm, int key, int mode) {
    memset(perm, 0, sizeof(*perm));
    perm->key  = key;
    perm->uid  = current->euid;
    perm->gid  = current->egid;
    perm->cuid = current->euid;
    perm->cgid = current->egid;
    perm->mode = (uint16_t)(mode & 0777);
}

/* ================================================================
 * FIXED (v4.11.0): P0-5 closure — confirmed release of SHM page references.
 *
 * Every shmat() installs PTEs for the segment's pages and unmap_page() (in
 * shmdt / task exit / rollback) invalidates them, but unmap_page()'s
 * single-page TLB shootdown result is not visible to this file: the old code
 * dropped the page references unconditionally.  If that shootdown hit one of
 * the give-up paths (TLB mailbox busy / ACK timeout), a remote CPU may still
 * translate the old attach address to the page; once the last reference is
 * dropped (shm_release_segment after IPC_RMID / last detach) the page goes
 * back to the buddy allocator while that stale translation is live →
 * cross-process UAF.
 *
 * Same policy as syscall.c/swap.c: one full-flush broadcast (a superset of
 * every single-page invalidation) is issued and the references are dropped
 * only when every online CPU confirmed it.  When it cannot be confirmed the
 * references are deliberately LEAKED (rate-limited WARN) — a leak can never
 * be a UAF.  A single retry covers the transient give-up paths.
 *
 * NOTE: this helper is also used by shm_release_segment(), the only place a
 * segment page can actually reach ref_count 0 and be freed.  Held shm_lock is
 * not a problem: the TLB IPI handler takes no locks, and no IRQ-context path
 * acquires shm_lock.
 * ================================================================ */
static uint64_t shm_tlb_leaked_refs;   /* rate limit + diagnostics */

static int shm_tlb_full_flush_confirmed(struct tlb_flush_fail *fail) {
    memset(fail, 0, sizeof(*fail));
    if (smp_tlb_shootdown_ex(1, 0, fail) == 0) return 1;
    /* Give-up paths are transient; one more attempt with a fresh request. */
    memset(fail, 0, sizeof(*fail));
    return smp_tlb_shootdown_ex(1, 0, fail) == 0;
}

/* Drop one reference for each non-NULL page in @pages[].
 * The caller must have already unmapped the corresponding PTEs. */
static void shm_tlb_confirmed_putrefs(void *const *pages, uint32_t n,
                                      const char *where) {
    if (!pages || n == 0) return;

    struct tlb_flush_fail fail;
    if (shm_tlb_full_flush_confirmed(&fail)) {
        for (uint32_t i = 0; i < n; i++) {
            if (pages[i]) (void)page_ref_dec((uint64_t)(uintptr_t)pages[i]);
        }
        return;
    }

    uint32_t leaked = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (pages[i]) leaked++;
    }
    shm_tlb_leaked_refs += leaked;
    if (shm_tlb_leaked_refs <= 4 || (shm_tlb_leaked_refs & 0x3F) == 0) {
        log_printf(LOG_LEVEL_WARN,
                   "shm: TLB full flush unconfirmed (mask=0x%x) in %s; leaking "
                   "%u page ref(s) instead of freeing them below a live remote "
                   "translation (total leaked=%llu)\n",
                   (unsigned)fail.mask, where ? where : "shm",
                   (unsigned)leaked, (unsigned long long)shm_tlb_leaked_refs);
    }
}

/* ================================================================
 * Shared memory
 * ================================================================ */

/* Free a segment's physical pages and unlink+free the struct.  Caller
 * must hold shm_lock.
 *
 * FIXED (v4.6.0): RPT-§4.5/§7.2 — each segment page was allocated with
 * page_ref == 1 for the segment itself; every shmat() mapping takes an
 * additional page_ref_inc() (and every shmdt/exit a page_ref_dec()).  The
 * segment's own reference is dropped here through page_ref_dec() instead
 * of free_page(): a page that a forked child still maps keeps its mapping
 * reference and is only returned to the buddy allocator when the last
 * reference goes away (the old free_page() here destroyed pages that were
 * still mapped by a child → cross-process memory corruption). */
static void shm_release_segment(struct shm_segment *seg) {
    struct shm_segment **pp = &shm_list;
    while (*pp && *pp != seg) pp = &(*pp)->next;
    if (*pp) *pp = seg->next;

    if (seg->pages) {
        /* FIXED (v4.11.0): P0-5 closure — a concurrently detached attach may
         * have hit an unconfirmed TLB shootdown, in which case its mapping
         * reference was deliberately leaked (see shm_tlb_confirmed_putrefs).
         * Releasing the segment's own references only after a confirmed
         * full flush keeps the "no freed page below a live remote
         * translation" invariant here as well. */
        shm_tlb_confirmed_putrefs(seg->pages, seg->num_pages,
                                  "shm_release_segment");
        kfree(seg->pages);
    }
    kfree(seg);
}

long sys_shmget(int key, size_t size, int shmflg) {
    int create = shmflg & IPC_CREAT;
    int excl   = shmflg & IPC_EXCL;
    /* FIXED (v4.6.0): RPT-§7.2 — IPC_PRIVATE (key 0) must ALWAYS create a
     * new object; the old lookup matched any other private segment (key 0)
     * and returned it, silently sharing one segment between unrelated
     * processes. */
    int priv = (key == IPC_PRIVATE);

    spin_lock(&shm_lock);

    struct shm_segment *seg = NULL;
    if (!priv) {
        for (seg = shm_list; seg; seg = seg->next)
            if (seg->key == key && !seg->deleted) break;
    }

    if (seg) {
        /* Existing segment */
        if (create && excl) { spin_unlock(&shm_lock); current->t_errno = EEXIST; return -1; }
        if (ipc_check_perm(&seg->perm, 6) != 0) { spin_unlock(&shm_lock); current->t_errno = EACCES; return -1; }
        if (size && size > seg->size) { spin_unlock(&shm_lock); current->t_errno = EINVAL; return -1; }
        int id = seg->id;
        spin_unlock(&shm_lock);
        return id;
    }

    if (!create) { spin_unlock(&shm_lock); current->t_errno = ENOENT; return -1; }
    if (size == 0 || size > SYSV_SHM_MAX_BYTES) {
        spin_unlock(&shm_lock); current->t_errno = EINVAL; return -1;
    }

    uint32_t npages = (uint32_t)((size + PAGE_SIZE - 1) / PAGE_SIZE);

    struct shm_segment *nseg = kmalloc(sizeof(*nseg));
    if (!nseg) { spin_unlock(&shm_lock); current->t_errno = ENOMEM; return -1; }
    memset(nseg, 0, sizeof(*nseg));

    nseg->pages = kmalloc(npages * sizeof(void *));
    if (!nseg->pages) { kfree(nseg); spin_unlock(&shm_lock); current->t_errno = ENOMEM; return -1; }

    uint32_t i;
    for (i = 0; i < npages; i++) {
        nseg->pages[i] = alloc_page();
        if (!nseg->pages[i]) break;
        memset(nseg->pages[i], 0, PAGE_SIZE);
    }
    if (i < npages) {
        for (uint32_t j = 0; j < i; j++) free_page(nseg->pages[j]);
        kfree(nseg->pages);
        kfree(nseg);
        spin_unlock(&shm_lock);
        current->t_errno = ENOMEM;
        return -1;
    }

    nseg->id        = next_shmid++;
    nseg->key       = key;
    nseg->size      = (size_t)npages * PAGE_SIZE;
    nseg->num_pages = npages;
    nseg->nattch    = 0;
    nseg->shm_cpid  = current->pid;
    nseg->ctime     = perf.uptime_ticks;
    ipc_perm_init(&nseg->perm, key, shmflg);

    nseg->next = shm_list;
    shm_list = nseg;

    int id = nseg->id;
    spin_unlock(&shm_lock);
    return id;
}

long sys_shmat(int shmid, const void *shmaddr, int shmflg) {
    spin_lock(&shm_lock);

    struct shm_segment *seg;
    for (seg = shm_list; seg; seg = seg->next)
        if (seg->id == shmid && !seg->deleted) break;
    if (!seg) { spin_unlock(&shm_lock); current->t_errno = EINVAL; return -1; }

    int rdonly = (shmflg & SHM_RDONLY) != 0;
    if (ipc_check_perm(&seg->perm, rdonly ? 4 : 6) != 0) {
        spin_unlock(&shm_lock); current->t_errno = EACCES; return -1;
    }

    uint32_t npages = seg->num_pages;

    /* Resolve the target address: NULL (or SHM_RND -> page-down) lets
     * the kernel choose from mmap_base; otherwise use the hint. */
    uint64_t map_va;
    if (shmaddr) {
        map_va = (uint64_t)(uintptr_t)shmaddr;
        if (shmflg & SHM_RND) map_va &= ~(uint64_t)(PAGE_SIZE - 1);
        if (map_va == 0 || (map_va & (PAGE_SIZE - 1))) {
            spin_unlock(&shm_lock); current->t_errno = EINVAL; return -1;
        }
        /* FIXED (v4.13.0): AUDIT-P2-8 — an explicit shmaddr that overlapped
         * an existing mapping silently overwrote it (including the signal
         * trampoline / stack / heap).  POSIX requires EINVAL. */
        {
            uint64_t end = map_va + (uint64_t)npages * PAGE_SIZE;
            int overlap = 0;
            if (end < map_va) overlap = 1;
            else {
                spin_lock((spinlock_t *)&current->vma_lock);
                for (struct vm_area *v = current->vm_areas; v; v = v->next) {
                    if (v->vm_start < end && v->vm_end > map_va) { overlap = 1; break; }
                }
                spin_unlock((spinlock_t *)&current->vma_lock);
            }
            if (overlap) {
                spin_unlock(&shm_lock); current->t_errno = EINVAL; return -1;
            }
        }
    } else {
        /* FIXED (v4.7.0): the default address is the same mmap region
         * sys_mmap() uses (ASLR_MMAP_BASE, well below the stack) and the
         * range is checked against the task's VMAs.  The hard-coded
         * 0x7F0000000000 duplicate was the old top-of-window base; once
         * sys_mmap() started at ASLR_MMAP_BASE, attaching a segment here
         * pushed current->mmap_base ABOVE the region limit and every
         * later mmap failed with ENOMEM ("swap: mmap anonymous page"). */
        if (current->mmap_base == 0) current->mmap_base = ASLR_MMAP_BASE;
        map_va = vma_find_gap(current, current->mmap_base,
                              (uint64_t)npages * PAGE_SIZE,
                              ASLR_MMAP_LIMIT);
        if (map_va == 0) {
            spin_unlock(&shm_lock);
            current->t_errno = ENOMEM;
            return -1;
        }
        current->mmap_base = map_va + (uint64_t)npages * PAGE_SIZE;
    }
    if (map_va + (uint64_t)npages * PAGE_SIZE < map_va ||
        map_va + (uint64_t)npages * PAGE_SIZE > 0x00007FFFFFFFFFFFULL) {
        spin_unlock(&shm_lock); current->t_errno = ENOMEM; return -1;
    }

    /* Map the segment's physical pages into the caller's address space.
     * FIXED (v4.6.0): RPT-§4.5/§7.2 — every mapping takes a reference; a
     * partial failure rolls the reference/mapping changes back. */
    uint64_t pte_flags = PTE_USER | (rdonly ? 0 : PTE_RW);
    uint32_t i;
    for (i = 0; i < npages; i++) {
        if (map_page(current->cr3, map_va + (uint64_t)i * PAGE_SIZE,
                     (uint64_t)(uintptr_t)seg->pages[i], pte_flags) != 0) {
            /*
             * FIXED (v4.7.6): no page_ref_dec here.
             *
             * map_page() does not take a reference (the attach takes one per
             * page only AFTER the loop succeeds), so the rollback decremented
             * references that were never incremented — underflowing the
             * segment's page refcount and freeing it while other processes
             * still mapped it (cross-process UAF; audit v4.7.5 P1).
             * Unmapping is all that is required for the pages we installed.
             */
            for (uint32_t j = 0; j < i; j++) {
                unmap_page(current->cr3, map_va + (uint64_t)j * PAGE_SIZE);
            }
            spin_unlock(&shm_lock);
            current->t_errno = ENOMEM;
            return -1;
        }
        /* Successful mappings below are committed only after the loop,
         * so record the intended increments and apply them at the end. */
    }
    for (uint32_t k = 0; k < npages; k++)
        (void)page_ref_inc((uint64_t)(uintptr_t)seg->pages[k]);

    /* Register a VMA for the range (page-fault / fork / exit accounting).
     * VM_SHM marks it as shared memory so the swap subsystem skips it. */
    uint64_t vma_flags = VM_READ | (rdonly ? 0 : VM_WRITE) | VM_SHM;
    vma_register(current, map_va, map_va + (uint64_t)npages * PAGE_SIZE, vma_flags);

    /* Record the attach so shmdt can locate the region by address. */
    struct shm_attach *att = kmalloc(sizeof(*att));
    if (!att) {
        /* FIXED (v4.6.0): RPT-§7.2 — the old code kept the mapping and
         * counted nattch even when the attach record could not be
         * allocated: shmdt could never find it, so nattch stayed >0 and the
         * segment (with its pages) leaked forever.  Roll the mapping back. */
        for (uint32_t j = 0; j < npages; j++) {
            unmap_page(current->cr3, map_va + (uint64_t)j * PAGE_SIZE);
        }
        /* FIXED (v4.11.0): P0-5 closure — the loop above installed and then
         * unmapped these PTEs, so the TLB invalidation must be confirmed
         * before the references taken at line ~342 are dropped. */
        shm_tlb_confirmed_putrefs(seg->pages, npages, "shmat rollback");
        spin_unlock(&shm_lock);
        current->t_errno = ENOMEM;
        return -1;
    }
    att->task = current;
    att->seg  = seg;
    att->va   = map_va;
    att->num_pages = npages;
    att->next = shm_attach_list;
    shm_attach_list = att;

    seg->nattch++;
    seg->shm_lpid = current->pid;
    seg->atime = perf.uptime_ticks;

    spin_unlock(&shm_lock);
    return (long)map_va;
}

/* Unmap an attach and free its accounting.  Caller holds shm_lock.
 * Returns 1 when this call dropped the segment's last attach reference
 * (nattch went 1 -> 0), 0 otherwise.
 *
 * FIXED (v4.14.0): P1-3 (same pattern as sysv_ipc_exit) — att->seg is
 * expected to be non-NULL, but the old code mixed `att->seg &&` guards
 * with an unconditional att->seg->nattch--.  Guard every segment access
 * consistently and only report a real 1 -> 0 transition; a count that is
 * already zero is not proof that this record was the last owner. */
static int shm_detach(struct shm_attach *att, struct shm_attach *prev) {
    struct shm_segment *seg = att->seg;
    for (uint32_t i = 0; i < att->num_pages; i++) {
        unmap_page(att->task->cr3, att->va + (uint64_t)i * PAGE_SIZE);
    }
    /* FIXED (v4.6.0): RPT-§4.5/§5.2 — drop the mapping references; the
     * segment keeps its own reference until shm_release_segment().
     * FIXED (v4.11.0): P0-5 closure — only after the unmaps above have been
     * confirmed on every CPU; otherwise the references are leaked on purpose
     * (a leak can never be a UAF). */
    if (seg && seg->pages)
        shm_tlb_confirmed_putrefs(seg->pages, att->num_pages, "shmdt");

    /* Unlink the exact VMA for this attach. */
    spin_lock(&att->task->vma_lock);
    struct vm_area *v = att->task->vm_areas, *vp = NULL;
    while (v && v->vm_start != att->va) { vp = v; v = v->next; }
    if (v) {
        if (vp) vp->next = v->next; else att->task->vm_areas = v->next;
        kfree(v);
    }
    spin_unlock(&att->task->vma_lock);

    int last = 0;
    if (seg) {
        if (seg->nattch > 0) {
            seg->nattch--;
            last = (seg->nattch == 0);
        } else {
            log_printf(LOG_LEVEL_WARN,
                       "shmdt: segment %d nattch already zero (attach %p)\n",
                       seg->id, (void *)att);
        }
        seg->dtime = perf.uptime_ticks;
    } else {
        log_printf(LOG_LEVEL_WARN, "shmdt: attach %p has no segment\n",
                   (void *)att);
    }

    if (prev) prev->next = att->next; else shm_attach_list = att->next;
    kfree(att);
    return last;
}

long sys_shmdt(const void *shmaddr) {
    spin_lock(&shm_lock);
    struct shm_attach *prev = NULL, *att = shm_attach_list;
    while (att) {
        if (att->task == current && att->va == (uint64_t)(uintptr_t)shmaddr)
            break;
        prev = att;
        att = att->next;
    }
    if (!att) { spin_unlock(&shm_lock); current->t_errno = EINVAL; return -1; }

    struct shm_segment *seg = att->seg;
    int last = shm_detach(att, prev);
    if (seg && last && seg->deleted)
        shm_release_segment(seg);

    spin_unlock(&shm_lock);
    return 0;
}

long sys_shmctl(int shmid, int cmd, void *buf) {
    spin_lock(&shm_lock);
    struct shm_segment *seg;
    /* FIXED (v4.11.0): P2-23 — do not resolve a segment already marked
     * IPC_RMID.  shmat()/shmdt() filtered `deleted`, shmctl() did not, so
     * IPC_STAT/IPC_SET and a second IPC_RMID could still operate on a
     * destroyed id (and stat it as if it were live). */
    for (seg = shm_list; seg; seg = seg->next)
        if (seg->id == shmid && !seg->deleted) break;
    if (!seg) { spin_unlock(&shm_lock); current->t_errno = EINVAL; return -1; }

    switch (cmd) {
    case IPC_STAT: {
        struct shmid_ds ds;
        memset(&ds, 0, sizeof(ds));
        ds.shm_perm    = seg->perm;
        ds.shm_segsz   = seg->size;
        ds.shm_atime   = seg->atime;
        ds.shm_dtime   = seg->dtime;
        ds.shm_ctime   = seg->ctime;
        ds.shm_cpid    = seg->shm_cpid;
        ds.shm_lpid    = seg->shm_lpid;
        ds.shm_nattch  = seg->nattch;
        spin_unlock(&shm_lock);
        if (!buf) { current->t_errno = EFAULT; return -1; }
        if (safe_copy_to_user(buf, &ds, sizeof(ds)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
        return 0;
    }
    case IPC_SET: {
        if (current->euid != seg->perm.uid && current->euid != seg->perm.cuid &&
            current->euid != 0) {
            spin_unlock(&shm_lock); current->t_errno = EPERM; return -1;
        }
        struct ipc_perm p;
        if (!buf) { spin_unlock(&shm_lock); current->t_errno = EFAULT; return -1; }
        if (safe_copy_from_user(&p, buf, sizeof(p)) != 0) {
            spin_unlock(&shm_lock); current->t_errno = EFAULT; return -1;
        }
        seg->perm.uid  = p.uid;
        seg->perm.gid  = p.gid;
        seg->perm.mode = p.mode & 0777;
        seg->ctime = perf.uptime_ticks;
        spin_unlock(&shm_lock);
        return 0;
    }
    case IPC_RMID: {
        if (current->euid != seg->perm.uid && current->euid != seg->perm.cuid &&
            current->euid != 0) {
            spin_unlock(&shm_lock); current->t_errno = EPERM; return -1;
        }
        seg->deleted = 1;
        if (seg->nattch == 0)
            shm_release_segment(seg);
        spin_unlock(&shm_lock);
        return 0;
    }
    default:
        spin_unlock(&shm_lock);
        current->t_errno = EINVAL;
        return -1;
    }
}

/* Called from do_exit_current(): drop all of the task's shm attaches so
 * nattch stays accurate and pending IPC_RMID segments are reclaimed.
 * Must clear the PTEs here so the later free_pagetable() walk in
 * task_free() does not re-process (and double-free) the shared pages. */
void sysv_ipc_exit(struct task_struct *t) {
    if (!t) return;
    spin_lock(&shm_lock);
    struct shm_attach *prev = NULL, *att = shm_attach_list;
    while (att) {
        struct shm_attach *next = att->next;
        if (att->task == t) {
            struct shm_segment *seg = att->seg;
            int last = 0;
            /* Clear the caller's PTEs only; the physical pages belong to
             * the segment and are freed at shm_release_segment().
             * FIXED (v4.6.0): RPT-§4.5 — release the mapping reference of
             * each page as the PTE goes away (forked children that still
             * map the page keep their own reference). */
            for (uint32_t i = 0; i < att->num_pages; i++) {
                unmap_page(t->cr3, att->va + (uint64_t)i * PAGE_SIZE);
            }
            /* FIXED (v4.11.0): P0-5 closure — same policy as shm_detach(). */
            /* FIXED (v4.14.0): P1-3 — seg used to be NULL-checked only for
             * the page-reference drop and then dereferenced unconditionally
             * by seg->nattch--.  Keep ALL segment access under one null
             * check: a NULL/corrupt attach still has its PTEs unmapped and
             * its record unlinked and freed, but it cannot write nattch or
             * trigger a segment release. */
            if (seg) {
                if (seg->pages)
                    shm_tlb_confirmed_putrefs(seg->pages, att->num_pages,
                                              "exit");
                if (seg->nattch > 0) {
                    seg->nattch--;
                    last = (seg->nattch == 0);
                } else {
                    log_printf(LOG_LEVEL_WARN,
                               "sysv_ipc_exit: segment %d nattch already zero "
                               "(attach %p)\n", seg->id, (void *)att);
                }
                seg->dtime = perf.uptime_ticks;
            } else {
                log_printf(LOG_LEVEL_WARN,
                           "sysv_ipc_exit: attach %p has no segment\n",
                           (void *)att);
            }
            if (prev) prev->next = next; else shm_attach_list = next;
            kfree(att);
            /* Only release on a real 1 -> 0 transition: if nattch was
             * already zero, other attach records may still reference the
             * segment and freeing it here would be a UAF. */
            if (seg && last && seg->deleted)
                shm_release_segment(seg);
        } else {
            prev = att;
        }
        att = next;
    }
    spin_unlock(&shm_lock);
}

/* ================================================================
 * Semaphores
 * ================================================================ */

static struct sem_array *sem_find(int semid) {
    struct sem_array *arr;
    for (arr = sem_list; arr; arr = arr->next)
        if (arr->id == semid && !arr->deleted) return arr;
    return NULL;
}

/*
 * FIXED (v4.6.0): RPT-§7.2 — semop batch validation must consider the
 * CUMULATIVE effect of all operations in the same batch on the same
 * semaphore.  The old check validated each op against the unchanged value:
 *   val=5, ops { -5, -5 }  → each item passed individually, then the
 *   uint16 arithmetic wrapped to 65531 and the semaphore semantics were
 *   inverted.  Positive ops are also bounded by SEMVMX now.
 */
static int sem_batch_ok(struct sem_array *arr, struct sembuf *sops, uint32_t nsops) {
    for (uint32_t i = 0; i < nsops; i++) {
        uint32_t num = sops[i].sem_num;
        if (num >= arr->nsems) return 0;
        int32_t cur = (int32_t)arr->vals[num];
        for (uint32_t j = 0; j < i; j++)
            if (sops[j].sem_num == num) cur += sops[j].sem_op;
        int16_t op = sops[i].sem_op;
        if (op < 0 && cur + op < 0) return 0;
        if (op == 0 && cur != 0) return 0;
        if (op > 0 && cur + op > SEMVMX) return 0;
    }
    return 1;
}

static void sem_do_ops(struct sem_array *arr, struct sembuf *sops, uint32_t nsops) {
    for (uint32_t i = 0; i < nsops; i++) {
        int32_t v = (int32_t)arr->vals[sops[i].sem_num] + sops[i].sem_op;
        /* Defensive clamp: sem_batch_ok() guarantees this range already, but
         * the stored value must never wrap even if a caller slips past. */
        if (v < 0) v = 0;
        if (v > SEMVMX) v = SEMVMX;
        arr->vals[sops[i].sem_num] = (uint16_t)v;
    }
}

static void sem_remove_pending(struct sem_array *arr, struct sem_pending *pend) {
    struct sem_pending **pp = &arr->pending;
    while (*pp) {
        if (*pp == pend) { *pp = pend->next; pend->queued = 0; return; }
        pp = &(*pp)->next;
    }
}

static void sem_wake_satisfied(struct sem_array *arr) {
    struct sem_pending *p = arr->pending;
    while (p) {
        if (p->task->state == TASK_BLOCKED && sem_batch_ok(arr, p->sops, p->nsops))
            task_wakeup(p->task);
        p = p->next;
    }
}

/* Unlink a (deleted) array from the global list; caller holds sem_lock. */
static void sem_unlink(struct sem_array *arr) {
    struct sem_array **pp = &sem_list;
    while (*pp && *pp != arr) pp = &(*pp)->next;
    if (*pp) *pp = arr->next;
}

static int sem_has_nowait(struct sembuf *sops, uint32_t nsops) {
    for (uint32_t i = 0; i < nsops; i++)
        if (sops[i].sem_flg & IPC_NOWAIT) return 1;
    return 0;
}

long sys_semget(int key, int nsems, int semflg) {
    int create = semflg & IPC_CREAT;
    int excl   = semflg & IPC_EXCL;
    /* FIXED (v4.6.0): RPT-§7.2 — IPC_PRIVATE always creates a new set. */
    int priv = (key == IPC_PRIVATE);

    spin_lock(&sem_lock);
    struct sem_array *arr = NULL;
    if (!priv) {
        for (arr = sem_list; arr; arr = arr->next)
            if (arr->key == key && !arr->deleted) break;
    }

    if (arr) {
        if (create && excl) { spin_unlock(&sem_lock); current->t_errno = EEXIST; return -1; }
        if (ipc_check_perm(&arr->perm, 6) != 0) { spin_unlock(&sem_lock); current->t_errno = EACCES; return -1; }
        if (nsems > (int)arr->nsems) { spin_unlock(&sem_lock); current->t_errno = EINVAL; return -1; }
        int id = arr->id;
        spin_unlock(&sem_lock);
        return id;
    }

    if (!create) { spin_unlock(&sem_lock); current->t_errno = ENOENT; return -1; }
    if (nsems <= 0 || (uint32_t)nsems > SYSV_SEM_NSEMS_MAX) {
        spin_unlock(&sem_lock); current->t_errno = EINVAL; return -1;
    }

    struct sem_array *narr = kmalloc(sizeof(*narr));
    if (!narr) { spin_unlock(&sem_lock); current->t_errno = ENOMEM; return -1; }
    memset(narr, 0, sizeof(*narr));

    narr->vals = kmalloc((uint32_t)nsems * sizeof(uint16_t));
    if (!narr->vals) { kfree(narr); spin_unlock(&sem_lock); current->t_errno = ENOMEM; return -1; }
    memset(narr->vals, 0, (uint32_t)nsems * sizeof(uint16_t));

    narr->id    = next_semid++;
    narr->key   = key;
    narr->nsems = (uint32_t)nsems;
    narr->ctime = perf.uptime_ticks;
    ipc_perm_init(&narr->perm, key, semflg);

    narr->next = sem_list;
    sem_list = narr;

    int id = narr->id;
    spin_unlock(&sem_lock);
    return id;
}

long sys_semop(int semid, void *sops, unsigned nsops) {
    /* FIXED (v4.6.0): RPT-§7.2 — POSIX: a zero-length batch is EINVAL
     * (the old code returned success). */
    if (nsops == 0) { current->t_errno = EINVAL; return -1; }
    if (nsops > SYSV_SEMOP_MAX) { current->t_errno = E2BIG; return -1; }

    struct sembuf *kbuf = kmalloc((size_t)nsops * sizeof(struct sembuf));
    if (!kbuf) { current->t_errno = ENOMEM; return -1; }
    if (!sops) { kfree(kbuf); current->t_errno = EFAULT; return -1; }
    if (safe_copy_from_user(kbuf, sops, (size_t)nsops * sizeof(struct sembuf)) != 0) {
        kfree(kbuf); current->t_errno = EFAULT; return -1;
    }

    struct sem_pending pend;
    pend.task  = current;
    pend.sops  = kbuf;
    pend.nsops = (uint32_t)nsops;
    pend.next  = NULL;
    pend.queued = 0;

    /*
     * FIXED (v4.6.0): RPT-§7.2 — the set is looked up again after every
     * wakeup and the waiter node is unlinked under the lock before the
     * re-check.  semctl(IPC_RMID) now wakes all waiters and frees the set,
     * so the old code's stale `arr` pointer (and its pending-node unlink)
     * would have been a use-after-free; the waiter now observes EIDRM.
     */
    for (;;) {
        spin_lock(&sem_lock);
        struct sem_array *arr = sem_find(semid);
        if (!arr) {
            spin_unlock(&sem_lock);
            kfree(kbuf);
            current->t_errno = EIDRM;
            return -1;
        }

        /* Write (non-zero) ops need write perm; zero-test ops need read. */
        int need = 0;
        int bad = 0;
        for (unsigned i = 0; i < nsops; i++) {
            if (kbuf[i].sem_op != 0) need |= 2;
            else need |= 4;
            if (kbuf[i].sem_num >= arr->nsems) { bad = 1; break; }
        }
        if (bad || ipc_check_perm(&arr->perm, need) != 0) {
            spin_unlock(&sem_lock);
            kfree(kbuf);
            current->t_errno = bad ? EINVAL : EACCES;
            return -1;
        }

        if (sem_batch_ok(arr, kbuf, (uint32_t)nsops)) {
            sem_do_ops(arr, kbuf, (uint32_t)nsops);
            if (pend.queued) sem_remove_pending(arr, &pend);
            arr->otime = perf.uptime_ticks;
            sem_wake_satisfied(arr);
            spin_unlock(&sem_lock);
            kfree(kbuf);
            return 0;
        }

        if (sem_has_nowait(kbuf, (uint32_t)nsops)) {
            if (pend.queued) sem_remove_pending(arr, &pend);
            spin_unlock(&sem_lock);
            kfree(kbuf);
            current->t_errno = EAGAIN;
            return -1;
        }

        /* Block.  pend lives on the kernel stack of this syscall; the
         * task cannot run elsewhere until woken, so the pointer stays
         * valid while it is queued.  The +BLOCKED transition and the
         * ready-tree removal are atomic under rq->lock. */
        pend.next = arr->pending;
        arr->pending = &pend;
        pend.queued = 1;
        task_block_current();
        spin_unlock(&sem_lock);

        schedule();

        /* Woken: re-acquire, unlink ourselves (the RMID path may already
         * have) and re-evaluate against a fresh lookup. */
        spin_lock(&sem_lock);
        arr = sem_find(semid);
        if (arr) {
            if (pend.queued) sem_remove_pending(arr, &pend);
        } else {
            pend.queued = 0;
        }
        int gone = (arr == NULL);
        int sig = signal_would_deliver(current);
        spin_unlock(&sem_lock);

        if (gone) {
            kfree(kbuf);
            current->t_errno = EIDRM;
            return -1;
        }
        if (sig) {
            kfree(kbuf);
            current->t_errno = EINTR;
            return -1;
        }
    }
}

long sys_semctl(int semid, int semnum, int cmd, unsigned long arg) {
    spin_lock(&sem_lock);
    struct sem_array *arr = sem_find(semid);
    if (!arr) { spin_unlock(&sem_lock); current->t_errno = EINVAL; return -1; }

    switch (cmd) {
    case IPC_STAT: {
        struct semid_ds ds;
        memset(&ds, 0, sizeof(ds));
        ds.sem_perm  = arr->perm;
        ds.sem_otime = arr->otime;
        ds.sem_ctime = arr->ctime;
        ds.sem_nsems = arr->nsems;
        spin_unlock(&sem_lock);
        if (safe_copy_to_user((void *)arg, &ds, sizeof(ds)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
        return 0;
    }
    case IPC_SET: {
        if (current->euid != arr->perm.uid && current->euid != arr->perm.cuid &&
            current->euid != 0) {
            spin_unlock(&sem_lock); current->t_errno = EPERM; return -1;
        }
        struct ipc_perm p;
        if (safe_copy_from_user(&p, (void *)arg, sizeof(p)) != 0) {
            spin_unlock(&sem_lock); current->t_errno = EFAULT; return -1;
        }
        arr->perm.uid  = p.uid;
        arr->perm.gid  = p.gid;
        arr->perm.mode = p.mode & 0777;
        arr->ctime = perf.uptime_ticks;
        spin_unlock(&sem_lock);
        return 0;
    }
    case IPC_RMID:
        if (current->euid != arr->perm.uid && current->euid != arr->perm.cuid &&
            current->euid != 0) {
            spin_unlock(&sem_lock); current->t_errno = EPERM; return -1;
        }
        /* FIXED (v4.6.0): RPT-§7.2 — semctl(IPC_RMID) used to set the
         * deleted flag and return without waking anyone: every blocked
         * semop stayed asleep forever on a set that would never change
         * again (and its stack-allocated pending node stayed linked, so the
         * sem_array could never be released).  Now: unlink the set from the
         * lookup list (new semops get EIDRM), wake and unlink every waiter,
         * then free the set.  A woken waiter re-looks the set up by id,
         * finds nothing and returns EIDRM; it never touches the freed
         * memory (its own pending node is on its own stack). */
        arr->deleted = 1;
        sem_unlink(arr);
        {
            struct sem_pending *p = arr->pending;
            arr->pending = NULL;
            while (p) {
                struct sem_pending *nextp = p->next;
                p->next = NULL;
                p->queued = 0;
                task_wakeup(p->task);
                p = nextp;
            }
        }
        spin_unlock(&sem_lock);
        kfree(arr->vals);
        kfree(arr);
        return 0;

    case GETVAL:
    case SETVAL:
    case GETPID:
    case GETNCNT:
    case GETZCNT:
        if (semnum < 0 || (uint32_t)semnum >= arr->nsems) {
            spin_unlock(&sem_lock); current->t_errno = EINVAL; return -1;
        }
        /* FIXED (v4.6.0): RPT-§7.2 — the read-only GET* commands had no
         * permission check while SETVAL/SETALL did. */
        if (cmd != SETVAL && ipc_check_perm(&arr->perm, 4) != 0) {
            spin_unlock(&sem_lock); current->t_errno = EACCES; return -1;
        }
        if (cmd == SETVAL) {
            if (ipc_check_perm(&arr->perm, 2) != 0) {
                spin_unlock(&sem_lock); current->t_errno = EACCES; return -1;
            }
            if ((int)arg < 0 || (int)arg > SEMVMX) {
                spin_unlock(&sem_lock); current->t_errno = ERANGE; return -1;
            }
            arr->vals[semnum] = (uint16_t)arg;
            arr->ctime = perf.uptime_ticks;
            spin_unlock(&sem_lock);
            return 0;
        }
        if (cmd == GETVAL) { int v = arr->vals[semnum]; spin_unlock(&sem_lock); return v; }
        if (cmd == GETPID) { spin_unlock(&sem_lock); return 0; }  /* no per-sem pid tracked */
        /* GETNCNT / GETZCNT: count blocked ops waiting on this sem */
        {
            int ncnt = 0, zcnt = 0;
            struct sem_pending *p = arr->pending;
            while (p) {
                for (uint32_t i = 0; i < p->nsops; i++)
                    if (p->sops[i].sem_num == (uint32_t)semnum) {
                        if (p->sops[i].sem_op < 0) ncnt++;
                        else if (p->sops[i].sem_op == 0) zcnt++;
                    }
                p = p->next;
            }
            spin_unlock(&sem_lock);
            return (cmd == GETNCNT) ? ncnt : zcnt;
        }

    case GETALL: {
        /* FIXED (v4.6.0): RPT-§7.2 — the old code dropped sem_lock and then
         * read arr->vals (the array can be freed by a concurrent IPC_RMID →
         * use-after-free); snapshot under the lock, copy out after unlock.
         * Also enforce the read permission. */
        if (ipc_check_perm(&arr->perm, 4) != 0) {
            spin_unlock(&sem_lock); current->t_errno = EACCES; return -1;
        }
        uint16_t *snap = kmalloc(arr->nsems * sizeof(uint16_t));
        if (!snap) { spin_unlock(&sem_lock); current->t_errno = ENOMEM; return -1; }
        memcpy(snap, arr->vals, arr->nsems * sizeof(uint16_t));
        uint32_t nsems = arr->nsems;
        spin_unlock(&sem_lock);
        int rc = safe_copy_to_user((void *)arg, snap, nsems * sizeof(uint16_t));
        kfree(snap);
        if (rc != 0) {
            current->t_errno = EFAULT; return -1;
        }
        return 0;
    }
    case SETALL: {
        if (ipc_check_perm(&arr->perm, 2) != 0) {
            spin_unlock(&sem_lock); current->t_errno = EACCES; return -1;
        }
        uint16_t *tmp = kmalloc(arr->nsems * sizeof(uint16_t));
        if (!tmp) { spin_unlock(&sem_lock); current->t_errno = ENOMEM; return -1; }
        if (safe_copy_from_user(tmp, (void *)arg, arr->nsems * sizeof(uint16_t)) != 0) {
            kfree(tmp); spin_unlock(&sem_lock); current->t_errno = EFAULT; return -1;
        }
        for (uint32_t i = 0; i < arr->nsems; i++)
            if (tmp[i] > SEMVMX) { kfree(tmp); spin_unlock(&sem_lock); current->t_errno = ERANGE; return -1; }
        memcpy(arr->vals, tmp, arr->nsems * sizeof(uint16_t));
        kfree(tmp);
        arr->ctime = perf.uptime_ticks;
        spin_unlock(&sem_lock);
        return 0;
    }
    default:
        spin_unlock(&sem_lock);
        current->t_errno = EINVAL;
        return -1;
    }
}

/* ================================================================
 * Message queues
 * ================================================================ */

static struct msg_queue *msg_find(int msqid) {
    struct msg_queue *q;
    for (q = msg_list; q; q = q->next)
        if (q->id == msqid && !q->deleted) return q;
    return NULL;
}

static struct msg_node *msg_select(struct msg_queue *q, long msgtyp) {
    if (msgtyp == 0) return q->messages;
    if (msgtyp > 0) {
        for (struct msg_node *n = q->messages; n; n = n->next)
            if (n->mtype == msgtyp) return n;
        return NULL;
    }
    /* msgtyp < 0: lowest mtype <= -msgtyp */
    struct msg_node *best = NULL;
    long best_type = 0;
    for (struct msg_node *n = q->messages; n; n = n->next) {
        if (n->mtype <= -msgtyp && (!best || n->mtype < best_type)) {
            best = n; best_type = n->mtype;
        }
    }
    return best;
}

static void msg_unlink(struct msg_queue *q, struct msg_node *n) {
    struct msg_node **pp = &q->messages;
    while (*pp && *pp != n) pp = &(*pp)->next;
    if (*pp) *pp = n->next;
    if (q->tail == n) {
        q->tail = NULL;
        for (struct msg_node *x = q->messages; x; x = x->next) q->tail = x;
    }
    q->cbytes -= n->msize;
    q->qnum--;
}

/* FIXED (v4.6.0): RPT-§7.2 — multi-waiter helpers.  Waiter nodes live on
 * the blocked task's kernel stack; every wake path unlinks the node before
 * calling task_wakeup() so a returning waiter can never be reached through
 * a stale list.  Callers hold msg_lock. */
static void msg_waiter_unlink(struct msg_waiter **list, struct msg_waiter *w) {
    struct msg_waiter **pp = list;
    while (*pp) {
        if (*pp == w) { *pp = w->next; w->next = NULL; return; }
        pp = &(*pp)->next;
    }
}

static void msg_wake_waiters(struct msg_waiter **list) {
    struct msg_waiter *w = *list;
    *list = NULL;
    while (w) {
        struct msg_waiter *next = w->next;
        w->next = NULL;
        task_wakeup(w->task);
        w = next;
    }
}

static void msg_release_queue(struct msg_queue *q) {
    struct msg_queue **pp = &msg_list;
    while (*pp && *pp != q) pp = &(*pp)->next;
    if (*pp) *pp = q->next;

    /* Wake everyone blocked on this queue: after RMID every waiter sees
     * msg_find() == NULL and returns EIDRM. */
    msg_wake_waiters(&q->rwaiters);
    msg_wake_waiters(&q->swaiters);

    struct msg_node *n = q->messages;
    while (n) { struct msg_node *nx = n->next; kfree(n); n = nx; }
    kfree(q);
}

long sys_msgget(int key, int msgflg) {
    int create = msgflg & IPC_CREAT;
    int excl   = msgflg & IPC_EXCL;
    /* FIXED (v4.6.0): RPT-§7.2 — IPC_PRIVATE always creates a new queue. */
    int priv = (key == IPC_PRIVATE);

    spin_lock(&msg_lock);
    struct msg_queue *q = NULL;
    if (!priv) {
        for (q = msg_list; q; q = q->next)
            if (q->key == key && !q->deleted) break;
    }

    if (q) {
        if (create && excl) { spin_unlock(&msg_lock); current->t_errno = EEXIST; return -1; }
        if (ipc_check_perm(&q->perm, 6) != 0) { spin_unlock(&msg_lock); current->t_errno = EACCES; return -1; }
        int id = q->id;
        spin_unlock(&msg_lock);
        return id;
    }

    if (!create) { spin_unlock(&msg_lock); current->t_errno = ENOENT; return -1; }

    struct msg_queue *nq = kmalloc(sizeof(*nq));
    if (!nq) { spin_unlock(&msg_lock); current->t_errno = ENOMEM; return -1; }
    memset(nq, 0, sizeof(*nq));

    nq->id     = next_msqid++;
    nq->key    = key;
    nq->qbytes = SYSV_MSG_QUEUE_BYTES;
    nq->ctime  = perf.uptime_ticks;
    ipc_perm_init(&nq->perm, key, msgflg);

    nq->next = msg_list;
    msg_list = nq;

    int id = nq->id;
    spin_unlock(&msg_lock);
    return id;
}

long sys_msgsnd(int msqid, const void *msgp, size_t msgsz, int msgflg) {
    if (msgsz > SYSV_MSG_MAX_BYTES) { current->t_errno = EINVAL; return -1; }
    if (!msgp) { current->t_errno = EFAULT; return -1; }

    /* Read mtype (8 bytes) then copy the payload into a heap buffer. */
    long mtype;
    if (safe_copy_from_user(&mtype, msgp, sizeof(long)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    if (mtype <= 0) { current->t_errno = EINVAL; return -1; }

    struct msg_node *node = kmalloc(sizeof(*node) + msgsz);
    if (!node) { current->t_errno = ENOMEM; return -1; }
    node->mtype = mtype;
    node->msize = msgsz;
    if (msgsz && safe_copy_from_user(node->mtext, (const char *)msgp + sizeof(long), msgsz) != 0) {
        kfree(node); current->t_errno = EFAULT; return -1;
    }

    struct msg_waiter w;
    w.task = current;
    w.next = NULL;

    for (;;) {
        spin_lock(&msg_lock);
        struct msg_queue *q = msg_find(msqid);
        if (!q) {
            /* FIXED (v4.6.0): RPT-§7.2 — the queue really can disappear while
             * we sleep (IPC_RMID), and it must be re-looked-up by id, never
             * dereferenced through a stale pointer. */
            spin_unlock(&msg_lock); kfree(node); current->t_errno = EIDRM; return -1;
        }
        if (ipc_check_perm(&q->perm, 2) != 0) {
            spin_unlock(&msg_lock); kfree(node); current->t_errno = EACCES; return -1;
        }

        if (q->cbytes + msgsz <= q->qbytes) {
            /* enqueue */
            node->next = NULL;
            if (q->tail) q->tail->next = node; else q->messages = node;
            q->tail = node;
            q->cbytes += msgsz;
            q->qnum++;
            q->lspid = current->pid;
            q->stime = perf.uptime_ticks;

            msg_wake_waiters(&q->rwaiters);
            spin_unlock(&msg_lock);
            return 0;
        }

        if (msgflg & IPC_NOWAIT) {
            spin_unlock(&msg_lock); kfree(node); current->t_errno = EAGAIN; return -1;
        }

        /* FIXED (v4.6.0): RPT-§7.2/§6.1 — multi-waiter list + atomic block. */
        w.next = q->swaiters;
        q->swaiters = &w;
        task_block_current();
        spin_unlock(&msg_lock);

        schedule();

        spin_lock(&msg_lock);
        struct msg_queue *q2 = msg_find(msqid);
        if (q2) msg_waiter_unlink(&q2->swaiters, &w);
        int gone = (q2 == NULL);
        int sig = signal_would_deliver(current);
        spin_unlock(&msg_lock);

        if (gone) { kfree(node); current->t_errno = EIDRM; return -1; }
        if (sig) { kfree(node); current->t_errno = EINTR; return -1; }
    }
}

long sys_msgrcv(int msqid, void *msgp, size_t msgsz, long msgtyp, int msgflg) {
    if (!msgp) { current->t_errno = EFAULT; return -1; }

    struct msg_waiter w;
    w.task = current;
    w.next = NULL;

    for (;;) {
        spin_lock(&msg_lock);
        struct msg_queue *q = msg_find(msqid);
        if (!q) {
            spin_unlock(&msg_lock); current->t_errno = EIDRM; return -1;
        }
        if (ipc_check_perm(&q->perm, 4) != 0) {
            spin_unlock(&msg_lock); current->t_errno = EACCES; return -1;
        }

        struct msg_node *node = msg_select(q, msgtyp);
        if (node) {
            /* size check: truncate if MSG_NOERROR, else E2BIG without consuming */
            if (msgsz < node->msize && !(msgflg & MSG_NOERROR)) {
                spin_unlock(&msg_lock);
                current->t_errno = E2BIG;
                return -1;
            }
            size_t copy = (msgsz < node->msize) ? msgsz : node->msize;
            long mtype = node->mtype;

            msg_unlink(q, node);
            q->lrpid = current->pid;
            q->rtime = perf.uptime_ticks;

            msg_wake_waiters(&q->swaiters);
            spin_unlock(&msg_lock);

            /* copy out */
            if (safe_copy_to_user(msgp, &mtype, sizeof(long)) != 0) {
                kfree(node); current->t_errno = EFAULT; return -1;
            }
            if (copy && safe_copy_to_user((char *)msgp + sizeof(long), node->mtext, copy) != 0) {
                kfree(node); current->t_errno = EFAULT; return -1;
            }
            kfree(node);
            return (long)copy;
        }

        /* empty */
        if (msgflg & IPC_NOWAIT) {
            spin_unlock(&msg_lock); current->t_errno = ENOMSG; return -1;
        }

        w.next = q->rwaiters;
        q->rwaiters = &w;
        task_block_current();
        spin_unlock(&msg_lock);

        schedule();

        spin_lock(&msg_lock);
        struct msg_queue *q2 = msg_find(msqid);
        if (q2) msg_waiter_unlink(&q2->rwaiters, &w);
        int gone = (q2 == NULL);
        int sig = signal_would_deliver(current);
        spin_unlock(&msg_lock);

        if (gone) { current->t_errno = EIDRM; return -1; }
        if (sig) { current->t_errno = EINTR; return -1; }
    }
}

long sys_msgctl(int msqid, int cmd, void *buf) {
    spin_lock(&msg_lock);
    struct msg_queue *q = msg_find(msqid);
    if (!q) { spin_unlock(&msg_lock); current->t_errno = EINVAL; return -1; }

    switch (cmd) {
    case IPC_STAT: {
        struct msqid_ds ds;
        memset(&ds, 0, sizeof(ds));
        ds.msg_perm   = q->perm;
        ds.msg_stime  = q->stime;
        ds.msg_rtime  = q->rtime;
        ds.msg_ctime  = q->ctime;
        ds.msg_cbytes = q->cbytes;
        ds.msg_qnum   = q->qnum;
        ds.msg_qbytes = q->qbytes;
        ds.msg_lspid  = q->lspid;
        ds.msg_lrpid  = q->lrpid;
        spin_unlock(&msg_lock);
        if (!buf) { current->t_errno = EFAULT; return -1; }
        if (safe_copy_to_user(buf, &ds, sizeof(ds)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
        return 0;
    }
    case IPC_SET: {
        if (current->euid != q->perm.uid && current->euid != q->perm.cuid &&
            current->euid != 0) {
            spin_unlock(&msg_lock); current->t_errno = EPERM; return -1;
        }
        struct ipc_perm p;
        if (!buf) { spin_unlock(&msg_lock); current->t_errno = EFAULT; return -1; }
        if (safe_copy_from_user(&p, buf, sizeof(p)) != 0) {
            spin_unlock(&msg_lock); current->t_errno = EFAULT; return -1;
        }
        q->perm.uid  = p.uid;
        q->perm.gid  = p.gid;
        q->perm.mode = p.mode & 0777;
        q->ctime = perf.uptime_ticks;
        spin_unlock(&msg_lock);
        return 0;
    }
    case IPC_RMID:
        if (current->euid != q->perm.uid && current->euid != q->perm.cuid &&
            current->euid != 0) {
            spin_unlock(&msg_lock); current->t_errno = EPERM; return -1;
        }
        /* FIXED (v4.6.0): RPT-§7.2 — msg_release_queue() now wakes and
         * unlinks ALL blocked senders/receivers (not just one slot) before
         * freeing the queue and its messages.  A woken waiter re-looks the
         * queue up by id and returns EIDRM; it never touches freed memory. */
        q->deleted = 1;
        msg_release_queue(q);
        spin_unlock(&msg_lock);
        return 0;
    default:
        spin_unlock(&msg_lock);
        current->t_errno = EINVAL;
        return -1;
    }
}
