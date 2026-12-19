/*
 * capability.c - File descriptor capability system + kernel capability checks
 *
 * Each descriptor opened through open() carries capability bits that
 * restrict what operations may be performed through it
 * (CAP_READ/CAP_WRITE/CAP_EXEC/CAP_SEND/CAP_SEEK/CAP_IOCTL).  The bits
 * are derived from the open flags and can only be DOWNGRADED through
 * fd_derive() - never escalated.
 *
 * FIXED (v4.6.0): RPT-§9.2 — two model defects are fixed here:
 *
 *  1. cap_fd_alloc() used to demand that the requested fd capability
 *     bits be a subset of the union of caps the task already holds.
 *     That was not a security boundary at all (any process that opened
 *     one ordinary file "held" READ|WRITE|SEEK|IOCTL, so the check was
 *     trivially true), and because a fresh child holds no fds it made
 *     every transfer (fd_send) fail.  Authority for a NEW descriptor
 *     comes from open() itself (the inode permission check plus the
 *     requested access mode); the real containment rule lives in
 *     fd_derive(), which forbids adding bits.  cap_fd_alloc() is now a
 *     plain wrapper that installs a kernel-created cap_entry.
 *
 *  2. fd_send() freed the sender's cap_entry and then cleared the
 *     fd_table slot - a dangling window in which the slot pointed at
 *     freed memory.  The receiver's entry is now allocated and
 *     installed first; on success the sender's slot is cleared (under
 *     fd_create_lock, via fd_entry_clear) BEFORE the wrapper is freed.
 *     On failure the sender keeps its descriptor.
 *
 * FIXED (v4.14.0): P2-15 - the v4.6.0 fix still left the two statements in
 * the wrong order (kfree(entry) first, then fd_entry_clear()); a CLONE_FILES
 * sibling looking the slot up in between hit freed memory.  The slot is now
 * cleared first so no lookup can observe the freed wrapper.
 *
 * Descriptor storage now uses the typed fd encoding from syscall.h
 * (FD_ENTRY_CAP), so capability fds are never confused with raw file
 * pointers, console tags, sockets or epoll instances.
 */
#include "capability.h"
#include "sched.h"
#include "fs.h"
#include "vfs.h"
#include "include/log.h"
#include "mem.h"
#include "syscall.h"   /* fd entry encoding + typed helpers (file.c) */
#include <string.h>

/* ================================================================
 * cap_entry construction / installation
 * ================================================================ */

static struct cap_entry *cap_entry_new(void *filp, uint32_t caps) {
    struct cap_entry *entry = (struct cap_entry *)kmalloc(sizeof(*entry));
    if (!entry) return NULL;
    entry->magic = CAP_ENTRY_MAGIC;
    entry->file  = filp;
    entry->caps  = caps;
    return entry;
}

/* Install a newly opened file with the given capability bits. */
int cap_fd_open(struct task_struct *t, void *filp, uint32_t caps) {
    if (!t || !filp) return -1;
    struct cap_entry *entry = cap_entry_new(filp, caps);
    if (!entry) return -1;
    int fd = fd_cap_install(t, entry);
    if (fd < 0) { kfree(entry); return -1; }
    return fd;
}

/* Allocate a capability-backed fd for a kernel-created file object.
 * (See the model note at the top: the old "subset of held caps" filter
 * was not a boundary and broke transfers; containment is enforced by
 * fd_derive() and by open() deriving caps from the access mode.) */
int cap_fd_alloc(struct task_struct *t, void *filp, uint32_t caps) {
    return cap_fd_open(t, filp, caps);
}

/* Get the cap_entry for an fd (NULL when the fd is not capability-backed). */
static struct cap_entry *cap_get(struct task_struct *t, int fd) {
    return fd_cap_entry(t, fd);
}

/* Get the file pointer for a capability-backed fd. */
void *cap_fd_get_file(struct task_struct *t, int fd) {
    struct cap_entry *entry = cap_get(t, fd);
    return entry ? entry->file : NULL;
}

/* Close an fd and free its cap_entry (goes through the typed dispatcher
 * so a non-capacity fd is rejected without touching it). */
int cap_fd_close(struct task_struct *t, int fd) {
    if (!cap_get(t, fd)) return -1;
    return fd_close(t, fd);
}

/* Close all capability-backed fds for a task. */
void cap_fd_close_all(struct task_struct *t) {
    if (!t) return;
    for (int i = 0; i < MAX_FDS; ++i) {
        if (cap_get(t, i)) (void)fd_close(t, i);
    }
}

/* ================================================================
 * Kernel capability checks (effective/permitted credential sets)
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
    /*
     * FIXED (v4.12.0): §6.A A3 — a non-positive pid is a process-group (or
     * broadcast) request.  find_task_by_pid() cannot resolve it, and the old
     * "no such task -> allow" fallback would have let any user signal any
     * group.  The verdict is therefore deferred: do_sys_kill() applies THIS
     * function to every group leader it actually targets, so the per-target
     * euid rule still decides.
     */
    if (target_pid <= 0) return 1;

    /*
     * FIXED (1.0): CAP-KILL-REFLEAK — find_task_by_pid() bumps ref_count
     * (sched.c), and every return path here dropped the pointer without a
     * matching task_put().  Each kill of a valid target therefore leaked
     * one reference permanently, so task_free() was unreachable and the
     * 8192-entry PID space eventually ran out.  Hold the reference for the
     * duration of the check and release it on every path.
     */
    struct task_struct *t = find_task_by_pid(target_pid);
    if (!t) return 1;  /* let do_sys_kill() report ESRCH */
    int allowed;
    if (t == caller) {
        allowed = 1;
    } else {
        allowed = (t->euid == caller->euid);
    }
    task_put(t);
    return allowed;
}

/* FIXED (v4.5.0): SEC-CAP — real setuid permission.
 * FIXED (v4.6.0): RPT-§4.2 — a task may always move between its own
 * real/effective/saved uid (POSIX rules for unprivileged setuid), but
 * moving to any other uid requires euid 0 or CAP_SETUID. */
int cap_can_setuid(struct task_struct *caller, int new_uid) {
    if (!caller) return 0;
    if (caller->euid == 0) return 1;
    if (new_uid < 0) return 0;
    if ((uint32_t)new_uid == caller->uid ||
        (uint32_t)new_uid == caller->euid ||
        (uint32_t)new_uid == caller->suid) return 1;
    return cap_has_capability(CAP_SETUID);
}

/* FIXED (v4.6.0): RPT-§4.2 — gid counterpart.  The setgid family used
 * cap_can_setuid(), which checked the wrong capability bit. */
int cap_can_setgid(struct task_struct *caller, int new_gid) {
    if (!caller) return 0;
    if (caller->euid == 0) return 1;
    if (new_gid < 0) return 0;
    if ((uint32_t)new_gid == caller->gid ||
        (uint32_t)new_gid == caller->egid ||
        (uint32_t)new_gid == caller->sgid) return 1;
    return cap_has_capability(CAP_SETGID);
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
 * Returns 1 if the task has the capability, 0 otherwise.
 * FIXED (v4.6.0): RPT-§9.2 — reject capability numbers outside 0..63;
 * `1ULL << cap` was undefined behaviour for cap >= 64 (and negative).
 * FIXED (v4.11.0): P2-24 — permission checks use the EFFECTIVE set only, as
 * on Linux.  The old fallback to cap_permitted meant a task that dropped a
 * capability from its effective set (capset may lower effective while keeping
 * permitted) still passed every capability-gated check: e.g. capset(eff=0,
 * perm=full incl. CAP_SETUID) then setuid(0) did not go through the effective
 * gate at all.  cap_permitted's real meaning is "the upper bound capset may
 * put back into effective" (Linux semantics), not "currently authorised". */
int cap_has_capability(int cap) {
    if (!current) return 0;
    if (cap < 0 || cap > 63) return 0;
    return (current->cap_effective & (1ULL << cap)) ? 1 : 0;
}

/* FIXED (v4.6.0): RPT-§4.2 — drop the privilege capabilities whenever
 * the effective uid becomes non-zero.  With create_task() starting from
 * an empty set and init being the only full-set task, this keeps the
 * capability model closed under setuid(): after a privilege drop the
 * task cannot re-acquire CAP_SETUID/SETGID/CHOWN/SYS_NICE. */
void cap_drop_privileged(struct task_struct *t) {
    if (!t) return;
    if (t->euid == 0) return;
    t->cap_effective &= ~CAP_FULL_SET;
    t->cap_permitted &= ~CAP_FULL_SET;
}

int fd_check_cap(int fd, uint32_t required) {
    struct cap_entry *entry = cap_get(current, fd);
    if (!entry) return -1;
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

    /* The real containment rule: a derived fd can never gain authority. */
    if ((new_caps & ~entry->caps) != 0) {
        log_printf(LOG_LEVEL_WARN, "cap: fd_derive %d: requested 0x%x > existing 0x%x\n",
                   old_fd, new_caps, entry->caps);
        return -1;
    }

    /* Increment file refcount since both fds now share the same file */
    vfs_file_dup((struct file *)entry->file);

    int new_fd = cap_fd_alloc(current, entry->file, new_caps);
    /* FIXED (v4.2.1): If cap_fd_alloc fails, undo the refcount increment,
     * otherwise the file is never closed (BUG-SEC-M5). */
    if (new_fd < 0) {
        vfs_close((struct file *)entry->file);
    }
    return new_fd;
}

/*
 * FIXED (v4.2.0): fd_send permission hardening.  The fd may only be
 * sent to a child of the sender (or any task when sender is init), and
 * the receiver must be alive.  The send is a transfer: ownership of the
 * underlying file reference moves to the receiver.
 *
 * FIXED (v4.6.0): RPT-§9.2 — the receiver's wrapper is installed BEFORE
 * the sender's slot is cleared, removing the UAF window where the
 * sender's slot pointed at freed memory.  Also fixes the fail-closed
 * transfer defect: the receiver's fresh wrapper is installed directly
 * (transfer semantics), not through a "held caps" filter that no fresh
 * child could ever satisfy.
 */
int fd_send(int fd, int target_pid) {
    struct cap_entry *entry = cap_get(current, fd);
    if (!entry) return -1;

    if (!(entry->caps & CAP_SEND)) {
        log_printf(LOG_LEVEL_WARN, "cap: fd_send %d: lacks CAP_SEND\n", fd);
        return -1;
    }

    if (target_pid == current->pid) {
        log_printf(LOG_LEVEL_WARN, "cap: fd_send: cannot send fd to self\n");
        return -1;
    }

    struct task_struct *target = task_get_by_pid(target_pid);
    if (!target) return -1;

    if (target->state == TASK_DEAD || target->state == TASK_ZOMBIE) {
        log_printf(LOG_LEVEL_WARN, "cap: fd_send: target pid %d is dead/zombie\n",
                   target_pid);
        task_put(target);
        return -1;
    }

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
            task_put(target);
            return -1;
        }
    }

    /* Build the receiver's wrapper first (same file object, same caps,
     * no extra file reference: this is a transfer, not a copy). */
    struct cap_entry *recv_entry = cap_entry_new(entry->file, entry->caps);
    if (!recv_entry) {
        task_put(target);
        return -1;
    }
    int new_fd = fd_cap_install(target, recv_entry);
    if (new_fd < 0) {
        kfree(recv_entry);
        task_put(target);
        return -1;
    }

    /* Transfer complete: drop the sender's descriptor and wrapper.  The
     * file reference now belongs to the receiver's entry.
     *
     * FIXED (v4.14.0): P2-15 - clear the fd_table slot (fd_entry_clear takes
     * fd_create_lock and writes FD_ENTRY_FREE) BEFORE freeing the wrapper.
     * The old order freed the cap_entry first, so a sibling thread sharing
     * this fd table (CLONE_FILES) could still observe the slot and
     * dereference freed memory.  After the clear no lookup can reach it. */
    fd_entry_clear(current, fd);
    kfree(entry);

    log_printf(LOG_LEVEL_DEBUG, "cap: sent fd %d -> pid %d as fd %d (caps=0x%x)\n",
               fd, target_pid, new_fd, recv_entry->caps);
    task_put(target);
    return 0;
}
