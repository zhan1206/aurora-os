/*
 * log.c - Kernel logging with ring buffer (FIXED)
 *
 * Fixes applied:
 *   - Added ring buffer for persistent log storage (Design-v0.2 §1.3)
 *   - Fixed panic() va_list misuse: first log_vprintf no longer uses
 *     the caller's va_list for the "PANIC: " prefix.
 *     (Report §10.2, issue #4)
 */
#include "include/log.h"
/* FIXED (v4.6.0): RPT-§15.2 — the log ring needs a real lock; the MCS
 * header is self-contained (spinlock_t + irqsave helpers) and does not
 * drag the scheduler into this very early-boot translation unit. */
#include "mcs_lock.h"
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
/* Low-level output */
extern void printk(const char *s);

/* Per-CPU state, used only by the serial-only trace path below. */
extern int smp_sched_ready;

/* ================================================================
 * Ring buffer for kernel log
 *
 * FIXED (v4.6.0): RPT-§15.2 — log_wpos and the ring bytes were updated
 * with plain non-atomic read-modify-write from any context (task, IRQ,
 * both CPUs), so concurrent writers overwrote each other's records and
 * /proc/kmsg could read a torn, half-updated ring.  Every write and read
 * now runs under log_ring_lock taken with interrupts disabled; the
 * console/serial output happens after the lock is dropped so the ring
 * lock never nests inside console locks.
 * ================================================================ */
#define LOG_BUF_SIZE 4096
static char log_ring[LOG_BUF_SIZE];
static unsigned log_wpos = 0;  /* write position */
static spinlock_t log_ring_lock = {0};

static void log_ring_write(const char *s, int len) {
    uint64_t irq = spin_lock_irqsave_ex(&log_ring_lock);
    for (int i = 0; i < len; ++i) {
        log_ring[log_wpos % LOG_BUF_SIZE] = s[i];
        log_wpos++;
    }
    /* Ensure null termination at current position */
    log_ring[log_wpos % LOG_BUF_SIZE] = '\0';
    spin_unlock_irqrestore_ex(&log_ring_lock, irq);
}

/* Read the ring buffer from oldest to newest */
void log_ring_dump(void (*emit)(char c)) {
    if (!emit) return;

    /* Snapshot in bounded chunks: the emit callback may itself log (and
     * therefore take the ring lock), so the lock must not be held across
     * a callback. */
    char chunk[128];
    uint64_t irq = spin_lock_irqsave_ex(&log_ring_lock);
    unsigned wpos = log_wpos;
    spin_unlock_irqrestore_ex(&log_ring_lock, irq);

    unsigned total = (wpos < LOG_BUF_SIZE) ? wpos : LOG_BUF_SIZE;
    unsigned start = (wpos >= LOG_BUF_SIZE) ? wpos % LOG_BUF_SIZE : 0;

    for (unsigned done = 0; done < total; ) {
        unsigned take = total - done;
        if (take > sizeof(chunk)) take = sizeof(chunk);
        irq = spin_lock_irqsave_ex(&log_ring_lock);
        for (unsigned j = 0; j < take; j++)
            chunk[j] = log_ring[(start + done + j) % LOG_BUF_SIZE];
        spin_unlock_irqrestore_ex(&log_ring_lock, irq);
        for (unsigned j = 0; j < take; j++) emit(chunk[j]);
        done += take;
    }
}

/*
 * log_ring_read: Copy log ring buffer contents into a user buffer.
 * Returns the number of bytes copied (not including null terminator).
 * Useful for /proc/kmsg and other consumer interfaces.
 */
int log_ring_read(char *buf, size_t size) {
    if (!buf || size < 2) return 0;
    uint64_t irq = spin_lock_irqsave_ex(&log_ring_lock);
    int len = 0;
    unsigned wpos = log_wpos;
    unsigned total = (wpos < LOG_BUF_SIZE) ? wpos : LOG_BUF_SIZE;
    unsigned start = (wpos >= LOG_BUF_SIZE) ? wpos % LOG_BUF_SIZE : 0;

    for (unsigned i = 0; i < total && len < (int)size - 1; i++) {
        unsigned idx = (start + i) % LOG_BUF_SIZE;
        buf[len++] = log_ring[idx];
    }
    buf[len] = '\0';
    spin_unlock_irqrestore_ex(&log_ring_lock, irq);
    return len;
}

/* ================================================================
 * Log level
 * ================================================================ */
static int current_level = LOG_LEVEL_INFO;

void log_set_level(int level) {
    current_level = level;
}

/* ================================================================
 * Formatted log output
 * ================================================================ */

/*
 * FIXED (v4.1.7): Enhanced log_vprintf to support:
 *   - Width specifier (e.g., %04x, %02x, %8u) for zero-padded output
 *   - %z modifier for size_t (same width as unsigned long on x86_64)
 *   - Zero-padding flag '0' for hex (%x) and decimal (%d/%u) formats
 *
 * Previously, %04x and %02x were printed as literal text because the
 * '0' and width digits were not parsed.  This caused file system magic
 * numbers, MAC addresses, and other hex values to be unreadable in logs.
 * (BUG N1, N2, N3)
 */
void log_vprintf(int level, const char *fmt, va_list ap) {
    if (level > current_level) return;

    /* Stack buffer, NOT static: log_vprintf is reentrant.  A timer IRQ
     * (pit_handler's watchdog) can call log_printf while a normal caller
     * is mid-format; a shared static buffer would then be clobbered
     * underneath the interrupted call, spewing garbage (the "M-storm").
     * The LPUT bound below still prevents the original stack overrun. */
    char buf[512];
    int n = 0;
    const char *p = fmt;
    /* Bounded single-byte append.  Every write into buf[] must go through
     * this macro — the previous code wrote inside format-handler loops
     * without re-checking the buffer limit, which let a single %d/%u/%x
     * near the end of the 512-byte buffer overrun into the saved return
     * address and corrupt the call stack. */
#define LPUT(c) do { if (n < (int)sizeof(buf) - 1) buf[n++] = (char)(c); } while (0)

    while (*p && n < (int)sizeof(buf) - 1) {
        if (*p == '%') {
            p++;
            if (*p == '\0') break;

            /* Parse flags: '0' = zero-pad, '-' = left align */
            int zero_pad = 0;
            int left_align = 0;
            while (*p == '0' || *p == '-') {
                if (*p == '0') zero_pad = 1;
                else left_align = 1;
                p++;
            }
            if (left_align) zero_pad = 0;

            /* Parse width */
            int width = 0;
            while (*p >= '0' && *p <= '9') {
                width = width * 10 + (*p - '0');
                p++;
            }

            /* Handle length modifiers: hh, h, l, ll, z */
            int long_mod = 0;  /* 0=none, 1=l/z, 2=ll */
            if (*p == 'z') { p++; long_mod = 1; }
            else if (*p == 'l') { p++; long_mod = 1; }
            if (*p == 'l' && long_mod == 1) { p++; long_mod = 2; }

            if (*p == 's') {
                const char *s = va_arg(ap, const char *);
                if (!s) s = "(null)";
                while (*s && n < (int)sizeof(buf) - 1) buf[n++] = *s++;
            } else if (*p == 'c') {
                char c = (char)va_arg(ap, int);
                LPUT(c);
            } else if (*p == 'd') {
                int64_t v;
                if (long_mod == 2)      v = va_arg(ap, int64_t);
                else if (long_mod == 1) v = va_arg(ap, long);
                else                    v = va_arg(ap, int);
                char tmp[32]; int tn = 0; int neg = v < 0;
                uint64_t uv = neg ? (uint64_t)(-(v + 1)) + 1ULL : (uint64_t)v;
                if (uv == 0) tmp[tn++] = '0';
                while (uv && tn < (int)sizeof(tmp) - 1) {
                    tmp[tn++] = (char)('0' + (uv % 10));
                    uv /= 10;
                }
                /* FIXED (v4.6.0): RPT-§15.2 — the old zero-padding loop
                 * treated the '-' as one of the digits, so a negative
                 * value with a width printed "0-42" instead of "-0042".
                 * Sign first, then zeros, then digits. */
                int total = tn + (neg ? 1 : 0);
                int pad = width - total;
                if (pad < 0) pad = 0;
                if (!zero_pad) for (int k = 0; k < pad; k++) LPUT(' ');
                if (neg) LPUT('-');
                if (zero_pad) for (int k = 0; k < pad; k++) LPUT('0');
                for (int i = tn - 1; i >= 0; --i) LPUT(tmp[i]);
                if (left_align) for (int k = 0; k < pad; k++) LPUT(' ');
            } else if (*p == 'u') {
                uint64_t v;
                if (long_mod == 2)      v = va_arg(ap, uint64_t);
                else if (long_mod == 1) v = va_arg(ap, unsigned long);
                /* FIXED (v4.6.0): RPT-§15.2 — no modifier means the
                 * argument was promoted from unsigned int; fetching an
                 * unsigned long read a wider slot than the caller passed. */
                else                    v = va_arg(ap, unsigned int);
                char tmp[32]; int tn = 0;
                if (v == 0) tmp[tn++] = '0';
                while (v && tn < (int)sizeof(tmp) - 1) {
                    tmp[tn++] = (char)('0' + (v % 10));
                    v /= 10;
                }
                int pad = width - tn;
                if (pad < 0) pad = 0;
                if (!zero_pad) for (int k = 0; k < pad; k++) LPUT(' ');
                if (zero_pad) for (int k = 0; k < pad; k++) LPUT('0');
                for (int i = tn - 1; i >= 0; --i) LPUT(tmp[i]);
                if (left_align) for (int k = 0; k < pad; k++) LPUT(' ');
            } else if (*p == 'x' || *p == 'p') {
                uint64_t v;
                if (*p == 'p') {
                    /* FIXED (v4.7.0): %p takes a pointer (64-bit here).
                     * The v4.6.0 length-modifier fix routed %p through the
                     * "no modifier = unsigned int" rule, so every address
                     * logged through %p was truncated to its low 32 bits
                     * (stack tops, fault addresses, VMA bases), which made
                     * the very logs used for debugging lie.  A pointer is
                     * always fetched at full width, with or without a
                     * modifier. */
                    v = (uint64_t)(uintptr_t)va_arg(ap, void *);
                } else if (long_mod == 2) {
                    v = va_arg(ap, uint64_t);
                } else if (long_mod == 1) {
                    v = va_arg(ap, unsigned long);
                } else {
                    /* FIXED (v4.6.0): RPT-§15.2 — default %x argument is
                     * unsigned int, not unsigned long (same promotion bug). */
                    v = va_arg(ap, unsigned int);
                }
                char tmp[32]; int tn = 0;
                if (v == 0) tmp[tn++] = '0';
                while (v && tn < (int)sizeof(tmp) - 1) {
                    const char *hex = "0123456789abcdef";
                    tmp[tn++] = hex[v & 0xF]; v >>= 4;
                }
                int plen = (*p == 'p') ? 2 : 0;
                int pad = width - (tn + plen);
                if (pad < 0) pad = 0;
                if (!zero_pad) for (int k = 0; k < pad; k++) LPUT(' ');
                if (*p == 'p') { LPUT('0'); LPUT('x'); }
                if (zero_pad) for (int k = 0; k < pad; k++) LPUT('0');
                for (int i = tn - 1; i >= 0; --i) LPUT(tmp[i]);
                if (left_align) for (int k = 0; k < pad; k++) LPUT(' ');
            } else {
                /* Unknown format specifier: output literal */
                LPUT('%');
                if (left_align) LPUT('-');
                if (zero_pad) LPUT('0');
                if (*p) LPUT(*p);
            }
            if (*p) p++;
        } else {
            LPUT(*p++);
        }
    }
    buf[n] = '\0';
#undef LPUT

    /* Write to ring buffer */
    log_ring_write(buf, n);

    /* Write to serial/VGA */
    printk(buf);
}

void log_printf(int level, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_vprintf(level, fmt, ap);
    va_end(ap);
}

/*
 * log_trace: serial-only, lock-free diagnostics.
 *
 * Deliberately does NOT go through printk(): printk() routes to
 * console_putc() once the console is up, and console_putc() takes
 * console_out_lock.  A trace emitted from inside a lock (or from a
 * lock's own panic handler) would then block forever on a lock the
 * interrupted frame already holds — observed as a storm of interleaved
 * "MCS LOCK PANIC" lines during a 2-CPU boot.  serial_trace() writes
 * straight to the UART, so this is safe from any context.
 */
#define LOG_TRACE_MAX_CPU 8
static char log_trace_buf[LOG_TRACE_MAX_CPU][256];
static unsigned log_trace_cpu = 0;

static void log_trace_put(char *b, int *n, char c) {
    if (*n < 255) b[(*n)++] = c;
}

void log_trace(const char *fmt, ...) {
    /* One buffer per CPU keeps a nested IRQ, or a concurrent AP, from
     * overwriting a message that is still being formatted.
     *
     * V-08 in the v3 audit: this used to select buffer 0 unless
     * smp_sched_ready was set, and that flag only goes up after every AP
     * is online — so the BSP and an AP starting up shared buffer 0 and
     * truncated each other's lines.  Select by CPU whenever the kernel
     * owns GS (gs_bases_live), which happens long before
     * smp_sched_ready.  Do NOT touch %gs:0 before that: UEFI firmware
     * leaves a non-zero GS base behind. */
    extern volatile int gs_bases_live;
    unsigned cpu = log_trace_cpu;
    if (gs_bases_live) {
        const void *self;
        asm volatile ("mov %%gs:0, %0" : "=r"(self));
        if (self) {
            int id = *(const int *)((const char *)self + sizeof(void *));
            if (id >= 0 && id < LOG_TRACE_MAX_CPU) cpu = (unsigned)id;
        }
    }
    char *b = log_trace_buf[cpu];
    int n = 0;
    const char *p = fmt;
    va_list ap;

    va_start(ap, fmt);
    while (*p && n < 255) {
        if (*p != '%') { b[n++] = *p++; continue; }
        p++;
        /*
         * FIXED (v4.7.5): optional length modifier ('l' / 'll').
         *
         * This formatter used to accept only bare %s/%d/%u/%x.  A call site
         * that passed %p or %llx (MCS lock diagnostics, exception logs)
         * therefore printed the specifier LITERALLY and consumed NO argument,
         * shifting every following argument one slot: the MCS "wait exceeded"
         * line showed `lock %p ... word=0x25df04c depth=97`, where 0x25df04c
         * was actually the lock address, 97 was the lock word and the real
         * depth was never printed.  Debug output that lies is worse than no
         * output, so %p (64-bit pointer) and l/ll are supported now.
         */
        int lcount = 0;
        while (*p == 'l' && lcount < 2) { lcount++; p++; }
        if (*p == 's') {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            while (*s && n < 255) b[n++] = *s++;
            p++;
        } else if (*p == 'd') {
            long v;
            if (lcount) v = va_arg(ap, long);
            else        v = (long)va_arg(ap, int);
            char tmp[24]; int tn = 0; int neg = v < 0;
            unsigned long uv = neg ? (unsigned long)(-(v + 1)) + 1UL : (unsigned long)v;
            if (uv == 0) tmp[tn++] = '0';
            while (uv && tn < (int)sizeof(tmp)) { tmp[tn++] = (char)('0' + uv % 10); uv /= 10; }
            if (neg) log_trace_put(b, &n, '-');
            while (tn > 0) log_trace_put(b, &n, tmp[--tn]);
            p++;
        } else if (*p == 'u') {
            unsigned long v;
            if (lcount) v = va_arg(ap, unsigned long);
            else        v = (unsigned long)va_arg(ap, unsigned);
            char tmp[24]; int tn = 0;
            if (v == 0) tmp[tn++] = '0';
            while (v && tn < (int)sizeof(tmp)) { tmp[tn++] = (char)('0' + v % 10); v /= 10; }
            while (tn > 0) log_trace_put(b, &n, tmp[--tn]);
            p++;
        } else if (*p == 'x' || *p == 'p') {
            uint64_t v;
            if (*p == 'p')      v = (uint64_t)(uintptr_t)va_arg(ap, void *);
            else if (lcount)    v = (uint64_t)va_arg(ap, unsigned long);
            else                v = (uint64_t)va_arg(ap, unsigned);
            char tmp[20]; int tn = 0;
            if (v == 0) tmp[tn++] = '0';
            while (v && tn < (int)sizeof(tmp)) {
                tmp[tn++] = "0123456789abcdef"[v & 0xF]; v >>= 4;
            }
            if (*p == 'p') { log_trace_put(b, &n, '0'); log_trace_put(b, &n, 'x'); }
            while (tn > 0) log_trace_put(b, &n, tmp[--tn]);
            p++;
        } else {
            log_trace_put(b, &n, '%');
            for (int k = 0; k < lcount; k++) log_trace_put(b, &n, 'l');
            if (*p) log_trace_put(b, &n, *p++);
        }
    }
    va_end(ap);
    b[n] = '\0';
    serial_trace(b);
}
