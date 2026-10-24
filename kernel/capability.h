/*
 * capability.h - File descriptor capability flags (Vision §3 foundation)
 *
 * Each file descriptor carries capability flags that restrict what
 * operations can be performed through it. This is the first step
 * toward a full capability-based security model.
 *
 * Capability flags:
 *   CAP_READ    — read() allowed
 *   CAP_WRITE   — write() allowed
 *   CAP_EXEC    — exec() allowed (for executable files)
 *   CAP_SEND    — fd can be passed to another process via IPC
 *   CAP_SEEK    — lseek() allowed
 *   CAP_IOCTL   — ioctl() allowed
 *
 * When a file is opened, capabilities are derived from the open flags
 * and can only be DOWNGRADED (never escalated). For example:
 *   open("/file", O_RDONLY) → CAP_READ only
 *   fd_derive(fd, CAP_READ) → new fd with only CAP_READ
 */
#ifndef CAPABILITY_H
#define CAPABILITY_H

#include <stdint.h>

/* FIXED (v4.5.0): P0-22 — Forward declaration so the cap_can_* prototypes
 * below see the GLOBAL struct task_struct.  Previously the tag was declared
 * inside the parameter lists (distinct per-declaration type), which made the
 * later definitions in capability.c "conflicting types". */
struct task_struct;

/* Bug #13: magic number to distinguish cap_entry from raw file pointers */
#define CAP_ENTRY_MAGIC  0xCAFEFD00

/* Capability bits */
#define CAP_READ    (1U << 0)
#define CAP_WRITE   (1U << 1)
#define CAP_EXEC    (1U << 2)
#define CAP_SEND    (1U << 3)
#define CAP_SEEK    (1U << 4)
#define CAP_IOCTL   (1U << 5)
#define CAP_SETUID  6   /* FIXED (v4.3.2): CAP-001 */
#define CAP_SETGID  7   /* FIXED (v4.3.2): CAP-001 */
#define CAP_CHOWN   8   /* FIXED (v4.3.2): CAP-001 */
#define CAP_SYS_NICE 9  /* FIXED (v4.6.0): RPT-§9.1 — affinity/priority of other tasks */

/* FIXED (v4.6.0): RPT-§4.2 — kernel capability set layout.
 * create_task() grants nothing; init (pid 1) is the only task created
 * with the full set.  Every process that changes its euid to a non-zero
 * uid drops the uid/gid/chown/nice authority so a setuid()-based
 * privilege drop cannot be undone by re-acquiring capabilities. */
#define CAP_FULL_SET ((1ULL << CAP_SETUID) | (1ULL << CAP_SETGID) | \
                      (1ULL << CAP_CHOWN)  | (1ULL << CAP_SYS_NICE))

/* Common combinations */
#define CAP_RW       (CAP_READ | CAP_WRITE)
#define CAP_RWX      (CAP_READ | CAP_WRITE | CAP_EXEC)
#define CAP_FULL     (CAP_RWX | CAP_SEND | CAP_SEEK | CAP_IOCTL)

/*
 * Capability descriptor: wraps a file pointer with capability flags.
 * Stored in fd_table alongside the file pointer.
 */
struct cap_entry {
    uint32_t  magic;      /* Bug #13: CAP_ENTRY_MAGIC to detect type confusion */
    void     *file;       /* struct file * */
    uint32_t  caps;       /* CAP_* bitmask */
};

/* ============ Capability API ============ */

/*
 * fd_derive: Create a new fd with reduced capabilities.
 * @old_fd:  source fd
 * @new_caps: desired capabilities (must be subset of old_fd's caps)
 * Returns new fd, or -1 on error.
 */
int fd_derive(int old_fd, uint32_t new_caps);

/* FIXED (v4.5.1): P1-CAP-INTEGRATION — allocate a capability-backed fd
 * for a freshly opened file.  Unlike cap_fd_alloc() this performs no
 * "subset of held caps" escalation check: opening a file legitimately
 * acquires new authority derived from the open flags. */
int cap_fd_open(struct task_struct *t, void *filp, uint32_t caps);

/*
 * fd_send: Send an fd to another process.
 * @fd:    fd to send (must have CAP_SEND)
 * @target_pid: destination process
 * Returns 0 on success, -1 on error.
 *
 * The fd is removed from the sender and inserted into the receiver's
 * fd table with the same capabilities.
 */
int fd_send(int fd, int target_pid);

/*
 * fd_check_cap: Verify an fd has required capabilities.
 * Returns 0 if all required caps are present, -1 otherwise.
 */
int fd_check_cap(int fd, uint32_t required);

/* FIXED (v4.5.1): P3-COMMENT — these are real checks since v4.5.0:
 * kill → euid/same-uid semantics; setuid/chown → euid==0 or the
 * corresponding capability bit (see capability.c).
 * FIXED (v4.6.0): RPT-§4.2 — cap_can_setuid() now also allows a
 * non-root task to move between its own real/effective/saved ids
 * (POSIX), and sys_setuid() clears the privilege capability bits when
 * the effective uid becomes non-zero. */
int cap_can_kill(struct task_struct *caller, int target_pid);
int cap_can_setuid(struct task_struct *caller, int new_uid);
int cap_can_setgid(struct task_struct *caller, int new_gid);
int cap_can_chown(struct task_struct *caller, const char *path, int uid, int gid);

/* FIXED (v4.3.2): CAP-001 — Check if current task has a capability.
 * Returns 1 if the task has the capability, 0 otherwise. */
int cap_has_capability(int cap);

/* FIXED (v4.6.0): RPT-§4.2 — clear capabilities when a task's effective
 * uid becomes non-zero.  Called by setuid/setreuid/setresuid after the
 * transition (kernel-exec path included).  Keeping this in one helper
 * guarantees every uid-changing syscall drops the same authority. */
void cap_drop_privileged(struct task_struct *t);

#endif /* CAPABILITY_H */
