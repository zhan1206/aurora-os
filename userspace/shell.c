/*
 * userspace/shell.c - AuroraOS userspace shell (1.0 backlog S10 rewrite)
 *
 * 1.0 backlog S10 ("两套 shell 命令不一致"): the userspace shell only had
 * about half of the everyday commands, and several of the ones it had were
 * stubs.  This rewrite closes the gap with the 44-command kernel shell:
 * every command listed below is genuinely implemented on top of the
 * kernel's existing syscall ABI (open/read/write/getdents/fstat/mkdir/
 * unlink/rmdir/rename/kill/waitpid/fork/execve) plus the /proc filesystem
 * (/proc/meminfo, /proc/mounts, /proc/ps) — no third-party code.
 *
 * Command table (32 commands, help prints one line per command):
 *   help echo hello clear pwd cd ls cat head wc touch mkdir rmdir rm cp mv
 *   uname date mem sysinfo ps free df fork bg getpid getppid getpgid kill
 *   yield exec exit
 *
 * How to reach this shell from a fresh BIOS boot:
 *   boot -> login prompt "Username:" -> log in as `guest` (no password)
 *   -> kernel shell -> `exec /shell` -> this userspace shell (`user$ `).
 *
 * The 1.0 additions relative to the old shell are: cp, mv, df, free, bg
 * (background child used to demonstrate a real `kill`), real `ps` from
 * /proc/ps, `ls -l` sizes from fstat(2), path resolution for relative
 * names, and a table-driven dispatch/help so the command count is a real
 * compile-time constant.
 */
#include "libc.h"

#define LINE_MAX 512

/* ================================================================
 * Small string helpers (self-written; the libc has no strchr/strtok use
 * here on purpose — everything is a few lines and explicit).
 * ================================================================ */
static int is_space(char c) {
    return c == ' ' || c == '\t';
}

static const char *skip_spaces(const char *p) {
    if (!p) return "";
    while (*p && is_space(*p)) p++;
    return p;
}

/* Copy the first whitespace-delimited word to @out.  Returns a pointer to
 * the first character after the word (possibly the NUL terminator). */
static const char *next_word(const char *p, char *out, unsigned long cap) {
    unsigned long n = 0;
    p = skip_spaces(p);
    while (*p && !is_space(*p)) {
        if (n + 1 < cap) out[n++] = *p;
        p++;
    }
    out[n] = '\0';
    return p;
}

static void trim_newline(char *s) {
    int len = (int)strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r')) {
        s[--len] = '\0';
    }
}

/* Write @s padded with spaces to @width columns (the libc printf has no
 * '-' (left-align) flag, so table output uses this helper). */
static void pad_out(const char *s, int width) {
    int n = (int)strlen(s);
    write(1, s, (unsigned long)n);
    while (n < width) {
        write(1, " ", 1);
        n++;
    }
}

/* Resolve @in (absolute or relative to the cwd) into an absolute path.
 * The kernel's vfs_lookup() only accepts absolute paths, so every command
 * that takes a path goes through here first. */
static int resolve_path(const char *in, char *out, unsigned long outsz) {
    if (!in || !out || !in[0]) return -1;
    if (in[0] == '/') {
        snprintf(out, outsz, "%s", in);
        return 0;
    }
    char cwd[200];
    if (getcwd(cwd, sizeof(cwd)) < 0) {
        cwd[0] = '/';
        cwd[1] = '\0';
    }
    unsigned long len = strlen(cwd);
    if (len > 0 && cwd[len - 1] == '/') {
        snprintf(out, outsz, "%s%s", cwd, in);
    } else {
        snprintf(out, outsz, "%s/%s", cwd, in);
    }
    return 0;
}

/* Read up to @cap-1 bytes of @path into @buf (NUL-terminated).  Returns the
 * number of bytes read, 0 on failure. */
static unsigned long read_all(const char *path, char *buf, unsigned long cap) {
    if (!buf || cap == 0) return 0;
    buf[0] = '\0';
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    unsigned long total = 0;
    for (;;) {
        if (total + 1 >= cap) break;
        ssize_t n = read(fd, buf + total, cap - 1 - total);
        if (n <= 0) break;
        total += (unsigned long)n;
    }
    close(fd);
    buf[total] = '\0';
    return total;
}

/* Stream a file to stdout.  Returns 0 on success, -1 if it cannot open. */
static int cat_file(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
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
    return 0;
}

/* Copy @src to @dst (truncating/creating @dst).  Returns 0 on success and
 * stores the byte count in @copied. */
static int copy_file(const char *src, const char *dst, unsigned long *copied) {
    int in = open(src, O_RDONLY);
    if (in < 0) return -1;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC);
    if (out < 0) {
        close(in);
        return -2;
    }
    char buf[512];
    ssize_t n;
    unsigned long total = 0;
    int failed = 0;
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (unsigned long)(n - off));
            if (w <= 0) { failed = 1; break; }
            off += w;
        }
        if (failed) break;
        total += (unsigned long)n;
    }
    if (n < 0) failed = 1;
    close(in);
    close(out);
    if (failed) return -3;
    if (copied) *copied = total;
    return 0;
}

/* Strict positive decimal parser (same contract as the old shell's). */
static int parse_pid(const char *s, int *out) {
    while (is_space(*s)) s++;
    if (*s < '0' || *s > '9') return -1;
    long v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        if (v > 0x7FFFFFFF) return -1;
        s++;
    }
    while (is_space(*s)) s++;
    if (*s != '\0') return -1;
    if (v <= 0) return -1;
    *out = (int)v;
    return 0;
}

/* ================================================================
 * Commands
 * ================================================================ */

static void cmd_help(const char *args);

static void cmd_echo(const char *args) {
    int first = 1;
    const char *p = args;
    while (p && *p) {
        p = skip_spaces(p);
        if (!*p) break;
        const char *start = p;
        while (*p && !is_space(*p)) p++;
        if (!first) write(1, " ", 1);
        write(1, start, (unsigned long)(p - start));
        first = 0;
    }
    write(1, "\n", 1);
}

static void cmd_hello(const char *args) {
    (void)args;
    puts("Hello from userspace shell!");
}

static void cmd_clear(const char *args) {
    (void)args;
    printf("\x1b[2J\x1b[H");
}

static void cmd_pwd(const char *args) {
    (void)args;
    char cwd[256];
    if (getcwd(cwd, sizeof(cwd)) >= 0) puts(cwd);
    else puts("pwd: getcwd failed");
}

static void cmd_cd(const char *args) {
    char word[256], abs[256];
    next_word(args, word, sizeof(word));
    if (!word[0]) { puts("cd: missing directory"); return; }
    if (resolve_path(word, abs, sizeof(abs)) != 0) {
        puts("cd: invalid path");
        return;
    }
    if (chdir(abs) < 0) printf("cd: cannot enter '%s' (errno %d)\n", abs, errno);
}

/* ================================================================
 * ls - real getdents(2) listing; -l adds fstat(2) type/size columns.
 * ================================================================ */
static void cmd_ls(const char *args) {
    int long_fmt = 0;
    int show_all = 0;
    char path[256];
    path[0] = '\0';

    const char *p = skip_spaces(args);
    while (*p == '-') {
        p++;
        while (*p && !is_space(*p)) {
            if (*p == 'l') long_fmt = 1;
            else if (*p == 'a') show_all = 1;
            p++;
        }
        p = skip_spaces(p);
    }
    if (*p) next_word(p, path, sizeof(path));

    char abs[256];
    if (path[0]) {
        if (resolve_path(path, abs, sizeof(abs)) != 0) {
            puts("ls: invalid path");
            return;
        }
    } else if (getcwd(abs, sizeof(abs)) < 0) {
        abs[0] = '/';
        abs[1] = '\0';
    }

    int fd = open(abs, O_RDONLY);
    if (fd < 0) {
        printf("ls: cannot open '%s' (errno %d)\n", abs, errno);
        return;
    }

    char dirbuf[1024];
    ssize_t n;
    int printed = 0;
    for (;;) {
        n = getdents((unsigned int)fd, dirbuf, sizeof(dirbuf));
        if (n < 0) {
            printf("ls: getdents failed (errno %d)\n", errno);
            break;
        }
        if (n == 0) break;
        long pos = 0;
        while (pos < n) {
            struct dirent64 *d = (struct dirent64 *)(dirbuf + pos);
            if (d->d_reclen < 20 || pos + d->d_reclen > n) break;
            pos += d->d_reclen;
            if (!show_all &&
                (strcmp(d->d_name, ".") == 0 || strcmp(d->d_name, "..") == 0)) {
                continue;
            }
            int isdir = (d->d_type == DT_DIR);
            if (!long_fmt) {
                printf("%s%s  ", d->d_name, isdir ? "/" : "");
                printed = 1;
                continue;
            }
            /* Long form: type character + real size from fstat(2). */
            unsigned long long size = 0;
            if (isdir) {
                printf("d");
            } else {
                char full[512];
                if (strcmp(abs, "/") == 0) snprintf(full, sizeof(full), "/%s", d->d_name);
                else snprintf(full, sizeof(full), "%s/%s", abs, d->d_name);
                int ffd = open(full, O_RDONLY);
                if (ffd >= 0) {
                    struct stat_u st;
                    if (fstat(ffd, &st) == 0) size = st.st_size;
                    close(ffd);
                }
                printf("-");
            }
            printf(" %10llu  %s%s\n", size, d->d_name, isdir ? "/" : "");
            printed = 1;
        }
    }
    if (printed && !long_fmt) puts("");
    close(fd);
}

static void cmd_cat(const char *args) {
    char word[256], abs[256];
    next_word(args, word, sizeof(word));
    if (!word[0]) { puts("cat: missing file"); return; }
    if (resolve_path(word, abs, sizeof(abs)) != 0) { puts("cat: invalid path"); return; }
    if (cat_file(abs) != 0) {
        printf("cat: cannot open '%s' (errno %d)\n", abs, errno);
    }
}

static void cmd_head(const char *args) {
    char word[256], abs[256];
    const char *p = skip_spaces(args);
    next_word(p, word, sizeof(word));
    p = skip_spaces(p + strlen(word));
    int max_lines = (*p) ? atoi(p) : 10;
    if (max_lines <= 0) max_lines = 10;
    if (!word[0]) { puts("head: missing file"); return; }
    if (resolve_path(word, abs, sizeof(abs)) != 0) { puts("head: invalid path"); return; }

    int fd = open(abs, O_RDONLY);
    if (fd < 0) { printf("head: cannot open '%s'\n", abs); return; }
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

static void cmd_wc(const char *args) {
    char word[256], abs[256];
    next_word(args, word, sizeof(word));
    if (!word[0]) { puts("wc: missing file"); return; }
    if (resolve_path(word, abs, sizeof(abs)) != 0) { puts("wc: invalid path"); return; }

    int fd = open(abs, O_RDONLY);
    if (fd < 0) { printf("wc: cannot open '%s'\n", abs); return; }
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
    printf("%d lines  %d words  %d bytes  %s\n", lines, words, bytes, abs);
}

static void cmd_touch(const char *args) {
    char word[256], abs[256];
    next_word(args, word, sizeof(word));
    if (!word[0]) { puts("touch: missing file"); return; }
    if (resolve_path(word, abs, sizeof(abs)) != 0) { puts("touch: invalid path"); return; }
    int fd = open(abs, O_RDONLY | O_CREAT);
    if (fd < 0) {
        printf("touch: cannot create '%s' (errno %d)\n", abs, errno);
        return;
    }
    close(fd);
    printf("touch: created %s\n", abs);
}

static void cmd_mkdir(const char *args) {
    char word[256], abs[256];
    next_word(args, word, sizeof(word));
    if (!word[0]) { puts("mkdir: missing directory"); return; }
    if (resolve_path(word, abs, sizeof(abs)) != 0) { puts("mkdir: invalid path"); return; }
    if (mkdir(abs, 0755) < 0) {
        printf("mkdir: cannot create '%s' (errno %d)\n", abs, errno);
        return;
    }
    printf("mkdir: created %s\n", abs);
}

static void cmd_rmdir(const char *args) {
    char word[256], abs[256];
    next_word(args, word, sizeof(word));
    if (!word[0]) { puts("rmdir: missing directory"); return; }
    if (resolve_path(word, abs, sizeof(abs)) != 0) { puts("rmdir: invalid path"); return; }
    if (rmdir(abs) < 0) {
        printf("rmdir: cannot remove '%s' (errno %d)\n", abs, errno);
        return;
    }
    printf("rmdir: removed %s\n", abs);
}

static void cmd_rm(const char *args) {
    char word[256], abs[256];
    next_word(args, word, sizeof(word));
    if (!word[0]) { puts("rm: missing file (usage: rm <file>)"); return; }
    if (resolve_path(word, abs, sizeof(abs)) != 0) { puts("rm: invalid path"); return; }
    if (unlink(abs) < 0) {
        printf("rm: cannot remove '%s' (errno %d)\n", abs, errno);
        return;
    }
    printf("rm: removed %s\n", abs);
}

static void cmd_cp(const char *args) {
    char srcw[256], dstw[256], src[256], dst[256];
    const char *p = skip_spaces(args);
    next_word(p, srcw, sizeof(srcw));
    p = skip_spaces(p + strlen(srcw));
    next_word(p, dstw, sizeof(dstw));
    if (!srcw[0] || !dstw[0]) { puts("cp: usage: cp <source> <dest>"); return; }
    if (resolve_path(srcw, src, sizeof(src)) != 0 ||
        resolve_path(dstw, dst, sizeof(dst)) != 0) {
        puts("cp: invalid path");
        return;
    }
    unsigned long copied = 0;
    int rc = copy_file(src, dst, &copied);
    if (rc != 0) {
        if (rc == -1) printf("cp: cannot open '%s' (errno %d)\n", src, errno);
        else if (rc == -2) printf("cp: cannot create '%s' (errno %d)\n", dst, errno);
        else printf("cp: write failed on '%s' (errno %d)\n", dst, errno);
        return;
    }
    printf("cp: %s -> %s (%llu bytes)\n", src, dst, (unsigned long long)copied);
}

static void cmd_mv(const char *args) {
    char srcw[256], dstw[256], src[256], dst[256];
    const char *p = skip_spaces(args);
    next_word(p, srcw, sizeof(srcw));
    p = skip_spaces(p + strlen(srcw));
    next_word(p, dstw, sizeof(dstw));
    if (!srcw[0] || !dstw[0]) { puts("mv: usage: mv <source> <dest>"); return; }
    if (resolve_path(srcw, src, sizeof(src)) != 0 ||
        resolve_path(dstw, dst, sizeof(dst)) != 0) {
        puts("mv: invalid path");
        return;
    }

    if (rename(src, dst) == 0) {
        printf("mv: renamed %s -> %s\n", src, dst);
        return;
    }

    int err = errno;
    if (err == 18 /* EXDEV: different filesystem */) {
        /* POSIX mv fallback: copy the contents, then unlink the source. */
        unsigned long copied = 0;
        int rc = copy_file(src, dst, &copied);
        if (rc != 0) {
            printf("mv: copy fallback failed (rc=%d errno=%d)\n", rc, errno);
            return;
        }
        if (unlink(src) < 0) {
            printf("mv: copied but cannot remove source '%s' (errno %d)\n", src, errno);
            return;
        }
        printf("mv: %s -> %s (copy across filesystems, %llu bytes)\n",
               src, dst, (unsigned long long)copied);
        return;
    }
    printf("mv: cannot rename '%s' -> '%s' (errno %d)\n", src, dst, err);
}

/* ================================================================
 * uname / date / mem / sysinfo
 * ================================================================ */
static void cmd_uname(const char *args) {
    (void)args;
    struct utsname u;
    if (uname(&u) < 0) { puts("uname: failed"); return; }
    printf("%s %s %s (%s)\n", u.sysname, u.release, u.version, u.machine);
}

/* epoch seconds -> civil date (Howard Hinnant's public-domain algorithm;
 * self-written implementation, no library call). */
static void cmd_date(const char *args) {
    (void)args;
    struct timeval_u tv;
    if (gettimeofday(&tv, (void *)0) != 0) {
        puts("date: gettimeofday failed");
        return;
    }
    long long days = (long long)(tv.tv_sec / 86400);
    long long rem = (long long)(tv.tv_sec % 86400);

    long long z = days + 719468;
    long long era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned long long doe = (unsigned long long)(z - era * 146097);
    unsigned long long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long long y = (long long)yoe + era * 400;
    unsigned long long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned long long mp = (5 * doy + 2) / 153;
    unsigned long long d = doy - (153 * mp + 2) / 5 + 1;
    unsigned long long m = mp < 10 ? mp + 3 : mp - 9;
    y += (m <= 2);

    int hh = (int)(rem / 3600);
    int mm = (int)((rem % 3600) / 60);
    int ss = (int)(rem % 60);
    printf("%04lld-%02llu-%02llu %02d:%02d:%02d (RTC)\n",
           y, m, d, hh, mm, ss);
}

static void cmd_mem(const char *args) {
    (void)args;
    if (cat_file("/proc/meminfo") != 0) puts("mem: /proc/meminfo unavailable");
}

static void cmd_sysinfo(const char *args) {
    (void)args;
    struct sysinfo_u si;
    if (sysinfo(&si) < 0) { puts("sysinfo: failed"); return; }
    printf("uptime=%llu s  totalram=%llu B  freeram=%llu B  procs=%u\n",
           si.uptime, si.totalram, si.freeram, (unsigned int)si.procs);
}

/* ================================================================
 * ps - real system-wide process list from /proc/ps (kernel sched dump)
 * ================================================================ */
static void cmd_ps(const char *args) {
    (void)args;
    char buf[2048];
    unsigned long n = read_all("/proc/ps", buf, sizeof(buf));
    if (n > 0) {
        write(1, buf, n);
        if (buf[n - 1] != '\n') puts("");
        return;
    }
    /* Fallback (should not happen on a full boot): report this process. */
    printf("PID=%d  PPID=%d  PGID=%d (userspace; /proc/ps unavailable)\n",
           getpid(), getppid(), getpgid(0));
}

/* ================================================================
 * free - memory statistics from sysinfo(2)
 * ================================================================ */
static void cmd_free(const char *args) {
    (void)args;
    struct sysinfo_u si;
    if (sysinfo(&si) < 0) { puts("free: sysinfo failed"); return; }
    unsigned long long total_k = si.totalram / 1024ULL;
    unsigned long long free_k = si.freeram / 1024ULL;
    unsigned long long used_k = (total_k > free_k) ? total_k - free_k : 0;
    printf("              total        used        free\n");
    printf("Mem:      %8llu KiB %8llu KiB %8llu KiB\n", total_k, used_k, free_k);
}

/* ================================================================
 * df - mounted filesystems from /proc/mounts + memory statistics from
 * /proc/meminfo.
 *
 * AuroraOS mounts its root (and /tmp) on memory-backed filesystems
 * (ramfs/tmpfs/devtmpfs): their storage IS the kernel RAM pool, so the
 * capacity/used/available columns are the real buddy-allocator numbers for
 * those rows (exactly the numbers the kernel shell's `df` reports).  Rows
 * for the pseudo filesystems (proc/sysfs) have no capacity and print "-".
 * ================================================================ */
static unsigned long long parse_kb_field(const char *buf, const char *key) {
    const char *p = buf;
    unsigned long kl = strlen(key);
    while (p && *p) {
        if (strncmp(p, key, kl) == 0) {
            p += kl;
            while (*p == ' ' || *p == '\t') p++;
            return (unsigned long long)atoi(p);
        }
        while (*p && *p != '\n') p++;
        if (*p == '\n') p++;
    }
    return 0;
}

static int is_memory_fs(const char *type) {
    return strcmp(type, "ramfs") == 0 || strcmp(type, "tmpfs") == 0 ||
           strcmp(type, "devtmpfs") == 0;
}

static void cmd_df(const char *args) {
    (void)args;
    char mounts[2048];
    char meminfo[512];
    read_all("/proc/mounts", mounts, sizeof(mounts));
    read_all("/proc/meminfo", meminfo, sizeof(meminfo));

    unsigned long long total_k = parse_kb_field(meminfo, "MemTotal:");
    unsigned long long free_k = parse_kb_field(meminfo, "MemFree:");
    unsigned long long used_k = (total_k > free_k) ? total_k - free_k : 0;
    int use_pct = 0;
    if (total_k > 0) use_pct = (int)(used_k * 100ULL / total_k);

    puts("Filesystem     Type       1K-blocks      Used  Available Use%  Mounted on");
    if (mounts[0] == '\0') {
        /* /proc/mounts unavailable: still report the root RAM pool. */
        pad_out("ramfs", 15);
        pad_out("ramfs", 10);
        printf("%10llu %9llu %10llu %3d%%  %s\n",
               total_k, used_k, free_k, use_pct, "/");
        return;
    }

    const char *p = mounts;
    while (*p) {
        char dev[64], mnt[128], type[32];
        int k = 0;
        /* dev */
        while (*p && *p != ' ' && *p != '\n' && k < (int)sizeof(dev) - 1) dev[k++] = *p++;
        dev[k] = '\0';
        while (*p == ' ') p++;
        /* mount point */
        k = 0;
        while (*p && *p != ' ' && *p != '\n' && k < (int)sizeof(mnt) - 1) mnt[k++] = *p++;
        mnt[k] = '\0';
        while (*p == ' ') p++;
        /* type */
        k = 0;
        while (*p && *p != ' ' && *p != '\n' && k < (int)sizeof(type) - 1) type[k++] = *p++;
        type[k] = '\0';
        /* skip the rest of the line */
        while (*p && *p != '\n') p++;
        if (*p == '\n') p++;

        if (dev[0] == '\0' || mnt[0] == '\0') continue;

        pad_out(dev, 15);
        pad_out(type, 10);
        if (is_memory_fs(type)) {
            printf("%10llu %9llu %10llu %3d%%  %s\n",
                   total_k, used_k, free_k, use_pct, mnt);
        } else {
            printf("%10s %9s %10s %3s  %s\n", "-", "-", "-", "-", mnt);
        }
    }
}

/* ================================================================
 * fork / bg / identity / kill
 * ================================================================ */
static void cmd_fork(const char *args) {
    (void)args;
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

/* bg: fork a real background child that stays alive until killed.  This is
 * what makes the `kill` command demonstrable end-to-end: start it, `ps`
 * shows it, `kill <pid>` delivers SIGTERM and the shell reaps it. */
static void cmd_bg(const char *args) {
    (void)args;
    int pid = fork();
    if (pid < 0) {
        puts("bg: fork failed");
        return;
    }
    if (pid == 0) {
        int self = getpid();
        printf("[bg] child pid=%d running (use 'kill %d' to stop)\n", self, self);
        for (;;) sched_yield();
    }
    printf("[bg] started background child pid=%d\n", pid);
}

static void cmd_getpid(const char *args) {
    (void)args;
    printf("PID=%d\n", getpid());
}

static void cmd_getppid(const char *args) {
    (void)args;
    printf("PPID=%d\n", getppid());
}

static void cmd_getpgid(const char *args) {
    (void)args;
    printf("PGID=%d\n", getpgid(0));
}

static void cmd_kill(const char *args) {
    char pidbuf[16], sigbuf[16];
    const char *p = skip_spaces(args);
    if (!*p) { puts("kill: usage: kill <pid> [signal]"); return; }
    p = next_word(p, pidbuf, sizeof(pidbuf));
    int pid = 0;
    if (parse_pid(pidbuf, &pid) != 0) {
        puts("kill: invalid pid (usage: kill <positive-pid> [signal])");
        return;
    }
    int sig = 15;   /* SIGTERM */
    p = skip_spaces(p);
    if (*p) {
        next_word(p, sigbuf, sizeof(sigbuf));
        sig = atoi(sigbuf);
        if (sig <= 0 || sig > 64) { puts("kill: invalid signal"); return; }
    }
    if (kill(pid, sig) < 0) {
        printf("kill: cannot signal pid %d (errno %d)\n", pid, errno);
        return;
    }
    printf("kill: signal %d sent to pid %d\n", sig, pid);

    /* If the target is one of our children, reap it so `ps` no longer lists
     * a zombie.  Non-children return -1 immediately (ECHILD). */
    if (sig == 9 || sig == 15) {
        int st = 0;
        int reaped = 0;
        for (int i = 0; i < 200; i++) {
            int w = waitpid(pid, &st, 1 /* WNOHANG */);
            if (w == pid) { reaped = 1; break; }
            if (w < 0) break;
            sched_yield();
        }
        if (reaped) printf("kill: pid %d terminated (status %d) and reaped\n", pid, st);
    }
}

static void cmd_yield(const char *args) {
    (void)args;
    sched_yield();
    puts("yield ok");
}

static void cmd_exec(const char *args) {
    char work[256];
    next_word(args, work, sizeof(work));
    if (!work[0]) { puts("exec: missing path"); return; }

    /* Re-parse the whole tail into an argv vector; execve() replaces this
     * process, so the buffers only need to live until the syscall. */
    snprintf(work, sizeof(work), "%s", skip_spaces(args));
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

    /* Qualify a relative program name against the cwd. */
    char path[256];
    if (argv[0][0] != '/') {
        if (resolve_path(argv[0], path, sizeof(path)) != 0) {
            puts("exec: invalid path");
            return;
        }
        argv[0] = path;
    }
    int ret = execve(argv[0], argv, (char *const *)0);
    if (ret < 0) printf("exec failed: errno=%d\n", errno);
}

static void cmd_exit(const char *args) {
    const char *p = skip_spaces(args);
    int code = (*p) ? atoi(p) : 0;
    printf("Exiting with code %d\n", code);
    exit(code);
}

/* ================================================================
 * Dispatch table + help
 *
 * The table is the single source of truth for dispatch AND for the help
 * output (one line per command, so the command count is machine-readable
 * and cannot drift from the implementation).
 * ================================================================ */
typedef void (*ucmd_fn)(const char *args);

struct ucmd {
    const char *name;
    const char *desc;
    ucmd_fn     fn;
};

static const struct ucmd ucmds[] = {
    { "bg",       "fork a background child process (killed with kill)", cmd_bg },
    { "cat",      "cat <file>          print file contents", cmd_cat },
    { "cd",       "cd <dir>            change current directory", cmd_cd },
    { "clear",    "clear               clear the screen (ANSI)", cmd_clear },
    { "cp",       "cp <src> <dst>      copy file contents", cmd_cp },
    { "date",     "date                print current RTC date/time", cmd_date },
    { "df",       "df                  filesystem usage from /proc/mounts", cmd_df },
    { "echo",     "echo <words>        print words", cmd_echo },
    { "exec",     "exec <path> [args]  exec a program (replaces shell)", cmd_exec },
    { "exit",     "exit [code]         exit the shell", cmd_exit },
    { "fork",     "fork                fork a child and wait for it", cmd_fork },
    { "free",     "free                print memory statistics", cmd_free },
    { "getpgid",  "getpgid             print the process group id", cmd_getpgid },
    { "getpid",   "getpid              print the process id", cmd_getpid },
    { "getppid",  "getppid             print the parent process id", cmd_getppid },
    { "head",     "head <file> [n]     print first n lines (default 10)", cmd_head },
    { "hello",    "hello               print a greeting", cmd_hello },
    { "help",     "help                show this command list", cmd_help },
    { "kill",     "kill <pid> [sig]    send a signal (default SIGTERM)", cmd_kill },
    { "ls",       "ls [-l] [-a] [dir]  list directory entries (types/sizes)", cmd_ls },
    { "mem",      "mem                 print /proc/meminfo", cmd_mem },
    { "mkdir",    "mkdir <dir>         create a directory", cmd_mkdir },
    { "mv",       "mv <src> <dst>      rename/move a file or directory", cmd_mv },
    { "ps",       "ps                  list real processes from /proc/ps", cmd_ps },
    { "pwd",      "pwd                 print working directory", cmd_pwd },
    { "rm",       "rm <file>           remove a file", cmd_rm },
    { "rmdir",    "rmdir <dir>         remove an empty directory", cmd_rmdir },
    { "sysinfo",  "sysinfo             print sysinfo(2) numbers", cmd_sysinfo },
    { "touch",    "touch <file>        create an empty file", cmd_touch },
    { "uname",    "uname               print system name/version", cmd_uname },
    { "wc",       "wc <file>           count lines/words/bytes", cmd_wc },
    { "yield",    "yield               call sched_yield()", cmd_yield },
};

#define UCMD_COUNT ((int)(sizeof(ucmds) / sizeof(ucmds[0])))

static void cmd_help(const char *args) {
    (void)args;
    printf("AuroraOS userspace shell - %d commands:\n", UCMD_COUNT);
    for (int i = 0; i < UCMD_COUNT; i++) {
        write(1, "  ", 2);
        write(1, ucmds[i].name, strlen(ucmds[i].name));
        int pad = 12 - (int)strlen(ucmds[i].name);
        while (pad-- > 0) write(1, " ", 1);
        printf("%s\n", ucmds[i].desc);
    }
}

/* ================================================================
 * Main loop
 * ================================================================ */
int main(void) {
    char line[LINE_MAX];

    printf("\n  AuroraOS Userspace Shell v3.0 (%d commands)\n", UCMD_COUNT);
    printf("  Type 'help' for commands.\n\n");

    for (;;) {
        printf("user$ ");
        ssize_t n = read(0, line, sizeof(line) - 1);
        /*
         * FIXED (v4.15.0): P3-12 — stdin EOF (read() == 0) is terminal: the
         * old code sched_yield()+continue spun at 100% CPU (and re-printed
         * the prompt) forever once the input pipe closed.  Exit cleanly on
         * EOF; back off on transient errors instead of yield-spinning.
         */
        if (n == 0) break;
        if (n < 0) { usleep(10000); continue; }
        line[n] = '\0';
        trim_newline(line);

        const char *p = skip_spaces(line);
        if (!*p) continue;
        char name[32];
        const char *rest = next_word(p, name, sizeof(name));

        int found = 0;
        for (int i = 0; i < UCMD_COUNT; i++) {
            if (strcmp(ucmds[i].name, name) == 0) {
                ucmds[i].fn(rest);
                found = 1;
                break;
            }
        }
        if (!found) printf("Unknown: %s (try 'help')\n", name);
    }
    return 0;
}
