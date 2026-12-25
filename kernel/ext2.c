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
#include "sched.h"    /* FIXED (v4.11.0): P1-20 — task_block_current/task_wakeup */
#include <string.h>

/* ================================================================
 * Internal structures
 * ================================================================ */

struct ext2_inode_info;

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
    /*
     * FIXED (v4.14.0): P2-9 — truthful identity for VFS diagnostics plus a
     * registry of live VFS inode instances.  This driver has no inode cache
     * and deliberately cannot share one struct inode between two dentries
     * (the VFS protocol has a 1:1 inode<->dentry binding), so the registry
     * is used to REFUSE a second live instance of the same (device, inode)
     * instead of letting two cached copies overwrite each other's inode.
     */
    uint32_t dev_id;
    spinlock_t live_lock;               /* guards live_inodes (short critical section) */
    struct ext2_inode_info *live_inodes;/* heap inode instances not yet released */
};

/* Inode-private data attached to inode->priv */
struct ext2_inode_info {
    struct ext2_inode raw;              /* cached on-disk inode */
    uint32_t inode_num;                 /* inode number */
    struct ext2_sb_info *sbi;           /* pointer to fs-private data */
    struct ext2_inode_info *live_next;  /* FIXED (v4.14.0): P2-9 registry link */
    /*
     * FIXED (v4.15.1): P0-B — POSIX unlink-while-open.
     *
     * This driver frees an inode's data blocks and inode number in unlink().
     * When an open file still holds the inode (the normal `fd = open(tmp);
     * unlink(tmp);` pattern) that freed blocks under the open descriptor and
     * let the next create() reuse the same inode number: the lingering fd
     * then wrote into the NEW file's blocks and overwrote its on-disk inode
     * with its stale cached copy (deterministic on-disk corruption).
     *
     * open_refs counts live open file objects on this inode (bumped in
     * ext2_file_open, dropped in ext2_file_close); `unlinked` marks that the
     * directory entry is gone (i_links_count == 0 on disk) while the inode
     * and its blocks must stay allocated until the last close, which is where
     * the deferred release happens.  All fields are serialized by ext2_lock().
     */
    int open_refs;                      /* live open file objects */
    int unlinked;                       /* 1 = entry removed, free on last close */
    struct inode *owner;                /* VFS inode bound to this instance */
};

/*
 * FIXED (v4.14.0): P2-9 — (dev,ino) uniqueness for live ext2 inode objects.
 *
 * A crafted image can give two directory entries the same inode number (a
 * fake hard link).  A lookup of the second name used to allocate a second
 * struct inode + ext2_inode_info for the same (device, inode); both cached
 * raw copies then wrote the shared on-disk inode back independently, so a
 * write through one path silently reverted the other's updates.  There is
 * no inode cache to reuse here and the VFS's single inode->dentry binding
 * makes aliasing one struct inode to two dentries unsafe, so the safe policy
 * is to reject the duplicate instance: the first name stays usable, the
 * second lookup fails (the caller sees ENOENT).  Normal repeated lookups hit
 * the VFS dentry cache and never reach this path.
 */
static int ext2_live_register(struct ext2_inode_info *info) {
    if (!info || !info->sbi) return -1;
    struct ext2_sb_info *sbi = info->sbi;
    spin_lock(&sbi->live_lock);
    for (struct ext2_inode_info *p = sbi->live_inodes; p; p = p->live_next) {
        if (p != info && p->inode_num == info->inode_num) {
            spin_unlock(&sbi->live_lock);
            log_printf(LOG_LEVEL_ERR,
                       "ext2: refusing second live inode instance for inode %u on device 0x%x (hard links / duplicate directory entries unsupported)\n",
                       info->inode_num, sbi->dev_id);
            return -1;
        }
    }
    info->live_next = sbi->live_inodes;
    sbi->live_inodes = info;
    spin_unlock(&sbi->live_lock);
    return 0;
}

static void ext2_live_unregister(struct ext2_inode_info *info) {
    if (!info || !info->sbi) return;
    struct ext2_sb_info *sbi = info->sbi;
    spin_lock(&sbi->live_lock);
    struct ext2_inode_info **pp = &sbi->live_inodes;
    while (*pp) {
        if (*pp == info) {
            *pp = info->live_next;
            info->live_next = NULL;
            break;
        }
        pp = &(*pp)->live_next;
    }
    spin_unlock(&sbi->live_lock);
}

/*
 * Drop any live instance for @ino.  Called when unlink()/rmdir() returns
 * the on-disk inode to the free pool: an open file may still keep the old
 * VFS inode object alive, and the next ext2_alloc_inode() can legitimately
 * hand the same number to a new file.  Without dropping the old registry
 * entry that new inode would be refused as a "duplicate" although the old
 * one is no longer linked into the namespace.
 */
static void ext2_live_unregister_ino(struct ext2_sb_info *sbi, uint32_t ino) {
    if (!sbi) return;
    spin_lock(&sbi->live_lock);
    struct ext2_inode_info **pp = &sbi->live_inodes;
    while (*pp) {
        struct ext2_inode_info *cur = *pp;
        if (cur->inode_num == ino) {
            *pp = cur->live_next;
            cur->live_next = NULL;
        } else {
            pp = &cur->live_next;
        }
    }
    spin_unlock(&sbi->live_lock);
}

/*
 * FIXED (v4.15.1): P0-B — find the live inode instance for @ino, if any.
 * Callers must hold ext2_lock() (all mutations of open_refs/unlinked and all
 * registry changes that depend on them are serialized by it), so the
 * returned instance cannot be released concurrently.
 */
static struct ext2_inode_info *ext2_live_find(struct ext2_sb_info *sbi,
                                              uint32_t ino) {
    if (!sbi || ino == 0) return NULL;
    struct ext2_inode_info *found = NULL;
    spin_lock(&sbi->live_lock);
    for (struct ext2_inode_info *p = sbi->live_inodes; p; p = p->live_next) {
        if (p->inode_num == ino) { found = p; break; }
    }
    spin_unlock(&sbi->live_lock);
    return found;
}

/* FIXED (v4.14.0): P2-9 — unique device id per ext2 mount instance. */
static uint32_t ext2_next_dev_id = 0x00000600u;

/* ================================================================
 * FIXED (v4.11.0): P1-20 + P2-26 — ext2 mutation serialization moved from
 * spinlocks held across disk I/O to ONE blocking (sleeping) filesystem
 * mutex.
 *
 * Before this change ext2 held three MCS spinlocks while driving the block
 * device:
 *   - ext2_alloc_lock over the bitmap read-modify-write of
 *     ext2_alloc_block()/ext2_alloc_inode() (plus the GD/SB sync writes),
 *   - ext2_dir_lock over create/unlink/rmdir/truncate including the whole
 *     journal transaction and its commit,
 *   - a per-inode write_lock over the complete file-write loop.
 * Block I/O in this kernel is synchronous polling (milliseconds per
 * operation), so "spinlock" here meant other CPUs spinning for the whole
 * device transaction, with the MCS holder even preemptible; the journal
 * commit also ran inside those critical sections.
 *
 * The replacement is a single blocking lock: a second writer parks itself
 * in a wait list and blocks in the scheduler (task_block_current(), woken
 * by task_wakeup() — the exact protocol pipe.c uses) instead of burning
 * another CPU.  The disk I/O and the journal commit now run with no
 * spinlock held.  Coarse-grained on purpose: this ext2 implementation has
 * one writer path and correctness (WAL transaction boundaries, bitmap
 * read-modify-write atomicity) is what matters here.
 *
 * This also fixes P2-26: the per-inode write_lock lived in the inode
 * *instance*, so after a dentry eviction the same (dev,ino) was rebuilt
 * with a fresh lock and two writers could enter the file simultaneously.
 * A single filesystem-wide lock has no per-instance state to lose.
 *
 * Lock order: ext2_lock nests outside the block-device/journal locks, and
 * filesystem callbacks are never entered while vfs_lock is held, so a
 * blocking lock is safe here.  A waiter may be woken early (signal
 * delivery wakes blocked tasks); in that case it removes itself from the
 * list and waits again, it never mistakes a spurious wakeup for ownership.
 * ================================================================ */
struct ext2_waiter {
    struct task_struct *task;
    struct ext2_waiter *next;
    int granted;
};

static spinlock_t ext2_lock_guard_ = {0};   /* protects the fields below */
static int ext2_lock_held_ = 0;
static struct ext2_waiter *ext2_lock_waiters_ = NULL;

/* Caller holds ext2_lock_guard_. */
static void ext2_waiter_unlink_locked(struct ext2_waiter *w) {
    struct ext2_waiter **pp = &ext2_lock_waiters_;
    while (*pp) {
        if (*pp == w) { *pp = w->next; w->next = NULL; return; }
        pp = &(*pp)->next;
    }
}

static void ext2_lock(void) {
    struct ext2_waiter w;
    spin_lock(&ext2_lock_guard_);
    while (ext2_lock_held_) {
        w.task    = current;
        w.next    = ext2_lock_waiters_;
        w.granted = 0;
        ext2_lock_waiters_ = &w;
        /* Atomic "block + leave the ready tree" while the wait list is
         * locked, so the unlocker can never lose our wakeup (pipe.c
         * protocol). */
        task_block_current();
        spin_unlock(&ext2_lock_guard_);
        schedule();
        spin_lock(&ext2_lock_guard_);
        if (w.granted) {
            /* ext2_unlock() handed ownership to us; the lock stays held. */
            spin_unlock(&ext2_lock_guard_);
            return;
        }
        /* Spurious wakeup (e.g. a signal): re-queue and wait again. */
        ext2_waiter_unlink_locked(&w);
    }
    ext2_lock_held_ = 1;
    spin_unlock(&ext2_lock_guard_);
}

static void ext2_unlock(void) {
    spin_lock(&ext2_lock_guard_);
    struct ext2_waiter *w = ext2_lock_waiters_;
    if (w) {
        /* Direct hand-off: ownership passes to the oldest waiter. */
        ext2_lock_waiters_ = w->next;
        w->next = NULL;
        w->granted = 1;
        spin_unlock(&ext2_lock_guard_);
        task_wakeup(w->task);
        return;
    }
    ext2_lock_held_ = 0;
    spin_unlock(&ext2_lock_guard_);
}

/* ================================================================
 * Block device helpers
 *
 * These convert filesystem-relative block numbers to device-relative
 * block numbers, accounting for the block size difference.
 * ================================================================ */

static int read_block(struct block_device *bdev, uint32_t block_size,
                      uint32_t block_num, void *buf) {
    /* FIXED (v4.6.0): RPT-§10.7 — an ext2 block must be an integral number
     * of device sectors and at least one sector.  If the device sector is
     * larger than the fs block (e.g. 4K logical sectors + 1K ext2 blocks)
     * the addressing cannot be represented; reject instead of truncating
     * to a zero sector count.  The byte length is passed explicitly so the
     * block layer can verify the caller's buffer. */
    if (!bdev || !buf) return -EINVAL;
    if (block_size < bdev->block_size ||
        (block_size % bdev->block_size) != 0) return -EINVAL;
    uint32_t sectors_per_block = block_size / bdev->block_size;
    uint64_t sector = (uint64_t)block_num * sectors_per_block;
    return block_dev_read(bdev, buf, sector, (int)sectors_per_block,
                          (size_t)block_size);
}

static int write_block(struct block_device *bdev, uint32_t block_size,
                       uint32_t block_num, const void *buf) {
    /* FIXED (v4.5.0): P1-JOURNAL — route through the write-ahead log when
     * a matching journal is active.  Previously ext2 wrote every block
     * (inode/bitmap/GD/data) directly to the device, so the journal's
     * crash-recovery guarantee never applied to the real filesystem
     * (audit finding).
     *
     * FIXED (1.0): JOURNAL-SILENT-BYPASS — inside a compound transaction a
     * failed journal_write() (capacity exhausted) used to fall through to a
     * DIRECT device write.  The transaction still committed the other blocks,
     * so recovery could replay an older journaled copy of the same bitmap
     * block over that direct write: leaked or doubly-allocated blocks.  A
     * capacity overrun is now a hard error that the caller must see; the
     * multi-block free paths were restructured to run after the commit so
     * the limit is no longer reachable in normal operation.
     *
     * Only when no transaction can be opened at all (journal broken) does
     * this fall back to a direct write, and it says so. */
    if (journal_check_bdev(bdev, block_size)) {
        if (journal_compound_active()) {
            if (journal_write(block_num, buf) == 0) return 0;
            log_printf(LOG_LEVEL_ERR,
                       "ext2: journal transaction full at block %u "
                       "(capacity %u) — write refused\n",
                       block_num, (unsigned)journal_active_capacity());
            /* FIXED (v4.15.0): P3-2 — was a hard-coded 64u. */
            return -EIO;
        }
        if (journal_begin(1) == 0) {
            if (journal_write(block_num, buf) == 0 && journal_commit() == 0)
                return 0;
            journal_rollback();
            log_printf(LOG_LEVEL_ERR,
                       "ext2: journal write failed for block %u\n", block_num);
            return -EIO;
        }
        /* FIXED (v4.13.0): AUDIT-P2-26 — distinguish "journal is occupied by
         * another transaction / poisoned" from "no journal": only the latter
         * may fall back to a direct write.  While another transaction is open
         * (or the log is poisoned) a direct write would bypass WAL and race
         * with its commit. */
        if (journal_transaction_open() || journal_poisoned()) {
            log_printf(LOG_LEVEL_ERR,
                       "ext2: journal busy/poisoned — direct write of block %u refused\n",
                       block_num);
            return -EIO;
        }
        log_printf(LOG_LEVEL_WARN,
                   "ext2: journal unavailable, direct write of block %u\n",
                   block_num);
    }
    /* FIXED (v4.6.0): RPT-§10.7 — same geometry/length contract as read_block. */
    if (!bdev || !buf) return -EINVAL;
    if (block_size < bdev->block_size ||
        (block_size % bdev->block_size) != 0) return -EINVAL;
    uint32_t sectors_per_block = block_size / bdev->block_size;
    uint64_t sector = (uint64_t)block_num * sectors_per_block;
    return block_dev_write(bdev, buf, sector, (int)sectors_per_block,
                           (size_t)block_size);
}

/*
 * FIXED (v4.1.4): Write the group descriptor table block containing a
 * specific group descriptor back to disk.  Without this, modifications
 * to bg_free_blocks_count and bg_free_inodes_count are only in memory
 * and lost on reboot, causing filesystem inconsistency.  (BUG 4.11)
 */
static int ext2_write_gd(struct ext2_sb_info *sbi, uint32_t group) {
    /* FIXED (v4.6.0): RPT-§4.11/§10.4 — never index the GD table past the
     * number of groups/allocated GD bytes, whatever the caller passes. */
    if (!sbi || !sbi->gd || group >= sbi->num_groups) return -EINVAL;
    uint64_t gd_offset = (uint64_t)group * sizeof(struct ext2_group_desc);
    uint64_t gd_block_off = gd_offset / sbi->block_size;
    if (gd_block_off >= sbi->gd_blocks) return -EINVAL;
    uint64_t gd_block = (uint64_t)sbi->gd_start + gd_block_off;
    uint64_t block_offset = gd_block_off * sbi->block_size;
    uint8_t *gd_data = (uint8_t *)sbi->gd + (size_t)block_offset;
    return write_block(sbi->bdev, sbi->block_size, (uint32_t)gd_block, gd_data);
}

/* ================================================================
 * Internal helpers
 * ================================================================ */

/*
 * FIXED (v4.9.3): C-EXT2-SBCOUNT — persist the cached superblock.
 *
 * ext2_alloc_block()/ext2_free_block()/ext2_alloc_inode()/ext2_free_inode()
 * only ever maintained the per-group counters in the cached group descriptor
 * table (and wrote those back), so s_free_blocks_count and
 * s_free_inodes_count in the superblock went stale the moment the filesystem
 * was modified.  Every external check (e2fsck, dumpe2fs, the host's own
 * mkfs-time accounting) then reports a corrupt filesystem even though the
 * bitmaps and group descriptors are correct.
 *
 * The superblock lives at byte offset 1024 of the filesystem and is never
 * block-aligned for devices whose logical block is larger than 1 KiB, so it
 * is written through the block-device layer directly (not through the
 * journal, whose addressing unit is a filesystem block) — the same way the
 * mount path reads it.
 */
static int ext2_write_sb(struct ext2_sb_info *sbi) {
    if (!sbi || !sbi->sb_raw || !sbi->bdev) return -EINVAL;
    uint32_t dev_bs = sbi->bdev->block_size;
    if (dev_bs == 0) return -EINVAL;
    const uint8_t *sb = (const uint8_t *)sbi->sb_raw;

    /*
     * FIXED (v4.15.0): P2-6 — route the superblock update through the WAL
     * when a journal is active.  This function used to write the 1024-byte
     * superblock straight to the device (it is not fs-block aligned for
     * block sizes > 1 KiB), even in the middle of a compound transaction:
     * a power loss after the bitmaps/GD were journaled but before/after the
     * direct sb write left the superblock's free counters permanently out
     * of step with the bitmaps (fsck cannot tell which side is right).
     * Re-express it as a read-modify-write of the fs block that contains
     * byte 1024 (block 1 on a 1 KiB fs, block 0 on 2/4 KiB) so the block
     * layer journals it like any other metadata block.
     */
    if (journal_check_bdev(sbi->bdev, sbi->block_size)) {
        uint32_t bs = sbi->block_size;
        if (bs >= 1024 && (bs % 1024) == 0) {
            uint32_t sb_block = 1024u / bs;
            uint32_t sb_off   = 1024u % bs;
            uint8_t *blk = (uint8_t *)kmalloc(bs);
            if (!blk) return -ENOMEM;
            if (sb_off != 0) {
                if (read_block(sbi->bdev, bs, sb_block, blk) < 0) {
                    kfree(blk);
                    return -EIO;
                }
            } else {
                memset(blk, 0, bs);
            }
            memcpy(blk + sb_off, sb, 1024);
            int rc = write_block(sbi->bdev, bs, sb_block, blk);
            kfree(blk);
            return rc;
        }
    }

    if (dev_bs <= 1024) {
        uint32_t per_sector = 1024u / dev_bs;      /* 2 @512B, 1 @1 KiB */
        uint64_t sector     = 1024u / dev_bs;
        return block_dev_write(sbi->bdev, sb, sector, (int)per_sector, 1024);
    }
    if (dev_bs < 2048) return -EINVAL;             /* cannot hold [1024,2048) */
    uint8_t *tmp = (uint8_t *)kmalloc(dev_bs);
    if (!tmp) return -ENOMEM;
    if (block_dev_read(sbi->bdev, tmp, 0, 1, dev_bs) < 0) {
        kfree(tmp);
        return -EIO;
    }
    memcpy(tmp + 1024, sb, 1024);
    int rc = block_dev_write(sbi->bdev, tmp, 0, 1, dev_bs);
    kfree(tmp);
    return rc;
}

/*
 * Round up to the next multiple of 4 (required for directory entry lengths).
 */
static inline uint16_t rec_len_for_name(uint8_t name_len) {
    uint16_t len = (uint16_t)(sizeof(struct ext2_dir_entry) + name_len);
    return (uint16_t)((len + 3) & ~3u);
}

/*
 * FIXED (v4.6.0): RPT-§4.11/§10.4 — validate a directory entry against the
 * block buffer it lives in.  A forged rec_len/name_len used to let the
 * lookup/readdir/create paths memcpy or strncmp up to 255 bytes past the
 * kmalloc(block_size) directory block, and let create split a slot and
 * write outside the block.  Returns 1 when the entry is fully contained in
 * [offset, block_size) with sane length fields, 0 otherwise.
 */
static int ext2_dir_entry_valid(const uint8_t *block, uint32_t block_size,
                                uint32_t offset) {
    if (!block || block_size < sizeof(struct ext2_dir_entry)) return 0;
    if (offset + sizeof(struct ext2_dir_entry) > block_size) return 0;
    const struct ext2_dir_entry *de =
        (const struct ext2_dir_entry *)(block + offset);
    uint16_t rec_len = de->rec_len;
    if (rec_len < sizeof(struct ext2_dir_entry)) return 0;
    if ((rec_len & 3u) != 0) return 0;
    if ((uint32_t)rec_len > block_size - offset) return 0;
    /* The in-block name (8 bytes header + name_len) must fit in the entry. */
    if ((uint32_t)sizeof(struct ext2_dir_entry) + de->name_len > rec_len)
        return 0;
    return 1;
}

/*
 * FIXED (v4.6.0): RPT-§10.4 — multi-block filesystem operations must be one
 * journal transaction, not one transaction per block.  journal_begin() is
 * nestable (see journal.h), so wrapping the whole operation here while the
 * per-block write_block() helper keeps its begin/write/commit pattern makes
 * e.g. "inode + directory entry + bitmaps + GD" crash-atomic.
 * Returns 1 when a transaction was opened, 0 when journaling is unavailable.
 */
static int ext2_txn_begin(struct ext2_sb_info *sbi, uint32_t max_blocks) {
    if (!journal_check_bdev(sbi->bdev, sbi->block_size)) return 0;
    if (journal_begin_compound(max_blocks) != 0) {
        log_printf(LOG_LEVEL_WARN,
                   "ext2: journal_begin_compound(%u) failed, using per-block writes\n",
                   max_blocks);
        return 0;
    }
    return 1;
}

static void ext2_txn_end(struct ext2_sb_info *sbi, int active) {
    (void)sbi;
    if (!active) return;
    if (journal_end_compound() != 0)
        log_printf(LOG_LEVEL_ERR, "ext2: journal commit failed\n");
}

/*
 * FIXED (v4.14.0): P2-13 — abort the transaction opened by ext2_txn_begin()
 * after a metadata write failed.  For the outermost compound transaction
 * journal_rollback() discards every block queued since the begin (so e.g.
 * the directory entry removed before the failed inode write is restored on
 * a journaled volume); the caller must restore its own in-memory changes.
 * If journaling is unavailable ext2_txn_begin() returned 0, the earlier
 * writes were direct, and the caller must simply NOT release the inode or
 * its blocks (leaking is safe; freeing a still-referenced inode is not).
 */
static void ext2_txn_abort(struct ext2_sb_info *sbi, int active) {
    (void)sbi;
    if (!active) return;
    if (journal_rollback() != 0)
        log_printf(LOG_LEVEL_ERR,
                   "ext2: journal rollback failed after metadata write error\n");
}

/*
 * FIXED (v4.6.0): RPT-§4.11 — every GD-table entry that is dereferenced must
 * point inside the filesystem; the mount-time validation below uses this to
 * reject forged group descriptors before any of them is used for I/O.
 */
static int ext2_block_in_fs(struct ext2_sb_info *sbi, uint32_t blk) {
    if (!sbi || !sbi->sb_raw) return 0;
    if (blk < sbi->first_data_block) return 0;
    return blk < sbi->sb_raw->s_blocks_count;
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

    /* FIXED (v4.6.0): RPT-§4.11 — the group descriptor came from disk; make
     * sure the computed inode-table block is really inside the filesystem
     * before issuing I/O. */
    if (!ext2_block_in_fs(sbi, inode_table_block) ||
        block_offset >= sbi->sb_raw->s_blocks_count - inode_table_block) {
        return -EIO;
    }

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

    /* FIXED (v4.6.0): RPT-§10.4 — the read path already rejected a bogus
     * s_inode_size, but this write path divided by it unguarded: a forged
     * superblock (inode_size=0) or a caller reaching here before mount-time
     * normalization caused a #DE panic.  Mirror the read-side checks. */
    if (sbi->inode_size == 0 || sbi->inode_size > sbi->block_size)
        return -EINVAL;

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

    /* FIXED (v4.6.0): RPT-§4.11 — keep the write inside the filesystem. */
    if (!ext2_block_in_fs(sbi, inode_table_block) ||
        block_offset >= sbi->sb_raw->s_blocks_count - inode_table_block) {
        return -EIO;
    }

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

    /* FIXED (v4.6.0): RPT-§10.4 — reject logical blocks beyond the
     * triple-indirect address range *before* walking the chain.  Without
     * this, logical_block - (12 + p + p*p) could exceed p^3 and the
     * tind_idx computed from it indexed the triple-indirect block out of
     * bounds; the trailing -EFBIG return was dead code. */
    uint64_t max_blocks = (uint64_t)EXT2_NDIR_BLOCKS + ptrs_per_block
        + (uint64_t)ptrs_per_block * ptrs_per_block
        + (uint64_t)ptrs_per_block * ptrs_per_block * ptrs_per_block;
    if ((uint64_t)logical_block >= max_blocks) return -EFBIG;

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
    /* (The "beyond triple indirect" -EFBIG case is checked at the top of this
     * function; the former trailing return was unreachable dead code.) */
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

    /* FIXED (v4.6.0): RPT-§10.4 — same upper-bound check as the read path. */
    uint64_t max_blocks = (uint64_t)EXT2_NDIR_BLOCKS + ptrs_per_block
        + (uint64_t)ptrs_per_block * ptrs_per_block
        + (uint64_t)ptrs_per_block * ptrs_per_block * ptrs_per_block;
    if ((uint64_t)logical_block >= max_blocks) return -EFBIG;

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
    /* (The "beyond triple indirect" case is rejected at the top of this
     * function; the former trailing return was unreachable dead code.) */
}

/*
 * Allocate a new block (simplified: scans the block bitmap of each group).
 *
 * FIXED (v4.11.0): P1-20 — no private spinlock is needed (or allowed) any
 * more: every mutating ext2 entry point (file write, create, unlink, rmdir,
 * truncate) runs under ext2_lock(), the blocking filesystem mutex, so the
 * bitmap read-modify-write below is serialized without holding a spinlock
 * across the device I/O.
 */
static uint32_t ext2_alloc_block(struct ext2_sb_info *sbi) {
    /* Find the last allocated block by scanning block bitmaps */
    /* This is a simplistic approach — for real use, maintain free lists */
    uint32_t group = 0;
    for (group = 0; group < sbi->num_groups; group++) {
        if (sbi->gd[group].bg_free_blocks_count > 0) {
            /* Read the block bitmap to find a free block */
            uint32_t bitmap_block = sbi->gd[group].bg_block_bitmap;
            uint8_t *bitmap = (uint8_t *)kmalloc(sbi->block_size);
            if (!bitmap) { return 0; }

            if (read_block(sbi->bdev, sbi->block_size, bitmap_block, bitmap) < 0) {
                kfree(bitmap);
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
            /* FIXED (v4.6.0): RPT-§10.4 — group 0 starts at first_data_block,
             * so the last group's real block count must be computed from
             * first_data_block + group*bpg; the old expression allowed one
             * out-of-range block to be allocated at the end of a small
             * filesystem (bit index past s_blocks_count). */
            uint32_t group_start = sbi->first_data_block +
                                   group * sbi->blocks_per_group;
            if (group_start >= sbi->sb_raw->s_blocks_count) {
                kfree(bitmap);
                continue;
            }
            uint32_t remaining = sbi->sb_raw->s_blocks_count - group_start;
            if (blocks_in_group > remaining) blocks_in_group = remaining;
            uint32_t found = 0;
            for (uint32_t i = 0; i < blocks_in_group && i < sbi->block_size * 8; i++) {
                uint32_t byte_idx = i / 8;
                uint32_t bit_idx  = i % 8;
                if (!(bitmap[byte_idx] & (1u << bit_idx))) {
                    /* Found a free block — mark it used */
                    bitmap[byte_idx] |= (uint8_t)(1u << bit_idx);
                    /* FIXED (v4.13.0): AUDIT-P2-22 — every metadata write on
                     * the allocation path is now checked; a silent failure
                     * left the bitmap/counters disagreeing (double alloc). */
                    if (write_block(sbi->bdev, sbi->block_size, bitmap_block, bitmap) < 0) {
                        log_printf(LOG_LEVEL_ERR, "ext2: block bitmap write failed (group %u)\n", group);
                        kfree(bitmap);
                        return 0;
                    }
                    sbi->gd[group].bg_free_blocks_count--;
                    if (ext2_write_gd(sbi, group) < 0) {
                        log_printf(LOG_LEVEL_ERR, "ext2: group descriptor write failed (group %u)\n", group);
                        sbi->gd[group].bg_free_blocks_count++;
                        bitmap[byte_idx] &= (uint8_t)~(1u << bit_idx);
                        (void)write_block(sbi->bdev, sbi->block_size, bitmap_block, bitmap);
                        kfree(bitmap);
                        return 0;
                    }
                    if (sbi->sb_raw->s_free_blocks_count > 0)
                        sbi->sb_raw->s_free_blocks_count--;
                    if (ext2_write_sb(sbi) < 0)
                        log_printf(LOG_LEVEL_WARN, "ext2: superblock counter write failed (alloc block)\n");
                    found = group_start + i;
                    kfree(bitmap);
                    return found;
                }
            }
            kfree(bitmap);
        }
    }
    return 0; /* no free blocks */
}

/*
 * Allocate a new inode.
 */
static uint32_t ext2_alloc_inode(struct ext2_sb_info *sbi) {
    uint32_t group;
    for (group = 0; group < sbi->num_groups; group++) {
        if (sbi->gd[group].bg_free_inodes_count > 0) {
            uint32_t bitmap_block = sbi->gd[group].bg_inode_bitmap;
            uint8_t *bitmap = (uint8_t *)kmalloc(sbi->block_size);
            if (!bitmap) { return 0; }

            if (read_block(sbi->bdev, sbi->block_size, bitmap_block, bitmap) < 0) {
                kfree(bitmap);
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
                /* FIXED (v4.6.0): RPT-§10.4 — guard against a group whose
                 * first inode is already past s_inodes_count (underflow). */
                if (group_start_ino >= sbi->sb_raw->s_inodes_count) {
                    kfree(bitmap);
                    continue;
                }
                uint32_t remaining_ino = sbi->sb_raw->s_inodes_count - group_start_ino;
                if (inodes_in_group > remaining_ino) inodes_in_group = remaining_ino;
            }
            for (uint32_t i = 0; i < inodes_in_group && i < sbi->block_size * 8; i++) {
                uint32_t byte_idx = i / 8;
                uint32_t bit_idx  = i % 8;
                if (!(bitmap[byte_idx] & (1u << bit_idx))) {
                    bitmap[byte_idx] |= (uint8_t)(1u << bit_idx);
                    if (write_block(sbi->bdev, sbi->block_size, bitmap_block, bitmap) < 0) {
                        log_printf(LOG_LEVEL_ERR, "ext2: inode bitmap write failed (group %u)\n", group);
                        kfree(bitmap);
                        return 0;
                    }
                    sbi->gd[group].bg_free_inodes_count--;
                    if (ext2_write_gd(sbi, group) < 0) {
                        log_printf(LOG_LEVEL_ERR, "ext2: group descriptor write failed (group %u)\n", group);
                        sbi->gd[group].bg_free_inodes_count++;
                        bitmap[byte_idx] &= (uint8_t)~(1u << bit_idx);
                        (void)write_block(sbi->bdev, sbi->block_size, bitmap_block, bitmap);
                        kfree(bitmap);
                        return 0;
                    }
                    if (sbi->sb_raw->s_free_inodes_count > 0)
                        sbi->sb_raw->s_free_inodes_count--;
                    if (ext2_write_sb(sbi) < 0)
                        log_printf(LOG_LEVEL_WARN, "ext2: superblock counter write failed (alloc inode)\n");
                    kfree(bitmap);
                    return group * sbi->inodes_per_group + i + 1;
                }
            }
            kfree(bitmap);
        }
    }
    return 0;
}

/*
 * Free an allocated block (used for cleanup on error paths).
 *
 * FIXED (v4.14.0): P1-10 — returns 1 only when this call actually cleared an
 * allocated bit and accounted for the free.  A block whose bitmap bit is
 * already clear is left alone and reported as 0: re-freeing it used to bump
 * bg_free_blocks_count / s_free_blocks_count a second time, which is how a
 * duplicated or cyclic pointer in the block tree inflated the free counts.
 * The caller (free traversal) uses the result to stop on a failed free so a
 * cycle can never be re-walked when the bitmap update did not stick.
 */
static int ext2_free_block(struct ext2_sb_info *sbi, uint32_t blk) {
    if (blk == 0) return 0;
    /* FIXED (v4.6.0): RPT-§10.4 — a block number below the first data block
     * (or past the end of the fs) made the group/index subtraction wrap and
     * freed a bit in an unrelated bitmap group. */
    if (blk < sbi->first_data_block || blk >= sbi->sb_raw->s_blocks_count)
        return 0;
    uint32_t group = (blk - sbi->first_data_block) / sbi->blocks_per_group;
    uint32_t index = (blk - sbi->first_data_block) % sbi->blocks_per_group;
    if (group >= sbi->num_groups) return 0;
    if (index >= sbi->block_size * 8) return 0;

    uint32_t bitmap_block = sbi->gd[group].bg_block_bitmap;
    if (!ext2_block_in_fs(sbi, bitmap_block)) return 0;
    uint8_t *bitmap = (uint8_t *)kmalloc(sbi->block_size);
    if (!bitmap) return 0;

    if (read_block(sbi->bdev, sbi->block_size, bitmap_block, bitmap) < 0) {
        kfree(bitmap);
        return 0;
    }

    uint32_t byte_idx = index / 8;
    uint32_t bit_idx  = index % 8;
    /*
     * While a compound transaction is open the on-disk bitmap does not yet
     * contain the transaction's own pending allocations (write_block()
     * queues them in the journal), so the "already free" test would be
     * stale for a rollback of a block allocated in the same transaction.
     * In that case always apply the free (the queued clear becomes the
     * latest version of the bitmap).  Outside a transaction the on-disk
     * bitmap is authoritative and the idempotency check is exact.
     */
    if (!journal_compound_active() &&
        !(bitmap[byte_idx] & (1u << bit_idx))) {
        /* Already free: do not count it again. */
        kfree(bitmap);
        return 0;
    }
    bitmap[byte_idx] &= (uint8_t)~(1u << bit_idx);
    if (write_block(sbi->bdev, sbi->block_size, bitmap_block, bitmap) < 0) {
        log_printf(LOG_LEVEL_ERR, "ext2: block bitmap write failed (free, group %u)\n", group);
        kfree(bitmap);
        return 0;
    }
    sbi->gd[group].bg_free_blocks_count++;
    if (ext2_write_gd(sbi, group) < 0) {
        log_printf(LOG_LEVEL_ERR, "ext2: group descriptor write failed (free, group %u)\n", group);
        sbi->gd[group].bg_free_blocks_count--;
        bitmap[byte_idx] |= (uint8_t)(1u << bit_idx);
        (void)write_block(sbi->bdev, sbi->block_size, bitmap_block, bitmap);
        kfree(bitmap);
        return 0;
    }
    sbi->sb_raw->s_free_blocks_count++;
    if (ext2_write_sb(sbi) < 0)
        log_printf(LOG_LEVEL_WARN, "ext2: superblock counter write failed (free block)\n");
    kfree(bitmap);
    return 1;
}

/*
 * Free an allocated inode (used for cleanup on error paths).
 */
static void ext2_free_inode(struct ext2_sb_info *sbi, uint32_t ino) {
    if (ino == 0) return;
    /* FIXED (v4.6.0): RPT-§10.4 — never free a bit for a non-existent inode
     * (forged/corrupt inode number wrapped the group math before). */
    if (ino > sbi->sb_raw->s_inodes_count) return;
    uint32_t group = (ino - 1) / sbi->inodes_per_group;
    uint32_t index = (ino - 1) % sbi->inodes_per_group;
    if (group >= sbi->num_groups) return;
    if (index >= sbi->block_size * 8) return;

    uint32_t bitmap_block = sbi->gd[group].bg_inode_bitmap;
    if (!ext2_block_in_fs(sbi, bitmap_block)) return;
    uint8_t *bitmap = (uint8_t *)kmalloc(sbi->block_size);
    if (!bitmap) return;

    if (read_block(sbi->bdev, sbi->block_size, bitmap_block, bitmap) < 0) {
        kfree(bitmap);
        return;
    }

    uint32_t byte_idx = index / 8;
    uint32_t bit_idx  = index % 8;
    bitmap[byte_idx] &= (uint8_t)~(1u << bit_idx);
    if (write_block(sbi->bdev, sbi->block_size, bitmap_block, bitmap) < 0) {
        log_printf(LOG_LEVEL_ERR, "ext2: inode bitmap write failed (free, group %u)\n", group);
        kfree(bitmap);
        return;
    }
    sbi->gd[group].bg_free_inodes_count++;
    if (ext2_write_gd(sbi, group) < 0) {
        log_printf(LOG_LEVEL_ERR, "ext2: group descriptor write failed (free, group %u)\n", group);
        sbi->gd[group].bg_free_inodes_count--;
        bitmap[byte_idx] |= (uint8_t)(1u << bit_idx);
        (void)write_block(sbi->bdev, sbi->block_size, bitmap_block, bitmap);
        kfree(bitmap);
        return;
    }
    sbi->sb_raw->s_free_inodes_count++;
    if (ext2_write_sb(sbi) < 0)
        log_printf(LOG_LEVEL_WARN, "ext2: superblock counter write failed (free inode)\n");
    kfree(bitmap);
}

/*
 * FIXED (v4.6.0): RPT-§10.4 — release an inode's whole data-block tree
 * (direct, single, double and triple indirect).  unlink used to clear only
 * the directory entry: the data blocks and the inode's bitmap bit leaked
 * forever, and a deleted-then-reused inode number inherited stale blocks.
 *
 * FIXED (v4.14.0): P1-10 — a malicious image may make the same physical
 * block appear several times (or make an indirect block point back at an
 * ancestor).  Walking that graph without bookkeeping costs up to
 * ptrs^(level+1) reads on a 4 KiB-block image (~10^9) and frees the same
 * bitmap bit over and over, inflating the free counters.  One release now
 * owns a visited set shared by ALL roots of the inode:
 *   - preferred: one bit per filesystem block (at most 4 MiB).  A block
 *     already marked is skipped before any read, recursion or counter
 *     update, so cycles and duplicate pointers cost O(1) and are freed (and
 *     counted) exactly once.  The bitmap is always freed on return.
 *   - if the bitmap cannot be allocated: fall back to the on-disk block
 *     bitmap.  Every block is checked there first and the block itself is
 *     freed BEFORE descending into its children, so a link back to an
 *     ancestor observes "already free" and stops.  A failed free also stops
 *     the descent.  Unreadable bitmap answers "free" (skip): leaking an
 *     allocation is safe, re-walking a cycle is not.
 * @level: 0 = @blk is a data block; n > 0 = @blk is an indirect block whose
 * entries are (n-1)-level trees.
 */
#define EXT2_FREE_VISIT_MAX_BYTES (4u << 20)

struct ext2_free_ctx {
    struct ext2_sb_info *sbi;
    uint8_t *visited;      /* NULL => on-disk block-bitmap fallback */
    uint32_t nblocks;
};

/* Mark @blk visited for this release; 1 if it already was. */
static int ext2_free_visit_seen(struct ext2_free_ctx *ctx, uint32_t blk) {
    if (blk >= ctx->nblocks) return 1;
    uint8_t mask = (uint8_t)(1u << (blk & 7u));
    if (ctx->visited[blk >> 3] & mask) return 1;
    ctx->visited[blk >> 3] |= mask;
    return 0;
}

/* Fallback for ext2_free_visit_seen when no visited bitmap is available:
 * consult the on-disk block bitmap.  Any error answers "free" so the caller
 * skips the block rather than risk an unbounded walk. */
static int ext2_block_bitmap_says_free(struct ext2_sb_info *sbi, uint32_t blk) {
    if (blk < sbi->first_data_block ||
        blk >= sbi->sb_raw->s_blocks_count) return 1;
    uint64_t delta = (uint64_t)blk - sbi->first_data_block;
    uint32_t group = (uint32_t)(delta / sbi->blocks_per_group);
    uint32_t index = (uint32_t)(delta % sbi->blocks_per_group);
    if (group >= sbi->num_groups) return 1;
    if (index >= sbi->block_size * 8) return 1;
    uint32_t bitmap_block = sbi->gd[group].bg_block_bitmap;
    if (!ext2_block_in_fs(sbi, bitmap_block)) return 1;
    uint8_t *bitmap = (uint8_t *)kmalloc(sbi->block_size);
    if (!bitmap) return 1;
    int is_free = 1;
    if (read_block(sbi->bdev, sbi->block_size, bitmap_block, bitmap) == 0)
        is_free = !(bitmap[index / 8] & (1u << (index % 8)));
    kfree(bitmap);
    return is_free;
}

static void ext2_free_block_tree_ctx(struct ext2_free_ctx *ctx, uint32_t blk,
                                     int level) {
    struct ext2_sb_info *sbi = ctx->sbi;
    if (blk == 0) return;
    if (blk < sbi->first_data_block ||
        blk >= sbi->sb_raw->s_blocks_count) return;

    if (ctx->visited) {
        if (ext2_free_visit_seen(ctx, blk)) return;
    } else if (ext2_block_bitmap_says_free(sbi, blk)) {
        return;
    }

    if (level > 0) {
        uint32_t *ind = (uint32_t *)kmalloc(sbi->block_size);
        if (!ind) return;   /* keep the subtree allocated rather than leak bits */
        if (read_block(sbi->bdev, sbi->block_size, blk, ind) < 0) {
            kfree(ind);
            return;
        }
        uint32_t n = sbi->block_size / 4;
        if (ctx->visited) {
            for (uint32_t i = 0; i < n; i++)
                ext2_free_block_tree_ctx(ctx, ind[i], level - 1);
            kfree(ind);
            ext2_free_block(sbi, blk);
        } else {
            /* Fallback: pre-order free.  If the bitmap could not be updated
             * the bit is still set, so children (possibly pointing back
             * here) would be re-walked: stop instead. */
            int freed = ext2_free_block(sbi, blk);
            if (freed) {
                for (uint32_t i = 0; i < n; i++)
                    ext2_free_block_tree_ctx(ctx, ind[i], level - 1);
            }
            kfree(ind);
        }
        return;
    }
    ext2_free_block(sbi, blk);
}

static void ext2_free_inode_blocks(struct ext2_sb_info *sbi,
                                   const struct ext2_inode *raw) {
    if (!sbi || !raw || !sbi->sb_raw) return;
    struct ext2_free_ctx ctx;
    ctx.sbi = sbi;
    ctx.nblocks = sbi->sb_raw->s_blocks_count;
    ctx.visited = NULL;
    uint64_t bytes = ((uint64_t)ctx.nblocks + 7u) / 8u;
    if (bytes > 0 && bytes <= EXT2_FREE_VISIT_MAX_BYTES) {
        ctx.visited = (uint8_t *)kmalloc((size_t)bytes);
        if (ctx.visited) memset(ctx.visited, 0, (size_t)bytes);
    }
    if (!ctx.visited) {
        log_printf(LOG_LEVEL_WARN,
                   "ext2: block-tree release using block bitmap (visited map unavailable, %u blocks)\n",
                   ctx.nblocks);
    }
    for (int i = 0; i < EXT2_NDIR_BLOCKS; i++)
        ext2_free_block_tree_ctx(&ctx, raw->i_block[i], 0);
    ext2_free_block_tree_ctx(&ctx, raw->i_block[EXT2_IND_BLOCK], 1);
    ext2_free_block_tree_ctx(&ctx, raw->i_block[EXT2_DIND_BLOCK], 2);
    ext2_free_block_tree_ctx(&ctx, raw->i_block[EXT2_TIND_BLOCK], 3);
    if (ctx.visited) kfree(ctx.visited);
}

/*
 * FIXED (v4.3.4): EXT2-001 — Allocate and resolve a data block through
 * the indirect chain for writing.  Creates intermediate indirect blocks
 * (single, double, triple) as needed.  The newly allocated data block
 * is zero-filled on disk.
 *
 * FIXED (v4.14.0): P2-14 — every data-block zero-fill and every newly
 * initialised indirect block write now has its return value checked.  A
 * failed write used to be discarded and the block handed back as if it held
 * zeroes; a later hole read then disclosed whatever stale bytes were on the
 * reused medium.  The function now builds a missing subtree completely
 * (allocating, zeroing/filling and writing each block), checks every step,
 * and rolls ALL blocks of that traversal back through ext2_free_block() on
 * failure before returning 0 (which the callers already treat as an error
 * and never write into the block).  Only when the whole subtree is ready is
 * the single link from its parent published with a checked write_block();
 * if that publish fails, the fresh subtree is freed again.  The normal
 * (already allocated) path performs the same reads as before, and a
 * successful allocation uses one scratch buffer for all levels instead of
 * one kmalloc per level.
 *
 * Returns the physical block number on success, 0 on failure.
 */
#define EXT2_ALLOC_FRESH_MAX 4

/*
 * Allocate and initialise one fresh block of a missing subtree.
 * @level 0 = data block (zero-filled); level > 0 = indirect block whose
 * idx[0] slot points at the freshly built child.  @idx points at the
 * indices for this level and below.  @fresh records every block allocated
 * by this build so the caller can roll the whole subtree back if any later
 * step fails.  Returns the new block number, or 0 (caller releases @fresh).
 */
static uint32_t ext2_alloc_zero_subtree(struct ext2_sb_info *sbi,
                                        const uint32_t *idx, int level,
                                        uint8_t *scratch,
                                        uint32_t *fresh, int *nfresh) {
    uint32_t block_size = sbi->block_size;
    if (*nfresh >= EXT2_ALLOC_FRESH_MAX) return 0;
    uint32_t blk = ext2_alloc_block(sbi);
    if (blk == 0) return 0;
    fresh[(*nfresh)++] = blk;

    uint32_t child = 0;
    if (level > 0) {
        child = ext2_alloc_zero_subtree(sbi, idx + 1, level - 1,
                                        scratch, fresh, nfresh);
        if (child == 0) return 0;
    }

    memset(scratch, 0, block_size);
    if (level > 0) ((uint32_t *)scratch)[idx[0]] = child;
    if (write_block(sbi->bdev, block_size, blk, scratch) < 0) {
        log_printf(LOG_LEVEL_ERR,
                   "ext2: write of new %s block %u failed — allocation rolled back\n",
                   level > 0 ? "indirect" : "data", blk);
        return 0;
    }
    return blk;
}

static void ext2_release_fresh_blocks(struct ext2_sb_info *sbi,
                                      const uint32_t *fresh, int nfresh) {
    for (int i = 0; i < nfresh; i++) ext2_free_block(sbi, fresh[i]);
}

static uint32_t ext2_alloc_block_indirect(struct ext2_sb_info *sbi,
                                          struct ext2_inode *raw,
                                          uint32_t logical_block) {
    uint32_t block_size = sbi->block_size;
    uint32_t ptrs_per_block = block_size / 4;
    uint32_t fresh[EXT2_ALLOC_FRESH_MAX];
    int nfresh = 0;
    uint8_t *scratch = NULL;

    /* FIXED (v4.6.0): RPT-§10.4 — bound the logical block before walking /
     * extending the address chain (same limit as the read/write helpers). */
    {
        uint64_t max_blocks = (uint64_t)EXT2_NDIR_BLOCKS + ptrs_per_block
            + (uint64_t)ptrs_per_block * ptrs_per_block
            + (uint64_t)ptrs_per_block * ptrs_per_block * ptrs_per_block;
        if ((uint64_t)logical_block >= max_blocks) return 0;
    }

    /* --- Direct blocks --- */
    if (logical_block < EXT2_NDIR_BLOCKS) {
        if (raw->i_block[logical_block] != 0)
            return raw->i_block[logical_block];
        scratch = (uint8_t *)kmalloc(block_size);
        if (!scratch) return 0;
        uint32_t blk = ext2_alloc_zero_subtree(sbi, NULL, 0, scratch,
                                               fresh, &nfresh);
        kfree(scratch);
        if (blk == 0) {
            ext2_release_fresh_blocks(sbi, fresh, nfresh);
            return 0;
        }
        raw->i_block[logical_block] = blk;
        raw->i_blocks += (block_size / 512);
        return blk;
    }
    logical_block -= EXT2_NDIR_BLOCKS;

    /* Work out the indirect depth and the index at every level. */
    int level;
    uint32_t idx[3] = {0, 0, 0};
    if (logical_block < ptrs_per_block) {
        level = 1;
        idx[0] = logical_block;
    } else {
        logical_block -= ptrs_per_block;
        if ((uint64_t)logical_block < (uint64_t)ptrs_per_block * ptrs_per_block) {
            level = 2;
            idx[0] = logical_block / ptrs_per_block;
            idx[1] = logical_block % ptrs_per_block;
        } else {
            logical_block -= ptrs_per_block * ptrs_per_block;
            if ((uint64_t)logical_block >=
                (uint64_t)ptrs_per_block * ptrs_per_block * ptrs_per_block)
                return 0;
            level = 3;
            idx[0] = logical_block / (ptrs_per_block * ptrs_per_block);
            idx[1] = (logical_block / ptrs_per_block) % ptrs_per_block;
            idx[2] = logical_block % ptrs_per_block;
        }
    }

    uint32_t root_slot = (uint32_t)(EXT2_NDIR_BLOCKS + level - 1);
    uint32_t root = raw->i_block[root_slot];
    uint8_t *buf = (uint8_t *)kmalloc(block_size);
    if (!buf) return 0;

    if (root == 0) {
        /* The whole indirect subtree is missing: build it completely and
         * link it only through the in-memory inode (the caller writes the
         * inode on success). */
        scratch = (uint8_t *)kmalloc(block_size);
        if (!scratch) { kfree(buf); return 0; }
        uint32_t newroot = ext2_alloc_zero_subtree(sbi, idx, level, scratch,
                                                   fresh, &nfresh);
        kfree(scratch);
        if (newroot == 0) {
            ext2_release_fresh_blocks(sbi, fresh, nfresh);
            kfree(buf);
            return 0;
        }
        raw->i_block[root_slot] = newroot;
        raw->i_blocks += (uint32_t)nfresh * (block_size / 512);
        uint32_t data = fresh[nfresh - 1];
        kfree(buf);
        return data;
    }

    if (root >= sbi->sb_raw->s_blocks_count) { kfree(buf); return 0; }
    uint32_t cur = root;
    for (int pos = 0; pos < level; pos++) {
        if (read_block(sbi->bdev, block_size, cur, buf) < 0) {
            kfree(buf);
            return 0;
        }
        uint32_t next = ((uint32_t *)buf)[idx[pos]];
        if (pos == level - 1) {
            if (next != 0) {          /* data block already present */
                kfree(buf);
                return next;
            }
            scratch = (uint8_t *)kmalloc(block_size);
            if (!scratch) { kfree(buf); return 0; }
            uint32_t data = ext2_alloc_zero_subtree(sbi, NULL, 0, scratch,
                                                    fresh, &nfresh);
            kfree(scratch);
            if (data == 0) {
                ext2_release_fresh_blocks(sbi, fresh, nfresh);
                kfree(buf);
                return 0;
            }
            ((uint32_t *)buf)[idx[pos]] = data;
            if (write_block(sbi->bdev, block_size, cur, buf) < 0) {
                log_printf(LOG_LEVEL_ERR,
                           "ext2: failed to link new data block %u into indirect block %u — rolled back\n",
                           data, cur);
                ext2_release_fresh_blocks(sbi, fresh, nfresh);
                kfree(buf);
                return 0;
            }
            raw->i_blocks += (uint32_t)nfresh * (block_size / 512);
            kfree(buf);
            return data;
        }

        if (next == 0) {
            /* Missing subtree rooted below this slot; build it, then publish
             * the single pointer to it in the (existing) parent block. */
            int build_level = level - 1 - pos;
            scratch = (uint8_t *)kmalloc(block_size);
            if (!scratch) { kfree(buf); return 0; }
            uint32_t child = ext2_alloc_zero_subtree(
                sbi, build_level > 0 ? idx + pos + 1 : NULL,
                build_level, scratch, fresh, &nfresh);
            kfree(scratch);
            if (child == 0) {
                ext2_release_fresh_blocks(sbi, fresh, nfresh);
                kfree(buf);
                return 0;
            }
            ((uint32_t *)buf)[idx[pos]] = child;
            if (write_block(sbi->bdev, block_size, cur, buf) < 0) {
                log_printf(LOG_LEVEL_ERR,
                           "ext2: failed to link new subtree root %u into indirect block %u — rolled back\n",
                           child, cur);
                ext2_release_fresh_blocks(sbi, fresh, nfresh);
                kfree(buf);
                return 0;
            }
            raw->i_blocks += (uint32_t)nfresh * (block_size / 512);
            uint32_t data = fresh[nfresh - 1];
            kfree(buf);
            return data;
        }

        if (next >= sbi->sb_raw->s_blocks_count) { kfree(buf); return 0; }
        cur = next;
    }

    kfree(buf);
    return 0;
}

/* ================================================================
 * VFS file operations for ext2 files
 * ================================================================ */

static int ext2_file_open(struct inode *inode, struct file *filp) {
    (void)filp;
    if (!inode || !inode->priv) return -EINVAL;
    /*
     * FIXED (v4.15.1): P0-B — track open file objects so unlink() can defer
     * the block/inode release while the inode is still open (see
     * struct ext2_inode_info::open_refs).
     */
    struct ext2_inode_info *info = (struct ext2_inode_info *)inode->priv;
    ext2_lock();
    info->open_refs++;
    ext2_unlock();
    return 0;
}

static ssize_t ext2_file_read(struct file *filp, void *buf, size_t count,
                              off_t *offset) {
    if (!filp || !filp->inode || !filp->inode->priv) return -EINVAL;
    if (!buf || !offset) return -EINVAL;

    struct ext2_inode_info *info = (struct ext2_inode_info *)filp->inode->priv;
    struct ext2_sb_info *sbi = info->sbi;
    /* FIXED (v4.6.0): RPT-§10.4 — i_size is treated in 64-bit arithmetic so
     * offset+chunk comparisons cannot wrap for huge offsets. */
    uint64_t file_size = info->raw.i_size;
    uint32_t block_size = sbi->block_size;

    /* FIXED (v4.6.0): RPT-§10.4 — never trust the caller with a negative
     * offset (the old code only relied on sys_lseek to filter it). */
    if (*offset < 0) return -EINVAL;
    if (*offset >= (off_t)file_size) return 0;

    size_t total_read = 0;
    uint8_t *block_buf = (uint8_t *)kmalloc(block_size);
    if (!block_buf) return -ENOMEM;

    while (count > 0 && (uint64_t)(*offset) < file_size) {
        uint32_t logical_block = (uint32_t)(*offset / block_size);
        uint32_t block_offset  = (uint32_t)(*offset % block_size);

        if (ext2_read_data_block(sbi, &info->raw, logical_block, block_buf) < 0) {
            kfree(block_buf);
            return total_read > 0 ? (ssize_t)total_read : -EIO;
        }

        size_t chunk = (size_t)(block_size - block_offset);
        if (chunk > count) chunk = count;
        if ((uint64_t)(*offset) + chunk > file_size)
            chunk = (size_t)(file_size - (uint64_t)(*offset));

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
    /* FIXED (v4.6.0): RPT-§10.4 — reject negative offsets before locking. */
    if (*offset < 0) return -EINVAL;

    struct ext2_inode_info *info = (struct ext2_inode_info *)filp->inode->priv;
    struct ext2_sb_info *sbi = info->sbi;
    uint32_t block_size = sbi->block_size;

    /*
     * FIXED (v4.11.0): P1-20 + P2-26 — the old per-inode spinlock was held
     * across block allocation, read-modify-write and journal commits
     * (milliseconds of polled device I/O), and it lived in the inode
     * instance, so a dentry eviction/re-lookup silently split the lock into
     * two instances for the same (dev,ino).  The blocking filesystem lock
     * serializes every ext2 writer instead; no spinlock is held over I/O and
     * there is no per-instance state left to go stale.
     */
    ext2_lock();

    /*
     * FIXED (v4.15.0): P1-B — O_APPEND: resolve the append offset under the
     * same filesystem lock that serializes the write.  The syscall layer
     * used to sample inode->size before vfs_write() took ext2_lock(), so a
     * concurrent appender's data could be silently overwritten.
     */
    if (filp->flags & O_APPEND) *offset = (off_t)info->raw.i_size;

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

    /* FIXED (v4.6.0): RPT-§10.4 — this driver has no large-file support:
     * the on-disk i_size is a 32-bit field (there is no i_dir_acl high-word
     * handling here), so cap the addressable size at 4 GiB-1 and return
     * EFBIG beyond it.  Previously the final `i_size = (uint32_t)*offset`
     * silently wrapped a >4 GiB write to a tiny file size. */
    if (max_offset > (uint64_t)UINT32_MAX)
        max_offset = (uint64_t)UINT32_MAX;

    if ((uint64_t)(*offset) >= max_offset) {
        ext2_unlock();
        return -EFBIG;
    }

    size_t total_written = 0;
    uint8_t *block_buf = (uint8_t *)kmalloc(block_size);
    if (!block_buf) {
        ext2_unlock();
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
            ext2_unlock();
            return total_written > 0 ? (ssize_t)total_written : -ENOSPC;
        }

        /* Read-modify-write for partial block writes */
        if (block_offset != 0 || count < (size_t)block_size) {
            if (ext2_read_data_block(sbi, &info->raw, logical_block, block_buf) < 0) {
                kfree(block_buf);
                ext2_unlock();
                return total_written > 0 ? (ssize_t)total_written : -EIO;
            }
        }

        size_t chunk = (size_t)(block_size - block_offset);
        if (chunk > count) chunk = count;
        /* FIXED (v4.6.0): RPT-§10.4 — never write past the 32-bit i_size
         * limit, so offset+chunk can never wrap when stored. */
        if ((uint64_t)(*offset) + chunk > max_offset)
            chunk = (size_t)(max_offset - (uint64_t)(*offset));
        if (chunk == 0) break;

        memcpy(block_buf + block_offset, (const uint8_t *)buf + total_written, chunk);

        if (ext2_write_data_block(sbi, &info->raw, logical_block, block_buf) < 0) {
            kfree(block_buf);
            ext2_unlock();
            return total_written > 0 ? (ssize_t)total_written : -EIO;
        }

        *offset += (off_t)chunk;
        total_written += chunk;
        count -= chunk;
    }

    /* Update file size if we wrote past the end.  FIXED (v4.6.0):
     * RPT-§10.4 — widen the comparison to 64 bits; the 32-bit cast used to
     * wrap for offsets >= 4 GiB (now impossible thanks to the cap above).
     * FIXED (S5, 1.0 backlog): also refresh the VFS inode's size.  The
     * cached inode returned by open/lookup kept size 0 after a write, so
     * stat()/the self-test saw a stale size even though the on-disk i_size
     * (and a fresh lookup) was correct -- visible on the ext2-root boot
     * that the ext2 path had never been exercised under. */
    if ((uint64_t)(*offset) > (uint64_t)info->raw.i_size)
        info->raw.i_size = (uint32_t)(*offset);
    if (filp->inode->size < (size_t)info->raw.i_size)
        filp->inode->size = (size_t)info->raw.i_size;

    /* Write updated inode back to disk */
    int ret = ext2_write_inode_raw(sbi, info->inode_num, &info->raw);
    if (ret < 0) {
        log_printf(LOG_LEVEL_ERR, "ext2: write_inode_raw failed for inode %u (ret=%d)\n",
                   info->inode_num, ret);
    }

    kfree(block_buf);
    ext2_unlock();
    return (ssize_t)total_written;
}

static int ext2_file_close(struct inode *inode, struct file *filp) {
    (void)filp;
    if (!inode || !inode->priv) return 0;
    struct ext2_inode_info *info = (struct ext2_inode_info *)inode->priv;
    struct ext2_sb_info *sbi = info->sbi;
    if (!sbi) return 0;

    /*
     * FIXED (v4.15.1): P0-B — drop this open file's reference.  For an
     * inode that was unlinked while open, the last close performs the
     * deferred release: zero the on-disk inode, return its data blocks to
     * the block bitmap, clear its inode-bitmap bit, and only then allow the
     * number to be reused (unregister before free so a concurrent create is
     * never refused as a duplicate).  Until this point the inode number and
     * every block stayed allocated, so no other file could alias them.
     */
    ext2_lock();
    if (info->open_refs > 0) info->open_refs--;
    if (info->open_refs == 0 && info->unlinked && info->inode_num != 0) {
        uint32_t ino = info->inode_num;
        struct ext2_inode freed = info->raw;    /* current block map */
        struct ext2_inode zero;
        memset(&zero, 0, sizeof(zero));
        zero.i_links_count = 0;
        info->raw = zero;
        info->unlinked = 0;
        info->inode_num = 0;
        if (info->owner) info->owner->nlink = 0;
        info->owner = NULL;
        (void)ext2_write_inode_raw(sbi, ino, &zero);
        ext2_live_unregister(info);             /* number may be reused now */
        ext2_free_inode_blocks(sbi, &freed);
        ext2_free_inode(sbi, ino);
    }
    ext2_unlock();
    return 0;
}

/*
 * FIXED (v4.11.0): P2-29 — explicit container release callback.
 *
 * fs.h requires every filesystem to provide release_inode; ext2 relied on
 * the VFS generic fallback (name/symlink_target/priv/inode), which is only
 * "accidentally correct" while ext2_inode_info owns no nested allocation.
 * Spell the contract out here so any future nested allocation in
 * ext2_inode_info has an obvious place to be freed, and so the generic
 * fallback never has to know ext2's layout.
 */
static void ext2_release_inode(struct inode *inode) {
    if (!inode) return;
    /*
     * FIXED (v4.14.0): P2-9 — the live-inode registry entry disappears
     * before the ext2_inode_info itself is freed, so the next lookup may
     * create a fresh instance for this (dev,ino) again.
     * FIXED (v4.15.1): P0-B — unregister under ext2_lock: unlink()/close()
     * look up live instances with ext2_live_find() while holding it, and an
     * instance must not vanish between that lookup and its use.
     */
    if (inode->priv) {
        struct ext2_inode_info *info = (struct ext2_inode_info *)inode->priv;
        ext2_lock();
        ext2_live_unregister(info);
        ext2_unlock();
        kfree(info);
        inode->priv = NULL;
    }
    if (inode->symlink_target) kfree(inode->symlink_target);
    if (inode->name) kfree((void *)inode->name);
    if (inode->heap_allocated) kfree(inode);
}

/* Forward declarations */
static struct file_ops ext2_file_ops;
static struct file_ops ext2_dir_ops;

/*
 * FIXED (v4.15.1): P3-10 — i_dir_acl only holds the high 32 bits of the file
 * size when the volume has the LARGE_FILE read-only-compatible feature
 * (ro_compat bit 0x2).  Without it the field is a real ACL block pointer, and
 * reading it as a size produced bogus multi-terabyte sizes.
 */
static int ext2_has_large_file(struct ext2_sb_info *sbi) {
    return sbi && sbi->sb_raw &&
           (sbi->sb_raw->s_feature_ro_compat & 0x0002u) != 0;
}

/*
 * FIXED (v4.15.1): P3-11 — extract an ext2 symlink target.  A "fast" symlink
 * (i_blocks == 0) stores the target bytes inline in i_block[]; a slow one
 * stores them in data blocks.  Both are read into a NUL-terminated string
 * for the VFS inode's symlink_target field.
 */
static char *ext2_read_symlink_target(struct ext2_sb_info *sbi,
                                      const struct ext2_inode *raw) {
    if (!sbi || !raw) return NULL;
    uint32_t len = raw->i_size;
    if (len == 0 || len > 65535u) return NULL;
    char *t = (char *)kmalloc((size_t)len + 1);
    if (!t) return NULL;
    if (raw->i_blocks == 0) {
        if (len > (uint32_t)sizeof(raw->i_block)) { kfree(t); return NULL; }
        memcpy(t, (const uint8_t *)raw->i_block, len);
    } else {
        uint32_t bs = sbi->block_size, done = 0;
        uint8_t *blk = (uint8_t *)kmalloc(bs);
        if (!blk) { kfree(t); return NULL; }
        while (done < len) {
            uint32_t lb = done / bs;
            uint32_t off = done % bs;
            if (ext2_read_data_block(sbi, raw, lb, blk) < 0) {
                kfree(blk); kfree(t); return NULL;
            }
            uint32_t chunk = bs - off;
            if (chunk > len - done) chunk = len - done;
            memcpy(t + done, blk + off, chunk);
            done += chunk;
        }
        kfree(blk);
    }
    t[len] = '\0';
    return t;
}

/*
 * FIXED (v4.15.1): P2-2 — the lookup body runs under ext2_lock() through the
 * wrapper below, so it can no longer race with a concurrent unlink() that
 * removes the entry and frees/recycles the inode number between the directory
 * scan and the live-instance registration (two live instances for one inode
 * number, or a registry entry for an already-freed inode).
 */
static int ext2_dir_lookup_body(struct inode *dir, struct dentry *dentry) {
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
             * FIXED (v4.6.0): RPT-§10.4 — a directory entry is only trusted
             * after it has been proven to lie completely inside this block
             * with rec_len >= 8, 4-byte aligned, and name_len fitting inside
             * rec_len.  Before this, a forged rec_len/name_len let the
             * strncmp below read up to 255 bytes past the kmalloc'd block.
             */
            if (!ext2_dir_entry_valid(block_buf, block_size, block_offset)) {
                log_printf(LOG_LEVEL_ERR,
                           "ext2: corrupt dir entry (off=%u block_offset=%u)\n",
                           off, block_offset);
                kfree(block_buf);
                return -EIO;
            }
            struct ext2_dir_entry *de = (struct ext2_dir_entry *)(block_buf + block_offset);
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
                /* FIXED (v4.11.0): P2-26 — the per-inode write_lock field is
                 * gone; ext2_lock() serializes writers by filesystem, not by
                 * inode instance, so a rebuilt inode cannot lose exclusion. */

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
                child_info->owner  = child_inode;   /* FIXED (v4.15.1): P0-B */
                child_inode->dentry = dentry;
                /* FIXED (v4.6.0): RPT-§4.9 — creator reference; this inode is
                 * heap-allocated, so the VFS must own its release. */
                child_inode->heap_allocated = 1;
                child_inode->refcount = 1;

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
                /*
                 * FIXED (v4.7.2): propagate size and permission bits from
                 * the on-disk inode.  The dentry-cache lookup path left both
                 * at 0, so every ext2 file looked like an empty 0644 file:
                 * O_APPEND/SEEK_END used size 0, and a chmod(0000) only took
                 * effect until the dentry was evicted (audit S-B1).  ext2
                 * keeps the high 32 size bits in i_dir_acl for regular files.
                 */
                child_inode->size = (uint64_t)child_info->raw.i_size;
                if (!child_inode->is_dir &&
                    (child_info->raw.i_mode & EXT2_S_IFREG) &&
                    ext2_has_large_file(sbi)) {
                    child_inode->size |= ((uint64_t)child_info->raw.i_dir_acl << 32);
                }
                child_inode->mode = (int)(child_info->raw.i_mode & 0x0FFF);
                /*
                 * FIXED (v4.14.0): P0-3 — propagate the on-disk owner to the
                 * VFS inode.  The DAC checks in vfs_access_bits() read
                 * inode->uid/gid; leaving them 0 made every file on the
                 * volume look root-owned.
                 */
                child_inode->uid = (int)child_info->raw.i_uid;
                child_inode->gid = (int)child_info->raw.i_gid;
                child_inode->dev = sbi->dev_id;
                child_inode->ino = de->inode;
                /* FIXED (v4.15.1): P3-11 — symlink target from the inode.
                 * Compare the whole file-type nibble: EXT2_S_IFLNK (0xA000)
                 * shares the 0x8000 bit with EXT2_S_IFREG, so a bitwise
                 * `& EXT2_S_IFLNK` test also matched every regular file. */
                if ((child_info->raw.i_mode & 0xF000u) == EXT2_S_IFLNK) {
                    char *tgt = ext2_read_symlink_target(sbi, &child_info->raw);
                    child_inode->symlink_target = tgt;
                    child_inode->size = tgt ? strlen(tgt) : 0;
                    child_inode->mode = 0777;
                }
                /*
                 * FIXED (v4.14.0): P2-9 — register this live instance before
                 * binding it to the dentry.  If the image already has a live
                 * inode with this number (two entries pointing at one inode),
                 * refuse to create a second copy: two raw inode caches would
                 * otherwise overwrite each other on disk.  The first path
                 * keeps working; the alias fails closed.
                 */
                if (ext2_live_register(child_info) != 0) {
                    kfree(name_copy);
                    kfree(child_inode);
                    kfree(child_info);
                    kfree(block_buf);
                    return -EIO;
                }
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

/* FIXED (v4.15.1): P2-2 — serialized directory lookup (see body note). */
static int ext2_dir_lookup(struct inode *dir, struct dentry *dentry) {
    if (!dir || !dir->priv || !dentry) return -EINVAL;
    struct ext2_inode_info *info = (struct ext2_inode_info *)dir->priv;
    if (!info->sbi) return -EINVAL;
    ext2_lock();
    int rc = ext2_dir_lookup_body(dir, dentry);
    ext2_unlock();
    return rc;
}

/* ================================================================
 * VFS file operations tables
 * ================================================================ */

/*
 * ext2_file_truncate: release every data block of a regular file and reset
 * its size to zero.
 *
 * FIXED (v4.9.3): C-EXT2-TRUNC — ext2 had no truncate op at all, so the
 * O_TRUNC branch in sys_open() silently did nothing when the root filesystem
 * was ext2: `> file` redirection kept the old contents and the file stayed
 * allocated.  The block tree is released through the same helper unlink()
 * uses, inside one journal transaction, and the on-disk inode is written
 * back with an empty address space (i_dir_acl also carries the high 32 size
 * bits for regular files, so it must be cleared too).
 */
/*
 * FIXED (v4.15.1): P2-9 — real ext2 truncate to an arbitrary length.
 *
 * ftruncate(fd, len) with len != 0 used to fall through sys_ftruncate's
 * generic branch and only rewrite inode->size in memory: stat() reported the
 * fake size, reads still returned the old data, and the lie disappeared as
 * soon as the dentry was evicted.  The helpers below implement the real
 * thing:
 *   - shrink: every data block with logical index >= ceil(len / block_size)
 *     is removed from the block tree (empty indirect blocks are pruned too
 *     and i_blocks is decremented accordingly), and the tail of the last
 *     kept block beyond len is zeroed so a later growth cannot resurrect old
 *     bytes;
 *   - grow: only i_size is raised; reads of the new range hit holes, which
 *     ext2_read_data_block() already zero-fills (sparse file semantics).
 * All of it runs under ext2_lock and commits through the normal inode write
 * (inside the journal when the volume has one).
 */
static uint32_t ext2_bmap(struct ext2_sb_info *sbi,
                          const struct ext2_inode *raw,
                          uint32_t logical_block);

/* Free an entire subtree rooted at @blk (level 0 = data block, 1..3 =
 * indirect) and return the number of blocks freed (data + indirect). */
static uint32_t ext2_trim_free_tree(struct ext2_sb_info *sbi, uint32_t blk,
                                    int level) {
    if (blk == 0 || blk >= sbi->sb_raw->s_blocks_count) return 0;
    if (level == 0) {
        ext2_free_block(sbi, blk);
        return 1;
    }
    uint32_t freed = 0;
    uint32_t psize = sbi->block_size / 4;
    uint32_t *buf = (uint32_t *)kmalloc(sbi->block_size);
    if (!buf) {
        log_printf(LOG_LEVEL_ERR,
                   "ext2: truncate: out of memory walking indirect block %u (blocks leaked to fsck)\n",
                   blk);
        return 0;
    }
    if (read_block(sbi->bdev, sbi->block_size, blk, buf) < 0) {
        kfree(buf);
        return 0;
    }
    int dirty = 0;
    for (uint32_t i = 0; i < psize; i++) {
        if (buf[i]) {
            freed += ext2_trim_free_tree(sbi, buf[i], level - 1);
            buf[i] = 0;
            dirty = 1;
        }
    }
    if (dirty) (void)write_block(sbi->bdev, sbi->block_size, blk, buf);
    kfree(buf);
    ext2_free_block(sbi, blk);
    return freed + 1;
}

/*
 * Trim logical blocks >= @keep_from from the subtree referenced by *@slot.
 * The subtree covers logical blocks [@base, @base + (block_size/4)^level).
 * Returns the number of blocks freed; clears *@slot when the subtree became
 * empty (including the pruned indirect block itself).
 */
static uint32_t ext2_trim_tree(struct ext2_sb_info *sbi, uint32_t *slot,
                               int level, uint64_t base, uint64_t keep_from) {
    if (*slot == 0) return 0;
    uint32_t psize = sbi->block_size / 4;
    uint64_t span = 1;
    for (int i = 0; i < level; i++) span *= psize;
    uint64_t end = base + span;
    if (end <= keep_from) return 0;
    if (base >= keep_from) {
        uint32_t freed = ext2_trim_free_tree(sbi, *slot, level);
        *slot = 0;
        return freed;
    }
    if (level == 0) return 0;
    uint32_t *buf = (uint32_t *)kmalloc(sbi->block_size);
    if (!buf) return 0;
    if (read_block(sbi->bdev, sbi->block_size, *slot, buf) < 0) {
        kfree(buf);
        return 0;
    }
    uint32_t freed = 0;
    uint64_t cspan = span / psize;
    int any_left = 0;
    for (uint32_t i = 0; i < psize; i++) {
        if (!buf[i]) continue;
        uint64_t cbase = base + (uint64_t)i * cspan;
        if (cbase + cspan <= keep_from) { any_left = 1; continue; }
        freed += ext2_trim_tree(sbi, &buf[i], level - 1, cbase, keep_from);
        if (buf[i]) any_left = 1;
    }
    if (any_left) {
        (void)write_block(sbi->bdev, sbi->block_size, *slot, buf);
    } else {
        ext2_free_block(sbi, *slot);
        *slot = 0;
        freed += 1;
    }
    kfree(buf);
    return freed;
}

static int ext2_file_truncate_size(struct inode *inode, size_t size) {
    if (!inode || !inode->priv) return -EINVAL;
    if (inode->is_dir) return -EISDIR;
    if ((uint64_t)size > (uint64_t)UINT32_MAX) return -EFBIG;

    struct ext2_inode_info *info = (struct ext2_inode_info *)inode->priv;
    struct ext2_sb_info *sbi = info->sbi;
    if (!sbi) return -EINVAL;

    ext2_lock();
    uint32_t old_size = info->raw.i_size;
    uint32_t new_size = (uint32_t)size;
    if (new_size < old_size) {
        uint32_t bs = sbi->block_size;
        uint32_t psize = bs / 4;
        uint64_t old_blocks = ((uint64_t)old_size + bs - 1) / bs;
        uint64_t keep_blocks = ((uint64_t)new_size + bs - 1) / bs;

        if (keep_blocks < old_blocks) {
            /*
             * struct ext2_inode is packed, so &raw.i_block[i] is not an
             * aligned pointer for the compiler's taste: trim a local aligned
             * copy of the block map and copy it back afterwards.
             */
            uint32_t iblk[EXT2_N_BLOCKS];
            memcpy(iblk, info->raw.i_block, sizeof(iblk));
            uint32_t freed = 0;
            for (int i = 0; i < EXT2_NDIR_BLOCKS; i++) {
                freed += ext2_trim_tree(sbi, &iblk[i], 0,
                                        (uint64_t)i, keep_blocks);
            }
            freed += ext2_trim_tree(sbi, &iblk[EXT2_IND_BLOCK], 1,
                                    EXT2_NDIR_BLOCKS, keep_blocks);
            freed += ext2_trim_tree(sbi, &iblk[EXT2_DIND_BLOCK], 2,
                                    EXT2_NDIR_BLOCKS + psize, keep_blocks);
            freed += ext2_trim_tree(sbi, &iblk[EXT2_TIND_BLOCK], 3,
                                    EXT2_NDIR_BLOCKS + (uint64_t)psize +
                                    (uint64_t)psize * psize, keep_blocks);
            memcpy(info->raw.i_block, iblk, sizeof(iblk));
            uint64_t sectors = (uint64_t)freed * (bs / 512);
            if (info->raw.i_blocks >= sectors) info->raw.i_blocks -= (uint32_t)sectors;
            else info->raw.i_blocks = 0;
        }
        /* Zero the tail of the last kept block so a later grow cannot expose
         * old bytes beyond the new length. */
        if ((new_size % bs) != 0) {
            uint32_t lb = new_size / bs;
            if (ext2_bmap(sbi, &info->raw, lb) != 0) {
                uint8_t *buf = (uint8_t *)kmalloc(bs);
                if (buf) {
                    if (ext2_read_data_block(sbi, &info->raw, lb, buf) == 0) {
                        memset(buf + (new_size % bs), 0, bs - (new_size % bs));
                        (void)ext2_write_data_block(sbi, &info->raw, lb, buf);
                    }
                    kfree(buf);
                }
            }
        }
        if (new_size == 0) {
            memset(info->raw.i_block, 0, sizeof(info->raw.i_block));
            info->raw.i_blocks = 0;
        }
    }
    /* grow: sparse — holes read as zero through ext2_read_data_block. */
    info->raw.i_size = new_size;
    info->raw.i_dir_acl = 0;
    int ret = ext2_write_inode_raw(sbi, info->inode_num, &info->raw);
    if (ret == 0) inode->size = (size_t)new_size;
    ext2_unlock();
    return ret < 0 ? -EIO : 0;
}

static int ext2_file_truncate(struct inode *inode) {
    if (!inode || !inode->priv) return -EINVAL;
    if (inode->is_dir) return -EISDIR;

    struct ext2_inode_info *info = (struct ext2_inode_info *)inode->priv;
    struct ext2_sb_info *sbi = info->sbi;
    if (!sbi) return -EINVAL;

    ext2_lock();
    /*
     * FIXED (1.0): JOURNAL-SILENT-BYPASS — split "detach the blocks" from
     * "release them".
     *
     * Releasing one block drives three metadata writes (block bitmap, group
     * descriptor, superblock), so freeing N blocks needed 3N journal slots
     * while a compound transaction holds at most one journal-descriptor's
     * worth (48-49 blocks at 1KB).  Any file larger than ~16 blocks overran
     * the transaction and the overflow silently bypassed the journal.
     *
     * The inode update (empty address space, size 0) is the atomic part and
     * commits first; the actual frees then run one small transaction each.
     * A crash in between leaks blocks (fsck reclaims them) but can never
     * double-free or resurrect data, because the inode that referenced them
     * is already unreachable and durable.
     */
    int txn = ext2_txn_begin(sbi, 8);

    struct ext2_inode freed = info->raw;      /* block map, before clearing */
    memset(info->raw.i_block, 0, sizeof(info->raw.i_block));
    info->raw.i_size    = 0;
    info->raw.i_blocks  = 0;
    info->raw.i_dir_acl = 0;

    int ret = ext2_write_inode_raw(sbi, info->inode_num, &info->raw);

    ext2_txn_end(sbi, txn);

    if (ret == 0) {
        ext2_free_inode_blocks(sbi, &freed);
        inode->size = 0;
    }
    ext2_unlock();

    if (ret < 0) return -EIO;
    return 0;
}

/*
 * FIXED (v4.15.1): P2-10 — persist chmod/chown to the on-disk inode.
 * The VFS inode is rebuilt from disk after dentry eviction, so updating only
 * inode->mode / inode->uid / inode->gid made the change revert on the next
 * lookup.  Both callbacks run under ext2_lock and write the file's normal
 * inode back (inside the journal when the volume has one).
 */
static int ext2_file_chmod(struct inode *inode, int mode) {
    if (!inode || !inode->priv) return -EINVAL;
    struct ext2_inode_info *info = (struct ext2_inode_info *)inode->priv;
    struct ext2_sb_info *sbi = info->sbi;
    if (!sbi || info->inode_num == 0) return -EINVAL;
    ext2_lock();
    info->raw.i_mode = (uint16_t)((info->raw.i_mode & ~0x0FFFu) | ((uint16_t)mode & 0x0FFFu));
    int ret = ext2_write_inode_raw(sbi, info->inode_num, &info->raw);
    if (ret == 0) inode->mode = (uint16_t)(info->raw.i_mode & 0x0FFFu);
    ext2_unlock();
    return ret < 0 ? -EIO : 0;
}

static int ext2_file_chown(struct inode *inode, int uid, int gid) {
    if (!inode || !inode->priv) return -EINVAL;
    struct ext2_inode_info *info = (struct ext2_inode_info *)inode->priv;
    struct ext2_sb_info *sbi = info->sbi;
    if (!sbi || info->inode_num == 0) return -EINVAL;
    ext2_lock();
    if (uid != -1) info->raw.i_uid = (uint16_t)uid;
    if (gid != -1) info->raw.i_gid = (uint16_t)gid;
    int ret = ext2_write_inode_raw(sbi, info->inode_num, &info->raw);
    if (ret == 0) {
        if (uid != -1) inode->uid = (int)info->raw.i_uid;
        if (gid != -1) inode->gid = (int)info->raw.i_gid;
    }
    ext2_unlock();
    return ret < 0 ? -EIO : 0;
}

static struct file_ops ext2_file_ops = {
    .open   = ext2_file_open,
    .read   = ext2_file_read,
    .write  = ext2_file_write,
    .close  = ext2_file_close,
    .truncate = ext2_file_truncate,
    .truncate_size = ext2_file_truncate_size,   /* FIXED (v4.15.1): P2-9 */
    .chmod  = ext2_file_chmod,                  /* FIXED (v4.15.1): P2-10 */
    .chown  = ext2_file_chown,                  /* FIXED (v4.15.1): P2-10 */
    .lookup = NULL,
    .release_inode = ext2_release_inode,   /* FIXED (v4.11.0): P2-29 */
};

/* Forward declarations for the dir-op adapters (defined after ext2_create) */
static int ext2_ops_create(struct inode *dir, const char *name, int flags);
static int ext2_ops_mkdir(struct inode *dir, const char *name);
static int ext2_ops_rmdir(struct inode *dir, const char *name);
static int ext2_ops_unlink(struct inode *dir, const char *name);
static int ext2_ops_rename(struct inode *olddir, const char *oldname,
                           struct inode *newdir, const char *newname);
/* FIXED (v4.11.0): P2-31 — ext2_create() uses ext2_bmap() (defined later)
 * to prove that the append slot it is about to allocate is really a hole. */
static uint32_t ext2_bmap(struct ext2_sb_info *sbi,
                          const struct ext2_inode *raw,
                          uint32_t logical_block);

/*
 * FIXED (v4.9.3): C-DIR-ENUM — getdents(2) reaches a filesystem through
 * vfs_read(), so a directory whose file_ops has .read == NULL cannot be
 * enumerated at all.  ext2_readdir() has existed since v4.3 and already
 * emits exactly the internal ext2_dir_entry layout that sys_getdents64()
 * consumes, but nothing ever called it (dead code): on an ext2 root every
 * `ls`, `cat <dir>` and getdents64() failed and the kernel shell silently
 * fell back to the dentry cache, so only names that had been looked up
 * before were ever listed.  This adapter is the missing bridge.
 */
static ssize_t ext2_dir_read(struct file *filp, void *buf, size_t count,
                             off_t *offset);

static struct file_ops ext2_dir_ops = {
    .open   = ext2_file_open,
    .read   = ext2_dir_read,
    .write  = NULL,
    .close  = ext2_file_close,
    .lookup = ext2_dir_lookup,
    .create = ext2_ops_create,
    .mkdir  = ext2_ops_mkdir,
    .rmdir  = ext2_ops_rmdir,
    .unlink = ext2_ops_unlink,
    .rename = ext2_ops_rename,
    .chmod  = ext2_file_chmod,             /* FIXED (v4.15.1): P2-10 */
    .chown  = ext2_file_chown,             /* FIXED (v4.15.1): P2-10 */
    .release_inode = ext2_release_inode,   /* FIXED (v4.11.0): P2-29 */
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
    /* FIXED (v4.11.0): P2-26 — no per-inode lock to initialise any more. */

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
    /* FIXED (v4.6.0): RPT-§4.9 — every fs-created inode carries one
     * reference for its creator (frozen fs.h protocol). */
    inode->refcount = 1;

    inode->name  = NULL;
    inode->priv  = info;
    info->owner  = inode;   /* FIXED (v4.15.1): P0-B */
    inode->ops   = (info->raw.i_mode & EXT2_S_IFDIR) ? &ext2_dir_ops : &ext2_file_ops;
    inode->is_dir = (info->raw.i_mode & EXT2_S_IFDIR) ? 1 : 0;
    /*
     * FIXED (v4.7.0): the VFS inode never received the on-disk size or
     * permission bits.  Every consumer therefore saw size 0:
     *   - O_APPEND computed the append offset from inode->size, so an
     *     append overwrote the file from byte 0 (silent data loss);
     *   - lseek(SEEK_END) returned 0 and stat() reported 0 bytes;
     *   - `ls -l` showed "?" for every ext2 file.
     * The ext2 inode stores size in i_size (low 32 bits) with the high 32
     * bits in i_dir_acl for regular files (ext2 rev >= 1).
     */
    inode->size = (uint64_t)info->raw.i_size;
    if (!inode->is_dir && (info->raw.i_mode & EXT2_S_IFREG) &&
        ext2_has_large_file(sbi)) {
        /* i_dir_acl doubles as the upper 32 bits of the file size only when
         * LARGE_FILE is set (FIXED v4.15.1: P3-10). */
        inode->size |= ((uint64_t)info->raw.i_dir_acl << 32);
    }
    /* Permission bits: keep the low 12 bits (rwx + setuid/setgid/sticky)
     * and the file-type-independent mode. */
    inode->mode = (uint32_t)(info->raw.i_mode & 0x0FFF);
    /* FIXED (v4.14.0): P0-3 — expose the on-disk owner to the VFS. */
    inode->uid = (int)info->raw.i_uid;
    inode->gid = (int)info->raw.i_gid;
    inode->dev = sbi->dev_id;   /* FIXED (v4.14.0): P2-9 identity */
    inode->ino = inum;
    /* FIXED (v4.15.1): P3-11 — symlink target from the inode (compare the
     * full file-type nibble; 0xA000 shares 0x8000 with regular files). */
    if ((info->raw.i_mode & 0xF000u) == EXT2_S_IFLNK) {
        char *tgt = ext2_read_symlink_target(sbi, &info->raw);
        inode->symlink_target = tgt;
        inode->size = tgt ? strlen(tgt) : 0;
        inode->mode = 0777;
    }

    /* FIXED (v4.14.0): P2-9 — publish this live instance or refuse the
     * duplicate (same reasoning as ext2_dir_lookup).  A fresh inode number
     * from ext2_create cannot collide; a mount/inode read of an already-live
     * inode is refused instead of producing two cached copies. */
    if (ext2_live_register(info) != 0) {
        kfree(inode);
        kfree(info);
        return NULL;
    }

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

    /* FIXED (v4.6.0): RPT-§10.4 — reject negative offsets explicitly (the
     * uint32 cast below would otherwise turn -1 into 0xFFFFFFFF). */
    if (*offset < 0) return -EINVAL;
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

            /* FIXED (v4.6.0): RPT-§10.4 — see ext2_dir_lookup: every entry
             * is bounds-validated before any field is copied out, otherwise
             * the memcpy below could read past the directory block. */
            if (!ext2_dir_entry_valid(block_buf, block_size, block_offset)) {
                log_printf(LOG_LEVEL_ERR,
                           "ext2: corrupt dir entry in readdir (pos=%u)\n", pos);
                kfree(block_buf);
                *offset = (off_t)pos;
                return total > 0 ? (ssize_t)total : -EIO;
            }
            struct ext2_dir_entry *de = (struct ext2_dir_entry *)(block_buf + block_offset);

            if (de->inode == 0) {
                /* Skip deleted/unused entries */
                pos += de->rec_len;
                block_offset += de->rec_len;
                continue;
            }

            uint16_t entry_size = rec_len_for_name(de->name_len);
            /* FIXED (v4.6.0): RPT-§10.4 — the compacted output entry must
             * still fit inside the validated on-disk entry. */
            if (entry_size > de->rec_len) {
                kfree(block_buf);
                *offset = (off_t)pos;
                return total > 0 ? (ssize_t)total : -EIO;
            }
            if (total + entry_size > bufsize) {
                /* Buffer full — stop here.  FIXED (v4.11.0): P2-36 — if not
                 * even ONE record fits, report -EINVAL instead of 0 (0 is
                 * EOF and made userspace silently drop the rest). */
                kfree(block_buf);
                *offset = (off_t)pos;
                return total > 0 ? (ssize_t)total : -EINVAL;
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
 * ext2_dir_read: struct file_ops.read adapter for directories.
 *
 * FIXED (v4.9.3): C-DIR-ENUM — wired into ext2_dir_ops.read.  VFS and the
 * getdents64 implementation both go through vfs_read(), which passes the
 * caller's cookie in *offset; ext2_readdir() uses exactly that protocol
 * (it advances *offset past the entries it emitted and returns 0 at EOF).
 *
 * count < 16 cannot hold even a minimal record (8-byte header + 1-byte
 * name, 4-byte aligned), so report -EINVAL instead of the old 0 ("EOF",
 * which silently hid the whole directory).  FIXED (v4.11.0): P2-36.
 */
static ssize_t ext2_dir_read(struct file *filp, void *buf, size_t count,
                             off_t *offset) {
    if (!filp || !filp->inode || !filp->inode->priv) return -EINVAL;
    if (!filp->inode->is_dir) return -ENOTDIR;
    if (!buf || !offset) return -EINVAL;
    if (count < 16) return -EINVAL;
    return ext2_readdir(filp->inode, buf, count, offset);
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

    /* FIXED (v4.6.0): RPT-§10.4 — serialize all directory mutations. */
    ext2_lock();

    /* FIXED (v4.6.0): RPT-§10.4 — one crash-atomic transaction for the whole
     * create (inode + directory entry + bitmaps + GD). */
    int txn = ext2_txn_begin(sbi, 48);

    uint32_t new_ino = 0;
    uint32_t new_blk = 0;
    uint8_t *block_buf = NULL;

    /* FIXED (v4.13.0): AUDIT-P2-24 — set once the new directory entry has
     * been written to the parent directory: any later failure must clear
     * that entry before freeing the inode, otherwise it stays pointing at
     * a FREE inode (fsck error; next lookup resurrects it). */
    int      de_committed = 0;
    uint32_t de_blk_idx = 0;
    uint32_t de_blk_off = 0;
    /* FIXED (v4.15.1): P1-G — set once the parent's i_links_count was
     * incremented for a new subdirectory; a later failure (e.g. the "." block
     * allocation) must undo it, otherwise the parent keeps a phantom link
     * (e2fsck "directory link count wrong") after the rollback. */
    int      parent_nlink_bumped = 0;

    /* Allocate a new inode */
    new_ino = ext2_alloc_inode(sbi);
    if (new_ino == 0) goto out_free_inode;

    /* Initialize the new inode on disk */
    struct ext2_inode new_raw;
    memset(&new_raw, 0, sizeof(new_raw));
    new_raw.i_mode  = mode | EXT2_S_IRUSR | EXT2_S_IWUSR | EXT2_S_IRGRP | EXT2_S_IROTH;
    /*
     * FIXED (v4.14.0): P0-3 — POSIX ownership: a newly created ext2 inode
     * belongs to the creating task's filesystem ids (root when there is no
     * task, e.g. boot-time construction).  Previously both fields were
     * hard-coded 0, so a guest's own files appeared root-owned and the
     * caller could not even chmod the result of its O_CREAT/mkdir.
     * ext2 i_uid/i_gid are 16-bit on disk; ids are truncated accordingly
     * (this filesystem has no 32-bit uid feature).
     */
    new_raw.i_uid   = (uint16_t)(current ? current->fsuid : 0);
    new_raw.i_gid   = (uint16_t)(current ? current->fsgid : 0);
    new_raw.i_size  = 0;
    new_raw.i_blocks = 0;
    /*
     * FIXED (v4.7.2): a new directory starts with link count 2 (its own "."
     * plus the parent's entry).  The old value 1 made every mkdir'd
     * directory inconsistent on disk: e2fsck reports "directory link count
     * wrong", and rmdir/hard-link bookkeeping misjudges emptiness
     * (audit S-B3).
     */
    new_raw.i_links_count = (mode & EXT2_S_IFDIR) ? 2 : 1;

    if (ext2_write_inode_raw(sbi, new_ino, &new_raw) < 0) goto out_free_inode;

    /* Add a directory entry in the parent directory */
    uint32_t dir_size = dir_info->raw.i_size;
    uint16_t new_rec_len = rec_len_for_name(name_len);
    block_buf = (uint8_t *)kmalloc(block_size);
    if (!block_buf) goto out_free_inode;

    int found_slot = 0;
    uint32_t new_offset = dir_size;

    if (dir_size > 0) {
        /* FIXED (v4.6.0): RPT-§10.4 — read the last directory block through
         * the full indirect chain instead of poking i_block[] directly.
         * Previously a directory whose last block was a hole (i_block==0)
         * fell through to "append at dir_size", read physical block 0 and
         * overwrote the boot block; directories beyond 12 blocks also could
         * not grow.  A hole now reads as zeroes (no slot found) and the
         * append path allocates the block properly. */
        uint32_t last_block_idx = (dir_size - 1) / block_size;
        if ((uint64_t)(last_block_idx + 1) * block_size > UINT32_MAX)
            goto out_free_inode;
        if (ext2_read_data_block(sbi, &dir_info->raw, last_block_idx,
                                 block_buf) == 0) {
            /* Scan the last block for a slot */
            uint32_t off = 0;
            while (off < block_size) {
                /* FIXED (v4.6.0): RPT-§10.4 — never split a corrupt entry. */
                if (!ext2_dir_entry_valid(block_buf, block_size, off))
                    break;
                struct ext2_dir_entry *de =
                    (struct ext2_dir_entry *)(block_buf + off);
                uint16_t min_rec = rec_len_for_name(de->name_len);
                if (min_rec > de->rec_len) break;
                if (de->rec_len >= (uint16_t)(min_rec + new_rec_len)) {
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

                    if (ext2_write_data_block(sbi, &dir_info->raw,
                                              last_block_idx,
                                              block_buf) < 0) {
                        goto out_free_inode;
                    }
                    de_committed = 1;
                    de_blk_idx = last_block_idx;
                    de_blk_off = off + min_rec;
                    found_slot = 1;
                    break;
                }
                off += de->rec_len;
            }
        }

        if (!found_slot) {
            uint64_t next = (uint64_t)(last_block_idx + 1) * block_size;
            if (next > (uint64_t)UINT32_MAX) goto out_free_inode;
            new_offset = (uint32_t)next;
        }
    }

    if (!found_slot) {
        /* Append a new entry. */
        uint32_t blk_idx = new_offset / block_size;
        uint32_t blk_off = new_offset % block_size;

        /* FIXED (v4.6.0): RPT-§4.11/§10.4 — allocate/resolve the block via
         * the indirect-chain helper: it verifies every intermediate pointer
         * against the filesystem, zero-fills a fresh block and never lets a
         * hole turn into a write to physical block 0. */
        /*
         * FIXED (v4.11.0): P2-31 — the append assumes blk_idx is a hole.
         * If a directory's on-disk i_size disagrees with its block chain
         * (crash before i_size was committed, or a foreign/corrupt fs), the
         * block at blk_idx is ALREADY IN USE.  ext2_alloc_block_indirect()
         * would then return that in-use block and the error rollback below
         * would ext2_free_block() it, corrupting a live directory.  Prove
         * the slot is empty first and refuse the append otherwise.
         */
        if (ext2_bmap(sbi, &dir_info->raw, blk_idx) != 0) {
            log_printf(LOG_LEVEL_ERR,
                       "ext2: create append at block %u of dir inode %u: "
                       "block already in use (i_size=%u inconsistent) — refusing\n",
                       blk_idx, dir_info->inode_num, dir_size);
            goto out_free_inode;
        }
        uint32_t phys_block = ext2_alloc_block_indirect(sbi, &dir_info->raw,
                                                        blk_idx);
        if (phys_block == 0) goto out_free_inode;
        /* The slot was proven to be a hole, so this block is definitely
         * fresh and safe to release on the error paths below. */
        if (blk_idx < EXT2_NDIR_BLOCKS) {
            new_blk = phys_block;
        }

        if (blk_off == 0) {
            memset(block_buf, 0, block_size);
        } else {
            /* Read the (now allocated) existing block. */
            if (read_block(sbi->bdev, block_size, phys_block, block_buf) < 0)
                goto out_free_inode;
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
        if (write_block(sbi->bdev, block_size, phys_block, block_buf) < 0) {
            goto out_free_block;
        }
        de_committed = 1;
        de_blk_idx = blk_idx;
        de_blk_off = blk_off;

        dir_info->raw.i_size = (blk_idx + 1) * block_size;
    }

    /* Update parent directory inode */
    ext2_write_inode_raw(sbi, dir_info->inode_num, &dir_info->raw);

    if (mode & EXT2_S_IFDIR) {
        dir_info->raw.i_links_count++;
        parent_nlink_bumped = 1;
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
    struct inode *new_inode = ext2_read_inode_sbi(sbi, new_ino);
    /* FIXED (v4.6.0): RPT-§10.4 — commit the creation transaction and drop
     * the directory mutation lock. */
    ext2_txn_end(sbi, txn);
    ext2_unlock();
    return new_inode;

out_free_block:
    ext2_free_block(sbi, new_blk);
out_free_inode:
    /*
     * FIXED (v4.13.0): AUDIT-P2-24 — withdraw a directory entry that was
     * already written before rolling the inode back.
     *
     * FIXED (v4.15.0): P0-3 — the withdrawal must act on the copy that was
     * written, not on the disk.  On a journaled volume write_block() only
     * QUEUES the modified directory block; the old code called
     * ext2_read_data_block() (a direct disk read) and therefore got the
     * pre-create block back: de->inode == new_ino was never true, nothing
     * was withdrawn, and ext2_txn_end() then committed a directory entry
     * pointing at the freed inode (on-disk metadata corruption on exactly
     * the WAL path this rollback was meant to protect).  de_committed is
     * only set on the two paths where block_buf still holds that modified
     * block, so withdraw the entry in place and queue the corrected block
     * (a later journal entry for the same fs block wins at checkpoint and
     * replay).
     */
    if (de_committed && block_buf &&
        de_blk_off + sizeof(struct ext2_dir_entry) <= block_size) {
        struct ext2_dir_entry *de =
            (struct ext2_dir_entry *)(block_buf + de_blk_off);
        if (de->inode == new_ino) {
            de->inode = 0;
            (void)ext2_write_data_block(sbi, &dir_info->raw, de_blk_idx, block_buf);
        }
    }
    /*
     * FIXED (v4.15.1): P1-G — roll back the parent subdirectory link count
     * that was already written to disk (it is part of this same journal
     * transaction, so the corrected value is what gets committed).  Without
     * this a failed mkdir after the bump left the parent with a permanent
     * extra link.
     */
    if (parent_nlink_bumped) {
        if (dir_info->raw.i_links_count > 0) dir_info->raw.i_links_count--;
        (void)ext2_write_inode_raw(sbi, dir_info->inode_num, &dir_info->raw);
        parent_nlink_bumped = 0;
    }
    /* FIXED (v4.2.7): BUG-EXT2-CREATE-PUT — ensure the newly allocated
     * inode is properly freed on all error paths.  ext2_free_inode()
     * clears the inode bitmap and decrements the free inode count. */
    ext2_free_inode(sbi, new_ino);
    kfree(block_buf);
    /* FIXED (v4.6.0): RPT-§10.4 — commit the (now-rolled-forward) partial
     * state as one transaction; allocation and its cleanup stay atomic. */
    ext2_txn_end(sbi, txn);
    ext2_unlock();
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

/*
 * ext2_bmap: resolve a logical block number to its on-disk physical block
 * without reading the data.  Returns 0 for a hole (sparse block) or on any
 * malformed chain.
 *
 * FIXED (v4.9.3): C-DIR-12BLK — the directory-entry helpers used to index
 * raw.i_block[logical_block] directly, which is only valid for the first 12
 * (direct) blocks.  They therefore had to bail out at block 12, so every
 * directory larger than 12 KiB became unmanageable: unlink()/rmdir() reported
 * ENOENT and lookups silently missed entries even though ext2_create() was
 * free to grow the directory into the indirect blocks.  ext2_bmap() gives
 * those helpers a correct physical-block address for the whole address
 * range (direct / single / double / triple indirect), matching the
 * read-only chain walk in ext2_read_data_block().
 */
static uint32_t ext2_bmap(struct ext2_sb_info *sbi, const struct ext2_inode *raw,
                          uint32_t logical_block) {
    if (!sbi || !raw) return 0;
    uint32_t block_size = sbi->block_size;
    uint32_t ptrs = block_size / 4;
    uint32_t blk;

    if (logical_block < EXT2_NDIR_BLOCKS) {
        blk = raw->i_block[logical_block];
        return (blk != 0 && blk < sbi->sb_raw->s_blocks_count) ? blk : 0;
    }
    logical_block -= EXT2_NDIR_BLOCKS;

    /* Pick the indirect depth and the index vector for it. */
    int level;
    if (logical_block < ptrs) {
        level = 1;
    } else {
        logical_block -= ptrs;
        if ((uint64_t)logical_block < (uint64_t)ptrs * ptrs) {
            level = 2;
        } else {
            logical_block -= ptrs * ptrs;
            if ((uint64_t)logical_block >= (uint64_t)ptrs * ptrs * ptrs) return 0;
            level = 3;
        }
    }

    uint32_t idx[3] = {0, 0, 0};
    uint32_t rest = logical_block;
    for (int l = level; l > 0; l--) {
        uint64_t span = 1;
        for (int k = 1; k < l; k++) span *= ptrs;
        idx[level - l] = (uint32_t)(rest / span);
        rest = (uint32_t)(rest % span);
    }

    blk = raw->i_block[EXT2_NDIR_BLOCKS + (level - 1)];
    for (int i = 0; i < level; i++) {
        if (blk == 0 || blk >= sbi->sb_raw->s_blocks_count) return 0;
        uint32_t *ind = (uint32_t *)kmalloc(block_size);
        if (!ind) return 0;
        if (read_block(sbi->bdev, block_size, blk, ind) < 0) {
            kfree(ind);
            return 0;
        }
        uint32_t next = ind[idx[i]];
        kfree(ind);
        blk = next;
    }
    return (blk != 0 && blk < sbi->sb_raw->s_blocks_count) ? blk : 0;
}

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
        /* FIXED (v4.9.3): C-DIR-12BLK — scan the whole directory, not just
         * its 12 direct blocks.  The loop bound (dir_size) plus the -EFBIG
         * guard inside ext2_read_data_block() keep logical_block in range. */
        if (ext2_read_data_block(sbi, &dir_info->raw, logical_block, block_buf) < 0)
            break;

        while (block_offset < block_size) {
            /* FIXED (v4.6.0): RPT-§10.4 — same entry bounds validation as the
             * lookup/readdir paths (forged rec_len/name_len). */
            if (!ext2_dir_entry_valid(block_buf, block_size, block_offset))
                break;
            struct ext2_dir_entry *de =
                (struct ext2_dir_entry *)(block_buf + block_offset);
            if (de->inode != 0 && de->name_len == name_len &&
                name_len <= 255 &&
                strncmp(de->name, name, name_len) == 0) {
                result = de->inode;
                goto done;
            }
            block_offset += de->rec_len;
            off += de->rec_len;
        }
        /*
         * FIXED (v4.15.0): P0-2 — progress guarantee.  When the inner walk
         * stops early (invalid/forged directory entry at block_offset; the
         * entry is rejected but not clamped), @off was left inside this
         * block and the outer loop re-read and re-parsed the very same entry
         * forever.  Callers of these helpers (unlink/rmdir/mkdir) hold
         * ext2_lock, so the spin wedged the whole filesystem with disk I/O.
         * Skip the remainder of the corrupt block; dir_size still bounds the
         * total work.  (Same fix fsck.c got in v4.14.0 P2-8.)
         */
        if (block_offset < block_size) {
            uint64_t next = (uint64_t)(logical_block + 1) * block_size;
            if (next <= (uint64_t)off) next = (uint64_t)off + block_size;
            off = (next > UINT32_MAX) ? UINT32_MAX : (uint32_t)next;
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
        /* FIXED (v4.9.3): C-DIR-12BLK — a directory may grow past its direct
         * blocks; the physical block of the entry being edited has to be
         * resolved through the indirect chain (raw.i_block[logical_block] is
         * only valid for logical_block < 12 and would have written the edit
         * into an unrelated block for anything larger). */
        uint32_t phys = ext2_bmap(sbi, &dir_info->raw, logical_block);
        if (phys == 0) break;
        if (ext2_read_data_block(sbi, &dir_info->raw, logical_block, block_buf) < 0)
            break;

        while (block_offset < block_size) {
            /* FIXED (v4.6.0): RPT-§10.4 — validate before dereferencing; the
             * write-back of the modified entry must stay inside this block. */
            if (!ext2_dir_entry_valid(block_buf, block_size, block_offset))
                break;
            struct ext2_dir_entry *de =
                (struct ext2_dir_entry *)(block_buf + block_offset);
            if (de->inode != 0 && de->name_len == name_len &&
                name_len <= 255 &&
                strncmp(de->name, name, name_len) == 0) {
                result = de->inode;
                de->inode = 0;   /* deleted slot; lookup skips inode==0 */
                if (write_block(sbi->bdev, block_size, phys, block_buf) < 0) {
                    result = 0;
                }
                goto done;
            }
            block_offset += de->rec_len;
            off += de->rec_len;
        }
        /*
         * FIXED (v4.15.0): P0-2 — progress guarantee.  When the inner walk
         * stops early (invalid/forged directory entry at block_offset; the
         * entry is rejected but not clamped), @off was left inside this
         * block and the outer loop re-read and re-parsed the very same entry
         * forever.  Callers of these helpers (unlink/rmdir/mkdir) hold
         * ext2_lock, so the spin wedged the whole filesystem with disk I/O.
         * Skip the remainder of the corrupt block; dir_size still bounds the
         * total work.  (Same fix fsck.c got in v4.14.0 P2-8.)
         */
        if (block_offset < block_size) {
            uint64_t next = (uint64_t)(logical_block + 1) * block_size;
            if (next <= (uint64_t)off) next = (uint64_t)off + block_size;
            off = (next > UINT32_MAX) ? UINT32_MAX : (uint32_t)next;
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
        /* FIXED (v4.9.3): C-DIR-12BLK — the emptiness test must look at every
         * block: stopping at 12 let rmdir() delete a directory that still had
         * live entries in its indirect blocks (silent data loss). */
        if (ext2_read_data_block(sbi, &dir_info->raw, logical_block, block_buf) < 0)
            break;

        while (block_offset < block_size) {
            /* FIXED (v4.6.0): RPT-§10.4 — validate entries before reading
             * name bytes (forged name_len could read past the block). */
            if (!ext2_dir_entry_valid(block_buf, block_size, block_offset))
                break;
            struct ext2_dir_entry *de =
                (struct ext2_dir_entry *)(block_buf + block_offset);
            if (de->inode != 0 &&
                !(de->name_len == 1 && de->name[0] == '.') &&
                !(de->name_len == 2 && de->name[0] == '.' && de->name[1] == '.')) {
                empty = 0;
                goto done;
            }
            block_offset += de->rec_len;
            off += de->rec_len;
        }
        /*
         * FIXED (v4.15.0): P0-2 — progress guarantee.  When the inner walk
         * stops early (invalid/forged directory entry at block_offset; the
         * entry is rejected but not clamped), @off was left inside this
         * block and the outer loop re-read and re-parsed the very same entry
         * forever.  Callers of these helpers (unlink/rmdir/mkdir) hold
         * ext2_lock, so the spin wedged the whole filesystem with disk I/O.
         * Skip the remainder of the corrupt block; dir_size still bounds the
         * total work.  (Same fix fsck.c got in v4.14.0 P2-8.)
         */
        if (block_offset < block_size) {
            uint64_t next = (uint64_t)(logical_block + 1) * block_size;
            if (next <= (uint64_t)off) next = (uint64_t)off + block_size;
            off = (next > UINT32_MAX) ? UINT32_MAX : (uint32_t)next;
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
    if (!dir || !dir->priv || !name) return -EINVAL;
    struct ext2_inode_info *di = (struct ext2_inode_info *)dir->priv;
    struct ext2_sb_info *sbi = di->sbi;

    /* FIXED (v4.6.0): RPT-§10.4 — the whole find/remove/free sequence is
     * serialized against concurrent directory mutation. */
    ext2_lock();

    uint32_t ino = ext2_find_dir_entry(sbi, di, name);
    if (ino == 0) {
        ext2_unlock();
        return -ENOENT;
    }

    struct ext2_inode raw;
    if (ext2_read_inode_raw(sbi, ino, &raw) < 0) {
        ext2_unlock();
        return -EIO;
    }
    /* FIXED (v4.6.0): RPT-§10.4 — unlink must not remove a directory (that
     * is rmdir's job and would leave a dangling subdirectory tree). */
    if (raw.i_mode & EXT2_S_IFDIR) {
        ext2_unlock();
        return -EISDIR;
    }

    /* FIXED (v4.6.0): RPT-§10.4 — the entry removal and inode/link update
     * form one journal transaction.
     *
     * FIXED (1.0): JOURNAL-SILENT-BYPASS — the block and inode release used to
     * be inside that same transaction.  Freeing one block costs three
     * metadata writes, so a file larger than ~16 blocks overflowed the
     * compound transaction and the overflow silently fell through to direct
     * writes, which crash recovery could then overwrite with stale journaled
     * bitmap copies.  The frees now happen after the commit: a crash midway
     * leaks blocks (fsck reclaims) but never corrupts allocation metadata. */
    /* FIXED (v4.15.1): P0-B — POSIX unlink-while-open. */
    struct ext2_inode_info *live = ext2_live_find(sbi, ino);
    int defer = (live && live->open_refs > 0);

    int txn = ext2_txn_begin(sbi, 8);

    uint32_t removed = ext2_remove_dir_entry(sbi, di, name);
    if (removed == 0 || removed != ino) {
        ext2_txn_end(sbi, txn);
        ext2_unlock();
        return -EIO;
    }

    struct ext2_inode released = raw;   /* copy of the block map */
    int release = 0;

    if (raw.i_links_count > 1) {
        /* FIXED (v4.6.0): RPT-§10.4 — maintain the on-disk link count. */
        raw.i_links_count--;
        if (ext2_write_inode_raw(sbi, ino, &raw) < 0) {
            ext2_txn_end(sbi, txn);
            ext2_unlock();
            return -EIO;
        }
        if (live) live->raw.i_links_count = raw.i_links_count;
    } else if (defer) {
        /*
         * FIXED (v4.15.1): P0-B — the file is still open.  The old code
         * zeroed the inode and immediately returned its blocks and inode
         * number to the bitmaps.  The lingering descriptor then wrote into
         * whoever reused those blocks, and its write-back of the cached
         * inode overwrote the new file's on-disk inode — deterministic
         * corruption for the standard `open(); unlink();` temporary-file
         * idiom.  Now only i_links_count becomes 0; blocks and the inode
         * number stay allocated, the cached raw copy is updated so later
         * writes keep the link count at 0, and ext2_file_close() performs
         * the real release when the last open file goes away.
         */
        raw.i_links_count = 0;
        if (ext2_write_inode_raw(sbi, ino, &raw) < 0) {
            ext2_txn_end(sbi, txn);
            ext2_unlock();
            return -EIO;
        }
        live->unlinked = 1;
        live->raw.i_links_count = 0;
        if (live->owner) live->owner->nlink = 0;
        release = 0;
    } else {
        /* FIXED (v4.6.0): RPT-§10.4 — release the inode; the blocks follow
         * after the commit (see above). */
        memset(&raw, 0, sizeof(raw));
        raw.i_links_count = 0;
        if (ext2_write_inode_raw(sbi, ino, &raw) < 0) {
            ext2_txn_end(sbi, txn);
            ext2_unlock();
            return -EIO;
        }
        release = 1;
    }

    ext2_txn_end(sbi, txn);

    if (release) {
        /* FIXED (v4.14.0): P2-9 — the number is reusable now; an open file
         * may still keep the old inode object alive, so drop its registry
         * entry or the next allocation of this number would be refused. */
        ext2_live_unregister_ino(sbi, ino);
        ext2_free_inode_blocks(sbi, &released);
        ext2_free_inode(sbi, ino);
    }
    ext2_unlock();
    return 0;
}

static int ext2_ops_rmdir(struct inode *dir, const char *name) {
    if (!dir || !dir->priv || !name) return -EINVAL;
    /* FIXED (1.0): RMDIR-DOTDOT — defence in depth behind vfs_rmdir(): the
     * backend must never hand "." or ".." to the free path, which would
     * release the parent directory's blocks and inode. */
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return -EINVAL;
    struct ext2_inode_info *di = (struct ext2_inode_info *)dir->priv;
    struct ext2_sb_info *sbi = di->sbi;

    /* FIXED (v4.6.0): RPT-§10.4 — serialize the emptiness check + removal. */
    ext2_lock();

    uint32_t ino = ext2_find_dir_entry(sbi, di, name);
    if (ino == 0) {
        ext2_unlock();
        return -ENOENT;
    }

    struct ext2_inode raw;
    if (ext2_read_inode_raw(sbi, ino, &raw) < 0) {
        ext2_unlock();
        return -EIO;
    }
    if (!(raw.i_mode & EXT2_S_IFDIR)) {
        ext2_unlock();
        return -ENOTDIR;
    }

    struct ext2_inode_info child_info;
    memset(&child_info, 0, sizeof(child_info));
    child_info.raw = raw;
    child_info.inode_num = ino;
    child_info.sbi = sbi;
    if (!ext2_dir_is_empty(sbi, &child_info)) {
        ext2_unlock();
        return -ENOTEMPTY;
    }

    /* FIXED (v4.15.1): P0-B — a directory kept open (dirfd) is released on
     * its last close, exactly like an unlinked regular file. */
    struct ext2_inode_info *live = ext2_live_find(sbi, ino);
    int defer = (live && live->open_refs > 0);

    /* FIXED (v4.6.0): RPT-§10.4 — transaction: entry removal + inode/block
     * freeing + parent link update.
     * FIXED (1.0): JOURNAL-SILENT-BYPASS — block release moved after the
     * commit; freeing a large directory's blocks inside the compound
     * transaction overran its capacity and the overflow bypassed the
     * journal (see ext2_ops_unlink). */
    int txn = ext2_txn_begin(sbi, 8);

    uint32_t removed = ext2_remove_dir_entry(sbi, di, name);
    if (removed == 0 || removed != ino) {
        ext2_txn_end(sbi, txn);
        ext2_unlock();
        return -EIO;
    }

    struct ext2_inode released = raw;   /* block map, before clearing */

    /* FIXED (v4.6.0): RPT-§10.4 — clear the on-disk inode (the "."/".."
     * block and any other block it owns are released after the commit). */
    if (defer) {
        /* FIXED (v4.15.1): P0-B — keep the directory's blocks/inode number
         * allocated until the last open dirfd is closed. */
        raw.i_links_count = 0;
    } else {
        memset(&raw, 0, sizeof(raw));
        raw.i_links_count = 0;
    }
    /*
     * FIXED (v4.14.0): P2-13 — the clear write used to be ignored.  If it
     * failed, the code went on to free the inode bitmap and the block tree:
     * the disk then had a FREE inode that still pointed at its blocks, and
     * the next allocation inherited those stale pointers.  Abort the whole
     * operation (rollback the transaction, release nothing) and report EIO.
     */
    if (ext2_write_inode_raw(sbi, ino, &raw) < 0) {
        log_printf(LOG_LEVEL_ERR,
                   "ext2: rmdir: clearing inode %u failed — nothing released\n",
                   ino);
        ext2_txn_abort(sbi, txn);
        ext2_unlock();
        return -EIO;
    }
    if (defer && live) {
        live->unlinked = 1;
        live->raw.i_links_count = 0;
        if (live->owner) live->owner->nlink = 0;
    }

    /* Decrement the parent's subdirectory link count (the ".." backref).
     * FIXED (v4.14.0): P2-13 — a failed parent-inode write must also abort
     * before any bitmap/block release; restore the in-memory count so the
     * cached inode still matches what is on disk. */
    uint16_t parent_nlink = di->raw.i_links_count;
    if (parent_nlink > 1) di->raw.i_links_count--;
    if (ext2_write_inode_raw(sbi, di->inode_num, &di->raw) < 0) {
        di->raw.i_links_count = parent_nlink;
        log_printf(LOG_LEVEL_ERR,
                   "ext2: rmdir: parent inode %u link-count update failed — nothing released\n",
                   di->inode_num);
        ext2_txn_abort(sbi, txn);
        ext2_unlock();
        return -EIO;
    }

    ext2_txn_end(sbi, txn);

    /* FIXED (v4.14.0): P2-9 — see ext2_live_unregister_ino(). */
    if (!defer) {
        ext2_live_unregister_ino(sbi, ino);
        ext2_free_inode_blocks(sbi, &released);
        ext2_free_inode(sbi, ino);
    }

    ext2_unlock();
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
 * FIXED (v4.15.1): P2-1 — offline maintenance window for a mounted volume.
 *
 * `fsck <dev>` in the shell used to run FSCK_FLAG_FIX directly on the
 * mounted ext2 root: it bypassed ext2_lock, the cached superblock/group
 * descriptors and the journal, so the driver's stale cache could overwrite
 * what fsck had just repaired on disk.  The shell now brackets a fix-mode
 * run with these helpers: ext2_maintenance_begin() finds the mounted ext2
 * volume for @bdev, flushes the cached superblock and GD table, and takes
 * ext2_lock for the duration (all ext2 file operations block until the run
 * is over); ext2_maintenance_end() re-reads the superblock and GD table
 * from disk and releases the lock.
 * ================================================================ */
#define EXT2_MAX_MOUNTS 8
static struct ext2_sb_info *g_ext2_mounts[EXT2_MAX_MOUNTS];
static struct ext2_sb_info *g_ext2_maint_sbi = NULL;

/* Re-read the raw superblock and group descriptor table from @sbi->bdev. */
static int ext2_reload_metadata(struct ext2_sb_info *sbi) {
    if (!sbi || !sbi->bdev || !sbi->sb_raw || !sbi->gd) return -1;
    struct block_device *bdev = sbi->bdev;
    uint8_t *sb_buf = (uint8_t *)kmalloc(1024);
    if (!sb_buf) return -1;
    int rc = -1;
    if (bdev->block_size <= 1024) {
        uint64_t sec = 1024u / bdev->block_size;
        int cnt = (int)(1024u / bdev->block_size);
        rc = block_dev_read(bdev, sb_buf, sec, cnt, 1024);
    } else {
        uint8_t *s0 = (uint8_t *)kmalloc(bdev->block_size);
        if (s0) {
            rc = block_dev_read(bdev, s0, 0, 1, bdev->block_size);
            if (rc == 0) memcpy(sb_buf, s0 + 1024, 1024);
            kfree(s0);
        }
    }
    if (rc == 0) memcpy(sbi->sb_raw, sb_buf, sizeof(*sbi->sb_raw));
    kfree(sb_buf);
    if (rc != 0) return -1;
    for (uint32_t i = 0; i < sbi->gd_blocks; i++) {
        if (read_block(bdev, sbi->block_size, sbi->gd_start + i,
                       (uint8_t *)sbi->gd + (size_t)i * sbi->block_size) < 0) {
            return -1;
        }
    }
    return 0;
}

int ext2_maintenance_begin(struct block_device *bdev) {
    if (!bdev) return 0;
    struct ext2_sb_info *found = NULL;
    for (int i = 0; i < EXT2_MAX_MOUNTS; i++) {
        if (g_ext2_mounts[i] && g_ext2_mounts[i]->bdev == bdev) {
            found = g_ext2_mounts[i];
            break;
        }
    }
    if (!found) return 0;

    ext2_lock();
    /* Push everything the driver caches back to disk so fsck sees it. */
    for (uint32_t g = 0; g < found->num_groups; g++) {
        (void)ext2_write_gd(found, g);
    }
    (void)ext2_write_sb(found);
    g_ext2_maint_sbi = found;
    return 1;
}

void ext2_maintenance_end(struct block_device *bdev) {
    (void)bdev;
    struct ext2_sb_info *sbi = g_ext2_maint_sbi;
    if (!sbi) return;
    g_ext2_maint_sbi = NULL;
    /* fsck may have changed free counts / bitmaps: reload the metadata
     * caches before the filesystem is used again. */
    (void)ext2_reload_metadata(sbi);
    ext2_unlock();
}

/*
 * FIXED (v4.15.1): P3-15 — release a mounted ext2 instance.  The ext2
 * self-test mounted a private image on every boot and then only freed its
 * raw buffer, leaking the super_block, sbi, superblock copy, group
 * descriptor table and root inode (plus its registry entry) each time.
 * vfs_iput(root) runs the normal release path for the root inode.
 */
void ext2_unmount(struct super_block *sb) {
    if (!sb || !sb->sb_data) return;
    struct ext2_sb_info *sbi = (struct ext2_sb_info *)sb->sb_data;
    for (int i = 0; i < EXT2_MAX_MOUNTS; i++) {
        if (g_ext2_mounts[i] == sbi) g_ext2_mounts[i] = NULL;
    }
    if (sb->root) {
        struct inode *root = sb->root;
        sb->root = NULL;
        vfs_iput(root);
    }
    /* Any remaining registry entries (should be none): free defensively. */
    spin_lock(&sbi->live_lock);
    struct ext2_inode_info *p = sbi->live_inodes;
    sbi->live_inodes = NULL;
    spin_unlock(&sbi->live_lock);
    while (p) {
        struct ext2_inode_info *nx = p->live_next;
        kfree(p);
        p = nx;
    }
    if (sbi->gd) kfree(sbi->gd);
    if (sbi->sb_raw) kfree(sbi->sb_raw);
    kfree(sbi);
    sb->sb_data = NULL;
    kfree(sb);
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
    /* FIXED (v4.14.0): P2-9 — per-mount identity + live-inode registry. */
    sbi->dev_id = __sync_fetch_and_add(&ext2_next_dev_id, 1u);
    spin_init(&sbi->live_lock);
    sbi->live_inodes = NULL;

    /* Read the superblock (offset 1024 bytes from start of filesystem).
     * FIXED (v4.6.0): RPT-§10.7 — do not guess sector numbers: derive them
     * from the device's real block size, and pass the exact buffer length.
     * The old probe read 2 sectors at sector 2 and fell back to bogus reads
     * on any device whose logical sector is not 512 bytes. */
    uint8_t *sb_buf = (uint8_t *)kmalloc(1024);
    if (!sb_buf) {
        kfree(sbi);
        return NULL;
    }
    int sb_read_rc = -1;
    if (bdev->block_size <= 1024) {
        uint64_t sb_sector = 1024u / bdev->block_size;   /* 2 for 512B, 1 for 1K */
        int sb_count = (int)(1024u / bdev->block_size);
        sb_read_rc = block_dev_read(bdev, sb_buf, sb_sector, sb_count, 1024);
    } else {
        /* Logical sector larger than the 1 KiB superblock (e.g. 4K) —
         * load the first sector and extract the superblock at offset 1024. */
        uint8_t *sector0 = (uint8_t *)kmalloc(bdev->block_size);
        if (!sector0) {
            kfree(sb_buf);
            kfree(sbi);
            return NULL;
        }
        sb_read_rc = block_dev_read(bdev, sector0, 0, 1, bdev->block_size);
        if (sb_read_rc == 0)
            memcpy(sb_buf, sector0 + 1024, 1024);
        kfree(sector0);
    }
    if (sb_read_rc < 0) {
        log_printf(LOG_LEVEL_DEBUG, "ext2: cannot read superblock from '%s'\n",
                   bdev->name);
        kfree(sb_buf);
        kfree(sbi);
        return NULL;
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

    /*
     * FIXED (v4.7.2): refuse filesystems with incompatible features we do
     * not implement.  A mkfs.ext4 image (extents, 64bit, flex_bg) passes
     * every geometry check and is then mis-parsed: the block maps are read
     * with the ext2 scheme while the data is extent-based, so files come
     * back as garbage instead of the mount failing (audit S-B9).  Known-OK
     * bits: FILETYPE (2) is tolerated (ext2/3 both use it); everything else
     * in s_feature_incompat is refused.
     */
    {
        uint32_t incompat = sbi->sb_raw->s_feature_incompat;
        const uint32_t known_ok = 0x2u;   /* EXT2_FEATURE_INCOMPAT_FILETYPE */
        if (incompat & ~known_ok) {
            log_printf(LOG_LEVEL_WARN,
                       "ext2: unsupported incompatible features 0x%x "
                       "(extents/64bit/etc.); refusing to mount\n",
                       (unsigned)incompat);
            kfree(sbi->sb_raw);
            kfree(sbi);
            return NULL;
        }
    }

    /* ================================================================
     * FIXED (v4.6.0): RPT-§4.11 — full mount-time geometry validation.
     *
     * Every value below comes from the on-disk superblock or from block
     * group descriptors; all are checked in 64-bit arithmetic against the
     * format limits AND the real device capacity before we allocate or
     * write anything.  This closes the 32-bit overflow that let
     * s_blocks_count=0x800007F1 / s_blocks_per_group=16 wrap the GD-table
     * allocation down to 4 KB and then overflow it 4 KB per iteration.
     * ================================================================ */

    /* Block size: 1024 << s_log_block_size; bound the shift before using it. */
    if (sbi->sb_raw->s_log_block_size > 2) {
        log_printf(LOG_LEVEL_ERR, "ext2: unsupported s_log_block_size %u\n",
                   sbi->sb_raw->s_log_block_size);
        goto fail;
    }
    sbi->block_size = 1024u << sbi->sb_raw->s_log_block_size;
    if (sbi->block_size < EXT2_MIN_BLOCK_SIZE ||
        sbi->block_size > EXT2_MAX_BLOCK_SIZE) {
        log_printf(LOG_LEVEL_ERR, "ext2: unsupported block size %u\n",
                   sbi->block_size);
        goto fail;
    }

    /* The device must be able to address one fs block as whole sectors.
     * A 4K-logical-sector device cannot represent a 1K/2K ext2 block; we
     * reject it explicitly instead of truncating sector math to zero. */
    if (sbi->block_size < bdev->block_size ||
        (sbi->block_size % bdev->block_size) != 0) {
        log_printf(LOG_LEVEL_ERR,
                   "ext2: block size %u incompatible with device sector %u\n",
                   sbi->block_size, bdev->block_size);
        goto fail;
    }

    uint64_t dev_bytes = bdev->total_sectors * (uint64_t)bdev->block_size;
    uint64_t dev_blocks = dev_bytes / sbi->block_size;

    uint64_t blocks_count = sbi->sb_raw->s_blocks_count;
    uint32_t bpg = sbi->sb_raw->s_blocks_per_group;
    uint32_t ipg = sbi->sb_raw->s_inodes_per_group;
    uint32_t inodes_count = sbi->sb_raw->s_inodes_count;
    uint32_t first_data_block = sbi->sb_raw->s_first_data_block;
    uint32_t inode_size = 128;

    if (blocks_count == 0 || blocks_count > dev_blocks) {
        log_printf(LOG_LEVEL_ERR,
                   "ext2: s_blocks_count=%llu beyond device capacity %llu blocks\n",
                   (unsigned long long)blocks_count,
                   (unsigned long long)dev_blocks);
        goto fail;
    }
    if (inodes_count < 2) {
        log_printf(LOG_LEVEL_ERR, "ext2: implausible s_inodes_count=%u\n",
                   inodes_count);
        goto fail;
    }
    /* One bitmap block caps a group at 8*block_size blocks and inodes;
     * ext2 also requires s_blocks_per_group to be a multiple of 8. */
    if (bpg == 0 || (bpg & 7u) != 0 ||
        (uint64_t)bpg > (uint64_t)sbi->block_size * 8) {
        log_printf(LOG_LEVEL_ERR, "ext2: bad s_blocks_per_group=%u\n", bpg);
        goto fail;
    }
    if (ipg == 0 || (uint64_t)ipg > (uint64_t)sbi->block_size * 8) {
        log_printf(LOG_LEVEL_ERR, "ext2: bad s_inodes_per_group=%u\n", ipg);
        goto fail;
    }
    /* The superblock block number is fixed by the format. */
    uint32_t expected_fdb = (sbi->block_size == 1024) ? 1 : 0;
    if (first_data_block != expected_fdb) {
        log_printf(LOG_LEVEL_ERR,
                   "ext2: s_first_data_block=%u (expected %u)\n",
                   first_data_block, expected_fdb);
        goto fail;
    }
    if (blocks_count <= first_data_block) goto fail;

    /* Inode size: 128 for revision 0, otherwise a power of two in
     * [128, block_size]. */
    if (sbi->sb_raw->s_rev_level != 0) {
        inode_size = sbi->sb_raw->s_inode_size;
        if (inode_size < 128 || inode_size > sbi->block_size ||
            (inode_size & (inode_size - 1)) != 0) {
            log_printf(LOG_LEVEL_ERR, "ext2: bad s_inode_size=%u\n", inode_size);
            goto fail;
        }
    }

    /* Number of block groups, then everything derived from it. */
    uint64_t num_groups64 = (blocks_count + bpg - 1) / bpg;
    if (num_groups64 == 0 || num_groups64 > UINT32_MAX) goto fail;
    /* No inode number may exceed the per-group capacity. */
    if ((uint64_t)inodes_count > num_groups64 * (uint64_t)ipg) {
        log_printf(LOG_LEVEL_ERR,
                   "ext2: s_inodes_count=%u exceeds groups*inodes_per_group=%llu\n",
                   inodes_count,
                   (unsigned long long)(num_groups64 * (uint64_t)ipg));
        goto fail;
    }

    uint64_t gd_bytes = num_groups64 * (uint64_t)sizeof(struct ext2_group_desc);
    uint64_t gd_blocks64 = (gd_bytes + sbi->block_size - 1) / sbi->block_size;
    uint64_t gd_start64 = (uint64_t)first_data_block + 1;
    if (gd_blocks64 == 0 || gd_blocks64 > UINT32_MAX) goto fail;
    /* Double check against the filesystem *and* the device: both must be
     * able to hold the whole GD table before we allocate it. */
    if (gd_start64 + gd_blocks64 > blocks_count ||
        gd_start64 + gd_blocks64 > dev_blocks) {
        log_printf(LOG_LEVEL_ERR,
                   "ext2: GD table (%llu blocks at %llu) does not fit in %llu blocks\n",
                   (unsigned long long)gd_blocks64,
                   (unsigned long long)gd_start64,
                   (unsigned long long)blocks_count);
        goto fail;
    }
    /* The byte size used for the kmalloc must be representable in size_t. */
    if (gd_blocks64 > (uint64_t)SIZE_MAX / (uint64_t)sbi->block_size) goto fail;

    sbi->blocks_per_group = bpg;
    sbi->inodes_per_group = ipg;
    sbi->inode_size       = inode_size;
    sbi->first_data_block = first_data_block;
    sbi->num_groups       = (uint32_t)num_groups64;
    sbi->gd_blocks        = (uint32_t)gd_blocks64;
    sbi->gd_start         = (uint32_t)gd_start64;

    /* Load the group descriptor table. */
    sbi->gd = (struct ext2_group_desc *)
        kmalloc((size_t)gd_blocks64 * sbi->block_size);
    if (!sbi->gd) goto fail;
    for (uint32_t i = 0; i < sbi->gd_blocks; i++) {
        if (read_block(bdev, sbi->block_size, sbi->gd_start + i,
                       (uint8_t *)sbi->gd + (size_t)i * sbi->block_size) < 0) {
            log_printf(LOG_LEVEL_ERR, "ext2: failed to read GD table\n");
            goto fail;
        }
    }

    /* Validate every group descriptor before it can drive any I/O. */
    for (uint32_t g = 0; g < sbi->num_groups; g++) {
        const struct ext2_group_desc *gd = &sbi->gd[g];
        if (!ext2_block_in_fs(sbi, gd->bg_block_bitmap) ||
            !ext2_block_in_fs(sbi, gd->bg_inode_bitmap) ||
            !ext2_block_in_fs(sbi, gd->bg_inode_table)) {
            log_printf(LOG_LEVEL_ERR,
                       "ext2: group %u out-of-range descriptors (bitmap %u/%u table %u)\n",
                       g, gd->bg_block_bitmap, gd->bg_inode_bitmap,
                       gd->bg_inode_table);
            goto fail;
        }
        if (gd->bg_block_bitmap == gd->bg_inode_bitmap) {
            log_printf(LOG_LEVEL_ERR, "ext2: group %u block/inode bitmap alias\n", g);
            goto fail;
        }
        uint64_t group_ino_start = (uint64_t)g * ipg;
        uint64_t inodes_in_group = ipg;
        if (group_ino_start + inodes_in_group > inodes_count)
            inodes_in_group = (uint64_t)inodes_count - group_ino_start;
        if (inodes_in_group == 0) goto fail;
        uint64_t itable_blocks =
            (inodes_in_group * inode_size + sbi->block_size - 1) / sbi->block_size;
        if ((uint64_t)gd->bg_inode_table + itable_blocks > blocks_count ||
            (uint64_t)gd->bg_inode_table + itable_blocks > dev_blocks) {
            log_printf(LOG_LEVEL_ERR,
                       "ext2: group %u inode table (%u + %llu) outside fs/%llu blocks\n",
                       g, gd->bg_inode_table,
                       (unsigned long long)itable_blocks,
                       (unsigned long long)blocks_count);
            goto fail;
        }
    }

    /* Create the root inode (inode 2). */
    struct inode *root_inode = ext2_read_inode_sbi(sbi, 2);
    if (!root_inode) {
        log_printf(LOG_LEVEL_ERR, "ext2: failed to read root inode\n");
        goto fail;
    }

    /* Create the super_block. */
    struct super_block *sb = (struct super_block *)kmalloc(sizeof(*sb));
    if (!sb) {
        kfree(root_inode->priv);
        kfree(root_inode);
        goto fail;
    }
    memset(sb, 0, sizeof(*sb));
    sb->fs_name = "ext2";
    sb->root    = root_inode;
    sb->sb_data = sbi;

    log_printf(LOG_LEVEL_INFO,
               "ext2: mounted (block_size=%u, inodes=%u, blocks=%u)\n",
               sbi->block_size, sbi->sb_raw->s_inodes_count,
               sbi->sb_raw->s_blocks_count);

    for (int i = 0; i < EXT2_MAX_MOUNTS; i++) {
        if (!g_ext2_mounts[i]) { g_ext2_mounts[i] = sbi; break; }
    }

    return sb;

fail:
    kfree(sbi->gd);
    kfree(sbi->sb_raw);
    kfree(sbi);
    return NULL;
}
