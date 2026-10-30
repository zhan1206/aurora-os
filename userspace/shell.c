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
/* FIXED (v4.6.0): RPT-S14.3 - use the one public libc header instead of a
 * hand-maintained copy of every prototype and ABI structure. */
#include "libc.h"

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
    /* FIXED (v4.6.0): RPT-S14.3 - `echo  x` used to copy the second space
     * into the output (the dispatcher sliced at a fixed offset).  Word-split
     * the argument text and join the words with exactly one space. */
    int first = 1;
    while (args && *args) {
        while (*args == ' ' || *args == '\t') args++;
        if (!*args) break;
        const char *start = args;
        while (*args && *args != ' ' && *args != '\t') args++;
        if (!first) write(1, " ", 1);
        write(1, start, (unsigned long)(args - start));
        first = 0;
    }
    write(1, "\n", 1);
}

/* ================================================================
 * cmd_ls - real getdents(2) directory listing
 *
 * FIXED (v4.6.0): RPT-S14.3 - the old code opened "." , which the kernel's
 * vfs_lookup() rejects (it only resolves absolute paths), and read a single
 * 1024-byte getdents batch.  Resolve the cwd to an absolute path and loop
 * until the kernel returns 0.
 * ================================================================ */
static void cmd_ls(const char *path) {
    char dir[256];
    if (path && *path) {
        if (path[0] == '/') {
            snprintf(dir, sizeof(dir), "%s", path);
        } else {
            char cwd[200];
            if (getcwd(cwd, sizeof(cwd)) < 0) {
                cwd[0] = '/';
                cwd[1] = '\0';
            }
            unsigned long len = strlen(cwd);
            if (len > 0 && cwd[len - 1] == '/')
                snprintf(dir, sizeof(dir), "%s%s", cwd, path);
            else
                snprintf(dir, sizeof(dir), "%s/%s", cwd, path);
        }
    } else if (getcwd(dir, sizeof(dir)) < 0) {
        dir[0] = '/';
        dir[1] = '\0';
    }

    int fd = open(dir, O_RDONLY);
    if (fd < 0) {
        printf("ls: cannot open '%s' (errno %d)\n", dir, errno);
        return;
    }

    char buf[1024];
    ssize_t n;
    int printed = 0;
    for (;;) {
        n = getdents((unsigned int)fd, buf, sizeof(buf));
        if (n < 0) {
            printf("ls: getdents failed (errno %d)\n", errno);
            close(fd);
            return;
        }
        if (n == 0) break;

        long pos = 0;
        while (pos < n) {
            struct dirent64 *d = (struct dirent64 *)(buf + pos);
            if (d->d_reclen < 20 || pos + d->d_reclen > n) break;
            if (strcmp(d->d_name, ".") != 0 && strcmp(d->d_name, "..") != 0) {
                printf("%s%s  ", d->d_name,
                       d->d_type == DT_DIR ? "/" : "");
                printed = 1;
            }
            pos += d->d_reclen;
        }
    }
    if (printed) puts("");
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
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(1, buf + off, (unsigned long)(n - off));
            if (w <= 0) break;
            off += w;
        }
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
    ssize_t n;
    int lines = 0;
    while ((n = read(fd, buf, sizeof(buf))) > 0 && lines < max_lines) {
        for (ssize_t i = 0; i < n && lines < max_lines; i++) {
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
    ssize_t n;
    int lines = 0, words = 0, bytes = 0, in_word = 0;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        for (ssize_t i = 0; i < n; i++) {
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
    while (args && *args == ' ') args++;
    if (!args || !*args) { puts("exec: missing path"); return; }

    /* FIXED (v4.6.0): RPT-S14.3 - exec always passed argc=1: the tail of
     * the command line was dropped.  Parse a real argv vector; execve()
     * replaces this shell, so the buffer only has to stay alive until the
     * syscall. */
    char work[256];
    snprintf(work, sizeof(work), "%s", args);
    char *argv[17];
    int argc = 0;
    char *p = work;
    while (*p && argc < 16) {
        while (*p == ' ') p++;
        if (!*p) break;
        argv[argc++] = p;
        while (*p && *p != ' ') p++;
        if (*p) *p++ = '\0';
    }
    argv[argc] = (char *)0;
    if (argc == 0) { puts("exec: missing path"); return; }

    /* The kernel resolves absolute paths; qualify a relative program name
     * against the cwd before exec. */
    char path[256];
    if (argv[0][0] != '/') {
        char cwd[200];
        if (getcwd(cwd, sizeof(cwd)) < 0) {
            cwd[0] = '/';
            cwd[1] = '\0';
        }
        unsigned long len = strlen(cwd);
        if (len > 0 && cwd[len - 1] == '/')
            snprintf(path, sizeof(path), "%s%s", cwd, argv[0]);
        else
            snprintf(path, sizeof(path), "%s/%s", cwd, argv[0]);
        argv[0] = path;
    }

    int ret = execve(argv[0], argv, (char *const *)0);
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

/*
 * FIXED (v4.6.0): RPT-S14.3 - `kill abc` was atoi()'d to 0, i.e. kill(0,
 * SIGTERM), which signals the whole process group (and may hit the idle
 * task).  Require a positive decimal pid and reject trailing junk.
 */
static int parse_pid(const char *s, int *out) {
    while (*s == ' ') s++;
    if (*s < '0' || *s > '9') return -1;
    long v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        if (v > 0x7FFFFFFF) return -1;
        s++;
    }
    while (*s == ' ') s++;
    if (*s != '\0') return -1;
    if (v <= 0) return -1;
    *out = (int)v;
    return 0;
}

int main(void) {
    char buf[256];

    printf("\n  AuroraOS Userspace Shell v3.0\n");
    printf("  Type 'help' for commands.\n\n");

    for (;;) {
        printf("user$ ");
        ssize_t n = read(0, buf, sizeof(buf) - 1);
        if (n <= 0) { sched_yield(); continue; }
        buf[n] = '\0';
        trim_newline(buf);
        if (buf[0] == '\0') continue;

        /* Parse command */
        if (strcmp(buf, "help") == 0) {
            cmd_help();
        } else if (strncmp(buf, "echo", 4) == 0 && (buf[4] == '\0' || buf[4] == ' ')) {
            cmd_echo(buf + 4);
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
            int pid = 0;
            if (parse_pid(buf + 5, &pid) != 0) {
                puts("kill: invalid pid (usage: kill <positive-pid>)");
            } else if (kill(pid, 15) < 0) {
                printf("kill: failed (errno %d)\n", errno);
            } else {
                printf("kill: SIGTERM sent to %d\n", pid);
            }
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
