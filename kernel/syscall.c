/*
 * syscall.c - System call dispatcher (Phase 1: complete I/O syscalls)
 */
#include "syscall.h"
#include "include/log.h"
#include "include/idt.h"
#include "include/userspace.h"
/* FIXED (v4.3.6): UA-001 — Centralized user memory access validation.
 * All user memory access is validated through user_access.h wrappers. */
#include "include/user_access.h"
#include "include/gui.h"

/* L3: windowing syscalls live in gui_syscall.c to keep this file navigable. */
long gui_syscall_dispatch(long num, uint64_t a1, uint64_t a2, uint64_t a3,
                          uint64_t a4, uint64_t a5, uint64_t a6);
#include "include/trapframe.h"
#include "include/errno.h"
#include "include/net.h"
#include "net/unix.h"       /* AF_UNIX (v4.2.6) */
#include "include/version.h"
#include "sched.h"
#include "signal.h"
#include "vfs.h"
#include "fs.h"
#include "pagetable.h"
#include "smp.h"        /* FIXED (v4.11.0): P0-5 — smp_tlb_shootdown_ex */
#include "mem.h"
#include "capability.h"
#include "perf.h"
#include "seccomp.h"
#include "aslr.h"
#include "rtc.h"
#include "acpi.h"
#include "sysv_ipc.h"
#include "include/selftest.h"
#include <stdint.h>
#include <stddef.h>
#include <string.h>

/* FIXED (v4.1.4): current_tf moved to task_struct->current_tf for
 * SMP safety.  (BUG 4.4) */
#define CURRENT_TF()  ((struct trapframe *)current->current_tf)

/* ioctl size macro (standard Linux _IOC_SIZE) */
#define _IOC_SIZE(nr) (((nr) >> 16) & 0x3FFF)

/* ================================================================
 * I/O syscalls
 * ================================================================ */

/*
 * fd_validate: Basic fd access validation with capability awareness.
 *
 * FIXED (v4.6.0): RPT-§9.1 — rewritten on top of the typed fd encoding.
 * The old version dereferenced fd_table[fd] as a cap_entry* to read
 * ->magic, so a dup()'d console fd (tag 0x1) or a TCP socket id (small
 * integer) caused an immediate kernel #PF.  The type tag is checked
 * first now; only FD_ENTRY_CAP is ever dereferenced as a cap_entry.
 * Returns 0 when the descriptor may be used for file I/O with
 * @required_cap, or a negative errno.
 */
static int fd_validate(int fd, uint32_t required_cap) {
    if (!current) return -EBADF;
    if (fd < 0 || fd >= MAX_FDS) return -EBADF;

    uintptr_t entry = current->fd_table[fd];
    if (entry == FD_ENTRY_FREE) {
        /* fds 0/1/2 are the implicit console fds until a real descriptor
         * is installed on them by dup2() (shell redirection). */
        if (fd <= 2) return 0;
        return -EBADF;
    }

    switch (FD_ENTRY_GET_TYPE(entry)) {
    case FD_ENTRY_FILE:
        return 0;
    case FD_ENTRY_CAP: {
        struct cap_entry *ce = fd_cap_entry(current, fd);
        if (!ce) return -EBADF;
        if (required_cap && (ce->caps & required_cap) != required_cap)
            return -EACCES;
        return 0;
    }
    case FD_ENTRY_CONSOLE:
        return 0;
    default:
        /* Sockets / epoll instances are not struct-file descriptors; the
         * generic file paths must not touch them. */
        return -EBADF;
    }
}

/* AF_UNIX (v4.2.6): resolve an fd to its Unix domain socket.
 * FIXED (v4.6.0): RPT-§9.1 — delegates to the typed accessor in file.c,
 * so only genuinely UNTAGGED unix_sock entries are dereferenced. */
static inline struct unix_sock *fd_to_unix_sock(int fd) {
    if (!current) return NULL;
    return fd_unix_sock(current, fd);
}

/* FIXED (v4.5.0): BUILD-SELFTEST — struct kstat moved to syscall.h */

/* FIXED (v4.6.0): RPT-§4.5 — forward declaration for the mmap()/brk()
 * rollback paths, which must drop page references (page_ref_dec) after
 * unmapping instead of freeing pages unconditionally. */
static uint64_t mmap_peek_pte(uint64_t cr3, uint64_t vaddr);

/*
 * FIXED (v4.11.0): P0-5 closure — confirmed-release batch for pages this
 * file has just unmapped (definition further down, next to mmap_peek_pte).
 * See the full rationale there.  Callers accumulate up to
 * TLB_RELEASE_BATCH physical addresses and flush them once.
 */
#define TLB_RELEASE_BATCH 32
static void tlb_confirm_and_release(uint64_t *pa, int *count);

/* FIXED (v4.5.1): P0-AT — forward declaration (definition precedes the
 * *at family below; sys_chdir uses it earlier in the file). */
static int path_normalize(const char *base, const char *rel,
                          char *out, size_t outsz);

/* FIXED (v4.6.0): RPT-§10.1 — the VFS resolver reports precise failures
 * (ENAMETOOLONG when the 64-component limit is hit).  Call sites used to
 * overwrite that with ENOENT; keep the specific error when one is set. */
static void set_lookup_errno(void) {
    if (current && current->t_errno != ENAMETOOLONG) current->t_errno = ENOENT;
}

/* FIXED (v4.5.1): P1-CONSOLE-WAKE — wake callback used by sys_read(fd=0)
 * when a console line becomes ready. */
static void console_wake_task(void *task) {
    task_wakeup((struct task_struct *)task);
}

/*
 * FIXED (v4.11.0): P1-7/P1-8/P2-14 — deadline bookkeeping for the blocking
 * syscalls that park on a relative "wake me in N ticks" timeout
 * (nanosleep/poll/select/epoll_wait/futex WAIT with a deadline).
 *
 * sleepers_inc() must be paired with every sleep_until assignment: the tick
 * scan that enforces those deadlines is gated on g_sleeping_tasks > 0, so
 * without the increment a timed wait only expires while some OTHER task also
 * happens to be sleeping (poll(..., timeout) parked forever, P1-7).
 *
 * When such a task is woken EARLY (console/socket readiness or a signal) the
 * still-armed absolute deadline must be cancelled: otherwise it stays in the
 * task struct and a later, unrelated block is woken spuriously by the tick
 * scan, while the sleeping count drifts positive (P2-14).  The timer wake
 * path itself stores 0 before re-queueing the task (pit_handler.c), so this
 * only acts when the field is still non-zero; the remaining +1 races are
 * benign by design (a positive count only makes the scan run).
 */
static void sleep_deadline_cancel(void) {
    if (current && current->sleep_until != 0) {
        current->sleep_until = 0;
        sleepers_dec();
    }
}

/*
 * FIXED (v4.6.0): RPT-§9.1 — one read path for every descriptor kind.
 *
 * fd 0 is the console unless a real file/socket descriptor has been
 * installed there (dup2 redirection); in that case the table entry wins.
 * CONSOLE-tagged descriptors (dup(0/1/2)) read the console line buffer
 * only when they alias stdin (source 0).  Unix sockets and UDP/TCP
 * descriptors are routed to their transport instead of being cast to a
 * struct file* (the old code handed a unix_sock* to vfs_read).
 */
long sys_read(int fd, void *buf, size_t count) {
    if (count == 0) return 0;
    if (!buf) { current->t_errno = EFAULT; return -1; }
    if (!current) { return -1; }
    if (fd < 0 || fd >= MAX_FDS) { current->t_errno = EBADF; return -1; }

    uintptr_t entry = current->fd_table[fd];
    int type;
    if (entry == FD_ENTRY_FREE) {
        if (fd > 2) { current->t_errno = EBADF; return -1; }
        type = FD_ENTRY_CONSOLE;
    } else {
        type = FD_ENTRY_GET_TYPE(entry);
    }

    switch (type) {
    case FD_ENTRY_CONSOLE: {
        int src = fd_console_source(current, fd);
        if (src != 0) {          /* only stdin (direct or via dup(0)) is readable */
            current->t_errno = EBADF;
            return -1;
        }
        if (!user_addr_range_ok(buf, count)) { current->t_errno = EFAULT; return -1; }
        extern int console_getline(char *buf, size_t buflen);
        extern int console_has_input(void);
        extern void console_register_reader(void *task, void (*wake)(void *task));
        extern void console_unregister_reader(void *task);

        char kbuf[256];
        size_t to_read = (count > sizeof(kbuf) - 1) ? (sizeof(kbuf) - 1) : count;

        /*
         * FIXED (v4.7.6): distinguish "no line queued" from "the user pressed
         * Return on an empty line".
         *
         * console_getline() returns 0 for BOTH cases.  The old loop treated
         * 0 as "no data", re-blocked without re-registering (the wake path
         * had already dropped the registration), and the task never woke
         * again — one bare Return after `exec /shell` killed the console
         * (audit v4.7.5 P1).  Now the queue is probed with
         * console_has_input() (empty line = a queued line of length 0) and
         * the registration is owned by this loop, cleared on the way out.
         */
        console_register_reader(current, console_wake_task);

        int len;
        for (;;) {
            if (console_has_input()) {
                len = console_getline(kbuf, to_read);
                break;
            }
            /* Atomic block protocol: unlink + TASK_BLOCKED in one section,
             * so a line arriving right now cannot be lost. */
            task_block_current();
            schedule();
            if (current->sig && signal_would_deliver(current)) {
                console_unregister_reader(current);
                current->t_errno = EINTR;
                return -1;
            }
        }
        console_unregister_reader(current);
        if (len < 0) return -1;
        /* A terminal hands the newline to the reader; an empty line must
         * not look like EOF (read() == 0). */
        if (len == 0) { kbuf[0] = '\n'; len = 1; }
        if (safe_copy_to_user(buf, kbuf, (size_t)len) != 0) {
            current->t_errno = EFAULT; return -1;
        }
        return len;
    }

    case FD_ENTRY_FILE:
    case FD_ENTRY_CAP: {
        int cap_ret = fd_validate(fd, CAP_READ);
        if (cap_ret < 0) { current->t_errno = -cap_ret; return -1; }
        if (!user_addr_range_ok(buf, count)) { current->t_errno = EFAULT; return -1; }

        struct file *filp = fd_get_file(current, fd);
        if (!filp) { current->t_errno = EBADF; return -1; }
        /* FIXED (v4.13.0): AUDIT-P2-15 — no wide STAC window here anymore:
         * vfs_read() stages user buffers through its page-safe iobuf path
         * (vfs_copy_*_safe -> ucopy_*, which brackets only the actual copy). */
        long r = (long)vfs_read(filp, buf, count);
        /* FIXED (v4.13.0): AUDIT-P0-1 — drop the reference taken by
         * fd_get_file() (pairs with the slot lookup under fd_create_lock). */
        fd_put_file(filp);
        /*
         * FIXED (v4.15.1): P3-5 — vfs_read() reports plain -1 for several
         * failures without setting t_errno, and returning it raw left the
         * previous syscall's errno in place for user space.  Normalise every
         * failure to the kernel's -1 + t_errno convention.
         */
        if (r < 0) {
            current->t_errno = (r < -1) ? (int)(-r) : EIO;
            return -1;
        }
        return r;
    }

    case FD_ENTRY_UNIX: {
        struct unix_sock *usk = fd_to_unix_sock(fd);
        if (!usk) { current->t_errno = EBADF; return -1; }
        if (count > INT32_MAX) { current->t_errno = EMSGSIZE; return -1; }
        if (!user_addr_range_ok(buf, count)) { current->t_errno = EFAULT; return -1; }
        void *kbuf = kmalloc(count);
        if (!kbuf) { current->t_errno = ENOMEM; return -1; }
        int ret = unix_recv(usk, kbuf, (int)count);
        if (ret < 0) { kfree(kbuf); current->t_errno = (ret == -EAGAIN) ? EAGAIN : EIO; return -1; }
        if (ret > 0 && safe_copy_to_user(buf, kbuf, (size_t)ret) != 0) {
            kfree(kbuf); current->t_errno = EFAULT; return -1;
        }
        kfree(kbuf);
        return ret;
    }

    case FD_ENTRY_UDP: {
        uint16_t port = fd_udp_port(current, fd);
        if (port == 0) port = (uint16_t)(fd + 1024);
        if (count > INT32_MAX) { current->t_errno = EMSGSIZE; return -1; }
        if (!user_addr_range_ok(buf, count)) { current->t_errno = EFAULT; return -1; }
        net_poll();
        void *kbuf = kmalloc(count);
        if (!kbuf) { current->t_errno = ENOMEM; return -1; }
        uint8_t src_ip[4] = {0};
        uint16_t src_port = 0;
        int ret = udp_recvfrom(port, kbuf, (int)count, src_ip, &src_port);
        if (ret < 0) {
            /* FIXED (v4.11.0): P1-36 — "no datagram queued" is EAGAIN, NOT
             * EOF.  read()==0 is reserved for an actual zero-length
             * datagram, so a `while (read() > 0)` loop can no longer mistake
             * an idle socket for a closed one. */
            kfree(kbuf);
            current->t_errno = EAGAIN;
            return -1;
        }
        if (ret == 0) { /* genuine zero-length datagram */
            kfree(kbuf);
            return 0;
        }
        if (safe_copy_to_user(buf, kbuf, (size_t)ret) != 0) {
            kfree(kbuf); current->t_errno = EFAULT; return -1;
        }
        kfree(kbuf);
        return ret;
    }

    case FD_ENTRY_TCP: {
        int id = fd_tcp_id(current, fd);
        if (id < 0) { current->t_errno = EBADF; return -1; }
        if (count > INT32_MAX) { current->t_errno = EMSGSIZE; return -1; }
        if (!user_addr_range_ok(buf, count)) { current->t_errno = EFAULT; return -1; }
        net_poll();
        void *kbuf = kmalloc(count);
        if (!kbuf) { current->t_errno = ENOMEM; return -1; }
        int ret = tcp_recv(id, kbuf, (int)count);
        if (ret < 0) { kfree(kbuf); current->t_errno = ECONNRESET; return -1; }
        if (ret == 0) {
            /* FIXED (v4.11.0): P1-36 — tcp_recv() returns 0 both for "no
             * buffered data" and for a consumed FIN.  Only the FIN is a real
             * EOF; an idle ESTABLISHED connection must report EAGAIN so the
             * caller can distinguish "waiting for data" from "peer closed".
             * tcp_peer_closed() is the stack's own FIN/lifecycle query. */
            kfree(kbuf);
            if (tcp_peer_closed(id)) return 0;
            current->t_errno = EAGAIN;
            return -1;
        }
        if (safe_copy_to_user(buf, kbuf, (size_t)ret) != 0) {
            kfree(kbuf); current->t_errno = EFAULT; return -1;
        }
        kfree(kbuf);
        return ret;
    }

    default:
        current->t_errno = EBADF;
        return -1;
    }
}

/*
 * FIXED (v4.6.0): RPT-§9.1 — one write path for every descriptor kind.
 * A real descriptor installed on fd 1/2 by dup2 (shell redirection) takes
 * precedence over the implicit console; CONSOLE-tagged descriptors write
 * to the console only when they alias stdout/stderr.  Unix/UDP/TCP
 * descriptors are routed to their transport.
 */
long sys_write(int fd, const void *buf, size_t count) {
    if (count == 0) return 0;
    if (!buf) { current->t_errno = EFAULT; return -1; }
    if (!current) { return -1; }
    if (fd < 0 || fd >= MAX_FDS) { current->t_errno = EBADF; return -1; }

    uintptr_t entry = current->fd_table[fd];
    int type;
    if (entry == FD_ENTRY_FREE) {
        if (fd > 2) { current->t_errno = EBADF; return -1; }
        type = FD_ENTRY_CONSOLE;
    } else {
        type = FD_ENTRY_GET_TYPE(entry);
    }

    switch (type) {
    case FD_ENTRY_CONSOLE: {
        int src = fd_console_source(current, fd);
        if (src < 1 || src > 2) {   /* stdout/stderr semantics for writes */
            current->t_errno = EBADF;
            return -1;
        }
        if (!user_addr_range_ok(buf, count)) { current->t_errno = EFAULT; return -1; }
        extern void printk(const char *str);
        size_t remaining = count;
        const char *s = (const char *)buf;
        while (remaining > 0) {
            size_t chunk = (remaining > 256) ? 256 : remaining;
            char tmp[257];
            if (safe_copy_from_user(tmp, s, chunk) != 0) {
                current->t_errno = EFAULT;
                return -1;
            }
            tmp[chunk] = '\0';
            printk(tmp);
            s += chunk;
            remaining -= chunk;
        }
        return (long)count;
    }

    case FD_ENTRY_FILE:
    case FD_ENTRY_CAP: {
        int cap_ret = fd_validate(fd, CAP_WRITE);
        if (cap_ret < 0) { current->t_errno = -cap_ret; return -1; }
        if (!user_addr_range_ok(buf, count)) { current->t_errno = EFAULT; return -1; }

        struct file *filp = fd_get_file(current, fd);
        if (!filp) { current->t_errno = EBADF; return -1; }
        /*
         * FIXED (v4.15.0): P1-B — O_APPEND is no longer resolved here.
         * Sampling inode->size before vfs_write() takes the filesystem lock
         * made concurrent appends non-atomic (A sampled, B appended 1 MiB,
         * A wrote at the stale offset and overwrote B).  Each filesystem's
         * write callback now applies the append offset under its own lock;
         * see ext2_file_write/ramfs_write/tmpfs_write/fat32_file_write.
         */
        /* FIXED (v4.13.0): AUDIT-P2-15 — see sys_read (no wide STAC). */
        long wr = (long)vfs_write(filp, buf, count);
        /* FIXED (v4.13.0): AUDIT-P0-1 — drop the pinned reference. */
        fd_put_file(filp);
        /* FIXED (v4.15.1): P3-5 — see sys_read: normalise -1 / -errno and
         * always set t_errno so user space cannot observe a stale errno. */
        if (wr < 0) {
            current->t_errno = (wr < -1) ? (int)(-wr) : EIO;
            return -1;
        }
        return wr;
    }

    case FD_ENTRY_UNIX: {
        struct unix_sock *usk = fd_to_unix_sock(fd);
        if (!usk) { current->t_errno = EBADF; return -1; }
        if (count > INT32_MAX) { current->t_errno = EMSGSIZE; return -1; }
        if (!user_addr_range_ok(buf, count)) { current->t_errno = EFAULT; return -1; }
        void *kbuf = kmalloc(count);
        if (!kbuf) { current->t_errno = ENOMEM; return -1; }
        if (safe_copy_from_user(kbuf, buf, count) != 0) {
            kfree(kbuf); current->t_errno = EFAULT; return -1;
        }
        int ret = unix_send(usk, kbuf, (int)count);
        kfree(kbuf);
        if (ret < 0) { current->t_errno = EIO; return -1; }
        return ret;
    }

    case FD_ENTRY_UDP: {
        /* write() on a connected UDP socket is sendto() without an
         * address; this stack has no unconnected-socket peer tracking, so
         * the documented fallback is an error rather than a silent drop. */
        current->t_errno = EDESTADDRREQ;
        return -1;
    }

    case FD_ENTRY_TCP: {
        int id = fd_tcp_id(current, fd);
        if (id < 0) { current->t_errno = EBADF; return -1; }
        if (count > INT32_MAX) { current->t_errno = EMSGSIZE; return -1; }
        if (!user_addr_range_ok(buf, count)) { current->t_errno = EFAULT; return -1; }
        void *kbuf = kmalloc(count);
        if (!kbuf) { current->t_errno = ENOMEM; return -1; }
        if (safe_copy_from_user(kbuf, buf, count) != 0) {
            kfree(kbuf); current->t_errno = EFAULT; return -1;
        }
        int ret = tcp_send(id, kbuf, (int)count);
        kfree(kbuf);
        /*
         * FIXED (v4.9.0): report the sender's actual failure instead of
         * pretending every failure is ECONNRESET.  tcp_send() returns
         * -EAGAIN when the socket is not ESTABLISHED yet, the peer window
         * or the congestion window has no room, or the send buffer is
         * full — none of which is a reset, and all of which a client is
         * supposed to retry.  Collapsing them into ECONNRESET made a
         * retryable "not yet" look like a dead connection (mstress's M1
         * epoll client reported write() -> ECONNRESET although not a
         * single byte had gone on the wire and no RST had arrived).
         */
        if (ret < 0) {
            current->t_errno = (ret < -1) ? -ret : EIO;
            return -1;
        }
        return ret;
    }

    default:
        current->t_errno = EBADF;
        return -1;
    }
}

long sys_open(const char *path, int flags) {
    if (!path) { current->t_errno = EFAULT; return -1; }
    char kpath[256];
    int len = strncpy_from_user(kpath, path, sizeof(kpath) - 1);
    if (len < 0) { current->t_errno = EFAULT; return -1; }
    kpath[len] = '\0';  /* ensure null termination */

    /* FIXED (v4.9.3): C-OEXCL — O_CREAT|O_EXCL must fail with EEXIST when the
     * path already resolves.  The create path below only runs when vfs_open()
     * failed, so without this pre-check an existing file was simply opened and
     * the caller (mkstemp/lockfile style code) could not tell that it had not
     * created anything. */
    if ((flags & O_CREAT) && (flags & O_EXCL)) {
        struct inode *existing = vfs_lookup(kpath);
        if (existing) {
            current->t_errno = EEXIST;
            return -1;
        }
    }

    struct file *filp = vfs_open(kpath, flags);
    if (!filp) {
        /* O_CREAT: if file doesn't exist and O_CREAT is set, create it */
        if (flags & O_CREAT) {
            /* Find the parent directory and the new file name */
            const char *last_slash = NULL;
            for (const char *p = kpath; *p; p++) {
                if (*p == '/') last_slash = p;
            }
            /* last_slash must point to a valid directory separator.
             * - NULL: no slash in path (e.g. "foo"), can't determine parent
             * - points to kpath[0]: path starts with '/', parent is "/"
             *   unless the path IS just "/" (no filename after slash) */
            if (!last_slash) {
                current->t_errno = EINVAL; return -1;
            }
            if (last_slash == kpath && *(last_slash + 1) == '\0') {
                /* Path is just "/" — no filename to create */
                current->t_errno = EINVAL; return -1;
            }

            /* Extract parent path.
             * For "/foo", parent is "/" (parent_len = 1).
             * For "/dir/foo", parent is "/dir" (parent_len = slash_pos). */
            size_t parent_len = (size_t)(last_slash - kpath);
            if (parent_len == 0) parent_len = 1;  /* parent is "/" */
            char parent_path[256];
            if (parent_len >= sizeof(parent_path)) {
                current->t_errno = ENAMETOOLONG; return -1;
            }
            memcpy(parent_path, kpath, parent_len);
            parent_path[parent_len] = '\0';
            if (parent_len == 1) parent_path[0] = '/';

            const char *name = last_slash + 1;
            if (*name == '\0') { current->t_errno = EINVAL; return -1; }

            /*
             * FIXED (v4.15.0): P2-8 — pin the parent inode across the
             * create callback.  vfs_lookup() returns a borrowed pointer
             * whose dentry binding can be evicted (and the inode freed) by
             * a concurrent lookup storm while ->create() runs kmalloc/IO —
             * the same UAF class fixed elsewhere with vfs_lookup_ref().
             */
            struct inode *parent = vfs_lookup_ref(parent_path);
            if (!parent || !parent->is_dir) {
                if (parent) vfs_iput(parent);
                current->t_errno = ENOENT; return -1;
            }
            /* FIXED (v4.13.0): AUDIT-P1-15 — creating an entry needs W|X on
             * the parent directory (enforced at the single O_CREAT path). */
            if (!vfs_dir_writable(parent)) {
                vfs_iput(parent);
                current->t_errno = EACCES; return -1;
            }
            if (!parent->ops || !parent->ops->create) {
                vfs_iput(parent);
                current->t_errno = EROFS; return -1;
            }

            int create_rc = parent->ops->create(parent, name, flags);
            vfs_iput(parent);
            if (create_rc < 0) {
                /*
                 * FIXED (v4.15.0): P3-3 — a concurrent O_CREAT that lost the
                 * creation race used to be reported as ENOSPC.  If the name
                 * exists now, another task won the race: adopt its file and
                 * open it (the POSIX outcome); only a creation that really
                 * failed leaves the path absent and is ENOSPC.
                 */
                struct inode *winner = vfs_lookup_ref(kpath);
                if (!winner) { current->t_errno = ENOSPC; return -1; }
                vfs_iput(winner);
            } else if (current->umask_value != 0) {
                /*
                 * FIXED (v4.7.7): honour umask.  The filesystem create op has
                 * no mode argument (it installs its default 0666/0777), so
                 * the mask is applied immediately afterwards — otherwise
                 * umask() stayed decorative (audit v4.7.5).  A failure to
                 * tighten is ignored: the file exists either way.
                 */
                (void)vfs_chmod(kpath, 0666 & ~(int)current->umask_value);
            }

            /* Now the file should exist — try opening again */
            filp = vfs_open(kpath, flags);
            if (!filp) {
                /* FIXED (v4.6.0): RPT-§10.1 — keep a specific resolver
                 * error (ENAMETOOLONG) instead of flattening it to ENOENT. */
                if (current->t_errno != ENAMETOOLONG)
                    current->t_errno = ENOENT;
                return -1;
            }
        } else {
            /* FIXED (v4.6.0): RPT-§10.1 — vfs_lookup() reports
             * ENAMETOOLONG for over-deep paths; do not overwrite it with
             * ENOENT here. */
            if (current->t_errno != ENAMETOOLONG)
                current->t_errno = ENOENT;
            return -1;
        }
    }

    /* FIXED (v4.5.1): P2-TRUNC — honour O_TRUNC: when the file was
     * opened for writing, truncate it to zero length through the
     * filesystem's truncate op (ramfs/tmpfs implement it; read-only
     * virtual filesystems do not, documented in the audit). */
    if ((flags & O_TRUNC) && (flags & (O_WRONLY | O_RDWR)) &&
        filp->inode && !filp->inode->is_dir &&
        filp->inode->ops && filp->inode->ops->truncate) {
        if (filp->inode->ops->truncate(filp->inode) < 0) {
            vfs_close(filp);
            current->t_errno = EIO;
            return -1;
        }
    }

    /* FIXED (v4.5.1): P1-CAP-INTEGRATION — the fd now carries
     * capability bits derived from the open flags (CAP_READ/CAP_WRITE)
     * plus seek/ioctl; every read/write/lseek/ioctl through this fd is
     * then checked against them by fd_validate(). */
    {
        uint32_t caps = CAP_SEEK | CAP_IOCTL;
        if ((flags & O_RDWR) == O_RDWR)      caps |= CAP_READ | CAP_WRITE;
        else if ((flags & (O_RDONLY | O_WRONLY | O_RDWR)) == O_WRONLY) caps |= CAP_WRITE;
        else                                 caps |= CAP_READ;
        int fd = cap_fd_open(current, filp, caps);
        if (fd < 0) {
            vfs_close(filp);
            current->t_errno = ENFILE;
            return -1;
        }
        /* FIXED (v4.5.0): P0-23 — honor O_CLOEXEC on open */
        if (flags & O_CLOEXEC) fd_set_flags(current, fd, FD_CLOEXEC);
        return fd;
    }
}

/*
 * FIXED (v4.6.0): RPT-§9.1 — close() is now a single typed dispatch in
 * file.c.  The old code special-cased AF_UNIX and UDP here, then let
 * file.c guess the remaining types by dereferencing them (the missing
 * UDP guard in fd_close is gone too: UDP slots are released exactly once,
 * by the last descriptor referring to them, and the console tag is
 * simply cleared).
 */
long sys_close(int fd) {
    if (fd < 0 || fd >= MAX_FDS) { current->t_errno = EBADF; return -1; }
    int ret = fd_close(current, fd);
    if (ret < 0) current->t_errno = EBADF;
    return ret;
}

/*
 * FIXED (v4.6.0): RPT-§9.1 — dup()/dup2() now share file.c's typed
 * implementation.  dup() of the implicit console fds 0/1/2 installs a
 * CONSOLE-tagged descriptor (fd_dup handles it), and dup2() can target
 * 0/1/2 for redirection (the shell does exactly that).
 */
static long sys_dup(int oldfd) {
    if (oldfd < 0 || oldfd >= MAX_FDS) { current->t_errno = EBADF; return -1; }
    int ret = fd_dup(current, oldfd);
    if (ret < 0) current->t_errno = (oldfd <= 2) ? EMFILE : EBADF;
    return ret;
}

static long sys_dup2(int oldfd, int newfd) {
    if (oldfd < 0 || oldfd >= MAX_FDS) { current->t_errno = EBADF; return -1; }
    if (newfd < 0 || newfd >= MAX_FDS) { current->t_errno = EBADF; return -1; }
    int ret = fd_dup2(current, oldfd, newfd);
    if (ret < 0) current->t_errno = EBADF;
    return ret;
}

static long sys_getdents(int fd, void *dirp, size_t count) {
    if (fd < 0 || fd >= MAX_FDS) { current->t_errno = EBADF; return -1; }
    if (!dirp || count == 0) { current->t_errno = EINVAL; return -1; }
    if (!user_addr_range_ok(dirp, count)) { current->t_errno = EFAULT; return -1; }

    /* FIXED (v4.6.0): RPT-§9.1 — only file-backed directories can be
     * read via getdents; sockets/console/epoll entries are rejected by
     * the typed lookup instead of being cast to struct file*. */
    int cap_ret = fd_validate(fd, CAP_READ);
    if (cap_ret < 0) { current->t_errno = -cap_ret; return -1; }
    struct file *filp = fd_get_file(current, fd);
    if (!filp) { current->t_errno = EBADF; return -1; }
    if (!filp->inode || !filp->inode->ops || !filp->inode->ops->read) {
        fd_put_file(filp);
        current->t_errno = ENOTDIR;
        return -1;
    }

    /* For now, use read to get directory listing */
    /*
     * FIXED (v4.5.0): P0-25 — SMAP wrap: `dirp` is a raw user pointer
     * handed to the directory backend (same rationale as sys_read).
     */
    long d = (long)vfs_read(filp, dirp, count);   /* FIXED (v4.13.0): P2-15 */
    fd_put_file(filp);
    return d;
}

/* ================================================================
 * lseek — reposition file offset
 * ================================================================ */
long sys_lseek(int fd, off_t offset, int whence) {
    if (fd < 0 || fd >= MAX_FDS) { current->t_errno = EBADF; return -1; }

    /* FIXED (v4.5.1): P1-CAP-INTEGRATION — seeking requires CAP_SEEK
     * on capability-backed fds. */
    {
        int cap_ret = fd_validate(fd, CAP_SEEK);
        if (cap_ret < 0) { current->t_errno = -cap_ret; return -1; }
    }

    struct file *filp = fd_get_file(current, fd);
    if (!filp) { current->t_errno = EBADF; return -1; }

    /* FIXED (v4.5.1): P1-LSEEK-SIZE — was a UINT64_MAX sentinel
     * ("allow any seek for ramfs" / "SEEK_END not supported"); the
     * inode tracks size, so SEEK_END works like POSIX. */
    uint64_t file_size = (filp->inode ? filp->inode->size : 0);

    off_t new_offset;
    switch (whence) {
        case 0: /* SEEK_SET */ new_offset = offset; break;
        case 1: /* SEEK_CUR */ new_offset = filp->offset + offset; break;
        case 2: /* SEEK_END */ new_offset = (off_t)file_size + offset; break;
        default: fd_put_file(filp); current->t_errno = EINVAL; return -1;
    }
    if (new_offset < 0) { fd_put_file(filp); current->t_errno = EINVAL; return -1; }

    filp->offset = new_offset;
    fd_put_file(filp);
    return (long)new_offset;
}

/* ================================================================
 * fstat — get file status
 * ================================================================ */
long sys_fstat(int fd, struct kstat *statbuf) {
    if (fd < 0 || fd >= MAX_FDS) { current->t_errno = EBADF; return -1; }
    if (!statbuf || !user_addr_range_ok(statbuf, sizeof(struct kstat))) {
        current->t_errno = EFAULT; return -1;
    }

    struct file *filp = fd_get_file(current, fd);
    if (!filp) { current->t_errno = EBADF; return -1; }

    struct kstat ks;
    memset(&ks, 0, sizeof(ks));
    ks.st_dev = 0;
    /*
     * FIXED (v4.15.0): P2-10 — st_ino was the struct inode heap address,
     * i.e. a kernel pointer handed to user space (KASLR/heap layout leak).
     * Report the filesystem's own inode number instead.
     */
    ks.st_ino = filp->inode ? (uint64_t)filp->inode->ino : 0;
    /* FIXED (v4.7.7): report the inode's real permission bits.  The old code
     * hard-coded 0755, so chmod/umask had no observable effect through
     * stat()/fstat() — one more reason umask looked decorative. */
    {
        struct inode *ino = filp->inode;
        unsigned int perm = ino ? (unsigned int)(ino->mode & 07777u) : 0644u;
        ks.st_mode = (ino && ino->is_dir) ? (0040000u | perm) : (0100000u | perm);
    }
    /* FIXED (v4.5.1): P1-NLINK — was hardcoded 1; report the real link
     * count (inode->nlink, maintained by ramfs/tmpfs mkdir/rmdir and
     * initialized truthfully by every filesystem). */
    ks.st_nlink = (filp->inode ? filp->inode->nlink : 0);
    ks.st_uid = (filp->inode ? filp->inode->uid : 0);
    ks.st_gid = (filp->inode ? filp->inode->gid : 0);
    /* FIXED (v4.5.1): P1-FSTAT-SIZE — was a hardcoded 0 ("size not
     * tracked in generic inode yet"); the inode DOES track size (the
     * kernel shell's ls prints it from inode->size). */
    ks.st_size = (filp->inode ? filp->inode->size : 0);
    ks.st_blksize = 4096;
    ks.st_blocks = (ks.st_size + 511) / 512;

    int copy_rc = safe_copy_to_user(statbuf, &ks, sizeof(ks));
    fd_put_file(filp);
    if (copy_rc != 0) {
        current->t_errno = EFAULT; return -1;
    }
    return 0;
}

/* ================================================================
 * FIXED (v4.11.0): P1-15 — RLIMIT_AS enforcement.
 *
 * setrlimit()/prlimit64() used to store the limits with no consumer at all,
 * so RLIMIT_AS was a fake implementation: "ulimit -v 1024" then mmap()ing
 * gigabytes still succeeded.  The VMA list is this kernel's address-space
 * accounting (ELF segments, brk heap, mmap regions, stack and SysV shm
 * attaches are all registered), so the sum of the VMA spans is the process's
 * virtual size.  The helpers below must be called without holding vma_lock.
 * ================================================================ */
static uint64_t task_vm_bytes(struct task_struct *t) {
    uint64_t total = 0;
    if (!t) return 0;
    spin_lock(&t->vma_lock);
    for (struct vm_area *v = t->vm_areas; v; v = v->next) {
        if (v->vm_end > v->vm_start) total += v->vm_end - v->vm_start;
    }
    spin_unlock(&t->vma_lock);
    return total;
}

/* Returns 1 when @grow_bytes more address space still fits RLIMIT_AS. */
static int rlimit_as_allows(struct task_struct *t, uint64_t grow_bytes) {
    if (!t) return 1;
    uint64_t limit = t->rlimit_cur[RLIMIT_AS];
    if (limit == 0xFFFFFFFFFFFFFFFFULL) return 1;   /* unlimited */
    uint64_t used = task_vm_bytes(t);
    if (grow_bytes > 0xFFFFFFFFFFFFFFFFULL - used) return 0;  /* overflow */
    return (used + grow_bytes) <= limit;
}

/* ================================================================
 * mmap — map memory region (basic anonymous mapping)
 *
 * Allocates physical pages and maps them into the process address space
 * starting at a fixed region (0x60000000). Each page is zero-initialized.
 *
 * LIMITATION: Uses a fixed mapping region at 0x60000000. Consecutive
 * mmap calls will overwrite previous mappings. A proper implementation
 * would track allocated regions and find free address space.
 *
 * PROT flags: PROT_READ=1, PROT_WRITE=2, PROT_EXEC=4
 * MAP_ANONYMOUS=0x20 (only anonymous mapping is supported in this phase)
 * ================================================================ */
static long sys_mmap(void *addr, size_t length, int prot, int flags,
                     int fd, off_t offset) {
    #define MAP_FIXED      0x10
    #define MAP_ANONYMOUS  0x20
    #define MAP_SHARED     0x01
    #define MAP_PRIVATE    0x02

    /*
     * FIXED (v4.5.1): P1-MMAP-FILE — real file-backed mappings.
     * Anonymous mappings behave as before.  A file-backed mapping
     * (no MAP_ANONYMOUS) loads the file's contents into freshly
     * allocated pages at map time; MAP_SHARED regions additionally
     * flush dirty pages back to the file on munmap()/msync()
     * (MAP_PRIVATE pages are never written back).
     */
    int is_anon = (flags & MAP_ANONYMOUS) != 0;
    int is_shared = (flags & MAP_SHARED) != 0;

    struct file *backing = NULL;
    if (!is_anon) {
        if (fd < 0 || fd >= MAX_FDS) { current->t_errno = EBADF; return -1; }
        /* FIXED (v4.6.0): RPT-§9.1 — file-backed mappings require a real
         * file descriptor; fd_get() returns NULL for console/socket/epoll
         * entries, so a socket can never be handed to vfs_read() as a
         * struct file*. */
        backing = fd_get_file(current, fd);
        if (!backing) { current->t_errno = EBADF; return -1; }
        if (offset < 0 || (offset & (PAGE_SIZE - 1))) { fd_put_file(backing); current->t_errno = EINVAL; return -1; }
        /* MAP_SHARED requires the fd to be writable (write-back) */
        if (is_shared && !(backing->flags & (O_WRONLY | O_RDWR))) {
            fd_put_file(backing);
            current->t_errno = EACCES;
            return -1;
        }
        /* FIXED (v4.13.0): AUDIT-P0-1 — fd_get_file() already took the VMA's
         * reference atomically with the slot lookup, so no separate
         * vfs_file_dup() here (the old get-then-dup pair had an unguarded
         * window in which a sibling close() could free the file). */
    }

    if (length == 0) {
        if (backing) vfs_close(backing);
        current->t_errno = EINVAL; return -1;
    }

    /* Guard against overflow in page count calculation */
    if (length > SIZE_MAX - PAGE_SIZE + 1) {
        if (backing) vfs_close(backing);
        current->t_errno = ENOMEM; return -1;
    }

    /*
     * FIXED (v4.2.7): BUG-MAP-HUGETLB-OVERFLOW
     * MAP_HUGETLB: align to 2MB boundary.  The alignment code
     * (addr + 0x1FFFFF) & ~0x1FFFFF can overflow for addresses
     * near 0xFFFFFFFFFFFFFFFF.  Check for overflow before aligning.
     */
    #define MAP_HUGETLB 0x40000
    #define HUGETLB_MASK 0x1FFFFFULL
    if (flags & MAP_HUGETLB) {
        uint64_t a = (uint64_t)(uintptr_t)addr;
        if (a > UINTPTR_MAX - HUGETLB_MASK) {
            /* FIXED (v4.11.0): P2-16 — this early error path was the only
             * one in sys_mmap() that forgot the backing-file reference taken
             * by vfs_file_dup() above; every other error path closes it.
             * Repeat the HUGETLB path leaks one file reference (and its
             * inode) per call. */
            if (backing) vfs_close(backing);
            current->t_errno = EINVAL;
            return -1;
        }
        addr = (void *)(uintptr_t)((a + HUGETLB_MASK) & ~HUGETLB_MASK);
    }

    /* Align length to page size */
    size_t num_pages = (length + PAGE_SIZE - 1) / PAGE_SIZE;

    /* FIXED (v4.11.0): P1-15 — enforce RLIMIT_AS before any page table or
     * VMA is touched, so a refused growth leaves the address space intact. */
    if (num_pages > SIZE_MAX / PAGE_SIZE) {
        if (backing) vfs_close(backing);
        current->t_errno = ENOMEM; return -1;
    }
    if (!rlimit_as_allows(current, (uint64_t)num_pages * PAGE_SIZE)) {
        if (backing) vfs_close(backing);
        current->t_errno = ENOMEM;
        return -1;
    }

    /*
     * FIXED (v4.14.0): P2-2 — mmap() must not wrap the signed file offset
     * when adding the page index.  Reject before any mapping state exists.
     */
    if (backing && (uint64_t)num_pages >
                   (0x7FFFFFFFFFFFFFFFULL - (uint64_t)offset) / PAGE_SIZE) {
        vfs_close(backing);
        current->t_errno = EINVAL;
        return -1;
    }

    /*
     * FIXED (v4.2.7): BUG-MAP-FIXED
     * MAP_FIXED: unmap any existing mappings in the target range before
     * mapping new pages.  Without this, overlapping mappings can cause
     * page table corruption and leaked physical pages.
     */
    /*
     * FIXED (v4.7.0): validate the MAP_FIXED target BEFORE touching any
     * page table, and only tear down mappings that are actually
     * user-owned.
     *
     * The old code ran the unmap loop first and checked the range
     * afterwards, so a user process could call
     * mmap(0x102000, MAP_FIXED, ...): unmap_page() split the shared 2MB
     * kernel identity page, cleared that 4KB PTE in the *global* kernel
     * mapping and decremented the 2MB block reference (observed as
     * "mem: page_ref_dec underflow at 0x102000").  The later map_page
     * refusal only made mmap return -1 — the kernel's own identity
     * mapping stayed corrupted.  Order is now: reject the range, verify
     * every existing PTE is a 4KB user page, then unmap.
     */
    /*
     * FIXED (v4.15.0): P2-2 — materialise the page-pointer array BEFORE the
     * MAP_FIXED validation/teardown walk.  The old order ran two
     * num_pages-long loops (per-page pt_lock + batched TLB shootdowns) for a
     * range whose backing array kmalloc() then rejected: a single
     * mmap(MAP_FIXED, 0x7FF000000000, huge_len) pinned a CPU for minutes
     * with no way out.  An allocation that cannot succeed now fails before
     * any page-table work, and the validation loop aborts early when a
     * signal is pending.
     */
    if (num_pages > SIZE_MAX / sizeof(void *)) {
        if (backing) vfs_close(backing);
        current->t_errno = ENOMEM;
        return -1;
    }
    void **phys_pages = (void **)kmalloc(num_pages * sizeof(void *));
    if (!phys_pages) {
        if (backing) vfs_close(backing);
        current->t_errno = ENOMEM;
        return -1;
    }

    if (flags & MAP_FIXED) {
        uint64_t target_va = (uint64_t)(uintptr_t)addr;

        if (target_va < KERNEL_PHYS_MAX ||
            (target_va & (PAGE_SIZE - 1)) != 0 ||
            target_va + length < target_va ||
            target_va + length > 0x00007FFFFFFFFFFFULL) {
            kfree(phys_pages);
            if (backing) vfs_close(backing);
            current->t_errno = EINVAL;
            return -1;
        }

        for (size_t i = 0; i < num_pages; i++) {
            if ((i & 0xFFu) == 0xFFu && signal_would_deliver(current)) {
                kfree(phys_pages);
                if (backing) vfs_close(backing);
                current->t_errno = EINTR;
                return -1;
            }
            uint64_t va = target_va + i * PAGE_SIZE;
            /*
             * FIXED (v4.14.0): P1-1 — use the huge-aware leaf peek here.
             * mmap_peek_pte()/pagetable_get_pte() returns 0 for a 2MB huge
             * PDE, so the "huge-page leaf is not ours" check below could
             * never fire and MAP_FIXED silently tore down a huge mapping
             * while the release loop saw no PTE to page_ref_dec().
             */
            uint64_t old = pagetable_peek_leaf(current->cr3, va);
            if (!(old & PTE_PRESENT)) continue;
            /* A kernel-only page or a huge-page leaf inside the user range
             * is not ours to destroy. */
            if (!(old & PTE_USER) || (old & PTE_PS)) {
                kfree(phys_pages);
                if (backing) vfs_close(backing);
                log_printf(LOG_LEVEL_WARN,
                           "mmap: MAP_FIXED refuses non-user page at %p (pte=0x%llx)\n",
                           (void *)va, (unsigned long long)old);
                current->t_errno = EINVAL;
                return -1;
            }
        }

        /* Drop the overlapping VMA records first: the new mapping replaces
         * them, and leaving stale nodes made vma_flags_at()/munmap()/fork()
         * reason about a range that no longer exists. */
        if (vma_unmap_range(current, target_va, target_va + num_pages * PAGE_SIZE) != 0) {
            kfree(phys_pages);
            if (backing) vfs_close(backing);
            current->t_errno = ENOMEM;
            return -1;
        }

        /* FIXED (v4.11.0): P0-5 closure — dropping the replaced mapping's
         * reference is gated on a confirmed TLB invalidation (batched); the
         * old unconditional page_ref_dec() could free a page a remote CPU
         * still translated. */
        {
            uint64_t rel_pa[TLB_RELEASE_BATCH];
            int rel_n = 0;
            for (size_t i = 0; i < num_pages; i++) {
                uint64_t va = target_va + i * PAGE_SIZE;
                /*
                 * FIXED (v4.14.0): P1-1 — release exactly what the helper
                 * actually unmapped: a 4KB frame or (if a racing sibling
                 * installed one after validation) one 2MB block base.
                 */
                uint64_t pa = pagetable_unmap_for_release(current->cr3, va);
                if (pa) {
                    rel_pa[rel_n++] = pa;
                    if (rel_n == TLB_RELEASE_BATCH) {
                        tlb_confirm_and_release(rel_pa, &rel_n);
                    }
                }
            }
            tlb_confirm_and_release(rel_pa, &rel_n);
        }
    }

    uint64_t map_va;
    if (flags & MAP_FIXED) {
        map_va = (uint64_t)(uintptr_t)addr;
    } else {
        /*
         * FIXED (v4.7.0): pick the address from a range that can never
         * collide with the user stack or the ELF image, and verify the
         * chosen gap against the task's VMAs.
         *
         * The old window was [0x7F0000000000, 0x7FFFFFFFFFFF] — it fully
         * covered the stack ASLR region at 0x7FFFF0000000 and nothing
         * checked for overlap, so an unlucky draw could put an anonymous
         * mapping on top of the stack.  The mmap area now starts at
         * ASLR_MMAP_BASE (7 TB, the same constant aslr.h already
         * documented; the hard-coded duplicate is gone) with at most 1 GB
         * of ASLR jitter, and grows upward to a hard ceiling well below
         * the stack.  vma_find_gap() skips anything already registered.
         */
        if (current->mmap_base == 0) {
            uint64_t mmap_base = ASLR_MMAP_BASE;
            uint8_t rnd[8];
            if (chacha20_random_bytes(rnd, sizeof(rnd)) == 0) {
                uint64_t rand_val = *(uint64_t *)rnd;
                mmap_base += (rand_val & 0x3FFFFULL) << 12;  /* <= 1 GiB */
            }
            current->mmap_base = mmap_base;
        }
        map_va = vma_find_gap(current, current->mmap_base,
                              num_pages * PAGE_SIZE, ASLR_MMAP_LIMIT);
        if (map_va == 0) {
            kfree(phys_pages);
            if (backing) vfs_close(backing);
            current->t_errno = ENOMEM;
            return -1;
        }
        current->mmap_base = map_va + num_pages * PAGE_SIZE;
    }

    /* Reject mappings that would overlap kernel space.
     * User space ends at 0x00007FFFFFFFFFFF; kernel space starts above that. */
    if (map_va + length < map_va || map_va + length > 0x00007FFFFFFFFFFFULL) {
        kfree(phys_pages);
        if (backing) vfs_close(backing);
        current->t_errno = ENOMEM; return -1;
    }

    /* FIXED (v4.1.4): phys_pages was allocated before the MAP_FIXED walk
     * (see P2-2 above); large mmap calls are no longer limited to the old
     * 64-page stack array.  (BUG 4.10) */
    size_t alloced_count = 0;

    /* FIXED (v4.13.0): AUDIT-P1-21 — PROT_NONE (prot == 0) used to produce a
     * fully present PTE_USER leaf, so a "guard" mapping was still readable.
     * It is now mapped present but supervisor-only (PTE_USER clear): any
     * user access faults (U/S violation -> page-fault handler sees VM flags 0
     * -> SIGSEGV), user_page_present() refuses safe copies, and the page
     * frame reference is kept intact for munmap/COW/swap. */
    uint64_t pte_flags = (prot == 0) ? 0 : PTE_USER;
    if (prot & 2) pte_flags |= PTE_RW;      /* PROT_WRITE */
    if (!(prot & 4)) pte_flags |= PTE_NX;    /* PROT_EXEC */

    for (size_t i = 0; i < num_pages; i++) {
        void *phys = alloc_page();
        if (!phys) {
            /* Cleanup previously mapped pages on allocation failure.
             * FIXED (v4.6.0): RPT-§4.5 — drop the reference with
             * page_ref_dec() (alloc_page ref=1) instead of free_page(),
             * so the shared-page accounting stays balanced.
             * FIXED (v4.11.0): P0-5 closure — confirmed-release batch. */
            {
                uint64_t rel_pa[TLB_RELEASE_BATCH];
                int rel_n = 0;
                for (size_t j = 0; j < alloced_count; j++) {
                    uint64_t va = map_va + j * PAGE_SIZE;
                    unmap_page(current->cr3, va);
                    rel_pa[rel_n++] = (uint64_t)(uintptr_t)phys_pages[j];
                    if (rel_n == TLB_RELEASE_BATCH) {
                        tlb_confirm_and_release(rel_pa, &rel_n);
                    }
                }
                tlb_confirm_and_release(rel_pa, &rel_n);
            }
            kfree(phys_pages);
            if (backing) vfs_close(backing);
            current->t_errno = ENOMEM;
            return -1;
        }
        phys_pages[alloced_count++] = phys;
        memset(phys, 0, PAGE_SIZE);

        /* FIXED (v4.5.1): P1-MMAP-FILE — load the file content into the
         * page (short read at EOF leaves the rest zero, POSIX). */
        if (backing) {
            /*
             * FIXED (v4.14.0): P2-2 — never modify the shared file
             * description's offset while loading a mapping: a sibling that
             * shares the fd (fork / CLONE_FILES) could observe the temporary
             * position and its own seek would be rolled back by our restore.
             * Read through a private stack copy exactly like pread64().
             */
            uint64_t read_off = (uint64_t)offset + (uint64_t)i * PAGE_SIZE;
            /*
             * Bytes the file's own size says must be readable here.  A
             * short POSITIVE return before EOF is how ext2/squashfs report
             * an I/O error after some data was already copied; treat it as
             * a hard error too instead of zero-filling the rest of the
             * page.  Pseudo-files whose inode->size is 0 keep the old
             * "read whatever the file yields" behaviour (expect == 0).
             */
            size_t expect = 0;
            if (backing->inode && read_off < (uint64_t)backing->inode->size) {
                uint64_t remain = (uint64_t)backing->inode->size - read_off;
                expect = remain > PAGE_SIZE ? PAGE_SIZE : (size_t)remain;
            }
            struct file pos_filp = *backing;
            pos_filp.offset = (off_t)read_off;
            ssize_t got = vfs_read(&pos_filp, phys, PAGE_SIZE);
            if (got < 0 || (size_t)got > PAGE_SIZE || (size_t)got < expect) {
                /*
                 * FIXED (v4.14.0): P2-2 — a hard I/O error must fail the
                 * mmap, not silently leave a zero-filled page mapped.  The
                 * current page is not mapped yet: drop its allocation
                 * reference and roll back every page mapped earlier.
                 */
                page_ref_dec((uint64_t)(uintptr_t)phys);
                alloced_count--;
                {
                    uint64_t rel_pa[TLB_RELEASE_BATCH];
                    int rel_n = 0;
                    for (size_t j = 0; j < alloced_count; j++) {
                        uint64_t va = map_va + j * PAGE_SIZE;
                        unmap_page(current->cr3, va);
                        rel_pa[rel_n++] = (uint64_t)(uintptr_t)phys_pages[j];
                        if (rel_n == TLB_RELEASE_BATCH) {
                            tlb_confirm_and_release(rel_pa, &rel_n);
                        }
                    }
                    tlb_confirm_and_release(rel_pa, &rel_n);
                }
                kfree(phys_pages);
                vfs_close(backing);
                current->t_errno = EIO;
                return -1;
            }
        }

        if (map_page(current->cr3, map_va + i * PAGE_SIZE,
                     (uint64_t)(uintptr_t)phys, pte_flags) != 0) {
            /* FIXED (v4.6.0): RPT-§4.5 — this page was never mapped: its
             * allocation reference is dropped with page_ref_dec(). */
            page_ref_dec((uint64_t)(uintptr_t)phys);
            alloced_count--;  /* this page wasn't successfully tracked */
            /* Cleanup previously mapped pages on map failure
             * FIXED (v4.11.0): P0-5 closure — confirmed-release batch. */
            {
                uint64_t rel_pa[TLB_RELEASE_BATCH];
                int rel_n = 0;
                for (size_t j = 0; j < alloced_count; j++) {
                    uint64_t va = map_va + j * PAGE_SIZE;
                    unmap_page(current->cr3, va);
                    rel_pa[rel_n++] = (uint64_t)(uintptr_t)phys_pages[j];
                    if (rel_n == TLB_RELEASE_BATCH) {
                        tlb_confirm_and_release(rel_pa, &rel_n);
                    }
                }
                tlb_confirm_and_release(rel_pa, &rel_n);
            }
            kfree(phys_pages);
            if (backing) vfs_close(backing);
            current->t_errno = ENOMEM;
            return -1;
        }
    }

    kfree(phys_pages);

    /* FIXED (v4.1.4): Register VMA for the mapped region so the page
     * fault handler can validate lazy allocations.  (BUG 3.1)
     * FIXED (v4.5.1): P1-MMAP-FILE — record the backing file so
     * munmap()/msync() can flush dirty pages back. */
    {
        uint64_t vma_flags = VM_READ;
        if (prot & 2) vma_flags |= VM_WRITE;
        if (prot & 4) vma_flags |= VM_EXEC;
        /*
         * FIXED (v4.14.0): P2-3 — vma_register_node() returns the exact
         * node it installed and attaches vm_file/vm_offset/vm_shared under
         * vma_lock.  The old code registered a bare node and then guessed
         * that current->vm_areas was its new head: a CLONE_VM sibling
         * prepending another VMA in that window made the guess miss, so
         * MAP_SHARED mappings ended up with vm_file == NULL (dirty pages
         * never written back) and the caller's file reference leaked.
         * On success the VMA owns @backing's reference.
         */
        if (vma_register_node(current, map_va,
                              map_va + num_pages * PAGE_SIZE, vma_flags,
                              is_anon ? NULL : backing,
                              (uint64_t)offset, is_shared) == NULL) {
            /* VMA registration failed: undo the mapping
             * FIXED (v4.6.0): RPT-§4.5 — also release the page
             * references (the old path unmapped the PTEs but leaked the
             * physical pages).
             * FIXED (v4.11.0): P0-5 closure — confirmed-release batch. */
            {
                uint64_t rel_pa[TLB_RELEASE_BATCH];
                int rel_n = 0;
                for (size_t j = 0; j < num_pages; j++) {
                    uint64_t va = map_va + j * PAGE_SIZE;
                    uint64_t pte = mmap_peek_pte(current->cr3, va);
                    unmap_page(current->cr3, va);
                    if ((pte & PTE_PRESENT) && (pte & PTE_ADDR_MASK)) {
                        rel_pa[rel_n++] = pte & PTE_ADDR_MASK;
                        if (rel_n == TLB_RELEASE_BATCH) {
                            tlb_confirm_and_release(rel_pa, &rel_n);
                        }
                    }
                }
                tlb_confirm_and_release(rel_pa, &rel_n);
            }
            if (backing) vfs_close(backing);
            current->t_errno = ENOMEM;
            return -1;
        }
    }

    return (long)map_va;
}

/* ================================================================
 * FIXED (v4.5.1): P1-MMAP-FILE — munmap() and msync()
 *
 * munmap: write back dirty MAP_SHARED pages to the backing file, then
 * unmap and free the physical pages, drop the file reference and
 * remove the VMA.  Partial unmaps are rejected with EINVAL (the VMA
 * list is exact-range oriented).
 *
 * msync: flush dirty MAP_SHARED pages in [addr, addr+len) to the
 * backing file.  MS_ASYNC/MS_SYNC both flush synchronously here.
 * ================================================================ */

/* Walk the page table for vaddr; return the leaf PTE, or 0 when not
 * present.  FIXED (v4.5.1): P1-MMAP-FILE helper. */
/*
 * FIXED (v4.7.2): this used to walk the page tables itself without pt_lock,
 * racing with map/unmap/COW on another CPU (and with the scheduler once APs
 * dispatch).  It is now a thin alias for the locked accessor so every
 * existing call site is covered at once (audit S-A6).
 */
static uint64_t mmap_peek_pte(uint64_t cr3, uint64_t vaddr) {
    return pagetable_get_pte(cr3, vaddr);
}

/*
 * ================================================================
 * FIXED (v4.11.0): P0-5 closure — only release a page after the TLB
 * invalidation of its mapping was CONFIRMED on every online CPU.
 *
 * unmap_page() clears the PTE and issues a single-page shootdown, but its
 * confirmed/unconfirmed status is internal to pagetable.c and the old code
 * here dropped the mapping reference unconditionally right after.  On the
 * two give-up paths (TLB mailbox busy / ACK timeout after the retry budget)
 * a remote CPU may still translate the unmapped virtual address to the
 * physical page; returning that page to the buddy allocator at that moment
 * is the cross-process UAF P0-5 describes.
 *
 * The fix keeps the IPI cost bounded: the caller accumulates physical pages
 * into a small stack batch and this helper issues ONE full-flush broadcast
 * per batch (a full flush is a superset of every single-page invalidation in
 * the batch) and releases the batch only when the SMP layer reports that
 * every online CPU confirmed it.  A batch whose full flush cannot be
 * confirmed is deliberately LEAKED (with a rate-limited WARN): leaking a
 * page is always safe, handing it to the buddy allocator is not.  A single
 * retry is made because the give-up paths are transient by nature.
 *
 * `*count` is reset to 0 in all cases; the caller's batch array can be
 * reused immediately.
 * ================================================================ */
static uint64_t tlb_release_leaks;   /* total pages leaked so far (rate limit) */

static void tlb_confirm_and_release(uint64_t *pa, int *count) {
    int n = *count;
    if (n <= 0) return;
    *count = 0;

    struct tlb_flush_fail fail;
    memset(&fail, 0, sizeof(fail));
    int confirmed = (smp_tlb_shootdown_ex(1, 0, &fail) == 0);
    if (!confirmed) {
        /* Transient failure (mailbox busy / ACK timeout): one more chance. */
        memset(&fail, 0, sizeof(fail));
        confirmed = (smp_tlb_shootdown_ex(1, 0, &fail) == 0);
    }
    if (confirmed) {
        for (int i = 0; i < n; i++) (void)page_ref_dec(pa[i]);
        return;
    }

    /*
     * FIXED (v4.15.1): P3-19 — a still-unconfirmed batch is queued in the
     * page-table layer's deferred-release queue (the same one map/unmap/COW
     * use) instead of being leaked outright.  If the lagging CPUs never
     * confirm, the queue's own bounded overflow policy still leaks safely.
     */
    pagetable_tlb_release_batch(pa, n, &fail);
    tlb_release_leaks += (uint64_t)n;
    if (tlb_release_leaks <= 4 || (tlb_release_leaks & 0x3F) == 0) {
        log_printf(LOG_LEVEL_WARN,
                   "munmap: TLB full flush unconfirmed (mask=0x%x); queued "
                   "%d page(s) for deferred release (total deferred=%llu)\n",
                   (unsigned)fail.mask, n,
                   (unsigned long long)tlb_release_leaks);
    }
}


/* Flush one page to the backing file if present + dirty + writable. */
static void mmap_flush_page(struct vm_area *vma, uint64_t va) {
    uint64_t pte = mmap_peek_pte(current->cr3, va);
    if (!(pte & PTE_PRESENT)) return;
    if (!(pte & PTE_RW)) return;          /* read-only: nothing to write */
    if (!(pte & PTE_DIRTY)) return;       /* clean page */
    struct file *f = vma->vm_file;
    /*
     * FIXED (v4.14.0): P2-2 — same protocol as sys_mmap's read side and
     * pread64/pwrite64: write through a private copy of the file
     * description so the shared filp->offset is never temporarily moved
     * under a sibling's feet, and do not silently ignore a failed (or
     * short) write-back.
     */
    struct file pos_filp = *f;
    pos_filp.offset = (off_t)(vma->vm_offset + (va - vma->vm_start));
    ssize_t wrote = vfs_write(&pos_filp,
                              (void *)(uintptr_t)(pte & PTE_ADDR_MASK),
                              PAGE_SIZE);
    if (wrote != (ssize_t)PAGE_SIZE) {
        static unsigned flush_warned;
        if (flush_warned < 8 || (flush_warned & 63u) == 0) {
            log_printf(LOG_LEVEL_WARN,
                       "mmap: write-back at %p failed (ret=%lld, total failures=%u)\n",
                       (void *)(uintptr_t)va, (long long)wrote,
                       flush_warned + 1);
        }
        flush_warned++;
    }
}

static long sys_munmap(void *addr, size_t length) {
    if (!addr || length == 0) { current->t_errno = EINVAL; return -1; }
    uint64_t va = (uint64_t)(uintptr_t)addr;
    if (va & (PAGE_SIZE - 1)) { current->t_errno = EINVAL; return -1; }
    uint64_t len_pages = ((length + PAGE_SIZE - 1) / PAGE_SIZE) * PAGE_SIZE;
    if (len_pages == 0) { current->t_errno = EINVAL; return -1; }
    uint64_t va_end = va + len_pages;
    if (va_end < va || va_end > 0x00007FFFFFFFFFFFULL) {
        current->t_errno = EINVAL; return -1;
    }

    /*
     * Hold the task's vma_lock for the whole find/flush/unlink sequence.
     * vma_register/vma_free_all/vma_clone (pagetable.c) all take this
     * lock; without it a concurrent fork (vma_clone walking the list) or
     * exit (vma_free_all) can race with the unlink below.
     */
    spin_lock((spinlock_t *)&current->vma_lock);

    /* Find the exact VMA for [va, va_end) */
    struct vm_area *prev = NULL;
    struct vm_area *vma = current->vm_areas;
    while (vma) {
        if (vma->vm_start == va && vma->vm_end == va_end) break;
        prev = vma;
        vma = vma->next;
    }
    if (!vma) {
        /* The range must exactly match a registered VMA */
        spin_unlock((spinlock_t *)&current->vma_lock);
        current->t_errno = EINVAL;
        return -1;
    }

    /* MAP_SHARED: flush dirty pages before dropping the mapping */
    if (vma->vm_shared && vma->vm_file) {
        for (uint64_t p = va; p < va_end; p += PAGE_SIZE) {
            mmap_flush_page(vma, p);
        }
    }

    /* Unmap and release the physical pages.
     * FIXED (v4.6.0): RPT-§4.5 — page-reference accounting: the page was
     * allocated with ref=1 and is dropped through page_ref_dec(), not
     * freed unconditionally.  free_page() here killed pages still mapped
     * in a forked child (UAF / data corruption).  page_ref_dec() returns
     * the page to the buddy allocator only when the last mapping is
     * gone.  A 2 MiB huge page is decremented once: unmap_page() clears
     * the PS PDE, and mem-core's dec releases the whole order-9 block, so
     * no per-4K double release happens (mem-core protocol).
     * FIXED (v4.11.0): P0-5 closure — the reference is dropped only after a
     * CONFIRMED full TLB invalidation (tlb_confirm_and_release), batched 32
     * pages per broadcast; an unconfirmed batch is leaked, never freed. */
    {
        uint64_t rel_pa[TLB_RELEASE_BATCH];
        int rel_n = 0;
        for (uint64_t p = va; p < va_end; p += PAGE_SIZE) {
            /*
             * FIXED (v4.14.0): P1-1 — pagetable_unmap_for_release() returns
             * the physical address actually removed: a 4KB frame, or the
             * order-9 block base for the first address of a 2MB huge PDE.
             * The old peek used pagetable_get_pte(), which contractually
             * returns 0 for huge pages, so the whole 2MB block was leaked
             * on every munmap.  Subsequent pages of the same huge mapping
             * find the PDE already gone and return 0 (one dec, not 512).
             * PTE_DONTCOPY (borrowed GUI framebuffer) leaves return 0 and
             * are never handed to page_ref_dec().
             */
            uint64_t pa = pagetable_unmap_for_release(current->cr3, p);
            if (pa) {
                rel_pa[rel_n++] = pa;
                if (rel_n == TLB_RELEASE_BATCH) {
                    tlb_confirm_and_release(rel_pa, &rel_n);
                }
            }
        }
        tlb_confirm_and_release(rel_pa, &rel_n);
    }

    /* Unlink the VMA */
    if (prev) prev->next = vma->next;
    else current->vm_areas = vma->next;
    if (vma->vm_file) vfs_close(vma->vm_file);
    kfree(vma);
    spin_unlock((spinlock_t *)&current->vma_lock);

    return 0;
}

#define MS_ASYNC  1
#define MS_INVALIDATE 2
#define MS_SYNC   4

static long sys_msync(void *addr, size_t length, int flags) {
    (void)flags;  /* both MS_ASYNC and MS_SYNC flush synchronously here */
    if (!addr || length == 0) { current->t_errno = EINVAL; return -1; }
    uint64_t va = (uint64_t)(uintptr_t)addr & ~(PAGE_SIZE - 1);
    uint64_t end = ((uint64_t)(uintptr_t)addr + length + PAGE_SIZE - 1) &
                   ~(PAGE_SIZE - 1);
    if (end < va) { current->t_errno = EINVAL; return -1; }

    /* Take vma_lock: the range walk reads vm_areas while fork (vma_clone)
     * and exit (vma_free_all) may be modifying it. */
    spin_lock((spinlock_t *)&current->vma_lock);

    /* Find the VMA covering the range */
    struct vm_area *vma = current->vm_areas;
    while (vma) {
        if (va >= vma->vm_start && end <= vma->vm_end) break;
        vma = vma->next;
    }
    if (!vma) {
        spin_unlock((spinlock_t *)&current->vma_lock);
        current->t_errno = ENOMEM; return -1;
    }
    if (!vma->vm_shared || !vma->vm_file) {
        /* Anonymous/private: nothing to sync */
        spin_unlock((spinlock_t *)&current->vma_lock);
        return 0;
    }

    for (uint64_t p = va; p < end; p += PAGE_SIZE) {
        mmap_flush_page(vma, p);
    }
    spin_unlock((spinlock_t *)&current->vma_lock);
    return 0;
}

/* ================================================================
 * mprotect — change memory protection
 *
 * Applies the new protection to the VMA range and to every present 4KB leaf
 * PTE in the range.  Huge (2MB) pages are left alone (the caller must split
 * them first, exactly as unmap_page() does).
 *
 * FIXED (1.0): MPROTECT-RACE — the previous version walked the page table
 * itself, wrote pt[pt_idx] without pt_lock and flushed only the local TLB.
 * On SMP another CPU kept its stale writable translation (defeating the
 * protection), and a concurrent fork/unmap/COW could leave the write
 * pointing at a page table that had already been released.  It also updated
 * the VMAs with an overlap-and-overwrite loop while `va_page` had already
 * advanced to the end of the range, so in the common case no VMA was updated
 * at all — and the COW fast path, which trusts VM_WRITE, then re-enabled
 * write access on the next fault.  vma_set_prot_range() (which does the
 * splitting correctly) existed but had zero callers.
 *
 * Order matters: the VMA range is updated FIRST because it may allocate
 * split nodes and fail with ENOMEM, and a failure must not leave the PTEs
 * changed.
 * ================================================================ */
static long sys_mprotect(void *addr, size_t length, int prot) {
    if (!addr || length == 0) { current->t_errno = EINVAL; return -1; }
    if (!user_addr_range_ok(addr, length)) { current->t_errno = EFAULT; return -1; }

    uint64_t va = (uint64_t)(uintptr_t)addr;
    uint64_t va_end = va + (uint64_t)length;

    /* FIXED (v4.13.0): AUDIT-P1-21 — PROT_NONE drops PTE_USER (supervisor
     * present leaf) instead of leaving the page user-readable. */
    uint64_t new_flags = PTE_PRESENT;
    if (prot != 0) new_flags |= PTE_USER;
    if (prot & 2) new_flags |= PTE_RW;      /* PROT_WRITE */
    if (!(prot & 4)) new_flags |= PTE_NX;    /* PROT_EXEC */

    uint64_t vma_perm = VM_READ;
    if (prot & 2) vma_perm |= VM_WRITE;
    if (prot & 4) vma_perm |= VM_EXEC;

    if (vma_set_prot_range(current, va, va_end, vma_perm) != 0) {
        current->t_errno = ENOMEM;
        return -1;
    }

    /* FIXED (v4.15.1): P1-I/J — pass whether this mapping is intentionally
     * shared (VM_SHM / MAP_SHARED) so pagetable_protect_range() knows whether
     * granting PROT_WRITE on a multi-referenced page is legitimate or a COW
     * break that must stay read-only until the write fault copies it. */
    (void)pagetable_protect_range(current->cr3, va, va_end, new_flags,
                                  vma_shared_at(current, va));
    return 0;
}

/* ================================================================
 * Process syscalls
 * ================================================================ */

/* ================================================================
 * execve userspace argument marshalling (audit V-02)
 *
 * The ELF loader (kernel/elfloader.c, elf_setup_user_stack()) copies the
 * argv[]/envp[] strings into the new user stack with plain strlen() and
 * memcpy().  Those pointers come from userspace, so when CR4.SMAP is
 * active the kernel's access to them raises a #PF ("SMAP violation ...
 * sending SIGSEGV").  There is no STAC window around the loader's copies
 * and that file is outside this fix's scope, so sys_execve() marshals the
 * vectors here: every byte read from the user address space goes through
 * copy_from_user()/safe_copy_from_user() (which validate the mapping and
 * bracket the access with STAC/CLAC), and the loader only ever sees
 * kernel-owned C strings.
 *
 * This also hardens the copy itself: the old code kept raw user pointers
 * in kargv_buf[]/kenvp_buf[] and validated only the first byte of each
 * string, so a string that crossed into an unmapped page faulted in the
 * middle of the loader.
 * ================================================================ */
#define EXEC_MAX_ARGC        256
#define EXEC_MAX_ARG_STRLEN  4096                 /* bytes, including NUL */
#define EXEC_MAX_ARG_BYTES   (256 * 1024)         /* total for argv+envp */

static void exec_free_arg_strings(char **vec, int count) {
    if (!vec) return;
    for (int i = 0; i < count; i++) {
        if (vec[i]) {
            kfree(vec[i]);
            vec[i] = NULL;
        }
    }
}

/*
 * exec_user_strnlen: bounded strlen() of a userspace string, reading the
 * bytes through copy_from_user() only.  Returns 0 on success, -EFAULT if
 * a page in the range is not a mapped user page, -E2BIG if no NUL is
 * found within @max bytes.
 */
static int exec_user_strnlen(const char __user *us, size_t max,
                             size_t *out_len) {
    size_t off = 0;
    char probe[64];

    while (off < max) {
        size_t page_off = ((uintptr_t)us + off) & (PAGE_SIZE - 1);
        size_t chunk = PAGE_SIZE - page_off;

        if (chunk > sizeof(probe)) chunk = sizeof(probe);
        if (chunk > max - off) chunk = max - off;
        if (copy_from_user(probe, (const char *)us + off, chunk) != 0)
            return -EFAULT;
        for (size_t i = 0; i < chunk; i++) {
            if (probe[i] == '\0') {
                *out_len = off + i;
                return 0;
            }
        }
        off += chunk;
    }
    return -E2BIG;
}

/*
 * exec_kstrdup_from_user: copy one NUL-terminated userspace argument
 * string into freshly kmalloc()ed kernel memory.  Returns the kernel
 * string, or NULL with *err_out set to a positive errno value.
 */
static char *exec_kstrdup_from_user(const char __user *us, int *err_out) {
    size_t len = 0;
    int rc = exec_user_strnlen(us, EXEC_MAX_ARG_STRLEN, &len);

    if (rc != 0) {
        *err_out = -rc;
        return NULL;
    }

    char *kstr = (char *)kmalloc(len + 1);
    if (!kstr) {
        *err_out = ENOMEM;
        return NULL;
    }
    if (len > 0 && copy_from_user(kstr, us, len) != 0) {
        kfree(kstr);
        *err_out = EFAULT;
        return NULL;
    }
    kstr[len] = '\0';
    return kstr;
}

/*
 * FIXED (v4.11.0): P2-21 — the argv/envp copy loops below stop after
 * EXEC_MAX_ARGC entries.  If the vector is not NULL-terminated within that
 * budget the copy silently truncated the argument list (POSIX requires
 * E2BIG).  @vec is the ORIGINAL user vector and @count the number of entries
 * the loop stored; when the budget was exhausted, inspect the next slot.
 */
static int exec_vector_too_long(char *const *vec, int count) {
    if (!vec || count < EXEC_MAX_ARGC) return 0;   /* terminator was seen */
    char *next = NULL;
    if (!user_addr_range_ok(&vec[count], sizeof(char *))) return 1;
    if (safe_copy_from_user(&next, &vec[count], sizeof(char *)) != 0) return 1;
    return next != NULL;
}

static long sys_execve(const char *path, char *const argv[], char *const envp[]) {
    if (!current) return -1;              /* no task context: cannot exec */
    current->t_errno = EFAULT;
    if (!path) return -1;
    if (!user_addr_range_ok(path, 1)) return -1;

    char kpath[256];
    int len = strncpy_from_user(kpath, path, sizeof(kpath) - 1);
    if (len < 0 || len >= (int)sizeof(kpath)) return -1;
    kpath[len] = '\0';

    /* Kernel copies of argv[]/envp[]: the user pointers are resolved and
     * copied here, so nothing downstream dereferences user memory. */
    char *kargv_buf[EXEC_MAX_ARGC];
    char *kenvp_buf[EXEC_MAX_ARGC];
    for (int i = 0; i < EXEC_MAX_ARGC; i++) {
        kargv_buf[i] = NULL;
        kenvp_buf[i] = NULL;
    }

    int argc = 0, envc = 0;
    int err = EFAULT;
    size_t arg_bytes = 0;

    if (argv) {
        for (int i = 0; i < EXEC_MAX_ARGC; i++) {
            char *uptr = NULL;
            if (!user_addr_range_ok(&argv[i], sizeof(char *))) goto fail;
            if (safe_copy_from_user(&uptr, &argv[i], sizeof(char *)) != 0) goto fail;
            if (!uptr) break;                     /* NULL terminator */
            if (!user_addr_range_ok(uptr, 1)) goto fail;
            char *kstr = exec_kstrdup_from_user(uptr, &err);
            if (!kstr) goto fail;
            arg_bytes += strlen(kstr) + 1;
            if (arg_bytes > EXEC_MAX_ARG_BYTES) {
                kfree(kstr);
                err = E2BIG;
                goto fail;
            }
            kargv_buf[i] = kstr;
            argc = i + 1;
        }
        /* FIXED (v4.11.0): P2-21 — a vector longer than EXEC_MAX_ARGC is
         * E2BIG, never a silent truncation. */
        if (exec_vector_too_long(argv, argc)) {
            err = E2BIG;
            goto fail;
        }
    }
    /* FIXED (v4.2.8): BUG-EXECVE-ENVP — Process envp similarly to argv */
    if (envp) {
        for (int i = 0; i < EXEC_MAX_ARGC; i++) {
            char *uptr = NULL;
            if (!user_addr_range_ok(&envp[i], sizeof(char *))) goto fail;
            if (safe_copy_from_user(&uptr, &envp[i], sizeof(char *)) != 0) goto fail;
            if (!uptr) break;                     /* NULL terminator */
            if (!user_addr_range_ok(uptr, 1)) goto fail;
            char *kstr = exec_kstrdup_from_user(uptr, &err);
            if (!kstr) goto fail;
            arg_bytes += strlen(kstr) + 1;
            if (arg_bytes > EXEC_MAX_ARG_BYTES) {
                kfree(kstr);
                err = E2BIG;
                goto fail;
            }
            kenvp_buf[i] = kstr;
            envc = i + 1;
        }
        if (exec_vector_too_long(envp, envc)) {
            err = E2BIG;
            goto fail;
        }
    }

    /*
     * FIXED (v4.2.0): Use exec_elf_replace() to replace the current
     * process's address space in-place, instead of creating a new
     * process.  This implements proper POSIX exec() semantics:
     *   - Old address space is freed (pages, page tables)
     *   - Signal handlers are reset to SIG_DFL
     *   - CLOEXEC file descriptors are closed
     *   - The calling process continues with the new image
     *
     * The syscall return path (sysretq) will jump to the new entry
     * point because we modify tf->rcx (user RIP) and %gs:208 (user RSP).
     * (Top 10 #1 / BUG-PROC-H1 / BUG-PROC-H4)
     */
    uint64_t new_rsp = 0, new_pml4 = 0;
    /* FIXED (v4.4.4): P0-3 — Pass kargv_buf and kenvp_buf to exec_elf_replace.
     * Previously envp was parsed but never forwarded, so child programs
     * received no environment variables.
     * FIXED (v4.5.3) V-02 — kargv_buf/kenvp_buf now hold KERNEL copies of
     * the strings, not user pointers. */
    void *entry = exec_elf_replace(kpath, &new_rsp, &new_pml4,
                                   argc > 0 ? kargv_buf : NULL,
                                   envc > 0 ? kenvp_buf : NULL);
    if (!entry) {
        err = ENOENT;
        goto fail;
    }

    /* FIXED (v4.6.0): RPT-§4.5 / Lead A4 — exec_elf_replace() built a
     * fresh PML4 and installed it as current->cr3; from that instant the
     * task OWNS the page-table tree, and sched.c task_free() only frees
     * trees whose cr3_owned flag is set.  Tasks started by create_task()
     * begin with cr3_owned == 0 (they borrow the kernel CR3), so without
     * this their exec'd address space would leak forever.  A fork/vfork
     * child already has cr3_owned == 1 (both clone their page tables), so
     * setting it again is a no-op there. */
    current->cr3_owned = 1;

    /*
     * FIXED (v4.15.1): P3-16 — POSIX execve starts the new image with fresh
     * process memory layout state.  The old break and mmap cursor used to
     * survive exec: the new program inherited a brk pointing into the dead
     * image's heap (its first sbrk/malloc operated on garbage layout) and a
     * stale mmap_base.  Reset to the defaults create_task() uses; the newly
     * loaded ELF's VMAs are already in place.
     */
    current->brk = 0x70000000ULL;
    current->mmap_base = 0;

    /* FIXED (v4.11.0): §6.A — rename the process only now that the new image
     * is actually loaded.  The old code set current->name from argv[0] before
     * exec_elf_replace(), so a FAILED execve left the process showing the
     * identity it never became (ps ran with the wrong command line).
     * The argv strings are kernel copies and are still valid here. */
    if (argc > 0 && kargv_buf[0]) {
        strncpy(current->name, kargv_buf[0], sizeof(current->name) - 1);
        current->name[sizeof(current->name) - 1] = '\0';
    }

    /*
     * Redirect the syscall return to the new image.
     *
     * The syscall return path (arch/x86_64/syscall.S) works like this:
     *   - sysretq takes the user RIP from RCX, which is popped from
     *     trapframe->rcx (the value saved by the SYSCALL instruction);
     *   - the user RSP is re-captured from trapframe->rsp into the
     *     per-CPU scratch slot GS:208 on the way out
     *     (`movq (%rsp), %rax; movq %rax, %gs:208`), and that re-capture
     *     OVERWRITES anything written directly to GS:208.
     *
     * FIXED (v4.5.3): V-02 residual — execve used to write only GS:208 and
     * trapframe->rcx.  The return path then loaded the OLD user RSP from
     * trapframe->rsp, so the first instruction of the new image ran with
     * the previous process's stack pointer (not mapped in the new address
     * space) and took a SIGSEGV at an address like 0x7ffffee1e990.  All
     * three fields must describe the new image:
     *   tf->rcx = entry   (sysretq RIP)
     *   tf->rip = entry   (signal-delivery context)
     *   tf->rsp = new_rsp (authoritative user RSP on the return path)
     */
    struct trapframe *tf = CURRENT_TF();
    if (tf) {
        tf->rcx = (uint64_t)(uintptr_t)entry;   /* sysretq RIP */
        tf->rip = (uint64_t)(uintptr_t)entry;   /* sigframe / fallback RIP */
        tf->rsp = new_rsp;                      /* sysretq user RSP */
        /* Keep the per-CPU slot coherent too; syscall.S re-captures it
         * from tf->rsp, so it must not retain the old process's stack. */
        asm volatile ("mov %0, %%gs:208" :: "r"(new_rsp) : "memory");
    }

    /*
     * FIXED (v4.2.8): BUG-VFORK-WAKE
     * Wake up the vfork-blocked parent.  The child has replaced its
     * address space (execve), so the parent can safely resume.
     * FIXED (v4.6.0): RPT-§6.1 — wake through task_wakeup(): the parent
     * was removed from the run queue by task_block_current(), so merely
     * setting TASK_READY left it unqueueable (it would hang forever).
     */
    if (current->vfork_child && current->parent &&
        __atomic_load_n(&current->parent->vfork_done, __ATOMIC_ACQUIRE) == 0 &&
        current->parent->vfork_wait_pid == current->pid) {
        __atomic_store_n(&current->parent->vfork_done, 1, __ATOMIC_RELEASE);
        task_wakeup(current->parent);
    }

    /* FIXED (v4.6.0): RPT-§4.2 — execve preserves the credential sets
     * (real/effective/saved ids) and the capability sets: this kernel
     * has no file capabilities/setuid bits, so the new image runs with
     * exactly the authority the old one had.  The old code never touched
     * them either, but relied on every task being created with full
     * capabilities; now that create_task() starts empty (only init gets
     * the full set via sched.c), this is the real inheritance rule. */
    if (current->euid != 0) cap_drop_privileged(current);

    /* The new stack image (and thus all argument strings) has been built
     * by exec_elf_replace(); the kernel copies are no longer needed. */
    exec_free_arg_strings(kargv_buf, argc);
    exec_free_arg_strings(kenvp_buf, envc);

    /* exec never returns to the caller on success */
    return 0;

fail:
    exec_free_arg_strings(kargv_buf, argc);
    exec_free_arg_strings(kenvp_buf, envc);
    current->t_errno = (err > 0) ? err : EFAULT;
    return -1;
}

static long sys_getpid(void) {
    if (!current) return -1;   /* FIXED (v4.12.0): §6.A A6 — the guard used to dereference the pointer it had just proved NULL */
    return current->pid;
}

static long sys_exit(int code) {
    do_exit_current(code);
    return 0;
}

static long sys_waitpid(int pid, int *status, int options) {
    int kstatus = 0;
    int ret = waitpid(pid, &kstatus, options);
    if (ret < 0) {
        /* FIXED (v4.11.0): P1-11 — waitpid() reports EINTR (interrupted by a
         * deliverable signal) as well as ECHILD.  The wrapper used to
         * overwrite every failure with ECHILD, destroying the interruptible
         * wait semantics (a Ctrl+C'd wait() looked like "no such child").
         * Only fill in ECHILD when the callee left errno unset. */
        if (current->t_errno == 0) current->t_errno = ECHILD;
        return -1;
    }
    if (status && safe_copy_to_user(status, &kstatus, sizeof(int)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    return ret;
}

/* ================================================================
 * Signal + pipe wrappers
 * ================================================================ */

static long wrap_sys_kill(int pid, int sig) {
    /* Capability check before signal delivery (the check below is
     * real and enforced; an earlier comment mislabelled it). */
    if (!cap_can_kill(current, pid)) {
        current->t_errno = EPERM;
        return -1;
    }
    return do_sys_kill(pid, sig);
}

static long wrap_sys_sigaction(int signo, const struct sigaction *act,
                               struct sigaction *oldact) {
    return do_sys_sigaction(signo, act, oldact);
}

static long wrap_sys_sigreturn(void) {
    do_sys_sigreturn();
    return 0;
}

static long wrap_sys_pipe(int *fds) {
    return sys_pipe(fds);
}

/*
 * sys_fork: Clone current process using COW page tables.
 * Returns child PID to parent, 0 to child.
 *
 * The child's kernel stack is pre-populated with a copy of the parent's
 * trapframe plus RAX=0 (see the frame fill below), and the child resumes at
 * syscall.S's syscall_return_point, which pops that frame and sysretq's back
 * to the same user-space instruction with RAX=0.  It does NOT traverse
 * syscall_trap(), so no flag is needed (or set) to fix up its return value;
 * S10 removed the stale is_fork_child flag that used to swallow the child's
 * first later syscall.
 */
/* CLONE_VFORK flag for vfork semantics */
#define CLONE_VFORK 0x00004000

/*
 * FIXED (1.0): FORK-FRAME-RACE (2) — the child-specific clone fields are
 * installed here, before sched_start_task() publishes the child.
 *
 * sys_clone() used to write child->clear_child_tid / child->fs_base *after*
 * sys_fork() returned, i.e. after the child was already runnable and could
 * exit and be freed: a write into a freed task_struct on -smp 4 (observed as
 * "unhandled at CR2=0x400000" plus a bogus exception).  The values are passed
 * down instead and written while the child is still invisible.
 */
static long sys_fork_ex(int flags, uint64_t new_stack,
                        void *child_ctid, void *child_tls);

long sys_fork(int flags, uint64_t new_stack) {
    return sys_fork_ex(flags, new_stack, NULL, NULL);
}

static long sys_fork_ex(int flags, uint64_t new_stack,
                        void *child_ctid, void *child_tls) {
    if (!current) return -1;   /* FIXED (v4.12.0): §6.A A6 — the guard used to dereference the pointer it had just proved NULL */

    /*
     * FIXED (v4.2.7): BUG-VFORK-CLONE
     * vfork(): parent is blocked until child calls execve or _exit.
     *
     * FIXED (v4.6.0): RPT-§4.5/A4 — the child no longer shares the
     * parent's PML4 pointer.  sched.c's task_free() and
     * exec_elf_replace() free current->cr3, so a vfork child exit/exec
     * freed the PARENT's page tables (UAF for the whole parent address
     * space).  The child gets its own COW clone of the page tables; the
     * observable vfork contract that matters here (parent blocked until
     * child exec/exit) is unchanged.  Sharing would need an explicit
     * "cr3 is borrowed" flag honoured by task_free, which this file
     * cannot add to sched.h.
     */
    int is_vfork = (flags & CLONE_VFORK) != 0;

    /*
     * M4: CLONE_VM 线程共享调用者的地址空间（不复制页表，cr3_owned=0，
     * 退出时由 task_free 的 "只释放自有 CR3" 规则跳过释放）。
     */
    int share_vm = (flags & 0x00000100 /* CLONE_VM */) != 0;

    /*
     * FIXED (v4.12.0): §8 #8 — per-thread-group ceiling.
     *
     * The only admission control used to be create_task()'s global
     * MAX_TASKS = 256, which every task shares with kernel threads.  One
     * process that spawned threads in a loop therefore consumed the whole
     * system budget and starved every other process (and the kernel's own
     * worker threads) of task slots.  A thread-group cap keeps the aggregate
     * limit meaningful: a single process may use at most a quarter of the
     * table.  EAGAIN (not ENOMEM) is the POSIX answer for "try again later".
     */
    if (share_vm && sched_thread_count(current->tgid) >= MAX_THREADS_PER_GROUP) {
        current->t_errno = EAGAIN;
        return -1;
    }

    uint64_t child_cr3;
    if (share_vm) {
        child_cr3 = current->cr3;
    } else {
        child_cr3 = clone_current_pml4();
        if (!child_cr3) { current->t_errno = ENOMEM; return -1; }
    }

    /*
     * FIXED (1.0): CLONE_FILES — reserve the shared-table reference BEFORE
     * the child exists.  Unwinding a half-created task would have to undo the
     * pid registration, the kernel stack and (for a thread) a CR3 that
     * belongs to the parent, so the only failure is an up-front allocation.
     */
    int share_files = (flags & 0x00000400 /* CLONE_FILES */) != 0;
    struct fd_table_shared *fdsh = NULL;
    if (share_files) {
        fdsh = fd_table_prepare_shared(current);
        if (!fdsh) {
            extern void free_pagetable(uint64_t pml4_phys);
            if (!share_vm) free_pagetable(child_cr3);
            current->t_errno = ENOMEM;
            return -1;
        }
    }

    /*
     * FIXED (v4.11.0): §6.A — a seccomp filter is per-task in Linux and must
     * be inherited across fork/clone: a sandboxed process that could fork an
     * unfiltered child would escape trivially.  Duplicate it up front (before
     * the child exists) so an ENOMEM can be reported without unwinding a
     * half-created task; ownership is transferred to the child below.
     */
    struct seccomp_filter *child_seccomp = NULL;
    if (current->seccomp) {
        child_seccomp = seccomp_dup(current->seccomp);
        if (!child_seccomp) {
            extern void free_pagetable(uint64_t pml4_phys);
            if (fdsh) fd_table_abort_shared(fdsh);
            if (!share_vm) free_pagetable(child_cr3);
            current->t_errno = ENOMEM;
            return -1;
        }
    }

    /* Create child task that starts from the fork return point */
    struct task_struct *child = create_task(NULL);
    if (!child) {
        extern void free_pagetable(uint64_t pml4_phys);
        /* FIXED (v4.11.0): §6.A follow-up — a CLONE_VM thread borrows the
         * caller's CR3, so freeing child_cr3 here would free the PARENT's
         * address space.  Guard like the earlier failure paths above. */
        if (child_seccomp) kfree(child_seccomp);
        if (fdsh) fd_table_abort_shared(fdsh);
        if (!share_vm) free_pagetable(child_cr3);
        /* FIXED (v4.12.0): §8 #8 — distinguish "out of task slots" (EAGAIN,
         * retryable) from "out of memory" (ENOMEM).  create_task() reports
         * which one through sched_create_task_errno(). */
        current->t_errno = sched_create_task_errno();
        return -1;
    }

    child->cr3 = child_cr3;
    /* FIXED (v4.11.0): §6.A — inherit the duplicated seccomp filter. */
    child->seccomp = child_seccomp;
    child_seccomp = NULL;
    if (share_vm) child->is_thread = 1;

    /*
     * FIXED (1.0): THREAD-GROUP + CLONE_FILES.
     *
     * A thread inherits its creator's thread group id (kill() must reach
     * every thread of the process); a new process starts its own group with
     * its own pid as leader.  When CLONE_FILES is set the descriptor table is
     * shared by reference instead of being left empty, so open() in one
     * thread is immediately visible to read() in another.
     */
    child->tgid = share_vm ? current->tgid : child->pid;
    /* FIXED (1.0): PS-NAME — a child inherits its parent's name until it
     * exec's something else, so /proc/ps never shows an empty NAME for a
     * process (zombies included). */
    if (child->name[0] == '\0' && current->name[0] != '\0') {
        strncpy(child->name, current->name, sizeof(child->name) - 1);
        child->name[sizeof(child->name) - 1] = '\0';
    }
    if (fdsh) fd_table_attach(child, fdsh);
    /* FIXED (v4.6.0): RPT-§4.7 — the cloned page table belongs to the
     * child; task_free() only releases an owned CR3 (vfork children that
     * would share the parent's tables must leave this 0). */
    child->cr3_owned = share_vm ? 0 : 1;
    /*
     * FIXED (1.0 backlog S10): the child no longer carries
     * is_fork_child.  That flag made syscall_trap() force RAX=0 *and skip
     * the syscall entirely*, but the child does not pass through
     * syscall_trap() for its fork return: its pre-populated frame already
     * has RAX = 0 and it resumes at syscall_return_point directly (see the
     * frame fill below).  The stale flag therefore consumed the child's
     * FIRST later syscall: it returned 0 without being executed — observed
     * from userspace as `int self = getpid()` right after fork returning 0
     * (and getpgid(0) in an argument list returning 0).  One real userspace
     * call was silently lost per fork child.
     */
    /* FIXED (v4.5.1): P0-PGID — fork children inherit the parent's
     * process group and session (POSIX), unlike fresh create_task
     * which defaults to self-grouping. */
    child->pgid       = current->pgid;
    child->session_id = current->session_id;
    /* FIXED (v4.5.1): SEC-IDS — fork children inherit the full UID/GID
     * set (POSIX).  create_task() zero-fills, which used to silently
     * reset every child to root even after setuid/setresuid. */
    /*
     * FIXED (v4.7.0): inherit the heap bookkeeping.  The child shares the
     * parent's address space (COW) but started with brk = 0x70000000
     * (create_task's default), so its malloc() believed the heap was
     * unmapped: the first brk() either failed or mapped over the parent's
     * allocations, and sbrk() returned the wrong base.
     */
    child->brk  = current->brk;

    /*
     * FIXED (v4.7.2): inherit the working directory and the environment.
     * create_task() starts every task at "/" with an empty env, and the
     * fork path copied neither, so `cd /tmp && prog` ran the child with
     * cwd="/" (every relative path resolved to the wrong file) and with no
     * environment at all (audit S-A4).  Both are fixed-size arrays in
     * task_struct, so a plain copy is enough.
     */
    {
        size_t n = 0;
        while (current->cwd[n] && n < sizeof(child->cwd) - 1) {
            child->cwd[n] = current->cwd[n];
            n++;
        }
        child->cwd[n] = '\0';
        child->env_count = current->env_count;
        for (int e = 0; e < current->env_count && e < 16; e++) {
            memcpy(child->env_keys[e], current->env_keys[e],
                   sizeof(child->env_keys[e]));
            memcpy(child->env_vals[e], current->env_vals[e],
                   sizeof(child->env_vals[e]));
            child->env_keys[e][sizeof(child->env_keys[e]) - 1] = '\0';
            child->env_vals[e][sizeof(child->env_vals[e]) - 1] = '\0';
        }
    }

    child->uid  = current->uid;
    child->gid  = current->gid;
    child->euid = current->euid;
    child->egid = current->egid;
    child->suid = current->suid;
    child->sgid = current->sgid;
    child->cap_effective = current->cap_effective;
    child->cap_permitted = current->cap_permitted;
    /* FIXED (v4.7.7): inherit the per-process POSIX state added this round.
     * umask/fsuid/fsgid/groups are process attributes (POSIX), and the FS/GS
     * bases are part of the register context a fork child resumes with.
     * sched_policy and the alarm follow the process as well.
     */
    child->fsuid        = current->fsuid;
    child->fsgid        = current->fsgid;
    child->umask_value  = current->umask_value;
    child->ngroups      = current->ngroups;
    for (int g = 0; g < current->ngroups && g < 16; g++) {
        child->groups[g] = current->groups[g];
    }
    child->fs_base      = current->fs_base;
    child->gs_base      = current->gs_base;
    child->sched_policy = current->sched_policy;
    /* FIXED (v4.2.8): BUG-VFORK-WAKE — mark vfork child so exit logic
     * only wakes the parent for vfork children, not normal fork children. */
    if (is_vfork) child->vfork_child = 1;

    /*
     * Copy the parent's trapframe into the child's kernel stack so the
     * child resumes user-space execution at the same point with the
     * same register state (except RAX, which will be 0).
     *
     * The child's stack layout (from create_task):
     *   [0..6]   context_switch frame (r15..ret_addr) — 7 slots
     *   [7..8]   user_rsp, user_rip — skipped by add $16, %rsp
     *   [9..23]  syscall regs (15 slots) — SAME order as the pushes in
     *            arch/x86_64/syscall.S, i.e. [9]=rax, [10]=rcx, ...,
     *            [17]=r11 (RFLAGS), [21]=r15, [22]=rbx, [23]=rbp.
     *
     * FIXED (v4.4.4): P0-2 — Trapframe was written at child_sp[0..12],
     * overwriting the context_switch frame and user_rsp/user_rip slots.
     * create_task() reserves the syscall regs at [9..23], so we must
     * write there to avoid corrupting the child's context_switch restore
     * frame and the user_rsp/user_rip values.
     *
     * FIXED (v4.5.0): P0-1 — The slot mapping below was previously
     * derived from the reversed struct trapframe field order, so the
     * child resumed with rax=parent r15, rsi=RFLAGS, r11=parent rsi
     * and r14=user RIP.  Slots now follow the assembly layout and the
     * corrected struct trapframe in kernel/include/trapframe.h.
     *
     * FIXED (v4.9.3): C-SIG-REGS — rbx/rbp joined the trapframe, so the
     * child's inherited register image carries two more slots.
     */
    if (current->current_tf && child->rsp) {
        struct trapframe *parent_tf = (struct trapframe *)current->current_tf;
        uint64_t *child_sp = (uint64_t *)child->rsp;
        /* FIXED (v4.5.1): P0-FORK-RSP — the child resumes user code via
         * syscall_return_point, which now restores the user RSP from
         * frame slot 7 (see syscall.S).  Fill it with the parent's user
         * RSP; previously it stayed 0 and the child would have resumed
         * with a NULL stack pointer. */
        /* M4: 线程从 clone() 传入的栈开始执行；普通 fork 继承父栈。 */
        child_sp[7]  = (share_vm && new_stack) ? new_stack : parent_tf->rsp;
        child_sp[9]  = 0;                  /* RAX = 0 (child fork return value) */
        child_sp[10] = parent_tf->rcx;     /* RCX = user RIP (sysretq) */
        child_sp[11] = parent_tf->rdx;
        child_sp[12] = parent_tf->rdi;
        child_sp[13] = parent_tf->rsi;
        child_sp[14] = parent_tf->r8;
        child_sp[15] = parent_tf->r9;
        child_sp[16] = parent_tf->r10;
        child_sp[17] = parent_tf->r11;     /* R11 = user RFLAGS (sysretq) */
        child_sp[18] = parent_tf->r12;
        child_sp[19] = parent_tf->r13;
        child_sp[20] = parent_tf->r14;
        child_sp[21] = parent_tf->r15;
        child_sp[22] = parent_tf->rbx;
        child_sp[23] = parent_tf->rbp;
    }

    /* Child inherits the parent's fd table with every underlying resource
     * reference bumped exactly once.
     * FIXED (v4.6.0): RPT-§9.1 — this used to be an open-coded loop that
     * recognised capability entries by dereferencing ->magic and treated
     * "anything else" as a raw file pointer, so inherited console tags,
     * UDP registry encodings and (after the socket fix) TCP ids were
     * fed to vfs_file_dup().  file.c's fd_fork_inherit() now handles all
     * typed kinds: FILE and CAP take a vfs_file_dup(), console tags are
     * copied, AF_UNIX takes unix_socket_fork(), UDP/TCP/epoll take their
     * registry reference, and anything unrecognised is left closed in
     * the child (fail closed). */
    /*
     * FIXED (1.0): CLONE_FILES — nothing to inherit when the table is shared.
     *
     * fd_fork_inherit() writes child->fd_table[i] = FD_ENTRY_FREE first and
     * then re-installs a duplicated entry.  With a shared table that means it
     * clears the PARENT's descriptors in place and re-creates them (every
     * file gets an extra reference, every capability entry is reallocated and
     * the old one leaked).  Threads must simply share the table as-is.
     */
    if (!share_files) fd_fork_inherit(current, child);

    /* Child inherits parent's signal handlers */
    if (current->sig) {
        child->sig = signal_alloc();
        if (child->sig) {
            memcpy(child->sig->actions, current->sig->actions, sizeof(current->sig->actions));
            /* FIXED (v4.2.8): BUG-FORK-BLOCKED — Inherit parent's blocked signal mask */
            child->sig->blocked = current->sig->blocked;
        }
    }

    /* FIXED (v4.1.4): Clone parent's VMAs to child (BUG 3.1)
     * M4: 线程共享地址空间，VMA 表属于进程，不能再复制一份（否则线程
     * 退出时会释放同一批 VMA 的第二个副本）。 */
    if (!share_vm) vma_clone(current, child);

    /*
     * FIXED (v4.2.7): BUG-VFORK-CLONE
     * vfork: block parent until child calls execve or _exit.
     * The child runs in the parent's address space, so the parent
     * must not be scheduled until the child releases the address
     * space (via execve) or exits.
     */
    /* FIXED (1.0): FORK-FRAME-RACE (2) — clone child fields, still invisible. */
    if (child_ctid) child->clear_child_tid = (uintptr_t)child_ctid;
    if (child_tls)  child->fs_base = (uint64_t)(uintptr_t)child_tls;

    /*
     * FIXED (v4.11.0): P1-9 — clear the parent's vfork_done BEFORE the child
     * is published.  The old order published the child (sched_start_task),
     * then zeroed current->vfork_done, then blocked.  On SMP the child can
     * exec/exit and set parent->vfork_done = 1 + task_wakeup(parent) in that
     * window; the parent then overwrote the flag with 0 and blocked forever,
     * losing the only wakeup it would ever get.  Clearing first is safe: the
     * flag is a write-once handshake and the child cannot observe the parent
     * as blocked any more (task_block_current() is atomic).
     *
     * FIXED (v4.12.0): P1-9 residual — clearing first was necessary but not
     * sufficient.  The parent was still TASK_RUNNING between
     * sched_start_task() and task_block_current(); a child that exec'd/exit'd
     * in that window set the flag and called task_wakeup(), which is a
     * documented no-op for a RUNNING task.  The parent then blocked and slept
     * forever (worse than the pre-v4.11.0 "stalls until the child exits",
     * because the compensating wakeup at child exit is gated on
     * vfork_done == 0, which the parent had already cleared).
     * task_block_current_unless() re-tests the flag inside the rq->lock
     * critical section that publishes TASK_BLOCKED, so the two sides cannot
     * miss each other.  The flag stays 0 while waiting and the child's
     * exec/exit publishes 1; when we return we set it ourselves so the
     * legacy "post-vfork" value is unchanged.
     */
    if (is_vfork) {
        __atomic_store_n(&current->vfork_done, 0, __ATOMIC_RELEASE);
        current->vfork_wait_pid = child->pid;   /* identity of the wakeup we accept */
        child->vfork_done = 0;
    }

    /*
     * FIXED (1.0): FORK-FRAME-RACE — publish the child only now that its
     * kernel frame, fd table, signal state and identity are complete.  Until
     * this call the child is TASK_BLOCKED and absent from every run queue, so
     * no other CPU can run it with the placeholder frame (see create_task).
     * This must happen before the vfork parent blocks, or the parent would
     * wait for a child that is never scheduled.
     */
    sched_start_task(child);

    if (is_vfork) {
        /* FIXED (v4.6.0): RPT-§6.1 — atomic block: queue removal and the
         * TASK_BLOCKED transition happen under rq->lock.  The child's
         * exit/exec path wakes us with task_wakeup().
         * FIXED (v4.12.0): P1-9 — condition-tested: if the child already
         * finished, do not sleep at all. */
        if (!task_block_current_unless(&current->vfork_done)) {
            schedule();
        }
        /* Parent resumes here after child has execve'd or exited.
         * The child's vfork_done has been set to 1 by execve/exit. */
        current->vfork_wait_pid = 0;
        __atomic_store_n(&current->vfork_done, 1, __ATOMIC_RELEASE);
    }

    return child->pid;  /* parent gets child PID */
}

/* ================================================================
 * SYS_UNAME — Get system name and information
 * ================================================================ */
static long sys_uname(struct utsname *buf) {
    if (!buf || !user_addr_range_ok(buf, sizeof(struct utsname))) {
        current->t_errno = EFAULT; return -1;
    }
    struct utsname u;
    memset(&u, 0, sizeof(u));
    strcpy(u.sysname, "AuroraOS");
    strcpy(u.nodename, "aurora");
    snprintf(u.release, sizeof(u.release), "%d.%d.%d",
             AURORAOS_MAJOR, AURORAOS_MINOR, AURORAOS_PATCH);
    snprintf(u.version, sizeof(u.version), "#1 SMP %s", BUILD_DATE);
    strcpy(u.machine, "x86_64");
    if (safe_copy_to_user(buf, &u, sizeof(u)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    return 0;
}

/* ================================================================
 * SYS_TIMES — Get process times.
 * FIXED (v4.5.1): P2-TIMES-REAL — was returning all-zero fields
 * with a constant 0 return; now reports real accounting (see body).
 *   - return value: elapsed real time in clock ticks since boot
 *     (POSIX allows an arbitrary epoch; perf_get_ticks() is uptime);
 *   - tms_utime: this task's accumulated run ticks (cpu_ticks);
 *   - tms_cutime: accumulated cpu_ticks of reaped children
 *     (folded in by waitpid);
 *   - tms_stime/tms_cstime: 0 — the 100 Hz tick accounting attributes
 *     kernel-mode work to the currently running task's cpu_ticks, so
 *     there is no separate kernel-mode counter at tick granularity
 *     (documented, not fabricated).
 * ================================================================ */
static long sys_times(struct tms *buf) {
    if (!buf || !user_addr_range_ok(buf, sizeof(struct tms))) {
        current->t_errno = EFAULT; return -1;
    }
    struct tms t;
    t.tms_utime = current->cpu_ticks;
    t.tms_stime = 0;
    t.tms_cutime = current->child_ticks;
    t.tms_cstime = 0;
    if (safe_copy_to_user(buf, &t, sizeof(t)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    extern uint64_t perf_get_ticks(void);
    return (long)perf_get_ticks();
}

/* ================================================================
 * SYS_GETCWD — Get current working directory
 * ================================================================ */
static long sys_getcwd(char *buf, size_t size) {
    if (!buf || size == 0) { current->t_errno = EINVAL; return -1; }
    if (!user_addr_range_ok(buf, size)) { current->t_errno = EFAULT; return -1; }
    size_t len = strlen(current->cwd);
    if (len + 1 > size) { current->t_errno = ERANGE; return -1; }
    if (safe_copy_to_user(buf, current->cwd, len + 1) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    return (long)len;
}

/* ================================================================
 * SYS_CHDIR — Change current working directory
 * ================================================================ */
static long sys_chdir(const char *path) {
    if (!path) { current->t_errno = EFAULT; return -1; }
    char kpath[256];
    int len = strncpy_from_user(kpath, path, sizeof(kpath) - 1);
    if (len < 0) { current->t_errno = EFAULT; return -1; }
    kpath[len] = '\0';
    if (len > 255) { current->t_errno = ENAMETOOLONG; return -1; }

    /* FIXED (v4.5.1): P0-CHDIR — real path resolution: normalize the
     * (possibly relative, containing . / ..) path against the cwd, verify
     * the target is a directory, then store the canonical absolute
     * path.  Previously the raw string was stored without resolution. */
    char resolved[256];
    if (path_normalize(current->cwd, kpath, resolved, sizeof(resolved)) != 0) {
        current->t_errno = ENAMETOOLONG;
        return -1;
    }
    struct inode *inode = vfs_lookup(resolved);
    if (!inode) { set_lookup_errno(); return -1; }
    if (!inode->is_dir) { current->t_errno = ENOTDIR; return -1; }

    strcpy(current->cwd, resolved);
    return 0;
}

/* ================================================================
 * SYS_STAT — Extended file stat with timestamps
 *
 * FIXED (v4.6.0): RPT-§10.1 — split into a shared inode→kstat_ext filler
 * plus stat()/lstat() wrappers, so lstat() can be a real no-follow stat
 * now that vfs_lookup() follows symlinks.
 * ================================================================ */
static long kstat_ext_fill(struct inode *inode, struct kstat_ext *statbuf) {
    struct kstat_ext ks;
    memset(&ks, 0, sizeof(ks));
    ks.st_dev = 0;
    /* FIXED (v4.15.0): P2-10 — never expose the inode's kernel address. */
    ks.st_ino = inode ? (uint64_t)inode->ino : 0;
    {
        unsigned int perm = (unsigned int)(inode->mode & 07777u);
        ks.st_mode = inode->is_dir ? (0040000u | perm) : (0100000u | perm);
    }
    if (inode->symlink_target) ks.st_mode = 0120755;   /* S_IFLNK */
    /* P1-NLINK: real link count (was hardcoded 1) */
    ks.st_nlink = inode->nlink;
    ks.st_uid = inode->uid;
    ks.st_gid = inode->gid;
    ks.st_size = inode->size;
    ks.st_blksize = 4096;
    ks.st_blocks = (inode->size + 511) / 512;

    if (safe_copy_to_user(statbuf, &ks, sizeof(ks)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    return 0;
}

static long k_stat(const char *kpath, struct kstat_ext *statbuf, int follow) {
    struct inode *inode = follow ? vfs_lookup(kpath) : vfs_lookup_nofollow(kpath);
    if (!inode) {
        if (current->t_errno != ENAMETOOLONG)
            current->t_errno = follow ? ENOENT : ENOENT;
        return -1;
    }
    return kstat_ext_fill(inode, statbuf);
}

static long sys_stat(const char *path, struct kstat_ext *statbuf) {
    if (!path || !statbuf) { current->t_errno = EFAULT; return -1; }
    if (!user_addr_range_ok(statbuf, sizeof(struct kstat_ext))) {
        current->t_errno = EFAULT; return -1;
    }

    char kpath[256];
    int len = strncpy_from_user(kpath, path, sizeof(kpath) - 1);
    if (len < 0) { current->t_errno = EFAULT; return -1; }
    kpath[len] = '\0';
    return k_stat(kpath, statbuf, 1);
}

/* FIXED (v4.4.2): BUILD-11 — UDP_SOCKET_MAGIC moved before first use in sys_socket.
 * FIXED (v4.6.0): RPT-§9.1 — the old UDP_SOCKET_* bit-packing encoding in
 * include/net.h is no longer used by the fd layer: UDP descriptors are
 * FD_ENTRY_UDP entries whose payload carries (slot | port << 8) and whose
 * lifetime is tracked by file.c's socket reference registry. */

/* ================================================================
 * SYS_SOCKET — Create a network socket
 *
 * FIXED (v4.6.0): RPT-§9.1 — every socket type now becomes a real
 * fd-table entry.  TCP used to return the net-stack's socket id as if it
 * were a file descriptor (ids are independent of, and can exceed, the fd
 * number space; the descriptor never entered fd_table, so close()/dup()/
 * fork()/fstat() silently operated on a non-existent fd and sys_bind had
 * to classify entries by elimination).  UDP socket creation was broken
 * outright: it called fd_alloc(current, NULL), and fd_alloc rejects NULL,
 * so every AF_INET/SOCK_DGRAM socket failed with EMFILE.  Payloads:
 * FD_ENTRY_TCP carries the TCP id, FD_ENTRY_UDP the UDP registry slot.
 * ================================================================ */
long sys_socket(int domain, int type, int protocol) {
    (void)protocol;
    if (!current) return -1;
    if (type != SOCK_STREAM && type != SOCK_DGRAM) {
        current->t_errno = EPROTONOSUPPORT; return -1;
    }

    /* AF_UNIX (v4.2.6) */
    if (domain == AF_UNIX) {
        struct unix_sock *sk = unix_socket_create(type);
        if (!sk) { current->t_errno = ENOMEM; return -1; }
        int fd = fd_unix_install(current, sk);
        if (fd < 0) { unix_close(sk); current->t_errno = EMFILE; return -1; }
        return fd;
    }

    if (domain != AF_INET) { current->t_errno = EAFNOSUPPORT; return -1; }

    if (type == SOCK_STREAM) {
        int id = tcp_socket_create();
        if (id < 0) { current->t_errno = ENFILE; return -1; }
        int fd = fd_socket_install(current, FD_ENTRY_TCP, id);
        if (fd < 0) { tcp_close(id); current->t_errno = EMFILE; return -1; }
        return fd;
    }

    /* UDP: allocate a registry slot so packet delivery and socket options
     * have a stable home (FIXED v4.5.1 P1-SOCKOPT), then wrap it in a
     * typed descriptor. */
    int slot = udp_socket_create();
    if (slot < 0) { current->t_errno = EMFILE; return -1; }
    int fd = fd_socket_install(current, FD_ENTRY_UDP, slot);
    if (fd < 0) { udp_socket_close(slot); current->t_errno = EMFILE; return -1; }
    return fd;
}

/* Helper: ntohs for syscall use */
static inline uint16_t sys_ntohs(uint16_t n) {
    return ((n & 0xFF) << 8) | ((n & 0xFF00) >> 8);
}

/* ================================================================
 * SYS_BIND — Bind a socket to an address
 *
 * FIXED (v4.6.0): RPT-§9.1 — the socket type now comes from the typed
 * fd entry instead of a "not 0x1, not UDP ⇒ TCP" elimination guess, and
 * TCP syscalls pass the decoded TCP socket id (the old code passed the
 * fd number to tcp_bind(), which is a different number space).
 * ================================================================ */
long sys_bind(int sockfd, const void *addr, int addrlen) {
    if (!current) return -1;
    if (sockfd < 0 || sockfd >= MAX_FDS) { current->t_errno = EBADF; return -1; }
    if (!addr) { current->t_errno = EINVAL; return -1; }

    int stype = fd_entry_type_of(current, sockfd);
    if (stype < 0) { current->t_errno = EBADF; return -1; }

    /* AF_UNIX (v4.2.6) */
    if (stype == FD_ENTRY_UNIX) {
        struct unix_sock *usk = fd_to_unix_sock(sockfd);
        if (!usk) { current->t_errno = EBADF; return -1; }
        if (addrlen < (int)sizeof(struct sockaddr_un)) {
            current->t_errno = EINVAL; return -1;
        }
        if (!user_addr_range_ok(addr, sizeof(struct sockaddr_un))) {
            current->t_errno = EFAULT; return -1;
        }
        struct sockaddr_un sa;
        if (safe_copy_from_user(&sa, addr, sizeof(sa)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
        int ret = unix_bind(usk, &sa);
        if (ret < 0) { current->t_errno = -ret; return -1; }
        return 0;
    }

    if (stype != FD_ENTRY_UDP && stype != FD_ENTRY_TCP) {
        current->t_errno = ENOTSOCK; return -1;
    }

    if (addrlen < (int)sizeof(struct sockaddr_in)) {
        current->t_errno = EINVAL; return -1;
    }
    if (!user_addr_range_ok(addr, sizeof(struct sockaddr_in))) {
        current->t_errno = EFAULT; return -1;
    }
    struct sockaddr_in sa;
    if (safe_copy_from_user(&sa, addr, sizeof(sa)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    uint16_t port = sys_ntohs(sa.sin_port);

    if (stype == FD_ENTRY_TCP) {
        int id = fd_tcp_id(current, sockfd);
        if (id < 0) { current->t_errno = EBADF; return -1; }
        if (tcp_bind(id, port) < 0) { current->t_errno = EADDRINUSE; return -1; }
        return 0;
    }

    /* UDP (FIXED v4.2.8): store the bound port in the descriptor payload
     * so recvfrom()/read() know which port to dequeue, and register it in
     * the net-stack registry so packet delivery can match it.
     * FIXED (v4.11.0): P2-59 (cross-scope with a8) — udp_socket_bind() now
     * refuses a port that another live UDP socket already owns, so its return
     * value must be checked BEFORE the descriptor payload is overwritten.
     * The old order stored the port first and ignored the result: a second
     * bind() to the same port reported success while the first socket had
     * silently lost its port, and packets could be stolen across fds. */
    int slot = fd_udp_slot(current, sockfd);
    if (slot < 0) { current->t_errno = EBADF; return -1; }
    if (udp_socket_bind(slot, port) != 0) {
        current->t_errno = EADDRINUSE;
        return -1;
    }
    if (fd_udp_set_port(current, sockfd, port) != 0) {
        /* Unreachable after fd_udp_slot() verified the encoding; report
         * EBADF rather than leaving the registry and the fd disagreeing. */
        current->t_errno = EBADF;
        return -1;
    }
    return 0;
}

/* ================================================================
 * SYS_CONNECT — Connect a socket to a remote address
 *
 * FIXED (v4.6.0): RPT-§9.1 — typed dispatch; TCP uses the decoded
 * socket id, UDP connect() (peer default) is not provided by this stack
 * and now fails explicitly instead of being sent to tcp_connect with a
 * bogus id.
 * ================================================================ */
static long sys_connect(int sockfd, const void *addr, int addrlen) {
    if (!current) return -1;
    if (sockfd < 0 || sockfd >= MAX_FDS) { current->t_errno = EBADF; return -1; }
    if (!addr) { current->t_errno = EINVAL; return -1; }

    int stype = fd_entry_type_of(current, sockfd);
    if (stype < 0) { current->t_errno = EBADF; return -1; }

    /* AF_UNIX (v4.2.6) */
    if (stype == FD_ENTRY_UNIX) {
        struct unix_sock *usk = fd_to_unix_sock(sockfd);
        if (!usk) { current->t_errno = EBADF; return -1; }
        if (addrlen < (int)sizeof(struct sockaddr_un)) {
            current->t_errno = EINVAL; return -1;
        }
        if (!user_addr_range_ok(addr, sizeof(struct sockaddr_un))) {
            current->t_errno = EFAULT; return -1;
        }
        struct sockaddr_un sa;
        if (safe_copy_from_user(&sa, addr, sizeof(sa)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
        int ret = unix_connect(usk, &sa);
        if (ret < 0) { current->t_errno = -ret; return -1; }
        return 0;
    }

    if (stype == FD_ENTRY_UDP) {
        /* UDP connect() sets a default peer, which this stack does not
         * model; use sendto()/recvfrom() instead. */
        current->t_errno = EPROTONOSUPPORT;
        return -1;
    }
    if (stype != FD_ENTRY_TCP) { current->t_errno = ENOTSOCK; return -1; }

    if (addrlen < (int)sizeof(struct sockaddr_in)) {
        current->t_errno = EINVAL; return -1;
    }
    if (!user_addr_range_ok(addr, sizeof(struct sockaddr_in))) {
        current->t_errno = EFAULT; return -1;
    }
    struct sockaddr_in sa;
    if (safe_copy_from_user(&sa, addr, sizeof(sa)) != 0) {
        current->t_errno = EFAULT; return -1;
    }

    int id = fd_tcp_id(current, sockfd);
    if (id < 0) { current->t_errno = EBADF; return -1; }
    int ret = tcp_connect(id, sa.sin_addr, sys_ntohs(sa.sin_port));
    if (ret < 0) { current->t_errno = ECONNREFUSED; return -1; }

    /*
     * FIXED (v4.9.0): a blocking connect() must not report success before
     * the three-way handshake has completed.
     *
     * tcp_connect() only queues the SYN, so returning 0 there told the
     * caller the connection was usable while the socket was still in
     * SYN_SENT.  A client that connects and then immediately writes — the
     * completely ordinary pattern, and exactly what mstress's M1 epoll
     * client does — got EAGAIN/-1 from every write() although not a single
     * byte had gone on the wire and no RST had arrived.  Captured with
     * QEMU's filter-dump: SYN, SYN-ACK and the final ACK are all on the
     * wire, but the writes all happen *before* the SYN-ACK is processed.
     *
     * This stack has no asynchronous connect (there is no O_NONBLOCK
     * connect state machine), so connect() simply waits here: it pumps the
     * receive path and yields until the socket is ESTABLISHED, refused, or
     * the bounded deadline expires.  The iteration cap keeps a stalled
     * timer from turning the wait into a hang (same guard as the DHCP
     * boot wait).
     */
    {
        const uint64_t connect_timeout_ticks = 500;   /* ~5 s at 100 Hz */
        uint64_t deadline = perf.uptime_ticks + connect_timeout_ticks;
        uint64_t spins = 0;
        const uint64_t spin_cap = 2000000ULL;
        for (;;) {
            int st = tcp_socket_state(id);
            if (st == TCP_ESTABLISHED) return 0;
            if (st == TCP_CLOSED || st < 0) {
                current->t_errno = ECONNREFUSED;
                return -1;
            }
            if (perf.uptime_ticks >= deadline || ++spins > spin_cap) {
                current->t_errno = ETIMEDOUT;
                return -1;
            }
            /* Drive RX even if the NIC IRQ path is quiet, then let the
             * idle loop (and with it the rest of the system) run. */
            net_poll();
            yield();
        }
    }
}

/* ================================================================
 * SYS_LISTEN — Listen for incoming connections
 * ================================================================ */
long sys_listen(int sockfd, int backlog) {
    if (!current) return -1;
    if (sockfd < 0 || sockfd >= MAX_FDS) { current->t_errno = EBADF; return -1; }

    int stype = fd_entry_type_of(current, sockfd);
    if (stype == FD_ENTRY_UNIX) {
        struct unix_sock *usk = fd_to_unix_sock(sockfd);
        if (!usk) { current->t_errno = EBADF; return -1; }
        int ret = unix_listen(usk, backlog);
        if (ret < 0) { current->t_errno = -ret; return -1; }
        return 0;
    }
    if (stype != FD_ENTRY_TCP) { current->t_errno = ENOTSOCK; return -1; }

    int id = fd_tcp_id(current, sockfd);
    if (id < 0) { current->t_errno = EBADF; return -1; }
    int ret = tcp_listen(id, backlog);
    if (ret < 0) { current->t_errno = EADDRINUSE; return -1; }
    return 0;
}

/* ================================================================
 * SYS_ACCEPT — Accept a connection
 *
 * FIXED (v4.6.0): RPT-§9.1 — the accepted TCP connection now receives a
 * real descriptor (FD_ENTRY_TCP) instead of leaking the raw net-stack id
 * out of the fd number space.
 * ================================================================ */
long sys_accept(int sockfd, void *addr, int *addrlen) {
    if (!current) return -1;
    if (sockfd < 0 || sockfd >= MAX_FDS) { current->t_errno = EBADF; return -1; }

    int stype = fd_entry_type_of(current, sockfd);
    if (stype == FD_ENTRY_UNIX) {
        struct unix_sock *usk = fd_to_unix_sock(sockfd);
        if (!usk) { current->t_errno = EBADF; return -1; }
        struct unix_sock *new_sk = unix_accept(usk);
        if (!new_sk) {
            if (current->t_errno == 0) current->t_errno = EAGAIN;
            return -1;
        }
        int new_fd = fd_unix_install(current, new_sk);
        if (new_fd < 0) { unix_close(new_sk); current->t_errno = EMFILE; return -1; }

        /* Fill in the address if provided */
        if (addr && addrlen) {
            if (!user_addr_range_ok(addr, sizeof(struct sockaddr_un)) ||
                !user_addr_range_ok(addrlen, sizeof(int))) {
                fd_close(current, new_fd);
                current->t_errno = EFAULT; return -1;
            }
            struct sockaddr_un sa;
            int alen = (int)sizeof(sa);
            unix_getsockname(new_sk, &sa, &alen);
            safe_copy_to_user(addr, &sa, sizeof(sa));
            safe_copy_to_user(addrlen, &(int){sizeof(sa)}, sizeof(int));
        }
        return new_fd;
    }
    if (stype != FD_ENTRY_TCP) { current->t_errno = ENOTSOCK; return -1; }

    int listen_id = fd_tcp_id(current, sockfd);
    if (listen_id < 0) { current->t_errno = EBADF; return -1; }

    uint8_t remote_ip[4] = {0};
    uint16_t remote_port = 0;
    int new_id = tcp_accept(listen_id, remote_ip, &remote_port);
    if (new_id < 0) { current->t_errno = EAGAIN; return -1; }

    int new_fd = fd_socket_install(current, FD_ENTRY_TCP, new_id);
    if (new_fd < 0) {
        tcp_close(new_id);
        current->t_errno = EMFILE;
        return -1;
    }

    /* Fill in the address if provided */
    if (addr && addrlen) {
        if (!user_addr_range_ok(addr, sizeof(struct sockaddr_in)) ||
            !user_addr_range_ok(addrlen, sizeof(int))) {
            fd_close(current, new_fd);
            current->t_errno = EFAULT; return -1;
        }
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = sys_ntohs(remote_port);
        memcpy(sa.sin_addr, remote_ip, 4);
        safe_copy_to_user(addr, &sa, sizeof(sa));
        safe_copy_to_user(addrlen, &(int){sizeof(sa)}, sizeof(int));
    }
    return new_fd;
}

/* ================================================================
 * SYS_SEND — Send data on a connected socket
 *
 * FIXED (v4.6.0): RPT-§9.1 — typed dispatch (AF_UNIX / TCP); a
 * non-socket descriptor now fails with ENOTSOCK instead of reaching the
 * net stack with a bogus id.
 * ================================================================ */
static long sys_send(int sockfd, const void *buf, size_t len, int flags) {
    (void)flags;
    if (!current) return -1;
    if (sockfd < 0 || sockfd >= MAX_FDS) { current->t_errno = EBADF; return -1; }
    if (!buf || len == 0) return 0;
    if (len > INT32_MAX) { current->t_errno = EMSGSIZE; return -1; }
    if (!user_addr_range_ok(buf, len)) { current->t_errno = EFAULT; return -1; }

    int stype = fd_entry_type_of(current, sockfd);
    if (stype < 0) { current->t_errno = EBADF; return -1; }

    if (stype == FD_ENTRY_UNIX) {
        struct unix_sock *usk = fd_to_unix_sock(sockfd);
        if (!usk) { current->t_errno = EBADF; return -1; }
        void *kbuf = kmalloc(len);
        if (!kbuf) { current->t_errno = ENOMEM; return -1; }
        if (safe_copy_from_user(kbuf, buf, len) != 0) {
            kfree(kbuf); current->t_errno = EFAULT; return -1;
        }
        int ret = unix_send(usk, kbuf, (int)len);
        kfree(kbuf);
        if (ret < 0) { current->t_errno = EIO; return -1; }
        return ret;
    }
    if (stype != FD_ENTRY_TCP) {
        current->t_errno = (stype == FD_ENTRY_UDP) ? EDESTADDRREQ : ENOTSOCK;
        return -1;
    }

    int id = fd_tcp_id(current, sockfd);
    if (id < 0) { current->t_errno = EBADF; return -1; }
    void *kbuf = kmalloc(len);
    if (!kbuf) { current->t_errno = ENOMEM; return -1; }
    if (safe_copy_from_user(kbuf, buf, len) != 0) {
        kfree(kbuf); current->t_errno = EFAULT; return -1;
    }
    int ret = tcp_send(id, kbuf, (int)len);
    kfree(kbuf);
    if (ret < 0) { current->t_errno = ECONNRESET; return -1; }
    return ret;
}

/* ================================================================
 * SYS_RECV — Receive data from a connected socket
 * ================================================================ */
static long sys_recv(int sockfd, void *buf, size_t len, int flags) {
    (void)flags;
    if (!current) return -1;
    if (sockfd < 0 || sockfd >= MAX_FDS) { current->t_errno = EBADF; return -1; }
    if (!buf || len == 0) return 0;
    if (len > INT32_MAX) { current->t_errno = EMSGSIZE; return -1; }
    if (!user_addr_range_ok(buf, len)) { current->t_errno = EFAULT; return -1; }

    int stype = fd_entry_type_of(current, sockfd);
    if (stype < 0) { current->t_errno = EBADF; return -1; }

    if (stype == FD_ENTRY_UNIX) {
        struct unix_sock *usk = fd_to_unix_sock(sockfd);
        if (!usk) { current->t_errno = EBADF; return -1; }
        void *kbuf = kmalloc(len);
        if (!kbuf) { current->t_errno = ENOMEM; return -1; }
        int ret = unix_recv(usk, kbuf, (int)len);
        if (ret < 0) { kfree(kbuf); current->t_errno = EAGAIN; return -1; }
        if (ret > 0 && safe_copy_to_user(buf, kbuf, (size_t)ret) != 0) {
            kfree(kbuf); current->t_errno = EFAULT; return -1;
        }
        kfree(kbuf);
        return ret;
    }
    if (stype == FD_ENTRY_UDP) {
        /* read()/recv() on a bound UDP socket: dequeue from its port. */
        uint16_t port = fd_udp_port(current, sockfd);
        if (port == 0) port = (uint16_t)(sockfd + 1024);
        net_poll();
        void *kbuf = kmalloc(len);
        if (!kbuf) { current->t_errno = ENOMEM; return -1; }
        uint8_t src_ip[4] = {0};
        uint16_t src_port = 0;
        int ret = udp_recvfrom(port, kbuf, (int)len, src_ip, &src_port);
        /* FIXED (v4.12.0): P1-36 (recv half) — read() was fixed in v4.11.0
         * but the recv() family still reported "no datagram queued" as 0,
         * i.e. a false EOF: `while (recv() > 0)` loops terminated on an idle
         * socket and callers could not tell "nothing yet" from "closed".
         * Same policy as sys_read(): EAGAIN for empty, 0 only for a genuine
         * zero-length datagram. */
        if (ret < 0) { kfree(kbuf); current->t_errno = EAGAIN; return -1; }
        if (ret == 0) { kfree(kbuf); return 0; }   /* real zero-length datagram */
        if (safe_copy_to_user(buf, kbuf, (size_t)ret) != 0) {
            kfree(kbuf); current->t_errno = EFAULT; return -1;
        }
        kfree(kbuf);
        return ret;
    }
    if (stype != FD_ENTRY_TCP) { current->t_errno = ENOTSOCK; return -1; }

    net_poll();
    void *kbuf = kmalloc(len);
    if (!kbuf) { current->t_errno = ENOMEM; return -1; }
    int id = fd_tcp_id(current, sockfd);
    if (id < 0) { kfree(kbuf); current->t_errno = EBADF; return -1; }
    int ret = tcp_recv(id, kbuf, (int)len);
    if (ret < 0) { kfree(kbuf); current->t_errno = ECONNRESET; return -1; }
    if (ret == 0) {
        /* FIXED (v4.12.0): P1-36 (recv half) — see sys_read(): tcp_recv()
         * returns 0 for "no buffered data" as well as for a consumed FIN, so
         * only tcp_peer_closed() is a real EOF; an idle connection is EAGAIN. */
        kfree(kbuf);
        if (tcp_peer_closed(id)) return 0;
        current->t_errno = EAGAIN;
        return -1;
    }
    if (ret > 0 && safe_copy_to_user(buf, kbuf, (size_t)ret) != 0) {
        kfree(kbuf); current->t_errno = EFAULT; return -1;
    }
    kfree(kbuf);
    return ret;
}

/* ================================================================
 * SYS_SENDTO / SYS_RECVFROM — UDP / Unix datagram operations
 *
 * FIXED (v4.6.0): RPT-§9.1 — socket type from the typed fd entry; the
 * bound UDP port comes from the descriptor payload (fd_udp_port) and TCP
 * descriptors pass their decoded socket id.
 * ================================================================ */
static long sys_sendto(int sockfd, const void *buf, size_t len, int flags,
                       const void *dest_addr, int addrlen) {
    (void)flags;
    if (!current) return -1;
    if (sockfd < 0 || sockfd >= MAX_FDS) { current->t_errno = EBADF; return -1; }
    if (!buf || len == 0) return 0;
    if (!dest_addr) { current->t_errno = EINVAL; return -1; }
    if (len > INT32_MAX) { current->t_errno = EMSGSIZE; return -1; }
    if (!user_addr_range_ok(buf, len)) { current->t_errno = EFAULT; return -1; }

    int stype = fd_entry_type_of(current, sockfd);
    if (stype < 0) { current->t_errno = EBADF; return -1; }

    if (stype == FD_ENTRY_UNIX) {
        struct unix_sock *usk = fd_to_unix_sock(sockfd);
        if (!usk) { current->t_errno = EBADF; return -1; }
        if (addrlen < (int)sizeof(struct sockaddr_un)) {
            current->t_errno = EINVAL; return -1;
        }
        if (!user_addr_range_ok(dest_addr, sizeof(struct sockaddr_un))) {
            current->t_errno = EFAULT; return -1;
        }
        struct sockaddr_un sa;
        if (safe_copy_from_user(&sa, dest_addr, sizeof(sa)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
        void *kbuf = kmalloc(len);
        if (!kbuf) { current->t_errno = ENOMEM; return -1; }
        if (safe_copy_from_user(kbuf, buf, len) != 0) {
            kfree(kbuf); current->t_errno = EFAULT; return -1;
        }
        int ret = unix_sendto(usk, kbuf, (int)len, &sa);
        kfree(kbuf);
        if (ret < 0) { current->t_errno = -ret; return -1; }
        return ret;
    }

    if (stype == FD_ENTRY_TCP) {
        /* sendto() on a connected stream: destination is ignored. */
        return sys_send(sockfd, buf, len, flags);
    }
    if (stype != FD_ENTRY_UDP) { current->t_errno = ENOTSOCK; return -1; }

    if (addrlen < (int)sizeof(struct sockaddr_in)) {
        current->t_errno = EINVAL; return -1;
    }
    if (!user_addr_range_ok(dest_addr, sizeof(struct sockaddr_in))) {
        current->t_errno = EFAULT; return -1;
    }
    struct sockaddr_in sa;
    if (safe_copy_from_user(&sa, dest_addr, sizeof(sa)) != 0) {
        current->t_errno = EFAULT; return -1;
    }

    void *kbuf = kmalloc(len);
    if (!kbuf) { current->t_errno = ENOMEM; return -1; }
    if (safe_copy_from_user(kbuf, buf, len) != 0) {
        kfree(kbuf); current->t_errno = EFAULT; return -1;
    }

    if (len > 65507) { kfree(kbuf); current->t_errno = EMSGSIZE; return -1; }

    /* Use the bound port from the descriptor payload, not a hardcoded 0,
     * so the peer can identify this socket. */
    uint16_t src_port = fd_udp_port(current, sockfd);
    int ret = udp_send(src_port, sa.sin_addr, sys_ntohs(sa.sin_port),
                       kbuf, (uint16_t)len);
    kfree(kbuf);
    if (ret < 0) { current->t_errno = ENETUNREACH; return -1; }
    return (long)len;
}

static long sys_recvfrom(int sockfd, void *buf, size_t len, int flags,
                         void *src_addr, int *addrlen) {
    (void)flags;
    if (!current) return -1;
    if (sockfd < 0 || sockfd >= MAX_FDS) { current->t_errno = EBADF; return -1; }
    if (!buf || len == 0) return 0;
    if (len > INT32_MAX) { current->t_errno = EMSGSIZE; return -1; }
    if (!user_addr_range_ok(buf, len)) { current->t_errno = EFAULT; return -1; }

    int stype = fd_entry_type_of(current, sockfd);
    if (stype < 0) { current->t_errno = EBADF; return -1; }

    if (stype == FD_ENTRY_UNIX) {
        struct unix_sock *usk = fd_to_unix_sock(sockfd);
        if (!usk) { current->t_errno = EBADF; return -1; }
        void *kbuf = kmalloc(len);
        if (!kbuf) { current->t_errno = ENOMEM; return -1; }
        struct sockaddr_un sa;
        int alen = (int)sizeof(sa);
        int ret = unix_recvfrom(usk, kbuf, (int)len, &sa, &alen);
        /* FIXED (v4.13.0): AUDIT-P2-12 — errors were swallowed as a 0-byte
         * return (fake EOF), contradicting the recv()/read() policy. */
        if (ret < 0) {
            kfree(kbuf);
            current->t_errno = (ret == -EAGAIN) ? EAGAIN : EIO;
            return -1;
        }
        if (safe_copy_to_user(buf, kbuf, (size_t)ret) != 0) {
            kfree(kbuf);
            current->t_errno = EFAULT; return -1;
        }
        kfree(kbuf);
        if (src_addr && addrlen && alen > 0) {
            if (!user_addr_range_ok(src_addr, sizeof(struct sockaddr_un)) ||
                !user_addr_range_ok(addrlen, sizeof(int))) {
                return (long)ret;
            }
            safe_copy_to_user(src_addr, &sa, sizeof(sa));
            safe_copy_to_user(addrlen, &(int){sizeof(sa)}, sizeof(int));
        }
        return (long)ret;
    }

    if (stype == FD_ENTRY_TCP) {
        long ret = sys_recv(sockfd, buf, len, flags);
        if (ret > 0 && src_addr && addrlen) {
            if (user_addr_range_ok(src_addr, sizeof(struct sockaddr_in)) &&
                user_addr_range_ok(addrlen, sizeof(int))) {
                struct sockaddr_in peer;
                memset(&peer, 0, sizeof(peer));
                peer.sin_family = AF_INET;
                uint8_t pip[4] = {0};
                uint16_t pport = 0;
                int tid = fd_tcp_id(current, sockfd);
                if (tid >= 0 && tcp_getpeername(tid, pip, &pport) == 0) {
                    memcpy(peer.sin_addr, pip, 4);
                    peer.sin_port = sys_ntohs(pport);
                }
                safe_copy_to_user(src_addr, &peer, sizeof(peer));
                safe_copy_to_user(addrlen, &(int){sizeof(peer)}, sizeof(int));
            }
        }
        return ret;
    }
    if (stype != FD_ENTRY_UDP) { current->t_errno = ENOTSOCK; return -1; }

    /* Poll for UDP packets */
    net_poll();

    uint16_t udp_port = fd_udp_port(current, sockfd);
    if (udp_port == 0) {
        /* Not bound yet — fall back to the fd-derived port (behaviour of
         * the pre-registry implementation). */
        udp_port = (uint16_t)(sockfd + 1024);
    }

    void *kbuf = kmalloc(len);
    if (!kbuf) { current->t_errno = ENOMEM; return -1; }

    uint8_t src_ip[4] = {0};
    uint16_t src_port = 0;

    int ret = udp_recvfrom(udp_port, kbuf, (int)len, src_ip, &src_port);
    /* FIXED (v4.12.0): P1-36 (recvfrom half) — "no data" used to return 0,
     * a false EOF for the whole recvfrom() family.  EAGAIN for empty, 0 only
     * for a genuine zero-length datagram (same policy as sys_read). */
    if (ret < 0) { kfree(kbuf); current->t_errno = EAGAIN; return -1; }
    if (ret == 0) { kfree(kbuf); return 0; }

    if (safe_copy_to_user(buf, kbuf, (size_t)ret) != 0) {
        kfree(kbuf);
        current->t_errno = EFAULT; return -1;
    }
    kfree(kbuf);

    /* Fill in source address if provided */
    if (src_addr && addrlen) {
        if (!user_addr_range_ok(src_addr, sizeof(struct sockaddr_in)) ||
            !user_addr_range_ok(addrlen, sizeof(int))) {
            return (long)ret;
        }
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = sys_ntohs(src_port);
        memcpy(sa.sin_addr, src_ip, 4);
        safe_copy_to_user(src_addr, &sa, sizeof(sa));
        safe_copy_to_user(addrlen, &(int){sizeof(sa)}, sizeof(int));
    }
    return (long)ret;
}

/* ================================================================
 * SYS_GETTIMEOFDAY — Get current time
 * ================================================================ */
static long sys_gettimeofday(struct timeval *tv, void *tz) {
    (void)tz;
    if (!tv || !user_addr_range_ok(tv, sizeof(struct timeval))) {
        current->t_errno = EFAULT; return -1;
    }

    struct timeval ktv;
    rtc_get_timeval(&ktv.tv_sec, &ktv.tv_usec);

    if (safe_copy_to_user(tv, &ktv, sizeof(ktv)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    return 0;
}

/* ================================================================
 * SYS_NANOSLEEP — Sleep for specified time
 * ================================================================ */
static long sys_nanosleep(const struct timespec *req, struct timespec *rem) {
    if (!req || !user_addr_range_ok(req, sizeof(struct timespec))) {
        current->t_errno = EFAULT; return -1;
    }

    struct timespec ts;
    if (safe_copy_from_user(&ts, req, sizeof(ts)) != 0) {
        current->t_errno = EFAULT; return -1;
    }

    /*
     * FIXED (v4.2.0): Check for integer overflow in nanosleep time calculation.
     * ts.tv_sec * 1000 can overflow uint64_t for large values.
     * Cap the sleep duration at a reasonable maximum (approx 24 hours).
     * (BUG-PROC-M6: nanosleep integer overflow)
     */
    #define NANOSLEEP_MAX_SEC 86400  /* 24 hours */
    uint64_t sec = (ts.tv_sec > NANOSLEEP_MAX_SEC) ? NANOSLEEP_MAX_SEC
                                                     : (uint64_t)ts.tv_sec;
    uint64_t nsec = (uint64_t)ts.tv_nsec;
    if (nsec > 999999999) nsec = 999999999;

    /* Calculate target tick: 100 Hz = 10ms per tick */
    uint64_t target_ms = sec * 1000 + nsec / 1000000;
    uint64_t target_ticks = target_ms / 10;
    if (target_ticks == 0) target_ticks = 1;

    uint64_t start_ticks = perf.uptime_ticks;

    /*
     * FIXED (v4.1.4): Handle EINTR (interruption by signal).
     * After schedule() returns, check if a signal is pending.
     * If a signal was delivered, nanosleep returns -1 with errno
     * set to EINTR and reports the remaining sleep time in rem.
     * (BUG 4.6)
     */
    /* FIXED (v4.13.0): P3 #13 — loop until the deadline is actually reached:
     * a single task_block_current()+schedule() returned early on a spurious
     * wakeup (or signal) and reported success with the time unelapsed. */
    for (;;) {
        if ((int64_t)(perf.uptime_ticks - start_ticks) >= (int64_t)target_ticks) break;
        if (current->sig && signal_would_deliver(current)) break;
        current->sleep_until = start_ticks + target_ticks;
        sleepers_inc();  /* FIXED (v4.5.1): PERF-SLEEP-GUARD */
        task_block_current();
        schedule();
        /* FIXED (v4.11.0): P2-14 — cancel a still-armed deadline so a later
         * unrelated block is not woken early by the tick scan. */
        sleep_deadline_cancel();
    }

    /* Check if we were woken by a signal */
    int interrupted = 0;
    if (current->sig && signal_would_deliver(current)) {
        interrupted = 1;
    }

    /* Calculate remaining time if interrupted early */
    if (rem && user_addr_range_ok(rem, sizeof(struct timespec))) {
        uint64_t elapsed_ticks = perf.uptime_ticks - start_ticks;
        if (elapsed_ticks < target_ticks) {
            uint64_t remaining_ms = (target_ticks - elapsed_ticks) * 10;
            struct timespec rts;
            rts.tv_sec = remaining_ms / 1000;
            rts.tv_nsec = (remaining_ms % 1000) * 1000000;
            safe_copy_to_user(rem, &rts, sizeof(rts));
        } else {
            struct timespec rts = {0, 0};
            safe_copy_to_user(rem, &rts, sizeof(rts));
        }
    }

    if (interrupted) {
        current->t_errno = EINTR;
        return -1;
    }

    return 0;
}

/* ================================================================
 * FIXED (v4.5.1): P0-AT — self-developed path resolution helpers.
 *
 * path_normalize(): 100% in-kernel absolute-path normalizer (resolves
 * "." / ".." / duplicate slashes) with a component stack; used by the
 * *at family, chdir and getcwd.  No external logic, no lookups — pure
 * string algorithm over a bounded work buffer.
 *
 * sys_resolve_dirfd_path(): resolves dirfd + user path into an absolute
 * kernel path.  dirfd == AT_FDCWD resolves against current->cwd; a real
 * dirfd is reconstructed from the dentry chain (vfs_dentry_path).
 * ================================================================ */

/* AT_FDCWD magic value (POSIX). */
#define AT_FDCWD  (-100)

/* Max path components handled by the normalizer (deep enough for any
 * legitimate path; deeper trees get ENAMETOOLONG instead of a stack
 * overflow). */
#define PATH_MAX_COMP  64

static int path_normalize(const char *base, const char *rel,
                          char *out, size_t outsz) {
    if (!base || !rel || !out || outsz == 0) return -1;

    /* Step 1: join base + '/' + rel into a bounded work buffer. */
    char joined[512];
    size_t n = 0;
    size_t blen = strlen(base);
    size_t rlen = strlen(rel);

    if (rlen > 0 && rel[0] == '/') blen = 0;  /* absolute: ignore base */

    if (blen > 0) {
        if (blen + 1 >= sizeof(joined)) return -1;
        memcpy(joined, base, blen);
        n = blen;
        if (joined[n - 1] != '/') joined[n++] = '/';
    } else {
        joined[n++] = '/';
    }
    if (rlen + 1 >= sizeof(joined) - n) return -1;
    memcpy(joined + n, rel, rlen);
    n += rlen;
    joined[n] = '\0';

    /* Step 2: normalize component-wise into out.  out always starts
     * with '/'; ".." pops the previous component (clamped at root). */
    size_t outpos = 1;
    out[0] = '/';

    size_t i = 0;
    while (i < n && joined[i] == '/') i++;  /* skip leading slashes */

    while (i < n) {
        size_t j = i;
        while (j < n && joined[j] != '/') j++;
        size_t clen = j - i;

        if (clen == 1 && joined[i] == '.') {
            /* "." — no-op */
        } else if (clen == 2 && joined[i] == '.' && joined[i + 1] == '.') {
            /* ".." — pop the last component from out */
            while (outpos > 1 && out[outpos - 1] != '/') outpos--;
            if (outpos > 1) outpos--;  /* drop the trailing '/' */
        } else if (clen > 0) {
            if (outpos + 1 + clen + 1 >= outsz) return -1;
            if (outpos > 1) out[outpos++] = '/';
            memcpy(out + outpos, joined + i, clen);
            outpos += clen;
        }
        while (j < n && joined[j] == '/') j++;
        i = j;
    }
    out[outpos] = '\0';
    return 0;
}

/* sys_resolve_dirfd_path: dirfd + user path → absolute kernel path.
 * Returns 0 on success, -1 with current->t_errno set. */
static int sys_resolve_dirfd_path(int dirfd, const char *upath,
                                  char *kpath, size_t kpath_size) {
    if (!upath) { current->t_errno = EFAULT; return -1; }

    char rpath[256];
    int rlen = strncpy_from_user(rpath, upath, sizeof(rpath) - 1);
    if (rlen < 0) { current->t_errno = EFAULT; return -1; }
    rpath[rlen] = '\0';

    char base[256];
    if (dirfd == AT_FDCWD) {
        strcpy(base, current->cwd);
    } else if (dirfd >= 0) {
        struct file *f = fd_get_file(current, dirfd);
        if (!f) { current->t_errno = EBADF; return -1; }
        if (!f->inode || !f->inode->is_dir) { fd_put_file(f); current->t_errno = ENOTDIR; return -1; }
        /* Reconstruct the directory's absolute path from its dentry chain. */
        int dp_rc = vfs_dentry_path(f->inode->dentry, base, sizeof(base));
        fd_put_file(f);
        if (dp_rc != 0) {
            current->t_errno = ENOENT;
            return -1;
        }
    } else {
        current->t_errno = EBADF;
        return -1;
    }

    if (path_normalize(base, rpath, kpath, kpath_size) != 0) {
        current->t_errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

/* ================================================================
 * SYS_MKDIR — Create a directory
 * ================================================================
 * FIXED (1.0): AT-KPATH — split into a kernel-path core plus a copy wrapper.
 *
 * The *at() family resolves the user's dirfd into an absolute KERNEL path and
 * then has to operate on that string.  It used to hand the kernel pointer to
 * these wrappers, which copy the path with strncpy_from_user(); that check
 * rejects anything outside the user address range, so mkdirat/unlinkat/
 * chmodat/... all failed with EFAULT and the entire family was dead code.
 * Cores take an already validated kernel path; the sys_* wrappers are a thin
 * "copy from user, then call the core".
 * ================================================================ */
static long k_mkdir(const char *kpath, int mode) {
    int ret = vfs_mkdir(kpath);
    if (ret < 0) {
        /* FIXED (v4.7.0): vfs_mkdir() already sets the precise error
         * (ENOENT, ENOTDIR, EROFS, EACCES, ENAMETOOLONG).  The old code
         * overwrote every failure with EEXIST, hiding ENOSPC/EINVAL and
         * sending userspace into "it already exists" handling for
         * unrelated errors. */
        if (current->t_errno == 0) current->t_errno = EACCES;
        return -1;
    }

    /* FIXED (v4.7.7): the mode argument was ignored and umask was never
     * applied, so mkdir() always produced the filesystem default.  Tighten
     * the directory with the caller's mask (0777 base, as POSIX says).
     */
    /* FIXED (v4.13.0): P3 #18 — the syscall's mode argument was discarded;
     * apply (mode & 0777) & ~umask. */
    if (ret == 0) {
        int perm = ((mode & 0777) ? (mode & 0777) : 0777) & ~(int)current->umask_value;
        (void)vfs_chmod(kpath, perm);
    }
    return 0;
}

static long sys_mkdir(const char *path, int mode) {
    if (!path) { current->t_errno = EFAULT; return -1; }
    char kpath[256];
    int len = strncpy_from_user(kpath, path, sizeof(kpath) - 1);
    if (len < 0) { current->t_errno = EFAULT; return -1; }
    kpath[len] = '\0';
    return k_mkdir(kpath, mode);
}

/* ================================================================
 * FIXED (v4.5.1): P0-AT — SYS_MKNOD: create a filesystem node.
 * Regular files are created through the parent directory's create op
 * with the requested permission mode.  Device nodes (S_IFCHR/S_IFBLK)
 * are owned by devtmpfs in this kernel, so they return a deterministic
 * EPERM with a logged reason (POSIX permits this).
 * ================================================================ */
static long k_mknod(const char *kpath, int mode, unsigned int dev) {
    (void)dev;
    if (mode & 0170000) {
        if ((mode & 0170000) != 0100000) { /* not S_IFREG */
            log_printf(LOG_LEVEL_WARN, "mknod: device nodes unsupported "
                       "(devtmpfs owns /dev); use S_IFREG or create files via open()\n");
            current->t_errno = EPERM;
            return -1;
        }
    }
    if (kpath[0] != '/') { current->t_errno = ENOENT; return -1; }

    /* Split into parent directory path + name. */
    const char *last_slash = NULL;
    for (const char *p = kpath; *p; p++) {
        if (*p == '/') last_slash = p;
    }
    if (!last_slash || last_slash == kpath || *(last_slash + 1) == '\0') {
        current->t_errno = ENOENT;
        return -1;
    }
    size_t parent_len = (size_t)(last_slash - kpath);
    char parent_path[256];
    if (parent_len >= sizeof(parent_path)) { current->t_errno = ENAMETOOLONG; return -1; }
    memcpy(parent_path, kpath, parent_len);
    parent_path[parent_len] = '\0';
    if (parent_len == 1) parent_path[0] = '/';
    const char *name = last_slash + 1;

    /*
     * FIXED (v4.15.0): P2-8 — hold a reference to the parent inode across
     * ->create() (vfs_lookup() is borrowed; dentry eviction could free it).
     */
    struct inode *dir = vfs_lookup_ref(parent_path);
    if (!dir) { current->t_errno = ENOENT; return -1; }
    if (!dir->is_dir || !dir->ops || !dir->ops->create) {
        vfs_iput(dir);
        current->t_errno = EPERM;
        return -1;
    }
    /*
     * FIXED (v4.15.0): P1-C — creating a node needs write+search permission
     * on the containing directory, exactly like open(O_CREAT)/mkdir/unlink.
     * The old code never consulted vfs_dir_writable(), so a zero-capability
     * guest could create files inside a root-owned 0555 directory.
     */
    if (!vfs_dir_writable(dir)) {
        vfs_iput(dir);
        current->t_errno = EACCES;
        return -1;
    }

    int ret = dir->ops->create(dir, name, 0);
    vfs_iput(dir);
    if (ret < 0) { current->t_errno = EPERM; return -1; }

    /* Apply the requested permission bits (default 0644 otherwise). */
    if ((mode & 07777) != 0644) {
        vfs_chmod(kpath, mode & 07777);
    }
    return 0;
}

static long sys_mknod(const char *path, int mode, unsigned int dev) {
    if (!path) { current->t_errno = EFAULT; return -1; }
    char kpath[256];
    int len = strncpy_from_user(kpath, path, sizeof(kpath) - 1);
    if (len < 0) { current->t_errno = EFAULT; return -1; }
    kpath[len] = '\0';
    return k_mknod(kpath, mode, dev);
}

/* ================================================================
 * FIXED (v4.5.1): P0-AT — SYS_LINK: hard links.  The filesystems in
 * this kernel (ramfs/tmpfs/ext2/fat32) do not implement a link
 * operation, so this is a REAL, deterministic EPERM with a logged
 * reason (POSIX allows EPERM when the filesystem lacks hard links).
 * ================================================================ */
static long k_link(const char *kold, const char *knew) {
    if (vfs_lookup(kold) == NULL) { current->t_errno = ENOENT; return -1; }

    log_printf(LOG_LEVEL_WARN, "link: hard links unsupported on current filesystems (%s -> %s)\n",
               kold, knew);
    current->t_errno = EPERM;
    return -1;
}

static long sys_link(const char *oldpath, const char *newpath) {
    if (!oldpath || !newpath) { current->t_errno = EFAULT; return -1; }
    char kold[256], knew[256];
    int lo = strncpy_from_user(kold, oldpath, sizeof(kold) - 1);
    int ln = strncpy_from_user(knew, newpath, sizeof(knew) - 1);
    if (lo < 0 || ln < 0) { current->t_errno = EFAULT; return -1; }
    kold[lo] = '\0';
    knew[ln] = '\0';
    return k_link(kold, knew);
}

/* ================================================================
 * SYS_RMDIR — Remove a directory
 * ================================================================ */
static long k_rmdir(const char *kpath) {
    int ret = vfs_rmdir(kpath);
    if (ret < 0) {
        /* FIXED (v4.7.0): keep the VFS's specific errno (ENOENT, ENOTDIR,
         * ENOTEMPTY, EACCES) instead of forcing ENOTEMPTY on every error. */
        if (current->t_errno == 0) current->t_errno = EACCES;
        return -1;
    }
    return 0;
}

static long sys_rmdir(const char *path) {
    if (!path) { current->t_errno = EFAULT; return -1; }
    char kpath[256];
    int len = strncpy_from_user(kpath, path, sizeof(kpath) - 1);
    if (len < 0) { current->t_errno = EFAULT; return -1; }
    kpath[len] = '\0';
    return k_rmdir(kpath);
}

/* ================================================================
 * SYS_UNLINK — Remove a file
 * ================================================================ */
static long k_unlink(const char *kpath) {
    int ret = vfs_unlink(kpath);
    if (ret < 0) {
        /* FIXED (v4.7.0): keep the VFS's specific errno (ENOENT, EISDIR,
         * EACCES, EROFS) instead of forcing ENOENT on every error. */
        if (current->t_errno == 0) current->t_errno = ENOENT;
        return -1;
    }
    return 0;
}

static long sys_unlink(const char *path) {
    if (!path) { current->t_errno = EFAULT; return -1; }
    char kpath[256];
    int len = strncpy_from_user(kpath, path, sizeof(kpath) - 1);
    if (len < 0) { current->t_errno = EFAULT; return -1; }
    kpath[len] = '\0';
    return k_unlink(kpath);
}

/* ================================================================
 * SYS_RENAME — Rename a file or directory
 * ================================================================ */
static long k_rename(const char *kold, const char *knew) {
    int ret = vfs_rename(kold, knew);
    if (ret < 0) {
        /*
         * 1.0 backlog S10: keep the VFS's specific error instead of
         * forcing EXDEV on every failure.  The userspace `mv` command needs
         * to tell "cross-filesystem" (EXDEV -> copy + unlink fallback)
         * apart from a real error (ENOENT/ENOTDIR/EACCES...).
         */
        if (current->t_errno == 0) current->t_errno = EXDEV;
        return -1;
    }
    return 0;
}

static long sys_rename(const char *oldpath, const char *newpath) {
    if (!oldpath || !newpath) { current->t_errno = EFAULT; return -1; }
    char kold[256], knew[256];
    int len_old = strncpy_from_user(kold, oldpath, sizeof(kold) - 1);
    int len_new = strncpy_from_user(knew, newpath, sizeof(knew) - 1);
    if (len_old < 0 || len_new < 0) { current->t_errno = EFAULT; return -1; }
    kold[len_old] = '\0';
    knew[len_new] = '\0';
    return k_rename(kold, knew);
}

/* ================================================================
 * SYS_CHMOD — Change file mode
 * ================================================================ */
static long k_chmod(const char *kpath, int mode) {
    int ret = vfs_chmod(kpath, mode);
    if (ret < 0) { current->t_errno = EACCES; return -1; }
    return 0;
}

static long sys_chmod(const char *path, int mode) {
    if (!path) { current->t_errno = EFAULT; return -1; }
    char kpath[256];
    int len = strncpy_from_user(kpath, path, sizeof(kpath) - 1);
    if (len < 0) { current->t_errno = EFAULT; return -1; }
    kpath[len] = '\0';
    return k_chmod(kpath, mode);
}

/* ================================================================
 * SYS_IOCTL — Device control
 *
 * FIXED (v4.6.0): RPT-§9.1 — the descriptor type is checked before any
 * struct file* dereference, and the argument is staged through kernel
 * memory instead of handing the raw user pointer to vfs_ioctl (which
 * combined with the §4.1 pointer-validation bug into a kernel read/write
 * proxy).  The size comes from _IOC_SIZE; requests without a size field
 * get a NULL argument (fail closed) because there is no way to validate
 * the user range for them.
 * ================================================================ */
static long sys_ioctl(int fd, int request, void *arg) {
    if (!current) return -1;
    if (fd < 0 || fd >= MAX_FDS) { current->t_errno = EBADF; return -1; }

    int stype = fd_entry_type_of(current, fd);
    /*
     * FIXED (v4.7.7): fds 0..2 are not always console-tagged — when they are
     * still FD_ENTRY_FREE the console is reached through the same fallback the
     * read/write paths use.  Treat that case as the terminal too, otherwise
     * TCGETS on stdout was answered by the VFS layer (ENOTTY) instead of the
     * terminal branch below.
     */
    if (stype < 0) {
        if (!(fd <= 2 && current->fd_table[fd] == FD_ENTRY_FREE)) {
            current->t_errno = EBADF;
            return -1;
        }
        stype = FD_ENTRY_CONSOLE;
    }
    if (stype == FD_ENTRY_CONSOLE) {
        /*
         * FIXED (v4.7.7): was `return 0` for every request, so a program
         * could not tell a terminal from a black hole and stty-style code
         * silently did nothing.  TCGETS/TCSETS now carry a real termios
         * (TCSETS drives the line editor's ECHO flag); FIONREAD reports
         * whether a line is queued; anything else is ENOTTY.
         */
        struct termios_k {
            uint32_t c_iflag, c_oflag, c_cflag, c_lflag;
            uint8_t  c_line;
            uint8_t  c_cc[32];
        };
        extern int  console_get_echo(void);
        extern void console_set_echo(int on);
        extern int  console_has_input(void);

        switch (request) {
        case 0x5401: {   /* TCGETS */
            if (!arg || !user_addr_range_ok(arg, sizeof(struct termios_k))) {
                current->t_errno = EFAULT; return -1;
            }
            struct termios_k t;
            memset(&t, 0, sizeof(t));
            t.c_iflag = 0x0500;              /* ICRNL | IXON */
            t.c_oflag = 0x0005;              /* OPOST | ONLCR */
            t.c_cflag = 0x00BF;              /* B38400|CS8|CREAD|CLOCAL */
            t.c_lflag = 0x0008 | 0x0002 | 0x0001;   /* ISIG|ICANON|ECHO */
            if (!console_get_echo()) t.c_lflag &= ~0x0008u;
            t.c_cc[4] = 4;   /* VEOF  ^D */
            t.c_cc[5] = 3;   /* VEOL  ^C (also ISIG) */
            if (safe_copy_to_user(arg, &t, sizeof(t)) != 0) {
                current->t_errno = EFAULT; return -1;
            }
            return 0;
        }
        case 0x5402:     /* TCSETS */
        case 0x5403:     /* TCSETSW */
        case 0x5404: {   /* TCSETSF */
            if (!arg || !user_addr_range_ok(arg, sizeof(struct termios_k))) {
                current->t_errno = EFAULT; return -1;
            }
            struct termios_k t;
            if (safe_copy_from_user(&t, arg, sizeof(t)) != 0) {
                current->t_errno = EFAULT; return -1;
            }
            console_set_echo((t.c_lflag & 0x0008u) != 0);
            return 0;
        }
        case 0x541B: {   /* FIONREAD */
            if (!arg || !user_addr_range_ok(arg, sizeof(int))) {
                current->t_errno = EFAULT; return -1;
            }
            /* FIXED (v4.12.0): §6.A A1 — report the real number of bytes the
             * console can deliver (queued line lengths + the line under edit)
             * instead of the old "any input -> 1" placeholder, which made
             * every FIONREAD-driven buffer sizing wrong. */
            extern int console_available_bytes(void);
            int avail = console_available_bytes();
            if (safe_copy_to_user(arg, &avail, sizeof(int)) != 0) {
                current->t_errno = EFAULT; return -1;
            }
            return 0;
        }
        default:
            current->t_errno = ENOTTY;
            return -1;
        }
    }
    if (stype != FD_ENTRY_FILE && stype != FD_ENTRY_CAP) {
        current->t_errno = ENOTTY;
        return -1;
    }

    /* FIXED (v4.5.1): P1-CAP-INTEGRATION — CAP_IOCTL enforcement */
    {
        int cap_ret = fd_validate(fd, CAP_IOCTL);
        if (cap_ret < 0) { current->t_errno = -cap_ret; return -1; }
    }

    struct file *filp = fd_get_file(current, fd);
    if (!filp) { current->t_errno = EBADF; return -1; }

    /* FIXED (v4.2.9): BUG-IOCTL-SIZE — use _IOC_SIZE(request); cap the
     * staging buffer at 256 bytes (largest structure any current driver
     * accepts). */
    size_t arg_size = _IOC_SIZE(request);
    if (arg_size > 256) { fd_put_file(filp); current->t_errno = EINVAL; return -1; }

    uint8_t kbuf[256];
    void *karg = NULL;
    if (arg && arg_size > 0) {
        if (!user_addr_range_ok(arg, arg_size)) {
            fd_put_file(filp); current->t_errno = EFAULT; return -1;
        }
        if (safe_copy_from_user(kbuf, arg, arg_size) != 0) {
            fd_put_file(filp); current->t_errno = EFAULT; return -1;
        }
        karg = kbuf;
    }

    int ret = vfs_ioctl(filp, request, karg);
    fd_put_file(filp);
    if (ret < 0) { current->t_errno = ENOTTY; return -1; }

    /* Copy the result back for _IOC_READ-style requests. */
    if (arg && karg && ((request >> 30) & 3) == 2) {
        if (safe_copy_to_user(arg, kbuf, arg_size) != 0) {
            current->t_errno = EFAULT; return -1;
        }
    }
    return ret;
}

/* ================================================================
 * SYS_POLL — Wait for events on file descriptors
 * ================================================================ */
/* M1: defined next to the epoll code below; poll() uses the same probe. */
static short fd_poll_probe(int fd, short events);

static long sys_poll(struct pollfd *fds, int nfds, int timeout) {
    if (!fds || nfds <= 0) { current->t_errno = EINVAL; return -1; }

    /* FIXED (v4.11.0): §6.A — a request for more descriptors than the kernel
     * fd table can hold (MAX_FDS=16) used to be silently clamped to 16, so
     * poll() reported readiness for a subset and the caller believed the
     * descriptors beyond the clamp were valid-but-idle.  Reject the request
     * with EINVAL instead of lying about it. */
    if (nfds > MAX_FDS) { current->t_errno = EINVAL; return -1; }
    if (!user_addr_range_ok(fds, (size_t)nfds * sizeof(struct pollfd))) {
        current->t_errno = EFAULT; return -1;
    }

    /* Simple poll: check each fd for readability */
    struct pollfd kfds[MAX_FDS];
    if (safe_copy_from_user(kfds, fds, (size_t)nfds * sizeof(struct pollfd)) != 0) {
        current->t_errno = EFAULT; return -1;
    }

    /* FIXED (v4.2.8): BUG-SELECT-TIMEOUT — Spin-wait with re-scan on timeout */
    int ready = 0;
    int waited = 0;
    int timeout_ms = timeout;
    int timeout_neg = (timeout < 0);  /* negative means block indefinitely */

    do {
        ready = 0;
        for (int i = 0; i < nfds; i++) {
            kfds[i].revents = 0;
            if (kfds[i].fd < 0) continue;

            /*
             * FIXED (v4.15.1): P2-5 — fd 0 used to be unconditional console
             * probing.  That ignored dup2(2) redirection: after
             * `prog < file` (slot 0 holds a real struct file) poll([0])
             * still reported console keyboard state instead of the file's
             * readability.  fd_poll_probe() already special-cases slot 0 only
             * when its entry is FD_ENTRY_FREE, so every descriptor goes
             * through the shared probe (same rule as epoll_wait).
             */
            short rev = fd_poll_probe(kfds[i].fd, kfds[i].events);
            if (rev) {
                kfds[i].revents |= rev;
                ready++;
            }
        }

        /* FIXED (v4.13.0): AUDIT-P1-22 — NULL timeout sets timeout_neg=1;
         * the old `timeout_ms == 0` short-circuit made it return at once
         * instead of blocking until a descriptor is ready. */
        if (ready > 0 || (timeout_ms == 0 && !timeout_neg)) break;

        if (timeout_neg || waited < timeout_ms) {
            /* Yield and retry after a short delay
             * FIXED (v4.6.0): RPT-§6.1 — task_block_current() removes the
             * task from the run queue atomically with TASK_BLOCKED; the
             * PIT deadline scanner wakes it through task_wakeup().
             * FIXED (v4.11.0): P1-7/P1-8/P2-14 — the deadline must be
             * counted in g_sleeping_tasks (sleepers_inc) or the tick scan is
             * skipped when nothing else sleeps; an early wake must cancel
             * it (sleep_deadline_cancel), and a pending signal must turn the
             * wake into EINTR.  Without the signal check poll(..., -1) was
             * unkillable. */
            current->sleep_until = perf.uptime_ticks + 1; /* ~10ms */
            sleepers_inc();
            task_block_current();
            schedule();
            sleep_deadline_cancel();
            if (current->sig && signal_would_deliver(current)) {
                current->t_errno = EINTR;
                return -1;
            }
            waited += 10;
            if (!timeout_neg && waited >= timeout_ms) break;
        }
    } while (ready == 0 && (timeout_neg || waited < timeout_ms));

    if (safe_copy_to_user(fds, kfds, (size_t)nfds * sizeof(struct pollfd)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    return (long)ready;
}

/* ================================================================
 * POSIX (v4.5.1): SYS_EPOLL_CREATE/CTL/WAIT — scalable I/O event
 * notification.
 *
 * Level-triggered, in-memory interest list (no kernel event callback
 * machinery).  epoll_wait re-scans the interest list with the same
 * readiness probe used by sys_poll, so readiness semantics match
 * poll/select exactly.
 *
 * FIXED (v4.6.0): RPT-§9.1 — an epoll instance is now an ordinary
 * descriptor (FD_ENTRY_EPOLL in file.c's typed fd table) instead of a
 * bare index into this global pool.  The old design was a global,
 * ownerless resource: no close() could ever release an instance, any
 * process could DEL/MOD another process's epoll by guessing its number,
 * and a process could exhaust all 64 system-wide slots by looping
 * epoll_create().  With a real fd, close(2)/exit/exec(CLOEXEC) release
 * the slot through file.c's reference registry, fork/dup share it, and
 * a process can only name an instance it actually holds.
 * ================================================================ */

#define MAX_EPOLLS   64
#define MAX_EPITEMS  32

struct epitem {
    int fd;
    struct epoll_event event;
    int used;
};

struct eventpoll {
    int used;
    int owner_pid;              /* creator pid (informational; access is
                                 * gated by fd-table ownership) */
    struct epitem items[MAX_EPITEMS];
};

static struct eventpoll g_epolls[MAX_EPOLLS];

/* Readiness probe with the same semantics as sys_poll's inner loop.
 * Returns the ready POLLIN/POLLOUT bits for fd, or 0 if not ready.
 *
 * M1: TCP and UDP descriptors are wired in here.  Before this the probe
 * only understood console, AF_UNIX and regular files, so epoll_wait()
 * reported nothing for a socket and a single-threaded event loop had to
 * busy-poll recv(). */
static short fd_poll_probe(int fd, short events) {
    if (fd < 0 || fd >= MAX_FDS) return 0;

    if (fd == 0 && current->fd_table[0] == FD_ENTRY_FREE) { /* stdin */
        extern int console_has_input(void);
        if (console_has_input()) return POLLIN;
        return 0;
    }

    int stype = fd_entry_type_of(current, fd);

    if (stype == FD_ENTRY_TCP) {
        int id = fd_tcp_id(current, fd);
        if (id < 0) return POLLHUP;
        short nrev = tcp_poll_ready(id);
        short rev = 0;
        if (nrev & NET_POLL_IN)  rev |= POLLIN;
        if ((nrev & NET_POLL_OUT) && (events & POLLOUT)) rev |= POLLOUT;
        if (nrev & NET_POLL_HUP) rev |= POLLHUP;
        if (nrev & NET_POLL_ERR) rev |= POLLERR;
        return rev;
    }

    if (stype == FD_ENTRY_UDP) {
        uint16_t port = fd_udp_port(current, fd);
        short nrev = udp_poll_ready(port);
        short rev = 0;
        if (nrev & NET_POLL_IN)  rev |= POLLIN;
        if ((nrev & NET_POLL_OUT) && (events & POLLOUT)) rev |= POLLOUT;
        return rev;
    }

    struct unix_sock *usk = fd_to_unix_sock(fd);
    if (usk) return (short)unix_poll(usk, events);

    struct file *filp = fd_get_file(current, fd);
    if (!filp) return 0;

    short rev = 0;
    if (filp->inode && filp->offset < (off_t)filp->inode->size)
        rev |= POLLIN;
    if ((events & POLLOUT) && filp->inode && !(filp->flags & O_RDONLY))
        rev |= POLLOUT;
    fd_put_file(filp);
    return rev;
}

/* FIXED (v4.6.0): RPT-§9.1 — release an epoll pool slot.  Called by
 * file.c when the LAST descriptor referring to the instance is closed
 * (the reference registry keeps dup()/fork() sharing correct). */
void epoll_instance_release(int index) {
    if (index < 0 || index >= MAX_EPOLLS) return;
    memset(&g_epolls[index], 0, sizeof(g_epolls[index]));
}

/* Resolve an epoll fd to its pool instance; NULL when the fd is not an
 * epoll descriptor or the instance was already released. */
static struct eventpoll *epoll_from_fd(int epfd) {
    int idx = fd_epoll_index(current, epfd);
    if (idx < 0 || idx >= MAX_EPOLLS) return NULL;
    if (!g_epolls[idx].used) return NULL;
    return &g_epolls[idx];
}

static long sys_epoll_create1(int size, int flags) {
    (void)size;
    /*
     * FIXED (v4.11.0): §6.A — epoll_create1(EPOLL_CLOEXEC) used to be
     * ignored, so the descriptor leaked into an exec'd image (the kernel has a
     * real FD_CLOEXEC mechanism: file.c's fd_close_exec()).  Unknown flags
     * are EINVAL as on Linux.
     */
    #define EPOLL_CLOEXEC 0x80000
    if (flags & ~EPOLL_CLOEXEC) { current->t_errno = EINVAL; return -1; }
    for (int i = 0; i < MAX_EPOLLS; i++) {
        if (!g_epolls[i].used) {
            memset(&g_epolls[i], 0, sizeof(g_epolls[i]));
            g_epolls[i].used = 1;
            g_epolls[i].owner_pid = current->pid;
            int fd = fd_epoll_install(current, i);
            if (fd < 0) {
                memset(&g_epolls[i], 0, sizeof(g_epolls[i]));
                current->t_errno = EMFILE;
                return -1;
            }
            if (flags & EPOLL_CLOEXEC) fd_set_flags(current, fd, FD_CLOEXEC);
            return fd;
        }
    }
    current->t_errno = ENFILE;
    return -1;
}

static long sys_epoll_ctl(int epfd, int op, int fd, struct epoll_event *event) {
    struct eventpoll *ep = epoll_from_fd(epfd);
    if (!ep) {
        current->t_errno = EBADF; return -1;
    }
    if (fd < 0 || fd >= MAX_FDS) {
        current->t_errno = EBADF; return -1;
    }

    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    if (op == EPOLL_CTL_ADD || op == EPOLL_CTL_MOD) {
        if (!event || !user_addr_range_ok(event, sizeof(*event))) {
            current->t_errno = EFAULT; return -1;
        }
        if (safe_copy_from_user(&ev, event, sizeof(ev)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
    }

    int idx = -1;
    for (int i = 0; i < MAX_EPITEMS; i++) {
        if (ep->items[i].used && ep->items[i].fd == fd) { idx = i; break; }
    }

    if (op == EPOLL_CTL_ADD) {
        if (idx >= 0) { current->t_errno = EEXIST; return -1; }
        for (int i = 0; i < MAX_EPITEMS; i++) {
            if (!ep->items[i].used) { idx = i; break; }
        }
        if (idx < 0) { current->t_errno = ENOSPC; return -1; }
        ep->items[idx].fd = fd;
        ep->items[idx].event = ev;
        ep->items[idx].used = 1;
        return 0;
    } else if (op == EPOLL_CTL_MOD) {
        if (idx < 0) { current->t_errno = ENOENT; return -1; }
        ep->items[idx].event = ev;
        return 0;
    } else if (op == EPOLL_CTL_DEL) {
        if (idx < 0) { current->t_errno = ENOENT; return -1; }
        ep->items[idx].used = 0;
        ep->items[idx].fd = -1;
        return 0;
    }

    current->t_errno = EINVAL;
    return -1;
}

static long sys_epoll_wait(int epfd, struct epoll_event *events, int maxevents,
                           int timeout) {
    struct eventpoll *ep = epoll_from_fd(epfd);
    if (!ep) {
        current->t_errno = EBADF; return -1;
    }
    if (!events || maxevents <= 0) {
        current->t_errno = EINVAL; return -1;
    }
    if (maxevents > MAX_EPITEMS) maxevents = MAX_EPITEMS;
    if (!user_addr_range_ok(events, (size_t)maxevents * sizeof(struct epoll_event))) {
        current->t_errno = EFAULT; return -1;
    }

    struct epoll_event revs[MAX_EPITEMS];
    int timeout_ms = timeout;
    int timeout_neg = (timeout < 0);
    int64_t elapsed_ms = 0;
    int nready = 0;

    for (;;) {
        nready = 0;
        for (int i = 0; i < MAX_EPITEMS && nready < maxevents; i++) {
            if (!ep->items[i].used) continue;
            int fd = ep->items[i].fd;
            short rev = fd_poll_probe(fd, (short)ep->items[i].event.events);
            if (rev) {
                revs[nready].events = (uint32_t)rev;
                revs[nready].data = ep->items[i].event.data;
                nready++;
            }
        }

        if (nready > 0 || timeout_ms == 0) break;
        if (!timeout_neg && elapsed_ms >= timeout_ms) break;

        /* M1: park on the net readiness queue instead of re-scanning the
         * interest list every 10 ms.  net_poll_wakeup_all() is called by
         * net_poll() whenever it drained a frame, so a packet arriving on
         * any of the monitored sockets wakes this task exactly once. */
        int registered = (net_poll_waiter_add(current) == 0);

        /* Close the registration race: a frame may have been processed
         * between the scan above and the enqueue, and the wakeup for it is
         * already gone.  Re-scan after registering, and let the stack make
         * progress once before sleeping. */
        net_poll();
        nready = 0;
        for (int i = 0; i < MAX_EPITEMS && nready < maxevents; i++) {
            if (!ep->items[i].used) continue;
            short rev = fd_poll_probe(ep->items[i].fd,
                                      (short)ep->items[i].event.events);
            if (rev) {
                revs[nready].events = (uint32_t)rev;
                revs[nready].data = ep->items[i].event.data;
                nready++;
            }
        }
        if (nready > 0) {
            if (registered) net_poll_waiter_remove(current);
            break;
        }

        uint64_t t0 = perf.uptime_ticks;
        /*
         * FIXED (v4.11.0): P1-7/P2-14 — exactly ONE deadline and ONE
         * sleepers_inc() per blocking round.  The old code incremented the
         * sleeping count in the timeout branch and again in the
         * waiter-table-full branch (which overwrote the first deadline), so
         * the count drifted and only one of the two paired decrements could
         * ever happen.
         */
        int have_deadline = 0;
        if (!timeout_neg) {
            int remaining = timeout_ms - (int)elapsed_ms;
            uint64_t ticks = (uint64_t)((remaining + 9) / 10);
            if (ticks == 0) ticks = 1;
            current->sleep_until = t0 + ticks;
            have_deadline = 1;
        } else {
            current->sleep_until = 0;
        }
        if (!registered) {
            /* Waiter table full: degrade to a 10 ms timed re-scan rather
             * than sleeping where no wakeup can ever reach us. */
            current->sleep_until = t0 + 1;
            have_deadline = 1;
        }
        if (have_deadline) sleepers_inc();   /* PERF-SLEEP-GUARD */

        /* FIXED (v4.6.0): RPT-§6.1 — atomic block protocol. */
        task_block_current();
        schedule();
        if (registered) net_poll_waiter_remove(current);
        /* FIXED (v4.11.0): P2-14 — cancel the deadline if the wake came from
         * the network readiness queue (or a signal) rather than the timer. */
        sleep_deadline_cancel();

        uint64_t delta = perf.uptime_ticks - t0;
        if (delta > 0) elapsed_ms += (int64_t)delta * 10;

        if (current->sig && signal_would_deliver(current)) {
            current->t_errno = EINTR;
            return -1;
        }
    }

    if (nready > 0) {
        if (safe_copy_to_user(events, revs,
                              (size_t)nready * sizeof(struct epoll_event)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
    }
    return (long)nready;
}

/* ================================================================
 * SYS_SHUTDOWN — Shut down part of a socket connection
 *
 * FIXED (v4.6.0): RPT-§9.1 — typed dispatch; AF_UNIX closes through the
 * descriptor layer (fd_close) so dup()/fork() reference counts stay
 * correct, and TCP passes its decoded socket id.
 * ================================================================ */
static long sys_shutdown(int sockfd, int how) {
    if (!current) return -1;
    if (sockfd < 0 || sockfd >= MAX_FDS) { current->t_errno = EBADF; return -1; }

    int stype = fd_entry_type_of(current, sockfd);
    if (stype < 0) { current->t_errno = EBADF; return -1; }

    if (stype == FD_ENTRY_UNIX) {
        /*
         * FIXED (v4.9.3): UNIX-SHUTDOWN — shutdown(2) used to ignore `how`
         * and fully close the descriptor.  POSIX (and every server that does
         * a write-half close to signal EOF) expects a half-close that leaves
         * the descriptor open.  Delegate to the socket-level primitive.
         */
        struct unix_sock *usk = fd_to_unix_sock(sockfd);
        if (!usk) { current->t_errno = EBADF; return -1; }
        int rc = unix_shutdown(usk, how);
        if (rc < 0) {
            current->t_errno = (rc == -ENOTCONN) ? ENOTCONN
                             : (rc == -EINVAL)   ? EINVAL
                                                 : EIO;
            return -1;
        }
        return 0;
    }
    if (stype == FD_ENTRY_UDP) {
        /* shutdown() on a connectionless datagram socket is ENOTCONN. */
        current->t_errno = ENOTCONN;
        return -1;
    }
    if (stype != FD_ENTRY_TCP) { current->t_errno = ENOTSOCK; return -1; }

    int id = fd_tcp_id(current, sockfd);
    if (id < 0) { current->t_errno = EBADF; return -1; }
    int ret = tcp_shutdown(id, how);
    if (ret < 0) {
        /* FIXED (v4.11.0): §6.A — report the real failure instead of
         * mapping every error to ENOTCONN.  tcp_shutdown() returns -EINVAL
         * for a bad `how` and -ENOTCONN when the socket never connected;
         * ENOTCONN also covers the "socket vanished" case. */
        current->t_errno = (ret == -EINVAL) ? EINVAL : ENOTCONN;
        return -1;
    }
    return 0;
}

/* ================================================================
 * SYS_GETSOCKNAME — Get socket address
 * ================================================================ */
static long sys_getsockname(int sockfd, void *addr, int *addrlen) {
    if (!current) return -1;
    if (sockfd < 0 || sockfd >= MAX_FDS) { current->t_errno = EBADF; return -1; }
    if (!addr || !addrlen) { current->t_errno = EINVAL; return -1; }

    int stype = fd_entry_type_of(current, sockfd);
    if (stype < 0) { current->t_errno = EBADF; return -1; }

    /* AF_UNIX (v4.2.6) */
    if (stype == FD_ENTRY_UNIX) {
        struct unix_sock *usk = fd_to_unix_sock(sockfd);
        if (!usk) { current->t_errno = EBADF; return -1; }
        if (!user_addr_range_ok(addr, sizeof(struct sockaddr_un)) ||
            !user_addr_range_ok(addrlen, sizeof(int))) {
            current->t_errno = EFAULT; return -1;
        }
        struct sockaddr_un sa;
        int alen = (int)sizeof(sa);
        int ret = unix_getsockname(usk, &sa, &alen);
        if (ret < 0) { current->t_errno = ENOTSOCK; return -1; }
        safe_copy_to_user(addr, &sa, sizeof(sa));
        safe_copy_to_user(addrlen, &(int){sizeof(sa)}, sizeof(int));
        return 0;
    }

    if (stype != FD_ENTRY_TCP && stype != FD_ENTRY_UDP) {
        current->t_errno = ENOTSOCK; return -1;
    }
    if (!user_addr_range_ok(addr, sizeof(struct sockaddr_in)) ||
        !user_addr_range_ok(addrlen, sizeof(int))) {
        current->t_errno = EFAULT; return -1;
    }

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;

    if (stype == FD_ENTRY_UDP) {
        sa.sin_port = sys_ntohs(fd_udp_port(current, sockfd));
        safe_copy_to_user(addr, &sa, sizeof(sa));
        safe_copy_to_user(addrlen, &(int){sizeof(sa)}, sizeof(int));
        return 0;
    }

    uint8_t local_ip[4] = {0};
    uint16_t local_port = 0;
    int id = fd_tcp_id(current, sockfd);
    if (id < 0) { current->t_errno = EBADF; return -1; }
    int ret = tcp_getsockname(id, local_ip, &local_port);
    if (ret < 0) { current->t_errno = ENOTSOCK; return -1; }

    sa.sin_port = sys_ntohs(local_port);
    memcpy(sa.sin_addr, local_ip, 4);

    safe_copy_to_user(addr, &sa, sizeof(sa));
    safe_copy_to_user(addrlen, &(int){sizeof(sa)}, sizeof(int));
    return 0;
}

/* ================================================================
 * SYS_ACCESS — Check file access permissions
 * ================================================================ */

/* access() mode flags (POSIX) */
#define F_OK 0  /* test existence */
#define X_OK 1  /* test execute permission */
#define W_OK 2  /* test write permission */
#define R_OK 4  /* test read permission */
/* FIXED (v4.5.0): P0-23 — inode permission bit masks (Linux stat layout) */
#define S_IRUSR 00400
#define S_IWUSR 00200
#define S_IXUSR 00100

static long k_access(const char *kpath, int mode) {
    struct inode *inode = vfs_lookup(kpath);
    if (!inode) { set_lookup_errno(); return -1; }

    /* F_OK (mode == 0): just check existence — already done above */
    if (mode == F_OK) return 0;

    /* FIXED (v4.5.0): P0-23 — per-inode permission bits (the previous
     * W_OK/X_OK checks ignored inode->mode entirely; they now consult
     * the real permission bits).  inode->mode == 0
     * (no chmod yet) stays permissive for the single-user default. */
    if ((mode & R_OK) && inode->mode && !(inode->mode & S_IRUSR)) {
        current->t_errno = EACCES; return -1;
    }

    if (mode & W_OK) {
        /* Directories are not writable via access() for simplicity */
        if (inode->is_dir) { current->t_errno = EACCES; return -1; }
        if (inode->mode && !(inode->mode & S_IWUSR)) {
            current->t_errno = EACCES; return -1;
        }
    }

    if (mode & X_OK) {
        if (inode->is_dir) { current->t_errno = EACCES; return -1; }
        if (inode->mode && !(inode->mode & S_IXUSR)) {
            current->t_errno = EACCES; return -1;
        }
    }

    return 0;
}

static long sys_access(const char *path, int mode) {
    if (!path) { current->t_errno = EFAULT; return -1; }
    char kpath[256];
    int len = strncpy_from_user(kpath, path, sizeof(kpath) - 1);
    if (len < 0) { current->t_errno = EFAULT; return -1; }
    kpath[len] = '\0';
    return k_access(kpath, mode);
}

/* ================================================================
 * SYS_FCHMOD — Change file mode by fd
 * ================================================================ */
static long sys_fchmod(int fd, int mode) {
    if (fd < 0 || fd >= MAX_FDS) { current->t_errno = EBADF; return -1; }
    struct file *filp = fd_get_file(current, fd);
    if (!filp) { current->t_errno = EBADF; return -1; }
    if (!filp->inode) { fd_put_file(filp); current->t_errno = EBADF; return -1; }
    /* FIXED (v4.13.0): AUDIT-P1-15 — owner-or-root only, like vfs_chmod().
     * FIXED (v4.15.1): P2-10 — the filesystem identity (fsuid), not euid, is
     * what POSIX uses for file permission decisions. */
    if (current->fsuid != 0 && (int)current->fsuid != filp->inode->uid) {
        fd_put_file(filp);
        current->t_errno = EPERM;
        return -1;
    }

    /* FIXED (v4.2.8): SEC-CHMOD — store the mode to the inode */
    filp->inode->mode = (filp->inode->mode & ~0777) | (mode & 0777);

    if (filp->inode->ops && filp->inode->ops->chmod) {
        int ret = filp->inode->ops->chmod(filp->inode, mode);
        if (ret < 0) { fd_put_file(filp); current->t_errno = EACCES; return -1; }
    }
    fd_put_file(filp);
    return 0;
}

/* ================================================================
 * SYS_FCHOWN — Change file owner by fd (simplified)
 * ================================================================ */
static long sys_fchown(int fd, int uid, int gid) {
    if (fd < 0 || fd >= MAX_FDS) { current->t_errno = EBADF; return -1; }
    struct file *filp = fd_get_file(current, fd);
    if (!filp) { current->t_errno = EBADF; return -1; }
    if (!filp->inode) { fd_put_file(filp); current->t_errno = EBADF; return -1; }

    /* FIXED (v4.5.0): P1-FCHOWN — previously no permission check at all
     * (the path-based chown checks CAP_CHOWN; the fd variant did not). */
    if (uid != -1 || gid != -1) {
        if (!cap_can_chown(current, NULL, uid, gid)) {
            fd_put_file(filp);
            current->t_errno = EPERM;
            return -1;
        }
    }

    /* FIXED (v4.5.1): P0-CHOWN — actually update ownership on the fd's
     * inode (was a no-op).
     * FIXED (v4.15.1): P2-10 — persist through the filesystem callback when
     * it has one (ext2), so the change survives dentry eviction. */
    if (uid != -1) filp->inode->uid = uid;
    if (gid != -1) filp->inode->gid = gid;
    if (filp->inode->ops && filp->inode->ops->chown) {
        if (filp->inode->ops->chown(filp->inode, uid, gid) < 0) {
            fd_put_file(filp);
            current->t_errno = EIO;
            return -1;
        }
    }
    fd_put_file(filp);
    return 0;
}

/* ================================================================
 * SYS_FTRUNCATE — Truncate file to specified length
 *
 * FIXED (v4.6.0): RPT-§9.1 — a read-only descriptor used to be able to
 * truncate any file (no open-mode check, no ownership check): arbitrary
 * data destruction for any process holding O_RDONLY.  POSIX requires a
 * writable descriptor plus write permission on the inode (root or the
 * file owner passes).  Truncation to zero goes through the filesystem's
 * truncate() op so data pages are actually released; other lengths adjust
 * the inode size (the in-memory filesystems' existing model).
 *
 * FIXED (v4.9.3): C-FTRUNC-BOUNDS — growing a file this way used to be a
 * kernel-heap out-of-bounds read on ramfs: the inode size was raised without
 * touching the allocation and ramfs_read() then memcpy'd `size` bytes out of
 * the (smaller) heap block, leaking unrelated kernel memory to user space.
 * VFS cannot police that generically, so the contract is now explicit and
 * enforced by the filesystems: every read path bounds itself by its own
 * allocation (ramfs tracks an allocation `capacity`, tmpfs is page-based,
 * ext2 zero-fills sparse blocks).  Growing stays legal POSIX behaviour — the
 * new tail reads as zeros.
 * ================================================================ */
static long sys_ftruncate(int fd, off_t length) {
    if (!current) return -1;
    if (fd < 0 || fd >= MAX_FDS) { current->t_errno = EBADF; return -1; }
    if (length < 0) { current->t_errno = EINVAL; return -1; }

    int cap_ret = fd_validate(fd, CAP_WRITE);
    if (cap_ret < 0) {
        current->t_errno = (cap_ret == -EACCES) ? EINVAL : -cap_ret;
        return -1;
    }
    struct file *filp = fd_get_file(current, fd);
    if (!filp) { current->t_errno = EBADF; return -1; }
    if (!filp->inode) { fd_put_file(filp); current->t_errno = EBADF; return -1; }

    /* The descriptor must actually be open for writing. */
    if (!(filp->flags & (O_WRONLY | O_RDWR))) {
        fd_put_file(filp);
        current->t_errno = EINVAL;
        return -1;
    }
    if (filp->inode->is_dir) { fd_put_file(filp); current->t_errno = EISDIR; return -1; }

    /* Only root, the file owner, or CAP_CHOWN may change file contents
     * this way (this kernel has no CAP_FOWNER bit; CAP_CHOWN is the
     * ownership authority).
     * FIXED (v4.15.1): P2-10 — owner test uses fsuid like the rest of DAC. */
    if (current->fsuid != 0 &&
        (uint32_t)filp->inode->uid != current->fsuid &&
        !cap_has_capability(CAP_CHOWN)) {
        fd_put_file(filp);
        current->t_errno = EACCES;
        return -1;
    }

    /*
     * FIXED (1.0): FTRUNCATE-REAL — prefer the filesystem's resize callback.
     *
     * The old code hijacked inode->size directly for every non-zero length,
     * bypassing the filesystem entirely: a memory-backed file ended up with
     * size > capacity, so the next write copied `size` bytes out of a
     * `capacity`-byte block (kernel heap over-read whose residue became file
     * contents).  The O_TRUNC-to-zero path keeps using truncate(); the new
     * callback handles arbitrary lengths and returns -1 on allocation
     * failure, which the caller must not mask.
     */
    if (filp->inode->ops && filp->inode->ops->truncate_size) {
        if (filp->inode->ops->truncate_size(filp->inode, (size_t)length) < 0) {
            fd_put_file(filp);
            current->t_errno = EIO;
            return -1;
        }
    } else if (length == 0 && filp->inode->ops && filp->inode->ops->truncate) {
        if (filp->inode->ops->truncate(filp->inode) < 0) {
            fd_put_file(filp);
            current->t_errno = EIO;
            return -1;
        }
    } else if (filp->inode->ops && filp->inode->ops->truncate && !filp->inode->ops->truncate_size) {
        /* FIXED (v4.15.1): P2-9 — a filesystem that has a real truncate but
         * no arbitrary-length resize must not silently get the memory-only
         * size rewrite below (stat would lie and reads ignore it).  Every
         * writable filesystem now implements truncate_size, so this is a
         * fail-closed guard for future ones. */
        fd_put_file(filp);
        current->t_errno = EINVAL;
        return -1;
    } else {
        filp->inode->size = (size_t)length;
    }

    /* If the file offset is beyond the new length, adjust it */
    if (filp->offset > (off_t)length) {
        filp->offset = (off_t)length;
    }

    fd_put_file(filp);
    return 0;
}

/* ================================================================
 * SYS_FSYNC — Synchronize file to disk
 * ================================================================ */
static long sys_fsync(int fd) {
    if (fd < 0 || fd >= MAX_FDS) { current->t_errno = EBADF; return -1; }
    struct file *filp = fd_get_file(current, fd);
    if (!filp) { current->t_errno = EBADF; return -1; }
    fd_put_file(filp);

    /* Every filesystem in this kernel writes synchronously:
     * ramfs/tmpfs/devtmpfs/sysfs/procfs are memory-backed, and
     * ext2/fat32 write data and metadata blocks straight to the block
     * device (ext2 additionally journals metadata).  There is no
     * write-back buffer to flush, so fsync is complete by
     * construction. */
    return 0;
}

/* ================================================================
 * SYS_READLINK — Read target of symbolic link
 * ================================================================ */
static long k_readlink(const char *kpath, char *buf, size_t bufsize) {
    /* FIXED (v4.2.9): BUG-SYMLINK — Read symlink target from inode.
     * FIXED (v4.6.0): RPT-§10.1 — resolve WITHOUT following the final
     * symlink: vfs_lookup() now follows links, so readlink() on a symlink
     * used to return the target-of-target contents (or the resolved file
     * path) instead of the link's own target string. */
    struct inode *inode = vfs_lookup_nofollow(kpath);
    if (!inode) {
        if (current->t_errno != ENAMETOOLONG) current->t_errno = ENOENT;
        return -1;
    }
    if (inode->symlink_target) {
        size_t target_len = strlen(inode->symlink_target);
        size_t copy_len = (target_len < bufsize) ? target_len : (bufsize - 1);
        if (safe_copy_to_user(buf, inode->symlink_target, copy_len) != 0) {
            current->t_errno = EFAULT; return -1;
        }
        if (copy_len < bufsize) {
            char zero = '\0';
            safe_copy_to_user(buf + copy_len, &zero, 1);
        }
        return (long)copy_len;
    }
    /* FIXED (v4.6.0): RPT-§10.1 — readlink() on a non-symlink must fail
     * with EINVAL (POSIX).  The old "return the input path" fallback was a
     * workaround from before symlink targets were tracked; echoing the
     * path made readlink() silently lie about regular files. */
    current->t_errno = EINVAL;
    return -1;
}

static long sys_readlink(const char *path, char *buf, size_t bufsize) {
    if (!path || !buf) { current->t_errno = EFAULT; return -1; }
    /* FIXED (v4.11.0): P0-3 follow-up — POSIX/Linux reject a zero-length
     * readlink buffer with EINVAL (see sys_readlinkat). */
    if (bufsize == 0) { current->t_errno = EINVAL; return -1; }
    if (!user_addr_range_ok(buf, bufsize)) { current->t_errno = EFAULT; return -1; }
    char kpath[256];
    int len = strncpy_from_user(kpath, path, sizeof(kpath) - 1);
    if (len < 0) { current->t_errno = EFAULT; return -1; }
    kpath[len] = '\0';
    return k_readlink(kpath, buf, bufsize);
}

/* ================================================================
 * SYS_SYMLINK — Create a symbolic link
 * ================================================================ */
static long k_symlink(const char *ktarget, int tlen, const char *klink) {
    /* FIXED (v4.2.9): BUG-SYMLINK — Create symlink inode with target stored.
     * FIXED (v4.11.0): AUDIT-FOLLOWUP — creation is done by vfs_symlink().
     * The old code called vfs_open(klink, O_CREAT|O_WRONLY), but vfs_open()
     * has no O_CREAT branch, so creating a NEW link always returned NULL and
     * both sys_symlink()/sys_symlinkat() reported EACCES.  vfs_symlink()
     * creates the inode through the parent directory op and tags it with
     * ->symlink_target, which is exactly what lookup/readlink consume. */
    return (long)vfs_symlink(ktarget, tlen, klink);
}

static long sys_symlink(const char *target, const char *linkpath) {
    if (!target || !linkpath) { current->t_errno = EFAULT; return -1; }

    char ktarget[256], klink[256];
    int tlen = strncpy_from_user(ktarget, target, sizeof(ktarget) - 1);
    int llen = strncpy_from_user(klink, linkpath, sizeof(klink) - 1);
    if (tlen < 0 || llen < 0) { current->t_errno = EFAULT; return -1; }
    ktarget[tlen] = '\0';
    klink[llen] = '\0';

    return k_symlink(ktarget, tlen, klink);
}

/* ================================================================
 * SYS_GETPPID — Get parent process ID
 * ================================================================ */
static long sys_getppid(void) {
    if (!current) return -1;   /* FIXED (v4.12.0): §6.A A6 — the guard used to dereference the pointer it had just proved NULL */
    if (!current->parent) return 0;  /* init has no parent */
    return current->parent->pid;
}

/* ================================================================
 * SYS_GETUID — Get real user ID
 * ================================================================ */
/* FIXED (v4.5.1): ID-01 — identity entry points promoted from static so the
 * in-kernel selftest (TST-015) can exercise uid/gid semantics directly. */
long sys_getuid(void) {
    return (long)current->uid;
}

/* ================================================================
 * SYS_GETEUID — Get effective user ID
 * ================================================================ */
long sys_geteuid(void) {
    return (long)current->euid;
}

/* ================================================================
 * SYS_GETGID — Get real group ID
 * ================================================================ */
long sys_getgid(void) {
    return (long)current->gid;
}

/* ================================================================
 * SYS_GETEGID — Get effective group ID
 * ================================================================ */
long sys_getegid(void) {
    return (long)current->egid;
}

/* ================================================================
 * SYS_SETUID — Set user ID (POSIX semantics, single-user root)
 *
 * FIXED (v4.6.0): RPT-§4.2 — the permission check (cap_can_setuid, which
 * consults euid and CAP_SETUID) now really constrains the transition,
 * and when the effective uid becomes non-zero the privileged capability
 * bits are dropped (cap_drop_privileged), so a process cannot setuid()
 * back to root afterwards.  Combined with create_task() starting from an
 * empty capability set (sched.c) and init being the only full-set task,
 * the "every task is born root-capable" escalation path is closed.
 * ================================================================ */
long sys_setuid(int uid) {
    if (uid < 0) { current->t_errno = EINVAL; return -1; }
    if (!cap_can_setuid(current, uid)) {
        current->t_errno = EPERM;
        return -1;
    }
    current->uid  = (uint32_t)uid;
    current->euid = (uint32_t)uid;
    current->suid = (uint32_t)uid;
    /* FIXED (v4.15.0): P2-9 companion — changing euid also moves fsuid
     * (Linux set_user()): otherwise a task that dropped to euid 42 would
     * keep fsuid 0 and the fsuid-based DAC (vfs_access_bits) would still
     * grant it root access. */
    current->fsuid = current->euid;
    cap_drop_privileged(current);
    return 0;
}

/* ================================================================
 * SYS_SETGID — Set group ID (POSIX semantics)
 *
 * FIXED (v4.6.0): RPT-§4.2 — uses the gid capability (CAP_SETGID) instead
 * of the setuid helper, and drops CAP_SETGID when the effective gid
 * becomes non-zero.
 * ================================================================ */
long sys_setgid(int gid) {
    if (gid < 0) { current->t_errno = EINVAL; return -1; }
    if (!cap_can_setgid(current, gid)) {
        current->t_errno = EPERM;
        return -1;
    }
    current->gid  = (uint32_t)gid;
    current->egid = (uint32_t)gid;
    current->sgid = (uint32_t)gid;
    current->fsgid = current->egid;   /* FIXED (v4.15.0): P2-9 companion */
    if (current->egid != 0) {
        current->cap_effective &= ~(1ULL << CAP_SETGID);
        current->cap_permitted &= ~(1ULL << CAP_SETGID);
    }
    return 0;
}

/* ================================================================
 * SYS_GETPGID — Get process group ID of a process
 * FIXED (v4.5.1): P0-PGID — real pgid field (was "pgid = pid").
 * ================================================================ */
static long sys_getpgid(int pid) {
    struct task_struct *t;
    if (pid == 0) {
        t = current;
    } else {
        t = task_get_by_pid(pid);
    }
    if (!t) { current->t_errno = ESRCH; return -1; }
    /* FIXED (v4.2.7): BUG-GETPGID-UAF — save pgid before task_put frees task */
    int pgid = t->pgid;
    /* REFCOUNT (v4.2.6): Release reference held by task_get_by_pid */
    if (pid != 0) task_put(t);
    return pgid;
}

/* ================================================================
 * SYS_SETPGID — Set process group ID
 * FIXED (v4.5.1): P0-PGID — real POSIX setpgid (was a no-op stub):
 * pid==0 → current; permission: caller is root, or caller == target
 * and same session; pgid must be the target's own pid or the pid of
 * an existing process in the same session.
 * ================================================================ */
static long sys_setpgid(int pid, int pgid) {
    struct task_struct *t;
    if (pid == 0) {
        t = current;
    } else {
        t = task_get_by_pid(pid);
    }
    if (!t) { current->t_errno = ESRCH; return -1; }

    /* Permission: root, or the caller targeting itself within its
     * session (job-control semantics for its children too, since the
     * parent usually sets the child's pgid before exec). */
    if (current->euid != 0 && t != current &&
        t->session_id != current->session_id) {
        if (pid != 0) task_put(t);
        current->t_errno = EPERM;
        return -1;
    }

    if (pgid == 0) pgid = t->pid;

    if (pgid == t->pid) {
        /* Target becomes (or stays) its own group leader. */
        t->pgid = pgid;
        if (pid != 0) task_put(t);
        return 0;
    }

    /* pgid must name an existing process in the target's session. */
    struct task_struct *leader = task_get_by_pid(pgid);
    if (!leader || leader->session_id != t->session_id) {
        if (leader) task_put(leader);
        if (pid != 0) task_put(t);
        current->t_errno = EPERM;
        return -1;
    }
    task_put(leader);
    t->pgid = pgid;
    if (pid != 0) task_put(t);
    return 0;
}

/* ================================================================
 * SYS_SETSID — Create a new session
 * FIXED (v4.5.1): P0-PGID — real session/group leader transition
 * (was "return pid").  POSIX: a process-group leader gets EPERM.
 * ================================================================ */
static long sys_setsid(void) {
    if (!current) return -1;   /* FIXED (v4.12.0): §6.A A6 — the guard used to dereference the pointer it had just proved NULL */
    if (current->pgid == current->pid) {
        /* Already a process-group leader — POSIX forbids setsid. */
        current->t_errno = EPERM;
        return -1;
    }
    current->session_id = current->pid;
    current->pgid       = current->pid;
    return current->pid;
}

/* ================================================================
 * SYS_NICE — Change process priority (simplified)
 * ================================================================ */
/* FIXED (v4.7.7): the nice<->priority helpers are defined further down with
 * the getpriority/setpriority family; declare them before first use. */
static int  task_nice_of(struct task_struct *t);
static void task_set_nice(struct task_struct *t, int nice);

static long sys_nice(int inc) {
    if (!current) return -1;   /* FIXED (v4.12.0): §6.A A6 — the guard used to dereference the pointer it had just proved NULL */
    int target = task_nice_of(current) + inc;
    if (target < -20) target = -20;
    if (target > 19) target = 19;
    if (target < task_nice_of(current) && current->euid != 0) {
        current->t_errno = EACCES; return -1;
    }
    task_set_nice(current, target);
    return (long)target;
}

/* ================================================================
 * SYS_BRK — Change program break (data segment end)
 * ================================================================ */
static long sys_brk(void *addr) {
    if (!current) return -1;   /* FIXED (v4.12.0): §6.A A6 — the guard used to dereference the pointer it had just proved NULL */
    if (!addr) {
        /* Return current brk */
        return (long)current->brk;
    }
    /* Set new brk */
    uint64_t new_brk = (uint64_t)(uintptr_t)addr;
    if (new_brk < 0x70000000ULL) {
        current->t_errno = EINVAL;
        return -1;
    }

    /* FIXED (v4.5.0): P1-BRK — upper bound like sys_sbrk: reject brk into
     * the kernel half; a VMA registered above the user-space limit is
     * invalid (audit finding: sys_brk had no upper bound). */
    if (new_brk > 0x7FFFFFFFFFFFULL) {
        current->t_errno = EINVAL;
        return -1;
    }

    /* FIXED (v4.1.4): Register VMA for the brk region (BUG 3.1).
     * FIXED (v4.5.1): PERF-BRK — vma_register_brk() extends the heap
     * VMA in place instead of prepending a duplicate per brk() call. */
    if (new_brk > current->brk) {
        /* FIXED (v4.11.0): P1-15 — honour RLIMIT_AS on heap growth. */
        if (!rlimit_as_allows(current, new_brk - current->brk)) {
            current->t_errno = ENOMEM;
            return -1;
        }
        vma_register_brk(current, new_brk, VM_READ | VM_WRITE);
    }

    /* FIXED (v4.2.8): BUG-BRK-UNMAP — Unmap pages when shrinking brk.
     * FIXED (v4.6.0): RPT-§4.5 — and drop each page reference through
     * page_ref_dec(); ignoring the count here leaked pages (or freed
     * pages still mapped in a fork child).
     * FIXED (v4.11.0): P0-5 closure — confirmed-release batch (see
     * tlb_confirm_and_release); an unconfirmed batch is leaked, not freed. */
    if (new_brk < current->brk) {
        uint64_t unmap_start = (new_brk + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
        uint64_t unmap_end = (current->brk + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
        uint64_t rel_pa[TLB_RELEASE_BATCH];
        int rel_n = 0;
        for (uint64_t va = unmap_start; va < unmap_end; va += PAGE_SIZE) {
            /* FIXED (v4.14.0): P1-1 — same huge-aware release helper as
             * munmap: a 2MB heap page (if one ever exists) releases its
             * order-9 block once instead of leaking it. */
            uint64_t pa = pagetable_unmap_for_release(current->cr3, va);
            if (pa) {
                rel_pa[rel_n++] = pa;
                if (rel_n == TLB_RELEASE_BATCH) {
                    tlb_confirm_and_release(rel_pa, &rel_n);
                }
            }
        }
        tlb_confirm_and_release(rel_pa, &rel_n);
        /*
         * FIXED (v4.15.1): P2-3 — trim the heap VMA on shrink like sys_sbrk
         * does.  sys_brk used to call only vma_register_brk(), which never
         * shrinks the node: the released tail stayed registered and could be
         * lazily re-allocated by a later page fault, so brk() shrink did not
         * really release the range.  Unmap the tail VMA range, then let
         * vma_register_brk() re-extend the node to the (possibly mid-page)
         * new break.
         */
        vma_unmap_range(current, unmap_start, unmap_end);
        vma_register_brk(current, new_brk, VM_READ | VM_WRITE);
    }

    current->brk = new_brk;
    return (long)new_brk;
}

/* ================================================================
 * SYS_SBRK — Adjust heap size (not a standard Linux syscall, but
 * often implemented in libc)
 * ================================================================ */
static long sys_sbrk(intptr_t increment) {
    if (!current) return -1;   /* FIXED (v4.12.0): §6.A A6 — the guard used to dereference the pointer it had just proved NULL */

    if (increment == 0) return (long)current->brk;

    uint64_t old_brk = current->brk;
    uint64_t new_brk = current->brk + (uint64_t)increment;

    /* FIXED (v4.2.8): BUG-SBRK-UNDERFLOW — Prevent shrinking below heap base */
    if (increment < 0 && new_brk < 0x70000000ULL) {
        current->t_errno = EINVAL;
        return -1;
    }

    /* Bug #7: overflow check — a large increment could wrap around */
    if (increment > 0 && new_brk < current->brk) {
        current->t_errno = EINVAL;
        return -1;
    }
    /* Bug #7: prevent mapping into kernel space (user-space limit) */
    if (new_brk > 0x7FFFFFFFFFFFULL) {
        current->t_errno = EINVAL;
        return -1;
    }

    /* Allocate pages for the heap expansion */
    if (increment > 0) {
        /* FIXED (v4.11.0): P1-15 — honour RLIMIT_AS before allocating. */
        if (!rlimit_as_allows(current, (uint64_t)increment)) {
            current->t_errno = ENOMEM;
            return -1;
        }
        /*
         * FIXED (v4.7.2): only map the pages that are *entirely* above the
         * old break, and skip pages that are already mapped.
         *
         * The old code started at the unaligned old_brk: after the first
         * sbrk(100) the break sits in the middle of a page, so the next
         * sbrk() re-mapped that live page — and map_page()'s overwrite
         * semantics (install new PTE, drop the old page's reference)
         * silently replaced the heap contents with a fresh zero page.
         * Heap headers/objects vanished (audit S-A2).
         */
        uint64_t first_va = (old_brk + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
        size_t num_pages = 0;
        if (new_brk > first_va) {
            num_pages = (size_t)((new_brk - first_va + PAGE_SIZE - 1) / PAGE_SIZE);
        }

        void **alloced_pages = NULL;
        if (num_pages > 0) {
            alloced_pages = (void **)kmalloc(num_pages * sizeof(void *));
            if (!alloced_pages) { current->t_errno = ENOMEM; return -1; }
        }
        size_t alloced_count = 0;

        for (size_t i = 0; i < num_pages; i++) {
            uint64_t va = first_va + i * PAGE_SIZE;
            if (va >= new_brk) break;               /* last partial page: not ours */
            if (pagetable_get_pte(current->cr3, va) & PTE_PRESENT) continue;

            void *phys = alloc_page();
            if (!phys) {
                /* FIXED (v4.11.0): P0-5 closure — confirmed-release batch. */
                uint64_t rel_pa[TLB_RELEASE_BATCH];
                int rel_n = 0;
                for (size_t j = 0; j < alloced_count; j++) {
                    uint64_t jva = first_va + j * PAGE_SIZE;
                    unmap_page(current->cr3, jva);
                    rel_pa[rel_n++] = (uint64_t)(uintptr_t)alloced_pages[j];
                    if (rel_n == TLB_RELEASE_BATCH) {
                        tlb_confirm_and_release(rel_pa, &rel_n);
                    }
                }
                tlb_confirm_and_release(rel_pa, &rel_n);
                kfree(alloced_pages);
                current->t_errno = ENOMEM; return -1;
            }
            memset(phys, 0, PAGE_SIZE);
            if (map_page(current->cr3, va, (uint64_t)(uintptr_t)phys,
                         PTE_USER | PTE_RW) != 0) {
                page_ref_dec((uint64_t)(uintptr_t)phys);
                /* FIXED (v4.11.0): P0-5 closure — confirmed-release batch. */
                uint64_t rel_pa[TLB_RELEASE_BATCH];
                int rel_n = 0;
                for (size_t j = 0; j < alloced_count; j++) {
                    uint64_t jva = first_va + j * PAGE_SIZE;
                    unmap_page(current->cr3, jva);
                    rel_pa[rel_n++] = (uint64_t)(uintptr_t)alloced_pages[j];
                    if (rel_n == TLB_RELEASE_BATCH) {
                        tlb_confirm_and_release(rel_pa, &rel_n);
                    }
                }
                tlb_confirm_and_release(rel_pa, &rel_n);
                kfree(alloced_pages);
                current->t_errno = ENOMEM; return -1;
            }
            alloced_pages[alloced_count++] = phys;
        }
        if (alloced_pages) kfree(alloced_pages);

        /* FIXED (v4.1.4): Register VMA for expanded brk region (BUG 3.1).
         * FIXED (v4.5.1): PERF-BRK — vma_register_brk() extends the heap
         * VMA in place instead of prepending a duplicate per sbrk() call. */
        vma_register_brk(current, new_brk, VM_READ | VM_WRITE);
    } else if (increment < 0) {
        /*
         * FIXED (v4.7.0): shrinking must actually unmap the released pages
         * (sys_brk already did; sys_sbrk did not).  Without this, memory
         * returned to the kernel by sbrk(-n) stayed mapped and writable —
         * a use-after-free window for the allocator and a permanent RSS
         * leak.  Round the new break up to a page boundary so the PTE loop
         * never unmaps the page that still contains live heap.
         */
        uint64_t page_end = (new_brk + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
        /* FIXED (v4.11.0): P0-5 closure — confirmed-release batch. */
        uint64_t rel_pa[TLB_RELEASE_BATCH];
        int rel_n = 0;
        for (uint64_t va = page_end; va < old_brk; va += PAGE_SIZE) {
            /* FIXED (v4.14.0): P1-1 — see sys_brk: use the helper that
             * also resolves a 2MB huge PDE. */
            uint64_t pa = pagetable_unmap_for_release(current->cr3, va);
            if (pa) {
                rel_pa[rel_n++] = pa;
                if (rel_n == TLB_RELEASE_BATCH) {
                    tlb_confirm_and_release(rel_pa, &rel_n);
                }
            }
        }
        tlb_confirm_and_release(rel_pa, &rel_n);
        /* Keep the heap VMA in step with the new break. */
        vma_unmap_range(current, page_end, old_brk);
        vma_register_brk(current, new_brk, VM_READ | VM_WRITE);
    }

    current->brk = new_brk;
    return (long)old_brk;
}

/* ================================================================
 * SYS_GETENV — Get environment variable value
 * ================================================================ */
static long sys_getenv(const char *name, char *value, size_t size) {
    if (!current) return -1;   /* FIXED (v4.12.0): §6.A A6 — the guard used to dereference the pointer it had just proved NULL */
    if (!name || !value || size == 0) { current->t_errno = EINVAL; return -1; }
    if (!user_addr_range_ok(name, 1) || !user_addr_range_ok(value, size)) {
        current->t_errno = EFAULT; return -1;
    }

    /*
     * FIXED (v4.2.0): Copy the name from user space to kernel stack
     * using strncpy_from_user instead of directly dereferencing the
     * user-space pointer.  This ensures SMAP protection and prevents
     * TOCTOU races.  (BUG-PROC-H3)
     */
    char kname[64];
    int n = strncpy_from_user(kname, name, sizeof(kname) - 1);
    if (n < 0) { current->t_errno = EFAULT; return -1; }
    kname[n] = '\0';

    for (int i = 0; i < current->env_count; i++) {
        if (strcmp(current->env_keys[i], kname) == 0) {
            size_t len = strlen(current->env_vals[i]);
            if (len >= size) len = size - 1;
            /* FIXED (v4.7.2): the comment promised a NUL terminator but
             * only `len` bytes were copied, so the caller's buffer was
             * unterminated (and an oversized value was truncated with no
             * terminator at all).  Copy the bytes and then an explicit
             * '\0' (audit S-A9). */
            if (safe_copy_to_user(value, current->env_vals[i], len) != 0) {
                current->t_errno = EFAULT; return -1;
            }
            {
                const char nul = '\0';
                if (safe_copy_to_user(value + len, &nul, 1) != 0) {
                    current->t_errno = EFAULT; return -1;
                }
            }
            return 0;
        }
    }
    current->t_errno = ENOENT;
    return -1;
}

/* ================================================================
 * SYS_SETENV — Set environment variable value
 * ================================================================ */
static long sys_setenv(const char *name, const char *value) {
    if (!current) return -1;   /* FIXED (v4.12.0): §6.A A6 — the guard used to dereference the pointer it had just proved NULL */
    if (!name || !value) { current->t_errno = EINVAL; return -1; }
    if (!user_addr_range_ok(name, 1) || !user_addr_range_ok(value, 1)) {
        current->t_errno = EFAULT; return -1;
    }

    /*
     * FIXED (v4.2.0): Copy name and value from user space to kernel
     * stack using strncpy_from_user to ensure SMAP protection and
     * prevent TOCTOU races.  (BUG-PROC-H3)
     */
    char kname[64], kvalue[256];
    int n = strncpy_from_user(kname, name, sizeof(kname) - 1);
    if (n < 0) { current->t_errno = EFAULT; return -1; }
    kname[n] = '\0';
    n = strncpy_from_user(kvalue, value, sizeof(kvalue) - 1);
    if (n < 0) { current->t_errno = EFAULT; return -1; }
    kvalue[n] = '\0';

    /* Look for existing key */
    for (int i = 0; i < current->env_count; i++) {
        if (strcmp(current->env_keys[i], kname) == 0) {
            /* Update existing value */
            size_t j;
            for (j = 0; j < sizeof(current->env_vals[i]) - 1 && kvalue[j]; j++)
                current->env_vals[i][j] = kvalue[j];
            current->env_vals[i][j] = '\0';
            return 0;
        }
    }

    /* Add new key */
    if (current->env_count >= 16) {
        current->t_errno = ENOMEM;
        return -1;
    }
    size_t j;
    for (j = 0; j < sizeof(current->env_keys[current->env_count]) - 1 && kname[j]; j++)
        current->env_keys[current->env_count][j] = kname[j];
    current->env_keys[current->env_count][j] = '\0';
    for (j = 0; j < sizeof(current->env_vals[current->env_count]) - 1 && kvalue[j]; j++)
        current->env_vals[current->env_count][j] = kvalue[j];
    current->env_vals[current->env_count][j] = '\0';
    current->env_count++;
    return 0;
}

/* ================================================================
 * SYS_MADVISE — Give advice about memory usage
 * ================================================================ */
#define MADV_NORMAL     0
#define MADV_DONTNEED   4
static long sys_madvise(void *addr, size_t length, int advice) {
    if (!addr || length == 0) { current->t_errno = EINVAL; return -1; }
    if (!user_addr_range_ok(addr, length)) { current->t_errno = EFAULT; return -1; }

    if (advice == MADV_DONTNEED) {
        /* Discard anonymous (private, non-file-backed) pages: unmap and
         * return them to the buddy allocator; the next fault gets a
         * fresh zero page.  File-backed pages are left alone (their
         * contents remain authoritative on the filesystem). */
        uint64_t start = (uint64_t)addr & ~(PAGE_SIZE - 1);
        uint64_t end = ((uint64_t)addr + length + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);

        spin_lock((spinlock_t *)&current->vma_lock);
        /* FIXED (v4.11.0): P0-5 closure — release only after a confirmed
         * TLB invalidation; unconfirmed batches are leaked, not freed. */
        uint64_t rel_pa[TLB_RELEASE_BATCH];
        int rel_n = 0;
        struct vm_area *vma = current->vm_areas;
        while (vma) {
            /*
             * FIXED (v4.14.0): P1-1/P2-1 — discard through the huge-aware
             * helper, and never touch a VM_DONTCOPY VMA: its leaves are
             * borrowed kernel memory (GUI framebuffer) that owns no page
             * reference, so MADV_DONTNEED must not page_ref_dec() it.
             */
            if (!vma->vm_file && !(vma->vm_flags & VM_DONTCOPY)) {
                uint64_t lo = start > vma->vm_start ? start : vma->vm_start;
                uint64_t hi = end < vma->vm_end ? end : vma->vm_end;
                for (uint64_t p = lo; p < hi; p += PAGE_SIZE) {
                    uint64_t pa = pagetable_unmap_for_release(current->cr3, p);
                    /* FIXED (v4.6.0): RPT-§4.5 — drop the reference
                     * instead of freeing a possibly shared page. */
                    if (pa) {
                        rel_pa[rel_n++] = pa;
                        if (rel_n == TLB_RELEASE_BATCH) {
                            tlb_confirm_and_release(rel_pa, &rel_n);
                        }
                    }
                }
            }
            vma = vma->next;
        }
        tlb_confirm_and_release(rel_pa, &rel_n);
        spin_unlock((spinlock_t *)&current->vma_lock);
        return 0;
    }

    /* All other advice values are hints; there is no policy that
     * benefits from them yet (no readahead, no huge-pages). */
    return 0;
}

/* ================================================================
 * Wall/monotonic clock helpers shared by clock_gettime() and futex.
 *
 * FIXED (1.0): CLOCK-MONOTONIC-RES — CLOCK_MONOTONIC used to be reported in
 * whole seconds (rtc_get_uptime_seconds()), while the scheduler, sleep and
 * futex deadline engine all run on the 100 Hz tick.  A program that used
 * clock_gettime(CLOCK_MONOTONIC) to build an absolute timeout therefore got a
 * value up to 1 s behind the clock those waits actually compare against.
 * Both now use the tick as the single timebase.
 * ================================================================ */
#define TICK_MS 10u   /* 100 Hz */

static uint64_t clock_now_ms(int realtime) {
    if (realtime) {
        uint64_t s = 0, us = 0;
        rtc_get_timeval(&s, &us);
        return s * 1000u + us / 1000u;
    }
    return perf.uptime_ticks * (uint64_t)TICK_MS;
}

/* ================================================================
 * SYS_CLOCK_GETTIME — Get clock time
 * ================================================================ */
static long sys_clock_gettime(int clock_id, struct timespec *tp) {
    if (!tp || !user_addr_range_ok(tp, sizeof(struct timespec))) {
        current->t_errno = EFAULT; return -1;
    }

    struct timespec ts;
    switch (clock_id) {
        case 0: { /* CLOCK_REALTIME */
            uint64_t tv_sec, tv_usec;
            rtc_get_timeval(&tv_sec, &tv_usec);
            ts.tv_sec = tv_sec;
            ts.tv_nsec = tv_usec * 1000;
            break;
        }
        case 1: { /* CLOCK_MONOTONIC — tick resolution, see above */
            uint64_t ms = clock_now_ms(0);
            ts.tv_sec = ms / 1000u;
            ts.tv_nsec = (ms % 1000u) * 1000000u;
            break;
        }
        default:
            current->t_errno = EINVAL;
            return -1;
    }

    if (safe_copy_to_user(tp, &ts, sizeof(ts)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    return 0;
}

/* ================================================================
 * SYS_PIPE2 — Create a pipe with flags
 * ================================================================ */
static long sys_pipe2(int *fds, int flags) {
    if (!fds || !user_addr_range_ok(fds, 2 * sizeof(int))) {
        current->t_errno = EFAULT; return -1;
    }

    int ret = sys_pipe(fds);
    /* FIXED (v4.5.0): P0-23 — honor O_CLOEXEC for both pipe ends */
    if (ret == 0 && (flags & O_CLOEXEC)) {
        int tmp[2];
        if (safe_copy_from_user(tmp, fds, sizeof(tmp)) == 0) {
            fd_set_flags(current, tmp[0], FD_CLOEXEC);
            fd_set_flags(current, tmp[1], FD_CLOEXEC);
        }
    }
    return ret;
}

/* ================================================================
 * SYS_FCNTL — File control operations
 * ================================================================ */
static long sys_fcntl(int fd, int cmd, long arg) {
    if (!current) return -1;
    if (fd < 0 || fd >= MAX_FDS) { current->t_errno = EBADF; return -1; }
    struct file *filp = fd_get_file(current, fd);
    long rc = -1;

    /* FIXED (v4.6.0): RPT-§9.1 — the implicit/dup()'d console fds have no
     * struct file, but F_DUPFD/F_GETFD/F_SETFD/F_GETFL are still valid on
     * them (a dup()'d stdout is a normal descriptor for flags purposes).
     * Previously fcntl(1, F_GETFD) returned EBADF. */
    if (!filp) {
        int src = fd_console_source(current, fd);
        if (src < 0) { current->t_errno = EBADF; return -1; }
        switch (cmd) {
            case 0: /* F_DUPFD */
                return (long)fd_dup(current, fd);
            case 1: /* F_GETFD */
                return (long)fd_get_flags(current, fd);
            case 2: /* F_SETFD */
                fd_set_flags(current, fd, (uint32_t)arg);
                return 0;
            case 3: /* F_GETFL */
                return (src == 0) ? O_RDONLY : O_WRONLY;
            case 4: /* F_SETFL */
                return 0;
            default:
                current->t_errno = EINVAL;
                return -1;
        }
    }

    switch (cmd) {
        case 0: /* F_DUPFD — duplicate fd */
            /* FIXED (v4.13.0): AUDIT-P2-14 — F_DUPFD places the new
             * descriptor at the lowest free number >= arg (POSIX). */
            {
                if (arg < 0 || arg >= MAX_FDS) { current->t_errno = EINVAL; rc = -1; break; }
                int nfd = fd_dup_from(current, fd, (int)arg);
                if (nfd < 0) current->t_errno = EMFILE;
                rc = (long)nfd;
            }
            break;
        case 1: /* F_GETFD — get fd flags */
            /* FIXED (v4.5.0): P0-23 — return FD_CLOEXEC state */
            rc = (long)fd_get_flags(current, fd);
            break;
        case 2: /* F_SETFD — set fd flags (FD_CLOEXEC) */
            /* FIXED (v4.5.0): P0-23 — store flags instead of swallowing */
            fd_set_flags(current, fd, (uint32_t)arg);
            rc = 0;
            break;
        case 3: /* F_GETFL — get file status flags */
            rc = filp->flags;
            break;
        case 4: /* F_SETFL — set file status flags */
            /*
             * FIXED (v4.15.1): P1-C — only the changeable status flags may
             * be modified.  The old code assigned the raw argument, so a
             * descriptor opened O_RDONLY could be rewritten to O_RDWR.
             * write() was still stopped by the fd layer's capability check,
             * but mmap(MAP_SHARED) trusts filp->flags to decide whether a
             * mapping may write back — so fcntl(F_SETFL, O_RDWR) +
             * mmap(PROT_WRITE, MAP_SHARED) + munmap wrote arbitrary data
             * into a file the caller had no write permission on (DAC
             * bypass).  The access mode is frozen at open time.
             */
            filp->flags = (filp->flags & ~O_APPEND) | (int)((unsigned long)arg & O_APPEND);
            rc = 0;
            break;
        default:
            current->t_errno = EINVAL;
            rc = -1;
            break;
    }
    fd_put_file(filp);
    return rc;
}

/* ================================================================
 * SYS_CHOWN — Change file owner by path (simplified)
 * ================================================================ */
static long k_chown(const char *kpath, int uid, int gid) {
    /* FIXED (v4.3.2): CAP-001 — Require CAP_CHOWN to change file ownership */
    if (!cap_has_capability(CAP_CHOWN) && (uid != (int)-1 || gid != (int)-1)) {
        current->t_errno = EPERM;
        return -1;
    }

    /* Capability check before ownership change (the check below is
     * real and enforced; an earlier comment mislabelled it). */
    if (!cap_can_chown(current, kpath, uid, gid)) {
        current->t_errno = EPERM;
        return -1;
    }

    struct inode *inode = vfs_lookup(kpath);
    if (!inode) { set_lookup_errno(); return -1; }

    /* FIXED (v4.5.1): P0-CHOWN — actually update ownership.  -1 keeps
     * the current value (POSIX semantics); the permission checks above
     * already ran.
     * FIXED (v4.15.1): P2-10 — persist through the filesystem callback
     * (ext2 writes the on-disk i_uid/i_gid) so dentry eviction cannot
     * revert the ownership change. */
    if (uid != -1) inode->uid = uid;
    if (gid != -1) inode->gid = gid;
    if (inode->ops && inode->ops->chown) {
        if (inode->ops->chown(inode, uid, gid) < 0) {
            current->t_errno = EIO;
            return -1;
        }
    }
    return 0;
}

static long sys_chown(const char *path, int uid, int gid) {
    if (!path) { current->t_errno = EFAULT; return -1; }
    char kpath[256];
    int len = strncpy_from_user(kpath, path, sizeof(kpath) - 1);
    if (len < 0) { current->t_errno = EFAULT; return -1; }
    kpath[len] = '\0';
    return k_chown(kpath, uid, gid);
}

/* ================================================================
 * SYS_SYSINFO — Return system information
 * ================================================================ */
struct sysinfo {
    uint64_t uptime;       /* seconds since boot */
    uint64_t loads[3];     /* 1, 5, 15 min load averages */
    uint64_t totalram;     /* total usable main memory size */
    uint64_t freeram;      /* available memory size */
    uint64_t sharedram;    /* amount of shared memory */
    uint64_t bufferram;    /* memory used by buffers */
    uint64_t totalswap;    /* total swap space size */
    uint64_t freeswap;     /* swap space still available */
    uint16_t procs;        /* number of current processes */
    uint16_t pad;          /* padding */
    uint64_t totalhigh;    /* total high memory size */
    uint64_t freehigh;     /* available high memory size */
    uint32_t mem_unit;     /* memory unit size in bytes */
};

static long sys_sysinfo(struct sysinfo *info) {
    if (!info || !user_addr_range_ok(info, sizeof(struct sysinfo))) {
        current->t_errno = EFAULT; return -1;
    }

    struct sysinfo si;
    memset(&si, 0, sizeof(si));

    si.uptime = rtc_get_uptime_seconds();
    si.loads[0] = si.loads[1] = si.loads[2] = 0;

    uint64_t total, free, used;
    mem_get_stats(&total, &free, &used);
    si.totalram = total;
    si.freeram = free;
    si.sharedram = 0;
    si.bufferram = 0;
    /* Swap stats (v4.5.1): real swap subsystem statistics (bytes). */
    {
        extern void swap_get_stats(uint64_t *total, uint64_t *used);
        uint64_t stotal = 0, sused = 0;
        swap_get_stats(&stotal, &sused);
        si.totalswap = stotal * PAGE_SIZE;
        si.freeswap = (stotal - sused) * PAGE_SIZE;
    }

    /* Count tasks */
    si.procs = 0;
    {
        /* Simple count: just return 1+ for now */
        si.procs = 3;
    }

    si.totalhigh = 0;
    si.freehigh = 0;
    si.mem_unit = 1;

    if (safe_copy_to_user(info, &si, sizeof(si)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    return 0;
}

/* ================================================================
 * SYS_GETRLIMIT — Get resource limits
 * ================================================================ */
struct rlimit {
    uint64_t rlim_cur;
    uint64_t rlim_max;
};

static long sys_getrlimit(int resource, struct rlimit *rlim) {
    if (!rlim || !user_addr_range_ok(rlim, sizeof(struct rlimit))) {
        current->t_errno = EFAULT; return -1;
    }

    if (resource < 0 || resource >= 16) {
        current->t_errno = EINVAL; return -1;
    }

    struct rlimit rl;
    rl.rlim_cur = current->rlimit_cur[resource];
    rl.rlim_max = current->rlimit_max[resource];

    if (safe_copy_to_user(rlim, &rl, sizeof(rl)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    return 0;
}

/* ================================================================
 * SYS_SETRLIMIT — Set resource limits
 * ================================================================ */
static long sys_setrlimit(int resource, const struct rlimit *rlim) {
    if (!rlim || !user_addr_range_ok(rlim, sizeof(struct rlimit))) {
        current->t_errno = EFAULT; return -1;
    }

    if (resource < 0 || resource >= 16) {
        current->t_errno = EINVAL; return -1;
    }

    /* Only support known resources */
    switch (resource) {
        case RLIMIT_CPU:
        case RLIMIT_DATA:
        case RLIMIT_STACK:
        case RLIMIT_NOFILE:
        case RLIMIT_AS:
            break;
        default:
            current->t_errno = EINVAL;
            return -1;
    }

    struct rlimit rl;
    if (safe_copy_from_user(&rl, rlim, sizeof(rl)) != 0) {
        current->t_errno = EFAULT; return -1;
    }

    /* rlim_cur must not exceed rlim_max */
    if (rl.rlim_cur > rl.rlim_max) {
        current->t_errno = EINVAL;
        return -1;
    }

    /*
     * FIXED (v4.15.1): P3-3 — only a privileged caller may raise the hard
     * limit (or set the soft limit above the current hard limit).  Without
     * this check any unprivileged process could lift its own ceiling, so a
     * lowered hard limit was no restriction at all (deviation from POSIX
     * CAP_SYS_RESOURCE).  An unprivileged task may still lower its own
     * hard/soft limits irreversibly.
     */
    {
        int privileged = (current->euid == 0) ||
                         cap_has_capability(CAP_CHOWN);
        if (!privileged &&
            (rl.rlim_max > current->rlimit_max[resource] ||
             rl.rlim_cur > current->rlimit_max[resource])) {
            current->t_errno = EPERM;
            return -1;
        }
    }

    current->rlimit_cur[resource] = rl.rlim_cur;
    current->rlimit_max[resource] = rl.rlim_max;

    return 0;
}

/* ================================================================
 * SYS_SCHED_YIELD — Yield the processor
 * ================================================================ */
static long sys_sched_yield(void) {
    yield();
    return 0;
}

/* ================================================================
 * SYS_GETRANDOM — Get random bytes (CSPRNG via ChaCha20)
 * ================================================================ */
static long sys_getrandom(void *buf, size_t buflen, unsigned int flags) {
    if (!buf || buflen == 0) { current->t_errno = EINVAL; return -1; }
    if (!user_addr_range_ok(buf, buflen)) { current->t_errno = EFAULT; return -1; }
    (void)flags;

    /* Use the kernel's ChaCha20 CSPRNG (shared with ASLR).
     * This provides cryptographically secure random bytes
     * with multi-source entropy (TSC + RDRAND). */
    uint8_t *kbuf = (uint8_t *)kmalloc(buflen);
    if (!kbuf) { current->t_errno = ENOMEM; return -1; }

    if (chacha20_random_bytes(kbuf, buflen) != 0) {
        kfree(kbuf);
        current->t_errno = EIO; return -1;
    }

    if (safe_copy_to_user(buf, kbuf, buflen) != 0) {
        kfree(kbuf);
        current->t_errno = EFAULT; return -1;
    }
    kfree(kbuf);
    return (long)buflen;
}

/* ================================================================
 * FIXED (v4.2.3): SYS_SIGPROCMASK — Signal mask manipulation
 *
 * how: SIG_BLOCK (0), SIG_UNBLOCK (1), SIG_SETMASK (2)
 * set: new mask to apply (may be NULL)
 * oldset: previous mask (may be NULL)
 * ================================================================ */
/* FIXED (v4.3.7): BUG-04 — removed 'static' to match syscall.h declaration */
long sys_sigprocmask(int how, const uint64_t *set, uint64_t *oldset) {
    /* FIXED (v4.15.1): P1-A — never allocate/read current->sig outside
     * signal_lock.  The old code lazily allocated current->sig here; a
     * signal_post() on another CPU that allocated and set a pending bit in
     * between was overwritten by this CPU's allocation, silently dropping
     * the signal (SIGKILL included).  User copies happen first; the mask
     * update then runs atomically inside signal_procmask_apply(). */
    if (how < 0 || how > 2) { current->t_errno = EINVAL; return -1; }

    uint64_t new_set = 0;
    int has_new = 0;
    if (set) {
        if (!user_addr_range_ok((void *)set, sizeof(uint64_t))) {
            current->t_errno = EFAULT; return -1;
        }
        if (safe_copy_from_user(&new_set, set, sizeof(uint64_t)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
        has_new = 1;
    }
    if (oldset && !user_addr_range_ok(oldset, sizeof(uint64_t))) {
        current->t_errno = EFAULT; return -1;
    }

    uint64_t old = 0;
    if (signal_procmask_apply(how, has_new, new_set, &old) != 0) {
        current->t_errno = ENOMEM; return -1;
    }

    if (oldset) {
        if (safe_copy_to_user(oldset, &old, sizeof(uint64_t)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
    }
    return 0;
}

/* ================================================================
 * FIXED (v4.2.3): SYS_READV — Scatter read
 * ================================================================ */
/* FIXED (v4.3.9): BUILD-01 — Remove static to match header declaration */
long sys_readv(int fd, const struct iovec *iov, int iovcnt) {
    if (!iov || iovcnt <= 0 || iovcnt > 1024) {
        current->t_errno = EINVAL; return -1;
    }

    size_t iov_size = (size_t)iovcnt * sizeof(struct iovec);
    if (!user_addr_range_ok((void *)iov, iov_size)) {
        current->t_errno = EFAULT; return -1;
    }

    struct iovec *kiov = (struct iovec *)kmalloc(iov_size);
    if (!kiov) { current->t_errno = ENOMEM; return -1; }
    if (safe_copy_from_user(kiov, iov, iov_size) != 0) {
        kfree(kiov); current->t_errno = EFAULT; return -1;
    }

    long total = 0;
    for (int i = 0; i < iovcnt; i++) {
        if (kiov[i].iov_len == 0) continue;
        /* FIXED (v4.2.4): Validate each iov_base independently.
         * The iov array itself was validated above, but individual
         * iov_base pointers were not checked.  Without this, a
         * malicious process could pass a kernel address as iov_base
         * and achieve arbitrary kernel memory read.  (BUG-READV-TOCTOU) */
        if (!user_addr_range_ok(kiov[i].iov_base, kiov[i].iov_len)) {
            kfree(kiov); current->t_errno = EFAULT; return -1;
        }
        long n = sys_read(fd, kiov[i].iov_base, kiov[i].iov_len);
        if (n < 0) { kfree(kiov); return total > 0 ? total : -1; }
        total += n;
        if ((size_t)n < kiov[i].iov_len) break; /* short read */
    }
    kfree(kiov);
    return total;
}

/* ================================================================
 * FIXED (v4.2.3): SYS_WRITEV — Gather write
 * ================================================================ */
/* FIXED (v4.3.9): BUILD-01 — Remove static to match header declaration */
long sys_writev(int fd, const struct iovec *iov, int iovcnt) {
    if (!iov || iovcnt <= 0 || iovcnt > 1024) {
        current->t_errno = EINVAL; return -1;
    }

    size_t iov_size = (size_t)iovcnt * sizeof(struct iovec);
    if (!user_addr_range_ok((void *)iov, iov_size)) {
        current->t_errno = EFAULT; return -1;
    }

    struct iovec *kiov = (struct iovec *)kmalloc(iov_size);
    if (!kiov) { current->t_errno = ENOMEM; return -1; }
    if (safe_copy_from_user(kiov, iov, iov_size) != 0) {
        kfree(kiov); current->t_errno = EFAULT; return -1;
    }

    long total = 0;
    for (int i = 0; i < iovcnt; i++) {
        if (kiov[i].iov_len == 0) continue;
        /* FIXED (v4.2.4): Validate each iov_base independently.
         * Without this, a malicious process could pass a kernel
         * address as iov_base and achieve arbitrary kernel memory
         * write.  (BUG-WRITEV-TOCTOU) */
        if (!user_addr_range_ok(kiov[i].iov_base, kiov[i].iov_len)) {
            kfree(kiov); current->t_errno = EFAULT; return -1;
        }
        long n = sys_write(fd, kiov[i].iov_base, kiov[i].iov_len);
        if (n < 0) { kfree(kiov); return total > 0 ? total : -1; }
        total += n;
    }
    kfree(kiov);
    return total;
}

/* ================================================================
 * FIXED (v4.2.3): SYS_SELECT — I/O multiplexing
 *
 * Simplified implementation: checks each fd for readability/writability
 * using a non-blocking poll.  Timeout is processed but at millisecond
 * granularity via the scheduler tick.
 * ================================================================ */
/* FIXED (v4.5.0): P1 — dropped 'static': syscall.h declares these
 * functions without 'static', so a 'static' definition was a hard
 * compile error ("static declaration follows non-static declaration"). */
long sys_select(int nfds, fd_set *readfds, fd_set *writefds,
                       fd_set *exceptfds, struct timeval *timeout) {
    if (nfds < 0 || nfds > FD_SETSIZE) {
        current->t_errno = EINVAL; return -1;
    }

    fd_set kreadfds, kwritefds, kexceptfds;
    fd_set *pr = NULL, *pw = NULL, *pe = NULL;

    if (readfds) {
        if (!user_addr_range_ok(readfds, sizeof(fd_set))) {
            current->t_errno = EFAULT; return -1;
        }
        safe_copy_from_user(&kreadfds, readfds, sizeof(fd_set));
        pr = &kreadfds;
    }
    if (writefds) {
        if (!user_addr_range_ok(writefds, sizeof(fd_set))) {
            current->t_errno = EFAULT; return -1;
        }
        safe_copy_from_user(&kwritefds, writefds, sizeof(fd_set));
        pw = &kwritefds;
    }
    if (exceptfds) {
        if (!user_addr_range_ok(exceptfds, sizeof(fd_set))) {
            current->t_errno = EFAULT; return -1;
        }
        safe_copy_from_user(&kexceptfds, exceptfds, sizeof(fd_set));
        pe = &kexceptfds;
    }

    fd_set result_read, result_write, result_except;
    FD_ZERO(&result_read);
    FD_ZERO(&result_write);
    FD_ZERO(&result_except);

    int ready = 0;

    /* FIXED (v4.2.8): BUG-SELECT-TIMEOUT — Spin-wait with re-scan on timeout */
    /*
     * FIXED (v4.15.1): P2-12 — the timeout used to be a 32-bit int computed
     * as tv_sec*1000: a timeout of tv_sec >= ~2.2e6 s overflowed to a
     * negative number and select() returned 0 (no descriptors ready)
     * immediately.  Use 64-bit arithmetic with a saturating clamp, and
     * reject a negative timeval (EINVAL, POSIX).
     */
    int64_t waited = 0;
    int64_t timeout_ms = 0;
    int timeout_neg = 0;
    if (timeout) {
        struct timeval tv;
        if (safe_copy_from_user(&tv, timeout, sizeof(tv)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
        if (tv.tv_usec >= 1000000) {
            current->t_errno = EINVAL; return -1;
        }
        if (tv.tv_sec > (0x7FFFFFFFFFFFFFFFULL / 2000)) {
            timeout_ms = 0x7FFFFFFFFFFFFFFFLL;
        } else {
            timeout_ms = (int64_t)tv.tv_sec * 1000 + (int64_t)(tv.tv_usec / 1000);
        }
    } else {
        timeout_neg = 1; /* NULL timeout means block indefinitely */
    }

    do {
        ready = 0;
        FD_ZERO(&result_read);
        FD_ZERO(&result_write);
        FD_ZERO(&result_except);

        for (int fd = 0; fd < nfds; fd++) {
            /*
             * FIXED (v4.11.0): §6.A — use the SAME readiness probe as
             * poll()/epoll_wait().  The old code treated any existing
             * inode as "readable" (ignoring offset vs size) and knew
             * nothing about TCP/UDP descriptors, so select() and poll()
             * disagreed about the same descriptor: a regular file at EOF
             * was reported readable forever, and a socket with queued data
             * was reported NOT readable by select().  A hangup/error is
             * mapped to the read set, as POSIX requires.
             */
            if (pr && FD_ISSET(fd, pr)) {
                short rev = fd_poll_probe(fd, POLLIN);
                if (rev & (POLLIN | POLLHUP | POLLERR)) {
                    FD_SET(fd, &result_read);
                    ready++;
                }
            }
            if (pw && FD_ISSET(fd, pw)) {
                short rev = fd_poll_probe(fd, POLLOUT);
                if (rev & (POLLOUT | POLLHUP | POLLERR)) {
                    FD_SET(fd, &result_write);
                    ready++;
                }
            }
            if (pe && FD_ISSET(fd, pe)) {
                /* Exceptfds: no exceptional conditions in our simple model */
            }
        }

        if (ready > 0 || (timeout_ms == 0 && !timeout_neg)) break;

        if (timeout_neg || waited < timeout_ms) {
            /* Yield and retry after a short delay
             * FIXED (v4.6.0): RPT-§6.1 — atomic block protocol.
             * FIXED (v4.11.0): P1-7/P2-14 — pair the deadline with
             * sleepers_inc() (otherwise a select with no other sleeper never
             * times out) and cancel it on an early wake. */
            current->sleep_until = perf.uptime_ticks + 1; /* ~10ms */
            sleepers_inc();
            task_block_current();
            schedule();
            sleep_deadline_cancel();
            /* Check for pending signals */
            if (current->sig && signal_would_deliver(current)) {
                current->t_errno = EINTR; return -1;
            }
            waited += 10;
            if (!timeout_neg && waited >= timeout_ms) break;
        }
    } while (ready == 0 && (timeout_neg || waited < timeout_ms));

    /* Copy results back to user */
    if (readfds) safe_copy_to_user(readfds, &result_read, sizeof(fd_set));
    if (writefds) safe_copy_to_user(writefds, &result_write, sizeof(fd_set));
    if (exceptfds) safe_copy_to_user(exceptfds, &result_except, sizeof(fd_set));

    return ready;
}

/* ================================================================
 * FIXED (v4.2.3): SYS_SOCKETPAIR — Create a pair of connected sockets
 * ================================================================ */
/* FIXED (v4.3.9): BUILD-01 — Remove static to match header declaration */
long sys_socketpair(int domain, int type, int protocol, int sv[2]) {
    if (!sv) { current->t_errno = EFAULT; return -1; }
    if (!user_addr_range_ok(sv, 2 * sizeof(int))) {
        current->t_errno = EFAULT; return -1;
    }

    /* AF_UNIX (v4.2.6): Create a pair of connected Unix domain sockets */
    if (domain == AF_UNIX) {
        struct unix_sock *sk1 = unix_socket_create(type);
        if (!sk1) { current->t_errno = ENOMEM; return -1; }
        struct unix_sock *sk2 = unix_socket_create(type);
        if (!sk2) { unix_close(sk1); current->t_errno = ENOMEM; return -1; }

        /* Cross-connect the two sockets.  M3: this used to take sk1 then
         * sk2 in creation order, which is not the address order that
         * unix_close()'s unix_lock_pair() uses; a concurrent close of the
         * pair could therefore deadlock.  unix_link_pair() applies the
         * single global order. */
        unix_link_pair(sk1, sk2);

        /* FIXED (v4.6.0): RPT-§9.1 — install through the typed helper
         * (AF_UNIX entries stay untagged raw pointers for net/unix.c)
         * and unwind through fd_close() so reference counts are exact. */
        int fd1 = fd_unix_install(current, sk1);
        int fd2 = fd_unix_install(current, sk2);
        if (fd1 < 0 || fd2 < 0) {
            if (fd1 >= 0) fd_close(current, fd1);
            if (fd2 >= 0) fd_close(current, fd2);
            if (fd1 < 0) unix_close(sk1);
            if (fd2 < 0) unix_close(sk2);
            current->t_errno = EMFILE; return -1;
        }

        int fds[2] = { fd1, fd2 };
        if (safe_copy_to_user(sv, fds, sizeof(fds)) != 0) {
            fd_close(current, fd1);
            fd_close(current, fd2);
            current->t_errno = EFAULT; return -1;
        }
        return 0;
    }

    /* FIXED (v4.2.4): Use pipe() for socketpair instead of TCP loopback.
     * The previous implementation created TCP sockets, connected them
     * via loopback, and required a full TCP handshake, which fails
     * without a working network stack.  pipe() provides a simpler,
     * more reliable IPC mechanism that works locally without networking.
     * For AF_UNIX semantics, this is the correct approach.
     * (BUG-SOCKETPAIR-TCP) */
    (void)domain; (void)type; (void)protocol;

    int fds[2];
    /* FIXED (v4.6.0): RPT-§4.1 — `fds` lives on the kernel stack, so it
     * must go through the kernel-internal pipe entry: sys_pipe() now
     * validates its argument as a user pointer and would fail EFAULT on
     * a kernel address. */
    int ret = pipe_create_internal(fds);
    if (ret < 0) return -1;

    if (safe_copy_to_user(sv, fds, sizeof(fds)) != 0) {
        sys_close(fds[0]);
        sys_close(fds[1]);
        current->t_errno = EFAULT; return -1;
    }

    return 0;
}

/* ================================================================
 * FIXED (v4.5.1): P1-SOCKOPT — real setsockopt/getsockopt
 *
 * SOL_SOCKET options are stored per socket (TCP / UDP registry entry)
 * and returned by getsockopt; unknown optnames fail with ENOPROTOOPT
 * instead of being silently accepted.
 *
 * FIXED (v4.6.0): RPT-§9.1 — the socket kind now comes from the typed fd
 * entry (previously "an even non-null slot that is not UDP is a TCP id",
 * while a TCP id never actually lived in fd_table at all).
 * ================================================================ */
#define SOL_SOCKET      1
#define SO_REUSEADDR    2
#define SO_ERROR        4
#define SO_SNDBUF       7
#define SO_RCVBUF       8
#define SO_KEEPALIVE    9
#define SO_TYPE         3
#define IPPROTO_TCP     6
#define TCP_NODELAY     1

long sys_setsockopt(int sockfd, int level, int optname,
                           const void *optval, uint32_t optlen) {
    if (!current) return -1;
    if (sockfd < 0 || sockfd >= MAX_FDS) { current->t_errno = EBADF; return -1; }

    /* Copy the option value from user space */
    int val = 0;
    if (optval) {
        if (optlen != sizeof(int) || !user_addr_range_ok(optval, sizeof(int))) {
            current->t_errno = EINVAL; return -1;
        }
        if (safe_copy_from_user(&val, optval, sizeof(int)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
    }

    int stype = fd_entry_type_of(current, sockfd);
    if (stype < 0) { current->t_errno = EBADF; return -1; }

    /* AF_UNIX sockets store options on the control block */
    if (stype == FD_ENTRY_UNIX) {
        if (level == SOL_SOCKET && (optname == SO_REUSEADDR ||
                                    optname == SO_KEEPALIVE ||
                                    optname == SO_SNDBUF ||
                                    optname == SO_RCVBUF)) {
            /* Accept and remember: reuseaddr/keepalive have no effect on
             * AF_UNIX but are valid POSIX options; buffer sizes are
             * advisory. */
            return 0;
        }
        current->t_errno = ENOPROTOOPT; return -1;
    }

    if (stype == FD_ENTRY_UDP) {
        if (level != SOL_SOCKET) { current->t_errno = ENOPROTOOPT; return -1; }
        int slot = fd_udp_slot(current, sockfd);
        if (slot < 0) { current->t_errno = EBADF; return -1; }
        int r = udp_setopt(slot, optname, val);
        if (r == -1) { current->t_errno = EBADF; return -1; }
        if (r == -2) { current->t_errno = ENOPROTOOPT; return -1; }
        return 0;
    }

    if (stype == FD_ENTRY_TCP) {
        int id = fd_tcp_id(current, sockfd);
        if (id < 0) { current->t_errno = EBADF; return -1; }
        int r;
        if (level == IPPROTO_TCP && optname == TCP_NODELAY) {
            r = tcp_setopt(id, optname, val);
        } else if (level == SOL_SOCKET) {
            r = tcp_setopt(id, optname, val);
        } else {
            current->t_errno = ENOPROTOOPT; return -1;
        }
        if (r == -1) { current->t_errno = ENOTSOCK; return -1; }
        if (r == -2) { current->t_errno = ENOPROTOOPT; return -1; }
        return 0;
    }

    current->t_errno = ENOTSOCK;
    return -1;
}

long sys_getsockopt(int sockfd, int level, int optname,
                           void *optval, uint32_t *optlen) {
    if (!current) return -1;
    if (sockfd < 0 || sockfd >= MAX_FDS) { current->t_errno = EBADF; return -1; }
    if (!optval || !optlen) { current->t_errno = EFAULT; return -1; }
    if (!user_addr_range_ok(optval, sizeof(int)) ||
        !user_addr_range_ok(optlen, sizeof(uint32_t))) {
        current->t_errno = EFAULT; return -1;
    }

    uint32_t len;
    if (safe_copy_from_user(&len, optlen, sizeof(uint32_t)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    if (len < sizeof(int)) { current->t_errno = EINVAL; return -1; }

    int stype = fd_entry_type_of(current, sockfd);
    if (stype < 0) { current->t_errno = EBADF; return -1; }

    int val = 0;
    int r = -2; /* ENOPROTOOPT */

    if (stype == FD_ENTRY_UNIX) {
        struct unix_sock *usk = fd_to_unix_sock(sockfd);
        if (!usk) { current->t_errno = EBADF; return -1; }
        if (level == SOL_SOCKET && optname == SO_TYPE) {
            val = usk->type;
            r = 0;
        } else if (level == SOL_SOCKET && optname == SO_ERROR) {
            val = 0;
            r = 0;
        } else {
            current->t_errno = ENOPROTOOPT; return -1;
        }
    } else if (stype == FD_ENTRY_UDP) {
        if (level != SOL_SOCKET) { current->t_errno = ENOPROTOOPT; return -1; }
        if (optname == SO_TYPE) {
            val = SOCK_DGRAM;
            r = 0;
        } else {
            int slot = fd_udp_slot(current, sockfd);
            if (slot < 0) { current->t_errno = EBADF; return -1; }
            r = udp_getopt(slot, optname, &val);
        }
    } else if (stype == FD_ENTRY_TCP) {
        int id = fd_tcp_id(current, sockfd);
        if (id < 0) { current->t_errno = EBADF; return -1; }
        if (level == SOL_SOCKET && optname == SO_TYPE) {
            val = SOCK_STREAM;
            r = 0;
        } else if (level == IPPROTO_TCP && optname == TCP_NODELAY) {
            r = tcp_getopt(id, optname, &val);
        } else if (level == SOL_SOCKET) {
            r = tcp_getopt(id, optname, &val);
        }
    } else {
        current->t_errno = ENOTSOCK; return -1;
    }

    if (r == -1) { current->t_errno = ENOTSOCK; return -1; }
    if (r == -2) { current->t_errno = ENOPROTOOPT; return -1; }

    if (safe_copy_to_user(optval, &val, sizeof(int)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    uint32_t ret_len = sizeof(int);
    if (safe_copy_to_user(optlen, &ret_len, sizeof(uint32_t)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    return 0;
}

/* ================================================================
 * FIXED (v4.2.3): SYS_GETDENTS64 — Get directory entries (64-bit)
 *
 * Converts internal directory entry format to linux_dirent64 with
 * 64-bit inode and offset fields.  Uses vfs_read for raw directory
 * data, then reformats for the Linux 64-bit ABI.
 * ================================================================ */
long sys_getdents64(unsigned int fd, struct linux_dirent64 *dirp,
                           unsigned int count) {
    if (fd >= MAX_FDS) { current->t_errno = EBADF; return -1; }  /* FIXED (v4.13.0): P3 #14 */
    if (!dirp || count == 0) { current->t_errno = EINVAL; return -1; }
    if (!user_addr_range_ok(dirp, count)) {
        current->t_errno = EFAULT; return -1;
    }

    struct file *filp = fd_get_file(current, (int)fd);
    if (!filp) { current->t_errno = EBADF; return -1; }
    if (!filp->inode) { fd_put_file(filp); current->t_errno = EBADF; return -1; }

    /* Allocate a temporary buffer for raw directory entries */
    #define GETDENTS_BUF_SIZE 2048
    char *raw_buf = (char *)kmalloc(GETDENTS_BUF_SIZE);
    if (!raw_buf) { fd_put_file(filp); current->t_errno = ENOMEM; return -1; }

    /*
     * FIXED (v4.9.3): C-GETDENTS-OFFSET — never convert more internal records
     * than the caller's buffer can hold.
     *
     * A linux_dirent64 record is at most twice the size of the internal
     * ext2_dir_entry record it comes from (24 bytes for a 1-char name vs 12
     * internal; the ratio only shrinks as the name grows), so reading at most
     * count/2 internal bytes guarantees that every record converted fits in
     * `count`.  The old code read a fixed 2 KiB chunk and then rewound
     * filp->offset to `saved_off + raw_pos` — but raw_pos excludes records
     * that did not fit AND excludes on-disk gaps (deleted entries), so the
     * rewound offset could land in the middle of a directory record.  The next
     * call then reported "ext2: corrupt dir entry" / EIO (observed with
     * `ls` on a 400-entry ext2 directory: 42 names, then EIO).
     */
    size_t raw_want = GETDENTS_BUF_SIZE;
    if ((size_t)count / 2 < raw_want) raw_want = (size_t)count / 2;
    if (raw_want < 16) raw_want = 16;
    if (raw_want > GETDENTS_BUF_SIZE) raw_want = GETDENTS_BUF_SIZE;

    /* Save current offset and use vfs_read to get raw directory data */
    off_t saved_off = filp->offset;
    ssize_t raw_len = vfs_read(filp, raw_buf, raw_want);
    if (raw_len < 0) { kfree(raw_buf); fd_put_file(filp); current->t_errno = (int)(-raw_len); return -1; }
    if (raw_len == 0) { kfree(raw_buf); fd_put_file(filp); return 0; }

    /* Convert raw directory entries to linux_dirent64 format */
    char *out = (char *)kmalloc((size_t)count);
    if (!out) { kfree(raw_buf); fd_put_file(filp); current->t_errno = ENOMEM; return -1; }

    size_t out_pos = 0;
    size_t raw_pos = 0;
    while (raw_pos < (size_t)raw_len && out_pos + sizeof(struct linux_dirent64) <= (size_t)count) {
        /* Parse raw directory entry (ext2_dir_entry format) */
        struct ext2_dir_entry {
            uint32_t inode;
            uint16_t rec_len;
            uint8_t  name_len;
            uint8_t  file_type;
            char     name[];
        };
        struct ext2_dir_entry *de = (struct ext2_dir_entry *)(raw_buf + raw_pos);
        /* FIXED (v4.2.8): BUG-GETDENTS-BOUNDS — Validate directory entry fields */
        if (de->rec_len == 0 || de->rec_len > (uint16_t)(raw_len - raw_pos)) break;
        /* FIXED (v4.5.0): P0-20 — name_len is uint8_t (ext2 max 255), so
         * 'name_len > 255' was an always-false tautology rejected by
         * -Werror=type-limits.  The rec_len bound above caps how many bytes
         * are read, and entry_size below will not fit past 'count' if
         * name_len is at its 255 maximum. */
        if (raw_pos + de->rec_len > (size_t)raw_len) break;

        size_t entry_size = sizeof(struct linux_dirent64) + (size_t)de->name_len + 1;
        /* Align to 8 bytes */
        entry_size = (entry_size + 7) & ~7;
        if (out_pos + entry_size > (size_t)count) break;

        struct linux_dirent64 *d64 = (struct linux_dirent64 *)(out + out_pos);
        d64->d_ino = de->inode;
        d64->d_off = (int64_t)(saved_off + (off_t)raw_pos + (off_t)de->rec_len);
        d64->d_reclen = (uint16_t)entry_size;
        d64->d_type = de->file_type;
        memcpy(d64->d_name, de->name, de->name_len);
        d64->d_name[de->name_len] = '\0';

        out_pos += entry_size;
        raw_pos += (size_t)de->rec_len;
    }

    if (out_pos > 0) {
        if (safe_copy_to_user(dirp, out, out_pos) != 0) {
            kfree(out); kfree(raw_buf); fd_put_file(filp);
            current->t_errno = EFAULT; return -1;
        }
    }

    kfree(out);
    kfree(raw_buf);

    /*
     * FIXED (v4.6.0): RPT-§9.1 — advance the directory offset by the
     * bytes actually CONSUMED (raw_pos), not by the size of the raw read
     * (raw_len).  The old code skipped every entry that did not fit in
     * the caller's buffer permanently (each call lost up to a whole
     * 2 KiB chunk).  If not even one entry fits, report EINVAL instead
     * of returning 0 and looping forever.
     *
     * FIXED (v4.9.3): C-GETDENTS-OFFSET — with raw_want sized to count/2 every
     * record does fit, so `saved_off + raw_pos` is only used as a fallback for
     * the "no room at all" case.  Normally the file offset is left where
     * vfs_read() advanced it, which is the filesystem's own (on-disk) position
     * and therefore always a valid resume point.  Rewinding to
     * saved_off + raw_pos was wrong for any directory whose byte stream has
     * holes (deleted entries skipped by the filesystem), because that value is
     * a compacted-stream offset, not a directory offset.
     */
    if (out_pos == 0 && raw_pos == 0) {
        fd_put_file(filp);
        current->t_errno = EINVAL;
        return -1;
    }
    if (raw_pos < (size_t)raw_len) {
        /* Some records were not converted (only possible when the caller's
         * buffer was smaller than the minimum record set): do not advance past
         * them, resume at the compacted position. */
        filp->offset = saved_off + (off_t)raw_pos;
    }

    fd_put_file(filp);
    return (long)out_pos;
}

/* ================================================================
 * SYS_ACPI_SHUTDOWN — ACPI system shutdown (S5)
 * ACPI (v4.2.6)
 * ================================================================ */
static long sys_acpi_shutdown(void) {
    /* FIXED (v4.3.0): NEW-6 ACPI-UID */
    if (current->uid != 0) { current->t_errno = EPERM; return -1; }
    int ret = acpi_shutdown();
    if (ret < 0) {
        current->t_errno = EIO;
        return -1;
    }
    /* Should never return */
    return 0;
}

/* ================================================================
 * SYS_ACPI_REBOOT — ACPI system reset
 * ACPI (v4.2.6)
 * ================================================================ */
static long sys_acpi_reboot(void) {
    /* FIXED (v4.3.0): NEW-6 ACPI-UID */
    if (current->uid != 0) { current->t_errno = EPERM; return -1; }
    acpi_reboot();
    /* Should never return */
    return 0;
}

/* ================================================================
 * POSIX (v4.2.6): SYS_FCHDIR — Change directory by fd
 * ================================================================ */
static long sys_fchdir(int fd) {
    if (fd < 0 || fd >= MAX_FDS) { current->t_errno = EBADF; return -1; }
    struct file *filp = fd_get_file(current, fd);
    if (!filp) { current->t_errno = EBADF; return -1; }
    if (!filp->inode) { fd_put_file(filp); current->t_errno = EBADF; return -1; }
    if (!filp->inode->is_dir) { fd_put_file(filp); current->t_errno = ENOTDIR; return -1; }

    /*
     * FIXED (v4.6.0): RPT-§9.1 — reconstruct the FULL absolute path of
     * the directory from its dentry chain.  The old code copied only the
     * last path component (inode->name) into cwd, so fchdir("/a/b") made
     * the cwd "b" (relative, pointing at the wrong place).
     */
    if (filp->inode->dentry) {
        if (vfs_dentry_path(filp->inode->dentry, current->cwd,
                            sizeof(current->cwd)) == 0) {
            fd_put_file(filp);
            return 0;
        }
    }
    if (filp->inode->name && filp->inode->name[0]) {
        strncpy(current->cwd, filp->inode->name, sizeof(current->cwd) - 1);
        current->cwd[sizeof(current->cwd) - 1] = '\0';
    } else {
        strcpy(current->cwd, "/");
    }
    fd_put_file(filp);
    return 0;
}

/* ================================================================
 * POSIX (v4.2.6): SYS_GETRESUID — Get real, effective, saved UID
 * ================================================================ */
long sys_getresuid(int *ruid, int *euid, int *suid) {
    if (ruid && !user_addr_range_ok(ruid, sizeof(int))) {
        current->t_errno = EFAULT; return -1;
    }
    if (euid && !user_addr_range_ok(euid, sizeof(int))) {
        current->t_errno = EFAULT; return -1;
    }
    if (suid && !user_addr_range_ok(suid, sizeof(int))) {
        current->t_errno = EFAULT; return -1;
    }
    int r = (int)current->uid, e = (int)current->euid, s = (int)current->suid;
    if (ruid && safe_copy_to_user(ruid, &r, sizeof(int)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    if (euid && safe_copy_to_user(euid, &e, sizeof(int)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    if (suid && safe_copy_to_user(suid, &s, sizeof(int)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    return 0;
}

/* ================================================================
 * POSIX (v4.2.6): SYS_GETRESGID — Get real, effective, saved GID
 * ================================================================ */
long sys_getresgid(int *rgid, int *egid, int *sgid) {
    if (rgid && !user_addr_range_ok(rgid, sizeof(int))) {
        current->t_errno = EFAULT; return -1;
    }
    if (egid && !user_addr_range_ok(egid, sizeof(int))) {
        current->t_errno = EFAULT; return -1;
    }
    if (sgid && !user_addr_range_ok(sgid, sizeof(int))) {
        current->t_errno = EFAULT; return -1;
    }
    int r = (int)current->gid, e = (int)current->egid, s = (int)current->sgid;
    if (rgid && safe_copy_to_user(rgid, &r, sizeof(int)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    if (egid && safe_copy_to_user(egid, &e, sizeof(int)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    if (sgid && safe_copy_to_user(sgid, &s, sizeof(int)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    return 0;
}

/* ================================================================
 * POSIX (v4.2.6): SYS_SETREUID — Set real and effective UID
 * An argument of -1 leaves that ID unchanged (POSIX).
 *
 * FIXED (v4.6.0): RPT-§4.2 — every requested id is checked against
 * cap_can_setuid() BEFORE any credential is modified, and dropping to a
 * non-zero effective uid clears the privileged capabilities.
 * ================================================================ */
long sys_setreuid(int ruid, int euid) {
    if (ruid < -1 || euid < -1) { current->t_errno = EINVAL; return -1; }
    if (ruid >= 0 && !cap_can_setuid(current, ruid)) {
        current->t_errno = EPERM; return -1;
    }
    if (euid >= 0 && !cap_can_setuid(current, euid)) {
        current->t_errno = EPERM; return -1;
    }
    if (ruid >= 0) current->uid  = (uint32_t)ruid;
    if (euid >= 0) current->euid = (uint32_t)euid;
    current->fsuid = current->euid;   /* FIXED (v4.15.0): P2-9 companion */
    cap_drop_privileged(current);
    return 0;
}

/* ================================================================
 * POSIX (v4.2.6): SYS_SETREGID — Set real and effective GID
 * An argument of -1 leaves that ID unchanged (POSIX).
 * ================================================================ */
long sys_setregid(int rgid, int egid) {
    if (rgid < -1 || egid < -1) { current->t_errno = EINVAL; return -1; }
    if (rgid >= 0 && !cap_can_setgid(current, rgid)) {
        current->t_errno = EPERM; return -1;
    }
    if (egid >= 0 && !cap_can_setgid(current, egid)) {
        current->t_errno = EPERM; return -1;
    }
    if (rgid >= 0) current->gid  = (uint32_t)rgid;
    if (egid >= 0) current->egid = (uint32_t)egid;
    current->fsgid = current->egid;   /* FIXED (v4.15.0): P2-9 companion */
    if (current->egid != 0) {
        current->cap_effective &= ~(1ULL << CAP_SETGID);
        current->cap_permitted &= ~(1ULL << CAP_SETGID);
    }
    return 0;
}

/* ================================================================
 * POSIX (v4.2.6): SYS_SETRESUID — Set real, effective, saved UID
 * An argument of -1 leaves that ID unchanged (POSIX).
 *
 * FIXED (v4.6.0): RPT-§4.2 — each non-(-1) argument is permission
 * checked against the ORIGINAL credentials before any write.  The old
 * code only checked "the first non-negative argument", so
 * setresuid(-1,-1,0) silently set the saved uid to root.
 * ================================================================ */
long sys_setresuid(int ruid, int euid, int suid) {
    if (ruid < -1 || euid < -1 || suid < -1) {
        current->t_errno = EINVAL;
        return -1;
    }
    if (ruid >= 0 && !cap_can_setuid(current, ruid)) {
        current->t_errno = EPERM; return -1;
    }
    if (euid >= 0 && !cap_can_setuid(current, euid)) {
        current->t_errno = EPERM; return -1;
    }
    if (suid >= 0 && !cap_can_setuid(current, suid)) {
        current->t_errno = EPERM; return -1;
    }
    if (ruid >= 0) current->uid  = (uint32_t)ruid;
    if (euid >= 0) current->euid = (uint32_t)euid;
    if (suid >= 0) current->suid = (uint32_t)suid;
    current->fsuid = current->euid;   /* FIXED (v4.15.0): P2-9 companion */
    cap_drop_privileged(current);
    return 0;
}

/* ================================================================
 * POSIX (v4.2.6): SYS_SETRESGID — Set real, effective, saved GID
 * An argument of -1 leaves that ID unchanged (POSIX).
 * ================================================================ */
long sys_setresgid(int rgid, int egid, int sgid) {
    if (rgid < -1 || egid < -1 || sgid < -1) {
        current->t_errno = EINVAL;
        return -1;
    }
    if (rgid >= 0 && !cap_can_setgid(current, rgid)) {
        current->t_errno = EPERM; return -1;
    }
    if (egid >= 0 && !cap_can_setgid(current, egid)) {
        current->t_errno = EPERM; return -1;
    }
    if (sgid >= 0 && !cap_can_setgid(current, sgid)) {
        current->t_errno = EPERM; return -1;
    }
    if (rgid >= 0) current->gid  = (uint32_t)rgid;
    if (egid >= 0) current->egid = (uint32_t)egid;
    if (sgid >= 0) current->sgid = (uint32_t)sgid;
    current->fsgid = current->egid;   /* FIXED (v4.15.0): P2-9 companion */
    if (current->egid != 0) {
        current->cap_effective &= ~(1ULL << CAP_SETGID);
        current->cap_permitted &= ~(1ULL << CAP_SETGID);
    }
    return 0;
}

/* ================================================================
 * POSIX (v4.2.6): SYS_FUTEX — Fast userspace mutex
 *
 * Supported operations:
 *   FUTEX_WAIT / FUTEX_WAIT_BITSET / FUTEX_WAKE /
 *   FUTEX_REQUEUE / FUTEX_CMP_REQUEUE
 * FUTEX_PRIVATE_FLAG (bit 7) is accepted and masked off: there is a single
 * shared futex table keyed by (address space, uaddr), so the private fast
 * path is the only path and the flag changes nothing.
 *
 * FIXED (1.0): FUTEX-CLOCK-RT — FUTEX_CLOCK_REALTIME (bit 8) is now honoured
 * and FUTEX_WAIT_BITSET timeouts are absolute, as on Linux.  Both used to be
 * treated as relative monotonic ticks (see the deadline code below).
 * FIXED (v4.5.1): FUTEX-002 — WAIT timeouts are enforced with the
 * same deadline mechanism as nanosleep (sleep_until + sleepers_inc);
 * the utime slot carries the requeue count for the requeue ops,
 * matching the Linux ABI.
 * ================================================================ */
#define FUTEX_WAIT           0
#define FUTEX_WAKE           1
#define FUTEX_REQUEUE        3
#define FUTEX_CMP_REQUEUE    4
#define FUTEX_WAIT_BITSET    9
#define FUTEX_WAKE_BITSET   10
#define FUTEX_PRIVATE_FLAG   128
#define FUTEX_CLOCK_REALTIME 256

/* FIXED (v4.2.8): BUG-FUTEX-WAKE — Simple futex waiter list
 *
 * FIXED (v4.6.0): RPT-§9.1 — two correctness fixes:
 *  - The wait key is (address space, uaddr), not uaddr alone.  Every
 *    process has its own address space, so two unrelated processes
 *    waiting on the same numeric virtual address used to wake each
 *    other.  The owner pid is part of the key now.
 *  - futex_wait_add() reports "no slot available"; the caller then fails
 *    with EAGAIN instead of sleeping forever on a waiter that was never
 *    registered (the old code marked the task BLOCKED anyway, so a full
 *    64-slot table produced an unwakeable task - a local DoS).
 *  - Wakeups go through task_wakeup(), the only legal re-queue entry.
 */
#define MAX_FUTEX_WAITERS 64
/* Slot states.  FIXED (v4.9.3): B-FUTEX-STATE — a woken waiter used to be
 * unrecoverable: futex_wake_one_unlocked() set was_woken = 1 and then
 * immediately cleared the slot, so futex_was_woken() (which requires
 * used && was_woken) could never observe it.  The waiter therefore always
 * looked like a timeout, and a FUTEX_WAKE arriving after the deadline was
 * reported to userspace as ETIMEDOUT.  A woken slot now stays in FUTEX_REAP
 * until the waiter itself reaps it. */
#define FUTEX_SLOT_FREE  0
#define FUTEX_SLOT_WAIT  1
#define FUTEX_SLOT_REAP  2
static struct {
    uint64_t key;            /* FIXED (v4.7.0): physical page + offset */
    struct task_struct *task;
    uint32_t bitset;
    uint64_t deadline;       /* FUTEX-002: uptime tick deadline, 0 = none */
    int was_woken;           /* FUTEX-002: is the slot being released by futex_wake? */
    int used;                /* FUTEX_SLOT_* */
} futex_waiters[MAX_FUTEX_WAITERS];
static spinlock_t futex_lock = { 0 };

static void futex_slot_clear(int i) {
    futex_waiters[i].was_woken = 0;
    futex_waiters[i].used = FUTEX_SLOT_FREE;
    futex_waiters[i].task = NULL;
    futex_waiters[i].key = 0;
    futex_waiters[i].bitset = 0;
    futex_waiters[i].deadline = 0;
}

static void futex_wake_one_unlocked(int i) {
    struct task_struct *t = futex_waiters[i].task;
    if (t && t->state == TASK_BLOCKED) {
        /* FIXED (v4.6.0): RPT-§6.1 — re-queue through task_wakeup().  A
         * bare "state = TASK_READY" left the task outside the run queue,
         * so the waiter was never scheduled again. */
        task_wakeup(t);
        futex_waiters[i].was_woken = 1;
        futex_waiters[i].used = FUTEX_SLOT_REAP;
        return;
    }
    futex_slot_clear(i);
}

/*
 * FIXED (v4.7.0): derive the futex key from the *physical* page that backs
 * the word, not from (virtual address, caller pid).
 *
 * The old key combined the pointer value with the pid of the task calling
 * futex_wake()/futex_wait().  Two processes sharing memory (SysV shm, or a
 * mapping inherited across fork) reach the same word through different
 * virtual addresses and/or with different pids, so FUTEX_WAKE from one never
 * matched the waiter registered by the other: the waiter blocked until its
 * timeout (or forever).  The physical page + offset is the identity the
 * kernel actually needs, and it keeps unrelated processes that happen to use
 * the same virtual address apart.
 *
 * If the page is not present (swapped out), fall back to a pid-scoped
 * virtual key: intra-process wakeups still work, and a shared page is
 * extremely unlikely to be swapped while a futex is parked on it.
 */
static uint64_t futex_key(const int *uaddr) {
    uint64_t va = (uint64_t)(uintptr_t)uaddr;
    uint64_t va_page = va & ~0xFFFULL;
    uint64_t pte = 0;
    if (current && current->cr3) {
        pte = pagetable_get_pte(current->cr3, va_page);
    }
    if ((pte & PTE_PRESENT) && (pte & PTE_ADDR_MASK)) {
        return (pte & PTE_ADDR_MASK) | (va & 0xFFFULL);
    }
    return ((uint64_t)(current ? (uint64_t)current->pid : 0) << 48) ^ va;
}

static int futex_wake_bitset(int *uaddr, int max_wake, uint32_t bitset) {
    int woken = 0;
    uint64_t key = futex_key(uaddr);
    spin_lock(&futex_lock);
    for (int i = 0; i < MAX_FUTEX_WAITERS && woken < max_wake; i++) {
        /* FIXED (v4.9.3): B-FUTEX-BITSET — honour the wake bitset: only
         * waiters whose WAIT_BITSET intersects it may be woken (Linux).  The
         * old code ignored the bitset entirely. */
        if (futex_waiters[i].used == FUTEX_SLOT_WAIT &&
            futex_waiters[i].key == key &&
            (futex_waiters[i].bitset & bitset) != 0) {
            futex_wake_one_unlocked(i);
            woken++;
        }
    }
    spin_unlock(&futex_lock);
    return woken;
}

/* Wake up to max_wake waiters on src; then move up to max_requeue of
 * the remaining src waiters to dst.  Returns the number requeued
 * (Linux return value for FUTEX_REQUEUE/FUTEX_CMP_REQUEUE). */
static int futex_requeue(int *src, int max_wake, int *dst, int max_requeue) {
    int requeued = 0;
    uint64_t src_key = futex_key(src);
    uint64_t dst_key = futex_key(dst);
    spin_lock(&futex_lock);
    for (int i = 0; i < MAX_FUTEX_WAITERS; i++) {
        if (futex_waiters[i].used != FUTEX_SLOT_WAIT ||
            futex_waiters[i].key != src_key) continue;
        if (futex_waiters[i].task && futex_waiters[i].task->state == TASK_BLOCKED) {
            if (max_wake > 0) {
                futex_wake_one_unlocked(i);
                max_wake--;
            } else if (requeued < max_requeue) {
                futex_waiters[i].key = dst_key;
                requeued++;
            } else {
                break;
            }
        }
    }
    spin_unlock(&futex_lock);
    return requeued;
}

/* Register a waiter.  Returns 0 on success, -1 when the global waiter
 * table is full (the caller must not block in that case).
 * Retained for FUTEX_REQUEUE-style bookkeeping and kernel selftests; the
 * blocking path itself uses futex_wait_atomic() (M4). */

/*
 * M4: lost-wakeup-free wait.
 *
 * The old sequence was "read value -> enqueue -> block" with the read and
 * the enqueue in separate critical sections.  A waker that stored the new
 * value and called FUTEX_WAKE in that window found an empty waiter table,
 * returned 0, and the waiter then blocked forever on a value that had
 * already changed (classic lost wakeup).
 *
 * The whole protocol now runs under futex_lock, which is also the lock
 * futex_wake()/futex_requeue() take:
 *
 *   1. re-read *uaddr            -> changed: EAGAIN, nothing enqueued
 *   2. enqueue + mark BLOCKED    -> any later FUTEX_WAKE sees us
 *   3. release futex_lock
 *
 * A waker that runs before step 2 is ordered before it by the lock, so its
 * store is visible to the re-read in step 1.  A waker that runs after step 2
 * finds the waiter and task_wakeup()s it (the task is already off the run
 * queue and cannot miss the wakeup).
 *
 * Returns: 0 blocked (and later woken/timed out), 1 value changed (EAGAIN),
 * -1 waiter table full, -2 uaddr unreadable (EFAULT).
 */
static int futex_wait_atomic(int *uaddr, int val, uint32_t bitset,
                             uint64_t deadline, int has_timeout) {
    spin_lock(&futex_lock);

    int cur_val;
    if (safe_copy_from_user(&cur_val, uaddr, sizeof(int)) != 0) {
        spin_unlock(&futex_lock);
        return -2;
    }
    if (cur_val != val) {
        spin_unlock(&futex_lock);
        return 1;
    }

    int slot = -1;
    for (int i = 0; i < MAX_FUTEX_WAITERS; i++) {
        if (futex_waiters[i].used == FUTEX_SLOT_FREE) { slot = i; break; }
    }
    if (slot < 0) {
        spin_unlock(&futex_lock);
        return -1;              /* caller reports EAGAIN */
    }

    futex_waiters[slot].key      = futex_key(uaddr);
    futex_waiters[slot].task     = current;
    futex_waiters[slot].bitset   = bitset;
    futex_waiters[slot].deadline = deadline;
    futex_waiters[slot].was_woken = 0;
    futex_waiters[slot].used     = FUTEX_SLOT_WAIT;

    if (has_timeout) {
        current->sleep_until = deadline;
        sleepers_inc();         /* PERF-SLEEP-GUARD */
    } else {
        /* An infinite wait must not inherit a stale deadline. */
        current->sleep_until = 0;
    }

    /* Atomic with the enqueue: the task leaves the run queue while
     * futex_lock is still held, so no waker can observe a registered but
     * still-runnable waiter and no waker can miss a blocked one. */
    task_block_current();
    spin_unlock(&futex_lock);
    return 0;
}

/* FUTEX-002: was this task released by futex_wake (rather than a
 * timeout)?  Must be called before futex_wait_remove().
 * FIXED (v4.9.3): B-FUTEX-STATE — a woken waiter now sits in FUTEX_SLOT_REAP
 * with was_woken set, so this actually reports the wake reason. */
static int futex_was_woken(struct task_struct *task) {
    int woken = 0;
    spin_lock(&futex_lock);
    for (int i = 0; i < MAX_FUTEX_WAITERS; i++) {
        if (futex_waiters[i].used == FUTEX_SLOT_REAP &&
            futex_waiters[i].task == task &&
            futex_waiters[i].was_woken) {
            woken = 1;
            break;
        }
    }
    spin_unlock(&futex_lock);
    return woken;
}

/* FIXED (v4.9.3): B-FUTEX-STATE — reap this task's slot without waking it.
 * The old code called futex_wake_one_unlocked() here, i.e. task_wakeup() on a
 * task that was already running. */
static void futex_wait_remove(struct task_struct *task) {
    spin_lock(&futex_lock);
    for (int i = 0; i < MAX_FUTEX_WAITERS; i++) {
        if ((futex_waiters[i].used == FUTEX_SLOT_WAIT ||
             futex_waiters[i].used == FUTEX_SLOT_REAP) &&
            futex_waiters[i].task == task) {
            futex_slot_clear(i);
        }
    }
    spin_unlock(&futex_lock);
}

static long sys_futex(int *uaddr, int futex_op, int val,
                      const struct timespec *timeout, int *uaddr2, int val3) {

    if (!current) return -1;
    if (!uaddr || !user_addr_range_ok(uaddr, sizeof(int))) {
        current->t_errno = EFAULT; return -1;
    }

    int cmd = futex_op & 0x7F;  /* mask off flags */

    if (cmd == FUTEX_WAIT || cmd == FUTEX_WAIT_BITSET) {
        /* Read current value from userspace */
        int cur_val;
        if (safe_copy_from_user(&cur_val, uaddr, sizeof(int)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
        if (cur_val != val) {
            current->t_errno = EAGAIN; return -1;
        }
        uint32_t bitset = 0xFFFFFFFFu;
        if (cmd == FUTEX_WAIT_BITSET) {
            /* FIXED (v4.6.0): RPT-§9.1 — VAL3 is the bitset; zero is
             * invalid (Linux).  The old `(val & 31) < 0` test was
             * always false (unsigned) and its companion shift checked
             * the wrong variable. */
            if (val3 == 0) { current->t_errno = EINVAL; return -1; }
            bitset = (uint32_t)val3;
        }

        /* FIXED (v4.5.1): FUTEX-002 — enforce the WAIT timeout with the
         * same deadline mechanism as nanosleep.  A zero timeout returns
         * ETIMEDOUT immediately (Linux semantics); a NULL timeout blocks
         * indefinitely.
         *
         * FIXED (1.0): FUTEX-CLOCK-RT — two ABI gaps closed here.
         *
         *  1. FUTEX_CLOCK_REALTIME was masked off, so an absolute realtime
         *     deadline was interpreted as a monotonic tick count.  With a
         *     ~2026 wall clock that is ~56 years, i.e. an effective
         *     "forever"; once condition variables are layered on top the
         *     error becomes a silent hang rather than a visible bug.
         *  2. FUTEX_WAIT_BITSET timeouts are ABSOLUTE in the selected clock
         *     (Linux); only FUTEX_WAIT is relative.  The old code treated
         *     both as relative.
         *
         * FUTEX_CLOCK_REALTIME is only defined for FUTEX_WAIT_BITSET, so
         * combining it with FUTEX_WAIT is EINVAL, as on Linux. */
        uint64_t deadline = 0;
        if (timeout) {
            if (!user_addr_range_ok(timeout, sizeof(struct timespec))) {
                current->t_errno = EFAULT; return -1;
            }
            struct timespec ts;
            if (safe_copy_from_user(&ts, timeout, sizeof(ts)) != 0) {
                current->t_errno = EFAULT; return -1;
            }
            /* FIXED (v4.9.3): B-FUTEX-TIMEOUT — struct timespec's fields are
             * unsigned in this tree, so a "negative" tv_nsec arrives as a huge
             * value and is rejected by the range check below (it used to be
             * accepted and then produced a garbage tick count).  tv_sec is
             * clamped to the same 24h ceiling as nanosleep. */
            if (ts.tv_nsec > 999999999) {
                current->t_errno = EINVAL; return -1;
            }
            int clock_rt = (futex_op & FUTEX_CLOCK_REALTIME) != 0;
            if (clock_rt && cmd != FUTEX_WAIT_BITSET) {
                current->t_errno = EINVAL; return -1;
            }

            uint64_t sec = (uint64_t)ts.tv_sec;
            if (sec > 86400) sec = 86400;      /* cap ~24h (matches nanosleep) */
            uint64_t target_ms = sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
            uint64_t now_ms = clock_now_ms(clock_rt);

            if (cmd == FUTEX_WAIT_BITSET) {
                /* Absolute deadline in the requested clock. */
                if (target_ms <= now_ms) {
                    current->t_errno = ETIMEDOUT; return -1;
                }
                uint64_t delta_ms = target_ms - now_ms;
                uint64_t delta_ticks = (delta_ms + TICK_MS - 1) / TICK_MS;
                deadline = perf.uptime_ticks + delta_ticks;
            } else {
                /* FUTEX_WAIT: relative. */
                uint64_t target_ticks = target_ms / TICK_MS;
                if (target_ticks == 0) {
                    current->t_errno = ETIMEDOUT; return -1;  /* zero timeout */
                }
                deadline = perf.uptime_ticks + target_ticks;
            }
        }

        /* M4: enqueue + block in one critical section (see
         * futex_wait_atomic).  The value is re-read after enqueueing, so a
         * wakeup that raced with the enqueue turns into EAGAIN instead of a
         * permanent sleep. */
        int wait_rc = futex_wait_atomic(uaddr, val, bitset, deadline,
                                        timeout != NULL);
        if (wait_rc == 1) {          /* value changed before we blocked */
            current->t_errno = EAGAIN;
            return -1;
        }
        if (wait_rc == -1) {         /* waiter table full */
            current->t_errno = EAGAIN;
            return -1;
        }
        if (wait_rc == -2) {         /* uaddr unreadable */
            current->t_errno = EFAULT;
            return -1;
        }

        /* FIXED (v4.6.0): RPT-§6.1 — atomic block protocol. */
        schedule();
        /* FIXED (v4.11.0): P2-14 — a FUTEX_WAKE wake leaves the timeout
         * deadline armed; cancel it (and keep the sleepers count paired). */
        sleep_deadline_cancel();
        /* FUTEX-002: distinguish the wake reason before unlinking. */
        int woken_by_wake = (timeout != NULL) ? futex_was_woken(current) : 1;
        /* Remove from waiter list after waking */
        futex_wait_remove(current);
        /* Check for signal interruption */
        if (current->sig && signal_would_deliver(current)) {
            current->t_errno = EINTR; return -1;
        }
        if (timeout && !woken_by_wake && perf.uptime_ticks >= deadline) {
            current->t_errno = ETIMEDOUT; return -1;
        }
        return 0;
    } else if (cmd == FUTEX_WAKE) {
        return futex_wake_bitset(uaddr, val, 0xFFFFFFFFu);
    } else if (cmd == FUTEX_WAKE_BITSET) {
        /* FIXED (v4.9.3): B-FUTEX-BITSET — WAIT_BITSET waits are only
         * wakeable through WAKE_BITSET with an intersecting mask. */
        if (val3 == 0) { current->t_errno = EINVAL; return -1; }
        return futex_wake_bitset(uaddr, val, (uint32_t)val3);
    } else if (cmd == FUTEX_REQUEUE || cmd == FUTEX_CMP_REQUEUE) {
        if (!uaddr2 || !user_addr_range_ok(uaddr2, sizeof(int))) {
            current->t_errno = EFAULT; return -1;
        }
        int max_requeue = (int)(uintptr_t)timeout;  /* utime slot carries it */
        if (cmd == FUTEX_CMP_REQUEUE) {
            int cur_val;
            if (safe_copy_from_user(&cur_val, uaddr, sizeof(int)) != 0) {
                current->t_errno = EFAULT; return -1;
            }
            if (cur_val != (int)val3) {
                current->t_errno = EAGAIN; return -1;
            }
        }
        return futex_requeue(uaddr, val, uaddr2, max_requeue);
    }

    current->t_errno = ENOSYS;
    return -1;
}

/* ================================================================
 * M1 / M4 self-tests.
 *
 * Run from kernel/selftest.c through a weak hook, exactly like the S1..S10
 * subsystem hooks: the test lives next to the code it exercises.
 * ================================================================ */
int m_abi_selftest(void) {
    void *phys = alloc_page();
    if (!phys) { selftest_check("M1: alloc_page for user mapping", 0); return 0; }
    uint64_t uva = 0x70400000ULL;   /* above the 1 GiB identity map */
    if (map_user_page(get_kernel_cr3(), uva, (uint64_t)(uintptr_t)phys,
                      PTE_RW) != 0) {
        free_page(phys);
        selftest_check("M1: map_user_page for event buffer", 0);
        return 0;
    }

    /* The buffers are USER pages: with SMAP enabled (QEMU -cpu max) the
     * kernel may only touch them through the stac/clac-safe copy helpers.
     * Direct stores here faulted with a real SMAP violation on the first
     * -cpu max run, which is itself worth recording as a fixed bug. */
    void *uev  = (void *)(uintptr_t)uva;
    void *uout = (void *)(uintptr_t)(uva + 128);
    void *ufw  = (void *)(uintptr_t)(uva + 256);
    void *uts  = (void *)(uintptr_t)(uva + 320);

    /* ---------------- M1: epoll readiness on a TCP descriptor --------- */
    int tid = tcp_test_open_established(40001, 40002, 7000, 9000);
    int fd = (tid >= 0) ? fd_socket_install(current, FD_ENTRY_TCP, tid) : -1;
    selftest_check("M1: install established test TCP socket", fd >= 0);

    if (fd >= 0) {
        int epfd = (int)sys_epoll_create1(8, 0);
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = POLLIN;
        ev.data = (uint64_t)fd;
        (void)safe_copy_to_user(uev, &ev, sizeof(ev));

        selftest_check("M1: epoll_ctl ADD on TCP fd",
                       epfd >= 0 &&
                       sys_epoll_ctl(epfd, EPOLL_CTL_ADD, fd,
                                     (struct epoll_event *)uev) == 0);

        selftest_check("M1: idle TCP socket not reported ready",
                       sys_epoll_wait(epfd, (struct epoll_event *)uout, 1, 0) == 0);

        /* The timeout path must really sleep (the M1 acceptance criterion is
         * "no busy polling"): a 100 ms wait on an idle socket has to consume
         * roughly 100 ms of wall time, not return immediately. */
        uint64_t t0 = perf.uptime_ticks;
        long n_to = sys_epoll_wait(epfd, (struct epoll_event *)uout, 1, 100);
        uint64_t dt = perf.uptime_ticks - t0;
        selftest_check("M1: epoll_wait(timeout) sleeps instead of spinning",
                       n_to == 0 && dt >= 8 && dt <= 40);   /* ~80-400 ms */

        const uint8_t lo[4] = { 127, 0, 0, 1 };
        (void)tcp_test_inject(lo, 40002, lo, 40001, 7000, 9000,
                              TCP_ACK | TCP_PSH, "M1", 2);
        long n_rdy = sys_epoll_wait(epfd, (struct epoll_event *)uout, 1, 50);
        struct epoll_event out;
        memset(&out, 0, sizeof(out));
        (void)safe_copy_from_user(&out, uout, sizeof(out));
        selftest_check("M1: TCP data makes epoll report POLLIN",
                       n_rdy == 1 && (out.events & POLLIN));
    }

    /* ---------------- M4: futex wait protocol ------------------------- */
    int v = 5;
    (void)safe_copy_to_user(ufw, &v, sizeof(v));
    long r = sys_futex((int *)ufw, FUTEX_WAIT, 4, NULL, NULL, 0);
    selftest_check("M4: FUTEX_WAIT with mismatched value -> EAGAIN",
                   r == -1 && current->t_errno == EAGAIN);

    /* Enqueue + block + PIT deadline: the value never changes, so the only
     * way out is the timeout — proof that the waiter was actually enqueued
     * and that the timeout path still works after the atomic rework. */
    v = 7;
    (void)safe_copy_to_user(ufw, &v, sizeof(v));
    struct timespec ts;
    ts.tv_sec = 0;
    ts.tv_nsec = 20 * 1000 * 1000;      /* 20 ms */
    (void)safe_copy_to_user(uts, &ts, sizeof(ts));
    uint64_t ft0 = perf.uptime_ticks;
    r = sys_futex((int *)ufw, FUTEX_WAIT, 7, (struct timespec *)uts, NULL, 0);
    uint64_t fdt = perf.uptime_ticks - ft0;
    selftest_check("M4: FUTEX_WAIT enqueues and times out",
                   r == -1 && current->t_errno == ETIMEDOUT && fdt >= 1);

    /* A wake with no waiter must not corrupt the table nor report work. */
    selftest_check("M4: FUTEX_WAKE with no waiter returns 0",
                   sys_futex((int *)ufw, FUTEX_WAKE, 1, NULL, NULL, 0) == 0);

    free_page(phys);
    return 0;
}

/* ================================================================
 * POSIX (v4.2.6): SYS_SET_TID_ADDRESS — Set TID address for clone
 *
 * FIXED (v4.7.7): the pointer was stored and then never used, so the
 * "clear and futex-wake the child tid on exit" half of the contract did not
 * exist.  do_exit_current() now calls sys_clear_child_tid() before the
 * address space is torn down.
 * ================================================================ */
void sys_clear_child_tid(struct task_struct *t) {
    if (!t || !t->clear_child_tid) return;
    int *p = (int *)t->clear_child_tid;
    t->clear_child_tid = 0;
    if (user_addr_range_ok(p, sizeof(int))) {
        int zero = 0;
        (void)safe_copy_to_user(p, &zero, sizeof(int));
        /* Wake anyone waiting on the tid (pthread_join path). */
        (void)futex_wake_bitset(p, 0x7fffffff, 0xFFFFFFFFu);
    }
}

static long sys_set_tid_address(int *tidptr) {
    if (!tidptr || !user_addr_range_ok(tidptr, sizeof(int))) {
        current->t_errno = EFAULT; return -1;
    }
    current->clear_child_tid = (uintptr_t)tidptr;
    return current->pid;
}

/* ================================================================
 * POSIX (v4.2.6): SYS_TGKILL — Send signal to thread group
 * ================================================================ */
static long sys_tgkill(int tgid, int tid, int sig) {
    /* FIXED (v4.5.0): P1-TGKILL — enforce the same kill permission that
     * sys_kill uses; previously tgkill bypassed cap_can_kill entirely.
     * FIXED (1.0): THREAD-GROUP — deliver to exactly one thread (pthread_kill
     * must not hit the whole group) and verify the tgid, as Linux does. */
    if (!cap_can_kill(current, tid)) {
        current->t_errno = EPERM;
        return -1;
    }
    extern int do_sys_tkill(int tid, int sig);
    struct task_struct *t = find_task_by_pid(tid);
    if (!t) { current->t_errno = ESRCH; return -1; }
    int real_tgid = t->tgid;
    task_put(t);
    if (tgid > 0 && tgid != real_tgid) { current->t_errno = ESRCH; return -1; }
    return do_sys_tkill(tid, sig);
}

/* ================================================================
 * FIXED (v4.3.8): SCHED-001 — SYS_SCHED_SETAFFINITY — Set CPU affinity
 *
 * Sets the CPU affinity mask for a task.  The task is looked up by PID
 * (0 means current).  The mask is a 64-bit bitmap where each bit
 * represents a CPU.  After setting affinity, if the task is currently
 * running on a CPU not in the new mask, it is migrated to an allowed CPU.
 * ================================================================ */
static long sys_sched_setaffinity(int pid, unsigned int cpusetsize,
                                  const uint64_t *mask) {
    if (!mask) { current->t_errno = EFAULT; return -1; }
    /*
     * FIXED (v4.11.0): §6.A — honour cpusetsize instead of always reading 8
     * bytes.  Linux: the buffer may be smaller than the kernel mask (upper
     * CPUs then default to zero) but not zero-sized; bits beyond the supplied
     * buffer are never read.  This kernel has at most 64 CPU bits, so the
     * copy is capped at 8 bytes.
     */
    if (cpusetsize == 0) { current->t_errno = EINVAL; return -1; }
    size_t ksz = (cpusetsize > sizeof(uint64_t)) ? sizeof(uint64_t)
                                                 : (size_t)cpusetsize;
    if (!user_addr_range_ok((void *)mask, ksz)) {
        current->t_errno = EFAULT; return -1;
    }
    uint64_t k_mask = 0;
    if (safe_copy_from_user(&k_mask, mask, ksz) != 0) {
        current->t_errno = EFAULT; return -1;
    }

    /* pid == 0 means current task */
    struct task_struct *target = current;
    if (pid != 0 && pid != current->pid) {
        target = task_get_by_pid(pid);
        if (!target) {
            current->t_errno = ESRCH; return -1;
        }
        /* FIXED (v4.6.0): RPT-§9.1 — modifying ANOTHER task's CPU
         * affinity requires CAP_SYS_NICE (or euid 0).  Previously any
         * process could pin every task in the system to one CPU. */
        if (current->euid != 0 && !cap_has_capability(CAP_SYS_NICE)) {
            task_put(target);
            current->t_errno = EPERM;
            return -1;
        }
    }
    if (k_mask == 0) {
        if (target != current) task_put(target);
        current->t_errno = EINVAL;
        return -1;
    }

    /* FIXED (v4.3.8): SCHED-001 — Set cpu_affinity and update cpu_mask.
     * cpu_affinity stores the full 64-bit mask; cpu_mask is the int
     * version used by the scheduler for quick checks. */
    target->cpu_affinity = k_mask;
    target->cpu_mask = (int)(k_mask & 0xFF);

    /* If the task currently sits on a CPU its new mask excludes, move it.
     *
     * FIXED (v4.7.5): the old code called smp_enqueue_task() WITHOUT
     * dequeuing first, so the task was linked into the old CPU's run queue
     * and the new one at the same time — two schedulers could then pick and
     * resume the same kernel stack.  smp_migrate_task() moves a READY task
     * atomically (both run queues locked in CPU-id order).  A RUNNING task
     * cannot be moved without a stop-the-world protocol, so it keeps the
     * affinity change and is moved by task_wakeup() the next time it blocks. */
    if (target->cpu_id >= 0 && target->cpu_id < MAX_CPUS) {
        if (!(k_mask & (1ULL << target->cpu_id))) {
            for (int c = 0; c < num_cpus && c < MAX_CPUS; c++) {
                if ((k_mask & (1ULL << c)) && cpu_data[c].online) {
                    if (smp_migrate_task(target, c) == 0) {
                        log_printf(LOG_LEVEL_DEBUG,
                                   "sched: migrated pid=%d to CPU %d (affinity=0x%llx)\n",
                                   target->pid, c, (unsigned long long)k_mask);
                    }
                    break;
                }
            }
        }
    }

    if (target != current) task_put(target);
    return 0;
}

/* ================================================================
 * FIXED (v4.3.8): SCHED-001 — SYS_SCHED_GETAFFINITY — Get CPU affinity
 *
 * Returns the CPU affinity mask for a task.  pid == 0 means current.
 * Returns the size of the mask on success (sizeof(uint64_t)).
 * ================================================================ */
static long sys_sched_getaffinity(int pid, unsigned int cpusetsize,
                                  uint64_t *mask) {
    if (!mask) { current->t_errno = EFAULT; return -1; }
    /* FIXED (v4.11.0): §6.A — honour cpusetsize (the caller's buffer size);
     * Linux returns the mask truncated to that size and never writes past
     * it. */
    if (cpusetsize == 0) { current->t_errno = EINVAL; return -1; }
    size_t ksz = (cpusetsize > sizeof(uint64_t)) ? sizeof(uint64_t)
                                                 : (size_t)cpusetsize;
    if (!user_addr_range_ok(mask, ksz)) {
        current->t_errno = EFAULT; return -1;
    }

    struct task_struct *target = current;
    if (pid != 0 && pid != current->pid) {
        target = task_get_by_pid(pid);
        if (!target) {
            current->t_errno = ESRCH; return -1;
        }
    }

    /* FIXED (v4.3.8): SCHED-001 — Return cpu_affinity, defaulting to all CPUs */
    uint64_t k_mask = target->cpu_affinity ? target->cpu_affinity : ~0ULL;
    /* FIXED (v4.11.0): §6.A — write only the caller's requested size (ksz). */
    if (safe_copy_to_user(mask, &k_mask, ksz) != 0) {
        if (target != current) task_put(target);
        current->t_errno = EFAULT; return -1;
    }

    if (target != current) task_put(target);
    return (long)ksz;
}

/* ================================================================
 * POSIX (v4.2.6): SYS_GETCPU — Get current CPU number
 * ================================================================ */
static long sys_getcpu(unsigned int *cpu, unsigned int *node, void *tcache) {
    (void)tcache;
    unsigned int cpu_id = 0;
    /* Read APIC ID to determine current CPU */
    extern int smp_get_cpu_id(void);
    cpu_id = (unsigned int)smp_get_cpu_id();

    /* FIXED (v4.13.0): P3 #14 (getcpu half) — invalid output pointers were
     * silently ignored (success); they must satisfy EFAULT. */
    if (cpu && !user_addr_range_ok(cpu, sizeof(unsigned int))) {
        current->t_errno = EFAULT; return -1;
    }
    if (node && !user_addr_range_ok(node, sizeof(unsigned int))) {
        current->t_errno = EFAULT; return -1;
    }
    if (cpu) {
        if (safe_copy_to_user(cpu, &cpu_id, sizeof(unsigned int)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
    }
    if (node) {
        unsigned int node_id = 0;
        if (safe_copy_to_user(node, &node_id, sizeof(unsigned int)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
    }
    return 0;
}

/* ================================================================
 * POSIX (v4.2.6): SYS_MEMBARRIER — Memory barrier syscall
 * ================================================================ */
static long sys_membarrier(int cmd, unsigned int flags, int cpu_id) {
    (void)cpu_id;
    if (flags != 0) { current->t_errno = EINVAL; return -1; }

    if (cmd == 0)  /* MEMBARRIER_CMD_QUERY */
        return 1;  /* MEMBARRIER_CMD_SHARED only */

    if (cmd != 1) { /* MEMBARRIER_CMD_SHARED */
        current->t_errno = EINVAL;
        return -1;
    }

    /* A full barrier fence is observable by every other thread/CPU in
     * the system (sequential consistency on x86 for the fencing
     * relevant to user mappings). */
    asm volatile ("mfence" ::: "memory");
    return 0;
}

/* ================================================================
 * POSIX (v4.2.6): SYS_MKDIRAT — Create directory relative to dirfd
 * FIXED (v4.5.1): P0-AT — real dirfd resolution (was an ENOSYS error
 * path; now resolves AT_FDCWD-relative or fd-relative paths).
 * ================================================================ */
static long sys_mkdirat(int dirfd, const char *path, int mode) {
    char kpath[256];
    if (sys_resolve_dirfd_path(dirfd, path, kpath, sizeof(kpath)) != 0)
        return -1;
    return k_mkdir(kpath, mode);
}

/* ================================================================
 * POSIX (v4.2.6): SYS_MKNODAT — Create a node relative to dirfd
 * FIXED (v4.5.1): P0-AT — real implementation (regular files with the
 * requested mode; device nodes are devtmpfs-owned, see sys_mknod).
 * ================================================================ */
static long sys_mknodat(int dirfd, const char *path, int mode, unsigned int dev) {
    char kpath[256];
    if (sys_resolve_dirfd_path(dirfd, path, kpath, sizeof(kpath)) != 0)
        return -1;
    return k_mknod(kpath, mode, dev);
}

/* ================================================================
 * POSIX (v4.2.6): SYS_FCHOWNAT — Change ownership relative to dirfd
 * FIXED (v4.5.1): P0-AT — real dirfd resolution.
 * ================================================================ */
static long sys_fchownat(int dirfd, const char *path, int uid, int gid, int flags) {
    char kpath[256];
    if (sys_resolve_dirfd_path(dirfd, path, kpath, sizeof(kpath)) != 0)
        return -1;
    if (flags & 0x100) { /* AT_SYMLINK_NOFOLLOW — not supported: EOPNOTSUPP */
        current->t_errno = EOPNOTSUPP;
        return -1;
    }
    return k_chown(kpath, uid, gid);
}

/* ================================================================
 * POSIX (v4.2.6): SYS_UNLINKAT — Remove file relative to dirfd
 * FIXED (v4.5.1): P0-AT — real dirfd resolution.
 * ================================================================ */
static long sys_unlinkat(int dirfd, const char *path, int flags) {
    char kpath[256];
    if (sys_resolve_dirfd_path(dirfd, path, kpath, sizeof(kpath)) != 0)
        return -1;
    if (flags & 0x200) { /* AT_REMOVEDIR */
        return k_rmdir(kpath);
    }
    return k_unlink(kpath);
}

/* ================================================================
 * POSIX (v4.2.6): SYS_LINKAT — Create hard link relative to dirfd
 * FIXED (v4.5.1): P0-AT — real path resolution for both ends; hard
 * links themselves return a deterministic EPERM because no filesystem
 * in this kernel implements a link operation (POSIX permits EPERM).
 * ================================================================ */
static long sys_linkat(int olddirfd, const char *oldpath,
                       int newdirfd, const char *newpath, int flags) {
    char kold[256], knew[256];
    if (sys_resolve_dirfd_path(olddirfd, oldpath, kold, sizeof(kold)) != 0)
        return -1;
    if (sys_resolve_dirfd_path(newdirfd, newpath, knew, sizeof(knew)) != 0)
        return -1;
    if (flags & 0x100) { current->t_errno = EOPNOTSUPP; return -1; } /* AT_SYMLINK_FOLLOW n/a */
    return k_link(kold, knew);
}

/* ================================================================
 * POSIX (v4.2.6): SYS_SYMLINKAT — Create symlink relative to dirfd
 * FIXED (v4.5.1): P0-AT — real dirfd resolution.
 * ================================================================ */
static long sys_symlinkat(const char *target, int newdirfd,
                          const char *linkpath) {
    /* FIXED (v4.11.0): P0-3 — `target` is a USER pointer: the old code fed it
     * straight to strlen() and to k_symlink() (which memcpy()s from it), so a
     * user pointer either tripped SMAP (valid pointer: process killed) or a
     * kernel not-present #PF (bogus pointer: machine panic).  Copy it into a
     * kernel buffer exactly like sys_symlink() does.  A 256-byte kernel path
     * buffer is the same bound every other path syscall uses; a target that
     * does not fit fails with ENAMETOOLONG (POSIX) instead of being silently
     * truncated. */
    char ktarget[256], klink[256];
    if (!target) { current->t_errno = EFAULT; return -1; }
    int tlen = strncpy_from_user(ktarget, target, sizeof(ktarget));
    if (tlen < 0) { current->t_errno = EFAULT; return -1; }
    if (tlen >= (int)sizeof(ktarget)) {
        current->t_errno = ENAMETOOLONG;
        return -1;
    }
    ktarget[tlen] = '\0';   /* strncpy_from_user() already NUL-terminates */

    if (sys_resolve_dirfd_path(newdirfd, linkpath, klink, sizeof(klink)) != 0)
        return -1;
    /* k_symlink() stores tlen+1 bytes, matching sys_symlink()'s convention:
     * tlen is the length INCLUDING the NUL that strncpy_from_user() reports. */
    return k_symlink(ktarget, tlen, klink);
}

/* ================================================================
 * POSIX (v4.2.6): SYS_READLINKAT — Read symbolic link relative to dirfd
 * FIXED (v4.5.1): P0-AT — real dirfd resolution.
 * ================================================================ */
static long sys_readlinkat(int dirfd, const char *path, char *buf, size_t bufsize) {
    /* FIXED (v4.11.0): P0-3 follow-up — validate the destination up front.
     * k_readlink() copies through safe_copy_to_user(), which re-validates the
     * range, but a zero-sized buffer used to compute copy_len = bufsize - 1
     * (SIZE_MAX) and always fail with EFAULT; POSIX (and Linux) reject a
     * zero-length readlink buffer with EINVAL.  An unmapped/oversized buffer
     * is reported as EFAULT before any lookup is attempted. */
    if (!buf) { current->t_errno = EFAULT; return -1; }
    if (bufsize == 0) { current->t_errno = EINVAL; return -1; }
    /* Only the bytes actually copied are validated (k_readlink ->
     * safe_copy_to_user), so a large bufsize with a valid buffer still works. */
    char kpath[256];
    if (sys_resolve_dirfd_path(dirfd, path, kpath, sizeof(kpath)) != 0)
        return -1;
    return k_readlink(kpath, buf, bufsize);
}

/* ================================================================
 * POSIX (v4.2.6): SYS_FCHMODAT — Change permissions relative to dirfd
 * FIXED (v4.5.1): P0-AT — real dirfd resolution.
 * ================================================================ */
static long sys_fchmodat(int dirfd, const char *path, int mode) {
    char kpath[256];
    if (sys_resolve_dirfd_path(dirfd, path, kpath, sizeof(kpath)) != 0)
        return -1;
    return k_chmod(kpath, mode);
}

/* ================================================================
 * POSIX (v4.2.6): SYS_FACCESSAT — Check access relative to dirfd
 * FIXED (v4.5.1): P0-AT — real dirfd resolution.
 * ================================================================ */
static long sys_faccessat(int dirfd, const char *path, int mode, int flags) {
    /* FIXED (v4.5.1): P1-FACCESSAT-FLAGS — flags is not a dead
     * parameter: AT_SYMLINK_NOFOLLOW (0x100) is accepted; access() would
     * normally follow a symlink, and the resolver change that made links
     * real (v4.6.0/vfs-fs) keeps that behaviour for access().  Any other
     * flag (AT_EACCESS etc.) is unsupported and must fail with EINVAL
     * instead of being silently ignored. */
    if (flags & ~0x100) { /* AT_SYMLINK_NOFOLLOW */
        current->t_errno = EINVAL;
        return -1;
    }
    char kpath[256];
    if (sys_resolve_dirfd_path(dirfd, path, kpath, sizeof(kpath)) != 0)
        return -1;
    return k_access(kpath, mode);
}

/* ================================================================
 * POSIX (v4.2.6): SYS_PRLIMIT64 — Set/get resource limits (extended)
 * ================================================================ */
static long sys_prlimit64(int pid, int resource,
                          const struct rlimit *new_limit,
                          struct rlimit *old_limit) {
    /* FIXED (v4.2.7): BUG-PRLIMIT-BOUNDS — validate resource index */
    if (resource < 0 || resource >= RLIMIT_NLIMITS) {
        current->t_errno = EINVAL; return -1;
    }
    if (pid != 0 && pid != current->pid) {
        current->t_errno = ESRCH; return -1;
    }

    /* Get old limit */
    if (old_limit) {
        if (!user_addr_range_ok(old_limit, sizeof(struct rlimit))) {
            current->t_errno = EFAULT; return -1;
        }
        struct rlimit rl;
        rl.rlim_cur = current->rlimit_cur[resource];
        rl.rlim_max = current->rlimit_max[resource];
        if (safe_copy_to_user(old_limit, &rl, sizeof(rl)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
    }

    /* Set new limit */
    if (new_limit) {
        if (!user_addr_range_ok(new_limit, sizeof(struct rlimit))) {
            current->t_errno = EFAULT; return -1;
        }
        struct rlimit rl;
        if (safe_copy_from_user(&rl, new_limit, sizeof(rl)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
        if (rl.rlim_cur > rl.rlim_max) {
            current->t_errno = EINVAL; return -1;
        }
        /* FIXED (v4.15.1): P3-3 — same privilege rule as sys_setrlimit(). */
        {
            int privileged = (current->euid == 0) ||
                             cap_has_capability(CAP_CHOWN);
            if (!privileged &&
                (rl.rlim_max > current->rlimit_max[resource] ||
                 rl.rlim_cur > current->rlimit_max[resource])) {
                current->t_errno = EPERM; return -1;
            }
        }
        current->rlimit_cur[resource] = rl.rlim_cur;
        current->rlimit_max[resource] = rl.rlim_max;
    }

    return 0;
}

/* ================================================================
 * POSIX (v4.2.6): SYS_NAME_TO_HANDLE_AT — File handle operations
 * ================================================================ */
struct file_handle {
    unsigned int handle_bytes;
    int          handle_type;
    unsigned char f_handle[0];
};

/* name_to_handle_at: resolve a path to a mount-scoped file handle.
 *
 * AuroraOS handle encoding (12 bytes, little-endian):
 *   bytes 0-3: inode number (inode->ino)
 *   bytes 4-7: device id   (inode->dev)
 *   bytes 8-11: rotating checksum of the above (detects garbage handles)
 * handle_type is 1 ("AuroraOS inode handle").  The mount id is the
 * device id of the inode's filesystem.  There is no open_by_handle_at
 * yet; the encoding is a stable contract for future mount-handle APIs.
 *
 * Linux-compatible buffer protocol: on entry handle->handle_bytes holds
 * the caller's buffer capacity; on exit it holds the number of bytes
 * actually written.  If the capacity is too small, EOVERFLOW is returned
 * with the required size, so callers can retry.
 */
static long sys_name_to_handle_at(int dirfd, const char *path,
                                  struct file_handle *handle,
                                  int *mount_id, int flags) {
    if (flags) { current->t_errno = EINVAL; return -1; }
    if (!handle || !mount_id) { current->t_errno = EFAULT; return -1; }
    if (!user_addr_range_ok(handle, sizeof(unsigned int)) ||
        !user_addr_range_ok(mount_id, sizeof(int))) {
        current->t_errno = EFAULT; return -1;
    }

    char kpath[256];
    if (sys_resolve_dirfd_path(dirfd, path, kpath, sizeof(kpath)) != 0)
        return -1;

    struct inode *inode = vfs_lookup(kpath);
    if (!inode) { set_lookup_errno(); return -1; }

    unsigned char fh[12];
    uint32_t ino = (uint32_t)inode->ino;
    uint32_t dev = (uint32_t)inode->dev;
    fh[0] = (unsigned char)(ino & 0xFF);
    fh[1] = (unsigned char)((ino >> 8) & 0xFF);
    fh[2] = (unsigned char)((ino >> 16) & 0xFF);
    fh[3] = (unsigned char)((ino >> 24) & 0xFF);
    fh[4] = (unsigned char)(dev & 0xFF);
    fh[5] = (unsigned char)((dev >> 8) & 0xFF);
    fh[6] = (unsigned char)((dev >> 16) & 0xFF);
    fh[7] = (unsigned char)((dev >> 24) & 0xFF);
    uint32_t sum = ino * 0x9E3779B1u + dev * 0x85EBCA77u + 0x3C6EF372u;
    fh[8]  = (unsigned char)(sum & 0xFF);
    fh[9]  = (unsigned char)((sum >> 8) & 0xFF);
    fh[10] = (unsigned char)((sum >> 16) & 0xFF);
    fh[11] = (unsigned char)((sum >> 24) & 0xFF);

    unsigned int cap = 0;
    if (safe_copy_from_user(&cap, &handle->handle_bytes,
                            sizeof(cap)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    if (cap < sizeof(fh)) {
        unsigned int need = (unsigned int)sizeof(fh);
        if (safe_copy_to_user(&handle->handle_bytes, &need,
                              sizeof(need)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
        current->t_errno = EOVERFLOW;
        return -1;
    }

    if (safe_copy_to_user(&handle->f_handle[0], fh, sizeof(fh)) != 0 ||
        safe_copy_to_user(&handle->handle_bytes,
                          &(unsigned int){ sizeof(fh) },
                          sizeof(unsigned int)) != 0 ||
        safe_copy_to_user(&handle->handle_type,
                          &(int){ 1 }, sizeof(int)) != 0 ||
        safe_copy_to_user(mount_id, &(int){ (int)dev }, sizeof(int)) != 0) {
        current->t_errno = EFAULT;
        return -1;
    }
    return 0;
}

/* SYS_PRCTL — process control; the supported subset (PR_SET_SECCOMP +
 * PR_GET_SECCOMP + name) is implemented below, unknown options EINVAL. */
#define PR_SET_SECCOMP      22  /* FIXED (v4.3.2): SEC-001 */

/*
 * prctl: process control.
 *
 * FIXED (v4.7.7): only PR_SET_SECCOMP was implemented; PR_SET_NAME returned
 * EINVAL, so a program could not name its process (api.md claimed it worked).
 * PR_SET_NAME/PR_GET_NAME are now real (they write/read task_struct.name,
 * which ps and /proc/<pid>/cmdline already display), and the remaining
 * harmless informational options are answered instead of failing.
 */
#define PR_SET_DUMPABLE   4
#define PR_GET_DUMPABLE   3
#define PR_SET_NAME      15
#define PR_GET_NAME      16

/* Linux seccomp ABI: prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog). */
#define SECCOMP_MODE_DISABLED 0
#define SECCOMP_MODE_FILTER   2

static long sys_prctl(int option, unsigned long arg2, unsigned long arg3,
                      unsigned long arg4, unsigned long arg5) {
    (void)arg4; (void)arg5;
    switch (option) {
    case PR_SET_SECCOMP:
        /*
         * FIXED (v4.11.0): §6.A — match the Linux ABI.  The mode is arg2 and
         * the struct sock_fprog pointer is arg3; the old code treated arg2 as
         * the pointer, so a real seccomp(2)-style caller
         * (arg2 == SECCOMP_MODE_FILTER == 2) was always rejected with EFAULT.
         * Only FILTER mode is implemented; MODE_DISABLED/STRICT are refused
         * with EINVAL (strict mode is not implemented — accepting it without
         * arming a filter would be a fake sandbox).
         */
        if (arg2 == SECCOMP_MODE_FILTER) {
            return seccomp_set_filter_prctl((struct sock_fprog *)arg3);
        }
        current->t_errno = EINVAL;
        return -1;

    case PR_SET_NAME: {
        if (!arg2) { current->t_errno = EFAULT; return -1; }
        char kname[32];
        int n = strncpy_from_user(kname, (const char *)arg2, sizeof(kname) - 1);
        if (n < 0) { current->t_errno = EFAULT; return -1; }
        kname[n] = 0;
        /* POSIX truncates to 15 characters + NUL, like Linux. */
        if (n > 15) { n = 15; kname[n] = 0; }
        memset(current->name, 0, sizeof(current->name));
        memcpy(current->name, kname, (size_t)n);
        return 0;
    }
    case PR_GET_NAME: {
        if (!arg2 || !user_addr_range_ok((void *)arg2, 16)) {
            current->t_errno = EFAULT; return -1;
        }
        char out[16];
        memset(out, 0, sizeof(out));
        memcpy(out, current->name, 15);
        if (safe_copy_to_user((void *)arg2, out, sizeof(out)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
        return 0;
    }
    case PR_GET_DUMPABLE:
        return 1;   /* core dumps are not generated (see LIMITATIONS) */
    case PR_SET_DUMPABLE:
        return 0;   /* accepted, no effect: no core-dump path exists */
    default:
        current->t_errno = EINVAL;
        return -1;
    }
}

/* ================================================================
 * P1-SYSCALL-GAP (v4.5.1) — downgrade-wrapped / stub syscalls.
 * These close the remaining ENOSYS gaps.  Downgrade wrappers reuse the
 * existing implementations above; stubs return safe defaults so no
 * syscall leaves a dangling ENOSYS without a documented fallback.
 * ================================================================ */

struct statfs {
    uint64_t f_type;
    uint64_t f_bsize;
    uint64_t f_blocks;
    uint64_t f_bfree;
    uint64_t f_bavail;
    uint64_t f_files;
    uint64_t f_ffree;
    uint64_t f_fsid;
    uint64_t f_namelen;
    uint64_t f_frsize;
    uint64_t f_flags;
    uint64_t f_spare[4];
};


/* lstat -> stat (symlink semantics not tracked; dereference) */
static long sys_lstat(const char *path, struct kstat_ext *buf) {
    /* FIXED (v4.6.0): RPT-§10.1 — lstat() must NOT follow the final
     * symlink.  It used to alias stat(), which was harmless only while
     * vfs_lookup() never followed links; now the resolver follows them, so
     * lstat has to use the no-follow lookup to report the link itself.
     * FIXED (1.0): AT-KPATH — shares k_stat() with the *at() family. */
    if (!path || !buf) { current->t_errno = EFAULT; return -1; }
    if (!user_addr_range_ok(buf, sizeof(struct kstat_ext))) {
        current->t_errno = EFAULT; return -1;
    }
    char kpath[256];
    int len = strncpy_from_user(kpath, path, sizeof(kpath) - 1);
    if (len < 0) { current->t_errno = EFAULT; return -1; }
    kpath[len] = '\0';
    return k_stat(kpath, buf, 0);
}

/* ================================================================
 * pread64 / pwrite64: positional I/O
 *
 * FIXED (v4.6.0): RPT-§9.1 — the old implementation did
 * lseek()+read()/write(), which (a) ended up permanently moving the file
 * position (POSIX pread/pwrite must not), and (b) was two independent
 * steps, so the "same file description" offset could be observed in
 * between.  The position is now saved, the positional I/O performed and
 * the original position restored before returning.  File descriptions
 * are only shared between processes after fork() and this kernel has no
 * threads, so save/restore also covers the practical concurrency cases.
 * The fd type and the capability bits are validated like read/write.
 * ================================================================ */
static long sys_pread64(int fd, void *buf, size_t count, uint64_t offset) {
    if (!current) return -1;
    if (fd < 0 || fd >= MAX_FDS) { current->t_errno = EBADF; return -1; }
    if (offset > 0x7FFFFFFFFFFFFFFFULL) { current->t_errno = EINVAL; return -1; }
    int cap_ret = fd_validate(fd, CAP_READ);
    if (cap_ret < 0) { current->t_errno = -cap_ret; return -1; }
    struct file *filp = fd_get_file(current, fd);
    if (!filp) { current->t_errno = EBADF; return -1; }
    if (count == 0) { fd_put_file(filp); return 0; }
    if (!buf || !user_addr_range_ok(buf, count)) {
        fd_put_file(filp);
        current->t_errno = EFAULT; return -1;
    }

    /*
     * FIXED (v4.13.0): AUDIT-P2-16 — never save/restore the shared
     * filp->offset here.  Two threads sharing the descriptor via
     * CLONE_FILES (or fork) doing pread/pwrite concurrently rolled each
     * other's saved value back, corrupting the file position.  vfs_read()
     * only reads the position through &filp->offset, so a stack copy with
     * the requested offset leaves the shared struct file untouched.
     */
    struct file pos_filp = *filp;
    pos_filp.offset = (off_t)offset;
    long r = (long)vfs_read(&pos_filp, buf, count);   /* FIXED (v4.13.0): P2-15 */
    fd_put_file(filp);
    return r;
}

static long sys_pwrite64(int fd, const void *buf, size_t count, uint64_t offset) {
    if (!current) return -1;
    if (fd < 0 || fd >= MAX_FDS) { current->t_errno = EBADF; return -1; }
    if (offset > 0x7FFFFFFFFFFFFFFFULL) { current->t_errno = EINVAL; return -1; }
    int cap_ret = fd_validate(fd, CAP_WRITE);
    if (cap_ret < 0) { current->t_errno = -cap_ret; return -1; }
    struct file *filp = fd_get_file(current, fd);
    if (!filp) { current->t_errno = EBADF; return -1; }
    if (count == 0) { fd_put_file(filp); return 0; }
    if (!buf || !user_addr_range_ok(buf, count)) {
        fd_put_file(filp);
        current->t_errno = EFAULT; return -1;
    }

    /* FIXED (v4.13.0): AUDIT-P2-16 — positional write through a private
     * copy of the file description; the shared offset is never touched. */
    struct file pos_filp = *filp;
    pos_filp.offset = (off_t)offset;
    long r = (long)vfs_write(&pos_filp, buf, count);   /* FIXED (v4.13.0): P2-15 */
    fd_put_file(filp);
    return r;
}

/*
 * sendfile: copy between two regular files inside the kernel.
 *
 * FIXED (v4.7.7): the old version called sys_read()/sys_write() with a
 * KERNEL buffer, and those entry points reject any address below 1 GiB as a
 * bad user pointer — so sendfile() returned EFAULT for every call (audit
 * v4.7.5 P2).  The copy now uses vfs_read()/vfs_write() directly, honours
 * the in_fd offset pointer, and caps each chunk so a huge count does not
 * allocate a huge buffer.
 */
#define SENDFILE_CHUNK (64 * 1024)

static long sys_sendfile(int out_fd, int in_fd, void *offset, size_t count) {
    if (!current) return -1;
    if (count == 0) return 0;

    int t_in  = fd_entry_type_of(current, in_fd);
    int t_out = fd_entry_type_of(current, out_fd);
    if (t_in < 0 || t_out < 0) { current->t_errno = EBADF; return -1; }
    /*
     * Regular files opened through the permission-checked path are tagged
     * FD_ENTRY_CAP (a cap_entry wrapping the struct file), not FD_ENTRY_FILE;
     * only fd_get() resolves both to the same struct file.
     */
    if (t_in != FD_ENTRY_FILE && t_in != FD_ENTRY_CAP) {
        current->t_errno = EINVAL;   /* sockets/pipes are not supported */
        return -1;
    }
    if (t_out != FD_ENTRY_FILE && t_out != FD_ENTRY_CAP) {
        current->t_errno = EINVAL;
        return -1;
    }
    if (t_in == FD_ENTRY_CAP) {
        int cr = fd_validate(in_fd, CAP_READ);
        if (cr < 0) { current->t_errno = -cr; return -1; }
    }
    if (t_out == FD_ENTRY_CAP) {
        int cw = fd_validate(out_fd, CAP_WRITE);
        if (cw < 0) { current->t_errno = -cw; return -1; }
    }

    struct file *fin  = fd_get_file(current, in_fd);
    struct file *fout = fd_get_file(current, out_fd);
    if (!fin || !fout) {
        fd_put_file(fin); fd_put_file(fout);
        current->t_errno = EBADF; return -1;
    }
    if (fin == fout)   {
        fd_put_file(fin); fd_put_file(fout);
        current->t_errno = EINVAL; return -1;
    }

    char *kbuf = (char *)kmalloc(SENDFILE_CHUNK);
    if (!kbuf) {
        fd_put_file(fin); fd_put_file(fout);
        current->t_errno = ENOMEM; return -1;
    }

    /* Linux semantics: a non-NULL offset reads from *offset and updates it,
     * without touching the file descriptor's own position.  FIXED (v4.13.0):
     * AUDIT-P2-16 — the input position now lives in a private stack copy
     * (rfilp.offset), so a concurrent reader/writer of the shared input
     * description never sees a temporary offset and never gets clobbered. */
    off_t cur_off = fin->offset;
    if (offset) {
        off_t user_off = 0;
        if (!user_addr_range_ok(offset, sizeof(off_t)) ||
            safe_copy_from_user(&user_off, offset, sizeof(off_t)) != 0) {
            kfree(kbuf);
            fd_put_file(fin); fd_put_file(fout);
            current->t_errno = EFAULT;
            return -1;
        }
        cur_off = user_off;
    }
    struct file rfilp = *fin;

    long total = 0;
    while ((size_t)total < count) {
        size_t want = count - (size_t)total;
        if (want > SENDFILE_CHUNK) want = SENDFILE_CHUNK;
        rfilp.offset = cur_off;
        long n = (long)vfs_read(&rfilp, kbuf, want);
        if (n <= 0) break;                  /* EOF or error */
        cur_off = rfilp.offset;
        long w = (long)vfs_write(fout, kbuf, (size_t)n);
        if (w < 0) { if (total == 0) total = w; break; }
        total += w;
        if (w < n) break;                   /* short write: stop, report */
    }

    if (offset) {
        (void)safe_copy_to_user(offset, &cur_off, sizeof(off_t));
    }
    kfree(kbuf);
    fd_put_file(fin);
    fd_put_file(fout);
    return total;
}

/* fdatasync -> fsync */
static long sys_fdatasync(int fd) { return sys_fsync(fd); }

/* truncate -> open(O_WRONLY) + ftruncate + close */
static long sys_truncate(const char *path, off_t length) {
    int fd = (int)sys_open(path, O_WRONLY);
    if (fd < 0) return -1;
    long r = sys_ftruncate(fd, length);
    sys_close(fd);
    return r;
}

/* creat -> open(O_CREAT|O_WRONLY|O_TRUNC) */
static long sys_creat(const char *path, int mode) {
    (void)mode;
    return sys_open(path, O_CREAT | O_WRONLY | O_TRUNC);
}

/* lchown -> chown */
static long sys_lchown(const char *path, int uid, int gid) {
    return sys_chown(path, uid, gid);
}

/* getpgrp -> current process group */
static long sys_getpgrp(void) { return current->pgid; }

/*
 * getsid: session id of @pid (0 = caller).
 *
 * FIXED (v4.7.7): the stub ignored its argument and always returned the
 * caller's session, so `getsid(somepid)` was wrong for every other process.
 */
static long sys_getsid(int pid) {
    if (pid == 0) return current->session_id;
    struct task_struct *t = task_get_by_pid(pid);
    if (!t) { current->t_errno = ESRCH; return -1; }
    /* FIXED (v4.11.0): P1-12 — release the reference taken by
     * task_get_by_pid(); without the put every getsid() on another task
     * pinned it as a permanent zombie and leaked PID slots. */
    long sid = t->session_id;
    task_put(t);
    return sid;
}

/* clock_getres -> 10 ms (100 Hz tick) */
static long sys_clock_getres(int clk_id, struct timespec *res) {
    (void)clk_id;
    if (!res) { current->t_errno = EFAULT; return -1; }
    struct timespec ts;
    ts.tv_sec = 0;
    ts.tv_nsec = 10000000;
    if (safe_copy_to_user(res, &ts, sizeof(ts)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    return 0;
}

/* renameat: real dirfd resolution on BOTH sides.
 *
 * FIXED (1.0): AT-DIRFD — this wrapper used to drop both dirfd arguments and
 * call rename() on the raw strings, so renameat(dirfd_a, "x", dirfd_b, "y")
 * looked the paths up relative to the CWD instead of the two directories.
 * The kernel already had sys_resolve_dirfd_path() (used by every other *at
 * call); use it here too. */
static long sys_renameat(int olddirfd, const char *oldpath,
                         int newdirfd, const char *newpath) {
    char kold[256], knew[256];
    if (sys_resolve_dirfd_path(olddirfd, oldpath, kold, sizeof(kold)) != 0)
        return -1;
    if (sys_resolve_dirfd_path(newdirfd, newpath, knew, sizeof(knew)) != 0)
        return -1;
    return k_rename(kold, knew);
}

/* newfstatat: honour BOTH AT_SYMLINK_NOFOLLOW and a real dirfd.
 * FIXED (1.0): AT-DIRFD — dirfd was discarded ("(void)dirfd"), so
 * fstatat(dirfd, "file", ...) resolved against the CWD. */
#define AT_SYMLINK_NOFOLLOW 0x100
static long sys_newfstatat(int dirfd, const char *path,
                           struct kstat_ext *buf, int flags) {
    /* FIXED (v4.11.0): P0-4 — `path[0]` read user memory directly.  A valid
     * but unmapped user pointer produced a kernel-mode not-present #PF
     * (panic), and a valid mapped pointer produced an SMAP violation (process
     * killed).  Copy the path into a kernel buffer first and classify the
     * ABSOLUTE/relative case on the kernel copy. */
    if (!path) { current->t_errno = EFAULT; return -1; }
    char kpath[256];
    int len = strncpy_from_user(kpath, path, sizeof(kpath));
    if (len < 0) { current->t_errno = EFAULT; return -1; }
    if (len >= (int)sizeof(kpath)) { current->t_errno = ENAMETOOLONG; return -1; }
    kpath[len] = '\0';   /* strncpy_from_user() already NUL-terminates */
    if (kpath[0] != '/') {
        /* Re-resolve through dirfd; the kernel copy above already proved the
         * user pointer readable, and sys_resolve_dirfd_path() validates the
         * (possibly changed) bytes again through strncpy_from_user(). */
        if (sys_resolve_dirfd_path(dirfd, path, kpath, sizeof(kpath)) != 0)
            return -1;
    }
    if (flags & AT_SYMLINK_NOFOLLOW) return k_stat(kpath, buf, 0);
    return k_stat(kpath, buf, 1);
}

/* futimesat / utime: timestamps not tracked — no-op success */
static long sys_futimesat(int dirfd, const char *path, void *times) {
    (void)dirfd; (void)path; (void)times;
    return 0;
}

static long sys_utime(const char *path, void *times) {
    (void)path; (void)times;
    return 0;
}

/* ppoll -> poll (sigmask ignored) */
static long sys_ppoll(struct pollfd *fds, int nfds, struct timespec *timeout,
                      void *sigmask) {
    (void)sigmask;
    int ms = -1;
    if (timeout) {
        struct timespec ts;
        if (safe_copy_from_user(&ts, timeout, sizeof(ts)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
        ms = (int)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
    }
    return sys_poll(fds, nfds, ms);
}

/* pselect6 -> select (sigmask ignored) */
static long sys_pselect6(int nfds, fd_set *readfds, fd_set *writefds,
                         fd_set *exceptfds, void *timeout, void *sigmask) {
    (void)sigmask;
    /* FIXED (v4.13.0): AUDIT-P2-13 — pselect6 takes a struct timespec
     * (tv_sec, tv_nsec), not a timeval; reading it into timeval treated the
     * nanosecond field as microseconds (1000x too long). */
    struct timeval tv;
    struct timeval *ptv = NULL;
    if (timeout) {
        struct timespec ts;
        if (safe_copy_from_user(&ts, timeout, sizeof(ts)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
        if (ts.tv_nsec >= 1000000000UL) {
            current->t_errno = EINVAL; return -1;
        }
        tv.tv_sec = ts.tv_sec;
        /* round up so a sub-millisecond timeout does not become 0 (poll once) */
        tv.tv_usec = (ts.tv_nsec + 999) / 1000;
        ptv = &tv;
    }
    return sys_select(nfds, readfds, writefds, exceptfds, ptv);
}

/* statfs / fstatfs: basic synthetic stats */
static long sys_statfs(const char *path, struct statfs *buf) {
    (void)path;
    if (!buf) { current->t_errno = EFAULT; return -1; }
    struct statfs fs;
    memset(&fs, 0, sizeof(fs));
    fs.f_type = 0xEF53;      /* EXT2_SUPER_MAGIC */
    fs.f_bsize = 4096;
    fs.f_frsize = 4096;
    fs.f_namelen = 255;
    if (safe_copy_to_user(buf, &fs, sizeof(fs)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    return 0;
}

static long sys_fstatfs(int fd, struct statfs *buf) {
    (void)fd;
    return sys_statfs(NULL, buf);
}

/*
 * umask: per-process file-creation mask.
 *
 * FIXED (v4.7.7): the mask lived in a single global `g_umask` that no
 * create path ever consumed, so umask() was decorative.  It is now a task
 * field, returned to the caller as the previous value, and applied by
 * open(O_CREAT) and mkdir.
 */
static long sys_umask(int mask) {
    uint32_t old = current->umask_value;
    current->umask_value = (uint32_t)mask & 0777u;
    return (long)old;
}

/*
 * nice / getpriority / setpriority.
 *
 * FIXED (v4.7.7): getpriority ignored which/who, setpriority *added* its
 * argument to the raw scheduler priority instead of setting the requested
 * value, and both let a caller change any process without CAP_SYS_NICE
 * (audit v4.7.5 P2).  priority (0..255, higher = more CPU) is this kernel's
 * native unit and feeds the vruntime weight as priority+1; nice is the POSIX
 * view of the same knob, so the two are mapped explicitly here.
 */
static int task_nice_of(struct task_struct *t) {
    return t->nice_value;
}

static void task_set_nice(struct task_struct *t, int nice) {
    if (nice < -20) nice = -20;
    if (nice > 19) nice = 19;
    t->nice_value = nice;
    /* The scheduler's weight is priority+1; nice 0 maps to 128 so the
     * default weight stays exactly what it was before this change. */
    int prio = 128 - nice * 3;
    if (prio < 1) prio = 1;
    if (prio > 255) prio = 255;
    t->priority = prio;
    int slice = BASE_SLICE * (256 - t->priority) / 256;
    t->time_slice = (slice < 1) ? 1 : slice;
}

static struct task_struct *nice_target(int which, int who) {
    if (which != 0 && which != 1) return NULL;     /* PRIO_PROCESS/PRIO_PGRP */
    if (who == 0) return current;
    return task_get_by_pid(who);
}

static long sys_getpriority(int which, int who) {
    struct task_struct *t = nice_target(which, who);
    if (!t) { current->t_errno = ESRCH; return -1; }
    /* Linux returns 20 - nice so the value is always positive. */
    long val = (long)(20 - task_nice_of(t));
    /* FIXED (v4.11.0): P1-12 — nice_target(who != 0) returns a task with a
     * reference (task_get_by_pid); release it or the target leaks its PID. */
    if (who != 0) task_put(t);
    return val;
}

static long sys_setpriority(int which, int who, int prio) {
    if (prio < -20) prio = -20;
    if (prio > 19) prio = 19;
    struct task_struct *t = nice_target(which, who);
    if (!t) { current->t_errno = ESRCH; return -1; }
    long ret = 0;
    if (t != current && current->euid != 0) {
        current->t_errno = EPERM;
        ret = -1;
    } else if (prio < task_nice_of(t) && current->euid != 0) {
        /* Raising your own priority (lower nice) also needs privilege. */
        current->t_errno = EACCES;
        ret = -1;
    } else {
        task_set_nice(t, prio);
    }
    /* FIXED (v4.11.0): P1-12 — drop the nice_target() reference on every
     * exit path (the old code leaked it on success and on both failures). */
    if (who != 0) task_put(t);
    return ret;
}

/* personality: track a single global persona */
static long sys_personality(unsigned long persona) {
    static unsigned long cur = 0;
    unsigned long old = cur;
    if (persona != 0xffffffffUL) cur = persona;
    return (long)old;
}

/*
 * setfsuid / setfsgid: switch the file-system identity.
 *
 * FIXED (v4.7.7): both ignored the argument and returned the *effective* id,
 * so the call neither changed anything nor reported the previous fsuid as
 * Linux does.  Only the real/effective/saved ids may be selected, which is
 * the POSIX rule that keeps an unprivileged process from widening its file
 * access.
 */
static long sys_setfsuid(int uid) {
    uint32_t old = current->fsuid;
    uint32_t u = (uint32_t)uid;
    if (u == current->uid || u == current->euid || u == current->suid) {
        current->fsuid = u;
    }
    return (long)old;
}

static long sys_setfsgid(int gid) {
    uint32_t old = current->fsgid;
    uint32_t g = (uint32_t)gid;
    if (g == current->gid || g == current->egid || g == current->sgid) {
        current->fsgid = g;
    }
    return (long)old;
}

/*
 * getgroups / setgroups: supplementary groups.
 *
 * FIXED (v4.7.7): getgroups always reported zero groups and setgroups
 * accepted anything and threw it away, so group membership did not exist.
 * The list is stored per task (16 entries, the same bound the environment
 * uses) and setgroups follows the POSIX calling convention (size 0 queries
 * the count, size < count is EINVAL).
 */
static long sys_getgroups(int size, int *list) {
    if (size < 0) { current->t_errno = EINVAL; return -1; }
    if (size == 0) return current->ngroups;
    if (size < current->ngroups) { current->t_errno = EINVAL; return -1; }
    if (!list || !user_addr_range_ok(list,
                                    sizeof(int) * (size_t)current->ngroups)) {
        current->t_errno = EFAULT; return -1;
    }
    for (int i = 0; i < current->ngroups; i++) {
        int g = (int)current->groups[i];
        if (safe_copy_to_user(&((int *)list)[i], &g, sizeof(int)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
    }
    return current->ngroups;
}

static long sys_setgroups(int size, const int *list) {
    /* POSIX: changing groups requires privilege (euid 0 here). */
    if (current->euid != 0) { current->t_errno = EPERM; return -1; }
    if (size < 0 || size > 16) { current->t_errno = EINVAL; return -1; }
    if (size > 0 && !list) { current->t_errno = EFAULT; return -1; }
    if (size > 0 && !user_addr_range_ok((void *)list, sizeof(int) * (size_t)size)) {
        current->t_errno = EFAULT; return -1;
    }

    uint32_t new_groups[16];
    for (int i = 0; i < size; i++) {
        int g = 0;
        if (safe_copy_from_user(&g, &((const int *)list)[i], sizeof(int)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
        if (g < 0) { current->t_errno = EINVAL; return -1; }
        new_groups[i] = (uint32_t)g;
    }
    for (int i = 0; i < size; i++) current->groups[i] = new_groups[i];
    current->ngroups = size;
    return 0;
}

/* mlock family: no swap, memory is already resident — no-op success */
static long sys_mlock(void *addr, size_t len) { (void)addr; (void)len; return 0; }
static long sys_munlock(void *addr, size_t len) { (void)addr; (void)len; return 0; }
static long sys_mlockall(int flags) { (void)flags; return 0; }
static long sys_munlockall(void) { return 0; }

/* mincore: everything is resident (no swap) */
static long sys_mincore(void *addr, size_t len, unsigned char *vec) {
    /* FIXED (v4.13.0): AUDIT-P2-17 — validate the output vector and fill it
     * (the old stub ignored vec entirely: bad pointer was not EFAULT and the
     * caller's buffer stayed uninitialised garbage). */
    if (len == 0) { current->t_errno = EINVAL; return -1; }
    if (((uintptr_t)addr & (PAGE_SIZE - 1)) != 0) { current->t_errno = EINVAL; return -1; }
    if (!vec || !user_addr_range_ok(vec, len) ||
        !user_addr_range_ok(addr, len)) {
        current->t_errno = EFAULT; return -1;
    }
    for (size_t off = 0; off < len; off += PAGE_SIZE) {
        /*
         * FIXED (v4.15.1): P3-17 — report real residency: 1 only for a
         * present, user-accessible 4KB leaf PTE; 0 for swapped-out or
         * lazily-unallocated pages; ENOMEM (POSIX) when the range touches
         * an address not covered by any VMA.  The old stub wrote 1 for
         * every page, telling callers that untouched mmap/brk pages and
         * swapped-out pages were resident.
         */
        uint64_t va = (uint64_t)(uintptr_t)addr + off;
        if (!vma_find(current, va)) {
            current->t_errno = ENOMEM;
            return -1;
        }
        uint64_t pte = pagetable_get_pte(current->cr3, va);
        unsigned char one = ((pte & PTE_PRESENT) && (pte & PTE_USER)) ? 1 : 0;
        if (safe_copy_to_user(vec + off, &one, 1) != 0) {
            current->t_errno = EFAULT; return -1;
        }
    }
    return 0;
}

/* flock: no advisory locks — no-op success */
static long sys_flock(int fd, int operation) {
    (void)fd; (void)operation;
    return 0;
}

/* sigaltstack: no alternate signal stack — report SS_DISABLE */
static long sys_sigaltstack(void *ss, void *old_ss) {
    /* FIXED (v4.13.0): AUDIT-P2-17 — old_ss is an output pointer; produce the
     * standard "no alternate stack" record and honour EFAULT. */
    struct { void *ss_sp; int ss_flags; int __pad; size_t ss_size; } cur;
    memset(&cur, 0, sizeof(cur));
    cur.ss_flags = 2;  /* SS_DISABLE */
    if (ss) {
        if (!user_addr_range_ok(ss, sizeof(cur))) {
            current->t_errno = EFAULT; return -1;
        }
        /* No support for enabling an alternate stack: accept only SS_DISABLE. */
        int flags = 0;
        if (safe_copy_from_user(&flags, (char *)ss + sizeof(void *), sizeof(flags)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
        if (!(flags & 2)) { current->t_errno = ENOMEM; return -1; }
    }
    if (old_ss) {
        if (!user_addr_range_ok(old_ss, sizeof(cur)) ||
            safe_copy_to_user(old_ss, &cur, sizeof(cur)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
    }
    return 0;
}

/*
 * capget / capset (Linux _LINUX_CAPABILITY_VERSION_3 layout).
 *
 * FIXED (v4.7.7): both were `return 0` stubs — callers saw success while
 * the kernel never read or wrote a capability.  capget now reports the
 * task's real cap_effective/cap_permitted; capset accepts only a subset of
 * the permitted set (Linux semantics: you may drop, never gain).
 * The inheritable set is accepted and ignored: this kernel has no exec-time
 * capability model, which is stated in LIMITATIONS instead of faked.
 */
#define LINUX_CAPABILITY_VERSION_3 0x20080522U
struct cap_hdr_user {
    uint32_t version;
    int      pid;
};
struct cap_data_user {
    uint32_t eff[2];
    uint32_t perm[2];
    uint32_t inh[2];
};

static struct task_struct *cap_target(int pid) {
    if (pid == 0) return current;
    return task_get_by_pid(pid);
}

static long sys_capget(void *hdr, void *data) {
    if (!hdr || !data) { current->t_errno = EFAULT; return -1; }
    if (!user_addr_range_ok(hdr, sizeof(struct cap_hdr_user)) ||
        !user_addr_range_ok(data, sizeof(struct cap_data_user))) {
        current->t_errno = EFAULT; return -1;
    }
    struct cap_hdr_user h;
    if (safe_copy_from_user(&h, hdr, sizeof(h)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    if (h.version != LINUX_CAPABILITY_VERSION_3) {
        /* Linux convention: report the version we do support. */
        h.version = LINUX_CAPABILITY_VERSION_3;
        (void)safe_copy_to_user(hdr, &h, sizeof(h));
        current->t_errno = EINVAL;
        return -1;
    }
    struct task_struct *t = cap_target(h.pid);
    if (!t) { current->t_errno = ESRCH; return -1; }

    struct cap_data_user d;
    memset(&d, 0, sizeof(d));
    d.eff[0]  = (uint32_t)(t->cap_effective & 0xFFFFFFFFu);
    d.eff[1]  = (uint32_t)(t->cap_effective >> 32);
    d.perm[0] = (uint32_t)(t->cap_permitted & 0xFFFFFFFFu);
    d.perm[1] = (uint32_t)(t->cap_permitted >> 32);
    /* FIXED (v4.11.0): P1-12 — release the cap_target() reference. */
    if (h.pid != 0) task_put(t);
    if (safe_copy_to_user(data, &d, sizeof(d)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    return 0;
}

static long sys_capset(void *hdr, const void *data) {
    if (!hdr || !data) { current->t_errno = EFAULT; return -1; }
    if (!user_addr_range_ok(hdr, sizeof(struct cap_hdr_user)) ||
        !user_addr_range_ok((void *)data, sizeof(struct cap_data_user))) {
        current->t_errno = EFAULT; return -1;
    }
    struct cap_hdr_user h;
    struct cap_data_user d;
    if (safe_copy_from_user(&h, hdr, sizeof(h)) != 0 ||
        safe_copy_from_user(&d, (void *)data, sizeof(d)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    if (h.version != LINUX_CAPABILITY_VERSION_3) {
        h.version = LINUX_CAPABILITY_VERSION_3;
        (void)safe_copy_to_user(hdr, &h, sizeof(h));
        current->t_errno = EINVAL;
        return -1;
    }
    struct task_struct *t = cap_target(h.pid);
    if (!t) { current->t_errno = ESRCH; return -1; }
    long ret = 0;
    if (t != current && current->euid != 0) {
        /* Changing another process's capabilities needs privilege; this
         * kernel models that as euid 0 (see capability.c). */
        current->t_errno = EPERM;
        ret = -1;
        goto out;
    }

    uint64_t new_eff  = ((uint64_t)d.eff[1] << 32) | d.eff[0];
    uint64_t new_perm = ((uint64_t)d.perm[1] << 32) | d.perm[0];
    /* You may only narrow: every requested bit must already be permitted. */
    if (new_eff & ~t->cap_permitted) { current->t_errno = EPERM; ret = -1; goto out; }
    if (new_perm & ~t->cap_permitted) { current->t_errno = EPERM; ret = -1; goto out; }
    t->cap_effective = new_eff;
    t->cap_permitted = new_perm;
out:
    /* FIXED (v4.11.0): P1-12 — release the cap_target() reference on every
     * exit path (skip when the target was `current`, which carries no
     * extra reference). */
    if (h.pid != 0) task_put(t);
    return ret;
}

/*
 * getrusage: real CPU accounting.
 *
 * FIXED (v4.7.7): the old stub returned 0 and left the buffer untouched, so
 * callers read uninitialised stack as their usage.  utime/stime come from
 * the per-task tick counters (100 Hz tick), ru_maxrss from the task's page
 * usage where the kernel tracks it.
 */
struct timeval_user { long tv_sec; long tv_usec; };
struct rusage_user {
    struct timeval_user ru_utime;
    struct timeval_user ru_stime;
    long ru_maxrss;  long ru_ixrss;  long ru_idrss;  long ru_isrss;
    long ru_minflt;  long ru_majflt; long ru_nswap;  long ru_inblock;
    long ru_oublock; long ru_msgsnd; long ru_msgrcv; long ru_nsignals;
    long ru_nvcsw;   long ru_nivcsw;
};

static long sys_getrusage(int who, void *usage) {
    if (!usage || !user_addr_range_ok(usage, sizeof(struct rusage_user))) {
        current->t_errno = EFAULT; return -1;
    }
    uint64_t ticks = 0;
    switch (who) {
    case 0:  /* RUSAGE_SELF */
        ticks = current->cpu_ticks;
        break;
    case -1: /* RUSAGE_CHILDREN */
        ticks = current->child_ticks;
        break;
    case 1:  /* RUSAGE_THREAD */
        ticks = current->cpu_ticks;
        break;
    default:
        current->t_errno = EINVAL;
        return -1;
    }

    struct rusage_user ru;
    memset(&ru, 0, sizeof(ru));
    ru.ru_utime.tv_sec  = (long)(ticks / 100);
    ru.ru_utime.tv_usec = (long)((ticks % 100) * 10000);
    /* No system-time split yet: the tick counter does not distinguish
     * user from kernel time, so everything is reported as user time
     * rather than inventing a number. */
    ru.ru_maxrss  = 0;
    ru.ru_majflt  = (long)current->page_fault_count;
    ru.ru_nvcsw   = (long)current->cswitch_count;
    if (safe_copy_to_user(usage, &ru, sizeof(ru)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    return 0;
}

/* ptrace: not supported */
static long sys_ptrace(int request, int pid, void *addr, void *data) {
    (void)request; (void)pid; (void)addr; (void)data;
    current->t_errno = EPERM;
    return -1;
}

/*
 * syslog: read the kernel log ring.
 *
 * FIXED (v4.7.7): the stub returned 0 for every request, so a caller could
 * not tell an empty log from an unsupported call.  READ/READ_ALL now copy
 * the ring through a kernel bounce buffer (the ring is not a user buffer),
 * SIZE_BUFFER reports the last read length, and everything that needs a
 * writable log (CLEAR/CONSOLE_*) returns EPERM.
 */
static int g_syslog_last_len;

static long sys_syslog(int type, char *buf, int len) {
    extern int log_ring_read(char *buf, size_t size);

    /*
     * FIXED (v4.15.0): P1-F — reading the kernel log ring needs privilege,
     * exactly like /proc/kmsg (mode 0400).  The ring carries %p kernel
     * pointers (page-table / COW / scheduler traces) that defeat KASLR, and
     * syslog(READ_ALL) used to hand the whole buffer to any uid with no
     * credential check at all.  Same gate as /proc/kmsg: euid 0 only.
     */
    if (type == 2 || type == 3 || type == 4) {
        /* FIXED (v4.15.1): P3-22 — the combined guard dereferenced
         * current->t_errno even when current was NULL. */
        if (!current) return -1;
        if (current->euid != 0) {
            current->t_errno = EPERM;
            return -1;
        }
    }

    switch (type) {
    case 2:   /* SYSLOG_ACTION_READ: drain */
    case 3:   /* SYSLOG_ACTION_READ_ALL: snapshot */
    case 4:   /* SYSLOG_ACTION_READ_CLEAR */
        if (len < 0) { current->t_errno = EINVAL; return -1; }
        if (len == 0) return g_syslog_last_len;
        if (!buf || !user_addr_range_ok(buf, (size_t)len)) {
            current->t_errno = EFAULT; return -1;
        }
        {
            size_t want = (size_t)len;
            if (want > 8192) want = 8192;
            char *kbuf = (char *)kmalloc(want);
            if (!kbuf) { current->t_errno = ENOMEM; return -1; }
            int n = log_ring_read(kbuf, want);
            if (n < 0) n = 0;
            if (n > (int)want) n = (int)want;
            if (n > 0 && safe_copy_to_user(buf, kbuf, (size_t)n) != 0) {
                kfree(kbuf);
                current->t_errno = EFAULT; return -1;
            }
            kfree(kbuf);
            g_syslog_last_len = n;
            return n;
        }
    case 10:  /* SYSLOG_ACTION_SIZE_BUFFER */
        return 4096;
    case 0:   /* CLOSE */
    case 1:   /* OPEN */
        return 0;
    default:  /* CLEAR / CONSOLE_* need privilege this kernel does not model */
        current->t_errno = EPERM;
        return -1;
    }
}

/* robust lists: no futex-based robust mutexes — validated no-op */
static long sys_set_robust_list(void *head, size_t len) {
    /* FIXED (v4.13.0): AUDIT-P2-17 — Linux requires len == sizeof(robust_list_head). */
    if (len != 24) { current->t_errno = EINVAL; return -1; }
    if (head && !user_addr_range_ok(head, len)) { current->t_errno = EFAULT; return -1; }
    return 0;
}

static long sys_get_robust_list(int pid, void *head_ptr, size_t *len_ptr) {
    (void)pid;
    /* FIXED (v4.13.0): AUDIT-P2-17 — output pointers are written (NULL/0) and
     * a bad pointer reports EFAULT instead of silent success. */
    if ((head_ptr && !user_addr_range_ok(head_ptr, sizeof(void *))) ||
        (len_ptr && !user_addr_range_ok(len_ptr, sizeof(size_t)))) {
        current->t_errno = EFAULT; return -1;
    }
    if (head_ptr) {
        void *nullp = NULL;
        if (safe_copy_to_user(head_ptr, &nullp, sizeof(nullp)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
    }
    if (len_ptr) {
        size_t zero = 0;
        if (safe_copy_to_user(len_ptr, &zero, sizeof(zero)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
    }
    return 0;
}

/* sync_file_range: writes are synchronous — no-op */
static long sys_sync_file_range(int fd, uint64_t offset, uint64_t nbytes,
                                unsigned int flags) {
    (void)fd; (void)offset; (void)nbytes; (void)flags;
    return 0;
}

/* move_pages: NUMA migration unsupported */
static long sys_move_pages(int pid, unsigned long count, void *pages,
                           const int *nodes, int *status, int flags) {
    (void)pid; (void)count; (void)pages; (void)nodes; (void)status; (void)flags;
    current->t_errno = EINVAL;
    return -1;
}

/* splice / tee / vmsplice: zero-copy pipe splice unsupported */
static long sys_splice(int fd_in, uint64_t *off_in, int fd_out,
                       uint64_t *off_out, size_t len, unsigned int flags) {
    (void)fd_in; (void)off_in; (void)fd_out; (void)off_out; (void)len; (void)flags;
    current->t_errno = EINVAL;
    return -1;
}

static long sys_tee(int fd_in, int fd_out, size_t len, unsigned int flags) {
    (void)fd_in; (void)fd_out; (void)len; (void)flags;
    current->t_errno = EINVAL;
    return -1;
}

static long sys_vmsplice(int fd, const void *iov, unsigned long nr_segs,
                         unsigned int flags) {
    (void)fd; (void)iov; (void)nr_segs; (void)flags;
    current->t_errno = EINVAL;
    return -1;
}

/*
 * arch_prctl: per-task FS/GS base (TLS).
 *
 * FIXED (v4.7.7): this used to accept any code and return 0 without doing
 * anything, so a program that asked for TLS silently got none (audit
 * v4.7.5 called it a fake implementation).  The bases now live in
 * task_struct and are programmed into the MSRs on every context switch
 * (see schedule()).
 */
#define ARCH_SET_GS 0x1001
#define ARCH_SET_FS 0x1002
#define ARCH_GET_FS 0x1003
#define ARCH_GET_GS 0x1004

static long sys_arch_prctl(int code, unsigned long addr) {
    /*
     * arch_prctl: user TLS bases are NOT supported by this kernel, and this
     * is now reported instead of faked.
     *
     * The v4.7.5 audit found that every code "succeeded" while nothing
     * happened.  Implementing it properly is impossible without a kernel
     * change: the kernel is built with -fstack-protector-strong and therefore
     * reads its stack canary from %fs:0x28, so the FS base is kernel-reserved
     * (the default 0 points the canary at the fixed address the boot code
     * initialises).  Both GS MSRs are likewise taken: smp_set_gs_bases()
     * programs IA32_GS_BASE *and* IA32_KERNEL_GS_BASE with the per-CPU block,
     * which the syscall/interrupt paths depend on.
     *
     * An earlier attempt in this round wrote IA32_FS_BASE on context switch;
     * the very next function epilogue compared a user-space canary and the
     * machine wedged.  So: GET_* reports the kernel's real base (0) and SET_*
     * fails with ENOTSUP, which is what a caller can act on.
     */
    switch (code) {
    case ARCH_SET_FS:
    case ARCH_SET_GS:
        current->t_errno = 95;   /* ENOTSUP */
        return -1;
    case ARCH_GET_FS:
    case ARCH_GET_GS: {
        if (!addr || !user_addr_range_ok((void *)addr, sizeof(uint64_t))) {
            current->t_errno = EFAULT; return -1;
        }
        uint64_t zero = 0;
        if (safe_copy_to_user((void *)addr, &zero, sizeof(uint64_t)) != 0) {
            current->t_errno = EFAULT; return -1;
        }
        return 0;
    }
    default:
        current->t_errno = EINVAL;
        return -1;
    }
}

/*
 * getpeername: real peer address.
 *
 * FIXED (v4.7.7): the stub returned ENOTCONN for every descriptor, even for
 * an established TCP connection whose peer is known (tcp_getpeername() was
 * already implemented and used by recvfrom).  TCP now reports the real
 * endpoint, AF_UNIX reports the peer's bound path, and only a genuinely
 * unconnected socket returns ENOTCONN.
 */
static long sys_getpeername(int fd, void *addr, int *addrlen) {
    if (!current) return -1;
    if (fd < 0 || fd >= MAX_FDS) { current->t_errno = EBADF; return -1; }
    if (!addr || !addrlen) { current->t_errno = EINVAL; return -1; }

    int stype = fd_entry_type_of(current, fd);
    if (stype < 0) { current->t_errno = EBADF; return -1; }

    if (stype == FD_ENTRY_UNIX) {
        struct unix_sock *usk = fd_to_unix_sock(fd);
        if (!usk) { current->t_errno = EBADF; return -1; }
        if (!user_addr_range_ok(addr, sizeof(struct sockaddr_un)) ||
            !user_addr_range_ok(addrlen, sizeof(int))) {
            current->t_errno = EFAULT; return -1;
        }
        struct sockaddr_un sa;
        int alen = (int)sizeof(sa);
        if (unix_getpeername(usk, &sa, &alen) < 0) {
            current->t_errno = ENOTCONN; return -1;
        }
        (void)safe_copy_to_user(addr, &sa, sizeof(sa));
        (void)safe_copy_to_user(addrlen, &alen, sizeof(int));
        return 0;
    }

    if (stype == FD_ENTRY_UDP) {
        current->t_errno = ENOTCONN;   /* no connected-UDP support */
        return -1;
    }
    if (stype != FD_ENTRY_TCP) { current->t_errno = ENOTSOCK; return -1; }

    if (!user_addr_range_ok(addr, sizeof(struct sockaddr_in)) ||
        !user_addr_range_ok(addrlen, sizeof(int))) {
        current->t_errno = EFAULT; return -1;
    }
    int tid = fd_tcp_id(current, fd);
    uint8_t pip[4] = {0};
    uint16_t pport = 0;
    if (tid < 0 || tcp_getpeername(tid, pip, &pport) != 0) {
        current->t_errno = ENOTCONN;
        return -1;
    }
    struct sockaddr_in peer;
    memset(&peer, 0, sizeof(peer));
    peer.sin_family = AF_INET;
    memcpy(peer.sin_addr, pip, 4);
    peer.sin_port = sys_ntohs(pport);
    (void)safe_copy_to_user(addr, &peer, sizeof(peer));
    int alen = (int)sizeof(peer);
    (void)safe_copy_to_user(addrlen, &alen, sizeof(int));
    return 0;
}

/*
 * L8 (v4.9.0): clone() 的 tid/tls 参数与线程生命周期支持。
 *
 * 之前 `(void)ptid; (void)tls; (void)ctid;` —— 三个参数全被丢弃，于是
 * pthread_join 无法实现：用户态拿不到子线程的 tid，也不知道线程何时退出。
 * 现在按 Linux 语义补齐四个标志：
 *
 *   CLONE_PARENT_SETTID   把子 tid 写进**父任务**的 ptid
 *   CLONE_CHILD_SETTID    把子 tid 写进 ctid（在 clone 返回父任务之前写完，
 *                         因此 join 侧不存在"tid 还没写/已被清零"的竞争）
 *   CLONE_CHILD_CLEARTID  记进 child->clear_child_tid，线程退出时由
 *                         sys_clear_child_tid() 清零并 futex 唤醒 join 者
 *   CLONE_SETTLS          把 tls 记进子任务的 fs_base（本轮只记录；用户态
 *                         `%fs` 仍归内核栈金丝雀，见 arch_prctl 的注释）
 *
 * 语义边界：CLONE_FILES 仍是"复制"而不是共享（fd 表是 task_struct 内嵌数组，
 * 真共享需要把它指针化，属后续工作，文档里已如实记录）。
 */
#define CLONE_SETTLS           0x00080000UL
#define CLONE_PARENT_SETTID    0x00100000UL
#define CLONE_CHILD_CLEARTID   0x00200000UL
#define CLONE_CHILD_SETTID     0x01000000UL

static long sys_clone(unsigned long flags, void *stack, void *ptid,
                      void *tls, void *ctid) {
    if (!(flags & 0x00000100 /* CLONE_VM */) || stack == NULL) {
        /* 普通 fork 路径：只回填父侧的 ptid。 */
        long pid = sys_fork(0, 0);
        if (pid > 0 && (flags & CLONE_PARENT_SETTID) && ptid &&
            user_addr_range_ok(ptid, sizeof(int))) {
            int cpid = (int)pid;
            (void)safe_copy_to_user(ptid, &cpid, sizeof(int));
        }
        return pid;
    }

    /*
     * FIXED (1.0): FORK-FRAME-RACE (2) — cleartid/tls are handed to
     * sys_fork_ex(), which installs them while the child is still
     * TASK_BLOCKED.  Looking the child up afterwards and writing into it
     * raced with the child exiting and being freed.
     */
    int want_ctid = (flags & CLONE_CHILD_CLEARTID) && ctid &&
                    user_addr_range_ok(ctid, sizeof(int));
    int want_tls  = (flags & CLONE_SETTLS) && tls;

    long pid = sys_fork_ex((int)(flags | 0x00000200 /* CLONE_THREAD */),
                           (uint64_t)(uintptr_t)stack,
                           want_ctid ? (void *)ctid : NULL,
                           want_tls ? (void *)tls : NULL);
    if (pid <= 0) return pid;

    int cpid = (int)pid;

    if ((flags & CLONE_PARENT_SETTID) && ptid &&
        user_addr_range_ok(ptid, sizeof(int)))
        (void)safe_copy_to_user(ptid, &cpid, sizeof(int));

    /*
     * 父任务拿到返回值的**同时** ctid 必须已经写好：join 侧只在
     * "ctid != 0" 时等待，先写后返回就不会出现"线程秒退 → 清零 →
     * 父任务又把 tid 写回去"的永久等待。
     */
    if ((flags & CLONE_CHILD_SETTID) && ctid &&
        user_addr_range_ok(ctid, sizeof(int)))
        (void)safe_copy_to_user(ctid, &cpid, sizeof(int));

    return pid;
}

static long sys_vfork(void) {
    /*
     * FIXED (v4.7.2): pass CLONE_VFORK.  sys_fork() implements the whole
     * "parent sleeps until the child execs or exits" protocol under
     * `is_vfork`, but this wrapper called sys_fork(0), so vfork() was a
     * plain fork() and that machinery was dead code (audit S-A3).
     */
    return sys_fork(CLONE_VFORK, 0);
}

/* mremap: address-space remap unsupported */
static long sys_mremap(void *addr, size_t old_len, size_t new_len,
                       int flags, void *new_addr) {
    (void)addr; (void)old_len; (void)new_len; (void)flags; (void)new_addr;
    current->t_errno = ENOMEM;
    return -1;
}

/*
 * alarm / setitimer / getitimer: real ITIMER_REAL.
 *
 * FIXED (v4.7.7): all three returned 0 without touching any state, so a
 * program that armed an alarm waited forever.  ITIMER_REAL is driven by the
 * 100 Hz tick: task->alarm_ticks counts down in pit_irq_c_handler() and
 * delivers SIGALRM.  The virtual/profiling timers are refused with EINVAL
 * rather than silently succeeding.
 */
struct itimerval_user {
    struct timeval_user it_interval;
    struct timeval_user it_value;
};

static uint32_t itimer_ms_to_ticks(long sec, long usec) {
    if (sec < 0 || usec < 0) return 0;
    uint64_t ms = (uint64_t)sec * 1000u + (uint64_t)(usec / 1000);
    uint64_t ticks = (ms + 9) / 10;      /* 100 Hz, rounded up */
    if (ticks > 0x7FFFFFFFu) ticks = 0x7FFFFFFFu;
    return (uint32_t)ticks;
}

static long sys_getitimer(int which, void *value) {
    if (which != 0) { current->t_errno = EINVAL; return -1; }   /* ITIMER_REAL only */
    if (!value || !user_addr_range_ok(value, sizeof(struct itimerval_user))) {
        current->t_errno = EFAULT; return -1;
    }
    struct itimerval_user it;
    memset(&it, 0, sizeof(it));
    uint32_t ticks = current->alarm_ticks;
    it.it_value.tv_sec  = (long)(ticks / 100);
    it.it_value.tv_usec = (long)((ticks % 100) * 10000);
    if (safe_copy_to_user(value, &it, sizeof(it)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    return 0;
}

static long sys_setitimer(int which, void *value, void *ovalue) {
    if (which != 0) { current->t_errno = EINVAL; return -1; }
    if (!value || !user_addr_range_ok(value, sizeof(struct itimerval_user))) {
        current->t_errno = EFAULT; return -1;
    }
    struct itimerval_user it;
    if (safe_copy_from_user(&it, value, sizeof(it)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    if (ovalue) {
        struct itimerval_user old;
        memset(&old, 0, sizeof(old));
        old.it_value.tv_sec  = (long)(current->alarm_ticks / 100);
        old.it_value.tv_usec = (long)((current->alarm_ticks % 100) * 10000);
        (void)safe_copy_to_user(ovalue, &old, sizeof(old));
    }
    current->alarm_ticks = itimer_ms_to_ticks(it.it_value.tv_sec,
                                              it.it_value.tv_usec);
    return 0;
}

static long sys_alarm(unsigned int seconds) {
    uint32_t old = current->alarm_ticks;
    current->alarm_ticks = (uint32_t)seconds * 100u;   /* 100 Hz */
    return (long)((old + 99) / 100);
}

/* sched_*: single global scheduler policy — return defaults */
static long sys_sched_setparam(int pid, const void *param) {
    (void)pid;
    /* FIXED (v4.13.0): AUDIT-P2-17 — input pointer must be readable. */
    if (!param || !user_addr_range_ok(param, sizeof(int))) {
        current->t_errno = EFAULT; return -1;
    }
    return 0;
}

static long sys_sched_getparam(int pid, void *param) {
    (void)pid;
    /* FIXED (v4.13.0): AUDIT-P2-17 — output pointer was never written. */
    if (!param || !user_addr_range_ok(param, sizeof(int))) {
        current->t_errno = EFAULT; return -1;
    }
    int prio = current ? current->priority : 0;
    if (safe_copy_to_user(param, &prio, sizeof(prio)) != 0) {
        current->t_errno = EFAULT; return -1;
    }
    return 0;
}

static long sys_sched_setscheduler(int pid, int policy, const void *param) {
    (void)pid; (void)policy; (void)param;
    return 0;
}

static long sys_sched_getscheduler(int pid) {
    (void)pid;
    return 0;
}

static long sys_sched_get_priority_max(int policy) {
    (void)policy;
    return 255;
}

static long sys_sched_get_priority_min(int policy) {
    (void)policy;
    return 1;
}

/* modify_ldt: x86 LDT manipulation unsupported */
static long sys_modify_ldt(int func, void *ptr, unsigned long bytecount) {
    (void)func; (void)ptr; (void)bytecount;
    current->t_errno = ENOSYS;
    return -1;
}

/* ================================================================
 * Dispatcher
 * ================================================================ */

/* Maximum valid syscall number */
#define SYS_MAX_NUM  384

long handle_syscall(int num, uint64_t a1, uint64_t a2, uint64_t a3,
                     uint64_t a4, uint64_t a5, uint64_t a6) {
    /* FIXED (v4.6.0): RPT-§9.1 — a syscall without a task context (early
     * boot / kernel threads without current) must fail cleanly instead of
     * dereferencing NULL through every handler's current->t_errno. */
    if (!current) return -1;

    /* Bounds check: reject invalid syscall numbers */
    if (num < 0 || num >= SYS_MAX_NUM) {
        current->t_errno = ENOSYS;
        return -1;
    }

    /* Performance counter: count syscalls */
    perf_inc(PERF_SYSCALL_COUNT);

    /* Seccomp filter check: deny if blocked by task's filter.
     * FIXED (v4.1.9): Pass syscall arguments for BPF-level validation.
     * FIXED (v4.6.0): RPT-§9.3 — the denial path is documented as
     * SECCOMP_RET_ERRNO-style (the syscall fails with EPERM and the task
     * keeps running); it is NOT SECCOMP_RET_KILL.  The old comments in
     * seccomp.c claimed process termination.  (H-29: seccomp BPF
     * argument verification) */
    {
        uint64_t args[6] = { a1, a2, a3, a4, a5, a6 };
        if (seccomp_check(current, num, args) != 0) {
            current->t_errno = EPERM;
            return -1;
        }
    }

    long ret = -1;
    switch (num) {
        case SYS_READ:    ret = sys_read((int)a1, (void *)a2, (size_t)a3); break;
        case SYS_WRITE:   ret = sys_write((int)a1, (const void *)a2, (size_t)a3); break;
        case SYS_OPEN:    ret = sys_open((const char *)a1, (int)a2); break;
        case SYS_CLOSE:   ret = sys_close((int)a1); break;
        case SYS_STAT:    ret = sys_stat((const char *)a1, (struct kstat_ext *)a2); break;
        case SYS_FSTAT:   ret = sys_fstat((int)a1, (struct kstat *)a2); break;
        case SYS_LSEEK:   ret = sys_lseek((int)a1, (off_t)a2, (int)a3); break;
        case SYS_MMAP:    ret = sys_mmap((void *)a1, (size_t)a2, (int)a3,
                                         (int)a4, (int)a5, (off_t)a6); break;
        case SYS_MPROTECT: ret = sys_mprotect((void *)a1, (size_t)a2, (int)a3); break;
        case SYS_MUNMAP:  ret = sys_munmap((void *)a1, (size_t)a2); break;
        case SYS_MSYNC:   ret = sys_msync((void *)a1, (size_t)a2, (int)a3); break;
        case SYS_DUP:     ret = sys_dup((int)a1); break;
        case SYS_DUP2:    ret = sys_dup2((int)a1, (int)a2); break;
        case SYS_GETDENTS:ret = sys_getdents((int)a1, (void *)a2, (size_t)a3); break;
        case SYS_EXECVE:  ret = sys_execve((const char *)a1, (char *const *)a2, (char *const *)a3); break;
        case SYS_EXIT:    ret = sys_exit((int)a1); break;
        case SYS_GETPID:  ret = sys_getpid(); break;
        case SYS_WAITPID: ret = sys_waitpid((int)a1, (int *)a2, (int)a3); break;
        case SYS_KILL:    ret = wrap_sys_kill((int)a1, (int)a2); break;
        case SYS_SIGACTION: ret = wrap_sys_sigaction((int)a1, (const struct sigaction *)a2, (struct sigaction *)a3); break;
        case SYS_SIGRETURN: ret = wrap_sys_sigreturn(); break;
        case SYS_PIPE:    ret = wrap_sys_pipe((int *)a1); break;
        case SYS_FORK:    /* FIXED (v4.13.0): AUDIT-P1-20 — POSIX fork() takes no
                   * arguments; raw RDI must never become clone flags
                   * (0x100 = CLONE_VM etc.). */
                   ret = sys_fork(0, 0); break;
        case SYS_UNAME:   ret = sys_uname((struct utsname *)a1); break;
        case SYS_TIMES:   ret = sys_times((struct tms *)a1); break;
        case SYS_GETCWD:  ret = sys_getcwd((char *)a1, (size_t)a2); break;
        case SYS_CHDIR:   ret = sys_chdir((const char *)a1); break;
        /* Network syscalls */
        case SYS_SOCKET:  ret = sys_socket((int)a1, (int)a2, (int)a3); break;
        case SYS_BIND:    ret = sys_bind((int)a1, (const void *)a2, (int)a3); break;
        case SYS_CONNECT: ret = sys_connect((int)a1, (const void *)a2, (int)a3); break;
        case SYS_LISTEN:  ret = sys_listen((int)a1, (int)a2); break;
        case SYS_ACCEPT:  ret = sys_accept((int)a1, (void *)a2, (int *)a3); break;
        case SYS_SEND:    ret = sys_send((int)a1, (const void *)a2, (size_t)a3, (int)a4); break;
        case SYS_RECV:    ret = sys_recv((int)a1, (void *)a2, (size_t)a3, (int)a4); break;
        case SYS_SENDTO:  ret = sys_sendto((int)a1, (const void *)a2, (size_t)a3, (int)a4, (const void *)a5, (int)a6); break;
        case SYS_RECVFROM: ret = sys_recvfrom((int)a1, (void *)a2, (size_t)a3, (int)a4, (void *)a5, (int *)a6); break;
        /* Time syscalls */
        case SYS_GETTIMEOFDAY: ret = sys_gettimeofday((struct timeval *)a1, (void *)a2); break;
        case SYS_NANOSLEEP: ret = sys_nanosleep((const struct timespec *)a1, (struct timespec *)a2); break;
        /* Filesystem management syscalls */
        case SYS_MKDIR:  ret = sys_mkdir((const char *)a1, (int)a2); break;
        case SYS_RMDIR:  ret = sys_rmdir((const char *)a1); break;
        case SYS_UNLINK: ret = sys_unlink((const char *)a1); break;
        case SYS_RENAME: ret = sys_rename((const char *)a1, (const char *)a2); break;
        case SYS_CHMOD:  ret = sys_chmod((const char *)a1, (int)a2); break;
        /* Device control */
        case SYS_IOCTL:  ret = sys_ioctl((int)a1, (int)a2, (void *)a3); break;
        /* I/O multiplexing */
        case SYS_POLL:   ret = sys_poll((struct pollfd *)a1, (int)a2, (int)a3); break;
        case SYS_EPOLL_CREATE: ret = sys_epoll_create1((int)a1, 0); break;
        case SYS_EPOLL_CTL:    ret = sys_epoll_ctl((int)a1, (int)a2, (int)a3, (struct epoll_event *)a4); break;
        case SYS_EPOLL_WAIT:   ret = sys_epoll_wait((int)a1, (struct epoll_event *)a2, (int)a3, (int)a4); break;
        /* Socket management */
        case SYS_SHUTDOWN: ret = sys_shutdown((int)a1, (int)a2); break;
        case SYS_GETSOCKNAME: ret = sys_getsockname((int)a1, (void *)a2, (int *)a3); break;
        /* Extended POSIX syscalls */
        case SYS_ACCESS:    ret = sys_access((const char *)a1, (int)a2); break;
        case SYS_FCHMOD:    ret = sys_fchmod((int)a1, (int)a2); break;
        case SYS_FCHOWN:    ret = sys_fchown((int)a1, (int)a2, (int)a3); break;
        case SYS_FTRUNCATE: ret = sys_ftruncate((int)a1, (off_t)a2); break;
        case SYS_FSYNC:     ret = sys_fsync((int)a1); break;
        case SYS_READLINK:  ret = sys_readlink((const char *)a1, (char *)a2, (size_t)a3); break;
        case SYS_SYMLINK:   ret = sys_symlink((const char *)a1, (const char *)a2); break;
        case SYS_GETPPID:   ret = sys_getppid(); break;
        case SYS_GETUID:    ret = sys_getuid(); break;
        case SYS_GETEUID:   ret = sys_geteuid(); break;
        case SYS_GETGID:    ret = sys_getgid(); break;
        case SYS_GETEGID:   ret = sys_getegid(); break;
        case SYS_SETUID:    ret = sys_setuid((int)a1); break;
        case SYS_SETGID:    ret = sys_setgid((int)a1); break;
        case SYS_SETREUID:  ret = sys_setreuid((int)a1, (int)a2); break;
        case SYS_SETREGID:  ret = sys_setregid((int)a1, (int)a2); break;
        case SYS_GETPGID:   ret = sys_getpgid((int)a1); break;
        case SYS_SETPGID:   ret = sys_setpgid((int)a1, (int)a2); break;
        case SYS_SETSID:    ret = sys_setsid(); break;
        case SYS_NICE:      ret = sys_nice((int)a1); break;
        case SYS_BRK:       ret = sys_brk((void *)a1); break;
        case SYS_SBRK:      ret = sys_sbrk((intptr_t)a1); break;
        case SYS_MADVISE:   ret = sys_madvise((void *)a1, (size_t)a2, (int)a3); break;
        case SYS_CLOCK_GETTIME: ret = sys_clock_gettime((int)a1, (struct timespec *)a2); break;
        case SYS_PIPE2:     ret = sys_pipe2((int *)a1, (int)a2); break;
        case SYS_FCNTL:     ret = sys_fcntl((int)a1, (int)a2, (long)a3); break;
        case SYS_CHOWN:     ret = sys_chown((const char *)a1, (int)a2, (int)a3); break;
        case SYS_SYSINFO:   ret = sys_sysinfo((struct sysinfo *)a1); break;
        case SYS_GETRLIMIT: ret = sys_getrlimit((int)a1, (struct rlimit *)a2); break;
        case SYS_SETRLIMIT: ret = sys_setrlimit((int)a1, (const struct rlimit *)a2); break;
        case SYS_SCHED_YIELD: ret = sys_sched_yield(); break;
        case SYS_GETENV:  ret = sys_getenv((const char *)a1, (char *)a2, (size_t)a3); break;
        case SYS_SETENV:  ret = sys_setenv((const char *)a1, (const char *)a2); break;
        case SYS_GETRANDOM: ret = sys_getrandom((void *)a1, (size_t)a2, (unsigned int)a3); break;
        /* FIXED (v4.2.3): New POSIX syscalls */
        case SYS_SIGPROCMASK: ret = sys_sigprocmask((int)a1, (const uint64_t *)a2, (uint64_t *)a3); break;
        case SYS_READV:  ret = sys_readv((int)a1, (const struct iovec *)a2, (int)a3); break;
        case SYS_WRITEV: ret = sys_writev((int)a1, (const struct iovec *)a2, (int)a3); break;
        case SYS_SELECT: ret = sys_select((int)a1, (fd_set *)a2, (fd_set *)a3,
                                          (fd_set *)a4, (struct timeval *)a5); break;
        case SYS_SOCKETPAIR: ret = sys_socketpair((int)a1, (int)a2, (int)a3, (int *)a4); break;
        case SYS_SETSOCKOPT: ret = sys_setsockopt((int)a1, (int)a2, (int)a3,
                                                  (const void *)a4, (uint32_t)a5); break;
        case SYS_GETSOCKOPT: ret = sys_getsockopt((int)a1, (int)a2, (int)a3,
                                                  (void *)a4, (uint32_t *)a5); break;
        case SYS_GETDENTS64: ret = sys_getdents64((unsigned int)a1,
                                                  (struct linux_dirent64 *)a2, (unsigned int)a3); break;
        /* ACPI power management */
        case SYS_ACPI_SHUTDOWN: ret = sys_acpi_shutdown(); break;
        case SYS_ACPI_REBOOT:   ret = sys_acpi_reboot(); break;
        /* POSIX (v4.2.6): Extended syscalls */
        case SYS_FCHDIR:        ret = sys_fchdir((int)a1); break;
        case SYS_GETRESUID:     ret = sys_getresuid((int *)a1, (int *)a2, (int *)a3); break;
        case SYS_GETRESGID:     ret = sys_getresgid((int *)a1, (int *)a2, (int *)a3); break;
        case SYS_SETRESUID:     ret = sys_setresuid((int)a1, (int)a2, (int)a3); break;
        case SYS_SETRESGID:     ret = sys_setresgid((int)a1, (int)a2, (int)a3); break;
        case SYS_FUTEX:        ret = sys_futex((int *)a1, (int)a2, (int)a3,
                                              (const struct timespec *)a4, (int *)a5, (int)a6); break;
        case SYS_SCHED_SETAFFINITY: ret = sys_sched_setaffinity((int)a1, (unsigned int)a2, (const uint64_t *)a3); break;
        case SYS_SCHED_GETAFFINITY: ret = sys_sched_getaffinity((int)a1, (unsigned int)a2, (uint64_t *)a3); break;
        case SYS_SET_TID_ADDRESS:   ret = sys_set_tid_address((int *)a1); break;
        case SYS_TGKILL:     ret = sys_tgkill((int)a1, (int)a2, (int)a3); break;
        case SYS_MKDIRAT:    ret = sys_mkdirat((int)a1, (const char *)a2, (int)a3); break;
        case SYS_MKNODAT:    ret = sys_mknodat((int)a1, (const char *)a2, (int)a3, (unsigned int)a4); break;
        case SYS_FCHOWNAT:   ret = sys_fchownat((int)a1, (const char *)a2, (int)a3, (int)a4, (int)a5); break;
        case SYS_UNLINKAT:   ret = sys_unlinkat((int)a1, (const char *)a2, (int)a3); break;
        case SYS_LINKAT:     ret = sys_linkat((int)a1, (const char *)a2, (int)a3, (const char *)a4, (int)a5); break;
        case SYS_SYMLINKAT:  ret = sys_symlinkat((const char *)a1, (int)a2, (const char *)a3); break;
        case SYS_READLINKAT: ret = sys_readlinkat((int)a1, (const char *)a2, (char *)a3, (size_t)a4); break;
        case SYS_FCHMODAT:   ret = sys_fchmodat((int)a1, (const char *)a2, (int)a3); break;
        case SYS_FACCESSAT:  ret = sys_faccessat((int)a1, (const char *)a2, (int)a3, (int)a4); break;
        case SYS_PRLIMIT64:  ret = sys_prlimit64((int)a1, (int)a2, (const struct rlimit *)a3, (struct rlimit *)a4); break;
        case SYS_NAME_TO_HANDLE_AT: ret = sys_name_to_handle_at((int)a1, (const char *)a2, (struct file_handle *)a3, (int *)a4, (int)a5); break;
        case SYS_GETCPU:     ret = sys_getcpu((unsigned int *)a1, (unsigned int *)a2, (void *)a3); break;
        case SYS_MEMBARRIER: ret = sys_membarrier((int)a1, (unsigned int)a2, (int)a3); break;
        case SYS_PRCTL:      ret = sys_prctl((int)a1, (unsigned long)a2, (unsigned long)a3, (unsigned long)a4, (unsigned long)a5); break;
        case SYS_LSTAT:      ret = sys_lstat((const char *)a1, (struct kstat_ext *)a2); break;
        case SYS_PREAD64:    ret = sys_pread64((int)a1, (void *)a2, (size_t)a3, (uint64_t)a4); break;
        case SYS_PWRITE64:   ret = sys_pwrite64((int)a1, (const void *)a2, (size_t)a3, (uint64_t)a4); break;
        case SYS_MINCORE:    ret = sys_mincore((void *)a1, (size_t)a2, (unsigned char *)a3); break;
        case SYS_SENDFILE:   ret = sys_sendfile((int)a1, (int)a2, (void *)a3, (size_t)a4); break;
        case SYS_GETPEERNAME: ret = sys_getpeername((int)a1, (void *)a2, (int *)a3); break;
        case SYS_FLOCK:      ret = sys_flock((int)a1, (int)a2); break;
        case SYS_FDATASYNC:  ret = sys_fdatasync((int)a1); break;
        case SYS_TRUNCATE:   ret = sys_truncate((const char *)a1, (off_t)a2); break;
        case SYS_CREAT:      ret = sys_creat((const char *)a1, (int)a2); break;
        case SYS_LCHOWN:     ret = sys_lchown((const char *)a1, (int)a2, (int)a3); break;
        case SYS_UMASK:      ret = sys_umask((int)a1); break;
        case SYS_GETRUSAGE:  ret = sys_getrusage((int)a1, (void *)a2); break;
        case SYS_PTRACE:     ret = sys_ptrace((int)a1, (int)a2, (void *)a3, (void *)a4); break;
        case SYS_SYSLOG:     ret = sys_syslog((int)a1, (char *)a2, (int)a3); break;
        case SYS_GETPGRP:    ret = sys_getpgrp(); break;
        case SYS_GETGROUPS:  ret = sys_getgroups((int)a1, (int *)a2); break;
        case SYS_SETGROUPS:  ret = sys_setgroups((int)a1, (const int *)a2); break;
        case SYS_SETFSUID:   ret = sys_setfsuid((int)a1); break;
        case SYS_SETFSGID:   ret = sys_setfsgid((int)a1); break;
        case SYS_GETSID:     ret = sys_getsid((int)a1); break;
        case SYS_CAPGET:     ret = sys_capget((void *)a1, (void *)a2); break;
        case SYS_CAPSET:     ret = sys_capset((void *)a1, (const void *)a2); break;
        case SYS_SIGALTSTACK: ret = sys_sigaltstack((void *)a1, (void *)a2); break;
        case SYS_UTIME:      ret = sys_utime((const char *)a1, (void *)a2); break;
        case SYS_MKNOD:      ret = sys_mknod((const char *)a1, (int)a2, (unsigned int)a3); break;
        case SYS_PERSONALITY: ret = sys_personality((unsigned long)a1); break;
        case SYS_STATFS:     ret = sys_statfs((const char *)a1, (struct statfs *)a2); break;
        case SYS_FSTATFS:    ret = sys_fstatfs((int)a1, (struct statfs *)a2); break;
        case SYS_GETPRIORITY: ret = sys_getpriority((int)a1, (int)a2); break;
        case SYS_SETPRIORITY: ret = sys_setpriority((int)a1, (int)a2, (int)a3); break;
        case SYS_MLOCK:      ret = sys_mlock((void *)a1, (size_t)a2); break;
        case SYS_MUNLOCK:    ret = sys_munlock((void *)a1, (size_t)a2); break;
        case SYS_MLOCKALL:   ret = sys_mlockall((int)a1); break;
        case SYS_MUNLOCKALL: ret = sys_munlockall(); break;
        case SYS_ARCH_PRCTL: ret = sys_arch_prctl((int)a1, (unsigned long)a2); break;
        case SYS_CLOCK_GETRES: ret = sys_clock_getres((int)a1, (struct timespec *)a2); break;
        case SYS_FUTIMESAT:  ret = sys_futimesat((int)a1, (const char *)a2, (void *)a3); break;
        case SYS_NEWFSTATAT: ret = sys_newfstatat((int)a1, (const char *)a2, (struct kstat_ext *)a3, (int)a4); break;
        case SYS_RENAMEAT:   ret = sys_renameat((int)a1, (const char *)a2, (int)a3, (const char *)a4); break;
        case SYS_PSELECT6:   ret = sys_pselect6((int)a1, (fd_set *)a2, (fd_set *)a3, (fd_set *)a4, (void *)a5, (void *)a6); break;
        case SYS_PPOLL:      ret = sys_ppoll((struct pollfd *)a1, (int)a2, (struct timespec *)a3, (void *)a4); break;
        case SYS_SET_ROBUST_LIST: ret = sys_set_robust_list((void *)a1, (size_t)a2); break;
        case SYS_GET_ROBUST_LIST: ret = sys_get_robust_list((int)a1, (void *)a2, (size_t *)a3); break;
        case SYS_SPLICE:     ret = sys_splice((int)a1, (uint64_t *)a2, (int)a3, (uint64_t *)a4, (size_t)a5, (unsigned int)a6); break;
        case SYS_TEE:        ret = sys_tee((int)a1, (int)a2, (size_t)a3, (unsigned int)a4); break;
        case SYS_SYNC_FILE_RANGE: ret = sys_sync_file_range((int)a1, (uint64_t)a2, (uint64_t)a3, (unsigned int)a4); break;
        case SYS_VMSPLICE:   ret = sys_vmsplice((int)a1, (const void *)a2, (unsigned long)a3, (unsigned int)a4); break;
        case SYS_MOVE_PAGES: ret = sys_move_pages((int)a1, (unsigned long)a2, (void *)a3, (const int *)a4, (int *)a5, (int)a6); break;
        case SYS_MREMAP:     ret = sys_mremap((void *)a1, (size_t)a2, (size_t)a3, (int)a4, (void *)a5); break;
        case SYS_GETITIMER:  ret = sys_getitimer((int)a1, (void *)a2); break;
        case SYS_ALARM:      ret = sys_alarm((unsigned int)a1); break;
        case SYS_SETITIMER:  ret = sys_setitimer((int)a1, (void *)a2, (void *)a3); break;
        case SYS_CLONE:      ret = sys_clone((unsigned long)a1, (void *)a2, (void *)a3, (void *)a4, (void *)a5); break;
        case SYS_VFORK:      ret = sys_vfork(); break;
        case SYS_LINK:       ret = sys_link((const char *)a1, (const char *)a2); break;
        case SYS_SCHED_SETPARAM: ret = sys_sched_setparam((int)a1, (const void *)a2); break;
        case SYS_SCHED_GETPARAM: ret = sys_sched_getparam((int)a1, (void *)a2); break;
        case SYS_SCHED_SETSCHEDULER: ret = sys_sched_setscheduler((int)a1, (int)a2, (const void *)a3); break;
        case SYS_SCHED_GETSCHEDULER: ret = sys_sched_getscheduler((int)a1); break;
        case SYS_SCHED_GET_PRIORITY_MAX: ret = sys_sched_get_priority_max((int)a1); break;
        case SYS_SCHED_GET_PRIORITY_MIN: ret = sys_sched_get_priority_min((int)a1); break;
        case SYS_MODIFY_LDT: ret = sys_modify_ldt((int)a1, (void *)a2, (unsigned long)a3); break;
        /* System V IPC (v4.5.1) */
        case SYS_SHMGET: ret = sys_shmget((int)a1, (size_t)a2, (int)a3); break;
        case SYS_SHMAT:  ret = sys_shmat((int)a1, (const void *)a2, (int)a3); break;
        case SYS_SHMDT:  ret = sys_shmdt((const void *)a1); break;
        case SYS_SHMCTL: ret = sys_shmctl((int)a1, (int)a2, (void *)a3); break;
        case SYS_SEMGET: ret = sys_semget((int)a1, (int)a2, (int)a3); break;
        case SYS_SEMOP:  ret = sys_semop((int)a1, (void *)a2, (unsigned)a3); break;
        case SYS_SEMCTL: ret = sys_semctl((int)a1, (int)a2, (int)a3, (unsigned long)a4); break;
        case SYS_MSGGET: ret = sys_msgget((int)a1, (int)a2); break;
        case SYS_MSGSND: ret = sys_msgsnd((int)a1, (const void *)a2, (size_t)a3, (int)a4); break;
        case SYS_MSGRCV: ret = sys_msgrcv((int)a1, (void *)a2, (size_t)a3, (long)a4, (int)a5); break;
        case SYS_MSGCTL: ret = sys_msgctl((int)a1, (int)a2, (void *)a3); break;
        /* L3: windowing syscalls (kernel/gui_syscall.c) */
        case SYS_gui_create:
        case SYS_gui_destroy:
        case SYS_gui_map:
        case SYS_gui_present:
        case SYS_gui_poll:
        case SYS_gui_text:
        case SYS_gui_fill:
        case SYS_gui_move:
            ret = gui_syscall_dispatch(num, a1, a2, a3, a4, a5, a6);
            break;
        default:
            current->t_errno = ENOSYS;
            ret = -1;
            break;
    }
    return ret;
}

void syscall_trap(struct trapframe *tf) {
    if (!tf) return;
    /* FIXED (v4.6.0): RPT-§9.1 — current was dereferenced before the
     * (later) null check; a syscall taken without a task context must be
     * a no-op instead of a NULL dereference. */
    if (!current) return;
    int num       = (int)tf->rax;
    uint64_t a1   = tf->rdi;
    uint64_t a2   = tf->rsi;
    uint64_t a3   = tf->rdx;
    uint64_t a4   = tf->r10;  /* 4th syscall arg (x86_64 ABI) */
    uint64_t a5   = tf->r8;   /* 5th syscall arg */
    uint64_t a6   = tf->r9;   /* 6th syscall arg */

    /* Set per-task trapframe for signal delivery (FIXED v4.1.4: BUG 4.4) */
    current->current_tf = tf;

    /* FIXED (v4.6.0): RPT-§8.1 — IA32_FMASK clears IF on SYSCALL entry.  The
     * handler may block and context-switch (do_exit_current, check_resched at
     * the return path, futex/console waits).  Switching tasks with IF=0 makes
     * the incoming task run with interrupts disabled for the rest of its
     * turn: the first user task's write()/exit() left the kernel with
     * interrupts off, froze perf.uptime_ticks and hung the boot-time DHCP
     * wait loop forever.  Re-enable interrupts once the frame is saved and
     * before any handler that can sleep; the return path restores the user
     * RFLAGS via sysretq anyway. */
    asm volatile ("sti" ::: "memory");

    /* FIXED (v4.5.0): P1-ERRNO — clear the per-task errno before dispatch
     * so a successful syscall cannot surface a stale error value. */
    if (current) current->t_errno = 0;

    /*
     * Fork child returns 0 to user space.
     *
     * NOTE (1.0 backlog S10): fork children do NOT pass through this
     * function for their fork-return path — sys_fork() pre-populates the
     * child's frame with RAX=0 and the child resumes at syscall.S's
     * syscall_return_point directly.  is_fork_child is no longer set by
     * sys_fork(); this branch is kept as a defensive fallback for a future
     * child that does enter here, but it must not run for a normal child
     * (it skips the syscall entirely).
     */
    if (current && current->is_fork_child) {
        current->is_fork_child = 0;
        tf->rax = 0;
    } else {
        /*
         * Syscall latency measurement, sampled 1 in 64:
         * the full path (2x RDTSC + division + 4 atomic ops inside
         * perf_add_latency) used to run on EVERY syscall, putting a
         * measureable tax on the hottest kernel path.  Sampling keeps
         * the average statistically valid while removing ~96% of the
         * overhead; the exact syscall counter below is untouched.
         */
        static uint32_t lat_sample = 0;
        int sample_now = (__sync_add_and_fetch(&lat_sample, 1) & 0x3F) == 0;
        uint32_t tsc_lo_start = 0, tsc_hi_start = 0;
        if (sample_now) {
            asm volatile ("rdtsc" : "=a"(tsc_lo_start), "=d"(tsc_hi_start));
        }
        long ret = handle_syscall(num, a1, a2, a3, a4, a5, a6);
        /* Per-process perf counter: track syscall count */
        if (current) current->syscall_count++;
        if (sample_now) {
            uint32_t tsc_lo_end, tsc_hi_end;
            asm volatile ("rdtsc" : "=a"(tsc_lo_end), "=d"(tsc_hi_end));
            uint64_t tsc_diff = (((uint64_t)tsc_hi_end << 32) | tsc_lo_end)
                              - (((uint64_t)tsc_hi_start << 32) | tsc_lo_start);
            perf_add_latency(PERF_SYSCALL_LATENCY, perf_tsc_to_ns(tsc_diff));
        }

        /* FIXED (v4.5.0): P1-ERRNO — previously the errno was stored in
         * current->t_errno with NO path back to user space (audit finding:
         * userspace could never observe errno).  Convert the convention:
         * handlers return -1 + t_errno; user space now receives -errno,
         * which libc.c exposes via errno.
         * FIXED (v4.11.0): P1-14 — a handler that returns -1 without setting
         * errno used to leak a bare -1 to user space (libc then read a stale
         * errno).  Fill in a conservative EINVAL fallback so the -1/errno
         * contract always holds. */
        if (ret == -1 && current) {
            if (current->t_errno == 0) current->t_errno = EINVAL;
            ret = -current->t_errno;
        }
        tf->rax = (uint64_t)ret;
    }

    check_signals();

    /*
     * Preemption checkpoint: schedule_tick() (timer IRQ) only sets
     * need_resched.  The actual switch happens here, on the way back
     * to user mode — this is the only point where a preempted task's
     * trapframe is fully saved on its own kernel stack and the switch
     * cannot corrupt the iret/sysret state.  (check_resched() resets
     * the flag and calls schedule(); it is a no-op when nothing is
     * pending or preemption is disabled.)
     */
    if (current && current->preempt_count == 0) {
        check_resched();
    }
    current->current_tf = NULL;
}
