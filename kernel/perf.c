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
 * TSC frequency calibration
 *
 * FIXED (v4.6.0): RPT-§15.4 — the old calibration reprogrammed PIT
 * channel 0 (the SYSTEM TICK) into one-shot mode 0 and never restored
 * it.  On a machine without a usable LAPIC timer that killed the tick
 * completely (no preemption, no sleep wakeups); with an APIC it still
 * injected bogus ticks.  Calibration now:
 *   1. prefers the HPET when present (never touches the PIT at all), and
 *   2. otherwise uses PIT **channel 2** (the PC-speaker gate), which no
 *      kernel subsystem depends on; channel 0 is left untouched.
 * The system tick programmed by pit_init() therefore keeps running.
 * ================================================================ */
#include "include/pit.h"

static uint64_t tsc_calibrate_hpet(void) {
    if (!hpet_base_addr) return 0;

    uint64_t tsc_start = read_tsc();
    uint64_t hpet_start = hpet_get_counter();
    uint64_t elapsed_ns = 0;

    /* Spin until at least 10 ms of HPET time elapsed (bounded). */
    for (uint32_t spin = 0; spin < 50000000u; spin++) {
        elapsed_ns = hpet_ticks_to_ns(hpet_get_counter() - hpet_start);
        if (elapsed_ns >= 10000000ULL) break;
        asm volatile ("pause" ::: "memory");
    }
    uint64_t tsc_end = read_tsc();
    if (elapsed_ns < 1000000ULL || tsc_end <= tsc_start) return 0;

    uint64_t freq = ((tsc_end - tsc_start) * 1000000000ULL) / elapsed_ns;
    if (freq > 0) {
        log_printf(LOG_LEVEL_INFO, "perf: TSC HPET calibration: %lu MHz\n",
                   (unsigned long)(freq / 1000000));
    }
    return freq;
}

static uint64_t tsc_calibrate_pit2(void) {
    /* Channel 2 one-shot: gate it on via port 0x61 bit 0, poll the
     * channel-2 output (port 0x61 bit 5), restore the speaker gate. */
    const uint16_t divisor = 11930;   /* ~10 ms at 1.193182 MHz */
    uint64_t best = 0;
    int valid_samples = 0;

    for (int sample = 0; sample < 3; sample++) {
        uint8_t p61 = inb(0x61);
        outb(0x61, (uint8_t)((p61 & ~0x02) | 0x01));  /* speaker off, gate on */
        outb(0x43, 0xB0);                             /* ch2, lobyte/hibyte, mode 0 */
        outb(0x42, (uint8_t)(divisor & 0xFF));
        outb(0x42, (uint8_t)((divisor >> 8) & 0xFF));

        uint64_t tsc_start = read_tsc();
        uint32_t timeout = 0;
        while (!(inb(0x61) & 0x20)) {
            timeout++;
            if (timeout > 10000000u) break;
        }
        uint64_t tsc_end = read_tsc();

        if (timeout > 10000000u) {
            log_printf(LOG_LEVEL_WARN,
                       "perf: TSC calibration PIT2 timeout, skipping sample\n");
            continue;
        }
        uint64_t tsc_diff = tsc_end - tsc_start;
        if (tsc_diff == 0) continue;
        best += (tsc_diff * 1193180ULL) / divisor;
        valid_samples++;
    }

    /* Leave the speaker/channel-2 gate idle again. */
    outb(0x61, (uint8_t)(inb(0x61) & ~0x03));

    if (valid_samples == 0) return 0;
    uint64_t freq = best / (uint64_t)valid_samples;
    if (freq > 0) {
        log_printf(LOG_LEVEL_INFO,
                   "perf: TSC PIT(ch2) calibration: %lu MHz (%d samples)\n",
                   (unsigned long)(freq / 1000000), valid_samples);
    }
    return freq;
}

static void tsc_calibrate(void) {
    uint64_t tsc_freq = tsc_calibrate_hpet();
    if (tsc_freq == 0) tsc_freq = tsc_calibrate_pit2();

    /* Sanity check: TSC must be at least 100 MHz.  Any real x86_64 CPU
     * from the last 20 years runs faster; a lower value means the
     * calibration interval was measured wrongly. */
    if (tsc_freq > 0 && tsc_freq < 100000000ULL) {
        log_printf(LOG_LEVEL_WARN,
                   "perf: TSC calibration returned %lu MHz — unreasonably low\n",
                   (unsigned long)(tsc_freq / 1000000));
        tsc_freq = 0;
    }

    /* Final fallback: 2 GHz. */
    if (tsc_freq == 0) {
        tsc_freq = 2000000000ULL;
        log_printf(LOG_LEVEL_WARN, "perf: TSC calibration failed, using fallback 2GHz\n");
    }

    tsc_freq_hz = tsc_freq;
    log_printf(LOG_LEVEL_INFO, "perf: TSC calibrated at %d MHz\n",
               (int)(tsc_freq_hz / 1000000));
}

/* FIXED (v4.6.0): RPT-§15.4 — expose the calibrated frequency (used by
 * diagnostics/tests instead of poking the file-static). */
uint64_t perf_get_tsc_freq(void) {
    return tsc_freq_hz;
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
    /* FIXED (v4.6.0): RPT-§15.4 — a plain `slot++` is a load/add/store
     * sequence; an interrupt taken between the load and the store on the
     * same CPU loses one of the two counts.  A single memory-add
     * instruction is atomic with respect to interrupts on this CPU and
     * needs no LOCK prefix (the slot is per-CPU), so the count is exact
     * without reintroducing SMP cache-line contention. */
    __asm__ __volatile__("addq $1, %0"
                         : "+m"(perf.cpu_counts[cpu].c[event])
                         :
                         : "memory");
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
     * FIXED (v4.6.0): RPT-§15.4 — the tick rate used to be hardcoded to
     * 100 Hz.  pit_init() programs the rate, and pit_get_freq() reports
     * it, so uptime conversion follows the real timer (a 250 Hz or 1000 Hz
     * PIT would previously report time 2.5x/10x too slow).
     */
    uint32_t hz = pit_get_freq();
    if (hz == 0) hz = 100;
    return (ticks * 1000000000ULL) / (uint64_t)hz;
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