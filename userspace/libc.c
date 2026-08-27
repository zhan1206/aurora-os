/* Userspace libc with syscall wrappers, malloc/free, and formatting */

/* FIXED (v4.5.1): P0-USHELL — NULL needs <stddef.h>; the freestanding
 * userspace build had never actually compiled (v4.5.0 tree). */
#include <stddef.h>

/* FIXED (v4.5.0): P1-ERRNO — userspace-visible errno.  The kernel now
 * returns -errno from the syscall path (syscall_trap converts the
 * handler convention of -1 + t_errno).  sys_call() below converts that
 * back to the POSIX wrapper convention: return -1 and set errno. */
int errno = 0;

/* FIXED (v4.5.1): P0-CRT-START — the freestanding binaries had no
 * _start, so the linker made main() itself the ELF entry point.  After
 * main() returned, `ret` popped argc (0) off the initial stack and the
 * CPU jumped to RIP=0, faulting on the supervisor identity map (PF
 * code 0x15 at CR2=0).  Provide the standard CRT entry: call main with
 * the SysV args on the initial stack, then exit() with its return
 * code. */
int main(int argc, char **argv);
void exit(int code);

void _start(int argc, char **argv) {
    int code = main(argc, argv);
    exit(code);
}

/* ================================================================
 * Syscall wrappers
 * ================================================================ */
static inline long sys_call(long num, long a1, long a2, long a3) {
    long ret;
    asm volatile (
        "mov %1, %%rax\n\t"
        "mov %2, %%rdi\n\t"
        "mov %3, %%rsi\n\t"
        "mov %4, %%rdx\n\t"
        "syscall\n\t"
        "mov %%rax, %0\n\t"
        : "=r" (ret)
        : "r" (num), "r" (a1), "r" (a2), "r" (a3)
        : "rax", "rdi", "rsi", "rdx", "rcx", "r11", "memory"
    );
    /* FIXED (v4.5.0): P1-ERRNO — POSIX wrapper semantics. */
    if (ret < 0 && ret >= -4095) {
        errno = (int)-ret;
        return -1;
    }
    return ret;
}

/* FIXED (v4.5.1): P1-SYSCALL6 — 6-argument syscall path (r10, r8, r9
 * carry arguments 4-6 per the x86-64 SysV syscall convention).  Needed
 * by mmap().  Uses explicit register variables (the glibc pattern): a
 * plain "r" for every operand is unsatisfiable because rax/rdi/rsi/
 * rdx/r10/r8/r9/rcx/r11 are all clobbered. */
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

int write(int fd, const void *buf, unsigned long count) {
    return (int)sys_call(1, fd, (long)buf, (long)count);
}

int read(int fd, void *buf, unsigned long count) {
    return (int)sys_call(0, fd, (long)buf, (long)count);
}

int execve(const char *path, char *const argv[], char *const envp[]) {
    return (int)sys_call(59, (long)path, (long)argv, (long)envp);
}

int getpid(void) {
    return (int)sys_call(39, 0, 0, 0);
}

void exit(int code) {
    sys_call(60, code, 0, 0);
    for (;;) ;  /* unreachable */
}

int fork(void) {
    return (int)sys_call(57, 0, 0, 0);
}

int waitpid(int pid, int *status, int options) {
    return (int)sys_call(61, pid, (long)status, options);
}

/* ================================================================
 * FIXED (v4.5.1): P0-USHELL — additional wrappers for the userspace
 * shell.  Syscall numbers match kernel/syscall.h.
 * ================================================================ */
int open(const char *path, int flags) {
    return (int)sys_call(2, (long)path, (long)flags, 0);
}

int close(int fd) {
    return (int)sys_call(3, (long)fd, 0, 0);
}

int getdents(unsigned int fd, void *dirp, unsigned int count) {
    /* FIXED (v4.5.1): P2-RAMFS-GETDENTS — use SYS_GETDENTS64 (217):
     * the kernel converts raw ext2_dir_entry records into
     * linux_dirent64 layout, which is what the shell's dirent64
     * parser expects.  The old SYS_GETDENTS (78) passed raw
     * filesystem records through unformatted. */
    return (int)sys_call(217, (long)fd, (long)dirp, (long)count);
}

int getcwd(char *buf, unsigned long size) {
    return (int)sys_call(79, (long)buf, (long)size, 0);
}

int chdir(const char *path) {
    return (int)sys_call(80, (long)path, 0, 0);
}

int mkdir(const char *path, int mode) {
    return (int)sys_call(83, (long)path, (long)mode, 0);
}

int rmdir(const char *path) {
    return (int)sys_call(84, (long)path, 0, 0);
}

int unlink(const char *path) {
    return (int)sys_call(87, (long)path, 0, 0);
}

int kill(int pid, int sig) {
    return (int)sys_call(62, (long)pid, (long)sig, 0);
}

int getppid(void) {
    return (int)sys_call(110, 0, 0, 0);
}

int getpgid(int pid) {
    return (int)sys_call(121, (long)pid, 0, 0);
}

int sched_yield(void) {
    return (int)sys_call(24, 0, 0, 0);
}

/* FIXED (v4.5.1): P3-22 — additional wrappers for the syscall test
 * program.  Numbers match kernel/syscall.h. */
int lseek(int fd, long offset, int whence) {
    return (int)sys_call(8, fd, offset, whence);
}

void *mmap(void *addr, unsigned long len, int prot, int flags, int fd,
           long offset) {
    return (void *)sys_call6(9, (long)addr, (long)len, prot, flags, fd, offset);
}

int munmap(void *addr, unsigned long len) {
    return (int)sys_call(11, (long)addr, (long)len, 0);
}

int msync(void *addr, unsigned long len, int flags) {
    return (int)sys_call(26, (long)addr, (long)len, flags);
}

int pipe(int fds[2]) {
    return (int)sys_call(22, (long)fds, 0, 0);
}

int dup(int fd) {
    return (int)sys_call(32, fd, 0, 0);
}

int getuid(void) {
    return (int)sys_call(102, 0, 0, 0);
}

int geteuid(void) {
    return (int)sys_call(107, 0, 0, 0);
}

int access(const char *path, int mode) {
    return (int)sys_call(21, (long)path, mode, 0);
}

int fstat(int fd, void *st) {
    return (int)sys_call(5, fd, (long)st, 0);
}

long times(void *tms) {
    return (int)sys_call(100, (long)tms, 0, 0);
}

/* struct utsname must match kernel/syscall.h (65-byte fields). */
struct utsname {
    char sysname[65];
    char nodename[65];
    char release[65];
    char version[65];
    char machine[65];
};

int uname(struct utsname *buf) {
    return (int)sys_call(63, (long)buf, 0, 0);
}

/* struct sysinfo must match kernel/syscall.c (8+8*3+8*8+2+2 = 76 bytes). */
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

long sysinfo(struct sysinfo_u *buf) {
    return sys_call(99, (long)buf, 0, 0);
}

/* struct timeval must match kernel/syscall.h (two u64). */
struct timeval_u {
    unsigned long long tv_sec;
    unsigned long long tv_usec;
};

int gettimeofday(struct timeval_u *tv, void *tz) {
    return (int)sys_call(96, (long)tv, (long)tz, 0);
}

/* ================================================================
 * String utilities
 * ================================================================ */
unsigned long strlen(const char *s) {
    unsigned long n = 0; while (s[n]) ++n; return n;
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

/* ================================================================
 * Number formatting
 * ================================================================ */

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

/* ================================================================
 * FIXED (v4.5.1): P2-PRINTF — shared formatting core.
 *
 * The three previous formatters (printf/snprintf/sprintf) were three
 * hand-rolled copies that only understood %s %d %i %u %c %x — so the
 * userspace shell's `date`/`sysinfo` printed "uptime=%llu s" literally
 * and %02d/%04lld were never zero-padded.  One core now supports:
 *   %[0][width][l|ll][diuxXcs%p]
 * with proper zero-padding, width, 64-bit values and signed min-value
 * safety (via unsigned modular negation).
 * ================================================================ */
typedef int (*fmt_emit_fn)(void *ctx, char c);

struct fmt_buf {
    char *buf;
    int   cap;
    int   n;
};

static int fmt_putc_counted(void *ctx, char c) {
    struct fmt_buf *b = (struct fmt_buf *)ctx;
    if (b->n < b->cap) b->buf[b->n] = c;
    b->n++;
    return 1;
}

static int fmt_emit_repeat(fmt_emit_fn emit, void *ctx, char c, int count) {
    while (count-- > 0) emit(ctx, c);
    return 1;
}

/*
 * Emit one numeric conversion.
 * v        : magnitude (already made non-negative by the caller)
 * negative : print a leading '-'
 * base     : 2..16
 * upper    : uppercase hex letters
 * prefix   : non-zero to print "0x" before the digits
 * pad_zero : '0' flag — zeros go after sign/prefix, before digits
 * width    : minimum field width (0 = none)
 */
static void fmt_number(fmt_emit_fn emit, void *ctx,
                       unsigned long long v, int negative,
                       int base, int upper, int prefix,
                       int pad_zero, int width) {
    char digits[24];
    int nd = 0;
    do {
        unsigned d = (unsigned)(v % (unsigned)base);
        digits[nd++] = (char)(d < 10 ? '0' + d
                              : (upper ? 'A' : 'a') + d - 10);
        v /= (unsigned)base;
    } while (v > 0 && nd < (int)sizeof(digits) - 1);
    /* digits[] is reversed: least-significant first */
    int total = (negative ? 1 : 0) + (prefix ? 2 : 0) + nd;
    if (!pad_zero) fmt_emit_repeat(emit, ctx, ' ', width - total);
    if (negative) emit(ctx, '-');
    if (prefix) { emit(ctx, '0'); emit(ctx, 'x'); }
    if (pad_zero) fmt_emit_repeat(emit, ctx, '0', width - total);
    for (int i = nd - 1; i >= 0; i--) emit(ctx, digits[i]);
}

/* Core: format fmt+ap through the emit callback. */
static int vformat(fmt_emit_fn emit, void *ctx, const char *fmt,
                   __builtin_va_list ap) {
    const char *p = fmt;
    while (*p) {
        if (*p != '%') { emit(ctx, *p++); continue; }
        p++;
        if (*p == '%') { emit(ctx, '%'); p++; continue; }

        int pad_zero = 0, width = 0, is_long = 0, is_llong = 0;
        if (*p == '0') { pad_zero = 1; p++; }
        while (*p >= '0' && *p <= '9') { width = width * 10 + (*p - '0'); p++; }
        if (*p == 'l') { is_long = 1; p++; if (*p == 'l') { is_llong = 1; p++; } }

        int prefix = 0;
        switch (*p) {
        case 's': {
            const char *s = __builtin_va_arg(ap, const char *);
            if (!s) s = "(null)";
            while (*s) emit(ctx, *s++);
            break;
        }
        case 'c':
            emit(ctx, (char)__builtin_va_arg(ap, int));
            break;
        case 'd':
        case 'i': {
            if (is_llong || is_long) {
                long long sv = __builtin_va_arg(ap, long long);
                unsigned long long uv = (unsigned long long)sv;
                int neg = sv < 0;
                if (neg) uv = 0ULL - uv;
                fmt_number(emit, ctx, uv, neg, 10, 0, 0, pad_zero, width);
            } else {
                int sv = __builtin_va_arg(ap, int);
                unsigned long long uv = (unsigned long long)(unsigned int)sv;
                int neg = sv < 0;
                if (neg) uv = 0ULL - uv;
                fmt_number(emit, ctx, uv, neg, 10, 0, 0, pad_zero, width);
            }
            break;
        }
        case 'u': {
            unsigned long long uv = (is_llong || is_long)
                ? __builtin_va_arg(ap, unsigned long long)
                : (unsigned long long)__builtin_va_arg(ap, unsigned int);
            fmt_number(emit, ctx, uv, 0, 10, 0, 0, pad_zero, width);
            break;
        }
        case 'x':
        case 'X': {
            unsigned long long uv = (is_llong || is_long)
                ? __builtin_va_arg(ap, unsigned long long)
                : (unsigned long long)__builtin_va_arg(ap, unsigned int);
            prefix = 1;
            fmt_number(emit, ctx, uv, 0, 16, (*p == 'X'), prefix, pad_zero, width);
            break;
        }
        case 'p': {
            unsigned long long uv = (unsigned long long)
                __builtin_va_arg(ap, void *);
            fmt_number(emit, ctx, uv, 0, 16, 0, 1, pad_zero, width);
            break;
        }
        default:
            /* Unknown specifier: emit it literally (same as before). */
            emit(ctx, '%');
            if (*p) emit(ctx, *p);
            break;
        }
        if (*p) p++;
    }
    return 1;
}

/* -- printf: buffer up to 500 chars, then one write() -- */
int printf(const char *fmt, ...) {
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    char buf[512];
    struct fmt_buf ctx = { buf, 500, 0 };
    vformat(fmt_putc_counted, &ctx, fmt, ap);
    __builtin_va_end(ap);
    buf[ctx.n] = '\0';
    if (ctx.n > 0) write(1, buf, (unsigned long)ctx.n);
    return ctx.n;
}

/* -- snprintf: bounded write with null termination -- */
int snprintf(char *buf, size_t size, const char *fmt, ...) {
    if (!buf || size == 0) return 0;
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    struct fmt_buf ctx = { buf, (int)size - 1, 0 };
    vformat(fmt_putc_counted, &ctx, fmt, ap);
    __builtin_va_end(ap);
    buf[ctx.n] = '\0';
    return ctx.n;
}

/* -- sprintf: legacy unbounded variant, capped at 500 -- */
int sprintf(char *buf, const char *fmt, ...) {
    if (!buf) return 0;
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    struct fmt_buf ctx = { buf, 500, 0 };
    vformat(fmt_putc_counted, &ctx, fmt, ap);
    __builtin_va_end(ap);
    buf[ctx.n] = '\0';
    return ctx.n;
}

/* ================================================================
 * Simple malloc/free using sbrk (bump allocator for user space)
 * ================================================================ */
#define HEAP_CHUNK_SIZE 4096

typedef struct heap_block {
    unsigned long size;     /* total block size including header */
    int           free;     /* 1 if free, 0 if used */
    struct heap_block *next;
    struct heap_block *prev;
} heap_block_t;

static heap_block_t *heap_head = NULL;
static int heap_initialized = 0;

/* Minimal sbrk: use a fixed user-space heap area */
#define USER_HEAP_START  ((char *)0x600000)
#define USER_HEAP_END    ((char *)0x700000)
static char *heap_brk = USER_HEAP_START;

static void *sbrk(long increment) {
    char *old = heap_brk;
    if (heap_brk + increment > USER_HEAP_END) return (void *)-1;
    heap_brk += increment;
    return old;
}

static void heap_init(void) {
    if (heap_initialized) return;
    heap_initialized = 1;
    void *mem = sbrk(HEAP_CHUNK_SIZE);
    if (mem == (void *)-1) return;
    heap_block_t *block = (heap_block_t *)mem;
    block->size = HEAP_CHUNK_SIZE;
    block->free = 1;
    block->next = NULL;
    block->prev = NULL;
    heap_head = block;
}

void *malloc(unsigned long size) {
    if (!heap_initialized) heap_init();
    if (!heap_head || size == 0) return NULL;

    /* Align size to 8 bytes */
    size = (size + 7) & ~7UL;
    unsigned long needed = size + sizeof(heap_block_t);

    heap_block_t *block = heap_head;
    while (block) {
        if (block->free && block->size >= needed) {
            /* Split if large enough */
            if (block->size >= needed + sizeof(heap_block_t) + 16) {
                heap_block_t *new_block = (heap_block_t *)((char *)block + needed);
                new_block->size = block->size - needed;
                new_block->free = 1;
                new_block->next = block->next;
                new_block->prev = block;
                if (block->next) block->next->prev = new_block;
                block->next = new_block;
                block->size = needed;
            }
            block->free = 0;
            return (void *)((char *)block + sizeof(heap_block_t));
        }
        block = block->next;
    }

    /* No suitable block, expand heap */
    unsigned long expand = needed > HEAP_CHUNK_SIZE ? needed : HEAP_CHUNK_SIZE;
    void *mem = sbrk((long)expand);
    if (mem == (void *)-1) return NULL;

    heap_block_t *new_block = (heap_block_t *)mem;
    new_block->size = expand;
    new_block->free = 0;
    new_block->next = NULL;

    /* Append to list */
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

void free(void *ptr) {
    if (!ptr || !heap_head) return;
    heap_block_t *block = (heap_block_t *)((char *)ptr - sizeof(heap_block_t));
    block->free = 1;

    /* Coalesce with next block */
    if (block->next && block->next->free) {
        block->size += block->next->size;
        block->next = block->next->next;
        if (block->next) block->next->prev = block;
    }

    /* Coalesce with previous block */
    if (block->prev && block->prev->free) {
        block->prev->size += block->size;
        block->prev->next = block->next;
        if (block->next) block->next->prev = block->prev;
    }
}

void *calloc(unsigned long nmemb, unsigned long size) {
    /* Bug #41: nmemb * size can overflow, leading to a small allocation
     * and a memset that writes past the buffer. Check for overflow. */
    if (nmemb != 0 && size > (~0UL) / nmemb) return NULL;
    unsigned long total = nmemb * size;
    void *ptr = malloc(total);
    if (ptr) memset(ptr, 0, total);
    return ptr;
}

void *realloc(void *ptr, unsigned long size) {
    if (!ptr) return malloc(size);
    if (size == 0) { free(ptr); return NULL; }
    heap_block_t *block = (heap_block_t *)((char *)ptr - sizeof(heap_block_t));
    unsigned long old_size = block->size - sizeof(heap_block_t);
    if (size <= old_size) return ptr;
    void *new_ptr = malloc(size);
    if (!new_ptr) return NULL;
    memcpy(new_ptr, ptr, old_size);
    free(ptr);
    return new_ptr;
}

/* ================================================================
 * FIXED (v4.3.8): LIBC-001 — Standard I/O: FILE, fopen/fclose/fread/fwrite
 * ================================================================ */
typedef struct {
    int   fd;
    int   eof;
    int   error;
    char *buf;
    unsigned long buf_size;
    unsigned long buf_pos;
    unsigned long buf_len;
} FILE;

#define EOF (-1)
#define BUFSIZ 4096

static FILE _stdin  = {0, 0, 0, NULL, 0, 0, 0};
static FILE _stdout = {1, 0, 0, NULL, 0, 0, 0};
static FILE _stderr = {2, 0, 0, NULL, 0, 0, 0};

FILE *stdin  = &_stdin;
FILE *stdout = &_stdout;
FILE *stderr = &_stderr;

/* Open flags (match kernel/fs.h) */
#define O_RDONLY  0
#define O_WRONLY  1
#define O_RDWR    2
#define O_CREAT   0100
#define O_TRUNC   01000
#define O_APPEND  02000

FILE *fopen(const char *path, const char *mode) {
    /* FIXED (v4.5.1): P2-FOPEN-MODE — every mode collapsed to flags=0
     * (O_RDONLY), so fopen("x","w") opened an EXISTING file read-only
     * and never created anything.  Real POSIX mode mapping:
     *   r → O_RDONLY            r+ → O_RDWR
     *   w → O_WRONLY|CREAT|TRUNC  w+ → O_RDWR|CREAT|TRUNC
     *   a → O_WRONLY|CREAT|APPEND a+ → O_RDWR|CREAT|APPEND
     * (O_APPEND is honoured by the kernel's sys_write offset handling.) */
    int flags;
    switch (mode[0]) {
    case 'r': flags = (mode[1] == '+') ? O_RDWR : O_RDONLY; break;
    case 'w': flags = O_CREAT | O_TRUNC |
                      ((mode[1] == '+') ? O_RDWR : O_WRONLY); break;
    case 'a': flags = O_CREAT | O_APPEND |
                      ((mode[1] == '+') ? O_RDWR : O_WRONLY); break;
    default: return NULL;
    }

    int fd = (int)sys_call(2, (long)path, (long)flags, 0);  /* SYS_OPEN */
    if (fd < 0) return NULL;

    FILE *fp = (FILE *)malloc(sizeof(FILE));
    if (!fp) { sys_call(3, fd, 0, 0); return NULL; }  /* SYS_CLOSE */
    fp->fd = fd;
    fp->eof = 0;
    fp->error = 0;
    fp->buf = (char *)malloc(BUFSIZ);
    fp->buf_size = fp->buf ? BUFSIZ : 0;
    fp->buf_pos = 0;
    fp->buf_len = 0;
    return fp;
}

int fclose(FILE *fp) {
    if (!fp) return EOF;
    int ret = (int)sys_call(3, fp->fd, 0, 0);  /* SYS_CLOSE */
    if (fp->buf) free(fp->buf);
    free(fp);
    return ret;
}

unsigned long fread(void *ptr, unsigned long size, unsigned long nmemb, FILE *fp) {
    if (!fp || !ptr || size == 0 || nmemb == 0) return 0;
    unsigned long total = size * nmemb;
    unsigned long read_total = 0;
    char *dst = (char *)ptr;

    while (read_total < total) {
        /* Read directly from fd */
        long n = sys_call(0, fp->fd, (long)(dst + read_total), (long)(total - read_total));
        if (n <= 0) { fp->eof = (n == 0); fp->error = (n < 0); break; }
        read_total += (unsigned long)n;
    }
    return read_total / size;
}

unsigned long fwrite(const void *ptr, unsigned long size, unsigned long nmemb, FILE *fp) {
    if (!fp || !ptr || size == 0 || nmemb == 0) return 0;
    unsigned long total = size * nmemb;
    unsigned long written = 0;
    const char *src = (const char *)ptr;

    while (written < total) {
        long n = sys_call(1, fp->fd, (long)(src + written), (long)(total - written));
        if (n <= 0) { fp->error = 1; break; }
        written += (unsigned long)n;
    }
    return written / size;
}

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
 * FIXED (v4.3.8): LIBC-002 — getenv/setenv using syscalls
 * ================================================================ */
char *getenv(const char *name) {
    /* SYS_GETENV: returns a pointer to a static buffer with the value */
    long ret = sys_call(257, (long)name, 0, 0);  /* SYS_GETENV */
    if (ret <= 0) return NULL;
    return (char *)ret;
}

int setenv(const char *name, const char *value, int overwrite) {
    /* SYS_SETENV */
    return (int)sys_call(325, (long)name, (long)value, (long)overwrite);
}

/* ================================================================
 * FIXED (v4.3.8): LIBC-003 — strtok: tokenize string by delimiters
 * ================================================================ */
char *strtok(char *str, const char *delim) {
    static char *saved = NULL;
    if (str) saved = str;
    if (!saved) return NULL;

    /* Skip leading delimiters */
    while (*saved) {
        int is_delim = 0;
        for (const char *d = delim; *d; d++) {
            if (*saved == *d) { is_delim = 1; break; }
        }
        if (!is_delim) break;
        saved++;
    }
    if (*saved == '\0') return NULL;

    char *token = saved;
    /* Find end of token */
    while (*saved) {
        int is_delim = 0;
        for (const char *d = delim; *d; d++) {
            if (*saved == *d) { is_delim = 1; break; }
        }
        if (is_delim) {
            *saved = '\0';
            saved++;
            return token;
        }
        saved++;
    }
    /* End of string: last token, no more calls */
    saved = NULL;
    return token;
}

/* ================================================================
 * FIXED (v4.3.8): LIBC-004 — strcpy/strncpy string copy functions
 * ================================================================ */
char *strcpy(char *dst, const char *src) {
    char *d = dst;
    while ((*d++ = *src++));
    return dst;
}

char *strncpy(char *dst, const char *src, unsigned long n) {
    unsigned long i;
    for (i = 0; i < n && src[i]; i++) dst[i] = src[i];
    for (; i < n; i++) dst[i] = '\0';
    return dst;
}
