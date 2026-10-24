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

int strcmp(const char *a, const char *b) {
    if (!a || !b) return (a == b) ? 0 : (a ? 1 : -1);
    /* Aligned 8-byte fast path */
    while (((uintptr_t)a & 7) != 0 && ((uintptr_t)b & 7) != 0) {
        if (!*a || *a != *b) return (unsigned char)*a - (unsigned char)*b;
        ++a; ++b;
    }
    if (((uintptr_t)a & 7) == 0 && ((uintptr_t)b & 7) == 0) {
        const uint64_t *wa = (const uint64_t *)a;
        const uint64_t *wb = (const uint64_t *)b;
        const uint64_t himagic = 0x8080808080808080ULL;
        const uint64_t lomagic = 0x0101010101010101ULL;
        for (;;) {
            uint64_t va = *wa, vb = *wb;
            if (va != vb) {
                a = (const char *)wa; b = (const char *)wb;
                break;
            }
            if ((va - lomagic) & ~va & himagic) {
                /* Both strings ended at same position */
                return 0;
            }
            ++wa; ++wb;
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
