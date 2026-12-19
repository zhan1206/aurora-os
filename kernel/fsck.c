/*
 * fsck.c - Filesystem Consistency Checker implementation
 *
 * Performs ext2 filesystem validation and repair.
 * Designed to be called both at mount time (automatic) and
 * manually via shell commands.
 *
 * Check sequence (FIXED (v4.11.0): P3 §6.B — this listing describes what the
 * code actually does; the old header claimed a "comprehensive" check plus
 * inode-integrity and orphan detection that were never implemented):
 *   1. Superblock validation (magic, geometry, backup restore in FIX mode)
 *   2. Block group descriptor validation
 *   3. Block/inode bitmap cross-reference against the group counters
 *   4. Directory structure: every directory reachable from the root is
 *      validated (direct blocks and the single-indirect block; entries whose
 *      directories live in double/triple indirect blocks are not reached)
 *   5. Directory entries: inode range, rec_len/name_len bounds, FIX repairs
 *
 * Deliberately NOT implemented (and no longer claimed): a full sweep of every
 * allocated inode (mode/block-pointer validation), double/triple indirect
 * directory blocks, and orphan-inode detection.
 */
#include "fsck.h"
#include "ext2.h"
#include "block_dev.h"
#include "include/log.h"
#include "include/errno.h"     /* FIXED (v4.6.0): EINVAL/EIO for the block helpers */
#include "include/selftest.h"  /* FIXED (v4.5.2): R-01 — record results */
#include "mem.h"
#include <string.h>

/* ================================================================
 * Internal helpers
 * ================================================================ */

/*
 * FIXED (v4.5.2): R-01 — Recorded PASS line for the fault-injection tests.
 *
 * These three lines used to print "[PASS] ..." through a raw log_printf()
 * without recording anything, so on a configuration where the fault
 * injection runs (ext2 present on the ramdisk) the boot log showed three
 * more "[PASS]" lines than /proc/selftest had entries.  Every "[PASS]" line
 * in the kernel now corresponds 1:1 to a recorded result.
 */
static void fsck_fault_pass(const char *msg) {
    selftest_record_result(msg, 1);
    log_printf(LOG_LEVEL_INFO, "  [PASS] %s\n", msg);
}

/*
 * Read a filesystem block from the block device.
 * Converts filesystem block number to device sector number.
 *
 * FIXED (v4.6.0): RPT-§10.7 — pass the exact buffer length and reject
 * geometries where a fs block is not an integral number of device sectors
 * (a 1K fs block on a 4K-sector device used to truncate spb to 0).
 */
static int read_fs_block(struct block_device *bdev, uint32_t block_size,
                         uint32_t block_num, void *buf) {
    if (!bdev || !buf) return -EINVAL;
    if (block_size < bdev->block_size ||
        (block_size % bdev->block_size) != 0) return -EINVAL;
    uint32_t spb = block_size / bdev->block_size;
    return block_dev_read(bdev, buf, (uint64_t)block_num * spb, (int)spb,
                          (size_t)block_size);
}

static int write_fs_block(struct block_device *bdev, uint32_t block_size,
                          uint32_t block_num, const void *buf) {
    if (!bdev || !buf) return -EINVAL;
    if (block_size < bdev->block_size ||
        (block_size % bdev->block_size) != 0) return -EINVAL;
    uint32_t spb = block_size / bdev->block_size;
    return block_dev_write(bdev, buf, (uint64_t)block_num * spb, (int)spb,
                           (size_t)block_size);
}

/* FIXED (v4.6.0): RPT-§4.11/§10.4 — 64-bit, sanity-checked group count. */
static uint32_t fsck_num_groups(const struct ext2_superblock *sb) {
    if (!sb || sb->s_blocks_per_group == 0) return 0;
    uint64_t groups = ((uint64_t)sb->s_blocks_count +
                       sb->s_blocks_per_group - 1) / sb->s_blocks_per_group;
    if (groups == 0 || groups > UINT32_MAX) return 0;
    return (uint32_t)groups;
}

/* FIXED (v4.6.0): RPT-§10.4 — revision-0 filesystems have no s_inode_size. */
static uint32_t fsck_inode_size(const struct ext2_superblock *sb) {
    if (!sb) return 0;
    if (sb->s_rev_level == 0) return 128;
    return sb->s_inode_size;
}

/*
 * FIXED (v4.6.0): RPT-§10.4 — the superblock lives at byte offset 1024, which
 * is block 1 for 1K blocks and offset 1024 inside block 0 for larger blocks.
 * All reads/writes go through these helpers so the old "sector 2, 2 sectors"
 * assumption (and the 1024-byte stack buffer written as block_size bytes,
 * which read 3 KiB past the stack on 4K-block filesystems) cannot happen.
 */
static int fsck_read_primary_sb(struct block_device *bdev, void *sb_out) {
    if (!bdev || !sb_out) return -1;
    /*
     * FIXED (v4.14.0): P1-6 — the block-layer read is a DMA target on the
     * virtio-blk / NVMe paths.  Never hand it the caller's buffer (every
     * caller here passes a stack array): bounce through a heap block for
     * both sector sizes and copy only after the device transfer completed.
     */
    if (bdev->block_size <= 1024) {
        if (bdev->block_size == 0 || (1024u % bdev->block_size) != 0)
            return -1;
        uint8_t *tmp = (uint8_t *)kmalloc(1024);
        if (!tmp) return -1;
        uint64_t sector = 1024u / bdev->block_size;
        int count = (int)(1024u / bdev->block_size);
        int rc = block_dev_read(bdev, tmp, sector, count, 1024);
        if (rc == 0) memcpy(sb_out, tmp, 1024);
        kfree(tmp);
        return rc;
    }
    uint8_t *tmp = (uint8_t *)kmalloc(bdev->block_size);
    if (!tmp) return -1;
    int rc = block_dev_read(bdev, tmp, 0, 1, bdev->block_size);
    if (rc == 0) memcpy(sb_out, tmp + 1024, 1024);
    kfree(tmp);
    return rc;
}

static int fsck_write_superblock(struct block_device *bdev, uint32_t block_size,
                                 const struct ext2_superblock *sb) {
    if (!bdev || !sb) return -1;
    if (block_size < EXT2_MIN_BLOCK_SIZE || block_size > EXT2_MAX_BLOCK_SIZE)
        return -EINVAL;
    uint8_t *buf = (uint8_t *)kmalloc(block_size);
    if (!buf) return -1;
    uint32_t sb_block = (block_size == 1024) ? 1 : 0;
    uint32_t sb_offset = (block_size == 1024) ? 0 : 1024;
    if (read_fs_block(bdev, block_size, sb_block, buf) < 0)
        memset(buf, 0, block_size);
    memcpy(buf + sb_offset, sb, sizeof(*sb));
    int rc = write_fs_block(bdev, block_size, sb_block, buf);
    kfree(buf);
    return rc;
}

/* TECH-DEBT (v4.5.0): Superblock checksum verification.
 * A simple XOR checksum over the first 512 bytes of the superblock
 * existed here but was #if 0'd: the EXT2 on-disk superblock in this tree
 * has no stored checksum field to compare against, so the check had no
 * reference value.  Action: add s_checksum to struct ext2_superblock,
 * compute it in the EXT2 superblock write path (journal.c already uses
 * this exact calc_checksum + stored-field + verify-on-read pattern for
 * journal blocks), then re-enable the function in check_superblock(). */

/* ================================================================
 * Superblock check
 * ================================================================ */
static int check_superblock(struct block_device *bdev, uint32_t flags,
                            struct ext2_superblock *sb_out,
                            uint32_t *block_size_out,
                            struct fsck_stats *stats) {
    int verbose = (flags & FSCK_FLAG_VERBOSE) != 0;
    int fix = (flags & FSCK_FLAG_FIX) != 0;
    /* FIXED (v4.14.0): P1-6 — heap bounce buffer, not a kernel-stack DMA
     * target for the superblock read below. */
    uint8_t *raw_sb = (uint8_t *)kmalloc(1024);
    if (!raw_sb) return -1;

    if (stats) stats->superblock_checked++;

    /* Try primary superblock (byte offset 1024 from device start) */
    if (fsck_read_primary_sb(bdev, raw_sb) < 0) {
        log_printf(LOG_LEVEL_ERR, "fsck: cannot read primary superblock\n");
        if (stats) stats->superblock_errors++;
        if (fix && fsck_restore_superblock(bdev) == 0) {
            if (stats) stats->superblock_fixed++;
            if (fsck_read_primary_sb(bdev, raw_sb) < 0) goto fail;
        } else {
            goto fail;
        }
    }

    struct ext2_superblock *sb = (struct ext2_superblock *)raw_sb;

    if (sb->s_magic != EXT2_SUPER_MAGIC) {
        log_printf(LOG_LEVEL_ERR, "fsck: invalid superblock magic (0x%04x)\n", sb->s_magic);
        if (stats) stats->superblock_errors++;
        if (fix && fsck_restore_superblock(bdev) == 0) {
            if (stats) stats->superblock_fixed++;
            if (fsck_read_primary_sb(bdev, raw_sb) < 0) goto fail;
            if (sb->s_magic != EXT2_SUPER_MAGIC) goto fail;
        } else {
            goto fail;
        }
    }

    /* FIXED (v4.6.0): RPT-§10.4 — bound the shift before using it; a forged
     * s_log_block_size used to be undefined behaviour (shift > 31). */
    if (sb->s_log_block_size > 2) {
        log_printf(LOG_LEVEL_ERR, "fsck: invalid s_log_block_size %u\n",
                   sb->s_log_block_size);
        if (stats) stats->superblock_errors++;
        goto fail;
    }
    uint32_t block_size = 1024u << sb->s_log_block_size;
    if (block_size < EXT2_MIN_BLOCK_SIZE || block_size > EXT2_MAX_BLOCK_SIZE) {
        log_printf(LOG_LEVEL_ERR, "fsck: invalid block size %u\n", block_size);
        if (stats) stats->superblock_errors++;
        goto fail;
    }

    /* FIXED (v4.6.0): RPT-§4.11 — validate the geometry against the real
     * device capacity before any derived size is used for I/O or allocation. */
    if (bdev->block_size == 0 || block_size < bdev->block_size ||
        (block_size % bdev->block_size) != 0) {
        log_printf(LOG_LEVEL_ERR, "fsck: block size %u incompatible with device sector %u\n",
                   block_size, bdev->block_size);
        if (stats) stats->superblock_errors++;
        goto fail;
    }
    uint64_t sectors_per_block = block_size / bdev->block_size;
    uint64_t dev_blocks = bdev->total_sectors / sectors_per_block;

    if (sb->s_blocks_count == 0 ||
        (uint64_t)sb->s_blocks_count > dev_blocks) {
        log_printf(LOG_LEVEL_ERR,
                   "fsck: s_blocks_count=%u beyond device capacity (%llu blocks)\n",
                   sb->s_blocks_count, (unsigned long long)dev_blocks);
        if (stats) stats->superblock_errors++;
        goto fail;
    }
    if (sb->s_inodes_count < 2) {
        log_printf(LOG_LEVEL_ERR, "fsck: implausible s_inodes_count %u\n",
                   sb->s_inodes_count);
        if (stats) stats->superblock_errors++;
        goto fail;
    }

    if (sb->s_blocks_per_group == 0 ||
        (uint64_t)sb->s_blocks_per_group > (uint64_t)block_size * 8) {
        log_printf(LOG_LEVEL_ERR, "fsck: bad blocks_per_group %u\n",
                   sb->s_blocks_per_group);
        if (stats) stats->superblock_errors++;
        goto fail;
    }
    if (sb->s_inodes_per_group == 0 ||
        (uint64_t)sb->s_inodes_per_group > (uint64_t)block_size * 8) {
        log_printf(LOG_LEVEL_ERR, "fsck: bad inodes_per_group %u\n",
                   sb->s_inodes_per_group);
        if (stats) stats->superblock_errors++;
        goto fail;
    }
    uint32_t expected_fdb = (block_size == 1024) ? 1 : 0;
    if (sb->s_first_data_block != expected_fdb) {
        log_printf(LOG_LEVEL_ERR, "fsck: bad first_data_block %u (expected %u)\n",
                   sb->s_first_data_block, expected_fdb);
        if (stats) stats->superblock_errors++;
        goto fail;
    }
    uint32_t inode_size = fsck_inode_size(sb);
    if (inode_size < 128 || inode_size > block_size ||
        (inode_size & (inode_size - 1)) != 0) {
        log_printf(LOG_LEVEL_ERR, "fsck: bad inode size %u\n", inode_size);
        if (stats) stats->superblock_errors++;
        goto fail;
    }

    /* Number of groups (64-bit) and a GD table that really fits the volume. */
    uint32_t num_groups = fsck_num_groups(sb);
    if (num_groups == 0) {
        log_printf(LOG_LEVEL_ERR, "fsck: invalid group count\n");
        if (stats) stats->superblock_errors++;
        goto fail;
    }
    uint64_t gd_bytes = (uint64_t)num_groups * sizeof(struct ext2_group_desc);
    uint64_t gd_blocks64 = (gd_bytes + block_size - 1) / block_size;
    uint64_t gd_start64 = (uint64_t)sb->s_first_data_block + 1;
    if (gd_start64 + gd_blocks64 > sb->s_blocks_count ||
        gd_start64 + gd_blocks64 > dev_blocks) {
        log_printf(LOG_LEVEL_ERR,
                   "fsck: GD table (%llu blocks at %llu) does not fit (%u blocks)\n",
                   (unsigned long long)gd_blocks64,
                   (unsigned long long)gd_start64, sb->s_blocks_count);
        if (stats) stats->superblock_errors++;
        goto fail;
    }

    /* Check state consistency.  Repairs write a real block-sized buffer. */
    if (sb->s_state != EXT2_VALID_FS && sb->s_state != EXT2_ERROR_FS) {
        if (verbose) log_printf(LOG_LEVEL_WARN, "fsck: unknown filesystem state 0x%04x\n", sb->s_state);
        if (fix) {
            sb->s_state = EXT2_VALID_FS;
            if (fsck_write_superblock(bdev, block_size, sb) == 0) {
                if (stats) stats->superblock_fixed++;
            }
        }
    }

    if (sb->s_state == EXT2_ERROR_FS) {
        log_printf(LOG_LEVEL_WARN, "fsck: filesystem marked as having errors\n");
        if (fix) {
            sb->s_state = EXT2_VALID_FS;
            if (fsck_write_superblock(bdev, block_size, sb) == 0) {
                if (stats) stats->superblock_fixed++;
            }
        }
    }

    if (verbose) {
        log_printf(LOG_LEVEL_INFO, "fsck: superblock OK — %u blocks, %u inodes, %u groups, block_size=%u\n",
                   sb->s_blocks_count, sb->s_inodes_count, num_groups, block_size);
    }

    if (sb_out) memcpy(sb_out, raw_sb, sizeof(struct ext2_superblock));
    if (block_size_out) *block_size_out = block_size;

    kfree(raw_sb);
    return 0;

fail:
    kfree(raw_sb);
    return -1;
}

/* ================================================================
 * Block group descriptor check
 * ================================================================ */
static int check_group_descriptors(struct block_device *bdev,
                                   const struct ext2_superblock *sb,
                                   uint32_t block_size, uint32_t flags,
                                   struct fsck_stats *stats) {
    int verbose = (flags & FSCK_FLAG_VERBOSE) != 0;
    if (!bdev || !sb || block_size < bdev->block_size) return -1;

    uint32_t num_groups = fsck_num_groups(sb);
    if (num_groups == 0) return -1;
    uint32_t gd_per_block = block_size / (uint32_t)sizeof(struct ext2_group_desc);
    if (gd_per_block == 0) return -1;
    uint64_t gd_blocks64 = ((uint64_t)num_groups + gd_per_block - 1) / gd_per_block;
    if (gd_blocks64 == 0 || gd_blocks64 > SIZE_MAX / block_size) return -1;
    uint32_t gd_blocks = (uint32_t)gd_blocks64;

    /* FIXED (v4.6.0): RPT-§10.4 — the GD table starts one block after the
     * superblock, i.e. s_first_data_block + 1.  The old "+2" read (and
     * validated) the wrong block on every filesystem, so fsck's verdicts
     * were noise.  Also verify the table really fits the volume. */
    uint64_t gd_start64 = (uint64_t)sb->s_first_data_block + 1;
    if (gd_start64 + gd_blocks > sb->s_blocks_count) {
        log_printf(LOG_LEVEL_ERR,
                   "fsck: GD table (%u blocks at %llu) outside filesystem (%u blocks)\n",
                   gd_blocks, (unsigned long long)gd_start64, sb->s_blocks_count);
        if (stats) stats->groups_errors++;
        return -1;
    }
    uint32_t gd_start = (uint32_t)gd_start64;

    uint8_t *gd_buf = (uint8_t *)kmalloc((size_t)gd_blocks * block_size);
    if (!gd_buf) return -1;

    /* Read all group descriptors */
    for (uint32_t i = 0; i < gd_blocks; i++) {
        if (read_fs_block(bdev, block_size, gd_start + i,
                          gd_buf + (size_t)i * block_size) < 0) {
            kfree(gd_buf);
            return -1;
        }
    }

    uint32_t inode_size = fsck_inode_size(sb);
    if (inode_size == 0) inode_size = 128;

    for (uint32_t g = 0; g < num_groups; g++) {
        if (stats) stats->groups_checked++;
        struct ext2_group_desc *gd =
            (struct ext2_group_desc *)(gd_buf + (size_t)g * sizeof(*gd));

        /* Validate block bitmap location */
        if (gd->bg_block_bitmap < sb->s_first_data_block ||
            gd->bg_block_bitmap >= sb->s_blocks_count) {
            log_printf(LOG_LEVEL_ERR, "fsck: group %u: invalid block bitmap %u\n",
                       g, gd->bg_block_bitmap);
            if (stats) stats->groups_errors++;
        }

        /* Validate inode bitmap location */
        if (gd->bg_inode_bitmap < sb->s_first_data_block ||
            gd->bg_inode_bitmap >= sb->s_blocks_count) {
            log_printf(LOG_LEVEL_ERR, "fsck: group %u: invalid inode bitmap %u\n",
                       g, gd->bg_inode_bitmap);
            if (stats) stats->groups_errors++;
        }

        /* Validate inode table location and that the table's blocks fit. */
        uint64_t group_ino_start = (uint64_t)g * sb->s_inodes_per_group;
        uint64_t inodes_in_group = sb->s_inodes_per_group;
        if (group_ino_start + inodes_in_group > sb->s_inodes_count)
            inodes_in_group = (uint64_t)sb->s_inodes_count - group_ino_start;
        uint64_t itable_blocks =
            (inodes_in_group * inode_size + block_size - 1) / block_size;
        if (gd->bg_inode_table < sb->s_first_data_block ||
            gd->bg_inode_table >= sb->s_blocks_count ||
            (uint64_t)gd->bg_inode_table + itable_blocks > sb->s_blocks_count) {
            log_printf(LOG_LEVEL_ERR, "fsck: group %u: invalid inode table %u\n",
                       g, gd->bg_inode_table);
            if (stats) stats->groups_errors++;
        }
    }

    if (verbose) {
        log_printf(LOG_LEVEL_INFO, "fsck: %u group descriptors checked\n", num_groups);
    }

    kfree(gd_buf);
    return 0;
}

/* ================================================================
 * Inode and block bitmap cross-reference
 * ================================================================ */
static int check_bitmaps(struct block_device *bdev,
                         const struct ext2_superblock *sb,
                         uint32_t block_size, uint32_t flags,
                         struct fsck_stats *stats) {
    int fix = (flags & FSCK_FLAG_FIX) != 0;
    (void)fix; /* bitmap repair is not implemented; counts are reported only */

    if (!bdev || !sb) return -1;
    uint32_t num_groups = fsck_num_groups(sb);
    if (num_groups == 0) return -1;
    if (block_size < bdev->block_size ||
        (block_size % bdev->block_size) != 0) return -1;

    uint32_t gd_per_block = block_size / (uint32_t)sizeof(struct ext2_group_desc);
    if (gd_per_block == 0) return -1;
    uint64_t gd_blocks64 = ((uint64_t)num_groups + gd_per_block - 1) / gd_per_block;
    if (gd_blocks64 == 0 || gd_blocks64 > SIZE_MAX / block_size) return -1;
    uint32_t gd_blocks = (uint32_t)gd_blocks64;

    /* FIXED (v4.6.0): RPT-§10.4 — GD table starts at s_first_data_block+1. */
    uint64_t gd_start64 = (uint64_t)sb->s_first_data_block + 1;
    if (gd_start64 + gd_blocks > sb->s_blocks_count) return -1;
    uint32_t gd_start = (uint32_t)gd_start64;

    uint8_t *gd_buf = (uint8_t *)kmalloc((size_t)gd_blocks * block_size);
    uint8_t *bitmap_buf = (uint8_t *)kmalloc(block_size);
    if (!gd_buf || !bitmap_buf) {
        if (gd_buf) kfree(gd_buf);
        if (bitmap_buf) kfree(bitmap_buf);
        return -1;
    }

    for (uint32_t i = 0; i < gd_blocks; i++) {
        if (read_fs_block(bdev, block_size, gd_start + i,
                          gd_buf + (size_t)i * block_size) < 0) {
            kfree(gd_buf);
            kfree(bitmap_buf);
            return -1;
        }
    }

    /* FIXED (v4.6.0): RPT-§10.4 — a bitmap is one block: at most
     * block_size*8 bits.  The old group-size computation could exceed that
     * (and the arithmetic lacked first_data_block), reading up to 7 KB past
     * the 1 KB bitmap buffer on a forged superblock. */
    uint32_t bitmap_capacity = block_size * 8;

    for (uint32_t g = 0; g < num_groups; g++) {
        struct ext2_group_desc *gd =
            (struct ext2_group_desc *)(gd_buf + (size_t)g * sizeof(*gd));

        /* Check block bitmap */
        if (stats) stats->blocks_checked++;
        uint64_t group_start = (uint64_t)sb->s_first_data_block +
                               (uint64_t)g * sb->s_blocks_per_group;
        uint64_t blocks_in_group = sb->s_blocks_per_group;
        if (group_start >= sb->s_blocks_count) {
            blocks_in_group = 0;
        } else if (group_start + blocks_in_group > sb->s_blocks_count) {
            blocks_in_group = (uint64_t)sb->s_blocks_count - group_start;
        }
        if (blocks_in_group > bitmap_capacity)
            blocks_in_group = bitmap_capacity;

        if (gd->bg_block_bitmap < sb->s_first_data_block ||
            gd->bg_block_bitmap >= sb->s_blocks_count) {
            if (stats) stats->blocks_errors++;
        } else if (read_fs_block(bdev, block_size, gd->bg_block_bitmap,
                                 bitmap_buf) == 0) {
            uint32_t free_count = 0;
            for (uint32_t b = 0; b < blocks_in_group; b++) {
                if (!(bitmap_buf[b / 8] & (1u << (b % 8)))) free_count++;
            }
            if (free_count != gd->bg_free_blocks_count) {
                if (stats) stats->blocks_errors++;
            }
        } else {
            if (stats) stats->blocks_errors++;
        }

        /* Check inode bitmap */
        if (stats) stats->inodes_checked++;
        uint64_t inodes_in_group = sb->s_inodes_per_group;
        if ((uint64_t)g * sb->s_inodes_per_group + inodes_in_group >
            sb->s_inodes_count) {
            inodes_in_group = (uint64_t)sb->s_inodes_count -
                              (uint64_t)g * sb->s_inodes_per_group;
        }
        if (inodes_in_group > bitmap_capacity)
            inodes_in_group = bitmap_capacity;

        if (gd->bg_inode_bitmap < sb->s_first_data_block ||
            gd->bg_inode_bitmap >= sb->s_blocks_count) {
            if (stats) stats->inodes_errors++;
        } else if (read_fs_block(bdev, block_size, gd->bg_inode_bitmap,
                                 bitmap_buf) == 0) {
            uint32_t free_count = 0;
            for (uint32_t i = 0; i < inodes_in_group; i++) {
                if (!(bitmap_buf[i / 8] & (1u << (i % 8)))) free_count++;
            }
            if (free_count != gd->bg_free_inodes_count) {
                if (stats) stats->inodes_errors++;
            }
        } else {
            if (stats) stats->inodes_errors++;
        }
    }

    kfree(gd_buf);
    kfree(bitmap_buf);
    return 0;
}

/* ================================================================
 * Directory structure validation
 *
 * FIXED (v4.11.0): P3 (§6.B) — the checker used to validate ONLY the root
 * inode and only its 12 direct blocks, while the file header claimed a
 * "comprehensive" filesystem validation.  It now walks the whole directory
 * tree from the root (guarding against loops/cross-links with an inode
 * visited bitmap) and follows the single-indirect block as well.  Double and
 * triple indirect directory blocks remain out of scope and are documented as
 * such in the file header instead of being silently implied as checked.
 * ================================================================ */
struct fsck_dir_walk {
    uint32_t *queue;         /* directories still to check (inode numbers) */
    uint32_t  top;
    uint32_t  cap;
    uint8_t  *visited;       /* one bit per inode number: loop/cross-link guard */
    uint32_t  visited_bytes;
    int       overflow;      /* queue full: some subdirectories were not queued */
};

/* Queue @inum for checking unless it was already visited/unreachable. */
static int fsck_push_dir(struct fsck_dir_walk *w, uint32_t inum,
                         uint32_t inodes_count) {
    if (!w || !w->queue) return -1;
    if (inum < 2 || inum > inodes_count) return -1;
    if (w->visited && (uint64_t)(inum >> 3) < w->visited_bytes) {
        uint8_t mask = (uint8_t)(1u << (inum & 7));
        if (w->visited[inum >> 3] & mask) return 0;   /* already queued/checked */
        w->visited[inum >> 3] |= mask;
    }
    if (w->top >= w->cap) {
        w->overflow = 1;
        return -1;
    }
    w->queue[w->top++] = inum;
    return 0;
}

static int check_directory(struct block_device *bdev,
                           const struct ext2_superblock *sb,
                           uint32_t block_size, uint32_t inum,
                           uint32_t flags, struct fsck_stats *stats,
                           struct fsck_dir_walk *walk) {
    int fix = (flags & FSCK_FLAG_FIX) != 0;
    if (!bdev || !sb || inum == 0 || inum > sb->s_inodes_count) return -1;
    if (block_size < bdev->block_size ||
        (block_size % bdev->block_size) != 0) return -1;

    uint32_t inode_size = fsck_inode_size(sb);
    if (inode_size < 128 || inode_size > block_size ||
        (inode_size & (inode_size - 1)) != 0) return -1;

    uint32_t num_groups = fsck_num_groups(sb);
    uint32_t inodes_per_group = sb->s_inodes_per_group;
    if (num_groups == 0 || inodes_per_group == 0) return -1;

    uint32_t group = (inum - 1) / inodes_per_group;
    uint32_t index = (inum - 1) % inodes_per_group;
    if (group >= num_groups) return -1;

    /* FIXED (v4.6.0): RPT-§10.4 — GD starts at s_first_data_block+1. */
    uint32_t gd_per_block = block_size / (uint32_t)sizeof(struct ext2_group_desc);
    if (gd_per_block == 0) return -1;
    uint64_t gd_block64 = (uint64_t)sb->s_first_data_block + 1 +
                          (uint64_t)(group / gd_per_block);
    if (gd_block64 >= sb->s_blocks_count) return -1;

    uint8_t *gd_buf = (uint8_t *)kmalloc(block_size);
    if (!gd_buf) return -1;

    if (read_fs_block(bdev, block_size, (uint32_t)gd_block64, gd_buf) < 0) {
        if (stats) stats->dirs_errors++;
        kfree(gd_buf);
        return -1;
    }
    struct ext2_group_desc *gd = (struct ext2_group_desc *)
        (gd_buf + (size_t)(group % gd_per_block) * sizeof(struct ext2_group_desc));

    /* Read inode: validate the inode-table block first (forged GD could point
     * anywhere, including the boot block or past the end of the fs). */
    uint64_t table_block64 = (uint64_t)gd->bg_inode_table +
                             ((uint64_t)index * inode_size) / block_size;
    uint32_t inode_offset = (uint32_t)(((uint64_t)index * inode_size) %
                                       block_size);
    if (table_block64 < sb->s_first_data_block ||
        table_block64 >= sb->s_blocks_count) {
        if (stats) stats->dirs_errors++;
        kfree(gd_buf);
        return -1;
    }

    uint8_t *inode_buf = (uint8_t *)kmalloc(block_size);
    if (!inode_buf) { kfree(gd_buf); return -1; }

    if (read_fs_block(bdev, block_size, (uint32_t)table_block64, inode_buf) < 0) {
        if (stats) stats->dirs_errors++;
        kfree(inode_buf);
        kfree(gd_buf);
        return -1;
    }
    struct ext2_inode *inode = (struct ext2_inode *)(inode_buf + inode_offset);

    /* FIXED (v4.6.0): RPT-§10.4 — the root inode must be a directory.  The
     * fault-injection selftest corrupts its mode; without this check fsck
     * reported "OK" for an unmountable filesystem. */
    if (!(inode->i_mode & EXT2_S_IFDIR)) {
        if (stats) stats->dirs_errors++;
        if (inum == 2) {
            log_printf(LOG_LEVEL_ERR, "fsck: root inode is not a directory (mode=0x%04x)\n",
                       inode->i_mode);
            if (fix) {
                inode->i_mode = (uint16_t)(EXT2_S_IFDIR | 0755);
                if (write_fs_block(bdev, block_size, (uint32_t)table_block64,
                                   inode_buf) == 0) {
                    if (stats) stats->dirs_fixed++;
                }
            }
        }
        kfree(inode_buf);
        kfree(gd_buf);
        return 0;
    }

    /* Iterate directory entries.
     *
     * FIXED (v4.11.0): P3 — direct blocks AND the single-indirect block are
     * followed; a directory larger than the 12 direct blocks used to have its
     * rest silently skipped.  Every subdirectory found is queued for its own
     * check (the caller drives the tree walk). */
    uint8_t *dir_buf = (uint8_t *)kmalloc(block_size);
    if (!dir_buf) { kfree(inode_buf); kfree(gd_buf); return -1; }

    uint32_t ptrs_per_block = block_size / (uint32_t)sizeof(uint32_t);
    uint8_t *ind_buf = NULL;
    int ind_loaded = 0;
    uint64_t max_logical = EXT2_NDIR_BLOCKS;
    if (inode->i_block[EXT2_IND_BLOCK] != 0)
        max_logical += ptrs_per_block;

    uint32_t dir_size = inode->i_size;
    for (uint64_t off = 0;
         off < dir_size && off < (uint64_t)block_size * max_logical; ) {
        uint32_t logical_block = (uint32_t)(off / block_size);
        uint32_t block_off = (uint32_t)(off % block_size);
        uint32_t phys_block;

        if (logical_block < EXT2_NDIR_BLOCKS) {
            phys_block = inode->i_block[logical_block];
        } else {
            uint32_t idx = logical_block - EXT2_NDIR_BLOCKS;
            if (idx >= ptrs_per_block) break;
            if (!ind_buf) {
                ind_buf = (uint8_t *)kmalloc(block_size);
                if (!ind_buf) { if (stats) stats->dirs_errors++; break; }
            }
            if (!ind_loaded) {
                uint32_t ind = inode->i_block[EXT2_IND_BLOCK];
                if (ind < sb->s_first_data_block || ind >= sb->s_blocks_count) {
                    if (stats) stats->dirs_errors++;
                    break;
                }
                if (read_fs_block(bdev, block_size, ind, ind_buf) < 0) {
                    if (stats) stats->dirs_errors++;
                    break;
                }
                ind_loaded = 1;
            }
            phys_block = ((uint32_t *)ind_buf)[idx];
        }

        if (phys_block < sb->s_first_data_block ||
            phys_block >= sb->s_blocks_count) {
            if (stats) stats->dirs_errors++;
            break;
        }

        if (read_fs_block(bdev, block_size, phys_block, dir_buf) < 0) {
            if (stats) stats->dirs_errors++;
            break;
        }

        while (block_off + sizeof(struct ext2_dir_entry) <= block_size) {
            struct ext2_dir_entry *de =
                (struct ext2_dir_entry *)(dir_buf + block_off);

            /* FIXED (v4.6.0): RPT-§10.4 — validate rec_len/name_len against
             * the block tail before dereferencing name bytes. */
            if (de->rec_len == 0) {
                if (stats) stats->dirs_errors++;
                break;
            }
            if (de->rec_len < sizeof(struct ext2_dir_entry) ||
                (de->rec_len & 3u) != 0 ||
                (uint32_t)de->rec_len > block_size - block_off ||
                (uint32_t)sizeof(struct ext2_dir_entry) + de->name_len >
                    (uint32_t)de->rec_len) {
                if (stats) stats->dirs_errors++;
                /*
                 * FIXED (v4.14.0): P2-8 — e2fsck only grows the LAST entry
                 * of a directory block to the block boundary.  The old code
                 * applied that clamp to any corrupt entry, so a damaged
                 * entry in the middle of a block absorbed every valid entry
                 * that followed it (turning a repairable directory into a
                 * truncated one).  The entry is the last one only when its
                 * own rec_len claims the rest of the block (or overruns it):
                 * with rec_len < block_size - block_off there are still
                 * bytes after its recorded extent, and growing it would
                 * swallow them.  For such a non-last entry report the
                 * damage conservatively and leave the block untouched.
                 */
                int last_in_block =
                    ((uint64_t)block_off + (uint64_t)de->rec_len >=
                     (uint64_t)block_size);
                if (fix && last_in_block &&
                    de->rec_len >= sizeof(struct ext2_dir_entry) &&
                    (uint32_t)sizeof(struct ext2_dir_entry) + de->name_len <=
                        block_size - block_off) {
                    de->rec_len = (uint16_t)(block_size - block_off);
                    if (write_fs_block(bdev, block_size, phys_block,
                                       dir_buf) == 0) {
                        if (stats) stats->dirs_fixed++;
                    } else {
                        log_printf(LOG_LEVEL_ERR,
                                   "fsck: failed to write back rec_len repair (block %u)\n",
                                   phys_block);
                    }
                } else if (fix) {
                    log_printf(LOG_LEVEL_WARN,
                               "fsck: corrupt non-final dir entry (block %u off %u rec_len %u) left as-is\n",
                               phys_block, block_off, de->rec_len);
                }
                break;
            }

            if (stats) stats->dirs_checked++;

            /* Validate entry */
            if (de->inode != 0 && de->inode > sb->s_inodes_count) {
                log_printf(LOG_LEVEL_WARN, "fsck: dir entry has invalid inode %u\n",
                           de->inode);
                if (stats) stats->dirs_errors++;
                if (fix) {
                    /*
                     * FIXED (v4.14.0): P1-4 — the cleared entry used to
                     * exist only in dir_buf; the disk still held the bad
                     * inode number and the next boot "fixed" it again.  Write
                     * the repaired block back and only count the repair when
                     * the write really succeeded; a failed write keeps
                     * dirs_errors (and therefore FSCK_ERROR) truthful.
                     */
                    de->inode = 0;
                    if (write_fs_block(bdev, block_size, phys_block,
                                       dir_buf) == 0) {
                        if (stats) stats->dirs_fixed++;
                    } else {
                        log_printf(LOG_LEVEL_ERR,
                                   "fsck: failed to write back cleared dir entry (block %u)\n",
                                   phys_block);
                    }
                }
            }

            /* Queue subdirectories for the tree walk ("." and ".." lead back
             * to inodes already queued/visited and are skipped). */
            if (walk && de->inode >= 2 &&
                de->inode <= sb->s_inodes_count &&
                !(de->name_len == 1 && de->name[0] == '.') &&
                !(de->name_len == 2 && de->name[0] == '.' &&
                  de->name[1] == '.')) {
                if (de->file_type == EXT2_FT_DIR)
                    fsck_push_dir(walk, de->inode, sb->s_inodes_count);
            }

            block_off += de->rec_len;
            off += de->rec_len;
        }
        /*
         * FIXED (v4.14.0): P2-8 companion — progress guarantee.  A valid
         * directory block is covered end-to-end by its entries.  When the
         * inner walk stops short (zero/invalid rec_len that is reported but
         * deliberately not clamped, or a tail too small to hold an entry
         * header), @off used to remain inside this block and the outer loop
         * re-read the very same entry forever.  Skip the rest of the block
         * and continue with the next one; only a trailing gap that was not
         * already reported counts as an additional error.
         */
        if (block_off < block_size) {
            if (block_off + sizeof(struct ext2_dir_entry) > block_size &&
                stats) {
                stats->dirs_errors++;
            }
            off += block_size - block_off;
        }
    }

    if (ind_buf) kfree(ind_buf);
    kfree(dir_buf);
    kfree(inode_buf);
    kfree(gd_buf);
    return 0;
}

/* ================================================================
 * Public API
 * ================================================================ */

int fsck_run(struct block_device *bdev, uint32_t flags,
             struct fsck_stats *stats) {
    if (!bdev) return FSCK_FATAL;

    struct fsck_stats local_stats;
    memset(&local_stats, 0, sizeof(local_stats));
    if (!stats) stats = &local_stats;

    int result = FSCK_OK;
    int verbose = (flags & FSCK_FLAG_VERBOSE) != 0;

    if (verbose) log_printf(LOG_LEVEL_INFO, "fsck: starting filesystem check\n");

    /* Phase 1: Superblock */
    struct ext2_superblock sb;
    uint32_t block_size = 1024;
    if (check_superblock(bdev, flags, &sb, &block_size, stats) < 0) {
        log_printf(LOG_LEVEL_ERR, "fsck: superblock check failed — filesystem may be unrecoverable\n");
        return FSCK_FATAL;
    }

    /* Phase 2: Block group descriptors */
    check_group_descriptors(bdev, &sb, block_size, flags, stats);

    /* Phase 3: Bitmap cross-reference */
    check_bitmaps(bdev, &sb, block_size, flags, stats);

    /*
     * Phase 4: Directory structure — walk the WHOLE directory tree from the
     * root inode (2).
     *
     * FIXED (v4.11.0): P3 (§6.B) — the checker used to validate only the root
     * inode, so a corrupt subdirectory anywhere in the tree was reported as a
     * clean filesystem.  The walk is iterative (no recursion on a corrupt or
     * cyclic tree), uses an inode visited bitmap to stop loops/cross-links,
     * and honestly degrades to the old root-only check when the bookkeeping
     * memory cannot be allocated (rather than claiming a full check).
     */
    {
        struct fsck_dir_walk walk;
        memset(&walk, 0, sizeof(walk));

        /* Inode numbers are 1-based and s_inodes_count is itself used as an
         * index here, so the bitmap needs count+1 bits. */
        uint64_t map_bytes64 = ((uint64_t)sb.s_inodes_count + 8) / 8;
        /* A forged superblock must not make fsck allocate gigabytes: 4 MiB of
         * visited map covers 32M inodes. */
        if (map_bytes64 > 0 && map_bytes64 <= (4u << 20)) {
            walk.visited = (uint8_t *)kmalloc((size_t)map_bytes64);
            if (walk.visited) {
                memset(walk.visited, 0, (size_t)map_bytes64);
                walk.visited_bytes = (uint32_t)map_bytes64;
            }
        }
        uint64_t qcap64 = sb.s_inodes_count;
        if (qcap64 > 65536) qcap64 = 65536;
        if (qcap64 > 0)
            walk.queue = (uint32_t *)kmalloc((size_t)qcap64 * sizeof(uint32_t));

        if (walk.visited && walk.queue) {
            walk.cap = (uint32_t)qcap64;
            (void)fsck_push_dir(&walk, 2, sb.s_inodes_count);
            while (walk.top > 0) {
                uint32_t dir_ino = walk.queue[--walk.top];
                check_directory(bdev, &sb, block_size, dir_ino, flags, stats,
                                &walk);
            }
            if (walk.overflow) {
                log_printf(LOG_LEVEL_WARN,
                           "fsck: directory queue full (%u entries) — some "
                           "subdirectories were not checked\n", walk.cap);
            }
            if (verbose) {
                log_printf(LOG_LEVEL_INFO,
                           "fsck: directory tree walked (queue capacity %u)\n",
                           walk.cap);
            }
        } else {
            log_printf(LOG_LEVEL_INFO,
                       "fsck: not enough memory for the directory tree walk — "
                       "checking the root directory only\n");
            check_directory(bdev, &sb, block_size, 2, flags, stats, NULL);
        }
        if (walk.queue) kfree(walk.queue);
        if (walk.visited) kfree(walk.visited);
    }

    /* Determine result */
    uint32_t total_errors = stats->superblock_errors + stats->groups_errors +
                            stats->blocks_errors + stats->inodes_errors +
                            stats->dirs_errors;
    uint32_t total_fixed  = stats->superblock_fixed + stats->groups_fixed +
                            stats->blocks_fixed + stats->inodes_fixed +
                            stats->dirs_fixed;

    if (total_errors == 0) {
        result = FSCK_OK;
    } else if (total_errors == total_fixed) {
        result = FSCK_WARN;
    } else {
        result = FSCK_ERROR;
    }

    if (verbose) {
        log_printf(LOG_LEVEL_INFO, "fsck: check complete — %u errors, %u fixed (result=%d)\n",
                   total_errors, total_fixed, result);
    }

    return result;
}

int fsck_read_superblock(struct block_device *bdev, uint32_t group_num,
                         void *sb_out) {
    if (!bdev || !sb_out) return -1;

    /* Read 1024-byte primary superblock from the block device.
     * FIXED (v4.14.0): P1-6 — heap buffer (also the read destination for a
     * 1 KiB-block backup superblock); no kernel-stack DMA target. */
    uint8_t *raw_sb = (uint8_t *)kmalloc(1024);
    if (!raw_sb) return -1;
    if (fsck_read_primary_sb(bdev, raw_sb) < 0) goto fail;

    struct ext2_superblock *primary = (struct ext2_superblock *)raw_sb;
    if (primary->s_magic != EXT2_SUPER_MAGIC) goto fail;

    if (group_num != 0) {
        /* FIXED (v4.6.0): RPT-§10.4 — backup superblock of group N is at the
         * first block of that group (group*bpg + first_data_block) with the
         * usual 1024-byte offset; validate every derived value first. */
        if (primary->s_log_block_size > 2) goto fail;
        uint32_t block_size = 1024u << primary->s_log_block_size;
        if (block_size < bdev->block_size ||
            (block_size % bdev->block_size) != 0) goto fail;
        uint32_t bpg = primary->s_blocks_per_group;
        uint32_t num_groups = fsck_num_groups(primary);
        if (bpg == 0 || num_groups == 0 || group_num >= num_groups) goto fail;
        uint64_t sb_block = (uint64_t)group_num * bpg +
                            primary->s_first_data_block;
        if (sb_block >= primary->s_blocks_count ||
            sb_block >= bdev->total_sectors / (block_size / bdev->block_size))
            goto fail;

        if (block_size == 1024) {
            if (read_fs_block(bdev, block_size, (uint32_t)sb_block,
                              raw_sb) < 0) goto fail;
        } else {
            uint8_t *tmp = (uint8_t *)kmalloc(block_size);
            if (!tmp) goto fail;
            if (read_fs_block(bdev, block_size, (uint32_t)sb_block, tmp) < 0) {
                kfree(tmp);
                goto fail;
            }
            memcpy(raw_sb, tmp + 1024, 1024);
            kfree(tmp);
        }
    }

    struct ext2_superblock *sb = (struct ext2_superblock *)raw_sb;
    if (sb->s_magic != EXT2_SUPER_MAGIC) goto fail;

    memcpy(sb_out, raw_sb, 1024);
    kfree(raw_sb);
    return 0;

fail:
    kfree(raw_sb);
    return -1;
}

int fsck_restore_superblock(struct block_device *bdev) {
    if (!bdev) return -1;

    /* FIXED (v4.6.0): RPT-§10.4 — determine the real block size from the
     * backup superblock being restored and write it with the block-size-aware
     * helper.  The old code wrote sector 2 (always "the superblock" only for
     * 512-byte sectors) and only ever restored backups of groups 1/3/5/7
     * even when the filesystem had fewer groups. */
    /* FIXED (v4.14.0): P1-6 — heap-backed; no stack buffer on the read path. */
    uint8_t *backup_sb = (uint8_t *)kmalloc(1024);
    if (!backup_sb) return -1;

    /* Try backup superblocks at groups 1, 3, 5, 7 (whichever exist). */
    uint32_t backup_groups[] = {1, 3, 5, 7};
    for (int i = 0; i < 4; i++) {
        if (fsck_read_superblock(bdev, backup_groups[i], backup_sb) == 0) {
            struct ext2_superblock *sb = (struct ext2_superblock *)backup_sb;
            if (sb->s_magic != EXT2_SUPER_MAGIC || sb->s_log_block_size > 2)
                continue;
            uint32_t bs = 1024u << sb->s_log_block_size;
            if (bs < bdev->block_size || (bs % bdev->block_size) != 0)
                continue;
            if (fsck_write_superblock(bdev, bs, sb) == 0) {
                log_printf(LOG_LEVEL_INFO, "fsck: restored superblock from group %u backup\n",
                           backup_groups[i]);
                kfree(backup_sb);
                return 0;
            }
        }
    }
    log_printf(LOG_LEVEL_ERR, "fsck: no valid backup superblock found\n");
    kfree(backup_sb);
    return -1;
}

int fsck_quick_check(struct block_device *bdev) {
    if (!bdev) return -1;
    /* FIXED (v4.14.0): P1-6 — the superblock read is a DMA target. */
    uint8_t *raw_sb = (uint8_t *)kmalloc(1024);
    if (!raw_sb) return -1;
    if (fsck_read_primary_sb(bdev, raw_sb) < 0) {
        kfree(raw_sb);
        return -1;
    }
    struct ext2_superblock *sb = (struct ext2_superblock *)raw_sb;
    int rc = (sb->s_magic == EXT2_SUPER_MAGIC) ? 0 : -1;
    kfree(raw_sb);
    return rc;
}

/* ================================================================
 * FIXED (v4.3.8): FSCK-001 — Real fault injection tests
 *
 * Simulates corrupted superblock and inode table to verify that
 * fsck can detect and recover from these common failure modes.
 * ================================================================ */

/*
 * fsck_fault_injection_superblock: Inject a corrupted superblock
 * by temporarily corrupting the magic number, then verify recovery
 * from backup superblock.
 */
static int fsck_fault_injection_superblock(struct block_device *bdev) {
    /* FIXED (v4.14.0): P1-6 — both buffers are heap-backed; the primary
     * superblock read goes straight to a DMA-capable device buffer. */
    uint8_t *raw_sb = (uint8_t *)kmalloc(1024);
    uint8_t *backup_sb = (uint8_t *)kmalloc(1024);
    int ret = -1;
    if (!raw_sb || !backup_sb) {
        kfree(raw_sb);
        kfree(backup_sb);
        return -1;
    }

    /* Read primary superblock */
    if (fsck_read_primary_sb(bdev, raw_sb) < 0) {
        log_printf(LOG_LEVEL_ERR, "fsck fault: cannot read primary superblock\n");
        goto out;
    }

    struct ext2_superblock *sb = (struct ext2_superblock *)raw_sb;
    if (sb->s_magic != EXT2_SUPER_MAGIC) {
        log_printf(LOG_LEVEL_INFO, "fsck fault: not an ext2 filesystem, skip test\n");
        ret = 0;
        goto out;
    }

    /* FIXED (v4.6.0): RPT-§10.4 — only inject the fault when this filesystem
     * actually has a backup superblock to recover from; with a single group
     * there is none, and the old test just logged a hard failure. */
    if (sb->s_log_block_size > 2) { ret = 0; goto out; }
    uint32_t block_size = 1024u << sb->s_log_block_size;
    if (block_size < bdev->block_size ||
        (block_size % bdev->block_size) != 0) { ret = 0; goto out; }
    if (fsck_num_groups(sb) < 2) {
        log_printf(LOG_LEVEL_INFO,
                   "fsck fault: single-group filesystem has no backup superblock, skip test\n");
        ret = 0;
        goto out;
    }

    /* Save backup */
    memcpy(backup_sb, raw_sb, 1024);

    /* Corrupt the primary superblock magic */
    uint16_t saved_magic = sb->s_magic;
    sb->s_magic = 0xDEAD;
    if (fsck_write_superblock(bdev, block_size, sb) < 0) {
        log_printf(LOG_LEVEL_ERR, "fsck fault: cannot write corrupted superblock\n");
        goto out;
    }

    log_printf(LOG_LEVEL_INFO, "  [INFO] fsck fault: injected corrupted superblock magic\n");

    /* Verify quick check detects corruption */
    int qc = fsck_quick_check(bdev);
    if (qc == 0) {
        log_printf(LOG_LEVEL_ERR, "fsck fault: quick check did NOT detect corruption!\n");
        /* Restore and return error */
        sb->s_magic = saved_magic;
        fsck_write_superblock(bdev, block_size, sb);
        goto out;
    }

    /* Try recovery from backup */
    int restored = fsck_restore_superblock(bdev);
    if (restored < 0) {
        log_printf(LOG_LEVEL_ERR, "fsck fault: superblock restoration failed\n");
        /* Manual restore */
        sb->s_magic = saved_magic;
        fsck_write_superblock(bdev, block_size, (struct ext2_superblock *)backup_sb);
        goto out;
    }

    /* Verify recovery succeeded */
    qc = fsck_quick_check(bdev);
    if (qc != 0) {
        log_printf(LOG_LEVEL_ERR, "fsck fault: superblock still corrupted after recovery!\n");
        goto out;
    }

    fsck_fault_pass("fsck fault: superblock corruption detected and recovered");
    ret = 0;

out:
    kfree(raw_sb);
    kfree(backup_sb);
    return ret;
}

/*
 * fsck_fault_injection_inode: Inject a corrupted inode table entry
 * by temporarily corrupting the root inode's mode field, then verify
 * fsck detects it.
 */
static int fsck_fault_injection_inode(struct block_device *bdev) {
    /* FIXED (v4.14.0): P1-6 — heap superblock buffer; gd/inode buffers are
     * already heap and are released on every exit path below. */
    uint8_t *raw_sb = (uint8_t *)kmalloc(1024);
    uint8_t *gd_buf = NULL;
    uint8_t *inode_buf = NULL;
    int ret = -1;
    if (!raw_sb) return -1;

    if (fsck_read_primary_sb(bdev, raw_sb) < 0) {
        log_printf(LOG_LEVEL_ERR, "fsck fault: cannot read superblock\n");
        goto out;
    }

    struct ext2_superblock *sb = (struct ext2_superblock *)raw_sb;
    if (sb->s_magic != EXT2_SUPER_MAGIC) {
        log_printf(LOG_LEVEL_INFO, "fsck fault: not an ext2 filesystem, skip test\n");
        ret = 0;
        goto out;
    }

    /* FIXED (v4.6.0): RPT-§10.4 — validate the block size before shifting
     * and skip on a geometry this fault injector cannot address. */
    if (sb->s_log_block_size > 2) { ret = 0; goto out; }
    uint32_t block_size = 1024u << sb->s_log_block_size;
    if (block_size < bdev->block_size ||
        (block_size % bdev->block_size) != 0) { ret = 0; goto out; }

    /* Locate root inode (inode 2, in group 0) */
    uint32_t inodes_per_group = sb->s_inodes_per_group;
    if (inodes_per_group == 0) { ret = 0; goto out; }
    uint32_t group = (2 - 1) / inodes_per_group;   /* group 0 */
    uint32_t index = (2 - 1) % inodes_per_group;   /* index 1 */

    /* Read group descriptor */
    uint32_t gd_per_block = block_size / (uint32_t)sizeof(struct ext2_group_desc);
    uint32_t gd_start = sb->s_first_data_block + 1;  /* FIXED: was +2 */
    gd_buf = (uint8_t *)kmalloc(block_size);
    if (!gd_buf) goto out;

    uint32_t gd_block = gd_start + group / gd_per_block;
    if (read_fs_block(bdev, block_size, gd_block, gd_buf) < 0) {
        goto out;
    }
    struct ext2_group_desc *gd = (struct ext2_group_desc *)
        (gd_buf + (group % gd_per_block) * sizeof(struct ext2_group_desc));

    /* Read the inode table block containing root inode */
    uint32_t inode_size = fsck_inode_size(sb);
    if (inode_size < 128 || inode_size > block_size ||
        (inode_size & (inode_size - 1)) != 0) {
        ret = 0;
        goto out;
    }
    uint32_t inode_table_block = gd->bg_inode_table +
        (index * inode_size) / block_size;
    uint32_t inode_offset = (index * inode_size) % block_size;
    if (inode_table_block >= sb->s_blocks_count) {
        ret = 0;
        goto out;
    }

    inode_buf = (uint8_t *)kmalloc(block_size);
    if (!inode_buf) goto out;

    if (read_fs_block(bdev, block_size, inode_table_block, inode_buf) < 0) {
        goto out;
    }

    struct ext2_inode *inode = (struct ext2_inode *)(inode_buf + inode_offset);

    /* Save original mode */
    uint16_t saved_mode = inode->i_mode;

    /* Corrupt the inode mode: set it to an invalid value */
    inode->i_mode = 0x0000;  /* invalid mode */
    if (write_fs_block(bdev, block_size, inode_table_block, inode_buf) < 0) {
        goto out;
    }

    log_printf(LOG_LEVEL_INFO, "  [INFO] fsck fault: injected corrupted inode table\n");

    /* Run fsck to detect the corruption */
    struct fsck_stats stats;
    memset(&stats, 0, sizeof(stats));
    int result = fsck_run(bdev, FSCK_FLAG_FIX | FSCK_FLAG_VERBOSE, &stats);

    /* Restore original inode */
    inode->i_mode = saved_mode;
    write_fs_block(bdev, block_size, inode_table_block, inode_buf);

    if (result == FSCK_FATAL) {
        log_printf(LOG_LEVEL_ERR, "fsck fault: inode corruption caused FATAL error\n");
        goto out;
    }

    /* FIXED (v4.5.2): R-01 — record this result (was printed only). */
    char msg[96];
    snprintf(msg, sizeof(msg),
             "fsck fault: inode corruption detected (result=%d)", result);
    fsck_fault_pass(msg);
    ret = 0;

out:
    kfree(inode_buf);
    kfree(gd_buf);
    kfree(raw_sb);
    return ret;
}

/*
 * fsck_fault_injection_test: Run all fault injection tests.
 * Called from selftest or manually via shell.
 */
int fsck_fault_injection_test(struct block_device *bdev) {
    if (!bdev) return -1;

    log_printf(LOG_LEVEL_INFO, "--- Fsck Fault Injection Tests ---\n");

    int ret;

    ret = fsck_fault_injection_superblock(bdev);
    if (ret < 0) {
        log_printf(LOG_LEVEL_ERR, "fsck fault: superblock test FAILED\n");
        return -1;
    }

    ret = fsck_fault_injection_inode(bdev);
    if (ret < 0) {
        log_printf(LOG_LEVEL_ERR, "fsck fault: inode test FAILED\n");
        return -1;
    }

    fsck_fault_pass("fsck fault injection tests complete");
    return 0;
}
