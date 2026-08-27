/*
 * userspace/shell.c - AuroraOS userspace shell (v4.5.1 rewrite)
 *
 * FIXED (v4.5.1): P0-USHELL — this was a 9-command skeleton.  It is
 * now a real userspace shell built exclusively on the kernel's syscall
 * ABI (via userspace/libc.c wrappers): ls/cat/pwd/cd/mkdir/rmdir/rm/
 * touch/uname/date/mem/sysinfo/kill/head/wc/exec/fork/ps and friends.
 * Every piece of logic (directory parsing, line/word counting,
 * epoch-to-date
 * conversion) is self-implemented here — no external libraries.
 */
#include <stddef.h>

/* Forward declarations from libc.c */
int printf(const char *fmt, ...);
int puts(const char *s);
int read(int fd, void *buf, unsigned long count);
int write(int fd, const void *buf, unsigned long count);
int open(const char *path, int flags);
int close(int fd);
int getdents(unsigned int fd, void *dirp, unsigned int count);
int getcwd(char *buf, unsigned long size);
int chdir(const char *path);
int mkdir(const char *path, int mode);
int rmdir(const char *path);
int unlink(const char *path);
int kill(int pid, int sig);
int getppid(void);
int getpgid(int pid);
int sched_yield(void);
int execve(const char *path, char *const argv[], char *const envp[]);
int getpid(void);
int fork(void);
int waitpid(int pid, int *status, int options);
void exit(int code);
int atoi(const char *s);
void *malloc(unsigned long size);
void free(void *ptr);
int sprintf(char *buf, const char *fmt, ...);
int strcmp(const char *a, const char *b);
int strncmp(const char *a, const char *b, unsigned long n);
unsigned long strlen(const char *s);
extern int errno;  /* userspace errno (set by the libc wrapper on errors) */

/* Kernel ABI structs (must match kernel/syscall.h / syscall.c). */
struct utsname {
    char sysname[65];
    char nodename[65];
    char release[65];
    char version[65];
    char machine[65];
};
int uname(struct utsname *buf);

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
long sysinfo(struct sysinfo_u *buf);

struct timeval_u {
    unsigned long long tv_sec;
    unsigned long long tv_usec;
};
int gettimeofday(struct timeval_u *tv, void *tz);

/* Kernel ABI constants (must match kernel/syscall.h). */
#define O_RDONLY 0
#define O_CREAT  0100

/* getdents entry layout (must match kernel struct linux_dirent64). */
struct dirent64 {
    unsigned long long d_ino;
    long long          d_off;
    unsigned short     d_reclen;
    unsigned char      d_type;
    char               d_name[];
};

static void trim_newline(char *s) {
    int len = (int)strlen(s);
    while (len > 0 && (s[len-1] == '\n' || s[len-1] == '\r')) s[--len] = '\0';
}

/* ================================================================
 * cmd_help
 * ================================================================ */
static void cmd_help(void) {
    puts("AuroraOS userspace shell — commands:");
    puts("  help                show this help");
    puts("  echo <msg>          print a message");
    puts("  hello               print greeting");
    puts("  clear               clear screen (ANSI)");
    puts("  pwd                 print working directory");
    puts("  cd <dir>            change directory");
    puts("  ls [dir]            list directory entries");
    puts("  cat <file>          print file contents");
    puts("  head <file> [n]     print first n lines (default 10)");
    puts("  wc <file>           count lines/words/bytes");
    puts("  touch <file>        create an empty file (O_CREAT)");
    puts("  mkdir <dir>         create a directory");
    puts("  rmdir <dir>         remove an empty directory");
    puts("  rm <file>           remove a file");
    puts("  uname               print system information");
    puts("  date                print current RTC date/time");
    puts("  mem                 print memory stats (/proc/meminfo)");
    puts("  sysinfo             print sysinfo(2) numbers");
    puts("  ps                  print this process's identity");
    puts("  fork                fork a child and wait for it");
    puts("  getpid|getppid|getpgid   print process ids");
    puts("  kill <pid>          send SIGTERM to a process");
    puts("  yield               call sched_yield()");
    puts("  exec <path> [args]  exec a program (replaces shell)");
    puts("  exit [code]         exit the shell");
}

/* ================================================================
 * cmd_echo / cmd_hello / cmd_clear
 * ================================================================ */
static void cmd_echo(const char *args) {
    if (args && *args) puts(args);
    else puts("");
}

/* ================================================================
 * cmd_ls — real getdents(2) directory listing
 * ================================================================ */
static void cmd_ls(const char *path) {
    const char *dir = (path && *path) ? path : ".";
    int fd = open(dir, O_RDONLY);
    if (fd < 0) {
        printf("ls: cannot open '%s' (errno %d)\n", dir, errno);
        return;
    }

    char buf[1024];
    int n = getdents((unsigned int)fd, buf, sizeof(buf));
    if (n < 0) {
        printf("ls: getdents failed (errno %d)\n", errno);
        close(fd);
        return;
    }

    int pos = 0;
    while (pos < n) {
        struct dirent64 *d = (struct dirent64 *)(buf + pos);
        if (d->d_reclen == 0) break;   /* defensive: malformed entry */
        if (strcmp(d->d_name, ".") != 0 && strcmp(d->d_name, "..") != 0) {
            printf("%s  ", d->d_name);
        }
        pos += d->d_reclen;
    }
    puts("");
    close(fd);
}

/* ================================================================
 * cmd_cat — open/read/write loop
 * ================================================================ */
static void cmd_cat(const char *path) {
    if (!path || !*path) { puts("cat: missing file"); return; }
    int fd = open(path, O_RDONLY);
    if (fd < 0) { printf("cat: cannot open '%s' (errno %d)\n", path, errno); return; }

    char buf[256];
    int n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        write(1, buf, (unsigned long)n);
    }
    close(fd);
}

/* ================================================================
 * cmd_head / cmd_wc — self-implemented line/word counting
 * ================================================================ */
static void cmd_head(const char *path, int max_lines) {
    if (!path || !*path) { puts("head: missing file"); return; }
    if (max_lines <= 0) max_lines = 10;
    int fd = open(path, O_RDONLY);
    if (fd < 0) { printf("head: cannot open '%s'\n", path); return; }

    char buf[256];
    int n, lines = 0;
    while ((n = read(fd, buf, sizeof(buf))) > 0 && lines < max_lines) {
        for (int i = 0; i < n && lines < max_lines; i++) {
            write(1, &buf[i], 1);
            if (buf[i] == '\n') lines++;
        }
    }
    close(fd);
}

static void cmd_wc(const char *path) {
    if (!path || !*path) { puts("wc: missing file"); return; }
    int fd = open(path, O_RDONLY);
    if (fd < 0) { printf("wc: cannot open '%s'\n", path); return; }

    char buf[256];
    int n;
    int lines = 0, words = 0, bytes = 0, in_word = 0;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        for (int i = 0; i < n; i++) {
            bytes++;
            char c = buf[i];
            if (c == '\n') lines++;
            if (c == ' ' || c == '\n' || c == '\t' || c == '\r') {
                in_word = 0;
            } else if (!in_word) {
                in_word = 1;
                words++;
            }
        }
    }
    close(fd);
    printf("%d lines  %d words  %d bytes  %s\n", lines, words, bytes, path);
}

/* ================================================================
 * cmd_date — epoch seconds → YYYY-MM-DD HH:MM:SS (self-implemented
 * civil-from-days algorithm, Howard Hinnant's public-domain method).
 * ================================================================ */
static void cmd_date(void) {
    struct timeval_u tv;
    if (gettimeofday(&tv, (void*)0) != 0) {
        puts("date: gettimeofday failed");
        return;
    }
    long long days = (long long)(tv.tv_sec / 86400);
    long long rem  = (long long)(tv.tv_sec % 86400);

    /* civil_from_days: z = days + 719468 */
    long long z = days + 719468;
    long long era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned long long doe = (unsigned long long)(z - era * 146097);
    unsigned long long yoe = (doe - doe/1460 + doe/36524 - doe/146096) / 365;
    long long y = (long long)yoe + era * 400;
    unsigned long long doy = doe - (365*yoe + yoe/4 - yoe/100);
    unsigned long long mp = (5*doy + 2)/153;
    unsigned long long d = doy - (153*mp+2)/5 + 1;
    unsigned long long m = mp < 10 ? mp + 3 : mp - 9;
    y += (m <= 2);

    int hh = (int)(rem / 3600);
    int mm = (int)((rem % 3600) / 60);
    int ss = (int)(rem % 60);

    printf("%04lld-%02llu-%02llu %02d:%02d:%02d (RTC)\n",
           y, m, d, hh, mm, ss);
}

/* ================================================================
 * cmd_mem — read /proc/meminfo and echo it
 * ================================================================ */
static void cmd_mem(void) {
    cmd_cat("/proc/meminfo");
}

/* ================================================================
 * cmd_sysinfo — sysinfo(2) numbers
 * ================================================================ */
static void cmd_sysinfo(void) {
    struct sysinfo_u si;
    if (sysinfo(&si) < 0) { puts("sysinfo: failed"); return; }
    printf("uptime=%llu s  totalram=%llu B  freeram=%llu B  procs=%u\n",
           si.uptime, si.totalram, si.freeram, si.procs);
}

/* ================================================================
 * cmd_ps — process identity (the kernel has no per-process /proc
 * enumeration; this prints the real, syscall-derived identity).
 * ================================================================ */
static void cmd_ps(void) {
    int pid  = getpid();
    int ppid = getppid();
    int pgid = getpgid(0);
    printf("PID=%d  PPID=%d  PGID=%d (userspace)\n", pid, ppid, pgid);
}

static void cmd_uname(void) {
    struct utsname u;
    if (uname(&u) < 0) { puts("uname: failed"); return; }
    printf("%s %s %s (%s)\n", u.sysname, u.release, u.version, u.machine);
}

static void cmd_touch(const char *path) {
    if (!path || !*path) { puts("touch: missing file"); return; }
    int fd = open(path, O_RDONLY | O_CREAT);
    if (fd < 0) { printf("touch: cannot create '%s' (errno %d)\n", path, errno); return; }
    close(fd);
    printf("touch: created %s\n", path);
}

static void cmd_exec(const char *args) {
    if (!args || !*args) { puts("exec: missing path"); return; }
    char path[128];
    int i = 0;
    while (*args && *args != ' ' && i < 127) path[i++] = *args++;
    path[i] = '\0';
    char *const argv[] = { path, (char*)0 };
    int ret = execve(path, argv, (char *const*)0);
    if (ret < 0) printf("exec failed: errno=%d\n", errno);
}

static void cmd_fork(void) {
    int pid = fork();
    if (pid < 0) {
        puts("fork failed");
    } else if (pid == 0) {
        printf("[child]  PID=%d PPID=%d PGID=%d\n", getpid(), getppid(), getpgid(0));
        exit(0);
    } else {
        int status = 0;
        waitpid(pid, &status, 0);
        printf("[parent] child %d exited with status %d\n", pid, status);
    }
}

int main(void) {
    char buf[256];

    printf("\n  AuroraOS Userspace Shell v3.0\n");
    printf("  Type 'help' for commands.\n\n");

    for (;;) {
        printf("user$ ");
        int n = 0;
        n = read(0, buf, sizeof(buf) - 1);
        if (n <= 0) { sched_yield(); continue; }
        buf[n] = '\0';
        trim_newline(buf);
        if (buf[0] == '\0') continue;

        /* Parse command */
        if (strcmp(buf, "help") == 0) {
            cmd_help();
        } else if (strncmp(buf, "echo", 4) == 0 && (buf[4] == '\0' || buf[4] == ' ')) {
            cmd_echo(buf[4] ? buf + 5 : "");
        } else if (strcmp(buf, "hello") == 0) {
            puts("Hello from userspace shell!");
        } else if (strcmp(buf, "clear") == 0) {
            printf("\x1b[2J\x1b[H");
        } else if (strcmp(buf, "pwd") == 0) {
            char cwd[256];
            if (getcwd(cwd, sizeof(cwd)) >= 0) puts(cwd);
            else puts("pwd: getcwd failed");
        } else if (strncmp(buf, "cd ", 3) == 0) {
            if (chdir(buf + 3) < 0) printf("cd: failed (errno %d)\n", errno);
        } else if (strncmp(buf, "ls", 2) == 0 && (buf[2] == '\0' || buf[2] == ' ')) {
            cmd_ls(buf[2] == ' ' ? buf + 3 : "");
        } else if (strncmp(buf, "cat ", 4) == 0) {
            cmd_cat(buf + 4);
        } else if (strncmp(buf, "head ", 5) == 0) {
            char *p = buf + 5;
            char *sp = p;
            while (*sp && *sp != ' ') sp++;
            int lines = 0;
            if (*sp == ' ') { *sp = '\0'; lines = atoi(sp + 1); }
            cmd_head(p, lines);
        } else if (strncmp(buf, "wc ", 3) == 0) {
            cmd_wc(buf + 3);
        } else if (strncmp(buf, "touch ", 6) == 0) {
            cmd_touch(buf + 6);
        } else if (strncmp(buf, "mkdir ", 6) == 0) {
            if (mkdir(buf + 6, 0755) < 0) printf("mkdir: failed (errno %d)\n", errno);
        } else if (strncmp(buf, "rmdir ", 6) == 0) {
            if (rmdir(buf + 6) < 0) printf("rmdir: failed (errno %d)\n", errno);
        } else if (strncmp(buf, "rm ", 3) == 0) {
            if (unlink(buf + 3) < 0) printf("rm: failed (errno %d)\n", errno);
        } else if (strcmp(buf, "uname") == 0) {
            cmd_uname();
        } else if (strcmp(buf, "date") == 0) {
            cmd_date();
        } else if (strcmp(buf, "mem") == 0) {
            cmd_mem();
        } else if (strcmp(buf, "sysinfo") == 0) {
            cmd_sysinfo();
        } else if (strcmp(buf, "ps") == 0) {
            cmd_ps();
        } else if (strcmp(buf, "fork") == 0) {
            cmd_fork();
        } else if (strcmp(buf, "getpid") == 0) {
            printf("PID=%d\n", getpid());
        } else if (strcmp(buf, "getppid") == 0) {
            printf("PPID=%d\n", getppid());
        } else if (strcmp(buf, "getpgid") == 0) {
            printf("PGID=%d\n", getpgid(0));
        } else if (strncmp(buf, "kill ", 5) == 0) {
            int pid = atoi(buf + 5);
            if (kill(pid, 15) < 0) printf("kill: failed (errno %d)\n", errno);
            else printf("kill: SIGTERM sent to %d\n", pid);
        } else if (strcmp(buf, "yield") == 0) {
            sched_yield();
            puts("yield ok");
        } else if (strncmp(buf, "exec ", 5) == 0) {
            cmd_exec(buf + 5);
        } else if (strncmp(buf, "exit", 4) == 0 && (buf[4] == '\0' || buf[4] == ' ')) {
            int code = buf[4] ? atoi(buf + 5) : 0;
            printf("Exiting with code %d\n", code);
            exit(code);
        } else {
            printf("Unknown: %s (try 'help')\n", buf);
        }
    }
    return 0;
}
