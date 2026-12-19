/*
 * pipe.c - Anonymous pipe (NEW — Phase 1)
 *
 * A pipe is a pair of file descriptors (read end, write end) backed
 * by a ring buffer in kernel memory. Data written to the write end
 * can be read from the read end in FIFO order.
 *
 * Design:
 *   - Ring buffer: PIPE_BUF_SIZE bytes, circular.
 *   - Blocking read/write: if buffer is empty/full, blocks the task
 *     (TASK_BLOCKED) and yields. Woken by the other end.
 *   - Close detection: read returns 0 when write end is closed and
 *     buffer is empty (EOF).
 *   - Multi-reader/multi-writer: blocked tasks are queued in a linked
 *     list (not a single pointer), so all blocked readers/writers are
 *     woken when data/space becomes available.  (BUG-009 / 2.6)
 *
 * VFS integration: pipefs is a simple filesystem that creates
 * inode pairs for each pipe. The inode's priv points to the
 * pipe_ring structure.
 */
#include "fs.h"
#include "vfs.h"
#include "sched.h"
#include "include/log.h"
#include "include/userspace.h"
/* FIXED (v4.3.6): UA-001 */
#include "include/user_access.h"
#include "include/errno.h"
#include "include/selftest.h"
#include "mcs_lock.h"      /* FIXED (v4.12.0): P2-22 — spinlock_t */
#include "mem.h"
#include <string.h>
#include <stdint.h>

/* Forward declarations for file_ops tables (referenced before definition) */
static struct file_ops pipe_read_ops;
static struct file_ops pipe_write_ops;

#define PIPE_BUF_SIZE 4096

/*
 * FIXED (v4.12.0): P2-22 / P1-1 — the pipe ring used a hand-rolled cmpxchg
 * test-and-set lock.  A TAS lock provides no fairness and no holder
 * identity: every waiter hammers the same cache line, and — unlike the MCS
 * lock used everywhere else — it cannot report its holder to the diagnostic
 * paths (mcs_holders / the "held by this task" probe).  It was the last
 * private lock implementation in the kernel.  The ring now uses spinlock_t
 * like every other subsystem; the two helpers below are thin aliases so the
 * ~40 existing call sites are unchanged.
 *
 * The ring is only touched from task context (pipe read/write/syscall paths),
 * never from an IRQ handler, so the plain (non-irqsave) variants are correct.
 */
static inline void pipe_spin_lock(spinlock_t *lock) {
    spin_lock(lock);
}

static inline void pipe_spin_unlock(spinlock_t *lock) {
    spin_unlock(lock);
}

/*
 * FIXED (v4.1.4): Blocked-task queue node.
 * Replaces single blocked_reader/writer pointers with a linked list
 * so that multiple readers/writers can be blocked simultaneously.
 * Nodes are allocated on the stack of the blocking function — they
 * remain valid while the task is blocked (stack is not freed).
 * (BUG-009 / 2.6)
 */
struct pipe_blocked_node {
    struct task_struct *task;
    struct pipe_blocked_node *next;
    int on_list;   /* FIXED (v4.6.0): RPT-§4.8 — 1 while linked in a waiter list */
};

/* Pipe ring buffer */
struct pipe_ring {
    char     buf[PIPE_BUF_SIZE];
    uint32_t head;        /* read position */
    uint32_t tail;        /* write position */
    uint32_t count;       /* bytes in buffer */
    int      read_open;   /* read end still open? */
    int      write_open;  /* write end still open? */
    /* FIXED (v4.6.0): RPT-§7.1 — `closed` is now only set when BOTH ends are
     * closed (the ring is about to be freed).  It used to be set when either
     * end closed, which made read() return EPIPE instead of draining the
     * buffered data and returning EOF. */
    int      closed;
    spinlock_t lock;         /* FIXED (v4.12.0): P2-22 — unified MCS lock */
    struct pipe_blocked_node *blocked_readers;  /* linked list of blocked readers */
    struct pipe_blocked_node *blocked_writers;  /* linked list of blocked writers */
    struct inode *read_inode;   /* FIXED (v4.2.0): back-pointer to read inode */
    struct inode *write_inode;  /* FIXED (v4.2.0): back-pointer to write inode */
    /* FIXED (M5): lifetime is now reference counted.
     *
     * The old design kept ONE closed ring alive in a static "retired"
     * pointer until the next pipe_create(), so every pipe creation freed
     * the previous retired ring and the window in which a woken task could
     * still touch a freed ring was merely narrowed, not closed; with more
     * than one pipe closed in flight the ring could also be freed while a
     * woken reader still re-acquired its lock.
     *
     *   refs = one per inode that still points at the ring
     *        + one per pipe_read()/pipe_write()/pipe_close() in flight
     *
     * A blocked task holds its call reference across schedule(), so the
     * ring it will re-lock is guaranteed to be alive, and 0 means nobody
     * can name the ring any more.  Guarded by pipe_global_lock. */
    int      refs;
};

/* Protects inode->priv publication and ring->refs.  Lock order:
 *   pipe_global_lock -> ring->lock   (never the other way round). */
static spinlock_t pipe_global_lock = { 0 };

/* Publish-safe acquire: returns a ring with one reference held, or NULL
 * when the inode's end was already closed. */
static struct pipe_ring *pipe_ring_acquire(struct inode *inode) {
    if (!inode) return NULL;
    spin_lock(&pipe_global_lock);
    struct pipe_ring *ring = (struct pipe_ring *)inode->priv;
    if (ring) ring->refs++;
    spin_unlock(&pipe_global_lock);
    return ring;
}

/* Drop a reference; frees the ring when it was the last one.  Never call
 * with ring->lock held. */
static void pipe_ring_release(struct pipe_ring *ring) {
    if (!ring) return;
    int freed = 0;
    spin_lock(&pipe_global_lock);
    ring->refs--;
    if (ring->refs <= 0) freed = 1;
    spin_unlock(&pipe_global_lock);
    if (freed) kfree(ring);
}

/* ================================================================
 * FIXED (v4.6.0): RPT-§4.8 — waiter-list helpers.
 *
 * The old wakeup loops only wrote `state = TASK_READY`.  A BLOCKED task has
 * already been unlinked from the scheduler's ready tree, so it was never
 * runnable again: every real blocking pipe operation hung forever.  All
 * wakeups now go through task_wakeup(), and each waiter node is unlinked
 * from the list *before* the task is woken so the stack-allocated node
 * cannot be followed after its owner returns.  Callers hold ring->lock.
 * ================================================================ */
static void pipe_enqueue_waiter(struct pipe_blocked_node **list,
                                struct pipe_blocked_node *node) {
    node->task = current;
    node->next = *list;
    node->on_list = 1;
    *list = node;
}

static void pipe_dequeue_waiter(struct pipe_blocked_node **list,
                                struct pipe_blocked_node *node) {
    if (!node->on_list) return;   /* waker already unlinked us */
    struct pipe_blocked_node **pp = list;
    while (*pp) {
        if (*pp == node) { *pp = node->next; break; }
        pp = &(*pp)->next;
    }
    node->on_list = 0;
    node->next = NULL;
}

static void pipe_wake_all(struct pipe_blocked_node **list) {
    struct pipe_blocked_node **pp = list;
    while (*pp) {
        struct pipe_blocked_node *n = *pp;
        *pp = n->next;
        n->next = NULL;
        n->on_list = 0;
        task_wakeup(n->task);
    }
}


/* ================================================================
 * Pipe file operations
 * ================================================================ */

static int pipe_open(struct inode *inode, struct file *filp) {
    (void)inode; (void)filp;
    return 0;
}

/* Body runs with one ring reference already held by the caller (M5). */
static ssize_t pipe_read_body(struct pipe_ring *ring, void *buf, size_t count,
                              off_t *offset) {
    (void)offset;

    /*
     * FIXED (v4.6.0): RPT-§7.1 — EOF/EPIPE semantics.
     *
     * Old behaviour: pipe_close() set ring->closed on *either* end closing,
     * and this function returned EPIPE as soon as that flag was set — so a
     * writer closing its end (the normal EOF case!) made the reader lose
     * all buffered data and fail with EPIPE.  POSIX: read on a pipe whose
     * write end is closed returns the buffered data first, then 0 (EOF).
     * The EPIPE check is therefore gone from the read path entirely; EOF is
     * detected at the point where the buffer is empty and write_open == 0.
     */
    if (count == 0) return 0;

    /*
     * FIXED (v4.6.0): RPT-§4.1/§7.1 — VFS staging contract: read()/write()
     * callbacks always receive a KERNEL buffer (vfs_read/vfs_write copy user
     * data through a staging buffer first).  The old user_addr_range_ok /
     * user_pages_mapped checks therefore rejected every kernel-side pipe
     * user (selftest, kernel shell) and the stac/memcpy pair was dead
     * weight.  A plain memcpy is correct here.
     */

    struct pipe_blocked_node node;
    node.task = current;
    node.next = NULL;
    node.on_list = 0;

    for (;;) {
        char tmp[256];

        pipe_spin_lock(&ring->lock);

        if (ring->count > 0) {
            /*
             * FIXED (1.0): PIPE-SHORT-READ — read(4096) on a full 4 KiB pipe
             * used to return 256 bytes: the bounce buffer is 256 bytes and
             * the code returned after a single chunk.  POSIX only allows a
             * short read when the pipe has no more data (or a signal
             * interrupts it), so every bulk read over a pipe was silently
             * truncated — `cat` of anything larger than 256 bytes, and any
             * read()/write() loop that trusts the request size.
             *
             * Drain as much as the request asks for, in bounce-sized chunks,
             * while the lock is held (the destination is always a kernel
             * staging buffer here, see the VFS contract above).
             */
            size_t want = count;
            if (want > ring->count) want = ring->count;
            size_t done = 0;
            while (done < want) {
                size_t chunk = want - done;
                if (chunk > sizeof(tmp)) chunk = sizeof(tmp);

                size_t first = PIPE_BUF_SIZE - ring->head;
                if (first > chunk) first = chunk;
                memcpy(tmp, ring->buf + ring->head, first);
                if (chunk > first) memcpy(tmp + first, ring->buf, chunk - first);
                ring->head = (ring->head + (uint32_t)chunk) % PIPE_BUF_SIZE;
                ring->count -= (uint32_t)chunk;

                memcpy((char *)buf + done, tmp, chunk);
                done += chunk;
            }

            /* Wake ALL blocked writers now that space is available. */
            pipe_wake_all(&ring->blocked_writers);
            pipe_spin_unlock(&ring->lock);
            return (ssize_t)done;
        }

        if (!ring->write_open) {
            pipe_spin_unlock(&ring->lock);
            return 0;  /* EOF: no data buffered and no writer left */
        }

        /* Block: enqueue ourselves and atomically leave the ready tree.
         * The state transition happens while ring->lock is held so a
         * concurrent writer's wakeup can never be lost. */
        pipe_enqueue_waiter(&ring->blocked_readers, &node);
        task_block_current();
        pipe_spin_unlock(&ring->lock);

        schedule();

        /* Resumed: unlink (the Waker may already have) and re-check. */
        pipe_spin_lock(&ring->lock);
        pipe_dequeue_waiter(&ring->blocked_readers, &node);
        pipe_spin_unlock(&ring->lock);

        if (signal_would_deliver(current)) {
            current->t_errno = EINTR;
            return -1;
        }
    }
}

/* M5: the entry point owns a ring reference for the whole call, including
 * the blocked intervals, so a concurrent close() can retire the inodes but
 * can never free the ring under this task's feet. */
static ssize_t pipe_read(struct file *filp, void *buf, size_t count,
                         off_t *offset) {
    struct pipe_ring *ring = pipe_ring_acquire(filp ? filp->inode : NULL);
    if (!ring) return -1;
    ssize_t ret = pipe_read_body(ring, buf, count, offset);
    pipe_ring_release(ring);
    return ret;
}

/* Body runs with one ring reference already held by the caller (M5). */
static ssize_t pipe_write_body(struct pipe_ring *ring, const void *buf,
                               size_t count, off_t *offset) {
    (void)offset;

    /*
     * FIXED (v4.6.0): RPT-§7.1 — the blanket ring->closed check is gone:
     * a write to a pipe whose read end was closed must report EPIPE (and
     * raise SIGPIPE) from the loop below, while a pipe whose WRITE end was
     * closed is the normal EOF case for readers and must not affect them.
     */

    /*
     * FIXED (v4.6.0): RPT-§4.1/§7.1 — VFS staging contract (see pipe_read):
     * the buffer is always a kernel pointer here; the old user-address
     * validation rejected kernel-side writers.
     */
    if (count == 0) return 0;

    /*
     * FIXED (v4.6.0): RPT-§7.1 — POSIX PIPE_BUF atomicity: writes of up to
     * PIPE_BUF bytes must not interleave with other writers.  Stage the
     * whole write in a kernel buffer and commit it in ONE locked section
     * (the generic path below commits in <=256-byte chunks to keep user
     * copies out of the lock, which is fine for large writes).
     */
    if (count <= PIPE_BUF_SIZE) {
        uint8_t *kbuf = (uint8_t *)kmalloc(count);
        if (kbuf) {
            struct pipe_blocked_node wnode;
            wnode.task = current;
            wnode.next = NULL;
            wnode.on_list = 0;

            /*
             * FIXED (v4.12.0): P2-15 (same class) — this was the last raw
             * stac()/memcpy()/clac() user write outside the VFS staging
             * layer.  pipe rings are only reachable through a struct file,
             * so vfs_write() has already copied the user buffer into a
             * kernel staging buffer (see the VFS contract note above): the
             * copy below is kernel-to-kernel, and the SMAP bracket was both
             * dead weight and a window that hid a real user write if one
             * ever appeared here.
             */
            memcpy(kbuf, buf, count);
            pipe_spin_lock(&ring->lock);
            while (ring->count + (uint32_t)count > PIPE_BUF_SIZE) {
                if (!ring->read_open) {
                    pipe_spin_unlock(&ring->lock);
                    kfree(kbuf);
                    current->t_errno = EPIPE;
                    /* Queue SIGPIPE; it is delivered by check_signals() on
                     * the way back to user mode (delivering here would run a
                     * user handler / do_exit inside the VFS write path). */
                    do_sys_kill(current->pid, SIGPIPE);
                    return -1;
                }
                pipe_enqueue_waiter(&ring->blocked_writers, &wnode);
                task_block_current();
                pipe_spin_unlock(&ring->lock);

                schedule();

                pipe_spin_lock(&ring->lock);
                pipe_dequeue_waiter(&ring->blocked_writers, &wnode);
                int interrupted = signal_would_deliver(current);
                if (interrupted) {
                    pipe_spin_unlock(&ring->lock);
                    kfree(kbuf);
                    current->t_errno = EINTR;
                    return -1;
                }
            }

            size_t first = PIPE_BUF_SIZE - ring->tail;
            if (first > count) first = count;
            memcpy(ring->buf + ring->tail, kbuf, first);
            if (count > first) memcpy(ring->buf, kbuf + first, count - first);
            ring->tail = (ring->tail + (uint32_t)count) % PIPE_BUF_SIZE;
            ring->count += (uint32_t)count;
            pipe_wake_all(&ring->blocked_readers);
            pipe_spin_unlock(&ring->lock);

            kfree(kbuf);
            return (ssize_t)count;
        }
    }

    /*
     * FIXED (v4.1.4): Stack-allocated node for the blocked-writers list.
     * FIXED (v4.6.0): RPT-§4.8 — wakeups go through task_wakeup() and the
     * node is unlinked by the waker before the task is made runnable.
     */
    struct pipe_blocked_node node;
    node.task = current;
    node.next = NULL;
    node.on_list = 0;

    size_t total = 0;
    uint8_t tmp[256];
    size_t tmp_off = 0, tmp_len = 0;

    while (total < count) {
        /* Refill the bounce buffer outside the spinlock (RPT-§7.1). */
        if (tmp_off == tmp_len) {
            size_t chunk = count - total;
            if (chunk > sizeof(tmp)) chunk = sizeof(tmp);
            memcpy(tmp, (const char *)buf + total, chunk);
            tmp_off = 0;
            tmp_len = chunk;
        }

        pipe_spin_lock(&ring->lock);

        for (;;) {
            if (!ring->read_open) {
                /* Reader closed: no space will ever appear again. */
                pipe_spin_unlock(&ring->lock);
                if (total > 0) return (ssize_t)total;   /* partial write */
                current->t_errno = EPIPE;
                /* FIXED (v4.6.0): RPT-§7.1 — POSIX: writing to a pipe with
                 * no reader raises SIGPIPE (and EPIPE).  The old code just
                 * returned -1 without errno or signal.  Queue it; the syscall
                 * return path delivers it via check_signals(). */
                do_sys_kill(current->pid, SIGPIPE);
                return -1;
            }
            if (ring->count < PIPE_BUF_SIZE) break;  /* space available */

            pipe_enqueue_waiter(&ring->blocked_writers, &node);
            task_block_current();
            pipe_spin_unlock(&ring->lock);

            schedule();

            pipe_spin_lock(&ring->lock);
            pipe_dequeue_waiter(&ring->blocked_writers, &node);
            int interrupted = signal_would_deliver(current);
            if (interrupted) {
                pipe_spin_unlock(&ring->lock);
                if (total > 0) return (ssize_t)total;
                current->t_errno = EINTR;
                return -1;
            }
        }

        /* Ring space is available and the lock is held. */
        size_t space = PIPE_BUF_SIZE - ring->count;
        size_t n = tmp_len - tmp_off;
        if (n > space) n = space;
        if (n == 0) {  /* defensive: cannot happen after the space check */
            pipe_spin_unlock(&ring->lock);
            continue;
        }

        size_t first = PIPE_BUF_SIZE - ring->tail;
        if (first > n) first = n;
        memcpy(ring->buf + ring->tail, tmp + tmp_off, first);
        if (n > first) memcpy(ring->buf, tmp + tmp_off + first, n - first);
        ring->tail = (ring->tail + (uint32_t)n) % PIPE_BUF_SIZE;
        ring->count += (uint32_t)n;
        tmp_off += n;
        total += n;

        /* Wake ALL blocked readers now that data is available. */
        pipe_wake_all(&ring->blocked_readers);

        pipe_spin_unlock(&ring->lock);
    }

    return (ssize_t)total;
}

static ssize_t pipe_write(struct file *filp, const void *buf, size_t count,
                          off_t *offset) {
    struct pipe_ring *ring = pipe_ring_acquire(filp ? filp->inode : NULL);
    if (!ring) return -1;
    ssize_t ret = pipe_write_body(ring, buf, count, offset);
    pipe_ring_release(ring);
    return ret;
}

static int pipe_close(struct inode *inode, struct file *filp) {
    if (!inode) return 0;

    /* M5: detach the inode from the ring under the publication lock, take a
     * working reference, and drop the inode's own reference.  From here on
     * no new reader/writer can acquire the ring (inode->priv is NULL), so
     * refs can only fall to zero after this function's reference is gone. */
    spin_lock(&pipe_global_lock);
    struct pipe_ring *ring = (struct pipe_ring *)inode->priv;
    if (!ring) { spin_unlock(&pipe_global_lock); return 0; }
    inode->priv = NULL;
    ring->refs++;              /* working reference for this call */
    ring->refs--;              /* inode's ownership reference */
    spin_unlock(&pipe_global_lock);

    /* Spinlock for SMP safety: prevent concurrent close from both ends */
    pipe_spin_lock(&ring->lock);

    /* Determine read/write end by comparing the inode's ops table */
    if (inode->ops == &pipe_read_ops) {
        ring->read_open = 0;
    } else {
        ring->write_open = 0;
    }

    /*
     * FIXED (v4.2.7): BUG-PIPE-CLOSE-WAKE
     * FIXED (v4.6.0): RPT-§7.1/§4.8 — close only its OWN side and wake the
     * side that can now make progress (writers when the read end goes away
     * → EPIPE, readers when the write end goes away → EOF).  The old code
     * set a blanket ring->closed flag on either close (making readers lose
     * buffered data with EPIPE) and woke tasks with a raw `state = READY`,
     * which never re-inserted them into the ready tree (permanent hang).
     */
    int read_end = (inode->ops == &pipe_read_ops);
    if (read_end) {
        ring->read_open = 0;
        pipe_wake_all(&ring->blocked_writers);   /* writers must see EPIPE */
    } else {
        ring->write_open = 0;
        pipe_wake_all(&ring->blocked_readers);   /* readers drain then EOF */
    }
    if (!ring->read_open && !ring->write_open) {
        /* Both ends gone: nothing can use the ring any more. */
        ring->closed = 1;
        pipe_wake_all(&ring->blocked_readers);
        pipe_wake_all(&ring->blocked_writers);
    }

    /* M5: the ring is NOT freed here.  The reference dropped at the end of
     * this function (and, for the other end, in its own close) is what
     * decides the lifetime.  A task woken by the wake_all above still holds
     * its call reference until it has re-locked the ring and observed
     * ring->closed, so the re-acquisition can never touch freed memory. */
    pipe_spin_unlock(&ring->lock);

    (void)filp;
    pipe_ring_release(ring);   /* working reference */
    return 0;
}

/*
 * M5-FIX: pipe inodes are plain kmalloc() allocations owned by the VFS
 * (they have no filesystem container and no dentry binding), but
 * pipe_create_internal() left inode->heap_allocated at 0.  inode_release()
 * therefore took the "embedded inode without a release callback" branch and
 * neither freed the inode nor reported anything above debug level: every
 * pipe leaked two struct inode for the lifetime of the boot.  A container
 * that owns the allocation must provide release_inode, which is exactly the
 * hook the VFS calls first (and after which it does nothing else), so the
 * inode's literal ->name is never handed to kfree().
 */
static void pipe_inode_release(struct inode *inode) {
    kfree(inode);
}

static struct file_ops pipe_read_ops = {
    .open  = pipe_open,
    .read  = pipe_read,
    .write = NULL,       /* read end doesn't support write */
    .close = pipe_close,
    .release_inode = pipe_inode_release,
};

static struct file_ops pipe_write_ops = {
    .open  = pipe_open,
    .read  = NULL,       /* write end doesn't support read */
    .write = pipe_write,
    .close = pipe_close,
    .release_inode = pipe_inode_release,
};

/* ================================================================
 * pipe_create_internal: kernel-internal pipe creation entry.
 *
 * FIXED (v4.6.0): RPT-§4.1 integration — after the strict user-pointer
 * validation change, calling sys_pipe() from inside the kernel (selftest,
 * shell) fails with EFAULT because it validates/writes the caller's "user"
 * buffer.  This entry does exactly what sys_pipe used to do, but takes a
 * KERNEL pointer and never touches user memory:
 *   - creates the ring/inodes/file objects, allocates two fds;
 *   - writes the two integer fds to *kfds (must be kernel memory);
 *   - returns 0 on success, -1 on failure (no errno side effects).
 * sys_pipe() is now a thin wrapper: validate user range → call this with a
 * stack array → copy_to_user.
 * ================================================================ */

int pipe_create_internal(int *kfds) {
    if (!kfds) return -1;

    kfds[0] = -1;
    kfds[1] = -1;

    /* Allocate ring buffer */
    struct pipe_ring *ring = (struct pipe_ring *)kmalloc(sizeof(*ring));
    if (!ring) return -1;
    memset(ring, 0, sizeof(*ring));
    ring->read_open  = 1;
    ring->write_open = 1;
    ring->refs       = 2;   /* M5: one reference per end inode */

    /* Create read-end inode */
    struct inode *rinode = (struct inode *)kmalloc(sizeof(*rinode));
    if (!rinode) { kfree(ring); return -1; }
    memset(rinode, 0, sizeof(*rinode));
    rinode->name = "r";
    rinode->ops  = &pipe_read_ops;
    rinode->priv = ring;
    rinode->nlink = 1;   /* P1-NLINK: pipes report one link (POSIX) */
    /* M5-FIX: inode reference protocol rule 1 — creation reference. */
    rinode->refcount = 1;
    ring->read_inode = rinode;  /* FIXED (v4.2.0): back-pointer for cleanup */

    /* Create write-end inode */
    struct inode *winode = (struct inode *)kmalloc(sizeof(*winode));
    if (!winode) { kfree(rinode); kfree(ring); return -1; }
    memset(winode, 0, sizeof(*winode));
    winode->name = "w";
    winode->ops  = &pipe_write_ops;
    winode->priv = ring;
    winode->nlink = 1;   /* P1-NLINK */
    winode->refcount = 1;
    ring->write_inode = winode;  /* FIXED (v4.2.0): back-pointer for cleanup */

    /* Create file objects */
    struct file *rfilp = (struct file *)kmalloc(sizeof(*rfilp));
    struct file *wfilp = (struct file *)kmalloc(sizeof(*wfilp));
    if (!rfilp || !wfilp) {
        if (rfilp) kfree(rfilp);
        if (wfilp) kfree(wfilp);
        kfree(winode); kfree(rinode); kfree(ring);
        return -1;
    }
    memset(rfilp, 0, sizeof(*rfilp));
    memset(wfilp, 0, sizeof(*wfilp));
    rfilp->inode = rinode;
    wfilp->inode = winode;
    /*
     * FIXED (v4.11.0): AUDIT-P2-28 — a struct file always starts life with
     * exactly one reference (the descriptor this function is about to
     * install).  These two filps used to be left at refcount 0 ("legacy"
     * convention) which made every close of an un-duplicated pipe look like
     * a last close and turned vfs_close() into a double-free amplifier.
     */
    rfilp->refcount = 1;
    wfilp->refcount = 1;

    /* Allocate fds */
    int rfd = fd_alloc(current, rfilp);
    int wfd = fd_alloc(current, wfilp);
    if (rfd < 0 || wfd < 0) {
        /*
         * FIXED (v4.11.0): AUDIT-P0-2 — a half-failed creation used to close
         * the installed end (which frees its inode through
         * vfs_iput()->pipe_inode_release()) and then write rinode->priv=NULL
         * and kfree() *both* inodes: a use-after-free write plus a double
         * free.  Only the descriptor that actually reached the table may be
         * closed through the VFS; the other end was never published, so this
         * function still owns its inode and filp and frees them directly.
         * The ring itself is always owned here and is freed exactly once
         * after both ends have been disposed of.
         */
        if (rfd >= 0) {
            fd_close(current, rfd);   /* frees rfilp + rinode, drops 1 ring ref */
        } else {
            kfree(rfilp);
            kfree(rinode);
        }
        if (wfd >= 0) {
            fd_close(current, wfd);   /* frees wfilp + winode, drops 1 ring ref */
        } else {
            kfree(wfilp);
            kfree(winode);
        }
        kfree(ring);
        return -1;
    }

    kfds[0] = rfd;
    kfds[1] = wfd;
    log_printf(LOG_LEVEL_DEBUG, "pipe: created fds [%d, %d]\n", rfd, wfd);
    return 0;
}

/* ================================================================
 * sys_pipe: Create a pipe, return two fds
 *
 * @fds: user-space array of 2 ints → fds[0]=read, fds[1]=write.
 * Returns 0 on success, -1 on error (t_errno = EFAULT on bad user pointer).
 * ================================================================ */
int sys_pipe(int *fds) {
    if (!fds) { current->t_errno = EFAULT; return -1; }
    if (!user_addr_range_ok(fds, 2 * sizeof(int))) {
        current->t_errno = EFAULT;
        return -1;
    }

    int kfds[2] = { -1, -1 };
    if (pipe_create_internal(kfds) != 0) {
        /* FIXED (v4.11.0): AUDIT-P0-2-FOLLOWUP — fd exhaustion (and the other
         * internal allocation failures) returned -1 without ever setting an
         * errno, so user space got a bare -1 with errno==0 instead of the
         * POSIX EMFILE.  The in-kernel entry deliberately has no errno side
         * effects, so the syscall wrapper sets the fallback here. */
        if (current && current->t_errno == 0) current->t_errno = EMFILE;
        return -1;
    }

    if (copy_to_user(fds, kfds, sizeof(kfds)) != 0) {
        /*
         * FIXED (v4.11.0): AUDIT-P0-1 — this rollback is *exactly* the two
         * fd_close() calls.  Each one releases its descriptor, its
         * pipe_close() drops one of the two ring references and detaches the
         * inode, and vfs_iput() destroys the inode through its
         * release_inode hook.  The old code then read ri->priv and kfree()d
         * ri and wi on top of that: a use-after-free read followed by a
         * double free of both pipe inodes, reachable from user mode with a
         * single pipe() call on an unmapped address.
         */
        fd_close(current, kfds[0]);
        fd_close(current, kfds[1]);
        current->t_errno = EFAULT;
        return -1;
    }

    return 0;
}

/* ================================================================
 * M5: pipe lifetime self-test.
 *
 * The old design could keep at most one closed ring alive; the 256-entry
 * static retired array version refused new pipes once it filled.  Creating
 * and destroying far more pipes than the old table could hold proves the
 * reference-counted lifetime is really unbounded.
 * ================================================================ */
int pipe_lifetime_selftest(void) {
    extern int selftest_stress_count(int default_count);
    const int rounds = selftest_stress_count(100000);
    int ok = 1;
    for (int i = 0; i < rounds; i++) {
        int fds[2];
        if (pipe_create_internal(fds) != 0) { ok = 0; break; }
        fd_close(current, fds[0]);
        fd_close(current, fds[1]);
        if ((i % 10000) == 9999)
            log_printf(LOG_LEVEL_INFO, "  ....  pipe churn %d/%d\n", i + 1, rounds);
    }
    {
        /* The recorded name states what actually ran, so a scaled-down boot
         * can never masquerade as the full-volume run. */
        char name[96];
        int n = 0;
        const char *pfx = "M5: ";
        while (*pfx && n < (int)sizeof(name) - 1) name[n++] = *pfx++;
        char num[12];
        int k = 0, v = rounds;
        if (v == 0) num[k++] = '0';
        while (v > 0 && k < 11) { num[k++] = (char)('0' + v % 10); v /= 10; }
        while (k > 0 && n < (int)sizeof(name) - 1) name[n++] = num[--k];
        const char *sfx = " pipe create/destroy cycles";
        while (*sfx && n < (int)sizeof(name) - 1) name[n++] = *sfx++;
        name[n] = '\0';
        selftest_check(name, ok);
    }

    /* Data still flows through a pipe that coexists with churn.  The VFS
     * entry points are used directly: sys_read()/sys_write() validate their
     * buffer as a user pointer (the kernel stack is not one). */
    int fds[2];
    if (pipe_create_internal(fds) == 0) {
        struct file *wf = fd_get_file(current, fds[1]);
        struct file *rf = fd_get_file(current, fds[0]);
        const char *wbuf = "M5OK";
        char rbuf[8];
        memset(rbuf, 0, sizeof(rbuf));
        ssize_t wn = wf ? vfs_write(wf, wbuf, 4) : -1;
        ssize_t rn = rf ? vfs_read(rf, rbuf, 4) : -1;
        fd_put_file(wf);
        fd_put_file(rf);
        selftest_check("M5: data intact after pipe churn",
                       wn == 4 && rn == 4 && memcmp(wbuf, rbuf, 4) == 0);
        fd_close(current, fds[0]);
        fd_close(current, fds[1]);
    } else {
        selftest_check("M5: data intact after pipe churn", 0);
    }
    return 0;
}
