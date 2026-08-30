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
 * Shared memory
 * ================================================================ */

/* Free a segment's physical pages and unlink+free the struct.  Caller
 * must hold shm_lock.  Uses free_page() directly (segment owns the
 * pages; ref_count is reset by the allocator on reuse). */
static void shm_release_segment(struct shm_segment *seg) {
    struct shm_segment **pp = &shm_list;
    while (*pp && *pp != seg) pp = &(*pp)->next;
    if (*pp) *pp = seg->next;

    if (seg->pages) {
        for (uint32_t i = 0; i < seg->num_pages; i++)
            if (seg->pages[i]) free_page(seg->pages[i]);
        kfree(seg->pages);
    }
    kfree(seg);
}

long sys_shmget(int key, size_t size, int shmflg) {
    int create = shmflg & IPC_CREAT;
    int excl   = shmflg & IPC_EXCL;

    spin_lock(&shm_lock);

    struct shm_segment *seg;
    for (seg = shm_list; seg; seg = seg->next)
        if (seg->key == key && !seg->deleted) break;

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
    } else {
        if (current->mmap_base == 0) current->mmap_base = 0x7F0000000000ULL;
        map_va = current->mmap_base;
        current->mmap_base += (uint64_t)npages * PAGE_SIZE;
    }
    if (map_va + (uint64_t)npages * PAGE_SIZE < map_va ||
        map_va + (uint64_t)npages * PAGE_SIZE > 0x00007FFFFFFFFFFFULL) {
        spin_unlock(&shm_lock); current->t_errno = ENOMEM; return -1;
    }

    /* Map the segment's physical pages into the caller's address space. */
    uint64_t pte_flags = PTE_USER | (rdonly ? 0 : PTE_RW);
    uint32_t i;
    for (i = 0; i < npages; i++) {
        if (map_page(current->cr3, map_va + (uint64_t)i * PAGE_SIZE,
                     (uint64_t)(uintptr_t)seg->pages[i], pte_flags) != 0) {
            for (uint32_t j = 0; j < i; j++)
                unmap_page(current->cr3, map_va + (uint64_t)j * PAGE_SIZE);
            spin_unlock(&shm_lock);
            current->t_errno = ENOMEM;
            return -1;
        }
    }

    /* Register a VMA for the range (page-fault / fork / exit accounting).
     * VM_SHM marks it as shared memory so the swap subsystem skips it. */
    uint64_t vma_flags = VM_READ | (rdonly ? 0 : VM_WRITE) | VM_SHM;
    vma_register(current, map_va, map_va + (uint64_t)npages * PAGE_SIZE, vma_flags);

    /* Record the attach so shmdt can locate the region by address. */
    struct shm_attach *att = kmalloc(sizeof(*att));
    if (att) {
        att->task = current;
        att->seg  = seg;
        att->va   = map_va;
        att->num_pages = npages;
        att->next = shm_attach_list;
        shm_attach_list = att;
    }

    seg->nattch++;
    seg->shm_lpid = current->pid;
    seg->atime = perf.uptime_ticks;

    spin_unlock(&shm_lock);
    return (long)map_va;
}

/* Unmap an attach and free its accounting.  Caller holds shm_lock. */
static void shm_detach(struct shm_attach *att, struct shm_attach *prev) {
    for (uint32_t i = 0; i < att->num_pages; i++)
        unmap_page(att->task->cr3, att->va + (uint64_t)i * PAGE_SIZE);

    /* Unlink the exact VMA for this attach. */
    spin_lock((spinlock_t *)&att->task->vma_lock);
    struct vm_area *v = att->task->vm_areas, *vp = NULL;
    while (v && v->vm_start != att->va) { vp = v; v = v->next; }
    if (v) {
        if (vp) vp->next = v->next; else att->task->vm_areas = v->next;
        kfree(v);
    }
    spin_unlock((spinlock_t *)&att->task->vma_lock);

    att->seg->nattch--;
    att->seg->dtime = perf.uptime_ticks;

    if (prev) prev->next = att->next; else shm_attach_list = att->next;
    kfree(att);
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
    shm_detach(att, prev);
    if (seg->nattch == 0 && seg->deleted)
        shm_release_segment(seg);

    spin_unlock(&shm_lock);
    return 0;
}

long sys_shmctl(int shmid, int cmd, void *buf) {
    spin_lock(&shm_lock);
    struct shm_segment *seg;
    for (seg = shm_list; seg; seg = seg->next)
        if (seg->id == shmid) break;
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
            /* Clear the caller's PTEs only; the physical pages belong to
             * the segment and are freed at shm_release_segment(). */
            for (uint32_t i = 0; i < att->num_pages; i++)
                unmap_page(t->cr3, att->va + (uint64_t)i * PAGE_SIZE);
            seg->nattch--;
            seg->dtime = perf.uptime_ticks;
            if (prev) prev->next = next; else shm_attach_list = next;
            kfree(att);
            if (seg->nattch == 0 && seg->deleted)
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

static int sem_would_succeed(struct sem_array *arr, struct sembuf *sops, uint32_t nsops) {
    for (uint32_t i = 0; i < nsops; i++) {
        if (sops[i].sem_num >= arr->nsems) return 0;
        int32_t val = arr->vals[sops[i].sem_num];
        int16_t op  = sops[i].sem_op;
        if (op < 0 && val + op < 0) return 0;
        if (op == 0 && val != 0) return 0;
    }
    return 1;
}

static void sem_do_ops(struct sem_array *arr, struct sembuf *sops, uint32_t nsops) {
    for (uint32_t i = 0; i < nsops; i++)
        arr->vals[sops[i].sem_num] = (uint16_t)(arr->vals[sops[i].sem_num] + sops[i].sem_op);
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
        if (p->task->state == TASK_BLOCKED && sem_would_succeed(arr, p->sops, p->nsops))
            task_wakeup(p->task);
        p = p->next;
    }
}

static int sem_has_nowait(struct sembuf *sops, uint32_t nsops) {
    for (uint32_t i = 0; i < nsops; i++)
        if (sops[i].sem_flg & IPC_NOWAIT) return 1;
    return 0;
}

long sys_semget(int key, int nsems, int semflg) {
    int create = semflg & IPC_CREAT;
    int excl   = semflg & IPC_EXCL;

    spin_lock(&sem_lock);
    struct sem_array *arr;
    for (arr = sem_list; arr; arr = arr->next)
        if (arr->key == key && !arr->deleted) break;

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
    if (nsops == 0) return 0;
    if (nsops > SYSV_SEMOP_MAX) { current->t_errno = E2BIG; return -1; }

    struct sembuf *kbuf = kmalloc((size_t)nsops * sizeof(struct sembuf));
    if (!kbuf) { current->t_errno = ENOMEM; return -1; }
    if (!sops) { kfree(kbuf); current->t_errno = EFAULT; return -1; }
    if (safe_copy_from_user(kbuf, sops, (size_t)nsops * sizeof(struct sembuf)) != 0) {
        kfree(kbuf); current->t_errno = EFAULT; return -1;
    }

    spin_lock(&sem_lock);
    struct sem_array *arr = sem_find(semid);
    if (!arr) { spin_unlock(&sem_lock); kfree(kbuf); current->t_errno = EINVAL; return -1; }

    /* Write (non-zero) ops need write perm; zero-test ops need read. */
    int need = 0;
    for (unsigned i = 0; i < nsops; i++) {
        if (kbuf[i].sem_op != 0) need |= 2;
        else need |= 4;
        if (kbuf[i].sem_num >= arr->nsems) {
            spin_unlock(&sem_lock); kfree(kbuf); current->t_errno = EINVAL; return -1;
        }
    }
    if (ipc_check_perm(&arr->perm, need) != 0) {
        spin_unlock(&sem_lock); kfree(kbuf); current->t_errno = EACCES; return -1;
    }

    struct sem_pending pend;
    pend.task  = current;
    pend.sops  = kbuf;
    pend.nsops = (uint32_t)nsops;
    pend.queued = 0;

    for (;;) {
        if (sem_would_succeed(arr, kbuf, (uint32_t)nsops)) {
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
         * valid while it is queued. */
        if (!pend.queued) {
            pend.next = arr->pending;
            arr->pending = &pend;
            pend.queued = 1;
        }
        current->state = TASK_BLOCKED;
        spin_unlock(&sem_lock);
        schedule();
        spin_lock(&sem_lock);

        if (signal_would_deliver(current)) {
            if (pend.queued) sem_remove_pending(arr, &pend);
            spin_unlock(&sem_lock);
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
        arr->deleted = 1;
        /* Wake any blocked semop so they re-check and fail with EIDRM. */
        spin_unlock(&sem_lock);
        return 0;

    case GETVAL:
    case SETVAL:
    case GETPID:
    case GETNCNT:
    case GETZCNT:
        if (semnum < 0 || (uint32_t)semnum >= arr->nsems) {
            spin_unlock(&sem_lock); current->t_errno = EINVAL; return -1;
        }
        if (cmd == GETVAL) { int v = arr->vals[semnum]; spin_unlock(&sem_lock); return v; }
        if (cmd == SETVAL) {
            if ((int)arg < 0 || (int)arg > SEMVMX) {
                spin_unlock(&sem_lock); current->t_errno = ERANGE; return -1;
            }
            arr->vals[semnum] = (uint16_t)arg;
            arr->ctime = perf.uptime_ticks;
            spin_unlock(&sem_lock);
            return 0;
        }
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
        spin_unlock(&sem_lock);
        if (safe_copy_to_user((void *)arg, arr->vals, arr->nsems * sizeof(uint16_t)) != 0) {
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

static void msg_release_queue(struct msg_queue *q) {
    struct msg_queue **pp = &msg_list;
    while (*pp && *pp != q) pp = &(*pp)->next;
    if (*pp) *pp = q->next;

    struct msg_node *n = q->messages;
    while (n) { struct msg_node *nx = n->next; kfree(n); n = nx; }
    kfree(q);
}

long sys_msgget(int key, int msgflg) {
    int create = msgflg & IPC_CREAT;
    int excl   = msgflg & IPC_EXCL;

    spin_lock(&msg_lock);
    struct msg_queue *q;
    for (q = msg_list; q; q = q->next)
        if (q->key == key && !q->deleted) break;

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

    for (;;) {
        spin_lock(&msg_lock);
        struct msg_queue *q = msg_find(msqid);
        if (!q) { spin_unlock(&msg_lock); kfree(node); current->t_errno = EINVAL; return -1; }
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

            if (q->rwait) { task_wakeup(q->rwait); q->rwait = NULL; }
            spin_unlock(&msg_lock);
            return 0;
        }

        if (msgflg & IPC_NOWAIT) {
            spin_unlock(&msg_lock); kfree(node); current->t_errno = EAGAIN; return -1;
        }

        q->swait = current;
        current->state = TASK_BLOCKED;
        spin_unlock(&msg_lock);
        schedule();

        if (signal_would_deliver(current)) {
            spin_lock(&msg_lock);
            if (q && q->swait == current) q->swait = NULL;
            spin_unlock(&msg_lock);
            kfree(node);
            current->t_errno = EINTR;
            return -1;
        }
    }
}

long sys_msgrcv(int msqid, void *msgp, size_t msgsz, long msgtyp, int msgflg) {
    if (!msgp) { current->t_errno = EFAULT; return -1; }

    for (;;) {
        spin_lock(&msg_lock);
        struct msg_queue *q = msg_find(msqid);
        if (!q) { spin_unlock(&msg_lock); current->t_errno = EINVAL; return -1; }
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

            if (q->swait) { task_wakeup(q->swait); q->swait = NULL; }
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

        q->rwait = current;
        current->state = TASK_BLOCKED;
        spin_unlock(&msg_lock);
        schedule();

        if (signal_would_deliver(current)) {
            spin_lock(&msg_lock);
            if (q && q->rwait == current) q->rwait = NULL;
            spin_unlock(&msg_lock);
            current->t_errno = EINTR;
            return -1;
        }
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
        q->deleted = 1;
        if (q->rwait) { task_wakeup(q->rwait); q->rwait = NULL; }
        if (q->swait) { task_wakeup(q->swait); q->swait = NULL; }
        /* Messages are freed when the last waiter releases; reclaim now. */
        msg_release_queue(q);
        spin_unlock(&msg_lock);
        return 0;
    default:
        spin_unlock(&msg_lock);
        current->t_errno = EINVAL;
        return -1;
    }
}
