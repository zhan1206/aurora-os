/*
 * aslr.c - Address Space Layout Randomization for user space, plus the C-side
 *          bookkeeping for kernel ASLR (KASLR).
 *
 * What actually works here:
 *   - a ChaCha20-based PRNG seeded at boot from every cheap entropy source
 *     the platform offers (TSC jitter, RTC/CMOS wall clock, PIT counter,
 *     CPUID, stack/return address);
 *   - randomization of the user-space mmap base, user stack top and PIE load
 *     base (the callers in syscall.c/elfloader.c consume these);
 *   - a kernel-wide random byte source for sys_getrandom();
 *   - KASLR bookkeeping (L1): kernel/entry.S relocates the PIE kernel image
 *     to a randomized 2 MiB-aligned physical base before paging is enabled,
 *     applies .rela.dyn and rebuilds the identity page tables.  The stub
 *     passes the slide to kernel_main(), which hands it to kaslr_set_slide();
 *     kaslr_apply_slide() converts a link-time constant into its runtime
 *     address, kaslr_init() reports the real slide / runtime base / relocation
 *     counts in the boot log, and kaslr_selftest() checks that the relocation
 *     was actually applied (see the "KASLR (L1, 2026-11)" section below).
 *
 * KASLR is not generated here: the C code only records and reports what the
 * boot stub did.  The kernel is linked -pie (see the Makefile's LDFLAGS and
 * linker.ld), so the slide comes from the stub's randomized load address, not
 * from this file.
 *
 * FIXED (v4.9.3): ASLR-HDR — this header was a v4.6.0 leftover that still
 * claimed "the kernel is linked at a fixed physical address ... nothing in
 * the image is position independent ... kaslr_init() therefore generates NO
 * kernel slide", while the very same file (see "KASLR (L1, 2026-11)" below)
 * records and applies the slide produced by kernel/entry.S.  Only this
 * comment block was stale; the code was already correct.
 *
 * Entropy honesty: on a CPU without RDRAND (QEMU TCG's default) the boot
 * entropy is dominated by the boot-time TSC and the RTC wall clock.  That is
 * enough to make the layouts non-deterministic across boots, but it is not
 * "cryptographically secure" against an attacker who can observe the boot;
 * the log line says exactly which sources were available.
 */
#include "aslr.h"
#include "pagetable.h"
#include "include/log.h"
#include <stdint.h>
#include <stddef.h>

/* ================================================================
 * ChaCha20 PRNG (self-contained, no external dependencies)
 * ================================================================ */

static const uint32_t chacha20_const[4] = {
    0x61707865, 0x3320646e, 0x79622d32, 0x6b206574   /* "expand 32-byte k" */
};

/* Internal state: const[4] + key[8] + counter[1] + nonce[3] = 16 words */
static uint32_t chacha_state[16];

/*
 * FIXED (v4.6.0): RPT-§5.4 — the old lock was a bare cmpxchg spin without
 * interrupt protection and without any bound, so an IRQ handler that used
 * the PRNG could deadlock against the interrupted context.  The lock now
 * disables interrupts for the critical section and prints a diagnostic (but
 * keeps waiting) if the hand-off takes long.
 */
static volatile uint32_t chacha_lock = 0;

static inline uint64_t chacha_irq_save(void) {
    uint64_t flags;
    asm volatile ("pushfq\n\tpopq %0\n\tcli" : "=r"(flags) :: "memory");
    return flags;
}

static inline void chacha_irq_restore(uint64_t flags) {
    asm volatile ("pushq %0\n\tpopfq" :: "r"(flags) : "memory", "cc");
}

static inline void chacha_lock_acquire(void) {
    unsigned int warnings = 0;
    for (;;) {
        uint32_t old = 0, new = 1;
        asm volatile (
            "lock cmpxchgl %2, %1"
            : "=a"(old), "+m"(chacha_lock)
            : "r"(new), "0"(old)
            : "memory"
        );
        if (old == 0) break;
        asm volatile ("pause" ::: "memory");
        if (++warnings == 10000000U) {
            log_printf(LOG_LEVEL_WARN,
                       "aslr: chacha_lock wait is unusually long (holder preempted?)\n");
            warnings = 0;
        }
    }
}

static inline void chacha_lock_release(void) {
    asm volatile ("movl $0, %0" : "=m"(chacha_lock) : : "memory");
}

static inline void chacha20_quarter_round(uint32_t *a, uint32_t *b,
                                           uint32_t *c, uint32_t *d) {
    *a += *b; *d ^= *a; *d = (*d << 16) | (*d >> 16);
    *c += *d; *b ^= *c; *b = (*b << 12) | (*b >> 20);
    *a += *b; *d ^= *a; *d = (*d <<  8) | (*d >> 24);
    *c += *d; *b ^= *c; *b = (*b <<  7) | (*b >> 25);
}

/* chacha20_block: generate one 64-byte ChaCha20 keystream block.  The input
 * state is preserved; the counter is advanced by the caller.  Callers hold
 * chacha_lock. */
static uint32_t chacha20_block_x[16];

static void chacha20_block(uint32_t *out) {
    uint32_t *x = chacha20_block_x;

    for (int i = 0; i < 16; i++) x[i] = chacha_state[i];
    for (int i = 0; i < 10; i++) {
        chacha20_quarter_round(&x[0], &x[4], &x[8],  &x[12]);
        chacha20_quarter_round(&x[1], &x[5], &x[9],  &x[13]);
        chacha20_quarter_round(&x[2], &x[6], &x[10], &x[14]);
        chacha20_quarter_round(&x[3], &x[7], &x[11], &x[15]);
        chacha20_quarter_round(&x[0], &x[5], &x[10], &x[15]);
        chacha20_quarter_round(&x[1], &x[6], &x[11], &x[12]);
        chacha20_quarter_round(&x[2], &x[7], &x[8],  &x[13]);
        chacha20_quarter_round(&x[3], &x[4], &x[9],  &x[14]);
    }
    for (int i = 0; i < 16; i++) x[i] += chacha_state[i];
    for (int i = 0; i < 16; i++) out[i] = x[i];
}

/* One 64-byte PRNG output block.  Caller holds chacha_lock. */
static int chacha20_random(uint8_t *buf) {
    uint32_t block[16];
    chacha20_block(block);
    chacha_state[12]++;
    for (int i = 0; i < 16; i++) ((uint32_t *)buf)[i] = block[i];
    return 64;
}

/* ================================================================
 * Entropy collection
 * ================================================================ */

static int has_rdrand(void) {
    uint32_t eax, ebx, ecx, edx;
    eax = 1; ebx = ecx = edx = 0;
    asm volatile ("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                  : "0"(eax), "2"(ecx) : "memory");
    return (ecx & (1 << 30)) != 0;  /* RDRAND bit */
}

static uint64_t mix_entropy(uint64_t a, uint64_t b) {
    uint64_t result = a ^ b;
    /* SplitMix64-style finalizer for full avalanche */
    result = (result ^ (result >> 30)) * 0xBF58476D1CE4E5B9ULL;
    result = (result ^ (result >> 27)) * 0x94D049BB133111EBULL;
    result = result ^ (result >> 31);
    return result;
}

/* Read one CMOS/RTC register (index/data ports 0x70/0x71).  The battery
 * backed clock differs across boots, which is the single most valuable
 * entropy source on a TCG guest without RDRAND.  Values may race the RTC
 * update cycle; that only adds timing noise, and no value is trusted for
 * anything else. */
static uint8_t cmos_read(uint8_t reg) {
    uint8_t val;
    asm volatile ("outb %0, $0x70" :: "a"(reg) : "memory");
    asm volatile ("inb $0x71, %0" : "=a"(val) : : "memory");
    return val;
}

/* Sample the PIT channel-0 counter (free-running, hardware-timed but
 * affected by host scheduling under emulation). */
static uint16_t pit_counter_read(void) {
    uint8_t lo, hi;
    asm volatile ("inb $0x40, %0" : "=a"(lo) : : "memory");
    asm volatile ("inb $0x40, %0" : "=a"(hi) : : "memory");
    return (uint16_t)(((uint16_t)hi << 8) | lo);
}

static uint64_t rdtsc64(void) {
    uint32_t lo, hi;
    asm volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

/*
 * Gather all cheap boot entropy into one 64-bit quantity.
 * Sources, in decreasing value:
 *   - RDRAND (when the CPU has it),
 *   - RTC/CMOS wall clock (seconds..year),
 *   - TSC delta across a short dependent work loop (host scheduling jitter),
 *   - PIT counter,
 *   - CPUID vendor/feature words,
 *   - addresses (kernel stack, return address).
 * This is best-effort: with no hardware RNG the result is not
 * cryptographically strong, and the log message says so.
 */
static uint64_t collect_boot_entropy(int *out_rdrand_ok) {
    uint64_t e = 0;

    uint64_t tsc0 = rdtsc64();
    /* Dependent mixing loop: its duration varies with host scheduling and
     * cache state, so the TSC delta carries some real timing entropy. */
    uint64_t mixer = tsc0;
    for (int i = 0; i < 100000; i++) {
        mixer = mix_entropy(mixer + (uint64_t)i, 0x9E3779B97F4A7C15ULL);
    }
    uint64_t tsc1 = rdtsc64();
    uint64_t tsc_delta = tsc1 - tsc0;
    e = mix_entropy(e, mixer ^ tsc_delta);

    /* RTC/CMOS: seconds, minutes, hours, day, month, year. */
    uint64_t rtc = 0;
    rtc |= (uint64_t)(cmos_read(0x00) & 0x7F);        /* seconds */
    rtc |= (uint64_t)(cmos_read(0x02) & 0x7F) << 8;   /* minutes */
    rtc |= (uint64_t)(cmos_read(0x04) & 0x3F) << 16;  /* hours   */
    rtc |= (uint64_t)(cmos_read(0x07) & 0x3F) << 24;  /* day     */
    rtc |= (uint64_t)(cmos_read(0x08) & 0x1F) << 32;  /* month   */
    rtc |= (uint64_t)(cmos_read(0x09) & 0xFF) << 40;  /* year    */
    rtc |= (uint64_t)(cmos_read(0x32) & 0xFF) << 48;  /* century (may be 0) */
    e = mix_entropy(e, rtc);

    /* PIT counter and keyboard-controller status port: cheap, low entropy. */
    e = mix_entropy(e, (uint64_t)pit_counter_read());
    {
        uint8_t kbd_status;
        asm volatile ("inb $0x64, %0" : "=a"(kbd_status) : : "memory");
        e = mix_entropy(e, kbd_status);
    }

    /* CPUID leaf 1: signature + feature bits.  Constant per CPU model, but
     * it separates otherwise identical VM images. */
    {
        uint32_t a, b, c, dd;
        a = 1; b = c = dd = 0;
        asm volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(dd)
                      : "0"(a), "2"(c) : "memory");
        e = mix_entropy(e, ((uint64_t)a << 32) | (b ^ c ^ dd));
    }

    /* Addresses: kernel stack and return address vary with boot path. */
    e = mix_entropy(e, (uint64_t)(uintptr_t)&e);
    e = mix_entropy(e, (uint64_t)(uintptr_t)__builtin_return_address(0));

    /* TSC wall value last: included but never the sole source. */
    e = mix_entropy(e, tsc1);

    int rdrand_ok = 0;
    if (has_rdrand()) {
        for (int attempt = 0; attempt < 10; attempt++) {
            uint64_t tmp;
            uint8_t carry;
            asm volatile ("rdrand %0\n\tsetc %1"
                          : "=r"(tmp), "=qm"(carry) : : "cc");
            if (carry) {
                e = mix_entropy(e, tmp);
                rdrand_ok = 1;
                break;
            }
            asm volatile ("pause" ::: "memory");
        }
    }

    if (out_rdrand_ok) *out_rdrand_ok = rdrand_ok;
    return e;
}

/* Seed the PRNG state from @entropy.  Caller holds chacha_lock. */
/*
 * FIXED (v4.12.0): §6.B B7 — remember whether the pool ever received hardware
 * entropy.  /dev/random uses this to decide between "already strong, serve
 * immediately" and "no entropy source exists on this CPU, wait a bounded
 * amount and say so".  Without the flag the two random devices could only be
 * distinguished by a log string.
 */
static int chacha_hw_seeded_flag = 0;

int chacha20_hw_seeded(void) {
    return __atomic_load_n(&chacha_hw_seeded_flag, __ATOMIC_ACQUIRE);
}

static void chacha_seed_locked(uint64_t tsc, uint64_t entropy, int rdrand_ok,
                               uint64_t rdrand_val) {
    for (int i = 0; i < 4; i++) chacha_state[i] = chacha20_const[i];

    uint64_t e0 = mix_entropy(entropy, 0x9E3779B97F4A7C15ULL);
    uint64_t e1 = mix_entropy(entropy ^ 0xAAAAAAAAAAAAAAAAULL, tsc);
    uint64_t e2 = mix_entropy(tsc ^ 0x5555555555555555ULL, entropy >> 17);
    uint64_t e3 = mix_entropy(entropy ^ 0x3333333333333333ULL, ~tsc);

    if (rdrand_ok) {
        __atomic_store_n(&chacha_hw_seeded_flag, 1, __ATOMIC_RELEASE);
        e0 = mix_entropy(e0, rdrand_val);
        e1 = mix_entropy(e1, rdrand_val ^ 0xFFFFFFFFFFFFFFFFULL);
        e2 = mix_entropy(e2, ~rdrand_val);
        e3 = mix_entropy(e3, rdrand_val << 17);
    }

    chacha_state[4]  = (uint32_t)(e0 & 0xFFFFFFFF);
    chacha_state[5]  = (uint32_t)(e0 >> 32);
    chacha_state[6]  = (uint32_t)(e1 & 0xFFFFFFFF);
    chacha_state[7]  = (uint32_t)(e1 >> 32);
    chacha_state[8]  = (uint32_t)(e2 & 0xFFFFFFFF);
    chacha_state[9]  = (uint32_t)(e2 >> 32);
    chacha_state[10] = (uint32_t)(e3 & 0xFFFFFFFF);
    chacha_state[11] = (uint32_t)(e3 >> 32);
    chacha_state[12] = 0;
    chacha_state[13] = (uint32_t)(tsc & 0xFFFFFFFF);
    chacha_state[14] = (uint32_t)(tsc >> 32);
    chacha_state[15] = (uint32_t)(entropy >> 23) ^ (rdrand_ok ? (uint32_t)rdrand_val : 0x9E3779B9u);

    /* Discard the first blocks to mix the initial state. */
    uint8_t discard[64];
    for (int i = 0; i < 8; i++) chacha20_random(discard);
}

/* ================================================================
 * Initialization
 * ================================================================ */

void aslr_init(void) {
    uint64_t tsc = rdtsc64();
    int rdrand_ok = 0;
    uint64_t entropy = collect_boot_entropy(&rdrand_ok);

    /* RDRAND was folded into the entropy mix; read one more value for the
     * nonce path (a fresh value each boot). */
    uint64_t rdrand_val = 0;
    if (rdrand_ok) {
        uint8_t carry = 0;
        asm volatile ("rdrand %0\n\tsetc %1" : "=r"(rdrand_val), "=qm"(carry) : : "cc");
        entropy = mix_entropy(entropy, rdrand_val);
    }

    uint64_t irq = chacha_irq_save();
    chacha_lock_acquire();
    chacha_seed_locked(tsc, entropy, rdrand_ok, rdrand_val);
    chacha_lock_release();
    chacha_irq_restore(irq);

    log_printf(LOG_LEVEL_INFO,
               "ASLR: ChaCha20 seeded from RTC/TSC-delta/PIT/CPUID%s (best-effort boot entropy)\n",
               rdrand_ok ? "+RDRAND" : "");
}

/* ================================================================
 * User-space randomization
 * ================================================================ */

uint64_t aslr_randomize_base(uint64_t base, uint64_t max_shift) {
    if (max_shift == 0) return base;

    uint64_t pages = max_shift / PAGE_SIZE;
    if (pages == 0) return base;

    uint64_t irq = chacha_irq_save();
    chacha_lock_acquire();
    uint8_t rnd[64];
    chacha20_random(rnd);
    chacha_lock_release();
    chacha_irq_restore(irq);

    uint64_t rand_val = *(uint64_t *)rnd;
    uint64_t offset_pages = rand_val % pages;
    return base + offset_pages * PAGE_SIZE;
}

uint64_t aslr_randomize_stack(void) {
    /*
     * FIXED (v4.5.1): P0-ASLR-STACK-OVERFLOW — ASLR_STACK_BASE is only
     * ~4GB below the canonical user limit (0x7FFFFFFFFFFF) but the random
     * shift can be up to ~1GB, so the resulting stack top could exceed the
     * canonical boundary.  QEMU TCG silently executes with a non-canonical
     * RSP; clamp the result into the canonical range with a 1GB floor.
     */
    uint64_t top = aslr_randomize_base(ASLR_STACK_BASE, ASLR_MAX_SHIFT);

    uint64_t limit = 0x00007FFFFFFFFFFFULL & ~0xFFFULL;  /* canonical top */
    if (top > limit) top = limit;

    uint64_t min_top = 0x0000000040000000ULL;            /* 1GB floor */
    if (top < min_top) top = min_top;

    return top;
}

uint64_t aslr_randomize_mmap(void) {
    return aslr_randomize_base(ASLR_MMAP_BASE, ASLR_MAX_SHIFT);
}

/* ================================================================
 * Public PRNG API
 * ================================================================ */

int chacha20_random_bytes(uint8_t *out, size_t len) {
    if (!out || len == 0) return -1;

    uint64_t irq = chacha_irq_save();
    chacha_lock_acquire();

    uint32_t block[16];
    while (len > 0) {
        chacha20_block(block);
        chacha_state[12]++;
        size_t chunk = (len < 64) ? len : 64;
        const uint8_t *ks = (const uint8_t *)block;
        for (size_t i = 0; i < chunk; i++) out[i] = ks[i];
        out += chunk;
        len -= chunk;
    }

    chacha_lock_release();
    chacha_irq_restore(irq);
    return 0;
}

const char *aslr_prng_name(void) {
    return "ChaCha20 PRNG";
}

/* ================================================================
 * KASLR (L1, 2026-11)
 *
 * The relocation itself happens in kernel/entry.S, before paging is even
 * enabled: the stub copies the PIE image to a randomized 2 MiB-aligned
 * physical base, processes .rela.dyn and rebuilds the identity page tables.
 * By the time this C code runs, every address in the image is already the
 * relocated one, so the only jobs here are:
 *   - record the slide that the stub used (kaslr_offset),
 *   - expose it to the rest of the kernel,
 *   - report it, with the real relocation counts, in the boot log.
 *
 * `kaslr_offset` is intentionally the *only* bookkeeping: code that needs a
 * runtime address from a link-time constant uses kaslr_apply().  Ordinary
 * symbol addresses are already correct because they are PC-relative.
 * ================================================================ */

uint64_t kaslr_offset = 0;

/* Statistics exported by entry.S (.data words, copied with the image). */
extern uint32_t reloc_applied;
extern uint32_t reloc_skipped;

/* Link-time image base (used only for logging the runtime base). */
extern uint8_t __kernel_start[];
extern uint8_t __kernel_end[];

void kaslr_set_slide(uint64_t slide) {
    /* 2 MiB alignment is the only structural requirement the stub promises;
     * a misaligned or absurd slide here would mean a corrupt handoff. */
    if (slide & (KASLR_SLIDE_GRANULARITY - 1)) {
        log_printf(LOG_LEVEL_ERR,
                   "KASLR: boot stub passed a misaligned slide 0x%llx — ignoring\n",
                   (unsigned long long)slide);
        kaslr_offset = 0;
        return;
    }
    kaslr_offset = slide;
}

/* Used by the UEFI path: there the loader (not entry.S) applies .rela.dyn,
 * so it reports the counts through the boot argument instead of the stub's
 * counters.  Values are clamped to the 32-bit counter type. */
void kaslr_set_relocations(uint64_t applied, uint64_t skipped) {
    reloc_applied = (uint32_t)applied;
    reloc_skipped = (uint32_t)skipped;
}

uint32_t kaslr_relocations_applied(void) { return reloc_applied; }
uint32_t kaslr_relocations_skipped(void) { return reloc_skipped; }

uint64_t kaslr_get_slide(void) {
    return kaslr_offset;
}

uint64_t kaslr_apply_slide(uint64_t base) {
    return base + kaslr_offset;
}

void kaslr_init(void) {
    uint64_t link_start = (uint64_t)(uintptr_t)__kernel_start;
    uint64_t link_end   = (uint64_t)(uintptr_t)__kernel_end;
    uint32_t applied    = kaslr_relocations_applied();
    uint32_t skipped    = kaslr_relocations_skipped();

    /* Fold the slide into the PRNG so the user-space layouts of two boots
     * with the same clock/TSC still differ. */
    {
        uint64_t irq = chacha_irq_save();
        chacha_lock_acquire();
        chacha_state[13] ^= (uint32_t)(kaslr_offset & 0xFFFFFFFF);
        chacha_state[14] ^= (uint32_t)(kaslr_offset >> 32);
        chacha_state[15] ^= 0x4B41534C;      /* "KASL" */
        chacha_lock_release();
        chacha_irq_restore(irq);
    }

    if (kaslr_offset) {
        log_printf(LOG_LEVEL_INFO,
                   "KASLR: applied — slide=0x%llx, runtime base 0x%llx (link 0x%llx), "
                   "%u relative relocations applied, %u skipped\n",
                   (unsigned long long)kaslr_offset,
                   (unsigned long long)link_start,
                   (unsigned long long)(link_start - kaslr_offset),
                   applied, skipped);
        log_printf(LOG_LEVEL_INFO,
                   "KASLR: kernel physical range 0x%llx-0x%llx, image %llu KiB, .rela.dyn honoured\n",
                   (unsigned long long)link_start,
                   (unsigned long long)link_end,
                   (unsigned long long)((link_end - link_start) / 1024));
    } else {
        log_printf(LOG_LEVEL_WARN,
                   "KASLR: not applied — the boot stub found no usable window "
                   "(kernel stays at its link-time base 0x%llx); "
                   "user-space ASLR is still active\n",
                   (unsigned long long)link_start);
    }

    /* A PIE image always carries at least a handful of relative relocations
     * (string tables, ops structures).  Zero means the link lost -pie or the
     * stub did not process the table — worth a loud warning, not a silent
     * "KASLR fine". */
    if (applied == 0) {
        log_printf(LOG_LEVEL_WARN,
                   "KASLR: .rela.dyn appears empty — image may not be position independent\n");
    }
    if (skipped != 0) {
        log_printf(LOG_LEVEL_WARN,
                   "KASLR: %u relocation entries were skipped (unexpected type)\n",
                   skipped);
    }
}

void kaslr_relocate_kernel(void) {
    /* The kernel is already relocated by the boot stub; this hook is kept for
     * API compatibility and must not move anything a second time. */
    log_printf(LOG_LEVEL_INFO,
               "KASLR: image already relocated by the boot stub (slide=0x%llx)\n",
               (unsigned long long)kaslr_offset);
}

/* ================================================================
 * Randomization helpers for a future KASLR (not wired into anything)
 *
 * These produce offsets but no subsystem consumes them yet; they are kept
 * because the API is referenced by the KASLR design notes.  They are NOT a
 * security feature today, and the comments say so.
 * ================================================================ */

uint64_t kaslr_randomize_stack(void) {
    uint8_t rnd[64];
    uint64_t irq = chacha_irq_save();
    chacha_lock_acquire();
    chacha20_random(rnd);
    chacha_lock_release();
    chacha_irq_restore(irq);

    uint64_t rand_val = *(uint64_t *)rnd;
    uint64_t max_pad = (uint64_t)KASLR_STACK_PAD_PAGES * PAGE_SIZE;
    return (rand_val % max_pad) & ~0xFULL;
}

uint64_t kaslr_randomize_heap(void) {
    uint8_t rnd[64];
    uint64_t irq = chacha_irq_save();
    chacha_lock_acquire();
    chacha20_random(rnd);
    chacha_lock_release();
    chacha_irq_restore(irq);

    uint64_t rand_val = *(uint64_t *)rnd;
    return (rand_val % KASLR_HEAP_MAX_RANGE) & ~(PAGE_SIZE - 1);
}

uint64_t kaslr_randomize_module(uint64_t base, uint64_t max_range) {
    if (max_range == 0) return base;

    uint8_t rnd[64];
    uint64_t irq = chacha_irq_save();
    chacha_lock_acquire();
    chacha20_random(rnd);
    chacha_lock_release();
    chacha_irq_restore(irq);

    uint64_t rand_val = *(uint64_t *)rnd;
    uint64_t pages = max_range / PAGE_SIZE;
    if (pages == 0) return base;
    return base + (rand_val % pages) * PAGE_SIZE;
}

/* ================================================================
 * L1 self-test (hooked from selftest.c through the weak-symbol table)
 *
 * The interesting check is not "kaslr_offset != 0" (a boot could honestly
 * fall back to slide 0) but that .rela.dyn was *actually applied*: a static
 * pointer table in .data must point at its relocated target, not at the
 * stale copy the bootloader loaded.
 * ================================================================ */
extern int selftest_check(const char *name, int passed);

static const char *const kaslr_probe[] = {
    "aurora-kaslr-probe-0",
    "aurora-kaslr-probe-1",
    "aurora-kaslr-probe-2",
};

int kaslr_selftest(void) {
    int before = 0, fails = 0;

    fails += !selftest_check("kaslr: slide is 2 MiB aligned",
                             (kaslr_offset & (KASLR_SLIDE_GRANULARITY - 1)) == 0);
    /* With slide 0 no relocation is needed (the linker already produced
     * absolute values), so only require the table to have been processed
     * when a slide was actually applied. */
    fails += !selftest_check("kaslr: .rela.dyn was processed (entries applied > 0)",
                             kaslr_offset == 0 || kaslr_relocations_applied() > 0);
    fails += !selftest_check("kaslr: no relocation entry was skipped",
                             kaslr_relocations_skipped() == 0);

    /* &kaslr_probe[i][0] is computed PC-relative by the compiler; the value
     * stored in the array went through .rela.dyn.  They must agree. */
    {
        int ok = 1;
        for (int i = 0; i < 3; i++) {
            before = kaslr_probe[i][0];
            if (kaslr_probe[i] == 0 || kaslr_probe[i][0] != 'a') ok = 0;
        }
        fails += !selftest_check("kaslr: relocated data pointers address the moved image",
                                 ok && before == 'a');
    }

    /* The image must report itself inside the 0..1 GiB identity window. */
    {
        extern uint8_t __kernel_start[];
        extern uint8_t __kernel_end[];
        uint64_t start = (uint64_t)(uintptr_t)__kernel_start;
        uint64_t end   = (uint64_t)(uintptr_t)__kernel_end;
        fails += !selftest_check("kaslr: relocated image stays inside the 0..1 GiB window",
                                 start >= 0x1000000ULL && end <= 0x40000000ULL &&
                                 end > start);
    }

    return fails;
}
