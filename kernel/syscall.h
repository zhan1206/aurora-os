/*
 * syscall.h - System call numbers and interface
 */
#ifndef SYSCALL_H
#define SYSCALL_H

#include <stdint.h>
#include <stddef.h>  /* FIXED (v4.4.2): BUILD-02 — for size_t */
#include "include/types.h"  /* FIXED (v4.5.0): BUILD-SELFTEST — for off_t */

/* System call numbers (matching Linux x86_64 ABI where applicable) */
enum {
    SYS_READ      = 0,
    SYS_WRITE     = 1,
    SYS_OPEN      = 2,
    SYS_CLOSE     = 3,
    SYS_STAT      = 4,
    SYS_FSTAT     = 5,
    SYS_POLL      = 7,
    SYS_LSEEK     = 8,
    SYS_MMAP      = 9,
    SYS_MPROTECT  = 10,
    SYS_MUNMAP    = 11,     /* FIXED (v4.5.1): P1-MUNMAP — real munmap */
    SYS_BRK       = 12,
    SYS_SIGACTION = 13,
    SYS_SIGPROCMASK = 14,    /* FIXED (v4.2.3): POSIX signal mask manipulation */
    SYS_SIGRETURN = 15,
    SYS_IOCTL     = 16,
    SYS_READV     = 19,      /* FIXED (v4.2.3): scatter read */
    SYS_WRITEV    = 20,      /* FIXED (v4.2.3): gather write */
    SYS_SELECT    = 23,      /* FIXED (v4.2.3): I/O multiplexing */
    SYS_MSYNC     = 26,      /* FIXED (v4.5.1): P1-MSYNC — real msync */
    SYS_ACCESS    = 21,
    SYS_PIPE      = 22,
    SYS_PIPE2     = 293,
    SYS_MADVISE   = 28,
    SYS_DUP       = 32,
    SYS_DUP2      = 33,
    SYS_NICE      = 34,
    SYS_NANOSLEEP = 35,
    SYS_GETPID    = 39,
    SYS_SOCKET    = 41,
    SYS_CONNECT   = 42,
    SYS_ACCEPT    = 43,
    SYS_SENDTO    = 44,
    SYS_RECVFROM  = 45,
    SYS_SEND      = 46,
    SYS_RECV      = 47,
    SYS_SHUTDOWN  = 48,
    SYS_BIND      = 49,
    SYS_LISTEN    = 50,
    SYS_GETSOCKNAME = 51,
    SYS_SOCKETPAIR = 53,  /* FIXED (v4.2.3): POSIX socket pair */
    SYS_SETSOCKOPT = 54,  /* FIXED (v4.2.3): POSIX setsockopt */
    SYS_GETSOCKOPT = 55,  /* FIXED (v4.2.3): POSIX getsockopt */
    SYS_FORK      = 57,
    SYS_EXECVE    = 59,
    SYS_EXIT      = 60,
    SYS_WAITPID   = 61,
    SYS_KILL      = 62,
    SYS_UNAME     = 63,
    SYS_FCNTL     = 72,
    SYS_FSYNC     = 74,
    SYS_FTRUNCATE = 77,
    SYS_GETDENTS  = 78,
    SYS_GETDENTS64 = 217,    /* FIXED (v4.2.3): 64-bit directory entries */
    SYS_GETCWD    = 79,
    SYS_CHDIR     = 80,
    SYS_FCHDIR    = 81,     /* POSIX (v4.2.6) */
    SYS_RENAME    = 82,
    SYS_MKDIR     = 83,
    SYS_RMDIR     = 84,
    SYS_UNLINK    = 87,
    SYS_SYMLINK   = 88,
    SYS_READLINK  = 89,
    SYS_CHMOD     = 90,
    SYS_FCHMOD    = 91,
    SYS_CHOWN     = 92,
    SYS_FCHOWN    = 93,
    SYS_GETTIMEOFDAY = 96,
    SYS_TIMES     = 100,
    SYS_GETUID    = 102,
    SYS_GETGID    = 104,
    SYS_SETUID    = 105,
    SYS_SETGID    = 106,
    SYS_GETEUID   = 107,
    SYS_GETEGID   = 108,
    SYS_SETPGID   = 109,
    SYS_GETPPID   = 110,
    SYS_SETSID    = 112,
    SYS_SETREUID  = 113,
    SYS_SETREGID  = 114,
    SYS_GETPGID   = 121,
    /* POSIX (v4.2.8): Process control (implemented subset: seccomp + name) */
    SYS_PRCTL      = 157,
    /* POSIX (v4.2.6): UID/GID management */
    SYS_SETRESUID  = 117,
    SYS_GETRESUID  = 118,
    SYS_SETRESGID  = 119,
    SYS_GETRESGID  = 120,
    /* POSIX (v4.2.6): Thread/process ops */
    SYS_FUTEX      = 202,
    SYS_SCHED_SETAFFINITY = 203,
    SYS_SCHED_GETAFFINITY = 204,
    SYS_SET_TID_ADDRESS   = 218,
    SYS_TGKILL     = 234,
    /* POSIX (v4.5.1): epoll — scalable I/O event notification */
    SYS_EPOLL_CREATE = 213,
    SYS_EPOLL_CTL    = 233,
    SYS_EPOLL_WAIT   = 232,
    /* POSIX (v4.2.6): *at family syscalls */
    SYS_MKDIRAT    = 258,
    SYS_MKNODAT    = 259,
    SYS_FCHOWNAT   = 260,
    SYS_UNLINKAT   = 263,
    SYS_LINKAT     = 265,
    SYS_SYMLINKAT  = 266,
    SYS_READLINKAT = 267,
    SYS_FCHMODAT   = 268,
    SYS_FACCESSAT  = 269,
    /* POSIX (v4.2.6): Resource limits & handles */
    SYS_PRLIMIT64  = 302,
    SYS_NAME_TO_HANDLE_AT = 303,
    SYS_GETCPU     = 309,
    SYS_MEMBARRIER = 324,
    SYS_CLOCK_GETTIME = 228,
    /* Custom AuroraOS syscalls */
    SYS_SBRK      = 256,
    SYS_GETENV    = 257,
    SYS_SETENV    = 325,    /* FIXED (v4.2.7): BUG-SETENV-COLLISION — was 258, collided with SYS_MKDIRAT */
    SYS_SYSINFO   = 99,
    SYS_GETRLIMIT = 97,
    SYS_SETRLIMIT = 160,
    SYS_SCHED_YIELD = 24,
    SYS_GETRANDOM = 318,
    /* ACPI power management syscalls */
    SYS_ACPI_SHUTDOWN = 319,
    SYS_ACPI_REBOOT   = 320,
    /* POSIX (v4.5.1): P1-SYSCALL-GAP — downgrade-wrapped / stub syscalls
     * to eliminate the remaining ENOSYS gaps.  Downgrade wrappers reuse
     * existing implementations; stubs return safe defaults. */
    SYS_LSTAT        = 6,
    SYS_PREAD64      = 17,
    SYS_PWRITE64     = 18,
    SYS_MINCORE      = 27,
    SYS_SENDFILE     = 40,
    SYS_GETPEERNAME  = 52,
    SYS_FLOCK        = 73,
    SYS_FDATASYNC    = 75,
    SYS_TRUNCATE     = 76,
    SYS_CREAT        = 85,
    SYS_LCHOWN       = 94,
    SYS_UMASK        = 95,
    SYS_GETRUSAGE    = 98,
    SYS_PTRACE       = 101,
    SYS_SYSLOG       = 103,
    SYS_GETPGRP      = 111,
    SYS_GETGROUPS    = 115,
    SYS_SETGROUPS    = 116,
    SYS_SETFSUID     = 122,
    SYS_SETFSGID     = 123,
    SYS_GETSID       = 124,
    SYS_CAPGET       = 125,
    SYS_CAPSET       = 126,
    SYS_SIGALTSTACK  = 131,
    SYS_UTIME        = 132,
    SYS_MKNOD        = 133,
    SYS_PERSONALITY  = 135,
    SYS_STATFS       = 137,
    SYS_FSTATFS      = 138,
    SYS_GETPRIORITY  = 140,
    SYS_SETPRIORITY  = 141,
    SYS_MLOCK        = 149,
    SYS_MUNLOCK      = 150,
    SYS_MLOCKALL     = 151,
    SYS_MUNLOCKALL   = 152,
    SYS_ARCH_PRCTL   = 158,
    SYS_CLOCK_GETRES = 229,
    SYS_FUTIMESAT    = 261,
    SYS_NEWFSTATAT   = 262,
    SYS_RENAMEAT     = 264,
    SYS_PSELECT6     = 270,
    SYS_PPOLL        = 271,
    SYS_SET_ROBUST_LIST = 273,
    SYS_GET_ROBUST_LIST = 274,
    SYS_SPLICE       = 275,
    SYS_TEE          = 276,
    SYS_SYNC_FILE_RANGE = 277,
    SYS_VMSPLICE     = 278,
    SYS_MOVE_PAGES   = 279,
    /* POSIX (v4.5.1): P1-SYSCALL-GAP-2 — remaining downgrade/stub gap */
    SYS_MREMAP       = 25,
    SYS_GETITIMER    = 36,
    SYS_ALARM        = 37,
    SYS_SETITIMER    = 38,
    SYS_CLONE        = 56,
    SYS_VFORK        = 58,
    SYS_LINK         = 86,
    SYS_SCHED_SETPARAM      = 142,
    SYS_SCHED_GETPARAM      = 143,
    SYS_SCHED_SETSCHEDULER  = 144,
    SYS_SCHED_GETSCHEDULER  = 145,
    SYS_SCHED_GET_PRIORITY_MAX = 146,
    SYS_SCHED_GET_PRIORITY_MIN = 147,
    SYS_MODIFY_LDT   = 154,
    /* System V IPC (v4.5.1): shared memory + semaphores + message queues
     * (full implementation, no longer ENOSYS) */
    SYS_SHMGET = 29,
    SYS_SHMAT  = 30,
    SYS_SHMCTL = 31,
    SYS_SEMGET = 64,
    SYS_SEMOP  = 65,
    SYS_SEMCTL = 66,
    SYS_SHMDT  = 67,
    SYS_MSGGET = 68,
    SYS_MSGSND = 69,
    SYS_MSGRCV = 70,
    SYS_MSGCTL = 71,
};

/* FIXED (v4.3.2): SEC-001 — prctl options */
#define PR_SET_SECCOMP      22

/* FIXED (v4.5.0): BUILD-SELFTEST — lseek whence constants (POSIX values) */
#define SEEK_SET    0
#define SEEK_CUR    1
#define SEEK_END    2

/* FIXED (v4.5.0): BUILD-SELFTEST — struct kstat moved here from syscall.c
 * so the selftest and other kernel subsystems can reference it. */
struct kstat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_size;
    uint64_t st_blksize;
    uint64_t st_blocks;
};

/* struct utsname — POSIX uname structure */
struct utsname {
    char sysname[65];
    char nodename[65];
    char release[65];
    char version[65];
    char machine[65];
};

/* struct tms — POSIX times structure */
struct tms {
    uint64_t tms_utime;
    uint64_t tms_stime;
    uint64_t tms_cutime;
    uint64_t tms_cstime;
};

/* struct timeval — POSIX timeval structure */
struct timeval {
    uint64_t tv_sec;
    uint64_t tv_usec;
};

/* struct timespec — POSIX timespec structure */
struct timespec {
    uint64_t tv_sec;
    uint64_t tv_nsec;
};

/* struct sockaddr — basic socket address (AF_INET) */
struct sockaddr {
    uint16_t sa_family;
    uint8_t  sa_data[14];
};

/* struct sockaddr_in — IPv4 socket address */
struct sockaddr_in {
    uint16_t sin_family;  /* AF_INET = 2 */
    uint16_t sin_port;
    uint8_t  sin_addr[4];
    uint8_t  sin_zero[8];
};

/* AF_INET = 2 (IPv4) */
#define AF_INET 2

/* waitpid options */
#define WNOHANG    1   /* return immediately if no child has exited */

/* Socket types */
#define SOCK_STREAM 1
#define SOCK_DGRAM  2

/* struct pollfd — poll file descriptor */
struct pollfd {
    int   fd;
    short events;
    short revents;
};

/* poll event flags */
#define POLLIN   0x001
#define POLLOUT  0x004
#define POLLERR  0x008
#define POLLHUP  0x010

/* epoll (v4.5.1) — userspace ABI, matches Linux x86_64 */
struct epoll_event {
    uint32_t events;
    uint64_t data;
};

#define EPOLLIN    0x001
#define EPOLLOUT   0x004
#define EPOLLERR   0x008
#define EPOLLHUP   0x010

#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_DEL 2
#define EPOLL_CTL_MOD 3

/* FIXED (v4.2.3): struct iovec for readv/writev (POSIX) */
struct iovec {
    void   *iov_base;
    size_t  iov_len;
};

/* FIXED (v4.2.3): fd_set for select (POSIX) */
#define FD_SETSIZE 1024
typedef struct {
    uint64_t fds_bits[FD_SETSIZE / (8 * sizeof(uint64_t))];
} fd_set;

#define FD_ZERO(set)  memset((set)->fds_bits, 0, sizeof((set)->fds_bits))
#define FD_SET(fd, set)  ((set)->fds_bits[(fd) / 64] |= (1ULL << ((fd) % 64)))
#define FD_CLR(fd, set)  ((set)->fds_bits[(fd) / 64] &= ~(1ULL << ((fd) % 64)))
#define FD_ISSET(fd, set) (((set)->fds_bits[(fd) / 64] >> ((fd) % 64)) & 1)

/* FIXED (v4.2.3): struct linux_dirent64 for getdents64 */
struct linux_dirent64 {
    uint64_t d_ino;
    int64_t  d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[];
};

/* struct stat — extended file stat */
struct kstat_ext {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_size;
    uint64_t st_blksize;
    uint64_t st_blocks;
    uint64_t st_atime;
    uint64_t st_mtime;
    uint64_t st_ctime;
};

/* Called from syscall_entry.c (MSR setup) */
void syscall_init(void);

/* System call implementations (from pipe.c) */
int sys_pipe(int *fds);

/* System call implementations (from syscall.c) */
long sys_fork(int flags);  /* FIXED (v4.4.2): BUILD-10 — signature matches implementation */

/* FIXED (v4.2.3): New POSIX syscall implementations */
long sys_sigprocmask(int how, const uint64_t *set, uint64_t *oldset);
long sys_readv(int fd, const struct iovec *iov, int iovcnt);
long sys_writev(int fd, const struct iovec *iov, int iovcnt);
long sys_select(int nfds, fd_set *readfds, fd_set *writefds,
               fd_set *exceptfds, struct timeval *timeout);
long sys_socketpair(int domain, int type, int protocol, int sv[2]);
long sys_setsockopt(int sockfd, int level, int optname,
                    const void *optval, uint32_t optlen);
long sys_getsockopt(int sockfd, int level, int optname,
                    void *optval, uint32_t *optlen);
long sys_getdents64(unsigned int fd, struct linux_dirent64 *dirp,
                    unsigned int count);

/* FIXED (v4.5.0): BUILD-SELFTEST — entry points promoted from static so
 * the in-kernel selftest and shell can exercise them without the hardware
 * syscall trampoline (the trapframe path is verified by the QEMU tests). */
long sys_read(int fd, void *buf, size_t count);
long sys_write(int fd, const void *buf, size_t count);
long sys_open(const char *path, int flags);
long sys_close(int fd);
long sys_lseek(int fd, off_t offset, int whence);
long sys_fstat(int fd, struct kstat *statbuf);
long sys_socket(int domain, int type, int protocol);
long sys_bind(int sockfd, const void *addr, int addrlen);
long sys_listen(int sockfd, int backlog);
long sys_accept(int sockfd, void *addr, int *addrlen);

/* FIXED (v4.5.1): ID-01 — identity entry points promoted from static for
 * TST-015 (uid/gid semantics verification) in selftest.c. */
long sys_getuid(void);
long sys_geteuid(void);
long sys_getgid(void);
long sys_getegid(void);
long sys_setuid(int uid);
long sys_setgid(int gid);
long sys_setreuid(int ruid, int euid);
long sys_setregid(int rgid, int egid);
long sys_setresuid(int ruid, int euid, int suid);
long sys_setresgid(int rgid, int egid, int sgid);
long sys_getresuid(int *ruid, int *euid, int *suid);
long sys_getresgid(int *rgid, int *egid, int *sgid);

/* ================================================================
 * System V IPC ABI (v4.5.1)
 * Linux x86_64-compatible structures and constants.
 * ================================================================ */

/* IPC creation flags (Linux-compatible octal) */
#define IPC_CREAT   01000
#define IPC_EXCL    02000
#define IPC_NOWAIT  04000
#define IPC_PRIVATE 0

/* IPC control commands */
#define IPC_RMID  0
#define IPC_SET   1
#define IPC_STAT  2

/* Shared memory flags */
#define SHM_RDONLY 010000
#define SHM_RND    020000

/* Semaphore flags & control commands */
#define SEM_UNDO  010000
#define GETNCNT   3
#define GETZCNT   4
#define GETVAL    5
#define SETVAL    6
#define GETALL    7
#define SETALL    8
#define GETPID    11
#define SEMVMX    32767

/* Message flags */
#define MSG_NOERROR 010000
#define MSG_EXCEPT  020000

/* IPC permission structure (Linux ipc_perm, x86_64 layout) */
struct ipc_perm {
    int32_t  key;
    uint32_t uid;
    uint32_t gid;
    uint32_t cuid;
    uint32_t cgid;
    uint16_t mode;
    uint16_t __pad1;
    uint16_t __seq;
    uint16_t __pad2;
    uint32_t __unused1;
    uint32_t __unused2;
};

/* Semaphore operation (sembuf) — matches Linux x86_64 ABI */
struct sembuf {
    uint16_t sem_num;
    int16_t  sem_op;
    int16_t  sem_flg;
};

/* Shared memory descriptor (shmid_ds) */
struct shmid_ds {
    struct ipc_perm shm_perm;
    size_t   shm_segsz;
    uint64_t shm_atime;
    uint64_t shm_dtime;
    uint64_t shm_ctime;
    int32_t  shm_cpid;
    int32_t  shm_lpid;
    uint32_t shm_nattch;
};

/* Semaphore descriptor (semid_ds) */
struct semid_ds {
    struct ipc_perm sem_perm;
    uint64_t sem_otime;
    uint64_t sem_ctime;
    uint32_t sem_nsems;
    uint32_t __unused;
};

/* Message queue descriptor (msqid_ds) */
struct msqid_ds {
    struct ipc_perm msg_perm;
    uint64_t msg_stime;
    uint64_t msg_rtime;
    uint64_t msg_ctime;
    uint64_t msg_cbytes;
    uint64_t msg_qnum;
    uint64_t msg_qbytes;
    int32_t  msg_lspid;
    int32_t  msg_lrpid;
};

/* Message buffer (msgbuf) — user passes mtext of msgsz bytes after mtype */
struct msgbuf {
    long  mtype;
    char  mtext[1];
};

#endif /* SYSCALL_H */
