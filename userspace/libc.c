/*
 * userspace/libc.c - AuroraOS user-space C library.
 *
 * Self-contained: syscall wrappers, string/number helpers, a bounded
 * formatter, a brk()-backed malloc and a tiny stdio.  No third-party code is
 * used; every routine is written from the syscall ABI and the C/POSIX
 * specifications.
 *
 * FIXED (v4.6.0): RPT-S14.1 - the whole formatting/malloc/CRT layer was
 * rewritten around the audit findings (bounded output, naked _start, real
 * brk-backed heap); see the per-function FIXED markers below.
 */
#include "libc.h"
/* FIXED (v4.9.3): ENV-TABLE — the setenv() argument checks need the real
 * errno values; use the kernel's single source of truth rather than a local
 * copy of the numbers (libc.h already includes a kernel header the same way). */
#include "../kernel/include/errno.h"

int errno = 0;

/* ================================================================
 * CRT entry
 *
 * FIXED (v4.6.0): RPT-S14.1 - _start used to be compiled as an ordinary C
 * function taking (argc, argv) in rdi/rsi.  The kernel enters user mode with
 * rdi = entry point and rsi = user stack (see arch/x86_64/syscall.S), so
 * main() always received rdi=entry, rsi=stack: argc was a kernel address and
 * argv pointed at the initial stack instead of the argv array (every program
 * using argv misbehaved).  The initial stack is the only ABI-defined place
 * for argc/argv:
 *
 *     [rsp]       argc
 *     [rsp + 8]   argv[0] ... argv[argc-1], NULL
 *     ...         envp[], auxv[]
 *
 * Read them there in a naked entry, then call main() with the normal SysV
 * argument registers and exit() with its return value.
 * ================================================================ */
int main(int argc, char **argv);
void exit(int code);

__attribute__((naked, noreturn, used)) void _start(void) {
    __asm__ volatile(
        "xor %%rbp, %%rbp\n\t"      /* terminate the frame-pointer chain */
        "mov (%%rsp), %%rdi\n\t"    /* argc = [initial rsp] */
        "lea 8(%%rsp), %%rsi\n\t"   /* argv = &argv[0] */
        "and $-16, %%rsp\n\t"       /* SysV: 16-byte align before the call */
        "call main\n\t"
        "mov %%eax, %%edi\n\t"      /* exit(main(...)) */
        "call exit\n\t"
        "hlt\n\t"
        ::: "memory");
}

/* ================================================================
 * Syscall wrappers
 * ================================================================ */
static inline long sys_call(long num, long a1, long a2, long a3) {
    long ret;
    /* Explicit register constraints: the previous "r" operands plus a
     * mov-into-%%rax/%%rdi/... sequence could alias an input with a
     * destination and corrupt an argument. */
    __asm__ volatile ("syscall"
                      : "=a"(ret)
                      : "a"(num), "D"(a1), "S"(a2), "d"(a3)
                      : "rcx", "r11", "memory");
    /* FIXED (v4.5.0): P1-ERRNO - kernel returns -errno; POSIX wrappers
     * return -1 and store errno. */
    if (ret < 0 && ret >= -4095) {
        errno = (int)-ret;
        return -1;
    }
    return ret;
}

/* FIXED (v4.5.1): P1-SYSCALL6 - 6-argument path (r10/r8/r9 carry 4-6). */
static inline long sys_call6(long num, long a1, long a2, long a3,
                             long a4, long a5, long a6) {
    register long r10 __asm__("r10") = a4;
    register long r8  __asm__("r8")  = a5;
    register long r9  __asm__("r9")  = a6;
    long ret;
    __asm__ volatile ("syscall"
                      : "=a"(ret)
                      : "a"(num), "D"(a1), "S"(a2), "d"(a3),
                        "r"(r10), "r"(r8), "r"(r9)
                      : "rcx", "r11", "memory");
    if (ret < 0 && ret >= -4095) {
        errno = (int)-ret;
        return -1;
    }
    return ret;
}

/* ================================================================
 * L3: windowing syscalls
 *
 * Thin wrappers over the ABI in kernel/include/gui.h.  gui_create and
 * gui_text/gui_fill take five or six arguments and use the 6-register path.
 * ================================================================ */
int gui_create(int x, int y, int w, int h, const char *title) {
    return (int)sys_call6(SYS_gui_create, x, y, w, h, (long)(size_t)title, 0);
}

int gui_destroy(int wid) {
    return (int)sys_call(SYS_gui_destroy, wid, 0, 0);
}

long gui_map(int wid) {
    return sys_call(SYS_gui_map, wid, 0, 0);
}

int gui_present(int wid) {
    return (int)sys_call(SYS_gui_present, wid, 0, 0);
}

int gui_poll(int wid, struct gui_event *ev) {
    return (int)sys_call(SYS_gui_poll, wid, (long)(size_t)ev, 0);
}

int gui_text(int wid, int x, int y, const char *s, unsigned int fg,
             unsigned int bg) {
    return (int)sys_call6(SYS_gui_text, wid, x, y, (long)(size_t)s,
                          (long)fg, (long)bg);
}

int gui_fill(int wid, int x, int y, int w, int h, unsigned int color) {
    return (int)sys_call6(SYS_gui_fill, wid, x, y, w, h, (long)color);
}

int gui_move(int wid, int x, int y) {
    return (int)sys_call(SYS_gui_move, wid, x, y);
}

/* Sleep for @usec microseconds (SYS_nanosleep).  The GUI event loop uses it
 * instead of spinning, so the kernel's idle loop (which polls the input
 * devices into the compositor) gets to run between key presses. */
int usleep(unsigned long usec) {
    long ts[2];
    ts[0] = (long)(usec / 1000000UL);
    ts[1] = (long)((usec % 1000000UL) * 1000UL);
    return (int)sys_call(SYS_nanosleep, (long)(size_t)ts, 0, 0);
}


ssize_t write(int fd, const void *buf, unsigned long count) {
    return (ssize_t)sys_call(SYS_write, fd, (long)buf, (long)count);
}

ssize_t read(int fd, void *buf, unsigned long count) {
    return (ssize_t)sys_call(SYS_read, fd, (long)buf, (long)count);
}

int execve(const char *path, char *const argv[], char *const envp[]) {
    return (int)sys_call(SYS_execve, (long)path, (long)argv, (long)envp);
}

int getpid(void) {
    return (int)sys_call(SYS_getpid, 0, 0, 0);
}

void exit(int code) {
    sys_call(SYS_exit, code, 0, 0);
    /* The kernel must not return from exit(2).  If it ever does (bad fd /
     * seccomp denial), spin with PAUSE instead of burning the core with a
     * tight branch loop. */
    for (;;) __asm__ volatile ("pause");
}

int fork(void) {
    return (int)sys_call(SYS_fork, 0, 0, 0);
}

int waitpid(int pid, int *status, int options) {
    return (int)sys_call(SYS_wait4, pid, (long)status, options);
}

/* ================================================================
 * File / directory wrappers
 * ================================================================ */
int open(const char *path, int flags) {
    return (int)sys_call(SYS_open, (long)path, (long)flags, 0);
}

int close(int fd) {
    return (int)sys_call(SYS_close, (long)fd, 0, 0);
}

ssize_t getdents(unsigned int fd, void *dirp, unsigned int count) {
    /* SYS_GETDENTS64 (217): the kernel converts raw filesystem records to
     * linux_dirent64, which is what the directory walkers parse. */
    return sys_call(SYS_getdents64, (long)fd, (long)dirp, (long)count);
}

int getcwd(char *buf, unsigned long size) {
    return (int)sys_call(SYS_getcwd, (long)buf, (long)size, 0);
}

int chdir(const char *path) {
    return (int)sys_call(SYS_chdir, (long)path, 0, 0);
}

int mkdir(const char *path, int mode) {
    return (int)sys_call(SYS_mkdir, (long)path, (long)mode, 0);
}

int rmdir(const char *path) {
    return (int)sys_call(SYS_rmdir, (long)path, 0, 0);
}

int unlink(const char *path) {
    return (int)sys_call(SYS_unlink, (long)path, 0, 0);
}

/* 1.0 backlog S10: rename(2) wrapper — the kernel already implements
 * SYS_RENAME (sys_rename -> vfs_rename); userspace had no wrapper, so the
 * userspace shell's `mv` could not exist. */
int rename(const char *oldpath, const char *newpath) {
    return (int)sys_call(SYS_rename, (long)oldpath, (long)newpath, 0);
}

int kill(int pid, int sig) {
    return (int)sys_call(SYS_kill, (long)pid, (long)sig, 0);
}

int getppid(void) {
    return (int)sys_call(SYS_getppid, 0, 0, 0);
}

int getpgid(int pid) {
    return (int)sys_call(SYS_getpgid, (long)pid, 0, 0);
}

int sched_yield(void) {
    return (int)sys_call(SYS_sched_yield, 0, 0, 0);
}

long lseek(int fd, long offset, int whence) {
    return sys_call(SYS_lseek, fd, offset, whence);
}

void *mmap(void *addr, unsigned long len, int prot, int flags, int fd,
           long offset) {
    long ret = sys_call6(SYS_mmap, (long)addr, (long)len, prot, flags, fd,
                         offset);
    return (void *)ret;
}

int munmap(void *addr, unsigned long len) {
    return (int)sys_call(SYS_munmap, (long)addr, (long)len, 0);
}

int msync(void *addr, unsigned long len, int flags) {
    return (int)sys_call(SYS_msync, (long)addr, (long)len, flags);
}

int pipe(int fds[2]) {
    return (int)sys_call(SYS_pipe, (long)fds, 0, 0);
}

int dup(int fd) {
    return (int)sys_call(SYS_dup, fd, 0, 0);
}

int getuid(void) {
    return (int)sys_call(SYS_getuid, 0, 0, 0);
}

int geteuid(void) {
    return (int)sys_call(SYS_geteuid, 0, 0, 0);
}

int access(const char *path, int mode) {
    return (int)sys_call(SYS_access, (long)path, mode, 0);
}

int fstat(int fd, void *st) {
    return (int)sys_call(SYS_fstat, fd, (long)st, 0);
}

/* ================================================================
 * FIXED (v4.11.0): AUDIT-P0-3/P0-4 — *at() family wrappers.
 *
 * The kernel dispatch has carried SYS_symlinkat/SYS_readlinkat/
 * SYS_newfstatat for releases, but libc never wrapped them.  The audit
 * found symlinkat reading the user target pointer in kernel mode (panic)
 * and newfstatat dereferencing path[0] raw; syscall_test now drives both
 * from ring 3 so the repair is covered permanently.
 * ================================================================ */
int symlinkat(const char *target, int dirfd, const char *linkpath) {
    return (int)sys_call(SYS_symlinkat, (long)target, dirfd, (long)linkpath);
}

long readlinkat(int dirfd, const char *path, char *buf, unsigned long size) {
    return sys_call6(SYS_readlinkat, dirfd, (long)path, (long)buf,
                     (long)size, 0, 0);
}

long readlink(const char *path, char *buf, unsigned long size) {
    return sys_call(SYS_readlink, (long)path, (long)buf, (long)size);
}

int fstatat(int dirfd, const char *path, void *st, int flags) {
    return (int)sys_call6(SYS_newfstatat, dirfd, (long)path, (long)st,
                          flags, 0, 0);
}

long times(void *tms) {
    return sys_call(SYS_times, (long)tms, 0, 0);
}

int uname(struct utsname *buf) {
    return (int)sys_call(SYS_uname, (long)buf, 0, 0);
}

long sysinfo(struct sysinfo_u *buf) {
    return sys_call(SYS_sysinfo, (long)buf, 0, 0);
}

int gettimeofday(struct timeval_u *tv, void *tz) {
    return (int)sys_call(SYS_gettimeofday, (long)tv, (long)tz, 0);
}

/* ================================================================
 * String utilities
 * ================================================================ */
unsigned long strlen(const char *s) {
    unsigned long n = 0;
    while (s[n]) ++n;
    return n;
}

int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *(unsigned char *)a - *(unsigned char *)b;
}

int strncmp(const char *a, const char *b, unsigned long n) {
    if (!n) return 0;
    while (--n && *a && *a == *b) { a++; b++; }
    return *(unsigned char *)a - *(unsigned char *)b;
}

void *memset(void *s, int c, unsigned long n) {
    unsigned char *p = (unsigned char *)s;
    while (n--) *p++ = (unsigned char)c;
    return s;
}

void *memcpy(void *dst, const void *src, unsigned long n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    while (n--) *d++ = *s++;
    return dst;
}

char *strcpy(char *dst, const char *src) {
    char *d = dst;
    while ((*d++ = *src++)) { }
    return dst;
}

char *strncpy(char *dst, const char *src, unsigned long n) {
    unsigned long i;
    for (i = 0; i < n && src[i]; i++) dst[i] = src[i];
    for (; i < n; i++) dst[i] = '\0';
    return dst;
}

int atoi(const char *s) {
    int v = 0, sign = 1;
    while (*s == ' ') s++;
    /* FIXED (v4.1.8): Handle '+' sign (M-5) */
    if (*s == '-') { sign = -1; s++; }
    else if (*s == '+') { s++; }
    while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); s++; }
    return v * sign;
}

/* ================================================================
 * Formatted output
 * ================================================================ */
int puts(const char *s) {
    unsigned long n = strlen(s);
    write(1, s, n);
    write(1, "\n", 1);
    return 0;
}

/*
 * FIXED (v4.6.0): RPT-S14.1 - the formatter now records the FULL required
 * length while copying at most `cap` characters.  The old code indexed
 * buf[ctx.n] with the *unbounded* length (printf("%s", 600-char-string)
 * wrote past a 512-byte stack buffer and printed uninitialised stack bytes;
 * snprintf(buf,16,...) wrote hundreds of bytes past the caller's buffer).
 *
 * snprintf() now returns the required length (C99), and printf() streams its
 * output through a small fixed buffer instead of ever truncating or walking
 * past a stack buffer.  No copy of an existing libc formatter is used.
 */
typedef int (*fmt_emit_fn)(void *ctx, char c);

struct fmt_buf {
    char         *buf;
    unsigned long cap;   /* maximum characters that may be stored */
    unsigned long n;     /* required length (saturating not needed: 64-bit) */
};

static int fmt_putc_bounded(void *ctx, char c) {
    struct fmt_buf *b = (struct fmt_buf *)ctx;
    if (b->buf && b->n < b->cap) b->buf[b->n] = c;
    b->n++;
    return 1;
}

static int fmt_emit_repeat(fmt_emit_fn emit, void *ctx, char c, int count) {
    int n = 0;
    while (count-- > 0) { emit(ctx, c); ++n; }
    return n;
}

/*
 * Emit one numeric conversion.
 * v        : magnitude (already made non-negative by the caller)
 * negative : print a leading '-'
 * base     : 2..16
 * upper    : uppercase hex letters
 * prefix   : non-zero to print "0x" before the digits
 * pad_zero : '0' flag - zeros go after sign/prefix, before digits
 * width    : minimum field width (0 = none)
 * left     : '-' flag - pad on the right instead (overrides '0')
 */
static int fmt_number(fmt_emit_fn emit, void *ctx,
                      unsigned long long v, int negative,
                      int base, int upper, int prefix,
                      int pad_zero, int width, int left, int precision) {
    char digits[24];
    int nd = 0;
    do {
        unsigned d = (unsigned)(v % (unsigned)base);
        digits[nd++] = (char)(d < 10 ? '0' + d
                              : (upper ? 'A' : 'a') + d - 10);
        v /= (unsigned)base;
    } while (v > 0 && nd < (int)sizeof(digits) - 1);
    /* digits[] is reversed: least-significant first */
    /*
     * FIXED (v4.15.0): P3-13 — the precision was parsed but ignored for
     * integer conversions: "%.5d" printed "42" instead of "00042", and
     * "%.0d" with value 0 printed "0" instead of nothing.  C rules:
     * precision is the minimum number of digits; a precision makes the '0'
     * flag ineffective; zero with precision 0 yields no digits.
     */
    int zeros = 0;
    if (precision == 0 && v == 0 && nd == 1 && digits[0] == '0') {
        nd = 0;
    } else if (precision > nd) {
        zeros = precision - nd;
    }
    if (precision >= 0) pad_zero = 0;
    int total = (negative ? 1 : 0) + (prefix ? 2 : 0) + nd + zeros;
    int n = 0;
    /* FIXED (v4.9.3): FMT-PREC — '-' (left align) was parsed but ignored; it
     * now pads the right-hand side and takes precedence over '0' padding, as
     * C requires. */
    if (!left && !pad_zero) n += fmt_emit_repeat(emit, ctx, ' ', width - total);
    if (negative) { emit(ctx, '-'); ++n; }
    if (prefix) { emit(ctx, '0'); emit(ctx, 'x'); n += 2; }
    if (!left && pad_zero) n += fmt_emit_repeat(emit, ctx, '0', width - total);
    if (zeros > 0) n += fmt_emit_repeat(emit, ctx, '0', zeros);
    for (int i = nd - 1; i >= 0; i--) { emit(ctx, digits[i]); ++n; }
    if (left) n += fmt_emit_repeat(emit, ctx, ' ', width - total);
    return n;
}

/* Core: format fmt+ap through the emit callback; returns required length. */
static unsigned long vformat(fmt_emit_fn emit, void *ctx, const char *fmt,
                             __builtin_va_list ap) {
    unsigned long total = 0;
    const char *p = fmt;
    while (*p) {
        if (*p != '%') { emit(ctx, *p++); ++total; continue; }
        p++;
        if (*p == '%') { emit(ctx, '%'); p++; ++total; continue; }

        int pad_zero = 0, left = 0, width = 0, precision = -1;
        int is_long = 0, is_llong = 0, alt_form = 0;
        /* FIXED (v4.7.2): '#' (alternate form) was not parsed at all, so
         * %x/%X always printed "0x" and that prefix ate two columns of the
         * %08x zero padding (audit D-7/S-D6).  C requires the prefix only
         * for %#x / %#X (and %p, which keeps it unconditionally). */
        /* FIXED (v4.9.3): FMT-PREC — '%-' and '.' were not parsed either, so
         * "%.5s" printed the literal "%.", "%-10s" printed "%-10s" and
         * "%-6d" was right-aligned.  Flags are now parsed in any order and
         * the precision is honoured by %s (max characters). */
        for (;;) {
            if (*p == '#')      { alt_form = 1; p++; }
            else if (*p == '-') { left     = 1; p++; }
            else if (*p == '0') { pad_zero = 1; p++; }
            else break;
        }
        /* FIXED (v4.13.0): P3 #47 (printf half) — saturate instead of
         * signed-int overflow on absurd width/precision digits (UB). */
        /* FIXED (v4.15.0): P3-13 — '*' takes the width/precision from the
         * argument list (a negative width means left alignment, a negative
         * precision is treated as absent, as C requires). */
        if (*p == '*') {
            width = __builtin_va_arg(ap, int);
            if (width < 0) { left = 1; width = -width; }
            if (width > 1000000) width = 1000000;
            p++;
        }
        while (*p >= '0' && *p <= '9') {
            if (width < 1000000) width = width * 10 + (*p - '0');
            p++;
        }
        if (*p == '.') {
            p++;
            precision = 0;
            if (*p == '*') {
                precision = __builtin_va_arg(ap, int);
                if (precision < 0) precision = -1;
                else if (precision > 1000000) precision = 1000000;
                p++;
            } else {
                while (*p >= '0' && *p <= '9') {
                    if (precision < 1000000)
                        precision = precision * 10 + (*p - '0');
                    p++;
                }
            }
        }
        if (*p == 'l') { is_long = 1; p++; if (*p == 'l') { is_llong = 1; p++; } }

        int prefix = 0;
        switch (*p) {
        case 's': {
            const char *s = __builtin_va_arg(ap, const char *);
            if (!s) s = "(null)";
            /* FIXED (v4.9.3): FMT-PREC — precision bounds the copied bytes,
             * width pads the field, '-' left-aligns. */
            int len = 0;
            while (s[len] && (precision < 0 || len < precision)) len++;
            int pad = (width > len) ? width - len : 0;
            if (!left) total += (unsigned long)fmt_emit_repeat(emit, ctx, ' ',
                                                               pad);
            for (int i = 0; i < len; i++) { emit(ctx, s[i]); ++total; }
            if (left) total += (unsigned long)fmt_emit_repeat(emit, ctx, ' ',
                                                              pad);
            break;
        }
        case 'c': {
            int pad = (width > 1) ? width - 1 : 0;
            if (!left) total += (unsigned long)fmt_emit_repeat(emit, ctx, ' ',
                                                               pad);
            emit(ctx, (char)__builtin_va_arg(ap, int));
            ++total;
            if (left) total += (unsigned long)fmt_emit_repeat(emit, ctx, ' ',
                                                              pad);
            break;
        }
        case 'd':
        case 'i': {
            if (is_llong || is_long) {
                long long sv = __builtin_va_arg(ap, long long);
                unsigned long long uv = (unsigned long long)sv;
                int neg = sv < 0;
                if (neg) uv = 0ULL - uv;
                total += (unsigned long)fmt_number(emit, ctx, uv, neg, 10, 0,
                                                  0, pad_zero, width, left,
                                                  precision);
            } else {
                int sv = __builtin_va_arg(ap, int);
                /*
                 * FIXED (v4.7.2): negate in 64-bit AFTER sign extension, not
                 * after zero-extending the 32-bit value.  The old
                 * `uv = (unsigned long long)(unsigned int)sv` turned -1 into
                 * 0x00000000FFFFFFFF, and `0ULL - uv` then produced
                 * 0xFFFFFFFF00000001, printed as -18446744069414584321
                 * (audit D-7).  The long long branch was already correct.
                 */
                unsigned long long uv = (sv < 0)
                    ? (unsigned long long)(-(long long)sv)
                    : (unsigned long long)(unsigned int)sv;
                int neg = sv < 0;
                total += (unsigned long)fmt_number(emit, ctx, uv, neg, 10, 0,
                                                  0, pad_zero, width, left,
                                                  precision);
            }
            break;
        }
        case 'u': {
            unsigned long long uv = (is_llong || is_long)
                ? __builtin_va_arg(ap, unsigned long long)
                : (unsigned long long)__builtin_va_arg(ap, unsigned int);
            total += (unsigned long)fmt_number(emit, ctx, uv, 0, 10, 0, 0,
                                               pad_zero, width, left, precision);
            break;
        }
        case 'x':
        case 'X': {
            unsigned long long uv = (is_llong || is_long)
                ? __builtin_va_arg(ap, unsigned long long)
                : (unsigned long long)__builtin_va_arg(ap, unsigned int);
            prefix = alt_form;
            total += (unsigned long)fmt_number(emit, ctx, uv, 0, 16,
                                               (*p == 'X'), prefix,
                                               pad_zero, width, left, precision);
            break;
        }
        case 'p': {
            unsigned long long uv = (unsigned long long)
                __builtin_va_arg(ap, void *);
            total += (unsigned long)fmt_number(emit, ctx, uv, 0, 16, 0, 1,
                                               pad_zero, width, left, -1);
            break;
        }
        default:
            /* Unknown specifier: emit it literally. */
            emit(ctx, '%');
            ++total;
            if (*p) { emit(ctx, *p); ++total; }
            break;
        }
        if (*p) p++;
    }
    return total;
}

/* Streamed output: fixed 128-byte staging buffer, never a 512-byte stack
 * buffer holding an unbounded conversion. */
struct fmt_stream {
    char buf[128];
    int  len;
};

static int fmt_putc_stream(void *ctx, char c) {
    struct fmt_stream *s = (struct fmt_stream *)ctx;
    s->buf[s->len++] = c;
    if (s->len == (int)sizeof(s->buf)) {
        write(1, s->buf, (unsigned long)s->len);
        s->len = 0;
    }
    return 1;
}

int printf(const char *fmt, ...) {
    struct fmt_stream s;
    s.len = 0;
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    unsigned long need = vformat(fmt_putc_stream, &s, fmt, ap);
    __builtin_va_end(ap);
    if (s.len > 0) write(1, s.buf, (unsigned long)s.len);
    return (need > 0x7FFFFFFFUL) ? 0x7FFFFFFF : (int)need;
}

/* -- snprintf: bounded write, returns the length that WOULD be needed -- */
int snprintf(char *buf, size_t size, const char *fmt, ...) {
    struct fmt_buf ctx;
    ctx.buf = buf;
    ctx.cap = (buf && size > 0) ? (unsigned long)size - 1 : 0;
    ctx.n   = 0;
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    unsigned long need = vformat(fmt_putc_bounded, &ctx, fmt, ap);
    __builtin_va_end(ap);
    if (buf && size > 0)
        buf[ctx.n < ctx.cap ? ctx.n : ctx.cap] = '\0';
    return (need > 0x7FFFFFFFUL) ? 0x7FFFFFFF : (int)need;
}

/* -- sprintf: legacy unbounded API with a hard SPRINTF_CAP-byte ceiling.
 *
 * FIXED (v4.9.3): FMT-CAP — the 500-byte cap is a property of this
 * implementation (there is no destination size to respect, so the formatter
 * can only guess).  It cannot be removed safely, so it is documented and made
 * observable instead of silent:
 *   - at most 500 bytes of output are stored, and buf is always NUL-terminated
 *     at buf[min(len, 500)], so the caller must provide >= 501 bytes;
 *   - the return value is the FULL length the conversion needs (the C99
 *     snprintf convention), so `sprintf(...) > 500` is a reliable
 *     truncation test;
 *   - %s now honours width/precision ("%.5s" no longer prints the literal
 *     "%.", see vformat()).
 * Prefer snprintf() whenever the destination has a known size. */
#define SPRINTF_CAP 500

int sprintf(char *buf, const char *fmt, ...) {
    if (!buf) return 0;
    struct fmt_buf ctx = { buf, SPRINTF_CAP, 0 };
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    unsigned long need = vformat(fmt_putc_bounded, &ctx, fmt, ap);
    __builtin_va_end(ap);
    buf[ctx.n < ctx.cap ? ctx.n : ctx.cap] = '\0';
    return (need > 0x7FFFFFFFUL) ? 0x7FFFFFFF : (int)need;
}

/* ================================================================
 * Heap: SYS_brk-backed bump/coalescing allocator
 *
 * FIXED (v4.6.0): RPT-S14.1 - the old sbrk() bumped a hard-coded window
 * 0x600000..0x700000 that nothing ever mapped, so the first malloc() took a
 * user-mode page fault.  The heap now grows through the real SYS_brk(12)
 * syscall: brk(0) queries the current break, brk(new) registers the VMA and
 * the kernel page-fault path demand-maps the pages.  A failed brk leaves the
 * old break in place and sbrk() returns (void*)-1.
 *
 * free() additionally validates the block header against the heap list, so a
 * double free or a foreign pointer can no longer make free() write through
 * attacker-controlled "next/prev" words (RPT-S14.1 Medium).
 * ================================================================ */
#define HEAP_CHUNK_SIZE 4096UL
#define HEAP_MAGIC      0x4155524F48454150ULL  /* "AUROHEAP" */

/* Kernel/user ABI: the initial program break is 0x70000000 (sched.c), and
 * sys_brk() rejects anything lower. */
#define USER_HEAP_MIN   0x70000000UL

typedef struct heap_block {
    unsigned long long   magic;   /* HEAP_MAGIC while the block is live */
    unsigned long        size;    /* total block size including this header */
    int                  free;    /* 1 if free */
    int                  pad;
    struct heap_block   *next;
    struct heap_block   *prev;
} heap_block_t;

static heap_block_t *heap_head = NULL;
static int           heap_initialized = 0;
static char         *heap_brk = NULL;   /* break as last confirmed by SYS_brk */

/* Grow/shrink the program break.  Returns the PREVIOUS break on success and
 * (void*)-1 on failure (POSIX sbrk semantics). */
static void *sbrk(long increment) {
    if (!heap_brk) {
        long cur = sys_call(SYS_brk, 0, 0, 0);
        if (cur < 0) return (void *)-1;
        unsigned long v = (unsigned long)cur;
        if (v < USER_HEAP_MIN) {
            long r = sys_call(SYS_brk, (long)USER_HEAP_MIN, 0, 0);
            if (r < 0) return (void *)-1;
            v = (unsigned long)r;
        }
        heap_brk = (char *)v;
    }
    if (increment == 0) return heap_brk;

    unsigned long old = (unsigned long)heap_brk;
    unsigned long neu;
    if (increment < 0) {
        unsigned long dec = (unsigned long)(-(increment + 1)) + 1UL;
        if (dec > old - USER_HEAP_MIN) return (void *)-1;
        neu = old - dec;
    } else {
        if ((unsigned long)increment > ~0UL - old) return (void *)-1;
        neu = old + (unsigned long)increment;
    }
    long r = sys_call(SYS_brk, (long)neu, 0, 0);
    if (r < 0 || (unsigned long)r != neu) return (void *)-1;
    heap_brk = (char *)neu;
    return (void *)old;
}

static int heap_block_linked(const heap_block_t *want) {
    for (const heap_block_t *b = heap_head; b; b = b->next)
        if (b == want) return 1;
    return 0;
}

static void heap_init(void) {
    if (heap_initialized) return;
    heap_initialized = 1;
    void *mem = sbrk((long)HEAP_CHUNK_SIZE);
    if (mem == (void *)-1) {
        heap_initialized = 0;   /* allow a later malloc() to retry */
        return;
    }
    heap_block_t *block = (heap_block_t *)mem;
    block->magic = HEAP_MAGIC;
    block->size  = HEAP_CHUNK_SIZE;
    block->free  = 1;
    block->pad   = 0;
    block->next  = NULL;
    block->prev  = NULL;
    heap_head = block;
}

/* FIXED (v4.13.0): AUDIT-P2-38 — the heap list was completely unsynchronised;
 * two pthreads calling malloc/free concurrently corrupted its headers. */
static volatile int g_heap_lock = 0;
static void heap_lock_acq(void) {
    while (__atomic_exchange_n(&g_heap_lock, 1, __ATOMIC_ACQUIRE)) {
        /* FIXED (v4.14.0): P3 — a pure spin on an exchange burns an SMT
         * sibling's issue slots while the lock owner runs; emit PAUSE. */
        __asm__ volatile ("pause");
    }
}
static void heap_lock_rel(void) {
    __atomic_store_n(&g_heap_lock, 0, __ATOMIC_RELEASE);
}

static void *malloc_unlocked(unsigned long size) {
    if (!heap_initialized) heap_init();
    if (!heap_head || size == 0) return NULL;
    if (size > ~0UL - sizeof(heap_block_t) - 16) return NULL;

    /* Align the payload to 8 bytes. */
    size = (size + 7) & ~7UL;
    unsigned long needed = size + sizeof(heap_block_t);

    heap_block_t *block = heap_head;
    while (block) {
        if (block->free && block->size >= needed) {
            /* Split when the remainder can hold a header plus 16 bytes. */
            if (block->size >= needed + sizeof(heap_block_t) + 16) {
                heap_block_t *new_block =
                    (heap_block_t *)((char *)block + needed);
                new_block->magic = HEAP_MAGIC;
                new_block->size  = block->size - needed;
                new_block->free  = 1;
                new_block->pad   = 0;
                new_block->next  = block->next;
                new_block->prev  = block;
                if (block->next) block->next->prev = new_block;
                block->next = new_block;
                block->size = needed;
            }
            block->free = 0;
            return (void *)((char *)block + sizeof(heap_block_t));
        }
        block = block->next;
    }

    /* No suitable block: expand the break. */
    unsigned long expand = needed > HEAP_CHUNK_SIZE ? needed : HEAP_CHUNK_SIZE;
    void *mem = sbrk((long)expand);
    if (mem == (void *)-1) return NULL;

    heap_block_t *new_block = (heap_block_t *)mem;
    new_block->magic = HEAP_MAGIC;
    new_block->size  = expand;
    new_block->free  = 0;
    new_block->pad   = 0;
    new_block->next  = NULL;

    if (!heap_head) {
        new_block->prev = NULL;
        heap_head = new_block;
    } else {
        heap_block_t *tail = heap_head;
        while (tail->next) tail = tail->next;
        tail->next = new_block;
        new_block->prev = tail;
    }
    return (void *)((char *)new_block + sizeof(heap_block_t));
}

static void free_unlocked(void *ptr) {
    if (!ptr || !heap_head) return;
    if ((unsigned long)ptr & 7UL) return;              /* misaligned */
    heap_block_t *block =
        (heap_block_t *)((char *)ptr - sizeof(heap_block_t));
    if (block->magic != HEAP_MAGIC) return;            /* not ours */
    if (!heap_block_linked(block)) return;             /* foreign pointer */
    if (block->free) return;                           /* double free */

    block->free = 1;

    /* Coalesce with next block. */
    if (block->next && block->next->free &&
        block->next->magic == HEAP_MAGIC) {
        block->size += block->next->size;
        block->next = block->next->next;
        if (block->next) block->next->prev = block;
    }
    /* Coalesce with previous block. */
    if (block->prev && block->prev->free &&
        block->prev->magic == HEAP_MAGIC) {
        block->prev->size += block->size;
        block->prev->next = block->next;
        if (block->next) block->next->prev = block->prev;
    }
}

void *malloc(unsigned long size) {
    heap_lock_acq();
    void *p = malloc_unlocked(size);
    heap_lock_rel();
    return p;
}

void free(void *ptr) {
    heap_lock_acq();
    free_unlocked(ptr);
    heap_lock_rel();
}

void *calloc(unsigned long nmemb, unsigned long size) {
    /* nmemb * size can overflow, leading to a small allocation and a memset
     * that writes past the buffer. */
    if (nmemb != 0 && size > ~0UL / nmemb) return NULL;
    unsigned long total = nmemb * size;
    void *ptr = malloc(total);
    if (ptr) memset(ptr, 0, total);
    return ptr;
}

void *realloc(void *ptr, unsigned long size) {
    if (!ptr) return malloc(size);
    if (size == 0) { free(ptr); return NULL; }
    heap_lock_acq();
    void *res = NULL;
    heap_block_t *block =
        (heap_block_t *)((char *)ptr - sizeof(heap_block_t));
    if (block->magic == HEAP_MAGIC && heap_block_linked(block) && !block->free) {
        unsigned long old_size = block->size - sizeof(heap_block_t);
        if (size <= old_size) {
            res = ptr;
        } else {
            void *new_ptr = malloc_unlocked(size);
            if (new_ptr) {
                memcpy(new_ptr, ptr, old_size);
                free_unlocked(ptr);
                res = new_ptr;
            }
        }
    }
    heap_lock_rel();
    return res;
}

/* ================================================================
 * Standard I/O: FILE, fopen/fclose/fread/fwrite
 *
 * FIXED (v4.9.3): STDIO-UNBUFFERED — this layer is deliberately UNBUFFERED,
 * and now says so.  fopen() used to malloc() a 4096-byte buffer per stream
 * that fread()/fwrite() never touched (4 KiB wasted per open file and a
 * buffer-size field that lied about the behaviour), while the actual code did
 * one read()/write() syscall per call and one syscall per byte through
 * fgetc()/fputc().
 *
 * A real buffered implementation was considered and rejected for this round:
 * it needs an fflush()/atexit flush so data is not lost when a program calls
 * exit() without fclose(), plus read-after-write and fork/exec flush rules.
 * Getting that wrong loses output silently, so the honest choice is the
 * unbuffered one below (every call performs its I/O immediately; there is
 * nothing to flush).
 *
 * Consequences (documented, not silent):
 *   - fgetc()/fputc() cost one syscall per byte: read()/write() whole
 *     blocks instead when the size is known;
 *   - there is no fflush(); fclose() only closes the descriptor;
 *   - fread() loops until the requested count is satisfied or EOF/error, so
 *     it does NOT return short reads early the way POSIX fread() may.
 * ================================================================ */
struct __aurora_FILE {
    int           fd;
    int           eof;
    int           error;
};

static FILE _stdin  = {0, 0, 0};
static FILE _stdout = {1, 0, 0};
static FILE _stderr = {2, 0, 0};

FILE *stdin  = &_stdin;
FILE *stdout = &_stdout;
FILE *stderr = &_stderr;

FILE *fopen(const char *path, const char *mode) {
    /* Real POSIX mode mapping (the old code collapsed every mode to
     * O_RDONLY, so fopen("x","w") never created or truncated anything). */
    /* FIXED (v4.13.0): P3 #47 — only mode[1] was inspected, so "rb+" /
     * "wb+" downgraded to read/write-only.  Scan the whole mode string
     * for '+' (and reject an empty/null mode). */
    if (!path || !mode || !mode[0]) return NULL;
    int plus = 0;
    for (const char *q = mode; *q; q++) if (*q == '+') plus = 1;
    int flags;
    switch (mode[0]) {
    case 'r': flags = plus ? O_RDWR : O_RDONLY; break;
    case 'w': flags = O_CREAT | O_TRUNC | (plus ? O_RDWR : O_WRONLY); break;
    case 'a': flags = O_CREAT | O_APPEND | (plus ? O_RDWR : O_WRONLY); break;
    default: return NULL;
    }

    int fd = open(path, flags);
    if (fd < 0) return NULL;

    FILE *fp = (FILE *)malloc(sizeof(FILE));
    if (!fp) { close(fd); return NULL; }
    fp->fd = fd;
    fp->eof = 0;
    fp->error = 0;
    return fp;
}

int fclose(FILE *fp) {
    if (!fp) return EOF;
    int ret = close(fp->fd);
    free(fp);
    return ret;
}

unsigned long fread(void *ptr, unsigned long size, unsigned long nmemb, FILE *fp) {
    if (!fp || !ptr || size == 0 || nmemb == 0) return 0;
    if (nmemb > ~0UL / size) return 0;
    unsigned long total = size * nmemb;
    unsigned long read_total = 0;
    char *dst = (char *)ptr;

    while (read_total < total) {
        ssize_t n = read(fp->fd, dst + read_total,
                         total - read_total);
        if (n <= 0) { fp->eof = (n == 0); fp->error = (n < 0); break; }
        read_total += (unsigned long)n;
    }
    return read_total / size;
}

unsigned long fwrite(const void *ptr, unsigned long size, unsigned long nmemb, FILE *fp) {
    if (!fp || !ptr || size == 0 || nmemb == 0) return 0;
    if (nmemb > ~0UL / size) return 0;
    unsigned long total = size * nmemb;
    unsigned long written = 0;
    const char *src = (const char *)ptr;

    while (written < total) {
        ssize_t n = write(fp->fd, src + written, total - written);
        if (n <= 0) { fp->error = 1; break; }
        written += (unsigned long)n;
    }
    return written / size;
}

/* One byte per call and one syscall per byte: this layer has no buffering
 * (see the STDIO-UNBUFFERED note above), so prefer read()/write() for bulk
 * I/O. */
int fgetc(FILE *fp) {
    unsigned char c;
    if (fread(&c, 1, 1, fp) != 1) return EOF;
    return (int)c;
}

int fputc(int c, FILE *fp) {
    unsigned char ch = (unsigned char)c;
    if (fwrite(&ch, 1, 1, fp) != 1) return EOF;
    return c;
}

/* ================================================================
 * getenv/setenv
 *
 * FIXED (v4.6.0): RPT-S14.1 - the old getenv() passed only the name to
 * SYS_getenv, but the kernel API is getenv(name, value, size) and returned
 * EINVAL for the missing buffer.  The wrapper supplies a buffer and
 * pre-zeroes it (the kernel copies the bytes and, since v4.7.2, writes the
 * terminator itself).
 *
 * FIXED (v4.9.3): ENV-TABLE — two further POSIX gaps are fixed here:
 *   - getenv() wrote every result into ONE static buffer, so a second call
 *     invalidated the pointer returned by the first.  Results are now cached
 *     in a small static table (one entry per variable name), so a pointer
 *     stays valid across further getenv() calls;
 *   - setenv() ignored `overwrite` (the kernel's SYS_setenv always updates).
 *     overwrite == 0 now leaves an existing variable untouched.
 *
 * Limits are enforced instead of silently truncating: the kernel environment
 * stores names up to 63 bytes and values up to 255 bytes
 * (kernel/syscall.c sys_setenv), so longer arguments are rejected with
 * EINVAL.  The cache holds LIBC_ENV_MAX distinct variables; when it is full
 * the oldest slot is recycled, which is the only remaining deviation from
 * POSIX (a pointer returned more than LIBC_ENV_MAX distinct variables ago
 * becomes stale).
 * ================================================================ */
#define LIBC_ENV_MAX   16
#define LIBC_ENV_NAME  64      /* kernel: char kname[64]  */
#define LIBC_ENV_VAL   256     /* kernel: char kvalue[256] */

struct libc_env_entry {
    int  used;
    char name[LIBC_ENV_NAME];
    char value[LIBC_ENV_VAL];
};

static struct libc_env_entry env_cache[LIBC_ENV_MAX];
static int env_next_victim = 0;

/* FIXED (v4.14.0): P3 — env_cache is process-wide and was read/modified by
 * getenv()/setenv() without synchronisation; two pthreads could observe a
 * half-filled entry or race on env_next_victim.  Use the same spinlock
 * convention as the heap lock (acquire via exchange, release store, PAUSE
 * while spinning).  env_find()/env_slot()/env_store() callers hold it. */
static volatile int g_env_lock = 0;
static void env_lock_acq(void) {
    while (__atomic_exchange_n(&g_env_lock, 1, __ATOMIC_ACQUIRE)) {
        __asm__ volatile ("pause");
    }
}
static void env_lock_rel(void) {
    __atomic_store_n(&g_env_lock, 0, __ATOMIC_RELEASE);
}

static struct libc_env_entry *env_find(const char *name) {
    for (int i = 0; i < LIBC_ENV_MAX; i++) {
        if (env_cache[i].used && strcmp(env_cache[i].name, name) == 0)
            return &env_cache[i];
    }
    return NULL;
}

/* A free slot, or the round-robin victim once the table is full. */
static struct libc_env_entry *env_slot(void) {
    for (int i = 0; i < LIBC_ENV_MAX; i++) {
        if (!env_cache[i].used) return &env_cache[i];
    }
    struct libc_env_entry *e = &env_cache[env_next_victim % LIBC_ENV_MAX];
    env_next_victim = (env_next_victim + 1) % LIBC_ENV_MAX;
    return e;
}

/* Bounded copy that always NUL-terminates (dst_size includes the NUL). */
static void env_store(char *dst, unsigned long dst_size, const char *src) {
    unsigned long i = 0;
    while (i + 1 < dst_size && src[i]) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

char *getenv(const char *name) {
    if (!name || !name[0]) return NULL;
    /* The kernel truncates a >63-byte name to 63 bytes, so no stored variable
     * can match it: the answer is NULL without a syscall. */
    if (strlen(name) >= LIBC_ENV_NAME) return NULL;

    env_lock_acq();
    struct libc_env_entry *e = env_find(name);
    if (e) {
        char *hit = e->value;
        env_lock_rel();
        return hit;
    }
    env_lock_rel();

    char value[LIBC_ENV_VAL];
    for (unsigned long i = 0; i < sizeof(value); i++) value[i] = '\0';
    long ret = sys_call(SYS_getenv, (long)name, (long)value,
                        (long)sizeof(value));
    if (ret < 0) return NULL;   /* ENOENT: the variable does not exist */
    value[sizeof(value) - 1] = '\0';

    env_lock_acq();
    /* Another thread may have filled the entry while the syscall ran. */
    e = env_find(name);
    if (!e) {
        e = env_slot();
        env_store(e->name, sizeof(e->name), name);
        env_store(e->value, sizeof(e->value), value);
        e->used = 1;            /* publish the slot last, under the lock */
    }
    char *out = e->value;
    env_lock_rel();
    return out;
}

int setenv(const char *name, const char *value, int overwrite) {
    if (!name || !name[0] || !value) { errno = EINVAL; return -1; }
    for (const char *p = name; *p; p++) {
        if (*p == '=') { errno = EINVAL; return -1; }
    }
    if (strlen(name) >= LIBC_ENV_NAME || strlen(value) >= LIBC_ENV_VAL) {
        errno = EINVAL;   /* kernel limits above: no silent truncation */
        return -1;
    }

    /* FIXED (v4.9.3): ENV-TABLE — SYS_setenv has no overwrite flag, so
     * overwrite == 0 is implemented by asking whether the variable exists. */
    if (!overwrite) {
        char probe[LIBC_ENV_VAL];
        for (unsigned long i = 0; i < sizeof(probe); i++) probe[i] = '\0';
        if (sys_call(SYS_getenv, (long)name, (long)probe,
                     (long)sizeof(probe)) >= 0) {
            /* Already set: POSIX says the value must not change.  Keep the
             * cache coherent with the kernel's (unchanged) value. */
            env_lock_acq();
            struct libc_env_entry *ce = env_find(name);
            if (ce) env_store(ce->value, sizeof(ce->value), probe);
            env_lock_rel();
            return 0;
        }
    }

    if (sys_call(SYS_setenv, (long)name, (long)value, 0) < 0) return -1;

    env_lock_acq();
    struct libc_env_entry *e = env_find(name);
    if (!e) e = env_slot();
    env_store(e->name, sizeof(e->name), name);
    env_store(e->value, sizeof(e->value), value);
    e->used = 1;
    env_lock_rel();
    return 0;
}

/* ================================================================
 * strtok / strtok_r: tokenize string by delimiters
 *
 * FIXED (v4.12.0): §6.A A9 — the tokenizer kept its cursor in a function
 * static, so two threads (or two nested scans, e.g. a tokenizer used inside a
 * loop that itself tokenizes) silently corrupted each other's position.  The
 * reentrant form is now the real implementation and strtok() is the thin
 * wrapper over process-global state it has always been; callers that may run
 * concurrently or nested use strtok_r().  (The standard C library has the same
 * shape, and POSIX mandates strtok_r for exactly this reason.)
 * ================================================================ */
char *strtok_r(char *str, const char *delim, char **saveptr) {
    if (!delim || !saveptr) return NULL;
    if (str) *saveptr = str;
    char *cur = *saveptr;
    if (!cur) return NULL;

    /* Skip leading delimiters */
    while (*cur) {
        int is_delim = 0;
        for (const char *d = delim; *d; d++) {
            if (*cur == *d) { is_delim = 1; break; }
        }
        if (!is_delim) break;
        cur++;
    }
    if (*cur == '\0') {
        *saveptr = NULL;
        return NULL;
    }

    char *token = cur;
    while (*cur) {
        int is_delim = 0;
        for (const char *d = delim; *d; d++) {
            if (*cur == *d) { is_delim = 1; break; }
        }
        if (is_delim) {
            *cur = '\0';
            *saveptr = cur + 1;
            return token;
        }
        cur++;
    }
    /* End of string: last token, no further calls */
    *saveptr = NULL;
    return token;
}

char *strtok(char *str, const char *delim) {
    static char *saved = NULL;
    return strtok_r(str, delim, &saved);
}
