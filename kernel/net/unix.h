/*
 * unix.h - AF_UNIX (Unix domain sockets) definitions
 *
 * Implements local IPC via filesystem-path-addressed sockets.
 * Supports SOCK_STREAM (ring-buffer, pipe-like) and SOCK_DGRAM
 * (message queue).  Synchronisation via kernel spinlocks.
 */
#ifndef UNIX_H
#define UNIX_H

#include <stdint.h>
#include <stddef.h>
#include "../smp.h"
#include "../fs.h"

/* ================================================================
 * Address family & constants
 * ================================================================ */
#define AF_UNIX            1
#define AF_LOCAL           1

#define UNIX_PATH_MAX      108
#define UNIX_BACKLOG_MAX   128
#define UNIX_BUF_SIZE      65536   /* 64 KiB default ring buffer */

/* Socket types (re-declared here to avoid circular include) */
#ifndef SOCK_STREAM
#define SOCK_STREAM  1
#define SOCK_DGRAM   2
#endif

/* ================================================================
 * Unix socket states
 * ================================================================ */
enum unix_state {
    UNIX_CLOSED,
    UNIX_LISTENING,
    UNIX_CONNECTED,
    UNIX_CONNECTING,
};

/* ================================================================
 * Unix domain socket address
 * ================================================================ */
struct sockaddr_un {
    uint16_t sun_family;               /* AF_UNIX */
    char     sun_path[UNIX_PATH_MAX];  /* filesystem path */
};

/* ================================================================
 * Forward declarations
 * ================================================================ */
struct unix_sock;
struct task_struct;

/* Blocked-task queue node.
 *
 * FIXED (v4.6.0): RPT-§11.6 — the node used to live on the blocking task's
 * KERNEL STACK, so a task killed while blocked left a pointer into a dead
 * stack frame in the socket's blocked list: the next socket event read and
 * woke through it (use-after-free of a kernel stack).  Nodes are now
 * heap-allocated and owned by the WAITER: a waker only unlinks the node
 * and sets ->woken, the waiter always frees it after coming back.  A node
 * belonging to a killed task therefore leaks (bounded, documented) instead
 * of corrupting memory; unix_task_exit() reclaims them when the scheduler
 * supports the exit hook. */
struct unix_blocked_node {
    struct task_struct       *task;
    struct unix_blocked_node *next;
    int                       woken;   /* set by the waker after unlinking */
};

/* Datagram message node (for SOCK_DGRAM message queue) */
struct unix_dgram {
    char                 *data;
    int                   len;
    struct sockaddr_un    addr;
    int                   addr_valid;
    struct unix_dgram    *next;
};

/* FIXED (v4.6.0): RPT-§11.6 — bound the SOCK_DGRAM queue so a local
 * sender looping at a reader-less port cannot drain kmalloc. */
#define UNIX_DGRAM_MAX_QUEUE   64
#define UNIX_DGRAM_MAX_BYTES   (256 * 1024)
#define UNIX_DGRAM_MAX_MSG     (64 * 1024)

/* ================================================================
 * Unix domain socket control block
 * ================================================================ */
struct unix_sock {
    int             state;             /* UNIX_CLOSED / LISTENING / CONNECTED / CONNECTING */
    int             type;              /* SOCK_STREAM or SOCK_DGRAM */
    char            path[UNIX_PATH_MAX]; /* bound filesystem path */
    struct inode   *vnode;             /* VFS inode for the socket pseudo-file */

    /* ---- Ring buffer (SOCK_STREAM) ---- */
    char           *buf;               /* kmalloc'd buffer */
    uint32_t        head;              /* read position */
    uint32_t        tail;              /* write position */
    uint32_t        count;             /* bytes currently in buffer */
    uint32_t        buf_size;          /* total buffer capacity */

    /* ---- Accept queue (SOCK_STREAM listening sockets) ---- */
    struct unix_sock *accept_queue;    /* linked list of pending connections */
    int              accept_queue_len;
    int              backlog;

    /* ---- Connection (SOCK_STREAM connected sockets) ---- */
    struct unix_sock *peer;            /* the other end of the connection */

    /* ---- Linked-list node for accept queue ---- */
    struct unix_sock *next;

    /* ---- Datagram message queue (SOCK_DGRAM) ---- */
    struct unix_dgram *dgram_head;
    struct unix_dgram *dgram_tail;
    int                dgram_count;
    int                dgram_bytes;   /* FIXED (v4.6.0): RPT-§11.6 — byte cap */

    /* ---- Blocked task lists (SOCK_STREAM) ---- */
    struct unix_blocked_node *blocked_readers;
    struct unix_blocked_node *blocked_writers;

    /* ---- Lifecycle ---- */
    spinlock_t       lock;
    int              read_open;        /* 1 = read side still open */
    int              write_open;       /* 1 = write side still open */
    int              refcount;         /* FIXED (v4.3.3): UNIX-001 — atomic refcount (owner + op refs) */
    int              owner_refs;       /* FIXED (v4.13.0): AUDIT-P0-4 — fd/queue ownership references;
                                        * teardown keys on this reaching 0, independent of in-flight
                                        * operation references (refcount - owner_refs). */

    /* FIXED (v4.3.9): BOOT-03 — Magic value to prevent type confusion.
     * fd_to_unix_sock() validates this magic before casting an fd entry
     * to struct unix_sock*, preventing arbitrary pointer dereference. */
    uint32_t         magic;

    /*
     * FIXED (v4.15.0): P2-13 — DAC identity of the bound path.  AF_UNIX
     * sockets live in a string registry rather than as VFS inodes, so the
     * owner/mode a filesystem socket would carry are kept here: bind
     * records the caller's fsuid/fsgid and 0777&~umask, connect/sendto
     * require write permission (root bypasses; owner/group/other classes
     * as in the VFS).
     */
    uint32_t         owner_uid;
    uint32_t         owner_gid;
    uint16_t         sock_mode;
};

#define UNIX_SOCK_MAGIC  0x554E4958  /* "UNIX" */

/* ================================================================
 * Public API
 * ================================================================ */
void unix_init(void);

struct unix_sock *unix_socket_create(int type);
int  unix_bind(struct unix_sock *sk, const struct sockaddr_un *addr);
int  unix_listen(struct unix_sock *sk, int backlog);
struct unix_sock *unix_accept(struct unix_sock *sk);
int  unix_connect(struct unix_sock *sk, const struct sockaddr_un *addr);
int  unix_send(struct unix_sock *sk, const void *data, int len);
int  unix_recv(struct unix_sock *sk, void *buf, int max_len);
int  unix_sendto(struct unix_sock *sk, const void *data, int len,
                 const struct sockaddr_un *addr);
int  unix_recvfrom(struct unix_sock *sk, void *buf, int max_len,
                   struct sockaddr_un *addr, int *addrlen);
void unix_close(struct unix_sock *sk);
/* M3: cross-connect two fresh sockets (socketpair) under the single global
 * socket-lock order.  Both objects must be unconnected; ownership of each
 * stays with the caller. */
void unix_link_pair(struct unix_sock *a, struct unix_sock *b);
/* M3: create/destroy sockets in a loop to prove the close path never
 * deadlocks (called from the kernel self-test). */
int  unix_close_stress(int iterations);
int  unix_socket_fork(struct unix_sock *sock);  /* FIXED (v4.3.3): UNIX-001 */
int  unix_poll(struct unix_sock *sk, int events);
/* FIXED (v4.7.7): peer address for getpeername(). */
int  unix_getpeername(struct unix_sock *sk, struct sockaddr_un *addr,
                      int *addrlen);

int  unix_getsockname(struct unix_sock *sk, struct sockaddr_un *addr,
                      int *addrlen);

/* FIXED (v4.9.3): UNIX-SHUTDOWN — half-close one or both directions without
 * releasing the descriptor (shutdown(2), how = SHUT_RD/SHUT_WR/SHUT_RDWR).
 * Returns 0, -EINVAL for a bad `how`/socket, -ENOTCONN when not connected. */
int  unix_shutdown(struct unix_sock *sk, int how);

/* FIXED (v4.6.0): RPT-§11.6 — scheduler task-exit hook: unlink and free
 * any blocked-queue nodes owned by an exiting task before its
 * task_struct/stack is released.  Needed so a task killed while blocked in
 * accept()/send()/recv() cannot leave a queued node pointing at a dead
 * task (heap nodes removed the stack-frame UAF; this removes the remaining
 * stale-task wakeup).  sched-ipc should call this from its task-exit path. */
void unix_task_exit(struct task_struct *t);

#endif /* UNIX_H */