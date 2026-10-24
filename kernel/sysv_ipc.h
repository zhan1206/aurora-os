/*
 * sysv_ipc.h - System V IPC subsystem (internal structures + entry points)
 *
 * Implements the three classic System V IPC mechanisms:
 *   - shared memory  (shmget / shmat / shmdt / shmctl)
 *   - semaphores     (semget / semop / semctl)
 *   - message queues (msgget / msgsnd / msgrcv / msgctl)
 *
 * The userspace-visible ABI (struct ipc_perm, struct sembuf, struct
 * shmid_ds, ...) lives in syscall.h.  This header holds the kernel-side
 * resource tables and the sys_* entry points dispatched from syscall.c.
 */
#ifndef SYSV_IPC_H
#define SYSV_IPC_H

#include <stdint.h>
#include <stddef.h>
#include "syscall.h"   /* struct ipc_perm, struct sembuf, IPC_* */
#include "sched.h"
#include "mcs_lock.h"

/* ---- tunables ---- */
#define SYSV_SHM_MAX_BYTES   (16u * 1024u * 1024u)  /* max shm segment size */
#define SYSV_SEM_NSEMS_MAX   256u                   /* max semaphores per set */
#define SYSV_SEMOP_MAX       64u                    /* max ops per semop call */
#define SYSV_MSG_MAX_BYTES   8192u                  /* max single message */
#define SYSV_MSG_QUEUE_BYTES 16384u                 /* max bytes queued per queue */

/* ---- shared memory ---- */
struct shm_segment {
    struct shm_segment *next;
    int       id;
    int       key;
    size_t    size;          /* segment size in bytes (page-rounded) */
    uint32_t  num_pages;
    void    **pages;         /* array of num_pages physical pages */
    uint32_t  nattch;        /* attach count */
    struct ipc_perm perm;
    uint64_t  atime;         /* last attach (ticks) */
    uint64_t  dtime;         /* last detach (ticks) */
    uint64_t  ctime;         /* last change (ticks) */
    int32_t   shm_cpid;      /* creator pid */
    int32_t   shm_lpid;      /* last attacher/detacher pid */
    int       deleted;       /* IPC_RMID pending */
};

/* per-process attach record (lets shmdt find the region by address) */
struct shm_attach {
    struct shm_attach *next;
    struct task_struct *task;
    struct shm_segment *seg;
    uint64_t  va;
    uint32_t  num_pages;
};

/* ---- semaphores ---- */
struct sem_pending {
    struct sem_pending *next;
    struct task_struct *task;
    struct sembuf     *sops;   /* kernel copy of the op array */
    uint32_t           nsops;
    int                queued; /* on the pending list */
};

struct sem_array {
    struct sem_array *next;
    int       id;
    int       key;
    uint32_t  nsems;
    uint16_t *vals;            /* array of nsems semaphore values */
    struct ipc_perm perm;
    uint64_t  otime;           /* last semop (ticks) */
    uint64_t  ctime;           /* last change (ticks) */
    struct sem_pending *pending; /* blocked semop requests (FIFO-ish) */
    int       deleted;
};

/* ---- message queues ---- */
struct msg_node {
    struct msg_node *next;
    long   mtype;
    size_t msize;
    char   mtext[];            /* flexible array */
};

/* FIXED (v4.6.0): RPT-§7.2 — one waiter slot used to overwrite the previous
 * one, silently losing wakeups.  Waiters now form a list of stack-allocated
 * nodes (valid while the task is blocked). */
struct msg_waiter {
    struct task_struct *task;
    struct msg_waiter *next;
};

struct msg_queue {
    struct msg_queue *next;
    int       id;
    int       key;
    struct ipc_perm perm;
    uint64_t  stime;           /* last msgsnd (ticks) */
    uint64_t  rtime;           /* last msgrcv (ticks) */
    uint64_t  ctime;           /* last change (ticks) */
    uint64_t  cbytes;          /* bytes currently queued */
    uint64_t  qnum;            /* messages currently queued */
    uint64_t  qbytes;          /* byte limit */
    int32_t   lspid;           /* last sender pid */
    int32_t   lrpid;           /* last receiver pid */
    struct msg_node *messages; /* FIFO head */
    struct msg_node *tail;     /* FIFO tail */
    struct msg_waiter *rwaiters; /* FIXED (v4.6.0): blocked receivers list */
    struct msg_waiter *swaiters; /* FIXED (v4.6.0): blocked senders list */
    int       deleted;
};

/* ---- entry points (dispatched from syscall.c) ---- */
long sys_shmget(int key, size_t size, int shmflg);
long sys_shmat(int shmid, const void *shmaddr, int shmflg);
long sys_shmdt(const void *shmaddr);
long sys_shmctl(int shmid, int cmd, void *buf);
long sys_semget(int key, int nsems, int semflg);
long sys_semop(int semid, void *sops, unsigned nsops);
long sys_semctl(int semid, int semnum, int cmd, unsigned long arg);
long sys_msgget(int key, int msgflg);
long sys_msgsnd(int msqid, const void *msgp, size_t msgsz, int msgflg);
long sys_msgrcv(int msqid, void *msgp, size_t msgsz, long msgtyp, int msgflg);
long sys_msgctl(int msqid, int cmd, void *buf);

/* Task-exit cleanup: drop all shm attaches (called from do_exit_current). */
void sysv_ipc_exit(struct task_struct *t);

#endif /* SYSV_IPC_H */
