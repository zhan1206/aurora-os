/*
 * perf.c - Performance counter implementation for AuroraOS kernel
 *
 * Uses RDTSC for high-resolution timing. Calibrates TSC frequency
 * using the PIT (Programmable Interval Timer) at init time.
 * All counter operations use atomic __sync_fetch_and_add for
 * SMP safety.
 */

#include "perf.h"
#include "include/log.h"
#include "include/portio.h"
#include "include/kstdio.h"
#include "include/theme.h"
#include "console.h"
#include "include/hpet.h"
#include "smp.h"        /* FIXED (v4.5.1): PERF-PCPU — current_cpu_id() */
#include <string.h>

/* ================================================================
 * Global state
 * ================================================================ */
struct perf_stats perf;
static uint64_t tsc_freq_hz = 0;   /* calibrated TSC ticks per second */

/* ================================================================
 * per event name strings
 * ================================================================ */
static const char *perf_event_names[PERF_MAX] = {
    "ctx_switches",
    "syscall_count",
    "syscall_latency",
    "page_faults",
    "cow_count",
    "malloc_count",
    "free_count",
    "irq_count",
    "vruntime_updates"
};

/* ================================================================
 * RDTSC helper
 * ================================================================ */
static inline uint64_t read_tsc(void) {
    uint32_t low, high;
    asm volatile ("rdtsc" : "=a"(low), "=d"(high));
    return ((uint64_t)high << 32) | low;
}

/* ================================================================
 * TSC frequency calibration via PIT
 *
 * Uses the PIT channel 0 in one-shot mode to measure a known
 * time interval. The PIT base frequency is 1193180 Hz.
 *
 * Procedure:
 *   1. Set PIT to one-shot mode with a divisor that gives ~10ms
 *   2. Read TSC
 *   3. Poll PIT output pin (bit 5 of port 0x61) until it goes high
 *   4. Read TSC
 *   5. tsc_freq = (tsc_diff * 1193180) / divisor
 * ================================================================ */
/* FIXED (v4.3.3): TSC-001 — Improved TSC calibration with HPET fallback.
 * Previously used PIT polling only with 2GHz fallback.
 * Now tries HPET first (more accurate), falls back to PIT, then 2GHz. */
static void tsc_calibrate(void) {
    uint64_t tsc_freq = 0;

    /* FIXED (v4.3.3): TSC-001 — Try HPET calibration first */
    if (hpet_base_addr) {
        uint16_t divisor = 11930;  /* ~10ms */
        outb(0x43, 0x30);  /* channel 0, lobyte/hibyte, mode 0 */
        outb(0x40, (uint8_t)(divisor & 0xFF));
        outb(0x40, (uint8_t)((divisor >> 8) & 0xFF));

        uint64_t tsc_start = read_tsc();
        uint64_t hpet_start = hpet_get_counter();

        /* Poll until PIT output goes high */
        uint32_t timeout = 0;
        while (!(inb(0x61) & 0x20)) {
            timeout++;
            if (timeout > 10000000) break;
        }

        uint64_t tsc_end = read_tsc();
        uint64_t hpet_end = hpet_get_counter();

        if (timeout <= 10000000) {
            uint64_t tsc_diff = tsc_end - tsc_start;
            uint64_t hpet_diff = hpet_end - hpet_start;
            uint64_t elapsed_ns = hpet_ticks_to_ns(hpet_diff);
            if (elapsed_ns > 0 && tsc_diff > 0) {
                tsc_freq = (tsc_diff * 1000000000ULL) / elapsed_ns;
                log_printf(LOG_LEVEL_INFO,
                           "perf: TSC HPET calibration: %lu MHz\n",
                           tsc_freq / 1000000);
            }
        }
    }

    /* FIXED (v4.3.3): TSC-001 — Fallback: PIT calibration */
    if (tsc_freq == 0) {
        uint16_t divisor = 11930;  /* ~10ms */
        uint64_t best_tsc_freq = 0;
        /* FIXED (v4.3.7): BUG-10g — Count successful samples instead of
         * always dividing by 3.  If a sample times out or produces zero
         * diff, it is skipped but the divisor must reflect only the
         * valid samples to avoid a skewed average. */
        int valid_samples = 0;

        /* Calibrate over 3 samples and take the average */
        for (int sample = 0; sample < 3; sample++) {
            /* Set PIT channel 0 to mode 0 (interrupt on terminal count) */
            outb(0x43, 0x30);  /* channel 0, lobyte/hibyte, mode 0 */

            /* Load divisor */
            outb(0x40, (uint8_t)(divisor & 0xFF));
            outb(0x40, (uint8_t)((divisor >> 8) & 0xFF));

            /* Read TSC at start */
            uint64_t tsc_start = read_tsc();

            /* Poll until PIT output goes high (count reached 0) */
            uint32_t timeout = 0;
            while (!(inb(0x61) & 0x20)) {
                timeout++;
                if (timeout > 10000000) {
                    log_printf(LOG_LEVEL_WARN, "perf: TSC calibration PIT timeout, skipping sample\n");
                    goto next_sample;  /* skip this sample, don't use bad data */
                }
            }

            /* Read TSC at end */
            uint64_t tsc_end = read_tsc();
            uint64_t tsc_diff = tsc_end - tsc_start;

            /* Skip if TSC didn't advance (shouldn't happen normally) */
            if (tsc_diff == 0) {
                log_printf(LOG_LEVEL_WARN, "perf: TSC calibration zero diff, skipping\n");
                goto next_sample;
            }

            /* Calculate TSC frequency: tsc_diff ticks in (divisor / 1193180) seconds.
             * tsc_freq = tsc_diff * 1193180 / divisor */
            uint64_t sample_freq = (tsc_diff * 1193180ULL) / divisor;
            best_tsc_freq += sample_freq;
            valid_samples++;
        next_sample:
            continue;
        }

        /* FIXED (v4.3.7): BUG-10g — Divide by actual number of valid samples */
        if (valid_samples > 0) {
            tsc_freq = best_tsc_freq / (uint64_t)valid_samples;
        }
        if (tsc_freq > 0) {
            log_printf(LOG_LEVEL_INFO,
                       "perf: TSC PIT calibration: %lu MHz (%d samples)\n",
                       tsc_freq / 1000000, valid_samples);
        }
    }

    /* FIXED (v4.3.5): BUG-NEW-08 — Sanity check: TSC must be at least 100 MHz.
     * If the PIT calibration returned an unreasonably low value (e.g., 1 MHz
     * in QEMU without proper timing), fall back to the default 2GHz.
     * Any real x86_64 CPU from the last 20 years runs at > 100 MHz. */
    if (tsc_freq > 0 && tsc_freq < 100000000ULL) {  /* 100 MHz minimum */
        log_printf(LOG_LEVEL_WARN, "perf: TSC calibration returned %lu MHz — unreasonably low\n",
                   tsc_freq / 1000000);
        log_printf(LOG_LEVEL_WARN, "perf: falling back to default 2GHz\n");
        tsc_freq = 0;  /* trigger fallback */
    }

    /* FIXED (v4.3.3): TSC-001 — Final fallback: 2GHz */
    if (tsc_freq == 0) {
        tsc_freq = 2000000000ULL;
        log_printf(LOG_LEVEL_WARN, "perf: TSC calibration failed, using fallback 2GHz\n");
    }

    tsc_freq_hz = tsc_freq;
    log_printf(LOG_LEVEL_INFO, "perf: TSC calibrated at %d MHz\n",
               (int)(tsc_freq_hz / 1000000));
}

/* ================================================================
 * perf_init: Initialize all counters and calibrate TSC
 * ================================================================ */
void perf_init(void) {
    memset(&perf, 0, sizeof(perf));

    /* Set up counter names */
    for (int i = 0; i < PERF_MAX; i++) {
        perf.counters[i].name = perf_event_names[i];
        perf.counters[i].min_latency = UINT64_MAX;
    }

    /* Initialize IRQ counters */
    for (int i = 0; i < IRQ_MAX_VECTORS; i++) {
        perf.irq_counts[i].count = 0;
        perf.irq_counts[i].name = NULL;
    }

    /* Record boot time via RDTSC */
    perf.boot_time = read_tsc();

    /* Calibrate TSC frequency using PIT */
    tsc_calibrate();

    log_printf(LOG_LEVEL_INFO, "perf: performance counters initialized\n");
}

/* ================================================================
 * perf_inc: Complete a count event
 *
 * FIXED (v4.5.1): PERF-PCPU — the old __sync_fetch_and_add() on the
 * shared struct cost a LOCK-prefixed bus operation on every hot-path
 * event (each kmalloc/kfree, syscall, IRQ, context switch) and ping-
 * ponged the cache line between CPUs.  Counts now go to the calling
 * CPU's own slot with a plain store; reads fold slots with
 * perf_get_count().  Each CPU owns its slots (72B for the 9 events,
 * aligned to 128B), so no false sharing either.  A timer interrupt on
 * the same CPU may interleave with the store, but that is ordering between two
 * increments on the same slot — the count is still exact.
 * ================================================================ */
void perf_inc(int event) {
    if (event < 0 || event >= PERF_MAX) return;
    int cpu = current_cpu_id();
    if (cpu < 0 || cpu >= PERF_MAX_CPUS) cpu = 0;
    perf.cpu_counts[cpu].c[event]++;
}

/* ================================================================
 * perf_get_count: Folded count for an event (summed over all CPUs)
 * ================================================================ */
uint64_t perf_get_count(int event) {
    if (event < 0 || event >= PERF_MAX) return 0;
    uint64_t total = 0;
    for (int i = 0; i < PERF_MAX_CPUS; i++) {
        total += perf.cpu_counts[i].c[event];
    }
    return total;
}

/* ================================================================
 * perf_add_latency: Add latency measurement, update min/max
 *
 * Uses atomic operations for SMP safety. The min/max update
 * uses a compare-and-swap loop.
 * ================================================================ */
void perf_add_latency(int event, uint64_t latency_ns) {
    if (event < 0 || event >= PERF_MAX) return;

    struct perf_counter *c = &perf.counters[event];

    /* FIXED (v4.5.1): PERF-PCPU — sample count goes to the per-CPU slot
     * (perf_inc semantics); latency accumulation stays atomic. */
    int cpu = current_cpu_id();
    if (cpu < 0 || cpu >= PERF_MAX_CPUS) cpu = 0;
    perf.cpu_counts[cpu].c[event]++;
    __sync_fetch_and_add(&c->total_latency, latency_ns);

    /* Update max_latency atomically */
    uint64_t old_max, new_max;
    do {
        old_max = c->max_latency;
        new_max = (latency_ns > old_max) ? latency_ns : old_max;
    } while (!__sync_bool_compare_and_swap(&c->max_latency, old_max, new_max));

    /* Update min_latency atomically */
    uint64_t old_min, new_min;
    do {
        old_min = c->min_latency;
        new_min = (latency_ns < old_min) ? latency_ns : old_min;
    } while (!__sync_bool_compare_and_swap(&c->min_latency, old_min, new_min));
}

/* ================================================================
 * perf_dump: Formatted output of all performance counters
 * ================================================================ */
void perf_dump(void) {
    console_write_ansi(CLR_PRIMARY_BOLD);
    console_write("=== Performance Statistics ===\n");
    console_write_ansi(SGR_RESET);

    /* Uptime */
    uint64_t uptime_ns = perf_ticks_to_ns(perf.uptime_ticks);
    console_write("  Uptime: ");
    {
        char buf[24];
        uint64_t sec = uptime_ns / 1000000000ULL;
        uint64_t min = sec / 60;
        uint64_t hr  = min / 60;
        sec = sec % 60;
        min = min % 60;
        console_write_ansi(CLR_WARN);
        uitoa(hr, buf, sizeof(buf));
        console_write(buf);
        console_write("h ");
        uitoa(min, buf, sizeof(buf));
        console_write(buf);
        console_write("m ");
        uitoa(sec, buf, sizeof(buf));
        console_write(buf);
        console_write("s");
        console_write_ansi(SGR_RESET);
    }
    console_putc('\n');

    /* TSC frequency */
    console_write("  TSC Freq: ");
    {
        char buf[24];
        uitoa(tsc_freq_hz / 1000000, buf, sizeof(buf));
        console_write(buf);
        console_write(" MHz\n");
    }

    console_putc('\n');

    /* Counter table header */
    console_write_ansi(CLR_MUTED);
    console_write("  Counter              Count       Avg Latency    Min      Max\n");
    console_write("  ");
    for (int i = 0; i < 62; i++) console_putc(0xC4);
    console_putc('\n');
    console_write_ansi(SGR_RESET);

    for (int i = 0; i < PERF_MAX; i++) {
        struct perf_counter *c = &perf.counters[i];
        uint64_t count = perf_get_count(i);   /* FIXED (v4.5.1): PERF-PCPU — folded */

        /* Name (padded to 20 chars) */
        console_write("  ");
        console_write_ansi(CLR_PRIMARY);
        console_write(c->name);
        console_write_ansi(SGR_RESET);

        int namelen = 0;
        for (const char *p = c->name; *p; p++) namelen++;
        for (int j = namelen; j < 20; j++) console_putc(' ');

        /* Count */
        {
            char buf[24];
            uitoa(count, buf, sizeof(buf));
            console_write("  ");
            console_write_ansi(CLR_SUCCESS);
            console_write(buf);
            console_write_ansi(SGR_RESET);
            int clen = 0;
            for (const char *p = buf; *p; p++) clen++;
            for (int j = clen; j < 12; j++) console_putc(' ');
        }

        /* Average latency (only for counters with count > 0) */
        if (c->total_latency > 0 && count > 0) {
            uint64_t avg = c->total_latency / count;
            char buf[24];
            uitoa(avg, buf, sizeof(buf));
            console_write(buf);
            console_write(" ns");
            int alen = 0;
            for (const char *p = buf; *p; p++) alen++;
            for (int j = alen + 3; j < 14; j++) console_putc(' ');
        } else {
            console_write_ansi(CLR_MUTED);
            console_write("    --");
            console_write_ansi(SGR_RESET);
            console_write("        ");
        }

        /* Min latency */
        if (c->min_latency != UINT64_MAX) {
            char buf[24];
            uitoa(c->min_latency, buf, sizeof(buf));
            console_write(buf);
            console_write(" ns");
            int mlen = 0;
            for (const char *p = buf; *p; p++) mlen++;
            for (int j = mlen + 3; j < 10; j++) console_putc(' ');
        } else {
            console_write_ansi(CLR_MUTED);
            console_write("--");
            console_write_ansi(SGR_RESET);
            console_write("       ");
        }

        /* Max latency */
        if (c->max_latency > 0) {
            char buf[24];
            uitoa(c->max_latency, buf, sizeof(buf));
            console_write(buf);
            console_write(" ns");
        } else {
            console_write_ansi(CLR_MUTED);
            console_write("--");
            console_write_ansi(SGR_RESET);
        }

        console_putc('\n');
    }

    console_write_ansi(CLR_MUTED);
    console_write("  ");
    for (int i = 0; i < 62; i++) console_putc(0xC4);
    console_putc('\n');
    console_write_ansi(SGR_RESET);
}

/* ================================================================
 * perf_reset: Reset all counters to zero
 * ================================================================ */
void perf_reset(void) {
    for (int i = 0; i < PERF_MAX; i++) {
        perf.counters[i].count = 0;
        perf.counters[i].total_latency = 0;
        perf.counters[i].max_latency = 0;
        perf.counters[i].min_latency = UINT64_MAX;
    }
    /* FIXED (v4.5.1): PERF-PCPU — clear the per-CPU count slots too,
     * otherwise reset would have no visible effect on counts.  A CPU
     * incrementing its slot concurrently with the reset may lose one
     * count — acceptable for the debug reset command. */
    for (int cpu = 0; cpu < PERF_MAX_CPUS; cpu++) {
        for (int i = 0; i < PERF_MAX; i++) {
            perf.cpu_counts[cpu].c[i] = 0;
        }
    }
    console_write_ansi(CLR_SUCCESS);
    console_write("Performance counters reset.\n");
    console_write_ansi(SGR_RESET);
}

/* ================================================================
 * perf_get_ticks: Return current uptime in ticks
 * ================================================================ */
uint64_t perf_get_ticks(void) {
    return perf.uptime_ticks;
}

/* ================================================================
 * perf_ticks_to_ns: Convert ticks to nanoseconds
 *
 * Uses the calibrated TSC frequency. Since we track uptime in
 * ticks (which are incremented by the timer interrupt at a known
 * rate), we convert based on the timer frequency.
 * ================================================================ */
uint64_t perf_ticks_to_ns(uint64_t ticks) {
    /*
     * The uptime_ticks is incremented by the PIT/APIC timer at 100 Hz.
     * So each tick = 10 ms = 10,000,000 ns.
     */
    return ticks * 10000000ULL;
}

/* ================================================================
 * perf_tsc_to_ns: Convert raw TSC delta to nanoseconds
 *
 * Uses the calibrated TSC frequency. This is the correct function
 * to use for RDTSC-based latency measurements.
 * ================================================================ */
uint64_t perf_tsc_to_ns(uint64_t tsc) {
    if (tsc_freq_hz == 0) return 0;
    /* Bug #40: large TSC values can overflow when multiplied by 1e9.
     * Use 128-bit arithmetic via __int128 if available, otherwise
     * check for overflow before multiplication. */
    if (tsc > UINT64_MAX / 1000000000ULL) {
        /* Overflow would occur; fall back to division-first approach */
        return (tsc / tsc_freq_hz) * 1000000000ULL
             + ((tsc % tsc_freq_hz) * 1000000000ULL) / tsc_freq_hz;
    }
    return (tsc * 1000000000ULL) / tsc_freq_hz;
}

/* ================================================================
 * IRQ counter tracking (like CoolPotOS /proc/interrupts)
 * ================================================================ */

void perf_irq_inc(int vector, const char *name) {
    if (vector < 0 || vector >= IRQ_MAX_VECTORS) return;
    __sync_fetch_and_add(&perf.irq_counts[vector].count, 1);
    if (name && !perf.irq_counts[vector].name) {
        perf.irq_counts[vector].name = name;
    }
}

void perf_irq_dump(void) {
    console_write_ansi(CLR_PRIMARY_BOLD);
    console_write("           CPU0       \n");
    console_write_ansi(SGR_RESET);

    int has_any = 0;
    for (int i = 0; i < IRQ_MAX_VECTORS; i++) {
        if (perf.irq_counts[i].count > 0 || perf.irq_counts[i].name) {
            has_any = 1;
            break;
        }
    }

    if (!has_any) {
        console_write_ansi(CLR_MUTED);
        console_write("  No interrupts recorded\n");
        console_write_ansi(SGR_RESET);
        return;
    }

    for (int i = 0; i < IRQ_MAX_VECTORS; i++) {
        if (perf.irq_counts[i].count > 0 || perf.irq_counts[i].name) {
            char buf[24];
            char num[8];
            itoa(i, num, sizeof(num));

            console_write("  ");
            console_write_ansi(CLR_INFO);
            console_write(num);
            console_write_ansi(SGR_RESET);
            console_write(": ");

            const char *name = perf.irq_counts[i].name;
            if (name) {
                console_write(name);
                int nlen = 0;
                for (const char *p = name; *p; p++) nlen++;
                for (int j = nlen; j < 20; j++) console_putc(' ');
            } else {
                console_write_ansi(CLR_MUTED);
                console_write("unknown");
                console_write_ansi(SGR_RESET);
                console_write("             ");
            }

            console_write_ansi(CLR_SUCCESS);
            uitoa(perf.irq_counts[i].count, buf, sizeof(buf));
            console_write(buf);
            console_write_ansi(SGR_RESET);
            console_putc('\n');
        }
    }
}