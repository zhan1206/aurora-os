/*
 * user_copy.c - Exception-table fixup lookup and protected user copy API
 *
 * FIXED (v4.11.0): P2-15 — user-copy TOCTOU.  kernel/include/userspace.h
 * validated a user range page by page (user_page_present()), then memcpy()d
 * each chunk.  A concurrent munmap()/SHM-detach between the validation and
 * the copy made the kernel dereference an unmapped page: a KERNEL-mode
 * not-present #PF, which pf_handler_c() treats as a kernel bug and turns
 * into a panic.  One racing syscall could therefore kill the machine (same
 * failure class as the P0-3/P0-4 user-pointer panics).
 *
 * The copy primitives in arch/x86_64/user_copy.S now carry a Linux-style
 * exception table (__ex_table).  This file
 *   - rebases the table's 32-bit offsets (the kernel is PIE + KASLR, so
 *     absolute addresses in a writable-at-boot table would be wrong),
 *   - exposes user_copy_fault_fixup() for the #PF entry stub, which turns
 *     the fault into "return -EFAULT" instead of panic,
 *   - exposes the ucopy_* C entry points used by userspace.h /
 *     vfs_safe_copy.h,
 *   - runs a boot-time regression test.
 *
 * This is not a stub: a missing mapping really is turned into -EFAULT by
 * resuming the primitive at its fixup label, and the normal (mapped) path
 * copies the data exactly as before.
 */

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "user_copy.h"
#include "pagetable.h"          /* stac()/clac(), map_user_page(), unmap_page() */
#include "include/userspace.h"  /* user_addr_range_ok(), USER_ADDR_MAX */
#include "include/selftest.h"   /* selftest_check() */
#include "include/log.h"
#include "mem.h"                /* alloc_page()/free_page() for the selftest */

/*
 * Exception table layout emitted by arch/x86_64/user_copy.S:
 * two 32-bit offsets relative to __ucopy_base per faulting instruction.
 */
struct uc_ex_entry {
    int32_t fault_off;      /* faulting instruction - __ucopy_base */
    int32_t fixup_off;      /* resume address      - __ucopy_base */
};

extern const char __ucopy_base[];      /* start of the protected primitive block */
extern const char __ucopy_end[];       /* one past it (fixups must be inside) */
extern const char __ex_table_start[];  /* array of struct uc_ex_entry */
extern const char __ex_table_end[];

/* Primitives (arch/x86_64/user_copy.S); callers must have AC set. */
extern int  __ucopy_from_user_asm(void *dst, const void *src, size_t n);
extern int  __ucopy_to_user_asm(void *dst, const void *src, size_t n);
extern long __ustrncpy_from_user_asm(char *dst, const char *src, size_t n);

static inline uint64_t uc_sym(const char *sym) {
    return (uint64_t)(uintptr_t)sym;
}

int user_copy_fault_fixup(uint64_t fault_rip, uint64_t *fixup_rip_out) {
    if (!fixup_rip_out) return 0;

    uint64_t base = uc_sym(__ucopy_base);
    uint64_t end  = uc_sym(__ucopy_end);
    uint64_t tbl  = uc_sym(__ex_table_start);
    uint64_t tble = uc_sym(__ex_table_end);

    if (base == 0 || end <= base || tble <= tbl) return 0;
    if (((tble - tbl) & 7ULL) != 0) return 0;

    uint64_t count = (tble - tbl) >> 3;
    /* Defensive bound: the table has a handful of entries.  A corrupt end
     * symbol must not turn the #PF gate into an unbounded scan. */
    if (count > 4096) return 0;

    const struct uc_ex_entry *ent = (const struct uc_ex_entry *)(uintptr_t)tbl;
    for (uint64_t i = 0; i < count; i++, ent++) {
        uint64_t fault = base + (uint64_t)(int64_t)ent->fault_off;
        if (fault != fault_rip) continue;

        uint64_t fixup = base + (uint64_t)(int64_t)ent->fixup_off;
        /* The resume address must stay inside the primitive block, otherwise
         * a corrupted table would iretq into arbitrary text. */
        if (fixup < base || fixup >= end) return 0;

        *fixup_rip_out = fixup;
        return 1;
    }
    return 0;
}

/*
 * C entry points.  These do the "canonical user range + not the kernel
 * identity map" validation that keeps a kernel address from ever being
 * accepted as a user pointer, then run the protected primitive under
 * STAC/CLAC.  The per-page user_page_present() validation stays in
 * userspace.h (fast, cheap failure) — it is no longer what makes the copy
 * safe, it only avoids taking a fault for the obvious EFAULT case.
 */
int ucopy_from_user(void *dst, const void *src, size_t n) {
    if (!dst || !src) return -1;
    if (!user_addr_range_ok(src, n)) return -1;
    if (n == 0) return 0;

    int rc;
    stac();
    rc = __ucopy_from_user_asm(dst, src, n);
    clac();
    return rc;
}

int ucopy_to_user(void *dst, const void *src, size_t n) {
    if (!dst || !src) return -1;
    if (!user_addr_range_ok(dst, n)) return -1;
    if (n == 0) return 0;

    int rc;
    stac();
    rc = __ucopy_to_user_asm(dst, src, n);
    clac();
    return rc;
}

long ustrncpy_from_user(char *dst, const char *src, size_t n) {
    if (!dst || !src || n == 0) return -1;
    if (!user_addr_range_ok(src, n < 0x1000 ? n : 0x1000)) return -1;

    /* The primitive reads at most n-1 bytes.  A load past the canonical user
     * limit would be a #GP (not a #PF) and cannot be fixed up by the #PF
     * entry, so reject a window that could reach it up front — this mirrors
     * the old per-page range check that did the same. */
    uint64_t start = (uint64_t)(uintptr_t)src;
    if ((uint64_t)n > USER_ADDR_MAX - start + 1ULL) return -1;

    long copied;
    stac();
    copied = __ustrncpy_from_user_asm(dst, src, n);
    clac();
    if (copied < 0) return -1;

    /* Historical userspace.h contract: the return value includes the NUL. */
    return copied + 1;
}

/*
 * ================================================================
 * Boot-time regression test (registered from kernel/selftest.c)
 * ================================================================
 * Three things are checked, all through the real code paths:
 *   1. every __ex_table entry resolves, and lookups of addresses that are
 *      not table keys fail (positive + negative direction);
 *   2. a #PF on a not-present but canonical user address inside a copy
 *      primitive is turned into -EFAULT by the fixup — the machine does not
 *      panic.  This is the exact P2-15 scenario (unmap after validation),
 *      made deterministic by calling the post-validation entry points.
 *   3. a mapped user page still copies correctly in both directions.
 */
int user_copy_fixup_selftest(void) {
    int ok = 1;

    /* ---- 1) exception table shape + lookup direction ---- */
    uint64_t base  = uc_sym(__ucopy_base);
    uint64_t end   = uc_sym(__ucopy_end);
    uint64_t tbl   = uc_sym(__ex_table_start);
    uint64_t tble  = uc_sym(__ex_table_end);
    uint64_t entries = 0;
    uint64_t out = 0;

    if (base == 0 || end <= base || tble <= tbl || ((tble - tbl) & 7ULL) != 0) {
        ok = 0;
    } else {
        entries = (tble - tbl) >> 3;
        const struct uc_ex_entry *ent = (const struct uc_ex_entry *)(uintptr_t)tbl;

        for (uint64_t i = 0; i < entries; i++, ent++) {
            uint64_t fault = base + (uint64_t)(int64_t)ent->fault_off;
            uint64_t fixup = base + (uint64_t)(int64_t)ent->fixup_off;

            if (fault < base || fault >= end || fixup < base || fixup >= end) {
                log_printf(LOG_LEVEL_ERR,
                           "  [P2-15] table entry %llu out of range\n",
                           (unsigned long long)i);
                ok = 0;
                break;
            }
            out = 0;
            if (user_copy_fault_fixup(fault, &out) != 1 || out != fixup) {
                log_printf(LOG_LEVEL_ERR,
                           "  [P2-15] lookup failed for fault=%p\n", (void *)fault);
                ok = 0;
                break;
            }
        }

        /* Negative lookups: an address in the same .text block that is not
         * a protected access, and an unrelated address. */
        if (user_copy_fault_fixup(base, &out) != 0) ok = 0;
        if (user_copy_fault_fixup((uint64_t)(uintptr_t)(void *)&user_copy_fault_fixup,
                                  &out) != 0) ok = 0;
        if (entries > 0) {
            const struct uc_ex_entry *e0 = (const struct uc_ex_entry *)(uintptr_t)tbl;
            uint64_t fault0 = base + (uint64_t)(int64_t)e0->fault_off;
            if (user_copy_fault_fixup(fault0 + 0x1000, &out) != 0) ok = 0;
        }
    }

    /* ---- 2) deterministic not-present #PF -> EFAULT, no panic ---- */
    {
        char kbuf[32];
        memset(kbuf, 0x5A, sizeof(kbuf));

        /* Canonical user addresses (USER_ADDR_MIN < addr <= USER_ADDR_MAX),
         * deliberately not mapped in the kernel address space.  Try a few
         * candidates so the test stays deterministic if something ever maps
         * the first one. */
        static const uint64_t candidates[] = {
            0x00007FFFFFE00000ULL,
            0x00007FFFFF000000ULL,
            0x00007FFFF0000000ULL,
        };
        uint64_t bad = 0;
        for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
            uint64_t a = candidates[i];
            if (!user_addr_range_ok((const void *)(uintptr_t)a, sizeof(kbuf))) continue;
            if (user_page_present(a & ~0xFFFULL)) continue;
            bad = a;
            break;
        }

        if (bad == 0) {
            log_printf(LOG_LEVEL_INFO,
                       "  [INFO] P2-15: no unmapped user scratch address, "
                       "fault-injection skipped\n");
        } else {
            /* ucopy_*() are the post-validation primitives: the copy really
             * executes and really faults.  Without the exception table this
             * would panic in pf_handler_c(). */
            if (ucopy_from_user(kbuf, (const void *)(uintptr_t)bad,
                               sizeof(kbuf)) != -1) {
                log_printf(LOG_LEVEL_ERR, "  [P2-15] unmapped from-user read did not EFAULT\n");
                ok = 0;
            }
            if (ucopy_to_user((void *)(uintptr_t)bad, kbuf,
                              sizeof(kbuf)) != -1) {
                log_printf(LOG_LEVEL_ERR, "  [P2-15] unmapped to-user write did not EFAULT\n");
                ok = 0;
            }
            if (ustrncpy_from_user(kbuf, (const char *)(uintptr_t)bad,
                                   sizeof(kbuf)) != -1) {
                log_printf(LOG_LEVEL_ERR, "  [P2-15] unmapped string copy did not EFAULT\n");
                ok = 0;
            }
        }
    }

    /* ---- 3) a mapped user page still copies correctly ---- */
    {
        void *phys = alloc_page();
        const uint64_t uva = 0x72000000ULL;   /* above 1GiB, unused by other tests */
        /* Map into the CURRENT address space (not necessarily kernel_cr3 at
         * this point): the primitives, user_page_present() and the #PF
         * handler all walk the live CR3, so the test must too. */
        uint64_t cr3;
        asm volatile ("mov %%cr3, %0" : "=r"(cr3));
        cr3 &= 0x000FFFFFFFFFF000ULL;         /* PTE_ADDR_MASK */

        if (!phys) {
            log_printf(LOG_LEVEL_INFO,
                       "  [INFO] P2-15: no page for mapped-copy check\n");
        } else if (user_page_present(uva)) {
            /* Never clobber an existing mapping just to run the test. */
            free_page(phys);
            log_printf(LOG_LEVEL_INFO,
                       "  [INFO] P2-15: scratch VA already mapped, mapped-copy check skipped\n");
        } else if (map_user_page(cr3, uva,
                                 (uint64_t)(uintptr_t)phys, PTE_RW) != 0) {
            free_page(phys);
            log_printf(LOG_LEVEL_INFO,
                       "  [INFO] P2-15: map_user_page failed, mapped-copy check skipped\n");
        } else {
            const char msg[] = "ucopy-p2-15";
            char outbuf[32];

            stac();
            memcpy((void *)(uintptr_t)uva, msg, sizeof(msg));
            clac();

            memset(outbuf, 0, sizeof(outbuf));
            if (ucopy_from_user(outbuf, (const void *)(uintptr_t)uva,
                                sizeof(msg)) != 0 ||
                memcmp(outbuf, msg, sizeof(msg)) != 0) {
                log_printf(LOG_LEVEL_ERR, "  [P2-15] mapped from-user copy mismatch\n");
                ok = 0;
            }

            const char msg2[] = "kernel->user";
            if (ucopy_to_user((void *)(uintptr_t)uva, msg2, sizeof(msg2)) != 0) {
                log_printf(LOG_LEVEL_ERR, "  [P2-15] mapped to-user copy failed\n");
                ok = 0;
            } else {
                stac();
                int same = memcmp((const void *)(uintptr_t)uva, msg2,
                                  sizeof(msg2)) == 0;
                clac();
                if (!same) {
                    log_printf(LOG_LEVEL_ERR, "  [P2-15] mapped to-user data mismatch\n");
                    ok = 0;
                }
            }

            unmap_page(cr3, uva);
            free_page(phys);
        }
    }

    return selftest_check("P2-15: user-copy exception-table fixup "
                          "(kernel #PF -> EFAULT)", ok);
}
