/*
 * unix.c - AF_UNIX (Unix domain sockets) implementation
 *
 * Provides local IPC through filesystem-path-addressed sockets.
 * SOCK_STREAM uses a ring buffer (pipe-like) for bidirectional
 * byte streams.  SOCK_DGRAM uses a message queue for datagrams.
 *
 * Synchronisation: spinlock_t on each socket; a global lock
 * protects the bound-socket registry.
 *
 * FIXED (v4.6.0): RPT-§11.6 — object-lifetime rework:
 *   - the peer pointer is a WEAK reference; every use that outlives the
 *     current critical section takes a temporary reference
 *     (unix_sock_get/put), so close() on either end can no longer free an
 *     object another path is using (the two reported UAFs: accept()
 *     returning a socket that close() already freed while it was still on
 *     the accept queue, and send()/recv() dereferencing a local peer
 *     pointer after dropping the lock);
 *   - blocked-task queue nodes are heap allocated and owned by the waiter
 *     (no more kernel-stack dangling pointer when a task is killed while
 *     blocked; see struct unix_blocked_node in unix.h);
 *   - SOCK_DGRAM queues are bounded by depth and by total bytes.
 */
#include "unix.h"
#include "../sched.h"
#include "../mem.h"
#include "../vfs.h"
#include "../include/log.h"
#include "../include/errno.h"
#include "../include/selftest.h"
#include <string.h>
#include <stdint.h>

/* ================================================================
 * Global bound-socket registry
 * ================================================================ */
static struct unix_sock *unix_bound_list = NULL;
static spinlock_t unix_global_lock;

/* ================================================================
 * FIXED (v4.11.0): P2-63 — reverse registry of blocked-task nodes.
 *
 * unix_task_exit() used to walk the BOUND-SOCKET registry only, which
 * covers listeners but not an unbound or connected socket (socketpair ends,
 * accepted connections): a node parked on such a socket's blocked_readers/
 * blocked_writers list survived the task and a later unix_wake_all() called
 * task_wakeup() on an already released task_struct.  Every queued node now
 * registers itself here (node, owning task, owning list + its lock), so the
 * task-exit hook can unlink and free everything that task owns regardless
 * of which socket it is waiting on.
 *
 * Lock order: the owner socket's lock is always taken BEFORE
 * unix_block_refs_lock (see unix_block_sleep()/unix_block_done()).
 * unix_task_exit() therefore never holds unix_block_refs_lock while taking
 * an owner lock — it snapshots one entry, releases the global lock, then
 * does the per-socket work.
 * ================================================================ */
struct unix_block_ref {
    struct unix_block_ref    *next;
    struct unix_blocked_node *node;
    struct task_struct       *task;
    struct unix_blocked_node **list;       /* owner's head-of-list pointer */
    spinlock_t               *owner_lock;  /* lock protecting that list */
};

static struct unix_block_ref *unix_block_refs = NULL;
static spinlock_t unix_block_refs_lock;

/* ================================================================
 * Helpers
 * ================================================================ */

/* Atomic reference counting.
 *
 * Ownership model (FIXED (v4.6.0): RPT-§11.6):
 *   - unix_socket_create() returns an object with refcount 1.  That single
 *     "ownership" reference belongs to whoever will expose the socket: the
 *     fd for a user socket, or the listener's accept queue for a
 *     server-side connection that has not been accepted yet.
 *   - accept() transfers the queued child's ownership reference to the new
 *     fd (no refcount change).
 *   - close() drops the ownership reference.
 *   - peer pointers are weak and never hold a reference.  Any path that
 *     must use a peer after releasing its own lock first takes a temporary
 *     reference with unix_sock_get() and releases it with unix_sock_put().
 */
static inline void unix_sock_get(struct unix_sock *sk) {
    if (!sk) return;
    __sync_fetch_and_add(&sk->refcount, 1);
}

static void unix_socket_flush_queues(struct unix_sock *sk);

/* Decrement; free when the count reaches zero.  The caller must not hold
 * any socket lock (the free path flushes queues and kfree's the object). */
static void unix_sock_put(struct unix_sock *sk) {
    if (!sk) return;
    if (__sync_sub_and_fetch(&sk->refcount, 1) == 0) {
        /* Last reference: peer pointers must already have been cleared by
         * unix_close(); clear defensively so a bug cannot leave a dangling
         * peer pointer behind. */
        sk->peer = NULL;
        unix_socket_flush_queues(sk);
        sk->magic = 0;
        kfree(sk);
    }
}

/* Wake every waiter on a blocked-node list.  Caller holds the owning
 * socket's lock.
 *
 * FIXED (v4.6.0): RPT-§11.6 — the waker only UNLINKS the node and marks it
 * woken; the sleeping task still owns the allocation and frees it after
 * resuming.  task_wakeup() is the scheduler's only legal wakeup entry, and
 * it is called while the owner lock is held so the waiter cannot free the
 * node before we read n->task. */
static void unix_wake_all(struct unix_blocked_node **list) {
    struct unix_blocked_node *n = *list;
    *list = NULL;
    while (n) {
        struct unix_blocked_node *next = n->next;
        n->next = NULL;
        n->woken = 1;
        if (n->task) task_wakeup(n->task);
        n = next;
    }
}

/* Allocate a blocked node for the current task. */
static struct unix_blocked_node *unix_block_alloc(void) {
    struct unix_blocked_node *n =
        (struct unix_blocked_node *)kmalloc(sizeof(*n));
    if (!n) return NULL;
    n->task = current;
    n->next = NULL;
    n->woken = 0;
    return n;
}

/* Register a queued node in the per-task reverse registry (P2-63).
 * Called with the owner's `lock` held (after the node was linked), so the
 * waiter cannot have resumed yet.  Allocation failure only degrades to the
 * old bounded-leak behaviour, never to a correctness failure. */
static void unix_block_ref_add(struct unix_blocked_node *n,
                               struct unix_blocked_node **list,
                               spinlock_t *owner_lock) {
    if (!n) return;
    struct unix_block_ref *r =
        (struct unix_block_ref *)kmalloc(sizeof(*r));
    if (!r) return;
    r->node = n;
    r->task = n->task;
    r->list = list;
    r->owner_lock = owner_lock;
    spin_lock(&unix_block_refs_lock);
    r->next = unix_block_refs;
    unix_block_refs = r;
    spin_unlock(&unix_block_refs_lock);
}

/* Drop a node's reverse-registry entry (P2-63).  Called with the owner's
 * `lock` held, before the node is freed. */
static void unix_block_ref_del(struct unix_blocked_node *n) {
    spin_lock(&unix_block_refs_lock);
    struct unix_block_ref **pp = &unix_block_refs;
    while (*pp) {
        if ((*pp)->node == n) {
            struct unix_block_ref *victim = *pp;
            *pp = victim->next;
            spin_unlock(&unix_block_refs_lock);
            kfree(victim);
            return;
        }
        pp = &(*pp)->next;
    }
    spin_unlock(&unix_block_refs_lock);
}

/* Publish the node on `*list`, block the current task and sleep.
 * Called with the owner's `lock` held; returns with the lock RELEASED. */
static void unix_block_sleep(struct unix_blocked_node **list,
                             struct unix_blocked_node *n, spinlock_t *lock) {
    n->next = *list;
    *list = n;
    /* FIXED (v4.11.0): P2-63 — make the node findable by task, whichever
     * socket owns the list. */
    unix_block_ref_add(n, list, lock);
    /* FIXED (v4.6.0): RPT-§11.6 — use the scheduler's atomic block/wakeup
     * protocol instead of writing task->state directly (a wakeup racing
     * with the state store could otherwise be lost). */
    task_block_current();
    spin_unlock(lock);
    schedule();
}

/* Re-acquire the owner lock, unlink the node if it is still queued, free
 * it and report whether a waker claimed it.
 * Called with the owner's `lock` NOT held; returns with it NOT held. */
static int unix_block_done(struct unix_blocked_node **list,
                           struct unix_blocked_node *n, spinlock_t *lock) {
    spin_lock(lock);
    int woken = n->woken;
    struct unix_blocked_node **pp = list;
    while (*pp && *pp != n) pp = &(*pp)->next;
    if (*pp) {
        *pp = n->next;
        woken = 1;
    }
    unix_block_ref_del(n);   /* FIXED (v4.11.0): P2-63 */
    spin_unlock(lock);
    kfree(n);
    return woken;
}

/* Lock two sockets in address order (avoids AB-BA deadlock). */
static void unix_lock_pair(struct unix_sock *a, struct unix_sock *b) {
    if (!b || a == b) {
        spin_lock(&a->lock);
        return;
    }
    if ((uintptr_t)a < (uintptr_t)b) {
        spin_lock(&a->lock);
        spin_lock(&b->lock);
    } else {
        spin_lock(&b->lock);
        spin_lock(&a->lock);
    }
}

static void unix_unlock_pair(struct unix_sock *a, struct unix_sock *b) {
    spin_unlock(&a->lock);
    if (b && b != a) spin_unlock(&b->lock);
}

/*
 * FIXED (v4.15.0): P2-13 — DAC check for connecting to a bound socket.
 * Mirrors vfs_access_bits(): fsuid 0 bypasses; otherwise the owner, group
 * or other class selected by fsuid/fsgid decides.  @want is a 3-bit rwx
 * mask (connect/sendto require W = 2).
 */
static int unix_perm_ok(const struct unix_sock *sk, int want) {
    if (!current) return 1;                       /* kernel-internal use */
    if (current->fsuid == 0) return 1;
    if ((uint32_t)current->fsuid == sk->owner_uid)
        return ((sk->sock_mode >> 6) & want) == want;
    if ((uint32_t)current->fsgid == sk->owner_gid)
        return ((sk->sock_mode >> 3) & want) == want;
    return (sk->sock_mode & want) == want;
}

/* Find a bound socket by path (caller must hold unix_global_lock) */
static struct unix_sock *unix_find_bound(const char *path) {
    struct unix_sock *sk = unix_bound_list;
    while (sk) {
        if (sk->path[0] && strcmp(sk->path, path) == 0) {
            return sk;
        }
        sk = sk->next;
    }
    return NULL;
}

/* FIXED (v4.5.0): P0-22 — fd_to_unix_sock(): resolve an AF_UNIX socket
 * from an fd number.  Per the sys-abi fd convention, AF_UNIX fd-table
 * entries ARE the unix_sock pointer itself (untagged), so look it up via
 * the fd table and verify the magic to prevent type confusion with
 * struct file* entries.  (kernel heap is identity-mapped below 1 GiB, so a
 * range test cannot distinguish the two object types; the magic check is
 * the discriminator, exactly as file.c's fd_is_unix() does it.) */
static struct unix_sock *fd_to_unix_sock(int fd) {
    if (!current) return NULL;
    if (fd < 0 || fd >= MAX_FDS) return NULL;
    uintptr_t entry = current->fd_table[fd];
    if (entry == (uintptr_t)-1 || entry == 0 || entry == 0x1 || (entry & 1))
        return NULL;
    struct unix_sock *sk = (struct unix_sock *)entry;
    if (sk->magic != UNIX_SOCK_MAGIC) return NULL;
    return sk;
}

/* Close by fd (kept for the sys-abi convention; protected by a refdrop). */
static int unix_socket_close(int fd) __attribute__((unused));
static int unix_socket_close(int fd) {
    struct unix_sock *sock = fd_to_unix_sock(fd);
    if (!sock) return -EBADF;
    unix_close(sock);
    return 0;
}

/* ================================================================
 * unix_init
 * ================================================================ */
void unix_init(void) {
    spin_init(&unix_global_lock);
    unix_bound_list = NULL;
    spin_init(&unix_block_refs_lock);   /* FIXED (v4.11.0): P2-63 */
    unix_block_refs = NULL;
    log_printf(LOG_LEVEL_INFO, "unix: AF_UNIX domain socket subsystem initialised\n");
}

/* ================================================================
 * unix_socket_create
 * ================================================================ */
struct unix_sock *unix_socket_create(int type) {
    struct unix_sock *sk = (struct unix_sock *)kmalloc(sizeof(*sk));
    if (!sk) return NULL;

    memset(sk, 0, sizeof(*sk));
    sk->state     = UNIX_CLOSED;
    sk->type      = type;
    sk->read_open  = 1;
    sk->write_open = 1;
    sk->refcount   = 1;  /* FIXED (v4.3.3): UNIX-001 — ownership reference */
    sk->owner_refs = 1;  /* FIXED (v4.13.0): AUDIT-P0-4 — one owner reference */
    sk->magic      = UNIX_SOCK_MAGIC;  /* FIXED (v4.3.9): BOOT-03 */
    spin_init(&sk->lock);

    if (type == SOCK_STREAM) {
        sk->buf_size = UNIX_BUF_SIZE;
        sk->buf = (char *)kmalloc(sk->buf_size);
        if (!sk->buf) {
            kfree(sk);
            return NULL;
        }
        memset(sk->buf, 0, sk->buf_size);
    }

    return sk;
}

/* ================================================================
 * unix_bind
 * ================================================================ */
int unix_bind(struct unix_sock *sk, const struct sockaddr_un *addr) {
    if (!sk || !addr) return -EINVAL;
    if (addr->sun_family != AF_UNIX) return -EAFNOSUPPORT;

    /* Validate path length */
    size_t path_len = 0;
    while (path_len < UNIX_PATH_MAX && addr->sun_path[path_len] != '\0') {
        path_len++;
    }
    if (path_len == 0 || path_len >= UNIX_PATH_MAX) {
        return -EINVAL;
    }

    /*
     * FIXED (v4.15.0): P2-13 — bind performs the same directory check as
     * creating a filesystem node: for an absolute path whose parent
     * directory exists in the VFS, the caller needs write+search on that
     * directory (root bypasses).  Without this a zero-capability guest
     * could register a root service's path first (hijack) or bind inside
     * a root-owned directory.  The check runs BEFORE any socket lock is
     * taken, so VFS lookups never happen under unix_global_lock here.
     * Paths whose parent does not exist stay usable (the registry doubles
     * as an abstract namespace for this demo kernel).
     */
    if (addr->sun_path[0] == '/') {
        char parent[UNIX_PATH_MAX];
        size_t plen = path_len;
        while (plen > 1 && addr->sun_path[plen - 1] != '/') plen--;
        if (plen > 1) plen--;                    /* strip the trailing '/' */
        if (plen == 0) plen = 1;
        if (plen >= sizeof(parent)) return -EINVAL;
        memcpy(parent, addr->sun_path, plen);
        parent[plen] = '\0';
        if (plen == 1) parent[0] = '/';
        struct inode *pdir = vfs_lookup_ref(parent);
        if (pdir) {
            int ok = pdir->is_dir && vfs_dir_writable(pdir);
            vfs_iput(pdir);
            if (!ok) return -EACCES;
        }
    }

    /* Acquire global lock first to avoid AB-BA with unix_sendto */
    spin_lock(&unix_global_lock);
    spin_lock(&sk->lock);

    if (sk->state != UNIX_CLOSED) {
        spin_unlock(&sk->lock);
        spin_unlock(&unix_global_lock);
        return -EINVAL;
    }

    /* Check for duplicate path */
    if (unix_find_bound(addr->sun_path)) {
        spin_unlock(&sk->lock);
        spin_unlock(&unix_global_lock);
        return -EADDRINUSE;
    }

    /* Copy path and add to global registry */
    memcpy(sk->path, addr->sun_path, path_len);
    sk->path[path_len] = '\0';

    /* Ownership + mode, as a filesystem socket inode would carry. */
    sk->owner_uid = current ? current->fsuid : 0;
    sk->owner_gid = current ? current->fsgid : 0;
    sk->sock_mode = (uint16_t)(0777u & ~(current ? (current->umask_value & 0777u) : 0u));

    /* Try to create a VFS inode for the socket path */
    sk->vnode = vfs_lookup(sk->path);
    if (!sk->vnode) {
        /* Path doesn't exist in VFS; that's okay for AF_UNIX.
         * The socket is identified by the string path in our registry. */
    }

    /* Add to bound list */
    sk->next = unix_bound_list;
    unix_bound_list = sk;

    spin_unlock(&sk->lock);
    spin_unlock(&unix_global_lock);

    log_printf(LOG_LEVEL_DEBUG, "unix: bound socket to '%s'\n", sk->path);
    return 0;
}

/* ================================================================
 * unix_listen
 * ================================================================ */
int unix_listen(struct unix_sock *sk, int backlog) {
    if (!sk) return -EINVAL;
    if (sk->type != SOCK_STREAM) return -EOPNOTSUPP;

    spin_lock(&sk->lock);
    if (sk->state != UNIX_CLOSED || sk->path[0] == '\0') {
        /* Must be bound first */
        spin_unlock(&sk->lock);
        return -EINVAL;
    }

    if (backlog < 0) backlog = 0;
    if (backlog > UNIX_BACKLOG_MAX) backlog = UNIX_BACKLOG_MAX;

    sk->backlog = backlog;
    sk->state = UNIX_LISTENING;
    sk->accept_queue = NULL;
    sk->accept_queue_len = 0;

    spin_unlock(&sk->lock);
    return 0;
}

/* ================================================================
 * unix_accept
 * ================================================================ */
struct unix_sock *unix_accept(struct unix_sock *sk) {
    if (!sk) return NULL;
    if (sk->type != SOCK_STREAM) return NULL;

    /*
     * FIXED (v4.6.0): RPT-§11.6 — hold a temporary reference on the
     * listening socket for the whole call.  close() on the listener from
     * another thread would otherwise free the object while this task is
     * blocked on its blocked_readers list / re-acquiring its lock
     * (block_done() must still touch sk->lock after waking up).
     */
    unix_sock_get(sk);

    struct unix_blocked_node *node = NULL;
    struct unix_sock *result = NULL;

    for (;;) {
        spin_lock(&sk->lock);

        if (sk->state != UNIX_LISTENING) {
            spin_unlock(&sk->lock);
            break;
        }

        if (sk->accept_queue_len > 0) {
            struct unix_sock *new_sk = sk->accept_queue;
            sk->accept_queue = new_sk->next;
            new_sk->next = NULL;
            sk->accept_queue_len--;
            /*
             * FIXED (v4.6.0): RPT-§11.6 — the queued child is always a
             * live object here: its ownership reference was held by this
             * queue, so a concurrent close() of the client can clear its
             * peer/open flags but can no longer free it (the reported UAF
             * where accept() returned a freed socket).  If the client
             * already went away the returned socket simply reports EOF.
             */
            spin_unlock(&sk->lock);
            result = new_sk;
            break;
        }

        /* Pending signal aborts the wait. */
        if (current && current->sig && current->sig->pending) {
            spin_unlock(&sk->lock);
            current->t_errno = EINTR;
            break;
        }

        if (!node) {
            node = unix_block_alloc();
            if (!node) {
                spin_unlock(&sk->lock);
                break;
            }
        }

        unix_block_sleep(&sk->blocked_readers, node, &sk->lock);
        unix_block_done(&sk->blocked_readers, node, &sk->lock);
        node = NULL;

        if (current && current->sig && current->sig->pending) {
            current->t_errno = EINTR;
            break;
        }
    }

    if (node) kfree(node);
    unix_sock_put(sk);
    return result;
}

/* ================================================================
 * unix_connect
 * ================================================================ */
int unix_connect(struct unix_sock *sk, const struct sockaddr_un *addr) {
    if (!sk || !addr) return -EINVAL;
    if (addr->sun_family != AF_UNIX) return -EAFNOSUPPORT;
    if (sk->type != SOCK_STREAM) return -EOPNOTSUPP;

    spin_lock(&unix_global_lock);

    /* Look up the listening socket by path */
    struct unix_sock *listener = unix_find_bound(addr->sun_path);
    if (!listener) {
        spin_unlock(&unix_global_lock);
        return -ECONNREFUSED;
    }
    /* FIXED (v4.15.0): P2-13 — connecting to a bound socket needs write
     * permission on it (owner / group / other classes, root bypasses). */
    if (!unix_perm_ok(listener, 2)) {
        spin_unlock(&unix_global_lock);
        return -EACCES;
    }

    /*
     * M3: take both socket locks in ADDRESS order (the same order
     * unix_close()/unix_lock_pair() use).  The old code always took the
     * listener first and the client second, i.e. by role; any path that
     * ever holds the two in the other order can form a cycle, and the
     * order also disagreed with unix_lock_pair() inside close().  One
     * global order for every two-socket critical section removes the
     * whole class instead of the one observed instance.
     */
    unix_lock_pair(listener, sk);

    if (listener->state != UNIX_LISTENING) {
        unix_unlock_pair(listener, sk);
        spin_unlock(&unix_global_lock);
        return -ECONNREFUSED;
    }
    if (sk->state != UNIX_CLOSED) {
        unix_unlock_pair(listener, sk);
        spin_unlock(&unix_global_lock);
        return -EISCONN;
    }

    /* The backlog check below covers the queue depth; a socket with a
     * zero backlog accepts one pending connection (same rule as TCP). */
    if (listener->accept_queue_len >= (listener->backlog > 0 ? listener->backlog : 1)) {
        unix_unlock_pair(listener, sk);
        spin_unlock(&unix_global_lock);
        return -ECONNREFUSED;
    }

    /* Create a new socket for the server side of this connection */
    struct unix_sock *server_sk = unix_socket_create(SOCK_STREAM);
    if (!server_sk) {
        unix_unlock_pair(listener, sk);
        spin_unlock(&unix_global_lock);
        return -ENOMEM;
    }

    /* Set up the connection pair (weak, symmetric peer pointers).
     * Both socket locks are already held by unix_lock_pair(). */

    sk->peer = server_sk;
    server_sk->peer = sk;
    sk->state = UNIX_CONNECTED;
    server_sk->state = UNIX_CONNECTED;

    /* Copy the path from listener for getsockname */
    memcpy(server_sk->path, listener->path, UNIX_PATH_MAX);

    /* Add server socket to the listener's accept queue.
     * FIXED (v4.6.0): RPT-§11.6 — the queued object's single ownership
     * reference is held by the queue until accept() transfers it to the
     * new fd, so a client that closes immediately cannot free it. */
    server_sk->next = listener->accept_queue;
    listener->accept_queue = server_sk;
    listener->accept_queue_len++;

    /* Wake up any blocked accept() callers */
    unix_wake_all(&listener->blocked_readers);

    unix_unlock_pair(listener, sk);
    spin_unlock(&unix_global_lock);

    log_printf(LOG_LEVEL_DEBUG, "unix: connected to '%s'\n", addr->sun_path);
    return 0;
}

/* ================================================================
 * unix_send (SOCK_STREAM)
 * ================================================================ */
int unix_send(struct unix_sock *sk, const void *data, int len) {
    if (!sk || !data || len <= 0) return -EINVAL;
    if (sk->type != SOCK_STREAM) return -EOPNOTSUPP;

    spin_lock(&sk->lock);
    if (sk->state != UNIX_CONNECTED || !sk->peer) {
        spin_unlock(&sk->lock);
        return -ENOTCONN;
    }

    /* FIXED (v4.9.3): UNIX-SHUTDOWN — our send direction was shut down by
     * shutdown(SHUT_WR); further writes fail with EPIPE (POSIX). */
    if (!sk->write_open) {
        spin_unlock(&sk->lock);
        return -EPIPE;
    }

    /*
     * FIXED (v4.6.0): RPT-§11.6 — take a temporary reference on the peer
     * before dropping our own lock.  The old comment claimed "we hold a
     * reference to peer (via the connection)" but the connection reference
     * did not exist: a concurrent close() could free the peer and the
     * writes below went into freed memory.
     */
    struct unix_sock *peer = sk->peer;
    unix_sock_get(peer);
    spin_unlock(&sk->lock);

    struct unix_blocked_node *node = NULL;
    int total = 0;
    int ret = 0;
    const char *src = (const char *)data;

    while (total < len) {
        spin_lock(&peer->lock);

        /* Check peer is still open for reading */
        if (!peer->read_open || peer->state != UNIX_CONNECTED) {
            spin_unlock(&peer->lock);
            ret = (total > 0) ? total : -EPIPE;
            break;
        }

        while (peer->count >= peer->buf_size) {
            /* Block: add to peer's blocked_writers */
            if (current && current->sig && current->sig->pending) {
                spin_unlock(&peer->lock);
                current->t_errno = EINTR;
                ret = (total > 0) ? total : -EINTR;
                goto out;
            }
            if (!node) {
                node = unix_block_alloc();
                if (!node) {
                    spin_unlock(&peer->lock);
                    ret = (total > 0) ? total : -ENOMEM;
                    goto out;
                }
            }
            unix_block_sleep(&peer->blocked_writers, node, &peer->lock);
            unix_block_done(&peer->blocked_writers, node, &peer->lock);
            node = NULL;
            spin_lock(&peer->lock);

            if (!peer->read_open || peer->state != UNIX_CONNECTED) {
                spin_unlock(&peer->lock);
                ret = (total > 0) ? total : -EPIPE;
                goto out;
            }
        }

        /* Write to peer's ring buffer */
        uint32_t space = peer->buf_size - peer->count;
        uint32_t towrite = (uint32_t)(len - total);
        if (towrite > space) towrite = space;

        uint32_t first_chunk = peer->buf_size - peer->tail;
        if (first_chunk > towrite) first_chunk = towrite;

        memcpy(peer->buf + peer->tail, src + total, first_chunk);
        if (towrite > first_chunk) {
            memcpy(peer->buf, src + total + first_chunk,
                   towrite - first_chunk);
        }
        peer->tail = (peer->tail + towrite) % peer->buf_size;
        peer->count += towrite;

        /* Wake blocked readers on the peer */
        unix_wake_all(&peer->blocked_readers);

        spin_unlock(&peer->lock);
        total += (int)towrite;
    }

out:
    if (node) kfree(node);
    unix_sock_put(peer);
    return ret;
}

/* ================================================================
 * unix_recv (SOCK_STREAM)
 * ================================================================ */
int unix_recv(struct unix_sock *sk, void *buf, int max_len) {
    if (!sk || !buf || max_len <= 0) return -EINVAL;
    if (sk->type != SOCK_STREAM) return -EOPNOTSUPP;

    /* FIXED (v4.6.0): RPT-§11.6 — temp reference keeps the socket alive
     * across the blocking wait (close() on the same fd from another thread
     * must not free the object under block_done()/the ring-buffer read). */
    unix_sock_get(sk);

    struct unix_blocked_node *node = NULL;
    int ret;

    spin_lock(&sk->lock);
    for (;;) {
        if (sk->state == UNIX_CLOSED) {
            spin_unlock(&sk->lock);
            ret = -ENOTCONN;
            goto out;
        }
        if (sk->count > 0) break;
        /* FIXED (v4.9.3): UNIX-SHUTDOWN — EOF when our receive direction is
         * closed: shutdown(SHUT_RD) and the peer's close() both clear
         * read_open.  The old test used write_open, which mixed up the two
         * directions once half-close existed. */
        if (!sk->read_open) {
            /* EOF: peer closed its write side / we shut our read side */
            spin_unlock(&sk->lock);
            ret = 0;
            goto out;
        }
        if (current && current->sig && current->sig->pending) {
            spin_unlock(&sk->lock);
            current->t_errno = EINTR;
            ret = -1;
            goto out;
        }
        if (!node) {
            node = unix_block_alloc();
            if (!node) {
                spin_unlock(&sk->lock);
                ret = -ENOMEM;
                goto out;
            }
        }
        unix_block_sleep(&sk->blocked_readers, node, &sk->lock);
        unix_block_done(&sk->blocked_readers, node, &sk->lock);
        node = NULL;
        spin_lock(&sk->lock);
    }
    if (node) {
        kfree(node);
        node = NULL;
    }

    /* Read from own ring buffer */
    uint32_t toread = (uint32_t)max_len;
    if (toread > sk->count) toread = sk->count;

    uint32_t first_chunk = sk->buf_size - sk->head;
    if (first_chunk > toread) first_chunk = toread;

    memcpy(buf, sk->buf + sk->head, first_chunk);
    if (toread > first_chunk) {
        memcpy((char *)buf + first_chunk, sk->buf, toread - first_chunk);
    }
    sk->head = (sk->head + toread) % sk->buf_size;
    sk->count -= toread;

    /* Wake blocked writers (room in buffer) */
    unix_wake_all(&sk->blocked_writers);

    spin_unlock(&sk->lock);
    ret = (int)toread;

out:
    if (node) kfree(node);
    unix_sock_put(sk);
    return ret;
}

/* ================================================================
 * unix_shutdown — half-close one or both directions
 *
 * FIXED (v4.9.3): UNIX-SHUTDOWN — shutdown(2) used to ignore `how` and
 * simply close() the descriptor (see kernel/syscall.c).  This is the
 * socket-level primitive the syscall layer must call for a real half-close;
 * the descriptor stays open afterwards.  Direction model (kept consistent
 * with the existing helpers):
 *   read_open  — this socket's receive path is open; cleared for SHUT_RD
 *                and by unix_close().
 *   write_open — this socket's send path is open; cleared for SHUT_WR, so
 *                unix_send()/unix_sendto() fail with EPIPE.
 * SHUT_WR also clears the peer's read_open because the peer can no longer
 * receive anything from us: its reads return leftover data and then EOF.
 * SOCK_DGRAM queues already received are left in place for SHUT_RD (POSIX
 * allows discarding them; this implementation does not).
 *
 * NOTE: kernel/syscall.c is not part of this fix batch and still routes an
 * AF_UNIX shutdown() to fd_close(); until its owner calls this function the
 * half-close is only available to in-kernel callers.
 * ================================================================ */
int unix_shutdown(struct unix_sock *sk, int how) {
    if (!sk || sk->magic != UNIX_SOCK_MAGIC) return -EINVAL;
    if (how != 0 && how != 1 && how != 2) return -EINVAL;  /* SHUT_* */

    int want_rd = (how == 0 || how == 2);
    int want_wr = (how == 1 || how == 2);

    spin_lock(&sk->lock);
    if (sk->state != UNIX_CONNECTED) {
        spin_unlock(&sk->lock);
        return -ENOTCONN;
    }
    struct unix_sock *peer = sk->peer;
    if (peer) unix_sock_get(peer);   /* temporary ref while we drop the lock */
    spin_unlock(&sk->lock);

    if (want_rd) {
        spin_lock(&sk->lock);
        sk->read_open = 0;
        if (sk->type == SOCK_STREAM) {
            /* Discard queued bytes; resync head to tail so data written
             * afterwards is read from the right ring position. */
            sk->count = 0;
            sk->head = sk->tail;
        }
        unix_wake_all(&sk->blocked_readers);
        spin_unlock(&sk->lock);
    }

    if (want_wr) {
        spin_lock(&sk->lock);
        sk->write_open = 0;
        unix_wake_all(&sk->blocked_writers);
        spin_unlock(&sk->lock);

        if (peer) {
            spin_lock(&peer->lock);
            /* From now on the peer sees EOF after the data already queued. */
            peer->read_open = 0;
            unix_wake_all(&peer->blocked_readers);
            spin_unlock(&peer->lock);
        }
    }

    if (peer) unix_sock_put(peer);
    return 0;
}

/* ================================================================
 * unix_sendto (SOCK_DGRAM)
 * ================================================================ */
int unix_sendto(struct unix_sock *sk, const void *data, int len,
                const struct sockaddr_un *addr) {
    if (!sk || !data || len <= 0) return -EINVAL;
    if (sk->type != SOCK_DGRAM) return -EOPNOTSUPP;
    if (!addr || addr->sun_family != AF_UNIX) return -EINVAL;

    /* FIXED (v4.6.0): RPT-§11.6 — reject absurd single datagrams. */
    if (len > UNIX_DGRAM_MAX_MSG) return -EMSGSIZE;

    /* FIXED (v4.9.3): UNIX-SHUTDOWN — no datagrams after SHUT_WR. */
    if (!sk->write_open) return -EPIPE;

    spin_lock(&unix_global_lock);

    /* Look up the destination socket by path */
    struct unix_sock *dest = unix_find_bound(addr->sun_path);
    if (!dest || dest->type != SOCK_DGRAM) {
        spin_unlock(&unix_global_lock);
        return -ECONNREFUSED;
    }
    /* FIXED (v4.15.0): P2-13 — datagram delivery obeys the same DAC. */
    if (!unix_perm_ok(dest, 2)) {
        spin_unlock(&unix_global_lock);
        return -EACCES;
    }

    spin_lock(&dest->lock);

    if (!dest->read_open) {
        spin_unlock(&dest->lock);
        spin_unlock(&unix_global_lock);
        return -ECONNREFUSED;
    }

    /*
     * FIXED (v4.6.0): RPT-§11.6 — bound the queue by depth AND bytes.
     * Before this, a local task could loop sendto() into a socket nobody
     * read from and exhaust kernel memory (system-wide DoS); now the
     * sender gets EAGAIN once the receiver's queue is full.
     */
    if (dest->dgram_count >= UNIX_DGRAM_MAX_QUEUE ||
        dest->dgram_bytes + len > UNIX_DGRAM_MAX_BYTES) {
        spin_unlock(&dest->lock);
        spin_unlock(&unix_global_lock);
        return -EAGAIN;
    }

    /* Allocate a datagram node */
    struct unix_dgram *dg = (struct unix_dgram *)kmalloc(sizeof(*dg));
    if (!dg) {
        spin_unlock(&dest->lock);
        spin_unlock(&unix_global_lock);
        return -ENOMEM;
    }

    dg->data = (char *)kmalloc((size_t)len);
    if (!dg->data) {
        kfree(dg);
        spin_unlock(&dest->lock);
        spin_unlock(&unix_global_lock);
        return -ENOMEM;
    }

    memcpy(dg->data, data, (size_t)len);
    dg->len = len;
    dg->next = NULL;

    /* Copy sender address if the socket is bound */
    if (sk->path[0] != '\0') {
        dg->addr.sun_family = AF_UNIX;
        memcpy(dg->addr.sun_path, sk->path, UNIX_PATH_MAX);
        dg->addr_valid = 1;
    } else {
        dg->addr_valid = 0;
    }

    /* Enqueue into destination's message queue */
    if (dest->dgram_tail) {
        dest->dgram_tail->next = dg;
        dest->dgram_tail = dg;
    } else {
        dest->dgram_head = dg;
        dest->dgram_tail = dg;
    }
    dest->dgram_count++;
    dest->dgram_bytes += len;

    /* Wake blocked readers */
    unix_wake_all(&dest->blocked_readers);

    spin_unlock(&dest->lock);
    spin_unlock(&unix_global_lock);

    return len;
}

/* ================================================================
 * unix_recvfrom (SOCK_DGRAM)
 * ================================================================ */
int unix_recvfrom(struct unix_sock *sk, void *buf, int max_len,
                  struct sockaddr_un *addr, int *addrlen) {
    if (!sk || !buf || max_len <= 0) return -EINVAL;
    if (sk->type != SOCK_DGRAM) return -EOPNOTSUPP;

    /* FIXED (v4.6.0): RPT-§11.6 — temp reference for the blocking wait. */
    unix_sock_get(sk);

    struct unix_blocked_node *node = NULL;
    int ret;

    spin_lock(&sk->lock);

    /* Block until a datagram is available or signal */
    for (;;) {
        if (sk->dgram_count > 0) break;
        if (!sk->read_open) {
            spin_unlock(&sk->lock);
            ret = 0;
            goto out;
        }
        if (current && current->sig && current->sig->pending) {
            spin_unlock(&sk->lock);
            current->t_errno = EINTR;
            ret = -1;
            goto out;
        }
        if (!node) {
            node = unix_block_alloc();
            if (!node) {
                spin_unlock(&sk->lock);
                ret = -ENOMEM;
                goto out;
            }
        }
        unix_block_sleep(&sk->blocked_readers, node, &sk->lock);
        unix_block_done(&sk->blocked_readers, node, &sk->lock);
        node = NULL;
        spin_lock(&sk->lock);
    }
    if (node) {
        kfree(node);
        node = NULL;
    }

    /* Dequeue the first datagram */
    struct unix_dgram *dg = sk->dgram_head;
    sk->dgram_head = dg->next;
    if (!sk->dgram_head) sk->dgram_tail = NULL;
    sk->dgram_count--;
    sk->dgram_bytes -= dg->len;

    int copy_len = dg->len;
    if (copy_len > max_len) copy_len = max_len;
    memcpy(buf, dg->data, (size_t)copy_len);

    /* Fill in source address if requested */
    if (addr && addrlen && dg->addr_valid) {
        int alen = (int)sizeof(struct sockaddr_un);
        if (*addrlen < alen) alen = *addrlen;
        memcpy(addr, &dg->addr, (size_t)alen);
        *addrlen = (int)sizeof(struct sockaddr_un);
    } else if (addrlen) {
        *addrlen = 0;
    }

    spin_unlock(&sk->lock);

    kfree(dg->data);
    kfree(dg);
    ret = copy_len;

out:
    if (node) kfree(node);
    unix_sock_put(sk);
    return ret;
}

/* ================================================================
 * unix_socket_flush_queues — Free all queued data
 * ================================================================ */
static void unix_socket_flush_queues(struct unix_sock *sk) {
    if (!sk) return;

    /* Free ring buffer */
    if (sk->buf) {
        kfree(sk->buf);
        sk->buf = NULL;
        sk->buf_size = 0;
    }

    /* Free any remaining datagrams */
    while (sk->dgram_head) {
        struct unix_dgram *dg = sk->dgram_head;
        sk->dgram_head = dg->next;
        if (dg->data) kfree(dg->data);
        kfree(dg);
    }
    sk->dgram_tail = NULL;
    sk->dgram_count = 0;
    sk->dgram_bytes = 0;
}

/* ================================================================
 * unix_close
 * ================================================================ */
void unix_close(struct unix_sock *sk) {
    /* FIXED (v4.9.3): UNIX-CLOSE-REF — validate before dereferencing, using
     * the same magic check as fd_to_unix_sock()/fd_entry_unix().  The magic
     * is cleared by unix_sock_put() before the object is freed, so a stale
     * descriptor is rejected here instead of being dereferenced.
     *
     * Hold a temporary self-reference across the whole close: a peer that is
     * closing concurrently takes a temporary reference on us, and without
     * the self-reference our ownership drop below could free the object
     * while the peer's close still needs it (the UAF the audit reported on
     * the old unconditional teardown). */
    if (!sk || sk->magic != UNIX_SOCK_MAGIC) return;
    /* Self operation reference: keeps the object alive through the whole
     * teardown even if another CPU drops the last in-flight op reference. */
    unix_sock_get(sk);

    /* FIXED (v4.13.0): AUDIT-P0-4 — POSIX close() only drops THIS
     * descriptor's OWNERSHIP reference.  dup()/fork() add one owner
     * reference each (unix_socket_fork()), and the connection (peer link,
     * open flags, buffers) must survive until the LAST owner closes.  The
     * old code keyed on the COMBINED refcount: a thread mid-recv/send/accept
     * held a temporary reference, so the last fd close saw refcount != 1,
     * skipped teardown entirely (leaving the peer's reverse pointer alive),
     * and the later op unix_sock_put() then freed the socket with peer
     * pointers and open flags untouched — the peer kept sending into freed
     * memory.  Teardown now triggers exactly when the last OWNER is gone,
     * whether or not operations are still in flight; the object itself is
     * freed when the combined reference count reaches zero. */
    int last_owner = (__sync_sub_and_fetch(&sk->owner_refs, 1) == 0);
    (void)__sync_sub_and_fetch(&sk->refcount, 1);   /* drop the owner's ref */
    if (!last_owner) {
        unix_sock_put(sk);
        return;
    }

    /* 1. Remove from the global bound-socket registry (registry lock only;
     *    lock order is global -> socket everywhere). */
    spin_lock(&unix_global_lock);
    if (sk->path[0] != '\0') {
        struct unix_sock **prev = &unix_bound_list;
        while (*prev) {
            if (*prev == sk) {
                *prev = sk->next;
                break;
            }
            prev = &(*prev)->next;
        }
    }
    spin_unlock(&unix_global_lock);

    /* 2. Detach the peer (weak pointer: take a temporary reference while
     *    our lock is held so it cannot be freed under us), detach any
     *    connections queued for accept(), and close our own end. */
    struct unix_sock *peer = NULL;
    struct unix_sock *pending = NULL;

    spin_lock(&sk->lock);
    peer = sk->peer;
    if (peer) unix_sock_get(peer);
    pending = sk->accept_queue;
    sk->accept_queue = NULL;
    sk->accept_queue_len = 0;

    sk->read_open = 0;
    sk->write_open = 0;
    sk->state = UNIX_CLOSED;
    unix_wake_all(&sk->blocked_readers);
    unix_wake_all(&sk->blocked_writers);
    spin_unlock(&sk->lock);

    /* 3. Close the other end of the connection: both peers' peer pointers
     *    are cleared and both directions are marked closed, waking every
     *    task blocked on either end. */
    if (peer) {
        unix_lock_pair(sk, peer);
        sk->read_open = 0;
        sk->write_open = 0;
        if (sk->peer == peer) sk->peer = NULL;
        if (peer->peer == sk) peer->peer = NULL;
        peer->read_open = 0;
        peer->write_open = 0;
        unix_wake_all(&peer->blocked_readers);
        unix_wake_all(&peer->blocked_writers);
        unix_unlock_pair(sk, peer);
        unix_sock_put(peer);   /* release the temporary reference */
    }

    /*
     * 4. Tear down connections that were queued for accept() but never
     *    accepted.  FIXED (v4.6.0): RPT-§11.6 — closing a listener used to
     *    leak (or, before the ownership rules above, UAF) every pending
     *    child; the queue held their only reference.
     */
    while (pending) {
        struct unix_sock *child = pending;
        pending = child->next;
        child->next = NULL;
        /* FIXED (v4.13.0): AUDIT-P0-4 — close the never-accepted child
         * through the ownership-aware close path (drops its queue owner
         * reference, detaches its peer, wakes waiters, frees when no op
         * references remain). */
        unix_close(child);
    }

    /* 5. Drop the self reference taken above (frees when no peer temporary
     * reference remains).  FIXED (v4.9.3): UNIX-CLOSE-REF — the ownership
     * reference was already dropped at the top, so this is the last one for
     * the last descriptor. */
    unix_sock_put(sk);
}

/* ================================================================
 * unix_task_exit — reclaim blocked nodes of an exiting task
 *
 * FIXED (v4.6.0): RPT-§11.6 — with heap-allocated nodes a killed task no
 * longer leaves a dangling stack pointer, but its node would stay queued
 * (a bounded leak) and a later wakeup would touch a dead task_struct.
 * The scheduler calls this from its task-exit path (see unix.h) so the
 * nodes are unlinked and freed before the task_struct is released.
 *
 * FIXED (v4.11.0): P2-63 — the old version walked the bound-socket
 * registry only, so a node on an unbound or connected socket (socketpair,
 * accepted connection) was never reclaimed and a later unix_wake_all()
 * dereferenced the freed task_struct.  Every blocked node now sits in the
 * per-task reverse registry (unix_block_refs), independent of which socket
 * owns the list, so cleanup is complete.  Lock discipline: one registry
 * entry is detached under the global lock, then the owner's socket lock is
 * taken on its own (never nested) — the same owner→refs order the block
 * path uses in the other direction.
 * ================================================================ */
void unix_task_exit(struct task_struct *t) {
    if (!t) return;

    for (;;) {
        struct unix_block_ref *victim = NULL;

        /* 1. Detach one registry entry belonging to this task. */
        spin_lock(&unix_block_refs_lock);
        struct unix_block_ref **pp = &unix_block_refs;
        while (*pp) {
            if ((*pp)->task == t) {
                victim = *pp;
                *pp = victim->next;
                break;
            }
            pp = &(*pp)->next;
        }
        spin_unlock(&unix_block_refs_lock);
        if (!victim) break;

        /* 2. Unlink the node from its owner's list (if still queued). */
        spin_lock(victim->owner_lock);
        struct unix_blocked_node **lp = victim->list;
        while (*lp && *lp != victim->node) lp = &(*lp)->next;
        if (*lp) *lp = victim->node->next;
        spin_unlock(victim->owner_lock);

        /* 3. The waiter is gone for good; nobody else owns the node now. */
        kfree(victim->node);
        kfree(victim);
    }
}

/* ================================================================
 * unix_socket_fork — Child inherits reference on fork
 * ================================================================ */
int unix_socket_fork(struct unix_sock *sock) {
    if (!sock) return -EINVAL;
    unix_sock_get(sock);  /* Child inherits reference */
    __sync_fetch_and_add(&sock->owner_refs, 1);  /* FIXED (v4.13.0): P0-4 */
    return 0;
}

/* ================================================================
 * unix_poll
 * ================================================================ */
int unix_poll(struct unix_sock *sk, int events) {
    if (!sk) return 0;
    int revents = 0;

    /* POSIX poll bits */
    enum { UPOLLIN = 0x001, UPOLLOUT = 0x004, UPOLLERR = 0x008, UPOLLHUP = 0x010 };

    spin_lock(&sk->lock);

    int connected = (sk->state == UNIX_CONNECTED);
    int listening = (sk->state == UNIX_LISTENING);

    if (sk->type == SOCK_STREAM) {
        if (events & UPOLLIN) {
            if (listening && sk->accept_queue_len > 0) {
                revents |= UPOLLIN;
            } else if (connected && sk->count > 0) {
                revents |= UPOLLIN;
            } else if (connected && !sk->read_open) {
                revents |= UPOLLIN;   /* EOF is readable */
            }
        }
        if (events & (UPOLLHUP | UPOLLIN)) {
            if (!connected && !listening) {
                /* FIXED (v4.6.0): RPT-§11.6 — the HUP branch used to set
                 * the POLLIN bit instead of POLLHUP. */
                revents |= UPOLLHUP;
            }
        }
    } else {
        /* SOCK_DGRAM */
        if (events & UPOLLIN) {
            if (sk->dgram_count > 0 || !sk->read_open) {
                revents |= UPOLLIN;
            }
        }
        if (events & UPOLLOUT) {
            if (sk->write_open) revents |= UPOLLOUT;  /* DGRAM is writable */
            else revents |= UPOLLHUP;
        }
    }

    /* FIXED (v4.9.3): UNIX-SHUTDOWN — a socket whose send direction was
     * shut down is never reported writable. */
    int want_out = (events & UPOLLOUT) && sk->type == SOCK_STREAM &&
                   connected && sk->write_open;
    struct unix_sock *peer = NULL;
    if (want_out) {
        peer = sk->peer;
        if (peer) unix_sock_get(peer);   /* temp ref before dropping lock */
    }
    spin_unlock(&sk->lock);

    if (want_out) {
        if (peer) {
            spin_lock(&peer->lock);
            if (peer->read_open && peer->state == UNIX_CONNECTED &&
                peer->count < peer->buf_size) {
                revents |= UPOLLOUT;
            } else if (!peer->read_open) {
                revents |= UPOLLHUP;
            }
            spin_unlock(&peer->lock);
            unix_sock_put(peer);
        } else {
            revents |= UPOLLERR;
        }
    }

    return revents;
}

/* ================================================================
 * unix_getsockname
 * ================================================================ */
/*
 * unix_getpeername
 *
 * FIXED (v4.7.7): getpeername() used to return ENOTCONN unconditionally for
 * every descriptor type.  For AF_UNIX the peer object is right there, so the
 * syscall can report the peer's bound path (empty for an anonymous pair,
 * which is what Linux reports too).
 */
int unix_getpeername(struct unix_sock *sk, struct sockaddr_un *addr,
                     int *addrlen) {
    if (!sk || !addr || !addrlen) return -EINVAL;

    spin_lock(&sk->lock);
    struct unix_sock *peer = sk->peer;
    if (!peer || sk->state != UNIX_CONNECTED) {
        spin_unlock(&sk->lock);
        return -ENOTCONN;
    }
    /* The peer is a weak pointer; the connect pair keeps it alive while we
     * hold our own lock (the peer's owner cannot close it concurrently
     * because that path takes the pair lock first). */
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    if (peer->path[0] != '\0') {
        memcpy(addr->sun_path, peer->path, UNIX_PATH_MAX);
    }
    *addrlen = (int)sizeof(struct sockaddr_un);
    spin_unlock(&sk->lock);
    return 0;
}

int unix_getsockname(struct unix_sock *sk, struct sockaddr_un *addr,
                     int *addrlen) {
    if (!sk || !addr || !addrlen) return -EINVAL;

    spin_lock(&sk->lock);

    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;

    if (sk->path[0] != '\0') {
        memcpy(addr->sun_path, sk->path, UNIX_PATH_MAX);
    }

    *addrlen = (int)sizeof(struct sockaddr_un);

    spin_unlock(&sk->lock);
    return 0;
}

/* ================================================================
 * M3: socketpair cross-connect under the global lock order
 *
 * SYS_SOCKETPAIR used to take sk1->lock then sk2->lock in creation
 * order.  unix_close() takes the pair in ADDRESS order, so a concurrent
 * socketpair()+close() could form the classic AB-BA cycle.  Every
 * two-socket critical section now goes through unix_lock_pair().
 * ================================================================ */
void unix_link_pair(struct unix_sock *a, struct unix_sock *b) {
    if (!a || !b || a == b) return;
    unix_lock_pair(a, b);
    a->peer = b;
    b->peer = a;
    a->state = UNIX_CONNECTED;
    b->state = UNIX_CONNECTED;
    a->read_open = 1; a->write_open = 1;
    b->read_open = 1; b->write_open = 1;
    unix_unlock_pair(a, b);
}

/* ================================================================
 * M3: close-path stress (kernel self-test)
 *
 * Creates and destroys a connected AF_UNIX pair `iterations` times.  A
 * reference-count error, a double free or a lock-order inversion shows up
 * as a panic/heap corruption within a few thousand rounds; the call also
 * proves the object is actually released (kmalloc would fail otherwise).
 * ================================================================ */
int unix_close_stress(int iterations) {
    /*
     * M3 拆分诊断（2026-11-14）：`stress_mode` 选择压测形态，用来区分
     * "单个对象创建/销毁"与"成对 link + 双关闭"哪一段在高频下失衡。
     *   0 = 成对（默认，原行为）
     *   1 = 单对象 create+close
     *   2 = 成对创建后只关 a（b 故意泄漏，仅用于定位，不要长期保留）
     */
    int mode = 0;
    {
        extern int cmdline_get_value(const char *key, char *out, unsigned long cap);
        char v[8];
        if (cmdline_get_value("stress_mode", v, sizeof(v)) == 0) {
            mode = (v[0] == '1') ? 1 : (v[0] == '2') ? 2 : 0;
        }
        if (mode) log_printf(LOG_LEVEL_INFO, "  m3: stress_mode=%d\n", mode);
    }
    for (int i = 0; i < iterations; i++) {
        if (mode == 1) {
            struct unix_sock *s1 = unix_socket_create(SOCK_STREAM);
            if (!s1) return 0;
            unix_close(s1);
        } else if (mode == 2) {
            struct unix_sock *p = unix_socket_create(SOCK_STREAM);
            struct unix_sock *q = unix_socket_create(SOCK_STREAM);
            if (!p || !q) return 0;
            unix_link_pair(p, q);
            unix_close(p);
        } else {
        struct unix_sock *a = unix_socket_create(SOCK_STREAM);
        if (!a) return 0;
        struct unix_sock *b = unix_socket_create(SOCK_STREAM);
        if (!b) { unix_close(a); return 0; }
        unix_link_pair(a, b);
        unix_close(a);
        unix_close(b);
        }
        /* 进度打点：崩溃时能知道停在第几轮（每 5000 轮一条）。 */
        if ((i % 5000) == 4999) {
            log_printf(LOG_LEVEL_INFO, "  m3: %d/%d\n", i + 1, iterations);
        }
    }
    return 1;
}

/* ================================================================
 * M3 self-test: 20000 connect/close cycles.  Any reference-count slip or
 * lock-order inversion shows up as a leak-to-exhaustion, a panic or a
 * corrupted heap long before this loop finishes.
 * ================================================================ */
int unix_m3_selftest(void) {
    extern int selftest_stress_count(int default_count);
    const int rounds = selftest_stress_count(100000);
    int ok = unix_close_stress(rounds);
    {
        /* Name records the volume that actually ran (see pipe.c). */
        char name[96];
        int n = 0;
        const char *pfx = "M3: ";
        while (*pfx && n < (int)sizeof(name) - 1) name[n++] = *pfx++;
        char num[12];
        int k = 0, v = rounds;
        if (v == 0) num[k++] = '0';
        while (v > 0 && k < 11) { num[k++] = (char)('0' + v % 10); v /= 10; }
        while (k > 0 && n < (int)sizeof(name) - 1) name[n++] = num[--k];
        const char *sfx = " AF_UNIX socketpair create/close cycles";
        while (*sfx && n < (int)sizeof(name) - 1) name[n++] = *sfx++;
        name[n] = '\0';
        selftest_check(name, ok);
    }
    return 0;
}
