/*
 * userspace/libc.h - public interface of the AuroraOS user-space C library.
 *
 * FIXED (v4.6.0): RPT-S14.3 - the user programs used to `#include
 * "../userspace/libc.c"` (a double-inclusion hack that duplicated every
 * symbol in each translation unit).  They now include this header and the
 * build links exactly one libc.c.
 *
 * The syscall numbers come from the kernel's single source of truth
 * (kernel/include/syscall_numbers.h), so a user program can never drift
 * from the kernel ABI.
 */
#ifndef AURORA_LIBC_H
#define AURORA_LIBC_H

#include <stddef.h>

/* Syscall numbers: one definition shared with the kernel. */
#include "../kernel/include/syscall_numbers.h"

/* FIXED (v4.6.0): RPT-S14.1 - kernel/include/syscall_numbers.h (owned by
 * sys-abi) currently lacks SYS_setenv even though kernel/syscall.h defines
 * SYS_SETENV = 325.  Keep the wrapper usable until the header is corrected;
 * the value is the kernel's own ABI number, not a guess. */
#ifndef SYS_setenv
#define SYS_setenv 325
#endif

typedef long ssize_t;

/* POSIX-style errno (set by the wrappers on failure). */
extern int errno;

/* ---- I/O ---- */
ssize_t write(int fd, const void *buf, unsigned long count);
ssize_t read(int fd, void *buf, unsigned long count);
int open(const char *path, int flags);
int close(int fd);
ssize_t getdents(unsigned int fd, void *dirp, unsigned int count);
int getcwd(char *buf, unsigned long size);
int chdir(const char *path);
int mkdir(const char *path, int mode);
int rmdir(const char *path);
int unlink(const char *path);
int rename(const char *oldpath, const char *newpath);  /* 1.0 S10: mv */
int socketpair(int domain, int type, int protocol, int sv[2]);
int access(const char *path, int mode);
int fstat(int fd, void *st);
long lseek(int fd, long offset, int whence);

/* ---- *at() family ----
 * FIXED (v4.11.0): AUDIT-P0-3/P0-4 — the kernel has always dispatched
 * symlinkat/readlinkat/fstatat (and the audit found two of them broken in
 * ring 3), but libc exposed no wrapper, so nothing could exercise them and
 * the defects stayed invisible.  These are the plain syscall wrappers. */
#ifndef AT_FDCWD
#define AT_FDCWD (-100)
#endif
int  symlinkat(const char *target, int dirfd, const char *linkpath);
long readlinkat(int dirfd, const char *path, char *buf, unsigned long size);
long readlink(const char *path, char *buf, unsigned long size);
int  fstatat(int dirfd, const char *path, void *st, int flags);

/* ---- L3: windowing (kernel/include/gui.h defines the ABI) ---- */
struct gui_event;
int  gui_create(int x, int y, int w, int h, const char *title);
int  gui_destroy(int wid);
long gui_map(int wid);
int  gui_present(int wid);
int  gui_poll(int wid, struct gui_event *ev);
int  gui_text(int wid, int x, int y, const char *s, unsigned int fg,
              unsigned int bg);
int  gui_fill(int wid, int x, int y, int w, int h, unsigned int color);
int  gui_move(int wid, int x, int y);
int  usleep(unsigned long usec);

/* ---- process ---- */
int execve(const char *path, char *const argv[], char *const envp[]);
int getpid(void);
int getppid(void);
int getpgid(int pid);
int getuid(void);
int geteuid(void);
int fork(void);
int waitpid(int pid, int *status, int options);
int kill(int pid, int sig);
void exit(int code);
int sched_yield(void);

/* ---- memory ---- */
void *mmap(void *addr, unsigned long len, int prot, int flags, int fd,
           long offset);
int munmap(void *addr, unsigned long len);
int msync(void *addr, unsigned long len, int flags);
int pipe(int fds[2]);
int dup(int fd);
void *malloc(unsigned long size);
void *calloc(unsigned long nmemb, unsigned long size);
void *realloc(void *ptr, unsigned long size);
void free(void *ptr);

/* ---- printf family (bounded; no unbounded writes) ---- */
int printf(const char *fmt, ...);
int puts(const char *s);
int snprintf(char *buf, size_t size, const char *fmt, ...);
int sprintf(char *buf, const char *fmt, ...);

/* ---- strings / numbers ---- */
unsigned long strlen(const char *s);
int strcmp(const char *a, const char *b);
int strncmp(const char *a, const char *b, unsigned long n);
char *strcpy(char *dst, const char *src);
char *strncpy(char *dst, const char *src, unsigned long n);
char *strtok(char *str, const char *delim);
/* FIXED (v4.12.0): §6.A A9 — reentrant tokenizer (see libc.c). */
char *strtok_r(char *str, const char *delim, char **saveptr);
void *memset(void *s, int c, unsigned long n);
void *memcpy(void *dst, const void *src, unsigned long n);
int atoi(const char *s);

/* ---- environment ---- */
char *getenv(const char *name);
int setenv(const char *name, const char *value, int overwrite);

/* ---- FILE stream (small, self-contained) ---- */
typedef struct __aurora_FILE FILE;
extern FILE *stdin;
extern FILE *stdout;
extern FILE *stderr;
#define EOF (-1)
FILE *fopen(const char *path, const char *mode);
int fclose(FILE *fp);
unsigned long fread(void *ptr, unsigned long size, unsigned long nmemb,
                    FILE *fp);
unsigned long fwrite(const void *ptr, unsigned long size, unsigned long nmemb,
                     FILE *fp);
int fgetc(FILE *fp);
int fputc(int c, FILE *fp);

/* ---- kernel ABI structures (must match kernel/syscall.h) ---- */
struct utsname {
    char sysname[65];
    char nodename[65];
    char release[65];
    char version[65];
    char machine[65];
};

struct sysinfo_u {
    unsigned long long uptime;
    unsigned long long loads[3];
    unsigned long long totalram;
    unsigned long long freeram;
    unsigned long long sharedram;
    unsigned long long bufferram;
    unsigned long long totalswap;
    unsigned long long freeswap;
    unsigned short procs;
    unsigned short pad;
};

struct timeval_u {
    unsigned long long tv_sec;
    unsigned long long tv_usec;
};

int uname(struct utsname *buf);
long sysinfo(struct sysinfo_u *buf);
int gettimeofday(struct timeval_u *tv, void *tz);
long times(void *tms);

/* Linux-compatible directory entry produced by SYS_GETDENTS64. */
struct dirent64 {
    unsigned long long d_ino;
    long long          d_off;
    unsigned short     d_reclen;
    unsigned char      d_type;
    char               d_name[];
};

/* d_type values */
#define DT_UNKNOWN 0
#define DT_FIFO    1
#define DT_CHR     2
#define DT_DIR     4
#define DT_BLK     6
#define DT_REG     8

/*
 * 1.0 backlog S10: struct stat as returned by fstat(2).  Layout must match
 * the kernel's struct kstat (kernel/syscall.h) byte for byte; the userspace
 * shell's `ls -l` uses st_size to show real file sizes.
 */
struct stat_u {
    unsigned long long st_dev;
    unsigned long long st_ino;
    unsigned int       st_mode;
    unsigned int       st_nlink;
    unsigned int       st_uid;
    unsigned int       st_gid;
    unsigned long long st_size;
    unsigned long long st_blksize;
    unsigned long long st_blocks;
};

/* open(2) flags (same values as kernel/fs.h) */
#define O_RDONLY  0
#define O_WRONLY  1
#define O_RDWR    2
#define O_CREAT   0100
#define O_TRUNC   01000
#define O_APPEND  02000

#endif /* AURORA_LIBC_H */
