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
 *   3. the copy runs page by page with the mapping re-validated before each
 *      chunk, and each chunk is bracketed by STAC/CLAC, so a mapping change
 *      between validation and copy can at worst fail the current chunk
 *      instead of letting the kernel touch an unrelated page.
 *
 * Returns 0 on success, -EFAULT (-1) if any byte is in kernel space or
 * unmapped.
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
 * Copy data from user space to kernel buffer, one page at a time.
 * @dst:  kernel buffer (must be valid kernel memory).
 * @src:  user space pointer (validated).
 * @size: number of bytes to copy.
 * Returns 0 on success, -1 if the range is invalid or unmapped.
 */
static inline int copy_from_user(void *dst, const void *src, size_t size) {
    if (!dst || !src) return -1;
    if (!user_addr_range_ok(src, size)) return -1;
    if (size == 0) return 0;

    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    size_t done = 0;
    while (done < size) {
        uint64_t va = (uint64_t)(uintptr_t)(s + done);
        size_t chunk = (size_t)(0x1000 - (va & 0xFFF));
        if (chunk > size - done) chunk = size - done;
        /* Re-validate the mapping for this page immediately before use. */
        if (!user_page_present(va & ~0xFFFULL)) return -1;
        stac();
        memcpy(d + done, s + done, chunk);
        clac();
        done += chunk;
    }
    return 0;
}

/*
 * Copy data from kernel buffer to user space, one page at a time.
 * @dst:  user space pointer (validated).
 * @src:  kernel buffer.
 * @size: number of bytes to copy.
 * Returns 0 on success, -1 if the range is invalid or unmapped.
 */
static inline int copy_to_user(void *dst, const void *src, size_t size) {
    if (!dst || !src) return -1;
    if (!user_addr_range_ok(dst, size)) return -1;
    if (size == 0) return 0;

    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    size_t done = 0;
    while (done < size) {
        uint64_t va = (uint64_t)(uintptr_t)(d + done);
        size_t chunk = (size_t)(0x1000 - (va & 0xFFF));
        if (chunk > size - done) chunk = size - done;
        if (!user_page_present(va & ~0xFFFULL)) return -1;
        stac();
        memcpy(d + done, s + done, chunk);
        clac();
        done += chunk;
    }
    return 0;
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
 */
static inline int strncpy_from_user(char *dst, const char *src, size_t max) {
    if (!dst || !src || max == 0) return -1;
    if (!user_addr_range_ok(src, max < 0x1000 ? max : 0x1000)) return -1;

    size_t i = 0;
    uint64_t checked_page = ~0ULL;
    while (i < max - 1) {
        uint64_t va = (uint64_t)(uintptr_t)(src + i);
        uint64_t page = va & ~0xFFFULL;
        if (page != checked_page) {
            /* Validate the whole page as user space, then its mapping. */
            if (!user_addr_range_ok((const void *)(uintptr_t)page, 0x1000)) return -1;
            if (!user_page_present(page)) return -1;
            checked_page = page;
        }
        char c;
        stac();
        c = src[i];
        clac();
        dst[i] = c;
        if (c == '\0') return (int)(i + 1);
        i++;
    }
    dst[i] = '\0';
    return (int)(i + 1);
}

#endif /* USERSPACE_H */
