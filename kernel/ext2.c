/*
 * ext2.c - Simplified ext2 filesystem driver for AuroraOS
 *
 * Implements a read/write ext2 driver that integrates with the VFS.
 * Supports:
 *   - Superblock reading and verification
 *   - Inode reading and writing
 *   - Block reading (direct + single + double + triple indirect)
 *   - Block writing (direct + single + double + triple indirect)
 *   - Directory lookup and readdir
 *   - File creation in directories
 *   - File read/write operations (full indirect chain)
 *
 * Block device I/O is abstracted through struct block_device.
 */
#include "ext2.h"
#include "fs.h"
#include "vfs.h"       /* vfs_iput — P1-EXT2-WRITE */
#include "block_dev.h"
#include "journal.h"  /* FIXED (v4.5.0): P1-JOURNAL */
#include "include/log.h"
#include "include/errno.h"
#include "mem.h"
#include "smp.h"
#include <string.h>

/* ================================================================
 * Internal structures
 * ================================================================ */

/* Filesystem-private data attached to super_block */
struct ext2_sb_info {
    struct block_device *bdev;          /* backing block device */
    struct ext2_superblock *sb_raw;     /* cached raw superblock */
    uint32_t block_size;                /* actual block size (1024, 2048, 4096) */
    uint32_t blocks_per_group;          /* blocks per block group */
    uint32_t inodes_per_group;          /* inodes per block group */
    uint32_t inode_size;                /* size of each inode structure */
    uint32_t first_data_block;          /* first data block */
    uint32_t num_groups;                /* total number of block groups */
    struct ext2_group_desc *gd;         /* cached group descriptor table */
    uint32_t gd_blocks;                 /* number of blocks for the GD table */
    uint32_t gd_start;                  /* FIXED (v4.1.4): starting block of GD table (BUG 4.11) */
};

/* Inode-private data attached to inode->priv */
struct ext2_inode_info {
    struct ext2_inode raw;              /* cached on-disk inode */
    uint32_t inode_num;                 /* inode number */
    struct ext2_sb_info *sbi;           /* pointer to fs-private data */
    spinlock_t write_lock;              /* FIXED (v4.2.0): per-inode write lock (BUG-FS-H3) */
};

/* ================================================================
 * Block device helpers
 *
 * These convert filesystem-relative block numbers to device-relative
 * block numbers, accounting for the block size difference.
 * ================================================================ */

static int read_block(struct block_device *bdev, uint32_t block_size,
                      uint32_t block_num, void *buf) {
    uint32_t sectors_per_block = block_size / bdev->block_size;
    uint64_t sector = (uint64_t)block_num * sectors_per_block;
    return block_dev_read(bdev, buf, sector, sectors_per_block);
}

static int write_block(struct block_device *bdev, uint32_t block_size,
                       uint32_t block_num, const void *buf) {
    /* FIXED (v4.5.0): P1-JOURNAL — route through the write-ahead log when
     * a matching journal is active.  Previously ext2 wrote every block
     * (inode/bitmap/GD/data) directly to the device, so the journal's
     * crash-recovery guarantee never applied to the real filesystem
     * (audit finding).  On journal errors fall back to a direct write. */
    if (journal_check_bdev(bdev, block_size)) {
        if (journal_begin(1) == 0) {
            if (journal_write(block_num, buf) == 0 && journal_commit() == 0)
                return 0;
            journal_rollback();
        }
        /* Fall through to the direct write on journal failure */
    }
    uint32_t sectors_per_block = block_size / bdev->block_size;
    uint64_t sector = (uint64_t)block_num * sectors_per_block;
    return block_dev_write(bdev, buf, sector, sectors_per_block);
}

/*
 * FIXED (v4.1.4): Write the group descriptor table block containing a
 * specific group descriptor back to disk.  Without this, modifications
 * to bg_free_blocks_count and bg_free_inodes_count are only in memory
 * and lost on reboot, causing filesystem inconsistency.  (BUG 4.11)
 */
static int ext2_write_gd(struct ext2_sb_info *sbi, uint32_t group) {
    uint32_t gd_offset = group * sizeof(struct ext2_group_desc);
    uint32_t gd_block = sbi->gd_start + (gd_offset / sbi->block_size);
    /* Write the entire GD block containing this group descriptor */
    uint32_t block_offset = (gd_offset / sbi->block_size) * sbi->block_size;
    uint8_t *gd_data = (uint8_t *)sbi->gd + block_offset;
    return write_block(sbi->bdev, sbi->block_size, gd_block, gd_data);
}

/* ================================================================
 * Internal helpers
 * ================================================================ */

/*
 * Round up to the next multiple of 4 (required for directory entry lengths).
 */
static inline uint16_t rec_len_for_name(uint8_t name_len) {
    uint16_t len = (uint16_t)(sizeof(struct ext2_dir_entry) + name_len);
    return (uint16_t)((len + 3) & ~3u);
}

/*
 * Get the block group number containing a given inode.
 */
static inline uint32_t inode_group(struct ext2_sb_info *sbi, uint32_t ino) {
    return (ino - 1) / sbi->inodes_per_group;
}

/*
 * Get the index within the group for a given inode.
 */
static inline uint32_t inode_index(struct ext2_sb_info *sbi, uint32_t ino) {
    return (ino - 1) % sbi->inodes_per_group;
}

/*
 * Read an inode from disk.
 * @sbi: filesystem private data
 * @inum: inode number (1-based)
 * @raw: output buffer for the raw inode
 * Returns 0 on success, negative on error.
 */
static int ext2_read_inode_raw(struct ext2_sb_info *sbi, uint32_t inum,
                               struct ext2_inode *raw) {
    if (inum == 0) return -EINVAL;

    /* FIXED (v4.2.5): BUG-EXT2-BOUNDS — validate inode number against
     * total inode count to prevent out-of-bounds bitmap access. */
    if (inum > sbi->sb_raw->s_inodes_count) return -EINVAL;

    /* Validate inode_size: zero or larger than block_size would cause
     * division by zero or incorrect calculation (inodes_per_block = 0) */
    if (sbi->inode_size == 0 || sbi->inode_size > sbi->block_size)
        return -EINVAL;

    uint32_t group = inode_group(sbi, inum);
    uint32_t index = inode_index(sbi, inum);

    if (group >= sbi->num_groups) return -EINVAL;

    uint32_t inode_table_block = sbi->gd[group].bg_inode_table;
    uint32_t inodes_per_block = sbi->block_size / sbi->inode_size;
    uint32_t block_offset = index / inodes_per_block;
    uint32_t offset_in_block = (index % inodes_per_block) * sbi->inode_size;

    uint8_t *block_buf = (uint8_t *)kmalloc(sbi->block_size);
    if (!block_buf) return -ENOMEM;

    if (read_block(sbi->bdev, sbi->block_size,
                   inode_table_block + block_offset, block_buf) < 0) {
        kfree(block_buf);
        return -EIO;
    }

    /* FIXED (v4.5.1): P1-EXT2-INODESZ — clamp the copy to the size of
     * struct ext2_inode (128).  Modern mkfs.ext2 defaults to 256-byte
     * inodes; copying the full s_inode_size into a 128-byte struct
     * overflows into ext2_inode_info.{inode_num,sbi} (observed: sbi set
     * to NULL → #GP on sbi->block_size).  We only use the first 128
     * bytes, so clamp both read and write. */
    size_t copy_len = sbi->inode_size;
    if (copy_len > sizeof(struct ext2_inode)) copy_len = sizeof(struct ext2_inode);
    memcpy(raw, block_buf + offset_in_block, copy_len);
    kfree(block_buf);
    return 0;
}

/*
 * Write an inode back to disk.
 */
static int ext2_write_inode_raw(struct ext2_sb_info *sbi, uint32_t inum,
                                const struct ext2_inode *raw) {
    if (inum == 0) return -EINVAL;

    /* FIXED (v4.2.5): BUG-EXT2-BOUNDS — validate inode number against
     * total inode count. */
    if (inum > sbi->sb_raw->s_inodes_count) return -EINVAL;

    uint32_t group = inode_group(sbi, inum);
    uint32_t index = inode_index(sbi, inum);

    if (group >= sbi->num_groups) return -EINVAL;

    uint32_t inode_table_block = sbi->gd[group].bg_inode_table;
    uint32_t inodes_per_block = sbi->block_size / sbi->inode_size;
    uint32_t block_offset = index / inodes_per_block;
    uint32_t offset_in_block = (index % inodes_per_block) * sbi->inode_size;

    uint8_t *block_buf = (uint8_t *)kmalloc(sbi->block_size);
    if (!block_buf) return -ENOMEM;

    /* Read the entire block first, then modify the inode portion */
    if (read_block(sbi->bdev, sbi->block_size,
                   inode_table_block + block_offset, block_buf) < 0) {
        kfree(block_buf);
        return -EIO;
    }

    /* P1-EXT2-INODESZ — clamp to struct ext2_inode size (see read path). */
    size_t copy_len = sbi->inode_size;
    if (copy_len > sizeof(struct ext2_inode)) copy_len = sizeof(struct ext2_inode);
    memcpy(block_buf + offset_in_block, raw, copy_len);

    if (write_block(sbi->bdev, sbi->block_size,
                    inode_table_block + block_offset, block_buf) < 0) {
        kfree(block_buf);
        return -EIO;
    }

    kfree(block_buf);
    return 0;
}

/*
 * Read a data block from the filesystem.
 * Handles direct blocks, single indirect, double indirect, and triple
 * indirect blocks.  FIXED (v4.3.4): EXT2-001.
 */
static int ext2_read_data_block(struct ext2_sb_info *sbi,
                                const struct ext2_inode *raw,
                                uint32_t logical_block, void *buf) {
    uint32_t block_size = sbi->block_size;
    uint32_t ptrs_per_block = block_size / 4;

    /* Direct blocks */
    if (logical_block < EXT2_NDIR_BLOCKS) {
        uint32_t blk = raw->i_block[logical_block];
        /* FIXED (v4.1.4): Sparse blocks (blk==0) should be zero-filled, not
         * return -EIO.  This is standard POSIX behaviour: reads from holes
         * in sparse files return zero-filled buffers.  (BUG 3.12) */
        if (blk == 0) {
            memset(buf, 0, block_size);
            return 0;
        }
        /* FIXED (v4.2.5): BUG-EXT2-BOUNDS — validate block number against
         * total block count to prevent out-of-bounds device access. */
        if (blk >= sbi->sb_raw->s_blocks_count) return -EIO;
        return read_block(sbi->bdev, block_size, blk, buf);
    }

    /* Single indirect */
    logical_block -= EXT2_NDIR_BLOCKS;
    if (logical_block < ptrs_per_block) {
        uint32_t ind_blk = raw->i_block[EXT2_IND_BLOCK];
        /* FIXED (v4.1.4): Zero-fill for sparse blocks through indirect
         * pointer.  If the indirect block itself doesn't exist, the entire
         * range is a hole.  (BUG 3.12) */
        if (ind_blk == 0) {
            memset(buf, 0, block_size);
            return 0;
        }

        /* FIXED (v4.2.5): BUG-EXT2-BOUNDS — validate indirect block pointer. */
        if (ind_blk >= sbi->sb_raw->s_blocks_count) return -EIO;

        uint32_t *ind_buf = (uint32_t *)kmalloc(block_size);
        if (!ind_buf) return -ENOMEM;

        if (read_block(sbi->bdev, block_size, ind_blk, ind_buf) < 0) {
            kfree(ind_buf);
            return -EIO;
        }

        uint32_t blk = ind_buf[logical_block];
        kfree(ind_buf);

        if (blk == 0) {
            memset(buf, 0, block_size);
            return 0;
        }
        /* FIXED (v4.2.5): BUG-EXT2-BOUNDS — validate resolved block number. */
        if (blk >= sbi->sb_raw->s_blocks_count) return -EIO;
        return read_block(sbi->bdev, block_size, blk, buf);
    }

    /* Double indirect */
    logical_block -= ptrs_per_block;
    if (logical_block < ptrs_per_block * ptrs_per_block) {
        uint32_t dind_blk = raw->i_block[EXT2_DIND_BLOCK];
        /* FIXED (v4.1.4): Zero-fill for sparse blocks through double
         * indirect pointer.  (BUG 3.12) */
        if (dind_blk == 0) {
            memset(buf, 0, block_size);
            return 0;
        }

        /* FIXED (v4.2.5): BUG-EXT2-BOUNDS — validate double-indirect block pointer. */
        if (dind_blk >= sbi->sb_raw->s_blocks_count) return -EIO;

        /* Read the double-indirect block (array of single-indirect pointers) */
        uint32_t *dind_buf = (uint32_t *)kmalloc(block_size);
        if (!dind_buf) return -ENOMEM;

        if (read_block(sbi->bdev, block_size, dind_blk, dind_buf) < 0) {
            kfree(dind_buf);
            return -EIO;
        }

        /* Index into the double-indirect array */
        uint32_t dind_idx = logical_block / ptrs_per_block;
        uint32_t ind_idx  = logical_block % ptrs_per_block;

        uint32_t ind_blk = dind_buf[dind_idx];
        if (ind_blk == 0) {
            kfree(dind_buf);
            memset(buf, 0, block_size);
            return 0;
        }

        /* FIXED (v4.2.5): BUG-EXT2-BOUNDS — validate single-indirect block pointer. */
        if (ind_blk >= sbi->sb_raw->s_blocks_count) {
            kfree(dind_buf);
            return -EIO;
        }

        /* Read the single-indirect block */
        uint32_t *ind_buf = (uint32_t *)kmalloc(block_size);
        if (!ind_buf) {
            kfree(dind_buf);
            return -ENOMEM;
        }

        int ret = read_block(sbi->bdev, block_size, ind_blk, ind_buf);
        kfree(dind_buf);

        if (ret < 0) {
            kfree(ind_buf);
            return -EIO;
        }

        uint32_t blk = ind_buf[ind_idx];
        kfree(ind_buf);

        if (blk == 0) {
            memset(buf, 0, block_size);
            return 0;
        }
        /* FIXED (v4.2.5): BUG-EXT2-BOUNDS — validate resolved block number. */
        if (blk >= sbi->sb_raw->s_blocks_count) return -EIO;
        return read_block(sbi->bdev, block_size, blk, buf);
    }

    /* FIXED (v4.3.4): EXT2-001 — Triple indirect block support.
     * Previously EXT2 only supported direct + single/double indirect blocks,
     * limiting files to ~4GB (assuming 4KB blocks).  Triple indirect blocks
     * (inode->i_block[14]) raise this limit to ~4TB. */
    logical_block -= ptrs_per_block * ptrs_per_block;

    uint32_t tind_blk = raw->i_block[EXT2_TIND_BLOCK];
    /* Zero-fill for sparse blocks through triple indirect pointer. */
    if (tind_blk == 0) {
        memset(buf, 0, block_size);
        return 0;
    }

    /* FIXED (v4.2.5): BUG-EXT2-BOUNDS — validate triple-indirect block pointer. */
    if (tind_blk >= sbi->sb_raw->s_blocks_count) return -EIO;

    /* Level 1: Read the triple-indirect block (array of double-indirect pointers) */
    uint32_t *tind_buf = (uint32_t *)kmalloc(block_size);
    if (!tind_buf) return -ENOMEM;

    if (read_block(sbi->bdev, block_size, tind_blk, tind_buf) < 0) {
        kfree(tind_buf);
        return -EIO;
    }

    uint32_t tind_idx = logical_block / (ptrs_per_block * ptrs_per_block);
    uint32_t dind_blk = tind_buf[tind_idx];
    kfree(tind_buf);

    if (dind_blk == 0) {
        memset(buf, 0, block_size);
        return 0;
    }

    /* FIXED (v4.2.5): BUG-EXT2-BOUNDS — validate double-indirect block pointer. */
    if (dind_blk >= sbi->sb_raw->s_blocks_count) return -EIO;

    /* Level 2: Read the double-indirect block (array of single-indirect pointers) */
    uint32_t *dind_buf = (uint32_t *)kmalloc(block_size);
    if (!dind_buf) return -ENOMEM;

    if (read_block(sbi->bdev, block_size, dind_blk, dind_buf) < 0) {
        kfree(dind_buf);
        return -EIO;
    }

    uint32_t dind_idx = (logical_block / ptrs_per_block) % ptrs_per_block;
    uint32_t ind_blk = dind_buf[dind_idx];
    kfree(dind_buf);

    if (ind_blk == 0) {
        memset(buf, 0, block_size);
        return 0;
    }

    /* FIXED (v4.2.5): BUG-EXT2-BOUNDS — validate single-indirect block pointer. */
    if (ind_blk >= sbi->sb_raw->s_blocks_count) return -EIO;

    /* Level 3: Read the single-indirect block (array of data block pointers) */
    uint32_t *ind_buf = (uint32_t *)kmalloc(block_size);
    if (!ind_buf) return -ENOMEM;

    if (read_block(sbi->bdev, block_size, ind_blk, ind_buf) < 0) {
        kfree(ind_buf);
        return -EIO;
    }

    uint32_t ind_idx = logical_block % ptrs_per_block;
    uint32_t blk = ind_buf[ind_idx];
    kfree(ind_buf);

    if (blk == 0) {
        memset(buf, 0, block_size);
        return 0;
    }
    /* FIXED (v4.2.5): BUG-EXT2-BOUNDS — validate resolved block number. */
    if (blk >= sbi->sb_raw->s_blocks_count) return -EIO;
    return read_block(sbi->bdev, block_size, blk, buf);

    /* Beyond triple indirect — file too large */
    return -EFBIG;
}

/*
 * Write a data block to the filesystem.
 * Handles direct blocks, single indirect, double indirect, and triple
 * indirect blocks.  FIXED (v4.3.4): EXT2-001.
 */
static int ext2_write_data_block(struct ext2_sb_info *sbi,
                                 struct ext2_inode *raw,
                                 uint32_t logical_block, const void *buf) {
    uint32_t block_size = sbi->block_size;
    uint32_t ptrs_per_block = block_size / 4;

    if (logical_block < EXT2_NDIR_BLOCKS) {
        uint32_t blk = raw->i_block[logical_block];
        if (blk == 0) return -EIO; /* block not allocated */
        /* FIXED (v4.2.5): BUG-EXT2-BOUNDS — validate block number. */
        if (blk >= sbi->sb_raw->s_blocks_count) return -EIO;
        return write_block(sbi->bdev, block_size, blk, buf);
    }

    /* Single indirect write */
    logical_block -= EXT2_NDIR_BLOCKS;
    if (logical_block < ptrs_per_block) {
        uint32_t ind_blk = raw->i_block[EXT2_IND_BLOCK];
        if (ind_blk == 0) return -EIO;

        /* FIXED (v4.2.5): BUG-EXT2-BOUNDS — validate indirect block pointer. */
        if (ind_blk >= sbi->sb_raw->s_blocks_count) return -EIO;

        uint32_t *ind_buf = (uint32_t *)kmalloc(block_size);
        if (!ind_buf) return -ENOMEM;

        if (read_block(sbi->bdev, block_size, ind_blk, ind_buf) < 0) {
            kfree(ind_buf);
            return -EIO;
        }

        uint32_t blk = ind_buf[logical_block];
        if (blk == 0) {
            kfree(ind_buf);
            return -EIO;
        }

        /* FIXED (v4.2.5): BUG-EXT2-BOUNDS — validate resolved block number. */
        if (blk >= sbi->sb_raw->s_blocks_count) {
            kfree(ind_buf);
            return -EIO;
        }

        int ret = write_block(sbi->bdev, block_size, blk, buf);
        kfree(ind_buf);
        return ret;
    }

    /* FIXED (v4.3.4): EXT2-001 — Double indirect write */
    logical_block -= ptrs_per_block;
    if (logical_block < ptrs_per_block * ptrs_per_block) {
        uint32_t dind_blk = raw->i_block[EXT2_DIND_BLOCK];
        if (dind_blk == 0) return -EIO;

        /* FIXED (v4.2.5): BUG-EXT2-BOUNDS — validate double-indirect block pointer. */
        if (dind_blk >= sbi->sb_raw->s_blocks_count) return -EIO;

        uint32_t *dind_buf = (uint32_t *)kmalloc(block_size);
        if (!dind_buf) return -ENOMEM;

        if (read_block(sbi->bdev, block_size, dind_blk, dind_buf) < 0) {
            kfree(dind_buf);
            return -EIO;
        }

        uint32_t dind_idx = logical_block / ptrs_per_block;
        uint32_t ind_blk = dind_buf[dind_idx];
        kfree(dind_buf);

        if (ind_blk == 0) return -EIO;

        /* FIXED (v4.2.5): BUG-EXT2-BOUNDS — validate single-indirect block pointer. */
        if (ind_blk >= sbi->sb_raw->s_blocks_count) return -EIO;

        uint32_t *ind_buf = (uint32_t *)kmalloc(block_size);
        if (!ind_buf) return -ENOMEM;

        if (read_block(sbi->bdev, block_size, ind_blk, ind_buf) < 0) {
            kfree(ind_buf);
            return -EIO;
        }

        uint32_t ind_idx = logical_block % ptrs_per_block;
        uint32_t blk = ind_buf[ind_idx];
        kfree(ind_buf);

        if (blk == 0) return -EIO;

        /* FIXED (v4.2.5): BUG-EXT2-BOUNDS — validate resolved block number. */
        if (blk >= sbi->sb_raw->s_blocks_count) return -EIO;
        return write_block(sbi->bdev, block_size, blk, buf);
    }

    /* FIXED (v4.3.4): EXT2-001 — Triple indirect write */
    logical_block -= ptrs_per_block * ptrs_per_block;

    uint32_t tind_blk = raw->i_block[EXT2_TIND_BLOCK];
    if (tind_blk == 0) return -EIO;

    /* FIXED (v4.2.5): BUG-EXT2-BOUNDS — validate triple-indirect block pointer. */
    if (tind_blk >= sbi->sb_raw->s_blocks_count) return -EIO;

    /* Level 1: Triple indirect → Double indirect */
    uint32_t *tind_buf = (uint32_t *)kmalloc(block_size);
    if (!tind_buf) return -ENOMEM;

    if (read_block(sbi->bdev, block_size, tind_blk, tind_buf) < 0) {
        kfree(tind_buf);
        return -EIO;
    }

    uint32_t tind_idx = logical_block / (ptrs_per_block * ptrs_per_block);
    uint32_t dind_blk = tind_buf[tind_idx];
    kfree(tind_buf);

    if (dind_blk == 0) return -EIO;

    /* FIXED (v4.2.5): BUG-EXT2-BOUNDS — validate double-indirect block pointer. */
    if (dind_blk >= sbi->sb_raw->s_blocks_count) return -EIO;

    /* Level 2: Double indirect → Single indirect */
    uint32_t *dind_buf = (uint32_t *)kmalloc(block_size);
    if (!dind_buf) return -ENOMEM;

    if (read_block(sbi->bdev, block_size, dind_blk, dind_buf) < 0) {
        kfree(dind_buf);
        return -EIO;
    }

    uint32_t dind_idx = (logical_block / ptrs_per_block) % ptrs_per_block;
    uint32_t ind_blk = dind_buf[dind_idx];
    kfree(dind_buf);

    if (ind_blk == 0) return -EIO;

    /* FIXED (v4.2.5): BUG-EXT2-BOUNDS — validate single-indirect block pointer. */
    if (ind_blk >= sbi->sb_raw->s_blocks_count) return -EIO;

    /* Level 3: Single indirect → Data block */
    uint32_t *ind_buf = (uint32_t *)kmalloc(block_size);
    if (!ind_buf) return -ENOMEM;

    if (read_block(sbi->bdev, block_size, ind_blk, ind_buf) < 0) {
        kfree(ind_buf);
        return -EIO;
    }

    uint32_t ind_idx = logical_block % ptrs_per_block;
    uint32_t blk = ind_buf[ind_idx];
    kfree(ind_buf);

    if (blk == 0) return -EIO;

    /* FIXED (v4.2.5): BUG-EXT2-BOUNDS — validate resolved block number. */
    if (blk >= sbi->sb_raw->s_blocks_count) return -EIO;
    return write_block(sbi->bdev, block_size, blk, buf);

    /* Beyond triple indirect — file too large */
    return -EFBIG;
}

/*
 * Allocate a new block (simplified: just returns the next free block).
 * In a real implementation this would search the block bitmap.
 * For now, we use a simple counter.
 * Protected by ext2_alloc_lock for SMP safety.
 */
static spinlock_t ext2_alloc_lock_ = {0};

static inline void ext2_alloc_lock(void) {
    spin_lock(&ext2_alloc_lock_);
}

static inline void ext2_alloc_unlock(void) {
    spin_unlock(&ext2_alloc_lock_);
}

static uint32_t ext2_alloc_block(struct ext2_sb_info *sbi) {
    ext2_alloc_lock();
    /* Find the last allocated block by scanning block bitmaps */
    /* This is a simplistic approach — for real use, maintain free lists */
    uint32_t group = 0;
    for (group = 0; group < sbi->num_groups; group++) {
        if (sbi->gd[group].bg_free_blocks_count > 0) {
            /* Read the block bitmap to find a free block */
            uint32_t bitmap_block = sbi->gd[group].bg_block_bitmap;
            uint8_t *bitmap = (uint8_t *)kmalloc(sbi->block_size);
            if (!bitmap) { ext2_alloc_unlock(); return 0; }

            if (read_block(sbi->bdev, sbi->block_size, bitmap_block, bitmap) < 0) {
                kfree(bitmap);
                ext2_alloc_unlock();
                return 0;
            }

            uint32_t blocks_in_group = sbi->blocks_per_group;
            /* FIXED (v4.5.1): P1-EXT2-SMALLIMG — clamp the bitmap scan to
             * the actual block count.  For a small image (s_blocks_count <
             * s_blocks_per_group, e.g. a 512-block test image with the
             * default 8192 blocks-per-group), the old scan walked the whole
             * bitmap and found "free" bits past the last real block,
             * allocating out-of-range block numbers (observed: block 980 on
             * a 512-block image → #GP in write_block). */
            {
                uint32_t group_start = group * sbi->blocks_per_group;
                uint32_t remaining = sbi->sb_raw->s_blocks_count - group_start;
                if (blocks_in_group > remaining) blocks_in_group = remaining;
            }
            uint32_t found = 0;
            for (uint32_t i = 0; i < blocks_in_group && i < sbi->block_size * 8; i++) {
                uint32_t byte_idx = i / 8;
                uint32_t bit_idx  = i % 8;
                if (!(bitmap[byte_idx] & (1u << bit_idx))) {
                    /* Found a free block — mark it used */
                    bitmap[byte_idx] |= (uint8_t)(1u << bit_idx);
                    write_block(sbi->bdev, sbi->block_size, bitmap_block, bitmap);
                    sbi->gd[group].bg_free_blocks_count--;
                    ext2_write_gd(sbi, group);  /* FIXED (v4.1.4): sync GD to disk (BUG 4.11) */
                    found = group * sbi->blocks_per_group + i + sbi->first_data_block;
                    kfree(bitmap);
                    ext2_alloc_unlock();
                    return found;
                }
            }
            kfree(bitmap);
        }
    }
    ext2_alloc_unlock();
    return 0; /* no free blocks */
}

/*
 * Allocate a new inode.
 */
static uint32_t ext2_alloc_inode(struct ext2_sb_info *sbi) {
    ext2_alloc_lock();
    uint32_t group;
    for (group = 0; group < sbi->num_groups; group++) {
        if (sbi->gd[group].bg_free_inodes_count > 0) {
            uint32_t bitmap_block = sbi->gd[group].bg_inode_bitmap;
            uint8_t *bitmap = (uint8_t *)kmalloc(sbi->block_size);
            if (!bitmap) { ext2_alloc_unlock(); return 0; }

            if (read_block(sbi->bdev, sbi->block_size, bitmap_block, bitmap) < 0) {
                kfree(bitmap);
                ext2_alloc_unlock();
                return 0;
            }

            uint32_t inodes_in_group = sbi->inodes_per_group;
            /* FIXED (v4.5.1): P1-EXT2-SMALLIMG — clamp the inode bitmap
             * scan to the actual inode count (same class of bug as the
             * block allocator: s_inodes_per_group defaults to 8192 while a
             * small image may hold far fewer, so the scan found "free" bits
             * past the last real inode and allocated out-of-range numbers
             * → write_inode_raw walks off the inode table → #GP). */
            {
                uint32_t group_start_ino = group * sbi->inodes_per_group;
                uint32_t remaining_ino = sbi->sb_raw->s_inodes_count - group_start_ino;
                if (inodes_in_group > remaining_ino) inodes_in_group = remaining_ino;
            }
            for (uint32_t i = 0; i < inodes_in_group && i < sbi->block_size * 8; i++) {
                uint32_t byte_idx = i / 8;
                uint32_t bit_idx  = i % 8;
                if (!(bitmap[byte_idx] & (1u << bit_idx))) {
                    bitmap[byte_idx] |= (uint8_t)(1u << bit_idx);
                    write_block(sbi->bdev, sbi->block_size, bitmap_block, bitmap);
                    sbi->gd[group].bg_free_inodes_count--;
                    ext2_write_gd(sbi, group);  /* FIXED (v4.1.4): sync GD to disk (BUG 4.11) */
                    kfree(bitmap);
                    ext2_alloc_unlock();
                    return group * sbi->inodes_per_group + i + 1;
                }
            }
            kfree(bitmap);
        }
    }
    ext2_alloc_unlock();
    return 0;
}

/*
 * Free an allocated block (used for cleanup on error paths).
 */
static void ext2_free_block(struct ext2_sb_info *sbi, uint32_t blk) {
    if (blk == 0) return;
    uint32_t group = (blk - sbi->first_data_block) / sbi->blocks_per_group;
    uint32_t index = (blk - sbi->first_data_block) % sbi->blocks_per_group;
    if (group >= sbi->num_groups) return;

    uint32_t bitmap_block = sbi->gd[group].bg_block_bitmap;
    uint8_t *bitmap = (uint8_t *)kmalloc(sbi->block_size);
    if (!bitmap) return;

    if (read_block(sbi->bdev, sbi->block_size, bitmap_block, bitmap) < 0) {
        kfree(bitmap);
        return;
    }

    uint32_t byte_idx = index / 8;
    uint32_t bit_idx  = index % 8;
    bitmap[byte_idx] &= (uint8_t)~(1u << bit_idx);
    write_block(sbi->bdev, sbi->block_size, bitmap_block, bitmap);
    sbi->gd[group].bg_free_blocks_count++;
    ext2_write_gd(sbi, group);  /* FIXED (v4.1.4): sync GD to disk (BUG 4.11) */
    kfree(bitmap);
}

/*
 * Free an allocated inode (used for cleanup on error paths).
 */
static void ext2_free_inode(struct ext2_sb_info *sbi, uint32_t ino) {
    if (ino == 0) return;
    uint32_t group = (ino - 1) / sbi->inodes_per_group;
    uint32_t index = (ino - 1) % sbi->inodes_per_group;
    if (group >= sbi->num_groups) return;

    uint32_t bitmap_block = sbi->gd[group].bg_inode_bitmap;
    uint8_t *bitmap = (uint8_t *)kmalloc(sbi->block_size);
    if (!bitmap) return;

    if (read_block(sbi->bdev, sbi->block_size, bitmap_block, bitmap) < 0) {
        kfree(bitmap);
        return;
    }

    uint32_t byte_idx = index / 8;
    uint32_t bit_idx  = index % 8;
    bitmap[byte_idx] &= (uint8_t)~(1u << bit_idx);
    write_block(sbi->bdev, sbi->block_size, bitmap_block, bitmap);
    sbi->gd[group].bg_free_inodes_count++;
    ext2_write_gd(sbi, group);  /* FIXED (v4.1.4): sync GD to disk (BUG 4.11) */
    kfree(bitmap);
}

/*
 * FIXED (v4.3.4): EXT2-001 — Allocate and resolve a data block through
 * the indirect chain for writing.  Creates intermediate indirect blocks
 * (single, double, triple) as needed.  The newly allocated data block
 * is zero-filled on disk.
 *
 * Returns the physical block number on success, 0 on failure.
 */
static uint32_t ext2_alloc_block_indirect(struct ext2_sb_info *sbi,
                                          struct ext2_inode *raw,
                                          uint32_t logical_block) {
    uint32_t block_size = sbi->block_size;
    uint32_t ptrs_per_block = block_size / 4;
    uint32_t *buf;
    uint32_t blk;

    /* --- Direct blocks --- */
    if (logical_block < EXT2_NDIR_BLOCKS) {
        if (raw->i_block[logical_block] == 0) {
            blk = ext2_alloc_block(sbi);
            if (blk == 0) return 0;
            raw->i_block[logical_block] = blk;
            raw->i_blocks += (block_size / 512);
            /* Zero the new block */
            uint8_t *zb = (uint8_t *)kmalloc(block_size);
            if (zb) {
                memset(zb, 0, block_size);
                write_block(sbi->bdev, block_size, blk, zb);
                kfree(zb);
            }
        }
        return raw->i_block[logical_block];
    }
    logical_block -= EXT2_NDIR_BLOCKS;

    /* --- Single indirect --- */
    if (logical_block < ptrs_per_block) {
        if (raw->i_block[EXT2_IND_BLOCK] == 0) {
            blk = ext2_alloc_block(sbi);
            if (blk == 0) return 0;
            raw->i_block[EXT2_IND_BLOCK] = blk;
            raw->i_blocks += (block_size / 512);
            uint8_t *zb = (uint8_t *)kmalloc(block_size);
            if (zb) {
                memset(zb, 0, block_size);
                write_block(sbi->bdev, block_size, blk, zb);
                kfree(zb);
            }
        }
        buf = (uint32_t *)kmalloc(block_size);
        if (!buf) return 0;
        if (read_block(sbi->bdev, block_size, raw->i_block[EXT2_IND_BLOCK], buf) < 0) {
            kfree(buf);
            return 0;
        }
        if (buf[logical_block] == 0) {
            blk = ext2_alloc_block(sbi);
            if (blk == 0) { kfree(buf); return 0; }
            buf[logical_block] = blk;
            raw->i_blocks += (block_size / 512);
            write_block(sbi->bdev, block_size, raw->i_block[EXT2_IND_BLOCK], buf);
            uint8_t *zb = (uint8_t *)kmalloc(block_size);
            if (zb) {
                memset(zb, 0, block_size);
                write_block(sbi->bdev, block_size, blk, zb);
                kfree(zb);
            }
        }
        blk = buf[logical_block];
        kfree(buf);
        return blk;
    }
    logical_block -= ptrs_per_block;

    /* --- Double indirect --- */
    if (logical_block < ptrs_per_block * ptrs_per_block) {
        uint32_t dind_idx = logical_block / ptrs_per_block;
        uint32_t ind_idx  = logical_block % ptrs_per_block;

        /* Allocate double-indirect block if needed */
        if (raw->i_block[EXT2_DIND_BLOCK] == 0) {
            blk = ext2_alloc_block(sbi);
            if (blk == 0) return 0;
            raw->i_block[EXT2_DIND_BLOCK] = blk;
            raw->i_blocks += (block_size / 512);
            uint8_t *zb = (uint8_t *)kmalloc(block_size);
            if (zb) { memset(zb, 0, block_size); write_block(sbi->bdev, block_size, blk, zb); kfree(zb); }
        }

        buf = (uint32_t *)kmalloc(block_size);
        if (!buf) return 0;
        if (read_block(sbi->bdev, block_size, raw->i_block[EXT2_DIND_BLOCK], buf) < 0) {
            kfree(buf); return 0;
        }

        /* Allocate single-indirect block if needed */
        if (buf[dind_idx] == 0) {
            blk = ext2_alloc_block(sbi);
            if (blk == 0) { kfree(buf); return 0; }
            buf[dind_idx] = blk;
            raw->i_blocks += (block_size / 512);
            write_block(sbi->bdev, block_size, raw->i_block[EXT2_DIND_BLOCK], buf);
            uint8_t *zb = (uint8_t *)kmalloc(block_size);
            if (zb) { memset(zb, 0, block_size); write_block(sbi->bdev, block_size, blk, zb); kfree(zb); }
        }
        uint32_t ind_blk = buf[dind_idx];
        kfree(buf);

        buf = (uint32_t *)kmalloc(block_size);
        if (!buf) return 0;
        if (read_block(sbi->bdev, block_size, ind_blk, buf) < 0) {
            kfree(buf); return 0;
        }

        /* Allocate data block if needed */
        if (buf[ind_idx] == 0) {
            blk = ext2_alloc_block(sbi);
            if (blk == 0) { kfree(buf); return 0; }
            buf[ind_idx] = blk;
            raw->i_blocks += (block_size / 512);
            write_block(sbi->bdev, block_size, ind_blk, buf);
            uint8_t *zb = (uint8_t *)kmalloc(block_size);
            if (zb) { memset(zb, 0, block_size); write_block(sbi->bdev, block_size, blk, zb); kfree(zb); }
        }
        blk = buf[ind_idx];
        kfree(buf);
        return blk;
    }
    logical_block -= ptrs_per_block * ptrs_per_block;

    /* FIXED (v4.3.4): EXT2-001 — Triple indirect */
    {
        uint32_t tind_idx = logical_block / (ptrs_per_block * ptrs_per_block);
        uint32_t dind_idx = (logical_block / ptrs_per_block) % ptrs_per_block;
        uint32_t ind_idx  = logical_block % ptrs_per_block;

        /* Level 1: Allocate triple-indirect block if needed */
        if (raw->i_block[EXT2_TIND_BLOCK] == 0) {
            blk = ext2_alloc_block(sbi);
            if (blk == 0) return 0;
            raw->i_block[EXT2_TIND_BLOCK] = blk;
            raw->i_blocks += (block_size / 512);
            uint8_t *zb = (uint8_t *)kmalloc(block_size);
            if (zb) { memset(zb, 0, block_size); write_block(sbi->bdev, block_size, blk, zb); kfree(zb); }
        }

        buf = (uint32_t *)kmalloc(block_size);
        if (!buf) return 0;
        if (read_block(sbi->bdev, block_size, raw->i_block[EXT2_TIND_BLOCK], buf) < 0) {
            kfree(buf); return 0;
        }

        /* Level 2: Allocate double-indirect block if needed */
        if (buf[tind_idx] == 0) {
            blk = ext2_alloc_block(sbi);
            if (blk == 0) { kfree(buf); return 0; }
            buf[tind_idx] = blk;
            raw->i_blocks += (block_size / 512);
            write_block(sbi->bdev, block_size, raw->i_block[EXT2_TIND_BLOCK], buf);
            uint8_t *zb = (uint8_t *)kmalloc(block_size);
            if (zb) { memset(zb, 0, block_size); write_block(sbi->bdev, block_size, blk, zb); kfree(zb); }
        }
        uint32_t dind_blk = buf[tind_idx];
        kfree(buf);

        buf = (uint32_t *)kmalloc(block_size);
        if (!buf) return 0;
        if (read_block(sbi->bdev, block_size, dind_blk, buf) < 0) {
            kfree(buf); return 0;
        }

        /* Level 3: Allocate single-indirect block if needed */
        if (buf[dind_idx] == 0) {
            blk = ext2_alloc_block(sbi);
            if (blk == 0) { kfree(buf); return 0; }
            buf[dind_idx] = blk;
            raw->i_blocks += (block_size / 512);
            write_block(sbi->bdev, block_size, dind_blk, buf);
            uint8_t *zb = (uint8_t *)kmalloc(block_size);
            if (zb) { memset(zb, 0, block_size); write_block(sbi->bdev, block_size, blk, zb); kfree(zb); }
        }
        uint32_t ind_blk = buf[dind_idx];
        kfree(buf);

        buf = (uint32_t *)kmalloc(block_size);
        if (!buf) return 0;
        if (read_block(sbi->bdev, block_size, ind_blk, buf) < 0) {
            kfree(buf); return 0;
        }

        /* Level 4: Allocate data block if needed */
        if (buf[ind_idx] == 0) {
            blk = ext2_alloc_block(sbi);
            if (blk == 0) { kfree(buf); return 0; }
            buf[ind_idx] = blk;
            raw->i_blocks += (block_size / 512);
            write_block(sbi->bdev, block_size, ind_blk, buf);
            uint8_t *zb = (uint8_t *)kmalloc(block_size);
            if (zb) { memset(zb, 0, block_size); write_block(sbi->bdev, block_size, blk, zb); kfree(zb); }
        }
        blk = buf[ind_idx];
        kfree(buf);
        return blk;
    }

    /* Beyond triple indirect — file too large */
    return 0;
}

/* ================================================================
 * VFS file operations for ext2 files
 * ================================================================ */

static int ext2_file_open(struct inode *inode, struct file *filp) {
    (void)filp;
    if (!inode || !inode->priv) return -EINVAL;
    return 0;
}

static ssize_t ext2_file_read(struct file *filp, void *buf, size_t count,
                              off_t *offset) {
    if (!filp || !filp->inode || !filp->inode->priv) return -EINVAL;
    if (!buf || !offset) return -EINVAL;

    struct ext2_inode_info *info = (struct ext2_inode_info *)filp->inode->priv;
    struct ext2_sb_info *sbi = info->sbi;
    uint32_t file_size = info->raw.i_size;
    uint32_t block_size = sbi->block_size;

    if (*offset >= (off_t)file_size) return 0;

    size_t total_read = 0;
    uint8_t *block_buf = (uint8_t *)kmalloc(block_size);
    if (!block_buf) return -ENOMEM;

    while (count > 0 && *offset < (off_t)file_size) {
        uint32_t logical_block = (uint32_t)(*offset / block_size);
        uint32_t block_offset  = (uint32_t)(*offset % block_size);

        if (ext2_read_data_block(sbi, &info->raw, logical_block, block_buf) < 0) {
            kfree(block_buf);
            return total_read > 0 ? (ssize_t)total_read : -EIO;
        }

        size_t chunk = (size_t)(block_size - block_offset);
        if (chunk > count) chunk = count;
        if ((size_t)(*offset) + chunk > (size_t)file_size)
            chunk = (size_t)(file_size - (size_t)(*offset));

        memcpy((uint8_t *)buf + total_read, block_buf + block_offset, chunk);
        *offset += (off_t)chunk;
        total_read += chunk;
        count -= chunk;
    }

    kfree(block_buf);
    return (ssize_t)total_read;
}

static ssize_t ext2_file_write(struct file *filp, const void *buf, size_t count,
                               off_t *offset) {
    if (!filp || !filp->inode || !filp->inode->priv) return -EINVAL;
    if (!buf || !offset) return -EINVAL;

    struct ext2_inode_info *info = (struct ext2_inode_info *)filp->inode->priv;
    struct ext2_sb_info *sbi = info->sbi;
    uint32_t block_size = sbi->block_size;

    /*
     * FIXED (v4.2.0): Acquire the per-inode lock to prevent concurrent
     * writes from corrupting the file.  Without this lock, two processes
     * writing to the same file could interleave block allocation and
     * write operations, causing data loss or file corruption.
     * (BUG-FS-H3)
     */
    spin_lock(&info->write_lock);

    /*
     * FIXED (v4.3.4): EXT2-001 — Support writing beyond direct blocks
     * through the full indirect chain (single, double, triple indirect).
     * Previously limited to the first 12 direct blocks.
     */
    uint32_t ptrs_per_block = block_size / 4;
    uint32_t max_blocks = EXT2_NDIR_BLOCKS
                        + ptrs_per_block                         /* single indirect */
                        + ptrs_per_block * ptrs_per_block         /* double indirect */
                        + ptrs_per_block * ptrs_per_block * ptrs_per_block; /* FIXED (v4.3.4): EXT2-001 */
    uint64_t max_offset = (uint64_t)max_blocks * block_size;

    if ((uint64_t)(*offset) >= max_offset) {
        spin_unlock(&info->write_lock);
        return -ENOSPC;
    }

    size_t total_written = 0;
    uint8_t *block_buf = (uint8_t *)kmalloc(block_size);
    if (!block_buf) {
        spin_unlock(&info->write_lock);
        return -ENOMEM;
    }

    while (count > 0 && (uint64_t)(*offset) < max_offset) {
        uint32_t logical_block = (uint32_t)(*offset / block_size);
        uint32_t block_offset  = (uint32_t)(*offset % block_size);

        /*
         * FIXED (v4.3.4): EXT2-001 — Use ext2_alloc_block_indirect()
         * which handles allocation at all levels (direct, single, double,
         * triple indirect).  Previously only direct blocks were supported.
         */
        uint32_t phys_block = ext2_alloc_block_indirect(sbi, &info->raw, logical_block);
        if (phys_block == 0) {
            kfree(block_buf);
            spin_unlock(&info->write_lock);
            return total_written > 0 ? (ssize_t)total_written : -ENOSPC;
        }

        /* Read-modify-write for partial block writes */
        if (block_offset != 0 || count < (size_t)block_size) {
            if (ext2_read_data_block(sbi, &info->raw, logical_block, block_buf) < 0) {
                kfree(block_buf);
                spin_unlock(&info->write_lock);
                return total_written > 0 ? (ssize_t)total_written : -EIO;
            }
        }

        size_t chunk = (size_t)(block_size - block_offset);
        if (chunk > count) chunk = count;

        memcpy(block_buf + block_offset, (const uint8_t *)buf + total_written, chunk);

        if (ext2_write_data_block(sbi, &info->raw, logical_block, block_buf) < 0) {
            kfree(block_buf);
            spin_unlock(&info->write_lock);
            return total_written > 0 ? (ssize_t)total_written : -EIO;
        }

        *offset += (off_t)chunk;
        total_written += chunk;
        count -= chunk;
    }

    /* Update file size if we wrote past the end */
    if ((uint32_t)(*offset) > info->raw.i_size)
        info->raw.i_size = (uint32_t)(*offset);

    /* Write updated inode back to disk */
    int ret = ext2_write_inode_raw(sbi, info->inode_num, &info->raw);
    if (ret < 0) {
        log_printf(LOG_LEVEL_ERR, "ext2: write_inode_raw failed for inode %u (ret=%d)\n",
                   info->inode_num, ret);
    }

    kfree(block_buf);
    spin_unlock(&info->write_lock);
    return (ssize_t)total_written;
}

static int ext2_file_close(struct inode *inode, struct file *filp) {
    (void)inode; (void)filp;
    return 0;
}

/* Forward declarations */
static struct file_ops ext2_file_ops;
static struct file_ops ext2_dir_ops;

static int ext2_dir_lookup(struct inode *dir, struct dentry *dentry) {
    if (!dir || !dir->priv || !dentry) return -EINVAL;

    struct ext2_inode_info *info = (struct ext2_inode_info *)dir->priv;
    struct ext2_sb_info *sbi = info->sbi;
    uint32_t block_size = sbi->block_size;
    uint32_t dir_size = info->raw.i_size;
    const char *lookup_name = dentry->name;
    size_t lookup_len = strlen(lookup_name);

    uint8_t *block_buf = (uint8_t *)kmalloc(block_size);
    if (!block_buf) return -ENOMEM;

    /* Iterate through directory blocks */
    for (uint32_t off = 0; off < dir_size; ) {
        uint32_t logical_block = off / block_size;
        uint32_t block_offset  = off % block_size;

        if (ext2_read_data_block(sbi, &info->raw, logical_block, block_buf) < 0) {
            kfree(block_buf);
            return -EIO;
        }

        /* Parse directory entries */
        while (block_offset < block_size) {
            /* Bounds check: ensure offset hasn't gone past directory size */
            if (off >= dir_size) {
                kfree(block_buf);
                return -ENOENT;
            }

            /*
             * FIXED (v4.1.8): Validate rec_len BEFORE accessing de->inode
             * or de->name_len. If rec_len is 0, the directory entry is
             * corrupted and accessing other fields may read garbage.
             * (C-4: rec_len=0 still accesses de->inode)
             */
            struct ext2_dir_entry *de = (struct ext2_dir_entry *)(block_buf + block_offset);
            if (de->rec_len == 0) {
                /* rec_len=0: corrupted entry, treat as end of directory */
                kfree(block_buf);
                return -ENOENT;
            }
            if (de->inode == 0) {
                /* Skip deleted/unused entries */
                off += de->rec_len;
                block_offset += de->rec_len;
                continue;
            }

            if (de->name_len == lookup_len &&
                strncmp(de->name, lookup_name, lookup_len) == 0) {
                /*
                 * FIXED (v4.1.8): Validate inode number before use.
                 * Inode 0 is reserved (means "no inode"), and inode
                 * numbers must be <= sbi->sb_raw->s_inodes_count.
                 * (M-13: invalid inode number not validated)
                 */
                if (de->inode == 0 || de->inode > sbi->sb_raw->s_inodes_count) {
                    kfree(block_buf);
                    return -ENOENT;
                }

                /* Found the entry — create an inode for it */
                struct ext2_inode_info *child_info = (struct ext2_inode_info *)
                    kmalloc(sizeof(*child_info));
                if (!child_info) {
                    kfree(block_buf);
                    return -ENOMEM;
                }
                memset(child_info, 0, sizeof(*child_info));
                child_info->inode_num = de->inode;
                child_info->sbi = sbi;
                /* FIXED (v4.2.5): BUG-EXT2-WRITELOCK — initialize per-inode write lock */
                spin_init(&child_info->write_lock);

                if (ext2_read_inode_raw(sbi, de->inode, &child_info->raw) < 0) {
                    kfree(child_info);
                    kfree(block_buf);
                    return -EIO;
                }

                struct inode *child_inode = (struct inode *)kmalloc(sizeof(*child_inode));
                if (!child_inode) {
                    kfree(child_info);
                    kfree(block_buf);
                    return -ENOMEM;
                }
                memset(child_inode, 0, sizeof(*child_inode));

                /* Copy the name */
                char *name_copy = (char *)kmalloc(de->name_len + 1);
                if (!name_copy) {
                    kfree(child_inode);
                    kfree(child_info);
                    kfree(block_buf);
                    return -ENOMEM;
                }
                memcpy(name_copy, de->name, de->name_len);
                name_copy[de->name_len] = '\0';

                child_inode->name  = name_copy;
                child_inode->priv  = child_info;
                child_inode->dentry = dentry;

                /* Assign operations based on type */
                if (child_info->raw.i_mode & EXT2_S_IFDIR) {
                    child_inode->ops    = &ext2_dir_ops;
                    child_inode->is_dir = 1;
                } else {
                    child_inode->ops    = &ext2_file_ops;
                    child_inode->is_dir = 0;
                }
                /* P1-NLINK: real on-disk hard-link count */
                child_inode->nlink = child_info->raw.i_links_count;
                dentry->inode = child_inode;

                kfree(block_buf);
                return 0;
            }

            off += de->rec_len;
            block_offset += de->rec_len;
        }
    }

    kfree(block_buf);
    return -ENOENT;
}

/* ================================================================
 * VFS file operations tables
 * ================================================================ */

static struct file_ops ext2_file_ops = {
    .open   = ext2_file_open,
    .read   = ext2_file_read,
    .write  = ext2_file_write,
    .close  = ext2_file_close,
    .lookup = NULL,
};

/* Forward declarations for the dir-op adapters (defined after ext2_create) */
static int ext2_ops_create(struct inode *dir, const char *name, int flags);
static int ext2_ops_mkdir(struct inode *dir, const char *name);
static int ext2_ops_rmdir(struct inode *dir, const char *name);
static int ext2_ops_unlink(struct inode *dir, const char *name);
static int ext2_ops_rename(struct inode *olddir, const char *oldname,
                           struct inode *newdir, const char *newname);

static struct file_ops ext2_dir_ops = {
    .open   = ext2_file_open,
    .read   = NULL,    /* directories use readdir, not read */
    .write  = NULL,
    .close  = ext2_file_close,
    .lookup = ext2_dir_lookup,
    .create = ext2_ops_create,
    .mkdir  = ext2_ops_mkdir,
    .rmdir  = ext2_ops_rmdir,
    .unlink = ext2_ops_unlink,
    .rename = ext2_ops_rename,
};

/* ================================================================
 * Public API
 * ================================================================ */

/*
 * ext2_read_inode_sbi: Read an inode given an sbi directly.
 * Internal helper used during mount (before super_block is ready).
 */
static struct inode *ext2_read_inode_sbi(struct ext2_sb_info *sbi, uint32_t inum) {
    struct ext2_inode_info *info = (struct ext2_inode_info *)
        kmalloc(sizeof(*info));
    if (!info) return NULL;
    memset(info, 0, sizeof(*info));
    info->inode_num = inum;
    info->sbi = sbi;
    /* FIXED (v4.2.5): BUG-EXT2-WRITELOCK — initialize per-inode write lock */
    spin_init(&info->write_lock);

    if (ext2_read_inode_raw(sbi, inum, &info->raw) < 0) {
        kfree(info);
        return NULL;
    }

    struct inode *inode = (struct inode *)kmalloc(sizeof(*inode));
    if (!inode) {
        kfree(info);
        return NULL;
    }
    memset(inode, 0, sizeof(*inode));
    inode->heap_allocated = 1;  /* FIXED (v4.5.0): P1-INODE-LEAK */

    inode->name  = NULL;
    inode->priv  = info;
    inode->ops   = (info->raw.i_mode & EXT2_S_IFDIR) ? &ext2_dir_ops : &ext2_file_ops;
    inode->is_dir = (info->raw.i_mode & EXT2_S_IFDIR) ? 1 : 0;

    return inode;
}

/*
 * ext2_read_inode: Read an inode from the filesystem and populate
 * a VFS inode structure. Used by external callers.
 * @sb: super_block
 * @inum: inode number (1-based)
 * Returns a VFS inode on success, NULL on failure.
 */
struct inode *ext2_read_inode(struct super_block *sb, uint32_t inum) {
    if (!sb || !sb->sb_data) return NULL;
    struct ext2_sb_info *sbi = (struct ext2_sb_info *)sb->sb_data;
    return ext2_read_inode_sbi(sbi, inum);
}

/*
 * ext2_readdir: Read directory entries.
 * @dir: VFS inode for the directory
 * @buf: output buffer for directory entries
 * @bufsize: size of output buffer
 * @offset: position in the directory (incremented by caller)
 * Returns number of bytes written, 0 for EOF, negative on error.
 *
 * Output format: each entry is a ext2_dir_entry structure.
 */
ssize_t ext2_readdir(struct inode *dir, void *buf, size_t bufsize,
                     off_t *offset) {
    if (!dir || !dir->priv || !buf || !offset) return -EINVAL;

    struct ext2_inode_info *info = (struct ext2_inode_info *)dir->priv;
    struct ext2_sb_info *sbi = info->sbi;
    uint32_t block_size = sbi->block_size;
    uint32_t dir_size = info->raw.i_size;

    if (*offset >= (off_t)dir_size) return 0;

    uint8_t *block_buf = (uint8_t *)kmalloc(block_size);
    if (!block_buf) return -ENOMEM;

    size_t total = 0;
    uint32_t pos = (uint32_t)(*offset);

    while (pos < dir_size && total < bufsize) {
        uint32_t logical_block = pos / block_size;
        uint32_t block_offset  = pos % block_size;

        if (ext2_read_data_block(sbi, &info->raw, logical_block, block_buf) < 0) {
            kfree(block_buf);
            return total > 0 ? (ssize_t)total : -EIO;
        }

        while (block_offset < block_size && total < bufsize) {
            /* Bounds check: ensure offset hasn't gone past directory size */
            if (pos >= dir_size) {
                kfree(block_buf);
                *offset = (off_t)pos;
                return (ssize_t)total;
            }

            /*
             * FIXED (v4.1.8): Validate rec_len BEFORE accessing de->inode
             * or de->name_len. Same fix as ext2_lookup().
             * (C-4: rec_len=0 still accesses de->inode)
             */
            struct ext2_dir_entry *de = (struct ext2_dir_entry *)(block_buf + block_offset);

            if (de->rec_len == 0) {
                /* rec_len=0: corrupted entry, end of directory */
                kfree(block_buf);
                *offset = (off_t)pos;
                return (ssize_t)total;
            }
            if (de->inode == 0) {
                /* Skip deleted/unused entries */
                pos += de->rec_len;
                block_offset += de->rec_len;
                continue;
            }

            uint16_t entry_size = rec_len_for_name(de->name_len);
            if (total + entry_size > bufsize) {
                /* Buffer full — stop here */
                kfree(block_buf);
                *offset = (off_t)pos;
                return (ssize_t)total;
            }

            /* Copy the entry to user buffer */
            struct ext2_dir_entry *out = (struct ext2_dir_entry *)((uint8_t *)buf + total);
            out->inode    = de->inode;
            out->rec_len  = entry_size;
            out->name_len = de->name_len;
            out->file_type = de->file_type;
            memcpy(out->name, de->name, de->name_len);

            total += entry_size;
            pos += de->rec_len;
            block_offset += de->rec_len;
        }
    }

    kfree(block_buf);
    *offset = (off_t)pos;
    return (ssize_t)total;
}

/*
 * ext2_create: Create a new file or directory in a directory.
 * @dir: VFS inode for the parent directory
 * @name: name of the new file/directory
 * @mode: file type (EXT2_S_IFREG or EXT2_S_IFDIR)
 * Returns the new inode on success, NULL on failure.
 *
 * FIXED (v4.5.1): P1-EXT2-WRITE — dropped the redundant sb parameter
 * (sbi is already reachable via dir->priv); this lets file_ops.create
 * wire in directly without a super_block back-reference.
 */
static struct inode *ext2_create(struct inode *dir,
                                 const char *name, uint16_t mode) {
    if (!dir || !dir->priv || !name) return NULL;

    struct ext2_inode_info *dir_info = (struct ext2_inode_info *)dir->priv;
    struct ext2_sb_info *sbi = dir_info->sbi;
    uint32_t block_size = sbi->block_size;
    uint8_t name_len = (uint8_t)strlen(name);
    /* name_len is uint8_t, so < 256 always; check if name is too long via strlen */
    if (strlen(name) > 255) return NULL;

    uint32_t new_ino = 0;
    uint32_t new_blk = 0;
    uint8_t *block_buf = NULL;

    /* Allocate a new inode */
    new_ino = ext2_alloc_inode(sbi);
    if (new_ino == 0) return NULL;

    /* Initialize the new inode on disk */
    struct ext2_inode new_raw;
    memset(&new_raw, 0, sizeof(new_raw));
    new_raw.i_mode  = mode | EXT2_S_IRUSR | EXT2_S_IWUSR | EXT2_S_IRGRP | EXT2_S_IROTH;
    new_raw.i_uid   = 0;
    new_raw.i_gid   = 0;
    new_raw.i_size  = 0;
    new_raw.i_blocks = 0;
    new_raw.i_links_count = 1;

    if (ext2_write_inode_raw(sbi, new_ino, &new_raw) < 0) goto out_free_inode;

    /* Add a directory entry in the parent directory */
    uint32_t dir_size = dir_info->raw.i_size;
    uint16_t new_rec_len = rec_len_for_name(name_len);
    block_buf = (uint8_t *)kmalloc(block_size);
    if (!block_buf) goto out_free_inode;

    int found_slot = 0;
    uint32_t new_offset = dir_size;

    if (dir_size > 0) {
        uint32_t last_block_idx = (dir_size - 1) / block_size;

        if (last_block_idx < EXT2_NDIR_BLOCKS &&
            dir_info->raw.i_block[last_block_idx] != 0) {

            if (read_block(sbi->bdev, block_size,
                           dir_info->raw.i_block[last_block_idx],
                           block_buf) < 0) {
                goto out_free_inode;
            }

            /* Scan the last block for a slot */
            uint32_t off = 0;
            while (off < block_size) {
                struct ext2_dir_entry *de = (struct ext2_dir_entry *)(block_buf + off);
                if (de->rec_len == 0) break;

                uint16_t min_rec = rec_len_for_name(de->name_len);
                if (de->rec_len >= min_rec + new_rec_len) {
                    /* Split this entry */
                    uint16_t old_rec_len = de->rec_len;
                    de->rec_len = min_rec;

                    struct ext2_dir_entry *new_de =
                        (struct ext2_dir_entry *)(block_buf + off + min_rec);
                    new_de->inode     = new_ino;
                    new_de->rec_len   = (uint16_t)(old_rec_len - min_rec);
                    new_de->name_len  = name_len;
                    new_de->file_type = (mode & EXT2_S_IFDIR) ? EXT2_FT_DIR : EXT2_FT_REG_FILE;
                    memcpy(new_de->name, name, name_len);

                    if (write_block(sbi->bdev, block_size,
                                dir_info->raw.i_block[last_block_idx], block_buf) < 0) {
                        goto out_free_inode;
                    }
                    found_slot = 1;
                    break;
                }
                off += de->rec_len;
            }

            if (!found_slot) {
                new_offset = ((last_block_idx + 1) * block_size);
            }
        }
    }

    if (!found_slot) {
        /* Append a new entry */
        uint32_t blk_idx = new_offset / block_size;
        uint32_t blk_off = new_offset % block_size;

        if (blk_off == 0) {
            /* Need a new block */
            new_blk = ext2_alloc_block(sbi);
            if (new_blk == 0) goto out_free_inode;
            if (blk_idx >= EXT2_NDIR_BLOCKS) goto out_free_block;
            dir_info->raw.i_block[blk_idx] = new_blk;
            dir_info->raw.i_blocks += (block_size / 512);
            memset(block_buf, 0, block_size);
        } else {
            /* Read the existing block */
            if (read_block(sbi->bdev, block_size,
                           dir_info->raw.i_block[blk_idx], block_buf) < 0) {
                goto out_free_inode;
            }
        }

        struct ext2_dir_entry *new_de =
            (struct ext2_dir_entry *)(block_buf + blk_off);
        new_de->inode     = new_ino;
        new_de->rec_len   = (uint16_t)(block_size - blk_off);
        new_de->name_len  = name_len;
        new_de->file_type = (mode & EXT2_S_IFDIR) ? EXT2_FT_DIR : EXT2_FT_REG_FILE;
        memcpy(new_de->name, name, name_len);

        /*
         * FIXED (v4.2.0): Check write_block return value and handle
         * i_size correctly.  i_size is the total directory size in bytes;
         * it should be set to the end of the last entry.  (BUG-FS-M4, M5)
         */
        if (write_block(sbi->bdev, block_size,
                        dir_info->raw.i_block[blk_idx], block_buf) < 0) {
            goto out_free_block;
        }

        dir_info->raw.i_size = (blk_idx + 1) * block_size;
    }

    /* Update parent directory inode */
    ext2_write_inode_raw(sbi, dir_info->inode_num, &dir_info->raw);

    if (mode & EXT2_S_IFDIR) {
        dir_info->raw.i_links_count++;
        ext2_write_inode_raw(sbi, dir_info->inode_num, &dir_info->raw);

        /*
         * FIXED (v4.5.1): P1-EXT2-MKDIR — initialize the new directory's
         * "." and ".." entries.  An ext2 directory must contain both for
         * lookup(".")/lookup("..") to succeed; without them the directory
         * is structurally invalid (fsck flags it).
         */
        uint32_t dot_blk = ext2_alloc_block(sbi);
        if (dot_blk == 0) goto out_free_inode;
        uint8_t *dir_buf = (uint8_t *)kmalloc(block_size);
        if (!dir_buf) {
            ext2_free_block(sbi, dot_blk);
            goto out_free_inode;
        }
        memset(dir_buf, 0, block_size);

        uint16_t dot_rec = rec_len_for_name(1);
        struct ext2_dir_entry *dot = (struct ext2_dir_entry *)dir_buf;
        dot->inode = new_ino;
        dot->rec_len = dot_rec;
        dot->name_len = 1;
        dot->file_type = EXT2_FT_DIR;
        dot->name[0] = '.';

        struct ext2_dir_entry *dotdot =
            (struct ext2_dir_entry *)(dir_buf + dot_rec);
        dotdot->inode = dir_info->inode_num;
        dotdot->rec_len = (uint16_t)(block_size - dot_rec);
        dotdot->name_len = 2;
        dotdot->file_type = EXT2_FT_DIR;
        dotdot->name[0] = '.';
        dotdot->name[1] = '.';

        if (write_block(sbi->bdev, block_size, dot_blk, dir_buf) < 0) {
            kfree(dir_buf);
            ext2_free_block(sbi, dot_blk);
            goto out_free_inode;
        }
        kfree(dir_buf);

        /* Point the new inode at its "." / ".." data block */
        new_raw.i_size = block_size;
        new_raw.i_blocks = block_size / 512;
        new_raw.i_block[0] = dot_blk;
        if (ext2_write_inode_raw(sbi, new_ino, &new_raw) < 0) {
            ext2_free_block(sbi, dot_blk);
            goto out_free_inode;
        }
    }

    kfree(block_buf);

    /* Build the VFS inode for the new file */
    return ext2_read_inode_sbi(sbi, new_ino);

out_free_block:
    ext2_free_block(sbi, new_blk);
out_free_inode:
    /* FIXED (v4.2.7): BUG-EXT2-CREATE-PUT — ensure the newly allocated
     * inode is properly freed on all error paths.  ext2_free_inode()
     * clears the inode bitmap and decrements the free inode count. */
    ext2_free_inode(sbi, new_ino);
    kfree(block_buf);
    return NULL;
}

/* ================================================================
 * VFS file_ops wiring for ext2 directories (v4.5.1): P1-EXT2-WRITE
 *
 * Bridges the VFS file_ops callbacks to the ext2 on-disk primitives.
 * create/mkdir reuse ext2_create; unlink/rmdir remove the directory
 * entry and free the inode; rename is a safe ENOSYS stub for now
 * (cross-directory rename needs inode migration — deferred).
 * ================================================================ */

/* Find a directory entry by name; return its inode number (0 = absent). */
static uint32_t ext2_find_dir_entry(struct ext2_sb_info *sbi,
                                    struct ext2_inode_info *dir_info,
                                    const char *name) {
    uint32_t block_size = sbi->block_size;
    uint32_t dir_size = dir_info->raw.i_size;
    size_t name_len = strlen(name);
    uint8_t *block_buf = (uint8_t *)kmalloc(block_size);
    if (!block_buf) return 0;

    uint32_t result = 0;
    for (uint32_t off = 0; off < dir_size; ) {
        uint32_t logical_block = off / block_size;
        uint32_t block_offset = off % block_size;
        if (logical_block >= EXT2_NDIR_BLOCKS) break;
        if (ext2_read_data_block(sbi, &dir_info->raw, logical_block, block_buf) < 0)
            break;

        while (block_offset < block_size) {
            struct ext2_dir_entry *de =
                (struct ext2_dir_entry *)(block_buf + block_offset);
            if (de->rec_len == 0) break;
            if (de->inode != 0 && de->name_len == name_len &&
                strncmp(de->name, name, name_len) == 0) {
                result = de->inode;
                goto done;
            }
            block_offset += de->rec_len;
            off += de->rec_len;
        }
    }
done:
    kfree(block_buf);
    return result;
}

/* Remove a directory entry by name.  Marks it deleted (inode=0) and
 * returns the removed inode number, or 0 if not found. */
static uint32_t ext2_remove_dir_entry(struct ext2_sb_info *sbi,
                                      struct ext2_inode_info *dir_info,
                                      const char *name) {
    uint32_t block_size = sbi->block_size;
    uint32_t dir_size = dir_info->raw.i_size;
    size_t name_len = strlen(name);
    uint8_t *block_buf = (uint8_t *)kmalloc(block_size);
    if (!block_buf) return 0;

    uint32_t result = 0;
    for (uint32_t off = 0; off < dir_size; ) {
        uint32_t logical_block = off / block_size;
        uint32_t block_offset = off % block_size;
        if (logical_block >= EXT2_NDIR_BLOCKS) break;
        if (ext2_read_data_block(sbi, &dir_info->raw, logical_block, block_buf) < 0)
            break;

        while (block_offset < block_size) {
            struct ext2_dir_entry *de =
                (struct ext2_dir_entry *)(block_buf + block_offset);
            if (de->rec_len == 0) break;
            if (de->inode != 0 && de->name_len == name_len &&
                strncmp(de->name, name, name_len) == 0) {
                result = de->inode;
                de->inode = 0;   /* deleted slot; lookup skips inode==0 */
                if (write_block(sbi->bdev, block_size,
                                dir_info->raw.i_block[logical_block],
                                block_buf) < 0) {
                    result = 0;
                }
                goto done;
            }
            block_offset += de->rec_len;
            off += de->rec_len;
        }
    }
done:
    kfree(block_buf);
    return result;
}

/* True if a directory contains no entries besides "." and "..". */
static int ext2_dir_is_empty(struct ext2_sb_info *sbi,
                             struct ext2_inode_info *dir_info) {
    uint32_t block_size = sbi->block_size;
    uint32_t dir_size = dir_info->raw.i_size;
    uint8_t *block_buf = (uint8_t *)kmalloc(block_size);
    if (!block_buf) return 0;

    int empty = 1;
    for (uint32_t off = 0; off < dir_size; ) {
        uint32_t logical_block = off / block_size;
        uint32_t block_offset = off % block_size;
        if (logical_block >= EXT2_NDIR_BLOCKS) break;
        if (ext2_read_data_block(sbi, &dir_info->raw, logical_block, block_buf) < 0)
            break;

        while (block_offset < block_size) {
            struct ext2_dir_entry *de =
                (struct ext2_dir_entry *)(block_buf + block_offset);
            if (de->rec_len == 0) break;
            if (de->inode != 0 &&
                !(de->name_len == 1 && de->name[0] == '.') &&
                !(de->name_len == 2 && de->name[0] == '.' && de->name[1] == '.')) {
                empty = 0;
                goto done;
            }
            block_offset += de->rec_len;
            off += de->rec_len;
        }
    }
done:
    kfree(block_buf);
    return empty;
}

static int ext2_ops_create(struct inode *dir, const char *name, int flags) {
    (void)flags;
    struct inode *new = ext2_create(dir, name, EXT2_S_IFREG);
    if (!new) return -EIO;
    vfs_iput(new);
    return 0;
}

static int ext2_ops_mkdir(struct inode *dir, const char *name) {
    struct inode *new = ext2_create(dir, name, EXT2_S_IFDIR);
    if (!new) return -EIO;
    vfs_iput(new);
    return 0;
}

static int ext2_ops_unlink(struct inode *dir, const char *name) {
    if (!dir || !dir->priv) return -EINVAL;
    struct ext2_inode_info *di = (struct ext2_inode_info *)dir->priv;
    struct ext2_sb_info *sbi = di->sbi;

    uint32_t ino = ext2_remove_dir_entry(sbi, di, name);
    if (ino == 0) return -ENOENT;
    ext2_free_inode(sbi, ino);
    return 0;
}

static int ext2_ops_rmdir(struct inode *dir, const char *name) {
    if (!dir || !dir->priv) return -EINVAL;
    struct ext2_inode_info *di = (struct ext2_inode_info *)dir->priv;
    struct ext2_sb_info *sbi = di->sbi;

    uint32_t ino = ext2_find_dir_entry(sbi, di, name);
    if (ino == 0) return -ENOENT;

    struct ext2_inode raw;
    if (ext2_read_inode_raw(sbi, ino, &raw) < 0) return -EIO;
    if (!(raw.i_mode & EXT2_S_IFDIR)) return -ENOTDIR;

    struct ext2_inode_info child_info;
    child_info.raw = raw;
    child_info.inode_num = ino;
    child_info.sbi = sbi;
    if (!ext2_dir_is_empty(sbi, &child_info)) return -ENOTEMPTY;

    uint32_t removed = ext2_remove_dir_entry(sbi, di, name);
    if (removed == 0) return -ENOENT;
    ext2_free_inode(sbi, removed);

    /* Decrement the parent's subdirectory link count (the ".." backref). */
    if (di->raw.i_links_count > 1) di->raw.i_links_count--;
    ext2_write_inode_raw(sbi, di->inode_num, &di->raw);
    return 0;
}

static int ext2_ops_rename(struct inode *olddir, const char *oldname,
                           struct inode *newdir, const char *newname) {
    (void)olddir; (void)oldname; (void)newdir; (void)newname;
    /* P1-EXT2-RENAME — cross-directory rename deferred (needs inode
     * migration + link/unlink under lock); safe ENOSYS fallback. */
    return -ENOSYS;
}

/* ================================================================
 * ext2_mount: Mount an ext2 filesystem
 * ================================================================ */

struct super_block *ext2_mount(struct block_device *bdev) {
    if (!bdev) return NULL;

    log_printf(LOG_LEVEL_INFO, "ext2: mounting from '%s'\n", bdev->name);

    /* Allocate filesystem-private data */
    struct ext2_sb_info *sbi = (struct ext2_sb_info *)kmalloc(sizeof(*sbi));
    if (!sbi) return NULL;
    memset(sbi, 0, sizeof(*sbi));
    sbi->bdev = bdev;

    /* Read the superblock (offset 1024 bytes from start of filesystem) */
    /* The superblock is always 1024 bytes, regardless of block size */
    /* For block_size >= 1024, the superblock is in block 1 */
    /* For block_size == 512 (not used in ext2), it would be in block 2 */
    uint8_t *sb_buf = (uint8_t *)kmalloc(1024);
    if (!sb_buf) {
        kfree(sbi);
        return NULL;
    }

    /* Read the superblock at offset 1024.
     * With 512-byte sectors, the superblock starts at sector 2.
     * Read 2 sectors (1024 bytes) starting at sector 2. */
    if (block_dev_read(bdev, sb_buf, 2, 2) < 0) {
        /* Try reading sector 1 in case of 1024-byte sectors */
        if (block_dev_read(bdev, sb_buf, 1, 1) < 0) {
            /* Last resort: read 2048 bytes from sector 0, extract SB */
            uint8_t *temp = (uint8_t *)kmalloc(2048);
            if (!temp) {
                kfree(sb_buf);
                kfree(sbi);
                return NULL;
            }
            if (block_dev_read(bdev, temp, 0, 4) < 0) {
                kfree(temp);
                kfree(sb_buf);
                kfree(sbi);
                return NULL;
            }
            memcpy(sb_buf, temp + 1024, 1024);
            kfree(temp);
        }
    }

    struct ext2_superblock *sb_raw = (struct ext2_superblock *)sb_buf;
    sbi->sb_raw = (struct ext2_superblock *)kmalloc(sizeof(*sb_raw));
    if (!sbi->sb_raw) {
        kfree(sb_buf);
        kfree(sbi);
        return NULL;
    }
    memcpy(sbi->sb_raw, sb_raw, sizeof(*sb_raw));
    kfree(sb_buf);

    /* FIXED (v4.3.5): BUG-NEW-07 — Clearer message when ext2 probe fails.
     * A ramdisk without an ext2 filesystem is expected — this is not an error.
     * Downgrade from LOG_LEVEL_ERR to LOG_LEVEL_DEBUG and add context. */
    if (sbi->sb_raw->s_magic != EXT2_SUPER_MAGIC) {
        log_printf(LOG_LEVEL_DEBUG,
                   "ext2: no filesystem found (magic=0x%04x, expected 0x%04x)\n",
                   sbi->sb_raw->s_magic, EXT2_SUPER_MAGIC);
        log_printf(LOG_LEVEL_DEBUG,
                   "ext2: this is normal if the device is not ext2-formatted\n");
        kfree(sbi->sb_raw);
        kfree(sbi);
        return NULL;
    }

    /* Compute block size: 1024 << s_log_block_size */
    sbi->block_size = (uint32_t)(1024 << sbi->sb_raw->s_log_block_size);
    if (sbi->block_size < EXT2_MIN_BLOCK_SIZE ||
        sbi->block_size > EXT2_MAX_BLOCK_SIZE) {
        log_printf(LOG_LEVEL_ERR, "ext2: unsupported block size %u\n",
                   sbi->block_size);
        kfree(sbi->sb_raw);
        kfree(sbi);
        return NULL;
    }

    sbi->blocks_per_group = sbi->sb_raw->s_blocks_per_group;
    sbi->inodes_per_group = sbi->sb_raw->s_inodes_per_group;
    sbi->inode_size       = sbi->sb_raw->s_inode_size;
    if (sbi->inode_size == 0) sbi->inode_size = 128;

    /* Validate critical fields: zero blocks_per_group or inodes_per_group
     * indicate a corrupted or malicious superblock. Division by zero in
     * group count computation would trigger a panic. */
    if (sbi->blocks_per_group == 0 || sbi->inodes_per_group == 0) {
        log_printf(LOG_LEVEL_ERR, "ext2: corrupted superblock: blocks_per_group=%u inodes_per_group=%u\n",
                   sbi->blocks_per_group, sbi->inodes_per_group);
        kfree(sbi->sb_raw);
        kfree(sbi);
        return NULL;
    }
    sbi->first_data_block = sbi->sb_raw->s_first_data_block;

    /* Compute number of block groups */
    uint32_t total_blocks = sbi->sb_raw->s_blocks_count;
    sbi->num_groups = (total_blocks + sbi->blocks_per_group - 1) /
                      sbi->blocks_per_group;

    /* Load the group descriptor table */
    sbi->gd_blocks = (sbi->num_groups * sizeof(struct ext2_group_desc) +
                      sbi->block_size - 1) / sbi->block_size;
    sbi->gd = (struct ext2_group_desc *)kmalloc(sbi->gd_blocks * sbi->block_size);
    if (!sbi->gd) {
        kfree(sbi->sb_raw);
        kfree(sbi);
        return NULL;
    }

    /* The GD table starts at block 2 (block 0 = boot, block 1 = superblock) */
    uint32_t gd_start = (sbi->block_size == 1024) ? 2 : 1;
    sbi->gd_start = gd_start;  /* FIXED (v4.1.4): save for later GD sync (BUG 4.11) */
    for (uint32_t i = 0; i < sbi->gd_blocks; i++) {
        if (read_block(bdev, sbi->block_size, gd_start + i,
                       (uint8_t *)sbi->gd + i * sbi->block_size) < 0) {
            log_printf(LOG_LEVEL_ERR, "ext2: failed to read GD table\n");
            kfree(sbi->gd);
            kfree(sbi->sb_raw);
            kfree(sbi);
            return NULL;
        }
    }

    /* Create the root inode (inode 2) */
    struct inode *root_inode = ext2_read_inode_sbi(sbi, 2);
    if (!root_inode) {
        log_printf(LOG_LEVEL_ERR, "ext2: failed to read root inode\n");
        kfree(sbi->gd);
        kfree(sbi->sb_raw);
        kfree(sbi);
        return NULL;
    }

    /* Create the super_block */
    struct super_block *sb = (struct super_block *)kmalloc(sizeof(*sb));
    if (!sb) {
        kfree(root_inode->priv);
        kfree(root_inode);
        kfree(sbi->gd);
        kfree(sbi->sb_raw);
        kfree(sbi);
        return NULL;
    }
    memset(sb, 0, sizeof(*sb));
    sb->fs_name = "ext2";
    sb->root    = root_inode;
    sb->sb_data = sbi;

    log_printf(LOG_LEVEL_INFO,
               "ext2: mounted (block_size=%u, inodes=%u, blocks=%u)\n",
               sbi->block_size, sbi->sb_raw->s_inodes_count,
               sbi->sb_raw->s_blocks_count);

    return sb;
}