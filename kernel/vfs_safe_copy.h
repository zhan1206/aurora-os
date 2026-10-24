/*
 * vfs_safe_copy.h - VFS staging-buffer copy layer
 *
 * Problem: vfs_read()/vfs_write() pass user-space pointers through to
 * filesystem operations.  Some filesystems (ramfs, ext2, fat32, devtmpfs)
 * may directly memcpy to/from user pointers without SMAP protection.
 *
 * Solution: instead of fixing each filesystem individually, this generic
 * layer provides kernel-side staging buffers.  When vfs_read/vfs_write see
 * a user-space pointer, the data is first copied to/from a kernel vfs_iobuf
 * (with STAC/CLAC), and the filesystem operation receives a safe kernel
 * pointer.
 *
 * FIXED (v4.6.0): RPT-§4.1/§9.6 —
 *  - the staging copy now uses the single userspace.h validation policy
 *    (canonical user range >= 1GiB + USER bit in the page tables).  The old
 *    code accepted kernel identity-mapped addresses (physical 0-1GiB shared
 *    into user address spaces), so a process could route kernel heap memory
 *    through the VFS.  No filesystem is ever handed a user pointer.
 *  - the copy is done page by page with the mapping re-validated before each
 *    chunk, shrinking the validate-then-copy (TOCTOU) window to one page and
 *    making an unmapping race fail the copy instead of faulting in kernel
 *    mode.
 *
 * Remaining limitation (documented, not hidden): the kernel has no page
 * pinning mechanism, so a concurrent unmap of the very page being copied can
 * still race the memcpy.  All in-tree unmappers serialise on the task's
 * vma_lock / page-table lock, and the window is now a single page.
 */
#ifndef VFS_SAFE_COPY_H
#define VFS_SAFE_COPY_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "mem.h"
#include "pagetable.h"
#include "include/userspace.h"

/* Default kernel buffer size for VFS safe I/O (one page) */
#define VFS_IOBUF_SIZE  4096

/*
 * vfs_iobuf: A kernel-side staging buffer for safe user-space I/O.
 *
 * Allocated from kernel heap (kmalloc). The filesystem reads/writes
 * into ->data, which is always a valid kernel pointer. The VFS layer
 * handles the stac/clac-protected copy between ->data and the
 * user buffer.
 */
struct vfs_iobuf {
    void   *data;   /* kernel heap buffer */
    size_t  size;   /* allocated size (typically VFS_IOBUF_SIZE) */
};

/*
 * vfs_iobuf_init: Allocate a kernel buffer for safe I/O.
 * Returns 0 on success, -1 on allocation failure.
 */
static inline int vfs_iobuf_init(struct vfs_iobuf *buf, size_t size) {
    if (!buf || size == 0) return -1;
    buf->data = kmalloc(size);
    if (!buf->data) {
        buf->size = 0;
        return -1;
    }
    buf->size = size;
    return 0;
}

/* vfs_iobuf_free: Free the kernel buffer. */
static inline void vfs_iobuf_free(struct vfs_iobuf *buf) {
    if (buf && buf->data) {
        kfree(buf->data);
        buf->data = NULL;
        buf->size = 0;
    }
}

/*
 * vfs_copy_from_user_safe: Copy from user space into the kernel iobuf.
 * Validates the address range and every page mapping, page by page.
 * Returns 0 on success, -1 if the user range is invalid or unmapped.
 */
static inline int vfs_copy_from_user_safe(struct vfs_iobuf *buf,
                                           const void *src, size_t len) {
    if (!buf || !buf->data || !src || len == 0) return -1;
    if (len > buf->size) return -1;
    if (!user_addr_range_ok(src, len)) return -1;

    uint8_t *d = (uint8_t *)buf->data;
    const uint8_t *s = (const uint8_t *)src;
    size_t done = 0;
    while (done < len) {
        uint64_t va = (uint64_t)(uintptr_t)(s + done);
        size_t chunk = (size_t)(0x1000 - (va & 0xFFF));
        if (chunk > len - done) chunk = len - done;
        if (!user_page_present(va & ~0xFFFULL)) return -1;
        stac();
        memcpy(d + done, s + done, chunk);
        clac();
        done += chunk;
    }
    return 0;
}

/*
 * vfs_copy_to_user_safe: Copy from the kernel iobuf to user space.
 * Validates the address range and every page mapping, page by page.
 * Returns 0 on success, -1 if the user range is invalid or unmapped.
 */
static inline int vfs_copy_to_user_safe(void *dst, struct vfs_iobuf *buf,
                                         size_t len) {
    if (!buf || !buf->data || !dst || len == 0) return -1;
    if (len > buf->size) return -1;
    if (!user_addr_range_ok(dst, len)) return -1;

    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)buf->data;
    size_t done = 0;
    while (done < len) {
        uint64_t va = (uint64_t)(uintptr_t)(d + done);
        size_t chunk = (size_t)(0x1000 - (va & 0xFFF));
        if (chunk > len - done) chunk = len - done;
        if (!user_page_present(va & ~0xFFFULL)) return -1;
        stac();
        memcpy(d + done, s + done, chunk);
        clac();
        done += chunk;
    }
    return 0;
}

#endif /* VFS_SAFE_COPY_H */
