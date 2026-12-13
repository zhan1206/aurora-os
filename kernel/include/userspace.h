/*
 * userspace.h - Safe user/kernel data copy interface
 *
 * Provides copy_from_user / copy_to_user for validated data transfer
 * between user space and kernel space.
 *
 * FIXED (v4.6.0): RPT-§4.1/§9.6 — three layers used to disagree about what
 * a "valid user address" is, and none of them checked the page-table USER
 * bit:
 *   - user_addr_range_ok() only compared against the canonical limit, so a
 *     kernel identity-mapped address (physical 0-1GiB, shared into every
 *     address space without the USER bit) was accepted as a user buffer;
 *     a process could therefore make the kernel copy kernel heap memory
 *     into a file (information leak) or overwrite kernel memory from file
 *     contents (arbitrary kernel write);
 *   - the upper bound was off by one (the last byte of the last legal user
 *     page was rejected);
 *   - the copy itself validated the range once, then memcpy()d a possibly
 *     huge buffer in one go, so anything that changed the mapping in
 *     between (unmap, SysV SHM detach) turned into a kernel #PF.
 *
 * This header now defines one policy, enforced by every entry point:
 *   1. the range must be canonical user space: [1GiB, 0x7FFFFFFFFFFF]
 *      (physical 0-1GiB is the kernel identity map, never user memory);
 *   2. every page of the range must be mapped with the USER bit set in the
 *      current address space (user_page_present());
 *   3. the actual data movement goes through the exception-table protected
 *      primitives in arch/x86_64/user_copy.S (STAC/CLAC bracketed), so a
 *      mapping change between the validation and the copy is no longer a
 *      kernel #PF: the fault is fixed up and the call returns -EFAULT.
 *
 * FIXED (v4.11.0): P2-15 — steps 1+2 alone were still a validate-then-copy
 * TOCTOU: a concurrent munmap() (or SysV SHM detach) of the page being
 * copied made the kernel touch an unmapped page, which is a KERNEL-mode
 * not-present #PF, and pf_handler_c() treats that as a kernel bug and
 * panics — one racing syscall could take the machine down (P0-3/P0-4
 * failure class).  ucopy_from_user()/ucopy_to_user()/ustrncpy_from_user()
 * now have every faulting instruction registered in __ex_table; the #PF
 * entry rewrites RIP to the fixup label and the primitive returns -EFAULT.
 * The per-page validation below is kept only as a cheap fast-fail path for
 * obviously unmapped/foreign pointers; it is no longer what makes the copy
 * safe.
 *
 * Returns 0 on success, -EFAULT (-1) if any byte is in kernel space or
 * unmapped (including a mapping removed during the copy).
 */
#ifndef USERSPACE_H
#define USERSPACE_H

#include <stdint.h>
#include <stddef.h>

/* User address space bounds (canonical lower half) */
#define USER_ADDR_MAX  0x00007FFFFFFFFFFFULL

/*
 * Lowest address a user-space pointer may reference.  Physical 0..1GiB is
 * the kernel's identity mapping; it is shared into every address space
 * without the USER bit and contains the kernel heap, task structures and
 * page tables.  User pointers below this bound are always invalid.
 * (FIXED (v4.6.0): RPT-§4.1 — the kernel self-tests that used to need a
 * below-1GiB scratch page were migrated above 1GiB, so this bound is
 * enforced unconditionally now.)
 */
#define USER_ADDR_MIN  0x0000000040000000ULL   /* 1 GiB */

/* Forward declarations */
#include <string.h>
#include "../pagetable.h"
#include "../user_copy.h"   /* FIXED (v4.11.0): P2-15 — protected ucopy_*() API */

/* Validate that a buffer [addr, addr+size) is entirely in user space.
 * size == 0 is a valid empty range as long as addr is a canonical address;
 * it never dereferences anything. */
static inline int user_addr_range_ok(const void *addr, size_t size) {
    uint64_t start = (uint64_t)(uintptr_t)addr;

    if (size == 0) return start <= USER_ADDR_MAX;

    /* Check for wraparound: start + size must not wrap, and the LAST byte
     * of the range (start + size - 1) must still be a user address. */
    if (size > UINT64_MAX - start) return 0;
    uint64_t end = start + size;          /* one past the last byte */
    if (end - 1 > USER_ADDR_MAX) return 0;

    /* FIXED (v4.6.0): RPT-§4.1 — reject the kernel identity region. */
    if (start < USER_ADDR_MIN) return 0;

    return 1;
}

/*
 * Validate that all pages in the range [addr, addr+size) are mapped as user
 * pages in the current page table.  This prevents kernel panics from
 * copy_from_user/copy_to_user accessing unmapped or kernel-only addresses.
 */
static inline int user_pages_mapped(const void *addr, size_t size) {
    uint64_t page = (uint64_t)(uintptr_t)addr & ~0xFFFULL;
    uint64_t end  = (uint64_t)(uintptr_t)addr + size;
    if (end < page) return 0;    /* overflow */
    for (; page < end; page += 0x1000) {
        if (!user_page_present(page)) return 0;
    }
    return 1;
}

/*
 * Copy data from user space to kernel buffer.
 * @dst:  kernel buffer (must be valid kernel memory).
 * @src:  user space pointer (validated).
 * @size: number of bytes to copy.
 * Returns 0 on success, -1 if the range is invalid or unmapped.
 *
 * FIXED (v4.11.0): P2-15 — the copy runs inside the exception-table
 * protected primitive.  If @src's mapping disappears between the
 * user_pages_mapped() check and the memory access, the #PF is fixed up and
 * ucopy_from_user() returns -1 instead of panicking the kernel.
 */
static inline int copy_from_user(void *dst, const void *src, size_t size) {
    if (!dst || !src) return -1;
    if (!user_addr_range_ok(src, size)) return -1;
    if (size == 0) return 0;

    /* Fast-fail path for pointers that are not user pages at all; this is
     * no longer what makes the copy safe (see the FIXED note above). */
    if (!user_pages_mapped(src, size)) return -1;
    return ucopy_from_user(dst, src, size);
}

/*
 * Copy data from kernel buffer to user space.
 * @dst:  user space pointer (validated).
 * @src:  kernel buffer.
 * @size: number of bytes to copy.
 * Returns 0 on success, -1 if the range is invalid or unmapped.
 *
 * FIXED (v4.11.0): P2-15 — same exception-table protection as
 * copy_from_user(); a write to a page unmapped mid-copy returns -EFAULT.
 */
static inline int copy_to_user(void *dst, const void *src, size_t size) {
    if (!dst || !src) return -1;
    if (!user_addr_range_ok(dst, size)) return -1;
    if (size == 0) return 0;

    if (!user_pages_mapped(dst, size)) return -1;
    return ucopy_to_user(dst, src, size);
}

/*
 * strncpy_from_user: Copy a null-terminated string from user space.
 * @dst:  kernel buffer.
 * @src:  user space string pointer.
 * @max:  maximum bytes to copy (including null terminator).
 * Returns: number of bytes copied (including null), or -EFAULT.
 *
 * FIXED (v4.6.0): RPT-§9.6 — the old code required the WHOLE max-byte range
 * to be mapped even though a short string may end in the first page.  It now
 * validates each page as it walks the string (fail-closed per page), so a
 * string ending before an unmapped page is copied correctly.
 *
 * FIXED (v4.11.0): P2-15 — the string walk now uses the exception-table
 * protected primitive: if a page is unmapped between two characters (or was
 * unmapped after this header's range check) the fault is fixed up and the
 * call returns -1 instead of panicking.  The historical return contract is
 * unchanged: the count INCLUDES the terminating NUL, and a string that does
 * not fit in @max characters is truncated and NUL-terminated.
 */
static inline int strncpy_from_user(char *dst, const char *src, size_t max) {
    if (!dst || !src || max == 0) return -1;
    if (!user_addr_range_ok(src, max < 0x1000 ? max : 0x1000)) return -1;

    long copied = ustrncpy_from_user(dst, src, max);
    return copied < 0 ? -1 : (int)copied;
}

#endif /* USERSPACE_H */
