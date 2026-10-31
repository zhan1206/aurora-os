/*
 * syscall_entry.c - SYSCALL/SYSRET MSR configuration (FIXED)
 *
 * Fixes:
 *   - Initialize MSR_GS_BASE and MSR_KERNEL_GS_BASE so that swapgs
 *     works correctly. Without this, swapgs in syscall_entry.S and
 *     IRQ handlers would exchange undefined GS bases.
 *     (Report §6.1, issue #1: "swapgs without GS base setup")
 *
 *   - MSR_GS_BASE:      user-space GS base (set to 0 for now).
 *   - MSR_KERNEL_GS_BASE: kernel GS base (set to per-CPU data area,
 *     or 0 for single-core with no per-CPU data).
 *
 *   - Added proper FMASK value: mask IF (bit 9) to disable interrupts
 *     during syscall entry, plus DF (bit 10) for direction flag clear.
 */

#include "include/log.h"
#include <stdint.h>

extern void syscall_entry(void);

static inline void wrmsr(uint32_t msr, uint64_t val) {
    uint32_t low  = (uint32_t)val;
    uint32_t high = (uint32_t)(val >> 32);
    asm volatile ("wrmsr" : : "c"(msr), "a"(low), "d"(high));
}

static inline uint64_t rdmsr(uint32_t msr) {
    uint32_t low, high;
    asm volatile ("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return ((uint64_t)high << 32) | low;
}

/*
 * syscall_init_cpu: per-core SYSCALL/SYSRET MSR setup (no GS bases).
 *
 * FIXED (v4.7.5): these MSRs (EFER, STAR, LSTAR, FMASK) are PER-CPU.  Until
 * now only the BSP ran them.  An AP comes out of INIT-SIPI with EFER.SCE = 0,
 * so the first `syscall` executed by a user task scheduled on an AP raised
 * #UD and the task died with SIGILL (QEMU: "signal: terminating pid=2 on
 * sig=4" immediately after the first user task was placed on CPU 2).
 * ap_entry() now calls this on every AP.
 */
void syscall_init_cpu(void) {
    const uint32_t IA32_EFER  = 0xC0000080;
    const uint32_t IA32_STAR  = 0xC0000081;
    const uint32_t IA32_LSTAR = 0xC0000082;
    const uint32_t IA32_FMASK = 0xC0000084;

    /* 1. Enable SYSCALL/SYSRET (EFER.SCE = bit 0) */
    uint64_t efer = rdmsr(IA32_EFER);
    efer |= 1;  /* SCE */
    wrmsr(IA32_EFER, efer);

    /* 2. LSTAR = syscall entry point */
    wrmsr(IA32_LSTAR, (uint64_t)(uintptr_t)syscall_entry);

    /* 3. STAR: SYSRET base 0x10, SYSCALL CS 0x08 (see syscall_init notes) */
    wrmsr(IA32_STAR, ((uint64_t)0x10 << 48) | ((uint64_t)0x08 << 32));

    /* 4. FMASK: clear IF, DF, TF, AC on entry */
    wrmsr(IA32_FMASK, (1 << 9) | (1 << 10) | (1 << 8) | (1 << 18));
}

void syscall_init(void) {
    const uint32_t IA32_GS_BASE       = 0xC0000101;
    const uint32_t IA32_KERNEL_GS_BASE = 0xC0000102;

    syscall_init_cpu();

    /* 5. Initialize GS bases for swapgs.
     *    MSR_KERNEL_GS_BASE: base address for kernel GS segment.
     *    Set to 0 for now (no per-CPU data yet).
     *    MSR_GS_BASE: user-space GS base (set to 0).
     *
     *    swapgs exchanges these two MSRs, so they must both be initialized.
     *    Without this, swapgs exchanges undefined values → GS points to
     *    invalid memory, causing crashes on any GS-relative access.
     */
    wrmsr(IA32_KERNEL_GS_BASE, 0);
    wrmsr(IA32_GS_BASE, 0);

    log_printf(LOG_LEVEL_INFO, "syscall: MSRs configured (GS bases set)\n");
}
