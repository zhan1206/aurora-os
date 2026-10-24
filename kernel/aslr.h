/*
 * aslr.h - Address Space Layout Randomization definitions
 *
 * Provides randomized base addresses for user-space mmap regions and the
 * user stack, plus a shared random-byte source (used by sys_getrandom).
 *
 * The generator is a ChaCha20 PRNG seeded at boot from best-effort platform
 * entropy: RTC/CMOS wall clock, TSC delta across a dependent mixing loop,
 * PIT counter, CPUID, and RDRAND when the CPU has it.  On a CPU without
 * RDRAND (e.g. QEMU TCG) this is good enough to make user-space layouts
 * differ across boots, but it is NOT a hardware-grade entropy source and
 * the header no longer claims otherwise.
 *
 * KASLR NOTE (FIXED (v4.6.0): RPT-§5.4): kernel text/data randomization is
 * NOT implemented and is not claimed.  This kernel is linked at a fixed
 * physical address, identity-mapped, and not position independent, so there
 * is nothing to slide.  kaslr_init() reports that plainly; kaslr_get_slide()
 * returns 0 and kaslr_apply()/kaslr_apply_slide() are identity functions.
 * The kaslr_randomize_*() helpers are unused design hooks, not a feature.
 */
#ifndef ASLR_H
#define ASLR_H

#include <stdint.h>
#include <stddef.h>

/* ================================================================
 * ASLR constants
 * ================================================================ */

/* Base address for mmap allocations (0x70000000000 = 7TB) */
#define ASLR_MMAP_BASE    0x70000000000ULL

/* Upper bound of the mmap/SHM region.  Kept below ASLR_STACK_BASE so a
 * mapping can never be placed on top of the user stack, no matter how
 * large the process's mmap area grows. */
#define ASLR_MMAP_LIMIT   0x7F0000000000ULL

/* Base address for user stack (0x7FFFF0000000 = 128TB - 1GB) */
#define ASLR_STACK_BASE   0x7FFFF0000000ULL

/* Maximum random shift: 1GB (0x40000000) */
#define ASLR_MAX_SHIFT    0x40000000ULL

/* ================================================================
 * KASLR constants (design hooks only; see the KASLR note above)
 * ================================================================ */

/* KASLR slide granularity: 2MB (matching x86_64 huge page size). */
#define KASLR_SLIDE_GRANULARITY  0x200000ULL   /* 2MB */
#define KASLR_MAX_SLIDE          0x40000000ULL  /* 1GB */

#define KASLR_TEXT_OFFSET_MIN    0x200000ULL        /* 2MB */
#define KASLR_TEXT_OFFSET_MAX    0x2000000000ULL    /* 128GB */

/* Kernel stack random padding: up to 8 pages of random gap (unused hook). */
#define KASLR_STACK_PAD_PAGES    8

/* Kernel heap random range (unused hook). */
#define KASLR_HEAP_MAX_RANGE     0x20000000ULL  /* 512MB */

/* Kernel module random range (unused hook). */
#define KASLR_MODULE_MAX_RANGE   0x80000000ULL  /* 2GB */

/* Direct mapping randomization range (unused hook). */
#define KASLR_DIRECT_MAP_MAX     0x40000000ULL  /* 1GB */

/* ================================================================
 * API
 * ================================================================ */

/*
 * aslr_init: Seed the PRNG from boot entropy (RTC/TSC/PIT/CPUID[/RDRAND]).
 * Must be called early in boot, after the console is usable.
 */
void aslr_init(void);

/*
 * kaslr_init: Reports that kernel ASLR is not applied (see the KASLR note)
 * and re-seeds the PRNG with fresh entropy.  Must be called after aslr_init().
 */
void kaslr_init(void);

/*
 * kaslr_get_slide: returns 0 — no kernel slide is ever applied.
 */
uint64_t kaslr_get_slide(void);

/*
 * kaslr_apply_slide: identity function (no kernel slide exists).
 */
uint64_t kaslr_apply_slide(uint64_t base);

/*
 * aslr_randomize_base: Add a random page-aligned offset to a base address.
 * @base:       Base address to randomize.
 * @max_shift:  Maximum random offset (page granularity).
 */
uint64_t aslr_randomize_base(uint64_t base, uint64_t max_shift);

/*
 * aslr_randomize_stack: Randomize the user stack top (canonical, >=1GiB).
 */
uint64_t aslr_randomize_stack(void);

/*
 * aslr_randomize_mmap: Return a randomized mmap base address.
 */
uint64_t aslr_randomize_mmap(void);

/*
 * chacha20_random_bytes: Fill @len bytes at @out with PRNG output.
 * Interrupt-safe and SMP-safe (internal lock taken with IRQs disabled).
 * Returns 0 on success, -1 on invalid parameters.
 */
int chacha20_random_bytes(uint8_t *out, size_t len);

/*
 * aslr_prng_name: human-readable PRNG name ("ChaCha20 PRNG").
 */
const char *aslr_prng_name(void);

/* ================================================================
 * KASLR symbols kept for API compatibility (all no-ops today)
 * ================================================================ */

/* Kernel text offset.  Always 0: see the KASLR note at the top of aslr.h. */
extern uint64_t kaslr_offset;

/* Apply the kernel text offset (identity while kaslr_offset == 0). */
static inline uint64_t kaslr_apply(uint64_t addr) {
    return addr + kaslr_offset;
}

/* Design hooks: produce random offsets but are not wired into any subsystem. */
uint64_t kaslr_randomize_stack(void);
uint64_t kaslr_randomize_heap(void);
uint64_t kaslr_randomize_module(uint64_t base, uint64_t max_range);

/* Retention hook for a future position-independent kernel (currently logs
 * that relocation is not implemented). */
void kaslr_relocate_kernel(void);

#endif /* ASLR_H */
