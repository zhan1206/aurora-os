/*
 * block_dev.h - Block device abstraction layer
 */
#ifndef BLOCK_DEV_H
#define BLOCK_DEV_H

#include <stdint.h>
#include <stddef.h>

/* ================================================================
 * Block Device Structure
 * ================================================================ */
struct block_device {
    char     name[32];
    uint32_t block_size;       /* physical/logical sector size in bytes */
    uint64_t total_sectors;    /* device capacity in sectors */

    /* FIXED (v4.4.4): P2-12 — Block device: pass bdev pointer to callbacks
     * so drivers can access bdev->priv instead of relying on global
     * singletons.  This enables multiple block device instances. */
    int  (*read)(struct block_device *bdev, void *buf, uint64_t sector, int count);
    int  (*write)(struct block_device *bdev, const void *buf, uint64_t sector, int count);
    int  (*ioctl)(int cmd, void *arg);

    void *priv;                /* driver-private data */

    struct block_device *next;
};

/* ================================================================
 * Block Device API
 *
 * FIXED (v4.6.0): RPT-§10.7 — the public read/write wrappers now take an
 * explicit buffer length (in bytes) and validate, before dispatching to
 * the driver, that:
 *   - the device was registered with a supported (power-of-two, >=512)
 *     block size and a non-zero capacity,
 *   - [sector, sector+count) lies inside the device,
 *   - len >= count * block_size (uint64 math; no size_t overflow).
 * Callers pass the length of the buffer they actually own; a short buffer
 * is rejected instead of being overrun by a driver that assumes
 * count*block_size bytes.  The driver callback signature is unchanged.
 * ================================================================ */
int  block_dev_register(struct block_device *bdev);
struct block_device *block_dev_find(const char *name);
int  block_dev_read(struct block_device *bdev, void *buf, uint64_t sector,
                    int count, size_t len);
int  block_dev_write(struct block_device *bdev, const void *buf, uint64_t sector,
                     int count, size_t len);

/* ================================================================
 * RAM disk (for testing)
 * ================================================================ */
int ramdisk_init(uint64_t size_mb);

#endif /* BLOCK_DEV_H */
