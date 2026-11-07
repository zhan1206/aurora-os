/*
 * file.c - File descriptor table management (six-way typed dispatch)
 *
 * FIXED (v4.6.0): RPT-§9.1 / RPT-§10.1 — the fd_table used to store six
 * incompatible value kinds in one uintptr_t array (raw struct file*,
 * cap_entry*, console tag 0x1, UDP registry encoding, unix_sock*, TCP
 * socket id) and told them apart by dereferencing the value (cast to
 * cap_entry*, read ->magic).  Any tagged console fd or TCP id that
 * reached such a cast dereferenced an unmapped address; dup(0) +
 * lseek()/ioctl()/fork() was a one-line kernel panic.  fd_close lacked
 * a UDP guard and fd_close_exec lacked console/UDP handling.
 *
 * The table is now a tagged encoding (see syscall.h): bits 63..56 carry
 * FD_ENTRY_* and bits 55..0 the payload.  Everything in this file -
 * fd_alloc/fd_get/fd_close/fd_close_all/fd_close_exec/fd_dup/fd_dup2,
 * fork inheritance and every socket/console helper - dispatches on that
 * tag, so no value is ever reinterpreted as a different type.
 *
 * Descriptor types (syscall.h): FILE, CAP, CONSOLE, UDP, TCP, EPOLL and
 * the legacy untagged UNIX sock pointer (kept raw because
 * kernel/net/unix.c resolves AF_UNIX fds from fd_table directly; only
 * that producer ever writes an untagged slot).
 *
 * TCP and UDP sockets are now real fd-table entries: the payload is the
 * net-stack id, owned through a small reference registry below so that
 * dup()/fork() share the connection and only the last close calls
 * tcp_close()/udp_socket_close().  Before this, sys_socket() returned
 * the raw TCP id as if it were an fd (ids are not fd numbers and never
 * entered the table), and UDP fd allocation failed outright because
 * fd_alloc() rejects a NULL file pointer.
 */
#include "fs.h"
#include "vfs.h"
#include "sched.h"
#include "include/log.h"
#include "include/net.h"   /* UDP/TCP socket API */
#include "net/unix.h"     /* AF_UNIX (v4.2.6) */
#include "capability.h"   /* struct cap_entry */
#include "mem.h"          /* kmalloc/kfree */
#include "syscall.h"      /* fd entry encoding + helper prototypes */
#include <string.h>

/* ================================================================
 * Shared socket / epoll reference registry
 *
 * A UDP slot, a TCP connection id and an epoll instance index are all
 * global net/epoll-layer resources that several descriptors may refer
 * to after dup()/fork().  They must be released only when the LAST
 * descriptor referring to them is closed.
 * ================================================================ */
#define FD_SOCKREF_UDP    1
#define FD_SOCKREF_TCP    2
#define FD_SOCKREF_EPOLL  3

struct fd_sockref {
    int kind;
    int id;
    int refs;
    struct fd_sockref *next;
};

static struct fd_sockref *fd_sockrefs = NULL;
static spinlock_t fd_sockref_lock = { 0 };   /* static zero == unlocked MCS word */

static struct fd_sockref *fd_sockref_find_locked(int kind, int id) {
    for (struct fd_sockref *r = fd_sockrefs; r; r = r->next) {
        if (r->kind == kind && r->id == id) return r;
    }
    return NULL;
}

/* Register a freshly created resource with reference count 1. */
static int fd_sockref_create(int kind, int id) {
    struct fd_sockref *r = (struct fd_sockref *)kmalloc(sizeof(*r));
    if (!r) return -1;
    r->kind = kind;
    r->id   = id;
    r->refs = 1;
    spin_lock(&fd_sockref_lock);
    r->next = fd_sockrefs;
    fd_sockrefs = r;
    spin_unlock(&fd_sockref_lock);
    return 0;
}

/* Add one reference for dup()/fork(). */
static int fd_sockref_get(int kind, int id) {
    int ok = -1;
    spin_lock(&fd_sockref_lock);
    struct fd_sockref *r = fd_sockref_find_locked(kind, id);
    if (r) {
        r->refs++;
        ok = 0;
    }
    spin_unlock(&fd_sockref_lock);
    return ok;
}

/* Drop one reference.  Returns 1 when this was the last one (the caller
 * must then release the underlying resource), 0 while references remain,
 * -1 when the id was not registered. */
static int fd_sockref_put(int kind, int id) {
    int last = -1;
    spin_lock(&fd_sockref_lock);
    struct fd_sockref **pp = &fd_sockrefs;
    while (*pp && !((*pp)->kind == kind && (*pp)->id == id)) pp = &(*pp)->next;
    struct fd_sockref *r = *pp;
    if (r) {
        if (--r->refs <= 0) {
            *pp = r->next;
            last = 1;
        } else {
            last = 0;
        }
    }
    spin_unlock(&fd_sockref_lock);
    if (last == 1) kfree(r);
    return last;
}

static void fd_sockref_release_resource(int kind, int id) {
    switch (kind) {
    case FD_SOCKREF_UDP:   udp_socket_close(id); break;
    case FD_SOCKREF_TCP:   tcp_close(id);        break;
    case FD_SOCKREF_EPOLL: epoll_instance_release(id); break;
    default: break;
    }
}

/* ================================================================
 * Entry encoding helpers
 * ================================================================ */

/* Build a tagged entry; returns FD_ENTRY_FREE when the payload cannot be
 * represented in 56 bits (kernel heap pointers are below 1 GiB, so this
 * only rejects nonsense such as a user-supplied address). */
static uintptr_t fd_entry_make(int type, uintptr_t payload) {
    if (payload > FD_ENTRY_PAYLOAD_MASK) return FD_ENTRY_FREE;
    return FD_ENTRY_MAKE(type, payload);
}

/* Validate a CAP entry payload (tag already checked by the caller). */
static struct cap_entry *fd_entry_cap(uintptr_t payload) {
    if (payload < 0x1000) return NULL;
    struct cap_entry *ce = (struct cap_entry *)(uintptr_t)payload;
    if (ce->magic != CAP_ENTRY_MAGIC) return NULL;
    return ce;
}

/* Validate a UNIX entry payload: the only untagged producer is the
 * AF_UNIX path, and its objects always carry UNIX_SOCK_MAGIC. */
static struct unix_sock *fd_entry_unix(uintptr_t payload) {
    if (payload < 0x1000) return NULL;
    struct unix_sock *sk = (struct unix_sock *)(uintptr_t)payload;
    if (sk->magic != UNIX_SOCK_MAGIC) return NULL;
    return sk;
}

/* Allocate the lowest free fd slot >= 3 (0/1/2 are the console fds,
 * which sys_read/sys_write handle by number unless a real descriptor has
 * been installed there via dup2, e.g. shell redirection). */
static int fd_alloc_slot(struct task_struct *t, uintptr_t entry) {
    if (!t || entry == FD_ENTRY_FREE) return -1;
    for (int i = 3; i < MAX_FDS; ++i) {
        if (t->fd_table[i] == FD_ENTRY_FREE) {
            t->fd_table[i] = entry;
            t->fd_flags[i] = 0;
            return i;
        }
    }
    return -1;
}

void fd_table_init(struct task_struct *t) {
    if (!t) return;
    for (int i = 0; i < MAX_FDS; ++i) {
        t->fd_table[i] = FD_ENTRY_FREE;  /* all bits set = unused */
        t->fd_flags[i] = 0;              /* FIXED (v4.5.0): P0-23 */
    }
}

/* FIXED (v4.5.0): P0-23 — per-fd flag accessors (FD_CLOEXEC) */
uint32_t fd_get_flags(struct task_struct *t, int fd) {
    if (!t || fd < 0 || fd >= MAX_FDS) return 0;
    return t->fd_flags[fd];
}

void fd_set_flags(struct task_struct *t, int fd, uint32_t flags) {
    if (!t || fd < 0 || fd >= MAX_FDS) return;
    t->fd_flags[fd] = flags;
}

/* ================================================================
 * Typed accessors (the only sanctioned way to read fd_table)
 * ================================================================ */

uintptr_t fd_entry_raw(struct task_struct *t, int fd) {
    if (!t || fd < 0 || fd >= MAX_FDS) return FD_ENTRY_FREE;
    return t->fd_table[fd];
}

void fd_entry_clear(struct task_struct *t, int fd) {
    if (!t || fd < 0 || fd >= MAX_FDS) return;
    t->fd_table[fd] = FD_ENTRY_FREE;
    t->fd_flags[fd] = 0;
}

int fd_entry_type_of(struct task_struct *t, int fd) {
    uintptr_t entry = fd_entry_raw(t, fd);
    if (entry == FD_ENTRY_FREE) return -1;
    return FD_ENTRY_GET_TYPE(entry);
}

int fd_console_source(struct task_struct *t, int fd) {
    if (!t || fd < 0 || fd >= MAX_FDS) return -1;
    uintptr_t entry = t->fd_table[fd];
    if (entry == FD_ENTRY_FREE) {
        /* fds 0/1/2 are implicitly the console until a real descriptor is
         * installed on them (shell redirection via dup2). */
        return (fd <= 2) ? fd : -1;
    }
    if (FD_ENTRY_GET_TYPE(entry) != FD_ENTRY_CONSOLE) return -1;
    return (int)FD_ENTRY_GET_PAYLOAD(entry);
}

int fd_udp_slot(struct task_struct *t, int fd) {
    uintptr_t entry = fd_entry_raw(t, fd);
    if (entry == FD_ENTRY_FREE) return -1;
    if (FD_ENTRY_GET_TYPE(entry) != FD_ENTRY_UDP) return -1;
    return FD_UDP_SLOT_OF(FD_ENTRY_GET_PAYLOAD(entry));
}

uint16_t fd_udp_port(struct task_struct *t, int fd) {
    uintptr_t entry = fd_entry_raw(t, fd);
    if (entry == FD_ENTRY_FREE) return 0;
    if (FD_ENTRY_GET_TYPE(entry) != FD_ENTRY_UDP) return 0;
    return FD_UDP_PORT_OF(FD_ENTRY_GET_PAYLOAD(entry));
}

int fd_tcp_id(struct task_struct *t, int fd) {
    uintptr_t entry = fd_entry_raw(t, fd);
    if (entry == FD_ENTRY_FREE) return -1;
    if (FD_ENTRY_GET_TYPE(entry) != FD_ENTRY_TCP) return -1;
    return (int)FD_ENTRY_GET_PAYLOAD(entry);
}

int fd_epoll_index(struct task_struct *t, int fd) {
    uintptr_t entry = fd_entry_raw(t, fd);
    if (entry == FD_ENTRY_FREE) return -1;
    if (FD_ENTRY_GET_TYPE(entry) != FD_ENTRY_EPOLL) return -1;
    return (int)FD_ENTRY_GET_PAYLOAD(entry);
}

struct cap_entry *fd_cap_entry(struct task_struct *t, int fd) {
    uintptr_t entry = fd_entry_raw(t, fd);
    if (entry == FD_ENTRY_FREE) return NULL;
    if (FD_ENTRY_GET_TYPE(entry) != FD_ENTRY_CAP) return NULL;
    return fd_entry_cap(FD_ENTRY_GET_PAYLOAD(entry));
}

struct unix_sock *fd_unix_sock(struct task_struct *t, int fd) {
    uintptr_t entry = fd_entry_raw(t, fd);
    if (entry == FD_ENTRY_FREE) return NULL;
    if (FD_ENTRY_GET_TYPE(entry) != FD_ENTRY_UNIX) return NULL;
    return fd_entry_unix(entry);
}

int fd_udp_set_port(struct task_struct *t, int fd, uint16_t port) {
    uintptr_t entry = fd_entry_raw(t, fd);
    if (entry == FD_ENTRY_FREE) return -1;
    if (FD_ENTRY_GET_TYPE(entry) != FD_ENTRY_UDP) return -1;
    uintptr_t slot = FD_ENTRY_GET_PAYLOAD(entry) & 0xFF;
    t->fd_table[fd] = FD_UDP_MAKE((int)slot, port);
    return 0;
}

/* ================================================================
 * Installation
 * ================================================================ */

int fd_alloc(struct task_struct *t, void *filp) {
    return fd_file_install(t, (struct file *)filp);
}

int fd_file_install(struct task_struct *t, struct file *filp) {
    if (!t || !filp) return -1;
    return fd_alloc_slot(t, fd_entry_make(FD_ENTRY_FILE, (uintptr_t)filp));
}

/* Takes ownership of @entry on success (the caller must not free it). */
int fd_cap_install(struct task_struct *t, struct cap_entry *entry) {
    if (!t || !entry) return -1;
    return fd_alloc_slot(t, fd_entry_make(FD_ENTRY_CAP, (uintptr_t)entry));
}

int fd_unix_install(struct task_struct *t, struct unix_sock *sk) {
    if (!t || !sk) return -1;
    /* Untagged by design: net/unix.c resolves AF_UNIX fds from fd_table. */
    return fd_alloc_slot(t, (uintptr_t)sk);
}

int fd_console_install(struct task_struct *t, int src_fd) {
    if (!t || src_fd < 0 || src_fd > 2) return -1;
    return fd_alloc_slot(t, FD_CONSOLE_MAKE(src_fd));
}

int fd_socket_install(struct task_struct *t, int type, int id) {
    if (!t || id < 0) return -1;
    int kind;
    uintptr_t entry;
    if (type == FD_ENTRY_UDP) {
        kind  = FD_SOCKREF_UDP;
        entry = FD_UDP_MAKE(id, 0);
    } else if (type == FD_ENTRY_TCP) {
        kind  = FD_SOCKREF_TCP;
        entry = FD_TCP_MAKE(id);
    } else {
        return -1;
    }
    int fd = fd_alloc_slot(t, entry);
    if (fd < 0) return -1;
    if (fd_sockref_create(kind, id) != 0) {
        fd_entry_clear(t, fd);
        return -1;
    }
    return fd;
}

int fd_epoll_install(struct task_struct *t, int index) {
    if (!t || index < 0) return -1;
    int fd = fd_alloc_slot(t, FD_EPOLL_MAKE(index));
    if (fd < 0) return -1;
    if (fd_sockref_create(FD_SOCKREF_EPOLL, index) != 0) {
        fd_entry_clear(t, fd);
        return -1;
    }
    return fd;
}

/* ================================================================
 * Generic file access (FILE and CAP entries only)
 *
 * Returns the wrapped struct file* for FILE/CAP entries and NULL for
 * every other descriptor kind.  Callers that support sockets/console
 * dispatch on fd_entry_type_of() first.
 * ================================================================ */
void *fd_get(struct task_struct *t, int fd) {
    uintptr_t entry = fd_entry_raw(t, fd);
    if (entry == FD_ENTRY_FREE) return NULL;
    switch (FD_ENTRY_GET_TYPE(entry)) {
    case FD_ENTRY_FILE:
        return (void *)(uintptr_t)FD_ENTRY_GET_PAYLOAD(entry);
    case FD_ENTRY_CAP: {
        struct cap_entry *ce = fd_entry_cap(FD_ENTRY_GET_PAYLOAD(entry));
        return ce ? ce->file : NULL;
    }
    default:
        return NULL;   /* console / UNIX / UDP / TCP / EPOLL: not a file */
    }
}

int fd_open_path(struct task_struct *t, const char *path) {
    struct file *f = vfs_open(path, 0);
    if (!f) return -1;
    int fd = cap_fd_open(t, f, CAP_READ | CAP_SEEK | CAP_IOCTL);
    if (fd < 0) { vfs_close(f); return -1; }
    return fd;
}

ssize_t fd_read_fd(struct task_struct *t, int fd, void *buf, size_t count) {
    struct file *f = (struct file *)fd_get(t, fd);
    if (!f) return -1;
    return vfs_read(f, buf, count);
}

ssize_t fd_write_fd(struct task_struct *t, int fd, const void *buf, size_t count) {
    struct file *f = (struct file *)fd_get(t, fd);
    if (!f) return -1;
    return vfs_write(f, buf, count);
}

/* ================================================================
 * Close
 *
 * Single dispatch point shared by close(2), exit, exec(CLOEXEC) and the
 * dup2 replacement path.  The slot is cleared BEFORE the resource is
 * released so a re-entrant close (e.g. a filesystem callback touching
 * the same fd) sees a free descriptor, and so a failing release still
 * leaves a consistent table.
 * ================================================================ */
int fd_close(struct task_struct *t, int fd) {
    if (!t || fd < 0 || fd >= MAX_FDS) return -1;
    uintptr_t entry = t->fd_table[fd];
    if (entry == FD_ENTRY_FREE) return -1;

    t->fd_table[fd] = FD_ENTRY_FREE;
    t->fd_flags[fd] = 0;

    /*
     * M3: untagged AF_UNIX sockets.
     *
     * fd_unix_install() stores the raw unix_sock pointer with NO type tag
     * (net/unix.c resolves those fds by magic), so FD_ENTRY_GET_TYPE() on
     * such an entry yields 0 and the switch below fell into `default`:
     * close() cleared the slot but never called unix_close().  Every
     * socketpair()+close() therefore leaked two sockets AND their 64 KiB
     * stream buffers — 20000 iterations (~2.5 GiB) exhausted the heap and
     * the process appeared to hang.  Detect the untagged case first.
     */
    if (FD_ENTRY_GET_TYPE(entry) == 0) {
        struct unix_sock *sk = fd_entry_unix(entry);
        if (sk) {
            unix_close(sk);
            return 0;
        }
    }

    switch (FD_ENTRY_GET_TYPE(entry)) {
    case FD_ENTRY_FILE: {
        struct file *filp = (struct file *)(uintptr_t)FD_ENTRY_GET_PAYLOAD(entry);
        if (filp) vfs_close(filp);
        break;
    }
    case FD_ENTRY_CAP: {
        struct cap_entry *ce = fd_entry_cap(FD_ENTRY_GET_PAYLOAD(entry));
        if (ce) {
            vfs_close((struct file *)ce->file);
            kfree(ce);
        }
        break;
    }
    case FD_ENTRY_CONSOLE:
        break;   /* virtual console descriptor: no kernel resource */
    case FD_ENTRY_UNIX: {
        struct unix_sock *sk = fd_entry_unix(entry);
        if (sk) unix_close(sk);
        break;
    }
    case FD_ENTRY_UDP: {
        uintptr_t payload = FD_ENTRY_GET_PAYLOAD(entry);
        int slot = FD_UDP_SLOT_OF(payload);
        int last = fd_sockref_put(FD_SOCKREF_UDP, slot);
        if (last == 1) fd_sockref_release_resource(FD_SOCKREF_UDP, slot);
        break;
    }
    case FD_ENTRY_TCP: {
        int id = (int)FD_ENTRY_GET_PAYLOAD(entry);
        int last = fd_sockref_put(FD_SOCKREF_TCP, id);
        if (last == 1) fd_sockref_release_resource(FD_SOCKREF_TCP, id);
        break;
    }
    case FD_ENTRY_EPOLL: {
        int idx = (int)FD_ENTRY_GET_PAYLOAD(entry);
        int last = fd_sockref_put(FD_SOCKREF_EPOLL, idx);
        if (last == 1) fd_sockref_release_resource(FD_SOCKREF_EPOLL, idx);
        break;
    }
    default:
        /* Unknown/corrupt tag: the slot is cleared, nothing dereferenced. */
        break;
    }
    return 0;
}

void fd_close_all(struct task_struct *t) {
    if (!t) return;
    for (int i = 0; i < MAX_FDS; ++i) {
        if (t->fd_table[i] != FD_ENTRY_FREE) (void)fd_close(t, i);
    }
}

/*
 * fd_close_exec: Close descriptors marked FD_CLOEXEC before the new
 * image runs, so CLOEXEC fds never leak into the exec'd program.
 *
 * FIXED (v4.5.0): P0-23 — implemented (flags set via F_SETFD, O_CLOEXEC
 * open or pipe2(O_CLOEXEC)).  FIXED (v4.6.0): RPT-§10.1 — the close now
 * runs through the same typed dispatch as every other close path, so
 * dup(1)+FD_CLOEXEC+exec no longer calls vfs_close((struct file*)0x1)
 * and a CLOEXEC UDP/TCP socket no longer leaks its registry slot.
 */
void fd_close_exec(struct task_struct *t) {
    if (!t) return;
    for (int i = 0; i < MAX_FDS; ++i) {
        if (t->fd_table[i] == FD_ENTRY_FREE) continue;
        if (!(t->fd_flags[i] & FD_CLOEXEC)) continue;
        (void)fd_close(t, i);
    }
}

/* ================================================================
 * Duplication
 * ================================================================ */

/* Duplicate one entry into @t at the lowest free slot.  Increments the
 * underlying resource reference for every sharing kind. */
static int fd_dup_entry(struct task_struct *t, uintptr_t entry, int oldfd) {
    int newfd = -1;

    switch (FD_ENTRY_GET_TYPE(entry)) {
    case FD_ENTRY_FILE: {
        struct file *filp = (struct file *)(uintptr_t)FD_ENTRY_GET_PAYLOAD(entry);
        if (!filp) return -1;
        vfs_file_dup(filp);
        newfd = fd_alloc_slot(t, entry);
        if (newfd < 0) vfs_close(filp);   /* roll back the extra reference */
        break;
    }
    case FD_ENTRY_CAP: {
        struct cap_entry *ce = fd_entry_cap(FD_ENTRY_GET_PAYLOAD(entry));
        if (!ce || !ce->file) return -1;
        struct cap_entry *dup = (struct cap_entry *)kmalloc(sizeof(*dup));
        if (!dup) return -1;
        dup->magic = CAP_ENTRY_MAGIC;
        dup->file  = ce->file;
        dup->caps  = ce->caps;
        vfs_file_dup((struct file *)ce->file);
        newfd = fd_cap_install(t, dup);
        if (newfd < 0) {
            vfs_close((struct file *)ce->file);
            kfree(dup);
        }
        break;
    }
    case FD_ENTRY_CONSOLE:
        newfd = fd_alloc_slot(t, entry);
        break;
    case FD_ENTRY_UNIX: {
        struct unix_sock *sk = fd_entry_unix(entry);
        if (!sk) return -1;
        newfd = fd_alloc_slot(t, entry);
        if (newfd < 0) return -1;
        if (unix_socket_fork(sk) != 0) {   /* atomic refcount++ */
            fd_entry_clear(t, newfd);
            return -1;
        }
        break;
    }
    case FD_ENTRY_UDP:
    case FD_ENTRY_TCP: {
        int kind, id;
        if (FD_ENTRY_GET_TYPE(entry) == FD_ENTRY_UDP) {
            kind = FD_SOCKREF_UDP;
            id   = FD_UDP_SLOT_OF(FD_ENTRY_GET_PAYLOAD(entry));
        } else {
            kind = FD_SOCKREF_TCP;
            id   = (int)FD_ENTRY_GET_PAYLOAD(entry);
        }
        newfd = fd_alloc_slot(t, entry);
        if (newfd < 0) return -1;
        if (fd_sockref_get(kind, id) != 0) {
            fd_entry_clear(t, newfd);
            return -1;
        }
        break;
    }
    case FD_ENTRY_EPOLL: {
        int idx = (int)FD_ENTRY_GET_PAYLOAD(entry);
        newfd = fd_alloc_slot(t, entry);
        if (newfd < 0) return -1;
        if (fd_sockref_get(FD_SOCKREF_EPOLL, idx) != 0) {
            fd_entry_clear(t, newfd);
            return -1;
        }
        break;
    }
    default:
        return -1;
    }

    if (newfd >= 0) t->fd_flags[newfd] = t->fd_flags[oldfd];
    return newfd;
}

/*
 * fd_dup: POSIX dup().  fds 0/1/2 are the implicit console when no real
 * descriptor is installed on them, so dup(0/1/2) installs a CONSOLE
 * descriptor tag instead of dereferencing a non-existent table entry.
 */
int fd_dup(struct task_struct *t, int oldfd) {
    if (!t || oldfd < 0 || oldfd >= MAX_FDS) return -1;

    uintptr_t entry = t->fd_table[oldfd];
    if (entry == FD_ENTRY_FREE) {
        if (oldfd > 2) return -1;
        return fd_console_install(t, oldfd);
    }
    return fd_dup_entry(t, entry, oldfd);
}

/*
 * fd_dup2: POSIX dup2().  Supports redirecting onto fds 0/1/2 (the shell
 * uses this for pipelines and redirection); a real descriptor installed
 * there takes precedence over the implicit console in sys_read/write.
 */
int fd_dup2(struct task_struct *t, int oldfd, int newfd) {
    if (!t) return -1;
    if (oldfd < 0 || oldfd >= MAX_FDS) return -1;
    if (newfd < 0 || newfd >= MAX_FDS) return -1;

    uintptr_t old_entry = t->fd_table[oldfd];
    int old_virtual_console = (old_entry == FD_ENTRY_FREE && oldfd <= 2);
    if (old_entry == FD_ENTRY_FREE && !old_virtual_console) return -1;
    if (oldfd == newfd) return newfd;

    /* Validate oldfd first (POSIX: on failure newfd must stay untouched),
     * then release whatever currently occupies newfd. */
    int dupfd = fd_dup(t, oldfd);
    if (dupfd < 0) return -1;

    uintptr_t dup_entry = t->fd_table[dupfd];
    uint32_t  dup_flags = t->fd_flags[dupfd];
    if (dupfd != newfd) {
        if (t->fd_table[newfd] != FD_ENTRY_FREE) (void)fd_close(t, newfd);
        t->fd_table[dupfd] = FD_ENTRY_FREE;
        t->fd_flags[dupfd] = 0;
        t->fd_table[newfd] = dup_entry;
        t->fd_flags[newfd] = dup_flags;
    }
    return newfd;
}

/* ================================================================
 * fork() inheritance
 *
 * Called after create_task() (which zero-initialises the child table).
 * Every sharing kind gets its reference bumped exactly once; entries
 * that fail to duplicate are left closed in the child (fail closed)
 * instead of leaking a half-valid slot.
 * ================================================================ */
void fd_fork_inherit(struct task_struct *parent, struct task_struct *child) {
    if (!parent || !child) return;

    for (int i = 0; i < MAX_FDS; ++i) {
        uintptr_t entry = parent->fd_table[i];
        child->fd_table[i] = FD_ENTRY_FREE;
        child->fd_flags[i] = parent->fd_flags[i];
        if (entry == FD_ENTRY_FREE) continue;

        switch (FD_ENTRY_GET_TYPE(entry)) {
        case FD_ENTRY_FILE: {
            struct file *filp = (struct file *)(uintptr_t)FD_ENTRY_GET_PAYLOAD(entry);
            if (!filp) break;
            vfs_file_dup(filp);
            child->fd_table[i] = entry;
            break;
        }
        case FD_ENTRY_CAP: {
            struct cap_entry *ce = fd_entry_cap(FD_ENTRY_GET_PAYLOAD(entry));
            if (!ce || !ce->file) break;
            struct cap_entry *dup = (struct cap_entry *)kmalloc(sizeof(*dup));
            if (!dup) break;
            dup->magic = CAP_ENTRY_MAGIC;
            dup->file  = ce->file;
            dup->caps  = ce->caps;
            vfs_file_dup((struct file *)ce->file);
            child->fd_table[i] = fd_entry_make(FD_ENTRY_CAP, (uintptr_t)dup);
            break;
        }
        case FD_ENTRY_CONSOLE:
            child->fd_table[i] = entry;
            break;
        case FD_ENTRY_UNIX: {
            struct unix_sock *sk = fd_entry_unix(entry);
            if (!sk) break;
            if (unix_socket_fork(sk) != 0) break;
            child->fd_table[i] = entry;
            break;
        }
        case FD_ENTRY_UDP:
        case FD_ENTRY_TCP: {
            int kind, id;
            if (FD_ENTRY_GET_TYPE(entry) == FD_ENTRY_UDP) {
                kind = FD_SOCKREF_UDP;
                id   = FD_UDP_SLOT_OF(FD_ENTRY_GET_PAYLOAD(entry));
            } else {
                kind = FD_SOCKREF_TCP;
                id   = (int)FD_ENTRY_GET_PAYLOAD(entry);
            }
            if (fd_sockref_get(kind, id) != 0) break;
            child->fd_table[i] = entry;
            break;
        }
        case FD_ENTRY_EPOLL: {
            int idx = (int)FD_ENTRY_GET_PAYLOAD(entry);
            if (fd_sockref_get(FD_SOCKREF_EPOLL, idx) != 0) break;
            child->fd_table[i] = entry;
            break;
        }
        default:
            break;
        }
    }
}
