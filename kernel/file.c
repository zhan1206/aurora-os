/*
 * file.c - File descriptor table management (FIXED)
 *
 * Fixes applied:
 *   - fd_table now uses uintptr_t (not int), eliminating 64→32 bit
 *     pointer truncation. (Report §8.2, issue #1 in §4.1)
 *   - fd_close_all: close all fds on process exit.
 */
#include "fs.h"
#include "vfs.h"
#include "sched.h"
#include "include/log.h"
#include "include/net.h"   /* FIXED (v4.5.1): P1-SOCKOPT — UDP fd encoding */
#include "net/unix.h"     /* AF_UNIX (v4.2.6) */
#include "capability.h"   /* FIXED (v4.2.9): SEC-CAP-FD-TYPE - type check for fd_table */
#include "mem.h"          /* FIXED (v4.5.1): P1-CAP-INTEGRATION — kfree */
#include <string.h>

/* FIXED (v4.2.9): SEC-CAP-FD-TYPE — fd_table entry type tags.
 * cap_fd_* functions share fd_table with fd_* but store cap_entry*
 * pointers instead of raw file* pointers.  These type constants
 * allow fd_get to distinguish and reject capability entries,
 * preventing type confusion that would cause vfs_close to be
 * called on a cap_entry* pointer. */
#define FD_TYPE_FILE  0
#define FD_TYPE_CAP   1

void fd_table_init(struct task_struct *t) {
    for (int i = 0; i < MAX_FDS; ++i) {
        t->fd_table[i] = (uintptr_t)-1;  /* all bits set = unused */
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

int fd_alloc(struct task_struct *t, void *filp) {
    if (!t || !filp) return -1;
    /* FIXED (v4.5.1): P0-FD-RESERVE — never hand out the console fds
     * 0/1/2 (sys_read/sys_write special-case them by number); POSIX
     * allocates the lowest fd from 3 up. */
    for (int i = 3; i < MAX_FDS; ++i) {
        if (t->fd_table[i] == (uintptr_t)-1) {
            t->fd_table[i] = (uintptr_t)filp;
            t->fd_flags[i] = 0;          /* P0-23: fresh fd, no flags */
            return i;
        }
    }
    return -1; /* table full */
}

void *fd_get(struct task_struct *t, int fd) {
    if (!t) return NULL;
    if (fd < 0 || fd >= MAX_FDS) return NULL;
    if (t->fd_table[fd] == (uintptr_t)-1) return NULL;

    /* FIXED (v4.5.1): P1-CAP-INTEGRATION — capability-backed entries
     * wrap the file pointer in a cap_entry; return the wrapped FILE
     * (never the cap_entry itself), so generic file operations work
     * transparently while close paths still free the wrapper.  The
     * magic check keeps raw pointers and other tag types unambiguous. */
    struct cap_entry *entry = (struct cap_entry *)t->fd_table[fd];
    if (entry->magic == CAP_ENTRY_MAGIC) return entry->file;

    return (void *)t->fd_table[fd];
}

/* AF_UNIX (v4.2.6): Check if an fd_table entry is a Unix domain socket.
 * FIXED (v4.5.0): P0-FD-CONFUSION — previously ANY even non-null entry
 * was treated as a unix_sock, so a pipe/file pointer got cast to
 * unix_sock and passed to unix_close(), which hung the kernel during
 * the selftest pipe test (observed in QEMU).  AF_UNIX fd entries ARE the
 * unix_sock pointer itself, so verify the magic field (same convention
 * as fd_to_unix_sock in net/unix.c). */
static inline struct unix_sock *fd_is_unix(uintptr_t entry) {
    if (entry == (uintptr_t)-1 || entry == 0 || entry == 0x1 || (entry & 1))
        return NULL;
    struct unix_sock *sk = (struct unix_sock *)entry;
    if (sk->magic != UNIX_SOCK_MAGIC) return NULL;
    return sk;
}

int fd_close(struct task_struct *t, int fd) {
    if (!t) return -1;
    if (fd < 0 || fd >= MAX_FDS) return -1;
    uintptr_t entry = t->fd_table[fd];
    if (entry == (uintptr_t)-1) return -1;

    /* FIXED (v4.5.1): P0-DUP-CONSOLE — clear dup()'d console fds
     * (tag value shared with syscall.c's CONSOLE_FD_TAG). */
    if (entry == 0x1) {
        t->fd_table[fd] = (uintptr_t)-1;
        t->fd_flags[fd] = 0;
        return 0;
    }

    /* AF_UNIX (v4.2.6) */
    struct unix_sock *usk = fd_is_unix(entry);
    if (usk) {
        unix_close(usk);
        t->fd_table[fd] = (uintptr_t)-1;
        t->fd_flags[fd] = 0;             /* P0-23 */
        return 0;
    }

    /* FIXED (v4.5.1): P1-CAP-INTEGRATION — capability-backed entries
     * must free the wrapper as well as close the file. */
    {
        struct cap_entry *cap = (struct cap_entry *)entry;
        if (cap->magic == CAP_ENTRY_MAGIC) {
            vfs_close((struct file *)cap->file);
            kfree(cap);
            t->fd_table[fd] = (uintptr_t)-1;
            t->fd_flags[fd] = 0;
            return 0;
        }
    }

    vfs_close((struct file *)entry);
    t->fd_table[fd] = (uintptr_t)-1;
    t->fd_flags[fd] = 0;                 /* P0-23 */
    return 0;
}

int fd_open_path(struct task_struct *t, const char *path) {
    struct file *f = vfs_open(path, 0);
    if (!f) return -1;
    /* FIXED (v4.5.1): P1-CAP-INTEGRATION — capability-backed fd */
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

void fd_close_all(struct task_struct *t) {
    if (!t) return;
    for (int i = 0; i < MAX_FDS; ++i) {
        uintptr_t entry = t->fd_table[i];
        if (entry == (uintptr_t)-1) continue;

        /* FIXED (v4.5.1): P0-DUP-CONSOLE — clear console-tagged fds. */
        if (entry == 0x1) {
            t->fd_table[i] = (uintptr_t)-1;
            t->fd_flags[i] = 0;
            continue;
        }

        /* AF_UNIX (v4.2.6) */
        struct unix_sock *usk = fd_is_unix(entry);
        if (usk) {
            unix_close(usk);
            t->fd_table[i] = (uintptr_t)-1;
            t->fd_flags[i] = 0;         /* P0-23 */
            continue;
        }

        /* FIXED (v4.5.1): P1-SOCKOPT — UDP sockets are registry slots
         * encoded in the fd entry (not pointers): release the slot
         * instead of casting the magic to a file pointer. */
        if (UDP_SOCKET_IS_UDP(entry)) {
            udp_socket_close(UDP_SOCKET_GET_SLOT(entry));
            t->fd_table[i] = (uintptr_t)-1;
            t->fd_flags[i] = 0;
            continue;
        }

        /* FIXED (v4.5.1): P1-CAP-INTEGRATION — free the cap wrapper */
        {
            struct cap_entry *cap = (struct cap_entry *)entry;
            if (cap->magic == CAP_ENTRY_MAGIC) {
                vfs_close((struct file *)cap->file);
                kfree(cap);
                t->fd_table[i] = (uintptr_t)-1;
                t->fd_flags[i] = 0;
                continue;
            }
        }

        vfs_close((struct file *)entry);
        t->fd_table[i] = (uintptr_t)-1;
        t->fd_flags[i] = 0;             /* P0-23 */
    }
}

/*
 * fd_close_exec: Close file descriptors marked with FD_CLOEXEC.
 * Called from exec_elf_replace() before the new image runs, so CLOEXEC
 * fds never leak into the new process image.
 *
 * FIXED (v4.5.0): P0-23 — implemented.  Flags live in task_struct
 * fd_flags[] (set via F_SETFD, O_CLOEXEC open, or pipe2(O_CLOEXEC)) and
 * are inherited across fork together with fd_table.  (BUG-PROC-H1)
 */
void fd_close_exec(struct task_struct *t) {
    if (!t) return;
    for (int i = 0; i < MAX_FDS; ++i) {
        uintptr_t entry = t->fd_table[i];
        if (entry == (uintptr_t)-1) continue;
        if (!(t->fd_flags[i] & FD_CLOEXEC)) continue;

        /* AF_UNIX (v4.2.6): socket entries close via unix_close */
        struct unix_sock *usk = fd_is_unix(entry);
        if (usk) {
            unix_close(usk);
        } else {
            vfs_close((struct file *)entry);
        }
        t->fd_table[i] = (uintptr_t)-1;
        t->fd_flags[i] = 0;
    }
}

/*
 * fd_dup: Duplicate a file descriptor (like POSIX dup()).
 * Returns the new fd, or -1 on error.
 */
int fd_dup(struct task_struct *t, int oldfd) {
    if (!t) return -1;
    void *f = fd_get(t, oldfd);
    if (!f) return -1;

    /* AF_UNIX (v4.2.6): For Unix sockets, just share the socket pointer */
    struct unix_sock *usk = fd_is_unix((uintptr_t)f);
    if (usk) {
        spin_lock(&usk->lock);
        usk->refcount++;
        spin_unlock(&usk->lock);
        int newfd = fd_alloc(t, f);
        if (newfd < 0) {
            spin_lock(&usk->lock);
            usk->refcount--;
            spin_unlock(&usk->lock);
        } else {
            t->fd_flags[newfd] = t->fd_flags[oldfd];  /* P0-23 */
        }
        return newfd;
    }

    /* Increment file refcount since both fds share the same file */
    vfs_file_dup((struct file *)f);
    int newfd = fd_alloc(t, f);
    if (newfd < 0) {
        /* Rollback: fd_alloc failed, undo the refcount increment */
        vfs_close((struct file *)f);
    } else {
        t->fd_flags[newfd] = t->fd_flags[oldfd];      /* P0-23 */
    }
    return newfd;
}

/*
 * fd_dup2: Duplicate oldfd to newfd (like POSIX dup2()).
 * If newfd is already open, it is silently closed first.
 * Returns newfd on success, -1 on error.
 */
int fd_dup2(struct task_struct *t, int oldfd, int newfd) {
    if (!t) return -1;
    if (oldfd < 0 || oldfd >= MAX_FDS) return -1;
    if (newfd < 0 || newfd >= MAX_FDS) return -1;
    if (oldfd == newfd) return newfd;

    void *f = fd_get(t, oldfd);
    if (!f) return -1;

    /* Close newfd if already open */
    if (t->fd_table[newfd] != (uintptr_t)-1) {
        fd_close(t, newfd);
    }

    /* AF_UNIX (v4.2.6): For Unix sockets, just share the socket pointer */
    struct unix_sock *usk = fd_is_unix((uintptr_t)f);
    if (usk) {
        spin_lock(&usk->lock);
        usk->refcount++;
        spin_unlock(&usk->lock);
        t->fd_table[newfd] = (uintptr_t)f;
        t->fd_flags[newfd] = t->fd_flags[oldfd];  /* P0-23 */
        return newfd;
    }

    /* Increment file refcount and assign */
    vfs_file_dup((struct file *)f);
    t->fd_table[newfd] = (uintptr_t)f;
    t->fd_flags[newfd] = t->fd_flags[oldfd];      /* P0-23 */
    return newfd;
}
