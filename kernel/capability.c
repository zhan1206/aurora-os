/*
 * capability.c - File descriptor capability system (Vision §3 foundation)
 *
 * Extends the simple fd_table with capability flags per descriptor.
 * Each fd now stores a cap_entry { file*, caps } instead of raw file*.
 *
 * Design:
 *   - fd_alloc now takes capability flags as a parameter.
 *   - fd_check_cap enforces capability checks before operations.
 *   - fd_derive creates a new fd with reduced capabilities.
 *   - fd_send transfers an fd to another process (capability passing).
 *
 * NOTE: This module is currently a forward-looking design.
 * The existing fd_table in file.c uses raw uintptr_t to store file*
 * pointers. The capability system wraps them in cap_entry structs
 * with additional permission flags.
 *
 * Migration path:
 *   Phase 1 (current): cap_fd_* functions coexist with fd_* functions.
 *   Phase 2: integrate cap_entry into fd_table natively.
 *   Phase 3: all syscall paths enforce capability checks.
 */
#include "capability.h"
#include "sched.h"
#include "fs.h"
#include "vfs.h"
#include "include/log.h"
#include "mem.h"
#include <string.h>

/* Maximum file descriptors per process — defined in sched.h as MAX_FDS */

/*
 * We store cap_entry in the task's fd_table.
 * sched.h currently has uintptr_t fd_table[MAX_FDS].
 * For backward compatibility, we reinterpret the uintptr_t as
 * storing a pointer to cap_entry (allocated via kmalloc).
 *
 * WARNING: cap_fd_* and fd_* (file.c) share the same fd_table but use
 * different pointer types. fd_alloc stores raw file* pointers, while
 * cap_fd_alloc stores cap_entry* wrappers. The two systems are NOT
 * interoperable — mixing them will cause vfs_close to be called on
 * a cap_entry* pointer, leading to memory corruption.
 *
 * Currently, only fd_* (file.c) is used by the syscall path.
 * cap_fd_* is reserved for future capability-based security model.
 *
 * Upgrade path: change fd_table to struct cap_entry fd_table[MAX_FDS]
 * when all callers are migrated. The cap_entry struct would embed the
 * file pointer and capability flags inline without separate allocation.
 */

/* ================================================================
 * fd_table with capability support
 *
 * NOTE: fd_table_init is provided by file.c (initializes all slots to -1).
 * The cap_fd_alloc below allocates a cap_entry wrapper per fd.
 * ================================================================ */

/*
 * Allocate a new fd with given capabilities.
 * Returns fd number, or -1 on failure.
 */

/* Forward declaration used by cap_fd_alloc's permission check */
static struct cap_entry *cap_get(struct task_struct *t, int fd);

int cap_fd_alloc(struct task_struct *t, void *filp, uint32_t caps) {
    if (!t || !filp) return -1;

    /*
     * FIXED (v4.2.1): Permission validation — a process can only
     * assign capabilities that it already possesses (or is a subset
     * thereof).  PID 1 (init) is exempt and can assign any caps.
     * Without this check, any process could self-escalate privileges
     * by assigning arbitrary capabilities to its own fds.
     * (BUG-SEC-H6)
     */
    if (t->pid != 1) {
        /* Iterate the process's existing fd_table to find the
         * union of all capabilities it currently holds. */
        uint32_t held_caps = 0;
        for (int i = 0; i < MAX_FDS; i++) {
            if (t->fd_table[i] != (uintptr_t)-1) {
                struct cap_entry *e = cap_get(t, i);
                if (e) held_caps |= e->caps;
            }
        }
        /* The requested caps must be a subset of held_caps */
        if ((caps & ~held_caps) != 0) {
            log_printf(LOG_LEVEL_WARN,
                       "cap: pid %d tried to escalate caps 0x%x (held 0x%x)\n",
                       t->pid, caps, held_caps);
            return -1;
        }
    }

    /*
     * NOTE: Currently any process can allocate capabilities via cap_fd_alloc.
     * In a production system, this should be restricted: only root (PID 1)
     * or the process itself should be allowed to modify its own capabilities.
     * This is a known limitation of the current capability model.
     */

    /*
     * ARCHITECTURAL LIMITATION: cap_fd_* and fd_* (file.c) share the same
     * fd_table (uintptr_t fd_table[MAX_FDS]) but store different pointer
     * types — cap_fd_alloc stores cap_entry* wrappers while fd_alloc stores
     * raw file* pointers.  The two systems are NOT interoperable; mixing
     * them will cause type confusion.  The magic field (CAP_ENTRY_MAGIC) in
     * cap_get() mitigates this by rejecting non-cap entries, but the
     * fundamental fix is to change fd_table to a union or typed array.
     */

    struct cap_entry *entry = (struct cap_entry *)kmalloc(sizeof(*entry));
    if (!entry) return -1;
    entry->magic = CAP_ENTRY_MAGIC;  /* Bug #13: set magic for type-safety check */
    entry->file = filp;
    entry->caps = caps;

    /* FIXED (v4.5.1): P0-FD-RESERVE — same as cap_fd_open: the console
     * fds 0/1/2 must never be allocated to files. */
    for (int i = 3; i < MAX_FDS; ++i) {
        if (t->fd_table[i] == (uintptr_t)-1) {
            t->fd_table[i] = (uintptr_t)entry;
            return i;
        }
    }

    kfree(entry);
    return -1;  /* table full */
}

/* FIXED (v4.5.1): P1-CAP-INTEGRATION — open() path: acquire a fresh
 * capability entry without the escalation check (the caps come from
 * the open flags, so nothing is being "escalated"). */
int cap_fd_open(struct task_struct *t, void *filp, uint32_t caps) {
    if (!t || !filp) return -1;

    struct cap_entry *entry = (struct cap_entry *)kmalloc(sizeof(*entry));
    if (!entry) return -1;
    entry->magic = CAP_ENTRY_MAGIC;
    entry->file = filp;
    entry->caps = caps;

    /* FIXED (v4.5.1): P0-FD-RESERVE — fds 0/1/2 are the console
     * (stdin/stdout/stderr) and sys_read/sys_write handle them by
     * NUMBER before the fd table.  Handing them out to files made
     * userspace `wc`/`cat`/`mem` read the console instead of the file
     * and block forever, eating subsequent input.  Allocate from 3. */
    for (int i = 3; i < MAX_FDS; ++i) {
        if (t->fd_table[i] == (uintptr_t)-1) {
            t->fd_table[i] = (uintptr_t)entry;
            return i;
        }
    }
    kfree(entry);
    return -1;
}

/* Get the cap_entry for an fd */
static struct cap_entry *cap_get(struct task_struct *t, int fd) {
    if (!t || fd < 0 || fd >= MAX_FDS) return NULL;
    if (t->fd_table[fd] == (uintptr_t)-1) return NULL;

    /* Bug #13: verify magic to prevent type confusion with raw file pointers */
    struct cap_entry *entry = (struct cap_entry *)t->fd_table[fd];
    if (entry->magic != CAP_ENTRY_MAGIC) return NULL;
    return entry;
}

/* Get the file pointer for an fd */
void *cap_fd_get_file(struct task_struct *t, int fd) {
    struct cap_entry *entry = cap_get(t, fd);
    return entry ? entry->file : NULL;
}

/* Close an fd and free the cap_entry */
int cap_fd_close(struct task_struct *t, int fd) {
    struct cap_entry *entry = cap_get(t, fd);
    if (!entry) return -1;

    vfs_close((struct file *)entry->file);
    kfree(entry);
    t->fd_table[fd] = (uintptr_t)-1;
    return 0;
}

/* Close all fds for a task */
void cap_fd_close_all(struct task_struct *t) {
    if (!t) return;
    for (int i = 0; i < MAX_FDS; ++i) {
        if (t->fd_table[i] != (uintptr_t)-1) {
            struct cap_entry *entry = (struct cap_entry *)t->fd_table[i];
            /* Bug #13: skip non-cap entries (raw file pointers from fd_* system) */
            if (entry->magic != CAP_ENTRY_MAGIC) continue;
            /* Invalidate the fd_table entry first to prevent UAF if a
             * callback during vfs_close accesses the fd_table. */
            t->fd_table[i] = (uintptr_t)-1;
            vfs_close((struct file *)entry->file);
            kfree(entry);
        }
    }
}

/* ================================================================
 * Capability checks
 * ================================================================ */

/* FIXED (v4.5.0): SEC-CAP — real kill permission.  The old no-op
 * allowed every signal from every task.  POSIX semantics: root
 * (euid 0) may kill anything; otherwise the caller must target itself
 * or a process with the same effective UID.  A nonexistent target
 * returns "allowed" so the kill path itself reports ESRCH. */
int cap_can_kill(struct task_struct *caller, int target_pid) {
    if (!caller) return 0;
    if (caller->euid == 0) return 1;
    if (target_pid == caller->pid) return 1;

    struct task_struct *t = find_task_by_pid(target_pid);
    if (!t) return 1;  /* let do_sys_kill() report ESRCH */
    if (t == caller) return 1;
    if (t->euid == caller->euid) return 1;
    return 0;
}

/* FIXED (v4.5.0): SEC-CAP — real setuid permission. */
int cap_can_setuid(struct task_struct *caller, int new_uid) {
    (void)new_uid;
    if (!caller) return 0;
    if (caller->euid == 0) return 1;
    if (cap_has_capability(CAP_SETUID)) return 1;
    return 0;
}

/* FIXED (v4.5.0): SEC-CAP — real chown permission. */
int cap_can_chown(struct task_struct *caller, const char *path, int uid, int gid) {
    (void)path; (void)uid; (void)gid;
    if (!caller) return 0;
    if (caller->euid == 0) return 1;
    if (cap_has_capability(CAP_CHOWN)) return 1;
    return 0;
}

/* FIXED (v4.3.2): CAP-001 — Check if current task has a capability.
 * Returns 1 if the task has the capability, 0 otherwise. */
int cap_has_capability(int cap) {
    if (!current) return 0;
    if (current->cap_effective & (1ULL << cap)) return 1;
    if (current->cap_permitted & (1ULL << cap)) return 1;
    return 0;
}

int fd_check_cap(int fd, uint32_t required) {
    struct cap_entry *entry = cap_get(current, fd);
    if (!entry) return -1;
    /*
     * KNOWN LIMITATION: This check only verifies the capability type
     * (flags in entry->caps), not the resource ID.  A full capability
     * system would also check that the fd refers to the expected resource
     * (e.g., a specific file or socket) before granting access.
     */
    if ((entry->caps & required) != required) {
        log_printf(LOG_LEVEL_WARN, "cap: fd %d lacks required caps 0x%x (has 0x%x)\n",
                   fd, required, entry->caps);
        return -1;
    }
    return 0;
}

/* ================================================================
 * Capability derivation and transfer
 * ================================================================ */

int fd_derive(int old_fd, uint32_t new_caps) {
    struct cap_entry *entry = cap_get(current, old_fd);
    if (!entry) return -1;

    /* New caps must be a subset of existing caps */
    if ((new_caps & ~entry->caps) != 0) {
        log_printf(LOG_LEVEL_WARN, "cap: fd_derive %d: requested 0x%x > existing 0x%x\n",
                   old_fd, new_caps, entry->caps);
        return -1;
    }

    /* Increment file refcount since both fds now share the same file */
    vfs_file_dup((struct file *)entry->file);

    /* Allocate new fd with reduced capabilities, same file pointer */
    int new_fd = cap_fd_alloc(current, entry->file, new_caps);
    /*
     * FIXED (v4.2.1): If cap_fd_alloc fails, we must decrement the
     * refcount that vfs_file_dup incremented.  Otherwise the file
     * will never be closed, causing a refcount leak.  (BUG-SEC-M5)
     */
    if (new_fd < 0) {
        vfs_close((struct file *)entry->file);
    }
    return new_fd;
}

/*
 * FIXED (v4.2.0): fd_send permission hardening.
 * Previously, any process with CAP_SEND on an fd could send it to ANY
 * target process, enabling privilege escalation and process isolation
 * bypass.  The fix adds the following checks:
 *   1. Sender must have CAP_SEND on the fd (already required).
 *   2. Target must be a child process of the sender (or self).
 *      This prevents arbitrary fd injection into unrelated processes.
 *   3. Target must be in a valid state (not DEAD or ZOMBIE).
 *   4. Sender PID 1 (init) may send to any process.
 * (Top 10 #10)
 */
int fd_send(int fd, int target_pid) {
    struct cap_entry *entry = cap_get(current, fd);
    if (!entry) return -1;

    /* Must have CAP_SEND to transfer */
    if (!(entry->caps & CAP_SEND)) {
        log_printf(LOG_LEVEL_WARN, "cap: fd_send %d: lacks CAP_SEND\n", fd);
        return -1;
    }

    /* Cannot send to self */
    if (target_pid == current->pid) {
        log_printf(LOG_LEVEL_WARN, "cap: fd_send: cannot send fd to self\n");
        return -1;
    }

    struct task_struct *target = task_get_by_pid(target_pid);
    if (!target) return -1;

    /* Verify target is in a valid state */
    if (target->state == TASK_DEAD || target->state == TASK_ZOMBIE) {
        log_printf(LOG_LEVEL_WARN, "cap: fd_send: target pid %d is dead/zombie\n",
                   target_pid);
        /* REFCOUNT (v4.2.6): Release reference held by task_get_by_pid */
        task_put(target);
        return -1;
    }

    /*
     * Permission check: only allow sending to child processes.
     * PID 1 (init) is exempt and can send to any process.
     * This prevents arbitrary fd injection into unrelated processes
     * which would bypass process isolation.
     */
    if (current->pid != 1) {
        int is_child = 0;
        struct child_node *cn = current->children;
        while (cn) {
            if (cn->child && cn->child->pid == target_pid) {
                is_child = 1;
                break;
            }
            cn = cn->next;
        }
        if (!is_child) {
            log_printf(LOG_LEVEL_WARN,
                       "cap: fd_send: pid %d cannot send to pid %d (not a child)\n",
                       current->pid, target_pid);
            /* REFCOUNT (v4.2.6): Release reference held by task_get_by_pid */
            task_put(target);
            return -1;
        }
    }

    /* Allocate fd in target with same capabilities.
     * Since this is a transfer (not a copy), the file's refcount
     * doesn't change — ownership moves from sender to receiver.
     */
    uint32_t saved_caps = entry->caps;
    int new_fd = cap_fd_alloc(target, entry->file, entry->caps);
    if (new_fd < 0) {
        /* REFCOUNT (v4.2.6): Release reference held by task_get_by_pid */
        task_put(target);
        return -1;
    }

    /* Remove from sender (transfer, not copy) */
    kfree(entry);
    current->fd_table[fd] = (uintptr_t)-1;

    log_printf(LOG_LEVEL_DEBUG, "cap: sent fd %d -> pid %d as fd %d (caps=0x%x)\n",
               fd, target_pid, new_fd, saved_caps);
    /* REFCOUNT (v4.2.6): Release reference held by task_get_by_pid */
    task_put(target);
    return 0;
}
