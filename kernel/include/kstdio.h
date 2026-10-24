/*
 * kstdio.h - Kernel formatting utilities
 *
 * Provides itoa/uitoa for number formatting, eliminating
 * the duplicated manual itoa in main.c, shell.c, explain.c, panic.c.
 */
#ifndef KSTDIO_H
#define KSTDIO_H

#include <stdint.h>
#include <stddef.h>

/*
 * FIXED (v4.6.0): RPT-§15.1 — uitoa() wrote a terminating NUL even when
 * bufsz == 0 (`buf[n] = '\0'` at n == 0), i.e. one byte past a zero-sized
 * buffer.  Every conversion now proves the destination before writing and
 * returns 0 for a zero-size/NULL buffer.  The digit buffer is also
 * unconditionally NUL-terminated, which the old tail-shift loop left
 * undefined when it stopped early.
 */
static inline int uitoa(uint64_t val, char *buf, size_t bufsz) {
    if (!buf || bufsz == 0) return 0;
    char tmp[21];
    int tn = 0;
    do {
        tmp[tn++] = (char)('0' + (int)(val % 10));
        val /= 10;
    } while (val > 0 && tn < 20);
    int n = 0;
    while (tn > 0 && (size_t)n + 1 < bufsz) buf[n++] = tmp[--tn];
    buf[n] = '\0';
    return n;
}

/* Convert signed integer to decimal string. Returns length. */
static inline int itoa(int val, char *buf, size_t bufsz) {
    if (!buf || bufsz == 0) return 0;
    int n = 0;
    if (val < 0) {
        buf[n++] = '-';
        /* Avoid undefined behavior: -INT_MIN overflows.
         * Use unsigned arithmetic: -(v+1)+1 is safe even for INT_MIN. */
        unsigned int uv = (unsigned int)(-(val + 1)) + 1U;
        n += uitoa(uv, buf + n, bufsz - (size_t)n);
    } else {
        n += uitoa((uint64_t)val, buf + n, bufsz - (size_t)n);
    }
    return n;
}

/* Convert uint64 to hex string (16 chars). Returns pointer to start of hex digits. */
static inline const char *uitoa_hex(uint64_t val, char *buf, size_t bufsz) {
    if (bufsz < 17) return "";
    buf[16] = '\0';
    for (int i = 15; i >= 0; i--) {
        uint8_t nib = (val >> (i * 4)) & 0xF;
        buf[15-i] = nib < 10 ? '0' + (char)nib : 'a' + (char)(nib - 10);
    }
    return buf;
}

#endif /* KSTDIO_H */
