/*
 * stack_protect.c - Stack canary and guard page support
 *
 * Provides:
 *   - __stack_chk_guard: a randomized 64-bit canary placed by GCC
 *     (-fstack-protector-strong) between local variables and the return
 *     address; checked before function return.
 *   - __stack_chk_fail: panic path used when the canary is corrupted.
 *
 * The canary is initialized early in boot by stack_protect_init() from
 * best-effort entropy (TSC delta, RDRAND when present, CPUID, stack and
 * return addresses).  The lowest byte is forced to 0, the classic
 * "terminator canary", so string operations cannot copy it out.
 *
 * PER-TASK CANARY — DELIBERATE LIMITATION (FIXED (v4.6.0): RPT-§5.4):
 * this kernel uses ONE process-wide canary, so a single leak (e.g. through a
 * kernel stack disclosure) weakens the canary of every task.  Per-task
 * canaries as Linux does them require the compiler to load the guard from a
 * per-CPU register (x86-64 uses %gs:offset with
 * -mstack-protector-guard=...), and a switch that updates it at exactly the
 * context-switch point.  With this toolchain configuration GCC reads a
 * GLOBAL symbol, and switching that global during schedule() is unsound:
 * every function already on a kernel stack across the switch (including
 * schedule() itself) saved the old value in its prologue and would report
 * false stack corruption when it resumes and checks the new default.  Doing
 * this safely requires changing the compiler guard model / arch entry code,
 * which is outside this module and would be a boot-path rewrite; it is
 * reported as deferred rather than faked.
 */
#include "stack_protect.h"
#include "include/log.h"
#include <stdint.h>

/* ================================================================
 * Stack canary (global, referenced by GCC-generated code)
 * ================================================================ */

/* Initialised to a non-zero pattern so that if stack_protect_init() is
 * somehow not called, the canary is still non-trivial (not zero).  It is a
 * public constant until init runs, which is why init must run before the
 * first function that has a stack-protected array; main() calls it early. */
uint64_t __stack_chk_guard = 0x9E3779B97F4A7C15ULL;

/* ================================================================
 * Entropy helpers
 * ================================================================ */

static inline uint64_t sp_rdtsc(void) {
    uint32_t lo, hi;
    asm volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static inline uint64_t sp_mix(uint64_t a, uint64_t b) {
    uint64_t r = a ^ b;
    r = (r ^ (r >> 30)) * 0xBF58476D1CE4E5B9ULL;
    r = (r ^ (r >> 27)) * 0x94D049BB133111EBULL;
    return r ^ (r >> 31);
}

/* ================================================================
 * Initialization
 * ================================================================ */

/* FIXED (v4.13.0): AUDIT-P1-1 — with -mstack-protector-guard=global the
 * compiler reads __stack_chk_guard directly; a function that overwrites the
 * guard must not itself be stack-protected (its epilogue would compare the
 * old canary against the newly written guard and panic). */
__attribute__((no_stack_protector))
void stack_protect_init(void) {
    uint64_t tsc0 = sp_rdtsc();

    /* A short dependent loop: the elapsed TSC varies with cache/scheduling
     * state, adding timing entropy to the otherwise predictable boot TSC. */
    uint64_t mixer = tsc0;
    for (int i = 0; i < 32768; i++)
        mixer = sp_mix(mixer + (uint64_t)i, 0x9E3779B97F4A7C15ULL);
    uint64_t tsc1 = sp_rdtsc();

    uint64_t entropy = sp_mix(mixer ^ (tsc1 - tsc0), tsc0);

    /* CPUID: separates CPU models / VM images (constant per boot, but it is
     * not guessable from the TSC alone). */
    {
        uint32_t a, b, c, d;
        a = 1; b = c = d = 0;
        asm volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                      : "0"(a), "2"(c) : "memory");
        entropy = sp_mix(entropy, ((uint64_t)a << 32) | (b ^ c ^ d));
    }

    /* RDRAND when the CPU supports it. */
    {
        uint32_t eax, ebx, ecx, edx;
        eax = 1; ebx = ecx = edx = 0;
        asm volatile ("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                      : "0"(eax), "2"(ecx) : "memory");
        if (ecx & (1 << 30)) {
            uint64_t rnd = 0;
            uint8_t ok = 0;
            asm volatile ("rdrand %0\n\tsetc %1" : "=r"(rnd), "=qm"(ok) : : "cc");
            if (ok) entropy = sp_mix(entropy, rnd);
        }
    }

    /* Addresses: stack location and caller vary with the boot path. */
    entropy = sp_mix(entropy, (uint64_t)(uintptr_t)&entropy);
    entropy = sp_mix(entropy, (uint64_t)(uintptr_t)__builtin_return_address(0));

    uint64_t canary = sp_mix(entropy, 0xDEADBEEFCAFEBABEULL);

    /*
     * FIXED (v4.1.8): Set the lowest byte of the canary to 0x00
     * (terminator canary).  This prevents string operations (strcpy,
     * sprintf, etc.) from reading past the canary and leaking it.
     * The canary check uses XOR, so the null byte is still detected
     * as corruption if the attacker overwrites it.  (L-24)
     */
    canary &= ~0xFFULL;

    /* Ensure the canary is never zero (zero would let a zeroed stack word
     * pass the check). */
    if (canary == 0) canary = 0x9E3779B97F4A7C00ULL;

    __stack_chk_guard = canary;

    log_printf(LOG_LEVEL_INFO,
               "Stack protector: canary initialised (boot entropy, one global canary; per-task canary deferred)\n");
}

/* ================================================================
 * Stack smashing detected
 * ================================================================ */

/* Called by GCC-generated code when a stack buffer overflow corrupts the
 * canary.  The stack may be compromised, so only panic's emergency output is
 * used (no formatting of attacker-influenced data). */
__attribute__((no_stack_protector))
void __stack_chk_fail(void) {
    extern void panic(const char *fmt, ...);
    panic("Stack smashing detected: kernel stack canary corrupted (buffer overflow?)");
    __builtin_unreachable();
}
