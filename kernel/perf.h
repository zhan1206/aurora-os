/*
 * perf.h - Performance monitoring definitions for AuroraOS kernel
 *
 * Provides lightweight performance counters for profiling kernel
 * operations. Uses RDTSC-based timing for latency measurements.
 *
 * Inspired by CoolPotOS's IRQ tracking and kernel monitoring.
 */

#ifndef PERF_H
#define PERF_H

#include <stdint.h>

/* ================================================================
 * Perf event types
 * ================================================================ */
enum {
    PERF_CTX_SWITCHES,
    PERF_SYSCALL_COUNT,
    PERF_SYSCALL_LATENCY,
    PERF_PAGE_FAULTS,
    PERF_COW_COUNT,
    PERF_MALLOC_COUNT,
    PERF_FREE_COUNT,
    PERF_IRQ_COUNT,
    PERF_VRUNTIME_UPDATES,
    PERF_MAX
};

/* ================================================================
 * IRQ counter tracking (like CoolPotOS /proc/interrupts)
 * ================================================================ */
#define IRQ_MAX_VECTORS 256
struct irq_counter {
    uint64_t count;
    const char *name;
};

/* ================================================================
 * Perf counter structure
 * ================================================================ */
struct perf_counter {
    uint64_t count;
    uint64_t total_latency;   /* cumulative latency in nanoseconds */
    uint64_t max_latency;     /* maximum observed latency */
    uint64_t min_latency;     /* minimum observed latency */
    const char *name;
};

/* ================================================================
 * Perf global statistics
 * ================================================================ */
/* FIXED (v4.5.1): PERF-PCPU — hot paths (kmalloc/kfree, syscall entry,
 * IRQ dispatch, scheduling) used to call perf_inc() which did a
 * LOCK-prefixed __sync_fetch_and_add on a shared cache line — a
 * serialization point on SMP.  Counts now live in per-CPU slots that
 * are written with plain stores (no contention); reads fold the slots
 * via perf_get_count().  Latency fields (total/min/max) keep atomic
 * updates since they are compared/updated, not just accumulated.
 * PERF_MAX_CPUS must match MAX_CPUS in smp.h. */
#define PERF_MAX_CPUS 8

struct perf_stats {
    uint64_t boot_time;       /* TSC value at boot */
    uint64_t uptime_ticks;    /* cached uptime (updated by timer) */
    struct perf_counter counters[PERF_MAX];
    struct irq_counter irq_counts[IRQ_MAX_VECTORS];  /* per-IRQ vector counts */
    /* per-CPU count slots; PERF_MAX (9) entries x 8 bytes = 72 bytes,
     * padded by the 64-byte alignment to a 128-byte row per CPU, so CPUs
     * never share a cache line while incrementing. */
    struct __attribute__((aligned(64))) {
        uint64_t c[PERF_MAX];
    } cpu_counts[PERF_MAX_CPUS];
};

/* ================================================================
 * Public API
 * ================================================================ */
void perf_init(void);
void perf_inc(int event);
void perf_add_latency(int event, uint64_t latency_ns);
/* FIXED (v4.5.1): PERF-PCPU — folded (summed across CPUs) count.  Counts
 * are accumulated in per-CPU slots; this returns the total. */
uint64_t perf_get_count(int event);
void perf_dump(void);
void perf_reset(void);
uint64_t perf_get_ticks(void);
uint64_t perf_ticks_to_ns(uint64_t ticks);
uint64_t perf_tsc_to_ns(uint64_t tsc);
/* FIXED (v4.6.0): RPT-§15.4 — calibrated TSC frequency (0 before init). */
uint64_t perf_get_tsc_freq(void);

/* IRQ counter API */
void perf_irq_inc(int vector, const char *name);
void perf_irq_dump(void);

/* Global perf stats instance */
extern struct perf_stats perf;

#endif /* PERF_H */