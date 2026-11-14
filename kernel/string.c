/*
* string.c - Freestanding string/memory functions
*/
#include <stddef.h>
#include <stdint.h>

void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    size_t remaining = n;

    /* Copy 8 bytes at a time when both src and dst are 8-byte aligned */
    if ((((uintptr_t)d & 7) == 0) && (((uintptr_t)s & 7) == 0)) {
        uint64_t *d64 = (uint64_t *)d;
        const uint64_t *s64 = (const uint64_t *)s;
        while (remaining >= 8) {
            *d64++ = *s64++;
            remaining -= 8;
        }
        d = (uint8_t *)d64;
        s = (const uint8_t *)s64;
    }

    /* Copy remaining bytes */
    for (size_t i = 0; i < remaining; ++i)
        d[i] = s[i];
    return dst;
}

/*
 * FIXED (v4.6.0): RPT-§15.2 — the kernel had no memmove(), so every
 * overlapping copy (line editor insert/delete shifts, argument-list
 * compaction) went through memcpy(), whose overlap behaviour the C
 * standard leaves undefined.  memmove copies in the direction that
 * cannot clobber not-yet-read source bytes.
 */
void *memmove(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d == s || n == 0) return dst;
    if (d < s || d >= s + n) {
        /* Non-overlapping or destination starts before source: forward. */
        return memcpy(dst, src, n);
    }
    /* Destination overlaps the tail of the source: copy backwards. */
    for (size_t i = n; i > 0; --i)
        d[i - 1] = s[i - 1];
    return dst;
}

void *memset(void *s, int c, size_t n) {
    uint8_t *p = (uint8_t *)s;
    size_t remaining = n;
    uint8_t byte_val = (uint8_t)c;

    /* Fill 8 bytes at a time when aligned */
    if (((uintptr_t)p & 7) == 0) {
        uint64_t val64 = ((uint64_t)byte_val << 56) | ((uint64_t)byte_val << 48) |
                         ((uint64_t)byte_val << 40) | ((uint64_t)byte_val << 32) |
                         ((uint64_t)byte_val << 24) | ((uint64_t)byte_val << 16) |
                         ((uint64_t)byte_val << 8)  | (uint64_t)byte_val;
        uint64_t *p64 = (uint64_t *)p;
        while (remaining >= 8) {
            *p64++ = val64;
            remaining -= 8;
        }
        p = (uint8_t *)p64;
    }

    /* Fill remaining bytes */
    for (size_t i = 0; i < remaining; ++i)
        p[i] = byte_val;
    return s;
}

int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    for (size_t i = 0; i < n; ++i) {
        if (pa[i] != pb[i])
            return (int)pa[i] - (int)pb[i];
    }
    return 0;
}

size_t strlen(const char *s) {
    if (!s) return 0;
    /* Aligned 8-byte fast path: check one word at a time for null byte */
    const char *p = s;
    while (((uintptr_t)p & 7) != 0) {
        if (!*p) return (size_t)(p - s);
        ++p;
    }
    const uint64_t *w = (const uint64_t *)p;
    /* 0x8080808080808080: high bit of each byte; ~0/256: all-ones */
    const uint64_t himagic = 0x8080808080808080ULL;
    const uint64_t lomagic = 0x0101010101010101ULL;
    for (;;) {
        uint64_t v = *w++;
        /* Check if any byte is zero: (v - 0x01) & ~v & 0x80 */
        if ((v - lomagic) & ~v & himagic) break;
    }
    /* Find the exact null byte */
    p = (const char *)(w - 1);
    while (*p) ++p;
    return (size_t)(p - s);
}

/*
 * 内核里合法的字符串指针只有两个区间：0..1 GiB 的恒等映射，以及
 * 0xFFFF_8000_0000_0000 以上的高位窗口。其它值一定是算错的指针 ——
 * 直接比较会 #PF，而 #PF 之后 panic 自己又可能打不出字（console/.rodata
 * 已经被同一次内存破坏波及），现场就全丢了。
 *
 * 这里做一次边界检查：非法指针不 dereference，打一条带调用者地址的
 * 诊断就返回，让系统能继续启动并把根因暴露出来。
 * （2026-11-14：实测 `strcmp` 里 `movzbl (%rdx)` 在 rdx=0x70000001000 上
 *  #PF，正是这条路径。现场打印出来的是 `a=0x70000000000 / 0x70000001000`，
 *  正好等于 `0x70000000 << 12`，即内核拿**用户 mmap 区域的地址**去做
 *  strcmp。这**不是**修复：真正的 bug 在那个传参的调用者（它应该在当前
 *  地址空间里合法地解引用，或根本不该走到这里）。这里只是把 #PF 变成一条
 *  可读的诊断，避免 panic 路径本身又把现场吞掉。）
 */
static int str_ptr_ok(const char *p) {
    uintptr_t v = (uintptr_t)p;
    if (v < 0x40000000ULL) return 1;                       /* 0..1 GiB 恒等映射 */
    if (v >= 0xFFFF800000000000ULL) return 1;              /* 高位窗口 / 内核栈 */
    return 0;
}

int strcmp(const char *a, const char *b) {
    if (!a || !b) return (a == b) ? 0 : (a ? 1 : -1);
    if (!str_ptr_ok(a) || !str_ptr_ok(b)) {
        extern void log_printf(int, const char *, ...);
        log_printf(1,
                   "strcmp: bad pointer a=%p b=%p caller=%p (not dereferenced)\n",
                   (void *)a, (void *)b,
                   __builtin_return_address(0));
        return (a < b) ? -1 : (a > b);
    }
    /*
     * 逐字节比较。这里**故意不要 8 字节快路径**：
     *
     * 实测（2026-11-14）：同一块内存 `memcmp(va, "hello shared memory", 20) == 0`
     * 为真，而旧实现返回 1 —— 快路径在字符串尾部按 8 字节对齐块比较，
     * 越过了 NUL 之后仍拿"对齐块里的残留字节"参与判断，短字符串因此
     * 偶发误判。内核里 strcmp 的调用点（127 处）大多在启动/配置路径，
     * 性能不重要，正确性最重要。
     */
    /*
     * 诊断：只在"用户页那一侧"打点，看这个实现到底有没有被调用。
     * （之前 `strcmp(用户页, 字面量)` 返回 1，而手写循环判定相等，
     *  需要排除"调用点被编译器换掉"的可能。）
     */
    if ((uintptr_t)a >= 0x70000000000ULL && (uintptr_t)a < 0x70010000000ULL) {
        extern void log_printf(int, const char *, ...);
        static volatile int deep = 0;
        if (!deep) {
            deep = 1;
            log_printf(1, "strcmp:userpage called a=%p b=%p a0=%02x b0=%02x\n",
                       (void *)a, (void *)b,
                       (unsigned)(unsigned char)*a, (unsigned)(unsigned char)*b);
            deep = 0;
        }
    }
    while (*a && *a == *b) { ++a; ++b; }
    return (unsigned char)*a - (unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n) {
    if (!a || !b) return (a == b) ? 0 : (a ? 1 : -1);
    for (size_t i = 0; i < n; ++i) {
        if (a[i] != b[i]) return (unsigned char)a[i] - (unsigned char)b[i];
        if (a[i] == '\0') return 0;
    }
    return 0;
}

char *strcpy(char *dst, const char *src) {
    if (!dst || !src) return dst;
    char *d = dst;
    while ((*d++ = *src++));
    return dst;
}

char *strncpy(char *dst, const char *src, size_t n) {
    if (!dst || !src) return dst;
    size_t i;
    for (i = 0; i < n && src[i] != '\0'; ++i)
        dst[i] = src[i];
    for (; i < n; ++i)
        dst[i] = '\0';
    return dst;
}

/*
 * snprintf - bounded formatted output.
 *
 * FIXED (v4.6.0): RPT-§15.2 — the old implementation fetched %u/%x
 * arguments as uint64_t although callers pass unsigned int, and it had
 * no length modifiers at all, so %lu/%llu/%lx printed garbage.  It now
 * follows the C promotion rules: %d/%i/%u/%x/%X/%o/%c/%s/%p with an
 * optional l / ll / z modifier and optional '-' (left align) and '0'
 * (zero pad) flags plus a decimal field width.  The return value is the
 * untruncated length, like the C standard requires.
 */
#include <stdarg.h>

struct sn_state {
    char  *buf;
    size_t size;
    size_t pos;
};

static void sn_char(struct sn_state *st, char c) {
    if (st->buf && st->size > 0 && st->pos + 1 < st->size)
        st->buf[st->pos] = c;
    st->pos++;
}

static void sn_pad(struct sn_state *st, int count, char c) {
    for (int i = 0; i < count; i++) sn_char(st, c);
}

/* Emit "prefix + body" padded to width (left/zero flags applied). */
static void sn_emit(struct sn_state *st, const char *prefix, const char *body,
                    int body_len, int width, int zero, int left) {
    int plen = 0;
    if (prefix) while (prefix[plen]) plen++;
    int pad = width - (plen + body_len);
    if (pad < 0) pad = 0;
    if (!left && !zero) sn_pad(st, pad, ' ');
    if (prefix) for (int i = 0; i < plen; i++) sn_char(st, prefix[i]);
    if (!left && zero) sn_pad(st, pad, '0');
    for (int i = 0; i < body_len; i++) sn_char(st, body[i]);
    if (left) sn_pad(st, pad, ' ');
}

/* Unsigned digits, most significant first. Returns digit count. */
static int sn_uint_digits(char *tmp, uint64_t val, unsigned base, int upper) {
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char rev[24];
    int n = 0;
    do {
        rev[n++] = digits[val % base];
        val /= base;
    } while (val && n < 22);
    int out = 0;
    while (n > 0) tmp[out++] = rev[--n];
    return out;
}

int snprintf(char *buf, size_t size, const char *fmt, ...) {
    if (!buf || size == 0) return 0;
    buf[0] = '\0';
    if (!fmt) return 0;

    struct sn_state st = { buf, size, 0 };
    va_list ap;
    va_start(ap, fmt);
    const char *p = fmt;

    while (*p) {
        if (*p != '%') {
            sn_char(&st, *p++);
            continue;
        }
        p++;
        if (*p == '%') {
            sn_char(&st, '%');
            p++;
            continue;
        }

        int left = 0, zero = 0, width = 0;
        while (*p == '-' || *p == '0') {
            if (*p == '-') left = 1;
            else zero = 1;
            p++;
        }
        while (*p >= '0' && *p <= '9') {
            width = width * 10 + (*p - '0');
            p++;
        }

        int len_mod = 0;   /* 0 = int, 1 = long, 2 = long long, 3 = size_t */
        while (*p == 'l') {
            len_mod++;
            p++;
        }
        if (len_mod > 2) len_mod = 2;
        if (*p == 'z') { len_mod = 3; p++; }
        else if (*p == 'h') { p++; if (*p == 'h') p++; }

        char conv = *p;
        if (conv == '\0') break;          /* trailing '%' */
        p++;

        if (conv == 's') {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            int slen = 0;
            while (s[slen]) slen++;
            int pad = width - slen;
            if (pad < 0) pad = 0;
            if (!left) sn_pad(&st, pad, ' ');
            for (int i = 0; i < slen; i++) sn_char(&st, s[i]);
            if (left) sn_pad(&st, pad, ' ');
            continue;
        }
        if (conv == 'c') {
            char c = (char)va_arg(ap, int);
            sn_emit(&st, "", &c, 1, width, 0, left);
            continue;
        }

        char body[32];
        int blen = 0;
        const char *prefix = "";

        if (conv == 'd' || conv == 'i') {
            int64_t v;
            if (len_mod == 2)      v = va_arg(ap, long long);
            else if (len_mod == 1) v = va_arg(ap, long);
            else if (len_mod == 3) v = va_arg(ap, size_t);
            else                   v = va_arg(ap, int);
            uint64_t uv;
            if (v < 0) {
                prefix = "-";
                uv = (uint64_t)(-(v + 1)) + 1ULL;   /* safe for INT64_MIN */
            } else {
                uv = (uint64_t)v;
            }
            blen = sn_uint_digits(body, uv, 10, 0);
        } else if (conv == 'u' || conv == 'x' || conv == 'X' ||
                   conv == 'o' || conv == 'p') {
            uint64_t v;
            unsigned base = 10;
            int upper = 0;
            if (conv == 'p') {
                v = (uint64_t)(uintptr_t)va_arg(ap, void *);
                base = 16;
                if (v != 0) prefix = "0x";
            } else {
                if (len_mod == 2)      v = va_arg(ap, unsigned long long);
                else if (len_mod == 1) v = va_arg(ap, unsigned long);
                else if (len_mod == 3) v = va_arg(ap, size_t);
                else                   v = va_arg(ap, unsigned int);
                if (conv == 'x') { base = 16; }
                else if (conv == 'X') { base = 16; upper = 1; }
                else if (conv == 'o') { base = 8; }
            }
            if (conv == 'p' && v == 0) {
                /* glibc-compatible null pointer spelling */
                for (int i = 0; i < 5; i++) body[i] = "(nil)"[i];
                blen = 5;
                prefix = "";
            } else {
                blen = sn_uint_digits(body, v, base, upper);
            }
        } else {
            /* Unknown conversion: emit it literally instead of eating args. */
            char lit[2] = { '%', conv };
            sn_emit(&st, "", lit, 2, 0, 0, 0);
            continue;
        }

        sn_emit(&st, prefix, body, blen, width, zero, left);
    }

    va_end(ap);
    size_t end = st.pos < size ? st.pos : size - 1;
    buf[end] = '\0';
    return (int)st.pos;
}
