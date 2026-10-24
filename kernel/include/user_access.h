/*
 * user_access.h - Unified user-space access helpers
 *
 * Centralises STAC/CLAC bracketing and address validation for kernel code
 * that touches user pointers.  All copies go through the single validation
 * policy defined in userspace.h (canonical user range, >= 1GiB, USER bit in
 * the page tables) so the three historical variants of "is this a valid user
 * pointer" can no longer disagree.
 *
 * FIXED (v4.6.0): RPT-§4.1/§5.6/§9.6 —
 *  - validate_user_range() had its own copy of the bounds logic and accepted
 *    addresses in the kernel identity region (physical 0-1GiB := virtual
 *    0-1GiB, shared into every address space); it now delegates to
 *    user_addr_range_ok(), which rejects that region for user processes.
 *  - copy_from_user_safe()/copy_to_user_safe() validated only the address
 *    RANGE, not the page mappings: a legal but unmapped address reached
 *    STAC + memcpy and turned into a kernel page fault (panic).  They now
 *    use copy_from_user()/copy_to_user(), which validate every page.
 */
#ifndef USER_ACCESS_H
#define USER_ACCESS_H

/* sparse-style annotation for user-space pointers (annotation only). */
#ifndef __user
#define __user
#endif

#include "../mem.h"        /* FIXED (v4.5.0): BUILD-INCLUDE — mem.h lives one
                            * level above kernel/include/. */
#include "userspace.h"     /* one validation policy for all user copies */

/*
 * user_access_begin / user_access_end: Temporarily allow the kernel to
 * access user-space memory.  Must be paired — every begin() must have
 * a matching end() on every code path.
 */
#define user_access_begin()  stac()
#define user_access_end()    clac()

/*
 * copy_from_user_safe: Copy data from user space into a kernel buffer.
 * Validates the address range AND every page mapping before copying.
 *
 * @dst:  kernel buffer (must be valid kernel memory).
 * @src:  user-space pointer (validated).
 * @len:  number of bytes to copy.
 * Returns 0 on success, -1 if the user range is invalid or unmapped.
 */
static inline int copy_from_user_safe(void *dst, const void __user *src, size_t len) {
    if (len == 0) return 0;
    if (!dst || !src) return -1;
    return copy_from_user(dst, src, len);
}

/*
 * copy_to_user_safe: Copy data from a kernel buffer to user space.
 * Validates the address range AND every page mapping before copying.
 *
 * @dst:  user-space pointer (validated).
 * @src:  kernel buffer.
 * @len:  number of bytes to copy.
 * Returns 0 on success, -1 if the user range is invalid or unmapped.
 */
static inline int copy_to_user_safe(void __user *dst, const void *src, size_t len) {
    if (len == 0) return 0;
    if (!dst || !src) return -1;
    return copy_to_user(dst, src, len);
}

/*
 * validate_user_range: single entry point for callers that only need the
 * address-range decision (NULL/size-0/overflow/identity-region/bounds).
 * Kept as the historical name; the actual policy lives in userspace.h.
 */
static inline int validate_user_range(const void __user *ptr, size_t size) {
    if (!ptr && size > 0) return -1;
    return user_addr_range_ok(ptr, size) ? 0 : -1;
}

static inline int safe_copy_from_user(void *to, const void __user *from, size_t n) {
    if (validate_user_range(from, n) != 0) return -1;
    if (n == 0) return 0;
    return copy_from_user(to, from, n);
}

static inline int safe_copy_to_user(void __user *to, const void *from, size_t n) {
    if (validate_user_range(to, n) != 0) return -1;
    if (n == 0) return 0;
    return copy_to_user(to, from, n);
}

#endif /* USER_ACCESS_H */
