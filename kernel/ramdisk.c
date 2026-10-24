/*
 * ramdisk.c - In-memory block device for testing filesystems
 *
 * Provides a simple RAM-backed block device that can be used
 * to test ext2 or other filesystems without real hardware.
 *
 * Default size: 1 MiB
 * Block size: 512 bytes
 *
 * FIXED (v4.6.0): RPT-§10.2 — the old driver always used one static 1 MiB
 * buffer and the fixed name "ramdisk0", so a second ramdisk_init() silently
 * shared (and corrupted) the first device's data and registered a duplicate
 * name.  Each instance now gets its own buddy allocation (with the static
 * buffer kept as a fallback for the first instance), a unique name
 * ("ramdisk0", "ramdisk1", ...) and proper cleanup on registration failure.
 */
#include "block_dev.h"
#include "include/log.h"
#include "mem.h"
#include <string.h>

#define RAMDISK_MAX_BYTES  (1024 * 1024)   /* 1 MiB per ramdisk */

struct ramdisk_priv {
    uint8_t *data;       /* memory buffer */
    uint64_t size;       /* total size in bytes */
    int      owns_mem;   /* 1 if data came from alloc_pages() */
    uint32_t mem_order;  /* order used for alloc_pages/free_pages */
};

/* Static fallback buffer for the first ramdisk — avoids relying on a 1 MiB
 * contiguous buddy block this early in boot (and matches the historical
 * behaviour).  Later instances must allocate their own memory. */
static uint8_t ramdisk_buffer[RAMDISK_MAX_BYTES] __attribute__((aligned(4096)));
static int ramdisk_instances = 0;

/* FIXED (v4.4.4): P2-12 — Block device: use bdev->priv instead of
 * global singletons.  Each ramdisk accesses its ramdisk_priv through
 * the block_device's priv field, enabling multiple ramdisk instances. */

static int ramdisk_read(struct block_device *bdev, void *buf, uint64_t sector, int count) {
    struct ramdisk_priv *priv = (struct ramdisk_priv *)bdev->priv;
    if (!priv) return -1;
    if (!buf) return -1;
    if (count <= 0) return -1;

    uint64_t byte_offset = sector * bdev->block_size;
    uint64_t byte_count  = (uint64_t)count * bdev->block_size;

    if (byte_offset + byte_count > priv->size) return -1;
    if (byte_offset + byte_count < byte_offset) return -1;  /* overflow check */

    memcpy(buf, priv->data + byte_offset, (size_t)byte_count);
    return 0;
}

static int ramdisk_write(struct block_device *bdev, const void *buf, uint64_t sector, int count) {
    struct ramdisk_priv *priv = (struct ramdisk_priv *)bdev->priv;
    if (!priv) return -1;
    if (!buf) return -1;
    if (count <= 0) return -1;

    uint64_t byte_offset = sector * bdev->block_size;
    uint64_t byte_count  = (uint64_t)count * bdev->block_size;

    if (byte_offset + byte_count > priv->size) return -1;
    if (byte_offset + byte_count < byte_offset) return -1;  /* overflow check */

    memcpy(priv->data + byte_offset, buf, (size_t)byte_count);
    return 0;
}

/* Order needed to hold `size` bytes contiguously (MAX_ORDER+1 if too large). */
static uint32_t ramdisk_order_for(size_t size) {
    uint32_t order = 0;
    while (order <= (uint32_t)MAX_ORDER &&
           ((uint64_t)PAGE_SIZE << order) < (uint64_t)size) {
        order++;
    }
    return (order <= (uint32_t)MAX_ORDER) ? order : ((uint32_t)MAX_ORDER + 1);
}

/* Format "ramdisk<N>" without snprintf. */
static void ramdisk_format_name(char *dst, size_t cap, int idx) {
    const char *prefix = "ramdisk";
    size_t p = 0;
    while (prefix[p] && p + 1 < cap) {
        dst[p] = prefix[p];
        p++;
    }
    char digits[12];
    int dn = 0;
    if (idx == 0) digits[dn++] = '0';
    while (idx > 0 && dn < (int)sizeof(digits)) {
        digits[dn++] = (char)('0' + (idx % 10));
        idx /= 10;
    }
    for (int i = dn - 1; i >= 0 && p + 1 < cap; i--) dst[p++] = digits[i];
    dst[p] = '\0';
}

/*
 * ramdisk_init: Create and register a RAM disk.
 * @size_mb: size in megabytes (0 = default 1 MiB)
 * Returns 0 on success, negative on error.
 */
int ramdisk_init(uint64_t size_mb) {
    struct block_device *bdev = (struct block_device *)kmalloc(sizeof(*bdev));
    if (!bdev) {
        log_printf(LOG_LEVEL_ERR, "ramdisk: failed to allocate bdev\n");
        return -1;
    }
    memset(bdev, 0, sizeof(*bdev));

    struct ramdisk_priv *priv = (struct ramdisk_priv *)kmalloc(sizeof(*priv));
    if (!priv) {
        log_printf(LOG_LEVEL_ERR, "ramdisk: failed to allocate priv\n");
        kfree(bdev);
        return -1;
    }
    memset(priv, 0, sizeof(*priv));

    /* Clamp before multiplying so a huge size_mb cannot overflow. */
    uint64_t size = RAMDISK_MAX_BYTES;
    if (size_mb > 0) {
        if (size_mb >= (uint64_t)(RAMDISK_MAX_BYTES / (1024 * 1024))) {
            size = RAMDISK_MAX_BYTES;
        } else {
            size = size_mb * 1024 * 1024;
        }
    }

    /* Prefer a private, per-instance allocation. */
    uint32_t order = ramdisk_order_for((size_t)size);
    uint8_t *mem = NULL;
    int owns_mem = 0;
    if (order <= (uint32_t)MAX_ORDER) {
        mem = (uint8_t *)alloc_pages(order);
        if (mem) {
            owns_mem = 1;
            memset(mem, 0, (size_t)size);   /* alloc_pages does not zero */
        }
    }
    if (!mem) {
        /* Fallback: the static buffer can serve only the first instance. */
        if (ramdisk_instances == 0) {
            mem = ramdisk_buffer;
            owns_mem = 0;
            order = 0;
            /* BSS is already zero-initialised; do not memset a 1 MiB static
             * buffer this early (see the historical BUG 6.3). */
        } else {
            log_printf(LOG_LEVEL_ERR,
                       "ramdisk: out of memory for instance %d\n",
                       ramdisk_instances);
            kfree(priv);
            kfree(bdev);
            return -1;
        }
    }

    priv->data      = mem;
    priv->size      = size;
    priv->owns_mem  = owns_mem;
    priv->mem_order = order;

    /* Build the block device descriptor */
    ramdisk_format_name(bdev->name, sizeof(bdev->name), ramdisk_instances);
    bdev->block_size    = 512;
    bdev->total_sectors = size / 512;
    bdev->read          = ramdisk_read;
    bdev->write         = ramdisk_write;
    bdev->ioctl         = NULL;
    bdev->priv          = priv;

    int ret = block_dev_register(bdev);
    if (ret != 0) {
        log_printf(LOG_LEVEL_ERR, "ramdisk: failed to register '%s'\n",
                   bdev->name);
        if (owns_mem && mem) free_pages(mem, order);
        kfree(priv);
        kfree(bdev);
        return ret;
    }

    ramdisk_instances++;
    log_printf(LOG_LEVEL_INFO, "ramdisk: registered '%s' (%llu KiB, %llu sectors)\n",
               bdev->name, (unsigned long long)size / 1024,
               (unsigned long long)bdev->total_sectors);
    return 0;
}
