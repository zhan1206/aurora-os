/*
 * fat32.c - FAT32 filesystem driver for AuroraOS
 *
 * Implements a read/write FAT32 driver that integrates with the VFS.
 * Supports:
 *   - BPB/EBR reading and verification
 *   - FAT table cluster chain traversal
 *   - Cluster allocation and deallocation
 *   - Directory lookup with 8.3 + LFN support
 *   - File creation in directories
 *   - File read/write operations
 *
 * Block device I/O is abstracted through struct block_device.
 */
#include "include/fat32.h"
#include "fs.h"
#include "vfs.h"             /* FIXED (v4.11.0): P1-17 — vfs_iput() release path */
#include "block_dev.h"
#include "include/log.h"
#include "include/errno.h"
#include "include/string.h"
#include "mem.h"
#include "smp.h"
#include "sched.h"           /* FIXED (v4.11.0): P1-20 — current/yield for the I/O lock */
#include "sleep_mutex.h"     /* FIXED (v4.12.0): P1-20 — blocking mutex over disk I/O */

/* FIXED (v4.6.0): RPT-§10.5 — the old hard cap of 4096 chain clusters made
 * every file larger than 2 MiB (512-byte clusters) unreadable/unwritable and
 * made free_chain abandon a chain half way after clearing 4096 FAT entries
 * while the directory entry still pointed at the head.  The only truthful
 * limit is the number of clusters the volume actually has; the loop guards
 * below use total_clusters+2, which is bounded by the real device size.
 * No arbitrary cap is applied any more. */

static int fat32_valid_cluster(uint32_t cluster) {
    if (cluster == 0) return 0;           /* free cluster */
    if (cluster == 1) return 0;           /* reserved */
    if (cluster >= 0x0FFFFFF8) return 0;  /* EOC */
    if (cluster >= 0x0FFFFFF0) return 0;  /* reserved range */
    return 1;
}

/*
 * FIXED (v4.6.0): RPT-§4.12 — a cluster is only addressable if it is inside
 * both the filesystem's own cluster count and the FAT table we actually
 * hold in memory (fat_entries).  Every FAT cache index and every
 * cluster->sector translation goes through this check.
 */
static int fat32_cluster_ok(struct fat32_sb_info *sbi, uint32_t cluster) {
    if (!sbi || !fat32_valid_cluster(cluster)) return 0;
    if (cluster >= sbi->total_clusters + 2) return 0;
    if (cluster >= sbi->fat_entries) return 0;
    return 1;
}

/* Forward declarations for file_ops tables (referenced before definition) */
static struct file_ops fat32_file_ops;
static struct file_ops fat32_dir_ops;

/* Forward declaration needed by fat32_next_cluster_safe (defined below) */
static uint32_t fat32_get_cluster(struct fat32_sb_info *sbi, uint32_t cluster);

/* FIXED (v4.15.1): P1-B — live-inode registry helpers (defined below). */
static void fat32_live_add(struct fat32_inode_info *info);
static void fat32_live_remove(struct fat32_inode_info *info);
static struct fat32_inode_info *fat32_live_find_slot(uint32_t entry_cluster,
                                                     uint32_t entry_offset);
static void fat32_unlinked_release_locked(struct fat32_inode_info *info);

/*
 * FIXED (v4.1.8): Safe FAT chain traversal with loop counter.
 * Returns the next cluster, or FAT32_CLUSTER_EOC_MAX on error/end.
 * Prevents infinite loops on corrupted FAT tables. (M-12)
 */
static uint32_t fat32_next_cluster_safe(struct fat32_sb_info *sbi,
                                         uint32_t cluster, int *steps_left)
    __attribute__((unused)); /* read-only driver: chain-walk helper kept for write paths */
static uint32_t fat32_next_cluster_safe(struct fat32_sb_info *sbi,
                                         uint32_t cluster, int *steps_left) {
    if (!steps_left || *steps_left <= 0) return FAT32_CLUSTER_EOC_MAX;
    (*steps_left)--;
    return fat32_get_cluster(sbi, cluster);
}

/* ================================================================
 * Block device helpers
 * ================================================================ */

/*
 * Read one or more sectors from the block device.
 * FIXED (v4.6.0): RPT-§10.7 — pass the caller buffer length explicitly; the
 * block layer rejects a request whose buffer is smaller than count*sector.
 */
static int read_sectors(struct block_device *bdev, uint64_t sector,
                        uint32_t count, void *buf, size_t len) {
    return block_dev_read(bdev, buf, sector, (int)count, len);
}

/*
 * Write one or more sectors to the block device.
 */
static int write_sectors(struct block_device *bdev, uint64_t sector,
                         uint32_t count, const void *buf, size_t len) {
    return block_dev_write(bdev, buf, sector, (int)count, len);
}

/*
 * Read a full cluster from the data area.
 */
static int read_cluster(struct fat32_sb_info *sbi, uint32_t cluster, void *buf) {
    /* FIXED (v4.6.0): RPT-§4.12 — reject clusters outside the volume and
     * FAT cache before converting to a sector number. */
    if (!fat32_cluster_ok(sbi, cluster)) return -EINVAL;
    uint64_t sector = (uint64_t)(cluster - 2) * sbi->sectors_per_cluster +
                      sbi->data_start;
    return read_sectors(sbi->bdev, sector, sbi->sectors_per_cluster, buf,
                        (size_t)sbi->cluster_size);
}

/*
 * Write a full cluster to the data area.
 */
static int write_cluster(struct fat32_sb_info *sbi, uint32_t cluster,
                         const void *buf) {
    if (!fat32_cluster_ok(sbi, cluster)) return -EINVAL;
    uint64_t sector = (uint64_t)(cluster - 2) * sbi->sectors_per_cluster +
                      sbi->data_start;
    return write_sectors(sbi->bdev, sector, sbi->sectors_per_cluster, buf,
                         (size_t)sbi->cluster_size);
}

/* ================================================================
 * FAT table operations
 * ================================================================ */

/*
 * Read a FAT32 entry from the FAT table.
 * @sbi: filesystem private data
 * @cluster: cluster number whose FAT entry to read
 * Returns the next cluster number, or 0x0FFFFFFF on error.
 */
static uint32_t fat32_get_cluster(struct fat32_sb_info *sbi, uint32_t cluster) {
    /* FIXED (v4.6.0): RPT-§4.12 — bound the index by the FAT cache capacity
     * (fat_entries), which mount proved equals sectors_per_fat*bps/4, so
     * fat_cache[cluster] can never walk past the allocation. */
    if (!sbi || !fat32_cluster_ok(sbi, cluster))
        return FAT32_CLUSTER_EOC_MAX;

    /* Check cache first */
    if (sbi->fat_cache) {
        return sbi->fat_cache[cluster] & FAT32_CLUSTER_MASK;
    }

    /* Read from disk */
    uint64_t fat_offset = (uint64_t)cluster * 4;
    uint64_t fat_sector = (uint64_t)sbi->fat_start +
                          (fat_offset / sbi->bytes_per_sector);
    uint32_t offset_in_sector = (uint32_t)(fat_offset % sbi->bytes_per_sector);

    uint8_t *buf = (uint8_t *)kmalloc(sbi->bytes_per_sector);
    if (!buf) return FAT32_CLUSTER_EOC_MAX;

    if (read_sectors(sbi->bdev, fat_sector, 1, buf,
                     sbi->bytes_per_sector) < 0) {
        kfree(buf);
        return FAT32_CLUSTER_EOC_MAX;
    }

    uint32_t value = *(uint32_t *)(buf + offset_in_sector);
    kfree(buf);
    return value & FAT32_CLUSTER_MASK;
}

/*
 * FIXED (v4.4.1): FAT32-001 — Cluster chain bounds checking
 * fat32_next_cluster: Returns the next cluster in the chain.
 * Validates cluster against FAT32 range (2 to 0x0FFFFFF7) and
 * against the FAT table size to prevent out-of-bounds reads.
 * Returns the next cluster number, or 0x0FFFFFFF (EOC) on error/end.
 */
static uint32_t fat32_next_cluster(struct fat32_sb_info *sbi, uint32_t cluster) {
    /* FIXED (v4.6.0): RPT-§4.12 — one shared capacity check for every FAT
     * index/translation path (covers total_clusters and the real FAT size). */
    if (!fat32_cluster_ok(sbi, cluster)) {
        log_printf(LOG_LEVEL_ERR, "FAT32: cluster %u out of bounds\n", cluster);
        return 0x0FFFFFFF; /* EOC */
    }

    /* FIXED (v4.13.0): AUDIT-P2-25 — a volume whose FAT is too large to
     * cache (fat_cache == NULL, FAT > 16 MiB) dereferenced NULL here.  Read
     * the single FAT entry from the device instead. */
    if (!sbi->fat_cache) {
        uint32_t bps = sbi->bytes_per_sector;
        if (!bps || bps > 4096) return 0x0FFFFFFF;
        uint8_t *sec = (uint8_t *)kmalloc(bps);
        if (!sec) return 0x0FFFFFFF;
        uint64_t off = (uint64_t)cluster * 4;
        uint64_t sec_no = (uint64_t)sbi->fat_start + off / bps;
        uint32_t in_sec = (uint32_t)(off % bps);
        if (read_sectors(sbi->bdev, sec_no, 1, sec, bps) < 0) {
            kfree(sec);
            return 0x0FFFFFFF;
        }
        uint32_t val = *(uint32_t *)(sec + in_sec);
        kfree(sec);
        return val & FAT32_CLUSTER_MASK;
    }
    return sbi->fat_cache[cluster] & FAT32_CLUSTER_MASK;
}

/*
 * FIXED (v4.4.1): FAT32-001 — Cluster chain traversal with loop detection.
 * Reads data from a cluster chain into buf, with a safety limit on
 * the number of iterations to prevent infinite loops on corrupted
 * FAT tables.
 * Returns 0 on success, -EIO on error.
 */
static int fat32_read_cluster_chain(struct fat32_sb_info *sbi,
                                     uint32_t start_cluster,
                                     void *buf, size_t size)
    __attribute__((unused)); /* read-only driver: kept for write paths */
static int fat32_read_cluster_chain(struct fat32_sb_info *sbi,
                                     uint32_t start_cluster,
                                     void *buf, size_t size) {
    uint32_t cluster = start_cluster;
    int max_iterations = 1000000; /* Safety limit */
    int iterations = 0;
    size_t bytes_read = 0;
    uint32_t cluster_size = sbi->cluster_size;

    while (cluster >= 2 && cluster < 0x0FFFFFF7) {
        if (++iterations > max_iterations) {
            log_printf(LOG_LEVEL_ERR, "FAT32: cluster chain too long\n");
            return -EIO;
        }

        size_t to_copy = (size - bytes_read < cluster_size) ?
                         (size - bytes_read) : cluster_size;
        /* FIXED (v4.6.0): RPT-§10.5 — never read a full cluster into a
         * partial tail: that used to overflow the caller's buffer by up to
         * cluster_size - to_copy bytes.  A short tail goes through a
         * temporary cluster-sized bounce buffer. */
        if (to_copy < cluster_size) {
            uint8_t *tmp = (uint8_t *)kmalloc(cluster_size);
            if (!tmp) return -ENOMEM;
            if (read_cluster(sbi, cluster, tmp) < 0) {
                kfree(tmp);
                return -EIO;
            }
            memcpy((uint8_t *)buf + bytes_read, tmp, to_copy);
            kfree(tmp);
        } else {
            if (read_cluster(sbi, cluster, (uint8_t *)buf + bytes_read) < 0)
                return -EIO;
        }
        bytes_read += to_copy;
        if (bytes_read >= size) break;

        cluster = fat32_next_cluster(sbi, cluster);
    }

    return 0;
}

/*
 * Write a FAT32 entry to the FAT table.
 * Updates all FAT copies if multiple FATs are present.
 * @sbi: filesystem private data
 * @cluster: cluster number to write
 * @value: new FAT entry value
 * Returns 0 on success, negative on error.
 */
/*
 * FIXED (v4.13.0): AUDIT-P1-12 — a single lock for FAT-sector
 * read-modify-write.  fat32_set_cluster() is reached under four unrelated
 * locks (alloc, chain, per-inode io) and from several unlocked paths, so
 * two writers touching the same 512-byte FAT sector (128 entries) could
 * interleave read-read-write-write and lose one entry update (cross-linked
 * or double-allocated clusters).  Order: alloc/chain/inode_io -> fat ->
 * block device; no path takes one of the outer locks from inside.
 */
static sleep_mutex_t fat32_fat_lock = SLEEP_MUTEX_INIT("fat32_fat");

static int fat32_set_cluster(struct fat32_sb_info *sbi, uint32_t cluster,
                             uint32_t value) {
    /* FIXED (v4.6.0): RPT-§4.12 — same capacity bound as the read path. */
    if (!sbi || !fat32_cluster_ok(sbi, cluster))
        return -EINVAL;

    value &= FAT32_CLUSTER_MASK;

    uint8_t *buf = (uint8_t *)kmalloc(sbi->bytes_per_sector);
    if (!buf) return -ENOMEM;

    sleep_mutex_lock(&fat32_fat_lock);

    /* Update cache if present */
    if (sbi->fat_cache) {
        sbi->fat_cache[cluster] = value;
    }

    /* Write to all FAT copies */
    uint64_t fat_offset = (uint64_t)cluster * 4;
    uint64_t fat_sector = (uint64_t)sbi->fat_start +
                          (fat_offset / sbi->bytes_per_sector);
    uint32_t offset_in_sector = (uint32_t)(fat_offset % sbi->bytes_per_sector);

    int __rc = 0;
    for (uint8_t fat = 0; fat < sbi->num_fats; fat++) {
        uint64_t sec = fat_sector + (uint64_t)fat * sbi->sectors_per_fat;

        /* Read-modify-write */
        if (read_sectors(sbi->bdev, sec, 1, buf,
                         sbi->bytes_per_sector) < 0) {
            __rc = -EIO;
            break;
        }

        *(uint32_t *)(buf + offset_in_sector) = value;

        if (write_sectors(sbi->bdev, sec, 1, buf,
                          sbi->bytes_per_sector) < 0) {
            __rc = -EIO;
            break;
        }
    }

    sleep_mutex_unlock(&fat32_fat_lock);
    kfree(buf);
    return __rc;
}

/*
 * FIXED (v4.2.0): Added global allocation lock to prevent race
 * condition between scanning and marking free clusters.  Without
 * this lock, two concurrent allocations could find the same free
 * cluster and both try to use it, corrupting the FAT chain.
 * (BUG-FS-H4 / Top 10 #7)
 *
 * FIXED (v4.12.0): P1-20 (FAT32 half) — this used to be a plain spinlock.
 * fat32_find_free_cluster() holds it while calling fat32_get_cluster() /
 * fat32_set_cluster(), each of which performs read_sectors()/write_sectors().
 * Since v4.11.0 the block-device request slot is a BLOCKING mutex, so those
 * calls sleep — i.e. the critical section was a spinlock held across a sleep,
 * the single pattern mcs_lock.h forbids ("holder may be preempted" storms;
 * only the MCS budget-expiry yield kept it from livelocking).  The four FAT32
 * locks are now blocking mutexes (kernel/sleep_mutex.h), which is the correct
 * primitive for a critical section that waits on I/O.
 */
static sleep_mutex_t fat32_alloc_lock_ = SLEEP_MUTEX_INIT("fat32_alloc");
#define fat32_alloc_lock()   sleep_mutex_lock(&fat32_alloc_lock_)
#define fat32_alloc_unlock() sleep_mutex_unlock(&fat32_alloc_lock_)

/*
 * FIXED (v4.2.5): Protect cluster chain traversal/modification against
 * concurrent access.  Without this lock, fat32_free_cluster_chain can
 * race with another thread also freeing or traversing the same chain,
 * causing doubled frees or corrupted FAT entries.  (BUG-FAT32-LOCK)
 * FIXED (v4.12.0): P1-20 — blocking mutex (chain walk reads/writes the FAT).
 */
static sleep_mutex_t fat32_chain_lock = SLEEP_MUTEX_INIT("fat32_chain");
#define fat32_chain_lock_acq()   sleep_mutex_lock(&fat32_chain_lock)
#define fat32_chain_lock_rel()   sleep_mutex_unlock(&fat32_chain_lock)

/*
 * FIXED (v4.6.0): RPT-§10.5 — directory mutations (create/mkdir/rmdir/unlink)
 * were completely unsynchronized: two writers could reserve the same free
 * slot, or one could delete an entry while another appended to the same
 * cluster.  A single lock serializes all on-disk directory updates.
 * FIXED (v4.12.0): P1-20 — blocking mutex: every directory mutation writes
 * sectors (and may allocate a cluster) inside the critical section.
 */
static sleep_mutex_t fat32_dir_lock_ = SLEEP_MUTEX_INIT("fat32_dir");
#define fat32_dir_lock_acq()   sleep_mutex_lock(&fat32_dir_lock_)
#define fat32_dir_lock_rel()   sleep_mutex_unlock(&fat32_dir_lock_)

/*
 * FIXED (v4.11.0): P1-25 — FSInfo is a read-modify-write sector adjusted by
 * two different paths (allocation under fat32_alloc_lock, freeing under
 * fat32_chain_lock).  Both used to read/modify/write it with no common lock,
 * so a concurrent alloc+free lost one update and the free-cluster counter
 * drifted away from the FAT (the whole point of the M6 FSInfo work).  The
 * adjust helper now serializes its own RMW under this lock; both callers
 * invoke it after releasing their own lock, so no lock-order nesting is
 * introduced.
 * FIXED (v4.12.0): P1-20 — the RMW itself is a sector read + write, so this
 * must be a blocking mutex too.
 */
static sleep_mutex_t fat32_fsinfo_lock = SLEEP_MUTEX_INIT("fat32_fsinfo");


/*
 * FIXED (v4.11.0): P1-20 — per-inode write serialization without a spinlock.
 *
 * fat32_transfer_file() performs the entire transfer through the polled block
 * layer: cluster allocation, FAT read-modify-write and cluster data I/O, i.e.
 * milliseconds per call on real hardware.  Holding the per-inode MCS spinlock
 * across that made every other CPU spin on the lock word for the whole
 * transfer (and MCS diagnostics reported "holder may be preempted" storms),
 * which is exactly the long-critical-section pattern mcs_lock.h forbids.
 * Mutual exclusion is preserved, but a contended writer now yields the CPU
 * (letting the holder run and finish its I/O) instead of burning it.
 *
 * The lock is never acquired recursively by this driver (read and write are
 * the only two users and neither calls the other), so the yield loop cannot
 * self-deadlock.  Before the scheduler exists (pid 0 boot context, e.g. the
 * timezone file write during fs_init) contention is impossible in practice;
 * fall back to the blocking acquisition there instead of yielding a context
 * that cannot be scheduled.
 */
static void fat32_inode_io_lock(struct fat32_inode_info *info) {
    /* FIXED (v4.12.0): P1-20 — the trylock+yield loop is gone: sleep_mutex
     * parks the waiter properly (and in FIFO order), so a contended writer
     * costs a scheduler sleep instead of a stream of yield() calls. */
    sleep_mutex_lock(&info->write_lock);
}

static void fat32_inode_io_unlock(struct fat32_inode_info *info) {
    sleep_mutex_unlock(&info->write_lock);
}


/*
 * Find a free cluster.
 * Scans the FAT table for a cluster marked as free (0x00000000).
 * Returns the cluster number, or 0 on failure.
 */
static void fat32_fsinfo_adjust(struct fat32_sb_info *sbi, int32_t delta_free,
                                uint32_t next_free);

uint32_t fat32_find_free_cluster(struct fat32_sb_info *sbi) {
    uint32_t cluster;

    fat32_alloc_lock();

    for (cluster = 2; cluster < sbi->total_clusters + 2; cluster++) {
        uint32_t val = fat32_get_cluster(sbi, cluster);
        if (val == FAT32_CLUSTER_FREE) {
            /* Mark as end-of-chain */
            fat32_set_cluster(sbi, cluster, FAT32_CLUSTER_EOC_MAX);
            fat32_alloc_unlock();
            /* M6: single allocation point — every caller (append, first
             * cluster, directory growth) is accounted for here. */
            fat32_fsinfo_adjust(sbi, -1, cluster + 1);
            return cluster;
        }
    }

    fat32_alloc_unlock();
    return 0;
}

/*
 * Convert a cluster number to a sector number.
 * Cluster 2 maps to the first sector of the data area.
 */
static uint64_t fat32_cluster_to_sector(struct fat32_sb_info *sbi,
                                        uint32_t cluster)
    __attribute__((unused)); /* kept for write paths */
static uint64_t fat32_cluster_to_sector(struct fat32_sb_info *sbi,
                                        uint32_t cluster) {
    return (uint64_t)(cluster - 2) * sbi->sectors_per_cluster + sbi->data_start;
}

/*
 * Extend the cluster chain by allocating a new cluster and appending it.
 * Returns the new cluster number, or 0 on failure.
 */
static uint32_t fat32_append_cluster(struct fat32_sb_info *sbi,
                                     uint32_t last_cluster) {
    uint32_t new_cluster = fat32_find_free_cluster(sbi);
    if (new_cluster == 0) return 0;

    /* Link old last cluster to new cluster */
    if (fat32_cluster_ok(sbi, last_cluster)) {
        fat32_set_cluster(sbi, last_cluster, new_cluster);
    }
    return new_cluster;
}

/* ================================================================
 * M6: FSInfo maintenance.
 *
 * The driver allocated and freed clusters but never touched the FSInfo
 * sector, so after a 200 MiB write the volume claimed 16378 free clusters
 * while the FAT had 9975 — a power-loss test fails right there (fsck.fat,
 * Windows and the project's own tools/fat32_check.py all report it).
 * Adjust the free count and the next-free hint on every allocation/free.
 * ================================================================ */
static inline uint32_t fat_get_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void fat_put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void fat32_fsinfo_adjust(struct fat32_sb_info *sbi, int32_t delta_free,
                                uint32_t next_free) {
    if (!sbi || !sbi->fsinfo_sector) return;

    uint8_t *buf = (uint8_t *)kmalloc(sbi->bytes_per_sector);
    if (!buf) return;

    /*
     * FIXED (v4.11.0): P1-25 — the whole read-modify-write is serialized by
     * one FSInfo lock.  Allocation and freeing used to update the sector from
     * under two unrelated locks (fat32_alloc_lock / fat32_chain_lock), so a
     * concurrent alloc+free read the same value and one update was lost; the
     * free-cluster count then drifted from the FAT.  The buffer allocation is
     * done outside the lock; the sector arithmetic is not reentrant anyway.
     * FIXED (v4.12.0): P1-20 — blocking mutex, not a spinlock: the critical
     * section is a sector read plus a sector write.
     */
    sleep_mutex_lock(&fat32_fsinfo_lock);
    if (read_sectors(sbi->bdev, sbi->fsinfo_sector, 1, buf,
                     sbi->bytes_per_sector) < 0) {
        sleep_mutex_unlock(&fat32_fsinfo_lock);
        kfree(buf);
        return;
    }
    if (memcmp(buf, "RRaA", 4) != 0 || memcmp(buf + 484, "rrAa", 4) != 0) {
        sleep_mutex_unlock(&fat32_fsinfo_lock);
        kfree(buf);          /* signatures absent: not an FSInfo sector */
        return;
    }

    uint32_t freec = fat_get_le32(buf + 488);
    if (freec != 0xFFFFFFFFu) {
        int64_t v = (int64_t)freec + delta_free;
        if (v < 0) v = 0;
        if (v > 0xFFFFFFF0LL) v = 0xFFFFFFF0LL;
        fat_put_le32(buf + 488, (uint32_t)v);
    }
    if (next_free >= 2 && next_free <= sbi->total_clusters + 1) {
        fat_put_le32(buf + 492, next_free);
    }
    (void)write_sectors(sbi->bdev, sbi->fsinfo_sector, 1, buf,
                        sbi->bytes_per_sector);
    sleep_mutex_unlock(&fat32_fsinfo_lock);
    kfree(buf);
}

/*
 * Free the entire cluster chain starting from the given cluster.
 */
int fat32_free_cluster_chain(struct fat32_sb_info *sbi,
                                    uint32_t start_cluster) {
    uint32_t cluster = start_cluster;
    /* FIXED (v4.6.0): RPT-§10.5 — the only bound needed is the real volume
     * cluster count.  The old fixed 4096-cluster cap abandoned chains half
     * way (head already FREE, directory entry still pointing at it) on large
     * files; a cyclic FAT just consumes the budget and stops. */
    uint32_t max_steps = sbi->total_clusters + 2;

    /* FIXED (v4.2.5): Protect cluster chain traversal and
     * modification against concurrent access.  (BUG-FAT32-LOCK) */
    fat32_chain_lock_acq();

    uint32_t freed = 0;
    while (fat32_cluster_ok(sbi, cluster) && max_steps-- > 0) {
        uint32_t next = fat32_get_cluster(sbi, cluster);
        fat32_set_cluster(sbi, cluster, FAT32_CLUSTER_FREE);
        freed++;
        if (!fat32_cluster_ok(sbi, next))
            break;
        cluster = next;
    }

    fat32_chain_lock_rel();
    if (freed) fat32_fsinfo_adjust(sbi, (int32_t)freed, 0);
    return 0;
}

/*
 * Walk the cluster chain and copy data to/from a buffer.
 * Used for both reading and writing files.
 *
 * @sbi: filesystem private data
 * @start_cluster: first cluster of the file
 * @file_size: current file size (for read bounds checking)
 * @buf: user buffer
 * @count: bytes to read/write
 * @offset: byte offset within the file
 * @is_write: 0 for read, 1 for write
 * @new_size: (out, write only) updated file size after write
 * Returns number of bytes transferred, or negative on error.
 */
static ssize_t fat32_transfer_file(struct fat32_sb_info *sbi,
                                   uint32_t start_cluster,
                                   uint32_t file_size,
                                   uint8_t *buf, size_t count,
                                   uint64_t offset, int is_write,
                                   uint64_t *new_size) {
    uint32_t cluster_size = sbi->cluster_size;
    uint32_t cluster;

    if (count == 0) return 0;
    if (!buf) return -EINVAL;

    /* FIXED (v4.6.0): RPT-§10.5 — a FAT32 file cannot exceed 4 GiB-1 and the
     * on-disk size field is 32-bit; clamp instead of wrapping. */
    if (is_write) {
        if (offset >= (uint64_t)UINT32_MAX) return -EFBIG;
        if (count > (size_t)((uint64_t)UINT32_MAX - offset))
            count = (size_t)((uint64_t)UINT32_MAX - offset);
        if (count == 0) return -EFBIG;
    } else {
        if (offset >= (uint64_t)file_size) return 0;
        if (count > (size_t)((uint64_t)file_size - offset))
            count = (size_t)((uint64_t)file_size - offset);
        if (count == 0) return 0;
    }

    if (!fat32_cluster_ok(sbi, start_cluster))
        return -EIO;

    /* Count clusters in the chain.  FIXED (v4.6.0): RPT-§10.5 — the loop
     * guard is the real volume cluster count, so legitimate chains longer
     * than the old fixed 4096 limit (which capped files at 2 MiB with
     * 512-byte clusters) work, while a cyclic FAT still terminates. */
    cluster = start_cluster;
    uint32_t clusters_per_chain = 0;
    while (fat32_cluster_ok(sbi, cluster) &&
           clusters_per_chain <= sbi->total_clusters) {
        clusters_per_chain++;
        uint32_t next = fat32_get_cluster(sbi, cluster);
        if (!fat32_cluster_ok(sbi, next)) break;
        cluster = next;
    }
    if (clusters_per_chain > sbi->total_clusters) {
        log_printf(LOG_LEVEL_ERR, "fat32: cyclic cluster chain detected\n");
        return -EIO;
    }

    /* Cast to uint64_t before multiplication to prevent overflow */
    uint64_t max_offset = (uint64_t)clusters_per_chain * cluster_size;

    /* For write: extend the chain if the write reaches past the end. */
    if (is_write && offset + count > max_offset) {
        uint64_t needed_total = (offset + count + cluster_size - 1) / cluster_size;
        if (needed_total > (uint64_t)sbi->total_clusters + 1)
            return -EFBIG;   /* cannot reach that many clusters on this volume */
        uint32_t needed_clusters = (uint32_t)needed_total;
        uint32_t last_cluster = start_cluster;
        cluster = start_cluster;
        while (fat32_cluster_ok(sbi, cluster)) {
            last_cluster = cluster;
            uint32_t next = fat32_get_cluster(sbi, cluster);
            if (!fat32_cluster_ok(sbi, next)) break;
            cluster = next;
        }

        /* FIXED (v4.6.0): RPT-§10.5 — if the volume is full half way through
         * the extension, unlink the freshly appended tail and report
         * -ENOSPC.  The old code returned "offset - file_size" as if those
         * bytes had been written (silent data loss on a full disk). */
        uint32_t first_new = 0;
        uint32_t chain_end = last_cluster;
        while (clusters_per_chain < needed_clusters) {
            uint32_t nc = fat32_append_cluster(sbi, last_cluster);
            if (nc == 0) {
                if (first_new) {
                    fat32_free_cluster_chain(sbi, first_new);
                    fat32_set_cluster(sbi, chain_end, FAT32_CLUSTER_EOC_MAX);
                }
                if (new_size) *new_size = file_size;
                return -ENOSPC;
            }
            if (!first_new) first_new = nc;
            last_cluster = nc;
            clusters_per_chain++;
        }
    }

    uint8_t *cluster_buf = (uint8_t *)kmalloc(cluster_size);
    if (!cluster_buf) return -ENOMEM;

    /* FIXED (v4.6.0): RPT-§10.5 — walk to the starting cluster once and then
     * follow the chain one link per iteration.  The old code re-walked the
     * chain from the head for every cluster (O(n^2) on large writes and
     * uninterruptible for minutes on a big file). */
    uint32_t target_cluster = start_cluster;
    uint64_t skip = offset / cluster_size;
    while (skip > 0 && fat32_cluster_ok(sbi, target_cluster)) {
        target_cluster = fat32_get_cluster(sbi, target_cluster);
        skip--;
    }
    uint32_t cluster_off = (uint32_t)(offset % cluster_size);
    if (!fat32_cluster_ok(sbi, target_cluster)) {
        kfree(cluster_buf);
        return -EIO;
    }

    size_t total_done = 0;
    size_t remaining = count;

    while (remaining > 0) {
        size_t chunk = (size_t)(cluster_size - cluster_off);
        if (chunk > remaining) chunk = remaining;

        if (is_write) {
            /* Read-modify-write for partial clusters */
            if (cluster_off != 0 || chunk < cluster_size) {
                if (read_cluster(sbi, target_cluster, cluster_buf) < 0) {
                    kfree(cluster_buf);
                    return total_done > 0 ? (ssize_t)total_done : -EIO;
                }
            }
            memcpy(cluster_buf + cluster_off, buf + total_done, chunk);
            if (write_cluster(sbi, target_cluster, cluster_buf) < 0) {
                kfree(cluster_buf);
                return total_done > 0 ? (ssize_t)total_done : -EIO;
            }
        } else {
            if (read_cluster(sbi, target_cluster, cluster_buf) < 0) {
                kfree(cluster_buf);
                return total_done > 0 ? (ssize_t)total_done : -EIO;
            }
            memcpy(buf + total_done, cluster_buf + cluster_off, chunk);
        }

        offset += chunk;
        total_done += chunk;
        remaining -= chunk;
        cluster_off = 0;

        if (remaining > 0) {
            target_cluster = fat32_get_cluster(sbi, target_cluster);
            if (!fat32_cluster_ok(sbi, target_cluster)) {
                kfree(cluster_buf);
                return total_done > 0 ? (ssize_t)total_done : -EIO;
            }
        }
    }

    kfree(cluster_buf);

    if (is_write && new_size) {
        if (offset > (uint64_t)file_size)
            *new_size = offset;
        else
            *new_size = (uint64_t)file_size;
    }

    return (ssize_t)total_done;
}

/* ================================================================
 * LFN helpers
 * ================================================================ */

/*
 * Compute the 8.3 checksum for LFN validation.
 * Used to verify that LFN entries belong to the following 8.3 entry.
 */
static uint8_t fat32_checksum(const uint8_t *short_name) {
    uint8_t sum = 0;
    for (int i = 11; i != 0; i--) {
        sum = (uint8_t)(((sum & 1) ? 0x80 : 0) + (sum >> 1) + *short_name++);
    }
    return sum;
}

/*
 * Convert a UTF-16LE character to ASCII (lossy).
 * Non-ASCII characters are mapped to '_'.
 */
static char utf16_to_ascii(uint16_t ch) {
    if (ch < 0x80) return (char)ch;
    return '_';
}

/*
 * Extract a long file name from an array of LFN entries.
 * LFN entries appear in reverse order before the 8.3 entry.
 * Returns the length of the name, or 0 on failure.
 */
static int fat32_parse_lfn(const struct fat32_lfn_entry *lfn_entries,
                           int num_entries, char *out, int out_max) {
    int pos = 0;
    /*
     * FIXED (v4.1.4): LFN entries are stored in reverse order on disk —
     * the last entry (highest sequence number) comes first physically.
     * The loop iterates from the last entry (index num_entries-1) to the
     * first (index 0), so the order check must use num_entries - i instead
     * of i + 1.  Previously, the check expected ascending order numbers
     * but the buffer has descending order, causing all LFN reads to fail.
     * (BUG-007 / 2.5)
     */
    for (int i = num_entries - 1; i >= 0; i--) {
        const struct fat32_lfn_entry *lfn = &lfn_entries[i];
        uint8_t order = lfn->order & 0x3F;

        if (order != (uint8_t)(num_entries - i))
            return 0;

        /* name1: 5 UTF-16 characters */
        for (int j = 0; j < 10 && pos < out_max - 1; j += 2) {
            uint16_t ch = (uint16_t)lfn->name1[j] |
                          ((uint16_t)lfn->name1[j + 1] << 8);
            if (ch == 0) break;
            out[pos++] = utf16_to_ascii(ch);
        }

        /* name2: 6 UTF-16 characters */
        for (int j = 0; j < 12 && pos < out_max - 1; j += 2) {
            uint16_t ch = (uint16_t)lfn->name2[j] |
                          ((uint16_t)lfn->name2[j + 1] << 8);
            if (ch == 0) break;
            out[pos++] = utf16_to_ascii(ch);
        }

        /* name3: 2 UTF-16 characters */
        for (int j = 0; j < 4 && pos < out_max - 1; j += 2) {
            uint16_t ch = (uint16_t)lfn->name3[j] |
                          ((uint16_t)lfn->name3[j + 1] << 8);
            if (ch == 0) break;
            out[pos++] = utf16_to_ascii(ch);
        }
    }
    out[pos] = '\0';
    return pos;
}

/*
 * Convert a fat32_dir_entry 8.3 name to a null-terminated string.
 * The name is space-padded in the directory entry.
 * Returns the length of the name (without null terminator).
 */
static int fat32_short_name_to_str(const uint8_t *raw_name, char *out) {
    int i, j = 0;

    /* Copy the 8-char name part, stopping at first space */
    for (i = 0; i < 8; i++) {
        if (raw_name[i] == ' ') break;
        out[j++] = (char)raw_name[i];
    }

    /* Add extension if present */
    if (raw_name[8] != ' ') {
        out[j++] = '.';
        for (i = 8; i < 11; i++) {
            if (raw_name[i] == ' ') break;
            out[j++] = (char)raw_name[i];
        }
    }

    out[j] = '\0';
    return j;
}

/*
 * Convert a string to a FAT32 8.3 short name.
 * Returns 0 on success, -1 if the name cannot be represented as 8.3.
 */
static int fat32_str_to_short_name(const char *name, uint8_t *short_name) {
    int name_len = 0;
    const char *dot = NULL;
    int i;

    /* Find the dot and compute length */
    for (i = 0; name[i] != '\0'; i++) {
        if (name[i] == '.') {
            if (dot != NULL) return -1; /* multiple dots */
            dot = &name[i];
        }
    }
    name_len = i;

    if (dot) {
        int base_len = (int)(dot - name);
        int ext_len = (int)(name_len - base_len - 1);

        if (base_len > 8 || ext_len > 3)
            return -1;

        /* Base name */
        for (i = 0; i < 8; i++) {
            if (i < base_len) {
                char c = name[i];
                if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
                short_name[i] = (uint8_t)c;
            } else {
                short_name[i] = ' ';
            }
        }

        /* Extension */
        for (i = 0; i < 3; i++) {
            if (i < ext_len) {
                char c = dot[i + 1];
                if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
                short_name[8 + i] = (uint8_t)c;
            } else {
                short_name[8 + i] = ' ';
            }
        }
    } else {
        if (name_len > 8) return -1;

        for (i = 0; i < 8; i++) {
            if (i < name_len) {
                char c = name[i];
                if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
                short_name[i] = (uint8_t)c;
            } else {
                short_name[i] = ' ';
            }
        }
        for (i = 8; i < 11; i++) short_name[i] = ' ';
    }

    return 0;
}

/* ================================================================
 * Directory operations
 * ================================================================ */

/*
 * Find a directory entry by name within a directory cluster chain.
 * Supports both 8.3 short names and LFN entries.
 *
 * @sbi: filesystem private data
 * @dir_cluster: first cluster of the directory
 * @dir_size: size of the directory in bytes
 * @name: name to search for
 * @out_entry: output buffer for the found 8.3 entry (may be NULL)
 * @out_first_cluster: output for the first cluster of the found file
 * @out_file_size: output for the file size
 * @out_attr: output for the file attributes
 * @out_name: output for the resolved name (LFN or 8.3, caller frees)
 * Returns 0 on success, -ENOENT if not found, negative on error.
 */
/* ================================================================
 * M6: FAT names are case-insensitive.
 *
 * fat32_find_entry() compared with strncmp(), so a file stored as the 8.3
 * entry "SMALL.BIN" (which is what create() writes for "small.bin") could
 * not be opened again by name: open() -> ENOENT, and every write test
 * needed an exactly-uppercase path.  vfat/Linux match names case
 * insensitively; do the same here.
 * ================================================================ */
static int fat32_name_eq(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (ca >= 'a' && ca <= 'z') ca = (unsigned char)(ca - 'a' + 'A');
        if (cb >= 'a' && cb <= 'z') cb = (unsigned char)(cb - 'a' + 'A');
        if (ca != cb) return 0;
        if (ca == '\0') return 1;
    }
    return 1;
}

static int fat32_find_entry(struct fat32_sb_info *sbi,
                            uint32_t dir_cluster, uint32_t dir_size,
                            const char *name,
                            struct fat32_dir_entry *out_entry,
                            uint32_t *out_first_cluster,
                            uint32_t *out_file_size,
                            uint8_t *out_attr,
                            char **out_name,
                            uint32_t *out_dir_cluster,
                            uint32_t *out_dir_offset) {
    /* dir_size is part of the on-disk directory API; the scan below
     * walks the FAT cluster chain (which also guards against corrupted
     * chains) instead of trusting a caller-supplied size. */
    (void)dir_size;
    uint32_t cluster_size = sbi->cluster_size;
    uint32_t entries_per_cluster = cluster_size / sizeof(struct fat32_dir_entry);
    size_t name_len = strlen(name);

    uint8_t *cluster_buf = (uint8_t *)kmalloc(cluster_size);
    if (!cluster_buf) return -ENOMEM;

    /* LFN buffer: accumulate LFN entries while scanning */
    struct fat32_lfn_entry lfn_buf[20];
    int lfn_count = 0;

    uint32_t cluster = dir_cluster;
    uint32_t entry_idx = 0;
    /* FIXED (v4.1.8): Loop counter prevents infinite loop on corrupted FAT (M-12) */
    uint32_t fat_steps = sbi->total_clusters + 2;
    /* FIXED (v4.6.0): RPT-§10.5 — loop bound is the volume cluster count
     * (the old FAT32_MAX_CLUSTER_CHAIN fixed cap rejected valid large
     * directories) and is unsigned so it cannot go negative. */
    int chain_count = 0;

    while (fat32_cluster_ok(sbi, cluster) && fat_steps-- > 0) {
        if ((uint32_t)++chain_count > sbi->total_clusters + 2) {
            log_printf(LOG_LEVEL_ERR, "fat32: cluster chain too long, possible corruption\n");
            kfree(cluster_buf);
            return -EIO;
        }

        if (read_cluster(sbi, cluster, cluster_buf) < 0) {
            kfree(cluster_buf);
            return -EIO;
        }

        for (uint32_t i = 0; i < entries_per_cluster; i++, entry_idx++) {
            uint8_t *raw = cluster_buf + i * sizeof(struct fat32_dir_entry);

            /* Check for end of directory (first byte is 0) */
            if (raw[0] == 0x00) {
                kfree(cluster_buf);
                return -ENOENT;
            }

            /* Check for deleted entry (first byte is 0xE5) */
            if (raw[0] == 0xE5) {
                lfn_count = 0;
                continue;
            }

            uint8_t attr = raw[11];

            /* LFN entry */
            if (attr == ATTR_LFN) {
                if (lfn_count < 20) {
                    memcpy(&lfn_buf[lfn_count], raw,
                           sizeof(struct fat32_lfn_entry));
                    lfn_count++;
                }
                continue;
            }

            /* 8.3 entry */
            struct fat32_dir_entry *de = (struct fat32_dir_entry *)raw;

            /* Skip volume label */
            if (de->attr & ATTR_VOLUME_ID) {
                lfn_count = 0;
                continue;
            }

            /* Try to match using LFN first */
            int matched = 0;
            char resolved_name[256];

            /* FIXED (v4.6.0): RPT-§10.5 — an LFN block is only valid when all
             * of its entries carry the checksum of the immediately following
             * 8.3 entry (FAT spec).  Without this check a stale/forged LFN
             * chain could rename an unrelated file. */
            int lfn_valid = (lfn_count > 0);
            if (lfn_valid) {
                uint8_t cs = fat32_checksum(de->name);
                for (int k = 0; k < lfn_count; k++) {
                    if (lfn_buf[k].checksum != cs) {
                        lfn_valid = 0;
                        break;
                    }
                }
                /* First physical entry carries the LAST flag and the total
                 * sequence number. */
                if (lfn_valid) {
                    uint8_t ord = lfn_buf[0].order;
                    if ((ord & ~0x3F) != FAT32_LFN_LAST ||
                        (ord & 0x3F) != (uint8_t)lfn_count)
                        lfn_valid = 0;
                }
            }

            if (lfn_valid) {
                int lfn_len = fat32_parse_lfn(lfn_buf, lfn_count,
                                              resolved_name, 256);
                if (lfn_len > 0 && (int)name_len == lfn_len &&
                    fat32_name_eq(resolved_name, name, name_len)) {
                    matched = 1;
                }
            }

            /* Fall back to 8.3 name matching */
            if (!matched) {
                int short_len = fat32_short_name_to_str(de->name, resolved_name);
                if ((int)name_len == short_len &&
                    fat32_name_eq(resolved_name, name, name_len)) {
                    matched = 1;
                }
            }

            if (matched) {
                uint32_t fc = ((uint32_t)de->first_cluster_high << 16) |
                              de->first_cluster_low;

                if (out_entry)
                    memcpy(out_entry, de, sizeof(*out_entry));
                if (out_first_cluster)
                    *out_first_cluster = fc;
                if (out_file_size)
                    *out_file_size = de->file_size;
                if (out_attr)
                    *out_attr = de->attr;
                if (out_name) {
                    size_t rlen = strlen(resolved_name);
                    char *nm = (char *)kmalloc(rlen + 1);
                    if (nm) {
                        memcpy(nm, resolved_name, rlen);
                        nm[rlen] = '\0';
                    }
                    *out_name = nm;
                }
                /* Bug #20: Return the directory entry position for file size updates */
                if (out_dir_cluster)
                    *out_dir_cluster = cluster;
                if (out_dir_offset)
                    *out_dir_offset = i * sizeof(struct fat32_dir_entry);

                kfree(cluster_buf);
                return 0;
            }

            lfn_count = 0;
        }

        /* Move to next cluster */
        uint32_t next = fat32_get_cluster(sbi, cluster);
        if (next >= FAT32_CLUSTER_EOC_MIN) break;
        cluster = next;
    }

    kfree(cluster_buf);
    return -ENOENT;
}

/*
 * FIXED (v4.6.0): RPT-§10.5 — how many 32-byte directory entries a name
 * needs (LFN entries + one 8.3 entry).  Used both to reserve a contiguous
 * run of slots and to decide whether an LFN chain is required at all.
 * Returns >= 1, or negative on a name FAT cannot store.
 */
static int fat32_entries_for_name(const char *name) {
    if (!name) return -EINVAL;
    size_t len = strlen(name);
    if (len == 0 || len > 255) return -ENAMETOOLONG;
    uint8_t short_name[11];
    if (fat32_str_to_short_name(name, short_name) == 0)
        return 1;
    return (int)((len + 12) / 13) + 1;
}

/*
 * Find a run of @need_entries contiguous free directory entries (deleted
 * 0xE5 or end-of-directory 0x00).  A run may not straddle clusters because
 * a slot run must be writable without re-reading the chain; if no run is
 * large enough in an existing cluster, a fresh zeroed cluster is appended.
 * Returns 0 on success, negative on error.
 */
static int fat32_find_free_slot(struct fat32_sb_info *sbi,
                                uint32_t dir_cluster, uint32_t need_entries,
                                uint32_t *out_cluster,
                                uint32_t *out_offset) {
    uint32_t cluster_size = sbi->cluster_size;
    uint32_t entries_per_cluster = cluster_size / sizeof(struct fat32_dir_entry);

    if (!out_cluster || !out_offset || need_entries == 0)
        return -EINVAL;
    if (need_entries > entries_per_cluster)
        return -ENAMETOOLONG;   /* cannot hold even a single cluster */

    uint8_t *cluster_buf = (uint8_t *)kmalloc(cluster_size);
    if (!cluster_buf) return -ENOMEM;

    uint32_t cluster = dir_cluster;
    uint32_t fat_steps = sbi->total_clusters + 2;

    while (fat32_cluster_ok(sbi, cluster) && fat_steps-- > 0) {
        if (read_cluster(sbi, cluster, cluster_buf) < 0) {
            kfree(cluster_buf);
            return -EIO;
        }

        uint32_t run = 0;
        for (uint32_t i = 0; i < entries_per_cluster; i++) {
            uint8_t *raw = cluster_buf + i * sizeof(struct fat32_dir_entry);
            if (raw[0] == 0x00 || raw[0] == 0xE5) {
                run++;
                if (run >= need_entries) {
                    *out_cluster = cluster;
                    *out_offset = (i + 1 - need_entries) *
                                  (uint32_t)sizeof(struct fat32_dir_entry);
                    kfree(cluster_buf);
                    return 0;
                }
            } else {
                run = 0;
            }
        }

        uint32_t next = fat32_get_cluster(sbi, cluster);
        if (!fat32_cluster_ok(sbi, next)) break;
        cluster = next;
    }

    /* Need to allocate a new cluster at the end of the directory chain. */
    uint32_t last = dir_cluster;
    fat_steps = sbi->total_clusters + 2;
    while (fat32_cluster_ok(sbi, last) && fat_steps-- > 0) {
        uint32_t next = fat32_get_cluster(sbi, last);
        if (!fat32_cluster_ok(sbi, next)) break;
        last = next;
    }
    if (!fat32_cluster_ok(sbi, last)) {
        kfree(cluster_buf);
        return -EIO;
    }

    uint32_t new_cluster = fat32_append_cluster(sbi, last);
    if (new_cluster == 0) {
        kfree(cluster_buf);
        return -ENOSPC;
    }

    /* Zero the new cluster */
    memset(cluster_buf, 0, cluster_size);
    if (write_cluster(sbi, new_cluster, cluster_buf) < 0) {
        /* Undo the link too, not just the allocation, or the directory chain
         * would point at a FREE cluster. */
        if (fat32_cluster_ok(sbi, last)) {
            fat32_set_cluster(sbi, last, FAT32_CLUSTER_EOC_MAX);
        }
        fat32_free_cluster_chain(sbi, new_cluster);
        kfree(cluster_buf);
        return -EIO;
    }

    *out_cluster = new_cluster;
    *out_offset = 0;
    kfree(cluster_buf);
    return 0;
}

/*
 * Compute the total size of a directory by walking the cluster chain.
 */
static uint64_t fat32_get_dir_size(struct fat32_sb_info *sbi,
                                   uint32_t dir_cluster) {
    uint32_t cluster_size = sbi->cluster_size;
    uint64_t total_size = 0;
    uint32_t cluster = dir_cluster;
    /* FIXED (v4.1.8): Loop counter prevents infinite loop (M-12) */
    uint32_t fat_steps = sbi->total_clusters + 2;
    /* FIXED (v4.6.0): RPT-§10.5 — see fat32_find_entry: unsigned, volume-sized
     * loop bound instead of the old fixed 4096-cluster cap. */
    int chain_count = 0;

    while (fat32_cluster_ok(sbi, cluster) && fat_steps-- > 0) {
        if ((uint32_t)++chain_count > sbi->total_clusters + 2) {
            log_printf(LOG_LEVEL_ERR, "fat32: cluster chain too long, possible corruption\n");
            return total_size;
        }
        total_size += cluster_size;
        uint32_t next = fat32_get_cluster(sbi, cluster);
        if (next >= FAT32_CLUSTER_EOC_MIN) break;
        cluster = next;
    }
    return total_size;
}

/*
 * Create a new directory entry in the given directory.
 * Uses LFN writing if the name cannot be represented as 8.3.
 * Returns 0 on success, negative on error.
 */
static int fat32_create_entry(struct fat32_sb_info *sbi,
                              uint32_t dir_cluster,
                              const char *name, uint8_t attr,
                              uint32_t first_cluster, uint32_t file_size)
    __attribute__((unused)); /* kept for write paths */
static int fat32_create_entry(struct fat32_sb_info *sbi,
                              uint32_t dir_cluster,
                              const char *name, uint8_t attr,
                              uint32_t first_cluster, uint32_t file_size) {
    uint32_t cluster_size = sbi->cluster_size;

    /* Check if the name fits in 8.3 format */
    uint8_t short_name[11];
    int needs_lfn = (fat32_str_to_short_name(name, short_name) != 0);
    int entries_needed = fat32_entries_for_name(name);
    if (entries_needed < 1) return -ENAMETOOLONG;

    /* Find a free slot */
    uint32_t target_cluster, target_offset;
    int ret = fat32_find_free_slot(sbi, dir_cluster, (uint32_t)entries_needed,
                                   &target_cluster, &target_offset);
    if (ret < 0) return ret;

    if (needs_lfn) {
        /* Use LFN writing path */
        return fat32_write_lfn(sbi, target_cluster, target_offset,
                               name, attr, first_cluster, file_size);
    }

    /* Simple 8.3 path */
    /* Read the cluster containing the free slot */
    uint8_t *cluster_buf = (uint8_t *)kmalloc(cluster_size);
    if (!cluster_buf) return -ENOMEM;

    if (read_cluster(sbi, target_cluster, cluster_buf) < 0) {
        kfree(cluster_buf);
        return -EIO;
    }

    /* Build the 8.3 directory entry */
    struct fat32_dir_entry *de =
        (struct fat32_dir_entry *)(cluster_buf + target_offset);
    memset(de, 0, sizeof(*de));
    memcpy(de->name, short_name, 11);

    de->attr = attr;
    de->nt_reserved = 0;
    de->create_time_tenth = 0;
    de->create_time = 0;
    de->create_date = 0;
    de->last_access_date = 0;
    de->first_cluster_high = (uint16_t)(first_cluster >> 16);
    de->write_time = 0;
    de->write_date = 0;
    de->first_cluster_low = (uint16_t)(first_cluster & 0xFFFF);
    de->file_size = file_size;

    /* Write the cluster back */
    if (write_cluster(sbi, target_cluster, cluster_buf) < 0) {
        kfree(cluster_buf);
        return -EIO;
    }

    kfree(cluster_buf);
    return 0;
}

/* ================================================================
 * Public LFN API wrappers
 * ================================================================ */

/*
 * fat32_read_lfn: Public wrapper for fat32_parse_lfn.
 * Reads a long file name from an array of LFN entries.
 */
int fat32_read_lfn(const struct fat32_lfn_entry *lfn_entries, int num_entries,
                   char *out, int out_max) {
    return fat32_parse_lfn(lfn_entries, num_entries, out, out_max);
}

/*
 * fat32_lfn_checksum: Public wrapper for fat32_checksum.
 * Computes the 8.3 checksum for LFN validation.
 */
uint8_t fat32_lfn_checksum(const uint8_t *short_name) {
    return fat32_checksum(short_name);
}

/*
 * fat32_shortname_from_lfn: Generate an 8.3 short name from a long name.
 *
 * FIXED (v4.6.0): RPT-§10.5 — this wrapper used to reject every name that
 * did not already fit 8.3, so callers had to duplicate the tilde-shortening
 * logic (fat32_write_lfn did).  The POSIX/FAT contract for a long name is to
 * derive an "NAME~1.EXT" alias; implement that here and let write_lfn reuse
 * it.  Returns 0 with an 11-byte (space-padded) short name, or -1.
 */
int fat32_shortname_from_lfn(const char *lfn, uint8_t *short_name) {
    if (!lfn || !short_name) return -1;

    /* Names that already fit 8.3 are used verbatim (upper-cased). */
    if (fat32_str_to_short_name(lfn, short_name) == 0) return 0;

    size_t n = strlen(lfn);
    if (n == 0 || n > 255) return -1;

    int i = 0;
    for (; i < 6 && lfn[i] != '\0' && lfn[i] != '.'; i++) {
        char c = lfn[i];
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        short_name[i] = (uint8_t)c;
    }
    short_name[i++] = '~';
    short_name[i++] = '1';
    while (i < 8) short_name[i++] = ' ';

    /* Extension: characters after the last '.', at most 3, upper-cased. */
    const char *dot = NULL;
    for (size_t k = 0; k < n; k++) {
        if (lfn[k] == '.') dot = &lfn[k];
    }
    for (i = 8; i < 11; i++) short_name[i] = ' ';
    if (dot) {
        dot++;
        for (i = 8; i < 11 && *dot; i++, dot++) {
            char c = *dot;
            if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
            short_name[i] = (uint8_t)c;
        }
    }
    return 0;
}

/*
 * fat32_write_lfn: Build and write LFN entries + 8.3 short name entry.
 *
 * The LFN entries are stored in reverse order (last entry first) before
 * the 8.3 short name entry. Each LFN entry can hold up to 13 UTF-16LE
 * characters (5 + 6 + 2).
 *
 * Returns the number of entries written (LFN + 8.3), or negative on error.
 */
int fat32_write_lfn(struct fat32_sb_info *sbi, uint32_t dir_cluster,
                    uint32_t dir_offset, const char *name, uint8_t attr,
                    uint32_t first_cluster, uint32_t file_size) {
    uint32_t cluster_size = sbi->cluster_size;
    int name_len = (int)strlen(name);
    if (name_len <= 0 || name_len > 255) return -ENAMETOOLONG;

    /* FIXED (v4.6.0): RPT-§10.5 — only emit LFN entries when the name is not
     * representable as 8.3.  The old code always emitted ceil(len/13) LFN
     * entries, so a short 8.3 name got a stray LFN block and the slot run
     * it reserved could be shorter than what was written. */
    uint8_t short_name[11];
    /*
     * FIXED (v4.11.0): P1-19 — the long-name alias hardcoded ".TXT", so
     * "verylongname.c" was stored as "VERYLO~1.TXT" and two long names that
     * differ only in their extension collided in the 8.3 namespace.
     * fat32_shortname_from_lfn() already implements the FAT alias rule
     * (tilde shortening + the real extension); reuse it for both cases.
     */
    if (fat32_shortname_from_lfn(name, short_name) != 0)
        return -ENAMETOOLONG;
    int fits_83 = (fat32_str_to_short_name(name, short_name) == 0);
    int lfn_entries = 0;
    if (!fits_83) {
        lfn_entries = (name_len + 12) / 13;
        if (lfn_entries > 20) return -ENAMETOOLONG;
    }

    uint8_t checksum = fat32_checksum(short_name);

    /* Total entries = LFN entries + 1 (8.3 entry) */
    int total_entries = lfn_entries + 1;

    /* Allocate buffer for the entries */
    uint32_t entry_size = sizeof(struct fat32_dir_entry);
    uint32_t needed = (uint32_t)total_entries * entry_size;

    uint8_t *entry_buf = (uint8_t *)kmalloc(needed + cluster_size);
    if (!entry_buf) return -ENOMEM;
    memset(entry_buf, 0, needed + cluster_size);

    /* Build LFN entries in reverse order */
    int name_pos = 0;
    for (int e = 0; e < lfn_entries; e++) {
        int entry_idx = lfn_entries - 1 - e; /* stored first-to-last */
        struct fat32_lfn_entry *lfn =
            (struct fat32_lfn_entry *)(entry_buf + entry_idx * 32);

        uint8_t seq = (uint8_t)(e + 1);
        if (e == lfn_entries - 1) seq |= FAT32_LFN_LAST;

        lfn->order = seq;
        lfn->attr = ATTR_LFN;
        lfn->type = 0;
        lfn->checksum = checksum;
        lfn->first_cluster_low = 0;

        /* Fill name1 (5 chars = 10 bytes UTF-16LE) */
        for (int j = 0; j < 5; j++) {
            if (name_pos < name_len) {
                uint16_t ch = (uint16_t)(unsigned char)name[name_pos++];
                lfn->name1[j * 2] = (uint8_t)(ch & 0xFF);
                lfn->name1[j * 2 + 1] = (uint8_t)(ch >> 8);
            } else {
                lfn->name1[j * 2] = 0;
                lfn->name1[j * 2 + 1] = 0;
            }
        }

        /* Fill name2 (6 chars = 12 bytes UTF-16LE) */
        for (int j = 0; j < 6; j++) {
            if (name_pos < name_len) {
                uint16_t ch = (uint16_t)(unsigned char)name[name_pos++];
                lfn->name2[j * 2] = (uint8_t)(ch & 0xFF);
                lfn->name2[j * 2 + 1] = (uint8_t)(ch >> 8);
            } else {
                lfn->name2[j * 2] = 0;
                lfn->name2[j * 2 + 1] = 0;
            }
        }

        /* Fill name3 (2 chars = 4 bytes UTF-16LE) */
        for (int j = 0; j < 2; j++) {
            if (name_pos < name_len) {
                uint16_t ch = (uint16_t)(unsigned char)name[name_pos++];
                lfn->name3[j * 2] = (uint8_t)(ch & 0xFF);
                lfn->name3[j * 2 + 1] = (uint8_t)(ch >> 8);
            } else {
                lfn->name3[j * 2] = 0;
                lfn->name3[j * 2 + 1] = 0;
            }
        }
    }

    /* Build the 8.3 short name entry (last entry) */
    {
        struct fat32_dir_entry *de =
            (struct fat32_dir_entry *)(entry_buf + lfn_entries * 32);
        memset(de, 0, sizeof(*de));
        memcpy(de->name, short_name, 11);
        de->attr = attr;
        de->nt_reserved = 0;
        de->create_time_tenth = 0;
        de->create_time = 0;
        de->create_date = 0;
        de->last_access_date = 0;
        de->first_cluster_high = (uint16_t)(first_cluster >> 16);
        de->write_time = 0;
        de->write_date = 0;
        de->first_cluster_low = (uint16_t)(first_cluster & 0xFFFF);
        de->file_size = file_size;
    }

    /* FIXED (v4.6.0): RPT-§10.5 — the slot run found by find_free_slot lies
     * inside one cluster; write all entries with a single read-modify-write
     * instead of the old offset/chain walk (which started at the chain head
     * and corrupted whichever cluster the arithmetic happened to hit). */
    uint32_t cluster = dir_cluster;
    uint32_t cluster_off = dir_offset;
    if (!fat32_cluster_ok(sbi, cluster) || (cluster_off % 32) != 0 ||
        (uint64_t)cluster_off + needed > cluster_size) {
        kfree(entry_buf);
        return -EINVAL;
    }

    uint8_t *cluster_buf = entry_buf + needed;
    if (read_cluster(sbi, cluster, cluster_buf) < 0) {
        kfree(entry_buf);
        return -EIO;
    }
    memcpy(cluster_buf + cluster_off, entry_buf, needed);
    if (write_cluster(sbi, cluster, cluster_buf) < 0) {
        kfree(entry_buf);
        return -EIO;
    }

    kfree(entry_buf);
    return total_entries;
}

/* ================================================================
 * Directory creation and removal
 * ================================================================ */

/*
 * fat32_mkdir: Create a subdirectory.
 *
 * 1. Allocates a new cluster for the directory.
 * 2. Writes "." and ".." entries in the new cluster.
 * 3. Creates a directory entry in the parent directory using LFN.
 */
int fat32_mkdir(struct fat32_sb_info *sbi, uint32_t parent_cluster,
                const char *name) {
    uint32_t cluster_size = sbi->cluster_size;

    /* Allocate a new cluster for the directory */
    uint32_t new_cluster = fat32_find_free_cluster(sbi);
    if (new_cluster == 0) return -ENOSPC;

    /* Zero the new cluster */
    uint8_t *cluster_buf = (uint8_t *)kmalloc(cluster_size);
    if (!cluster_buf) {
        fat32_free_cluster_chain(sbi, new_cluster);
        return -ENOMEM;
    }
    memset(cluster_buf, 0, cluster_size);

    /* Write "." entry (self-reference) */
    {
        struct fat32_dir_entry *dot =
            (struct fat32_dir_entry *)cluster_buf;
        memset(dot, 0, sizeof(*dot));
        dot->name[0] = '.';
        for (int i = 1; i < 11; i++) dot->name[i] = ' ';
        dot->attr = ATTR_DIRECTORY;
        dot->first_cluster_high = (uint16_t)(new_cluster >> 16);
        dot->first_cluster_low = (uint16_t)(new_cluster & 0xFFFF);
    }

    /* Write ".." entry (parent reference) */
    {
        struct fat32_dir_entry *dotdot =
            (struct fat32_dir_entry *)(cluster_buf + sizeof(struct fat32_dir_entry));
        memset(dotdot, 0, sizeof(*dotdot));
        dotdot->name[0] = '.';
        dotdot->name[1] = '.';
        for (int i = 2; i < 11; i++) dotdot->name[i] = ' ';
        dotdot->attr = ATTR_DIRECTORY;
        dotdot->first_cluster_high = (uint16_t)(parent_cluster >> 16);
        dotdot->first_cluster_low = (uint16_t)(parent_cluster & 0xFFFF);
    }

    if (write_cluster(sbi, new_cluster, cluster_buf) < 0) {
        kfree(cluster_buf);
        fat32_free_cluster_chain(sbi, new_cluster);
        return -EIO;
    }
    kfree(cluster_buf);

    /* Find a free slot in the parent directory */
    int entries_needed = fat32_entries_for_name(name);
    if (entries_needed < 1) {
        fat32_free_cluster_chain(sbi, new_cluster);
        return -ENAMETOOLONG;
    }
    uint32_t target_cluster, target_offset;
    int ret = fat32_find_free_slot(sbi, parent_cluster,
                                   (uint32_t)entries_needed,
                                   &target_cluster, &target_offset);
    if (ret < 0) {
        fat32_free_cluster_chain(sbi, new_cluster);
        return ret;
    }

    /* Write the LFN + 8.3 entry in the parent (slot's own cluster!) */
    ret = fat32_write_lfn(sbi, target_cluster, target_offset, name,
                          ATTR_DIRECTORY, new_cluster, 0);
    if (ret < 0) {
        fat32_free_cluster_chain(sbi, new_cluster);
        return ret;
    }

    return 0;
}

/*
 * fat32_rmdir: Remove an empty subdirectory.
 *
 * 1. Looks up the directory entry in the parent.
 * 2. Verifies the directory is empty (only "." and "..").
 * 3. Marks the directory entry as deleted (0xE5).
 * 4. Frees the cluster chain.
 */
int fat32_rmdir(struct fat32_sb_info *sbi, uint32_t parent_cluster,
                const char *name) {
    uint32_t cluster_size = sbi->cluster_size;

    /* FIXED (1.0): RMDIR-DOTDOT — defence in depth behind vfs_rmdir():
     * removing "." or ".." would free the parent directory's cluster chain. */
    if (!name || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return -EINVAL;

    /* Find the directory entry (and its exact slot) */
    uint32_t found_cluster = 0;
    uint8_t  found_attr = 0;
    uint32_t entry_cluster = 0;
    uint32_t entry_offset = 0;

    int ret = fat32_find_entry(sbi, parent_cluster, 0, name,
                               NULL, &found_cluster,
                               NULL, &found_attr, NULL,
                               &entry_cluster, &entry_offset);
    if (ret < 0) return ret;

    /* Must be a directory */
    if (!(found_attr & ATTR_DIRECTORY)) return -ENOTDIR;

    /* Verify the directory is empty (only "." and "..").
     * Walk the entire FAT cluster chain to check all clusters. */
    uint8_t *dir_buf = (uint8_t *)kmalloc(cluster_size);
    if (!dir_buf) return -ENOMEM;

    uint32_t entries_per_cluster = cluster_size / sizeof(struct fat32_dir_entry);
    int is_empty = 1;
    uint32_t cluster = found_cluster;
    uint32_t fat_steps = sbi->total_clusters + 2;

    while (fat32_cluster_ok(sbi, cluster) && fat_steps-- > 0) {
        if (read_cluster(sbi, cluster, dir_buf) < 0) {
            kfree(dir_buf);
            return -EIO;
        }

        /* Skip the "." and ".." entries in the first cluster only. */
        uint32_t start_entry = (cluster == found_cluster) ? 2 : 0;

        for (uint32_t i = start_entry; i < entries_per_cluster; i++) {
            uint8_t *raw = dir_buf + i * sizeof(struct fat32_dir_entry);
            if (raw[0] != 0x00 && raw[0] != 0xE5) {
                uint8_t a = raw[11];
                /* Skip LFN entries */
                if (a == ATTR_LFN) continue;
                is_empty = 0;
                break;
            }
            if (raw[0] == 0x00) break;
        }

        if (!is_empty) break;

        uint32_t next = fat32_get_cluster(sbi, cluster);
        if (!fat32_cluster_ok(sbi, next)) break;
        cluster = next;
    }
    kfree(dir_buf);

    if (!is_empty) return -ENOTEMPTY;

    /* FIXED (v4.6.0): RPT-§10.5 — delete the exact slot returned by the
     * lookup instead of re-walking the parent and matching on first_cluster
     * (which could hit an unrelated entry sharing the same cluster). */
    if (!fat32_cluster_ok(sbi, entry_cluster) ||
        entry_offset > cluster_size - sizeof(struct fat32_dir_entry))
        return -EIO;

    uint8_t *cluster_buf = (uint8_t *)kmalloc(cluster_size);
    if (!cluster_buf) return -ENOMEM;
    if (read_cluster(sbi, entry_cluster, cluster_buf) < 0) {
        kfree(cluster_buf);
        return -EIO;
    }

    struct fat32_dir_entry *de =
        (struct fat32_dir_entry *)(cluster_buf + entry_offset);
    if (de->name[0] == 0xE5 || de->attr == ATTR_LFN ||
        !(de->attr & ATTR_DIRECTORY)) {
        kfree(cluster_buf);
        return -EIO;
    }

    /* Clear the LFN entries immediately preceding this entry (same cluster). */
    {
        uint32_t idx = entry_offset / sizeof(struct fat32_dir_entry);
        for (int j = (int)idx - 1; j >= 0; j--) {
            uint8_t *lr = cluster_buf + (uint32_t)j * sizeof(struct fat32_dir_entry);
            if (lr[11] == ATTR_LFN) lr[0] = 0xE5;
            else break;
        }
    }

    de->name[0] = 0xE5;
    if (write_cluster(sbi, entry_cluster, cluster_buf) < 0) {
        kfree(cluster_buf);
        return -EIO;
    }
    kfree(cluster_buf);

    /* FIXED (v4.15.1): P1-B — POSIX unlink-while-open for directories: if a
     * live inode object was loaded from this slot and is still open (an open
     * dirfd), keep the chain allocated and let fat32_file_close() release it
     * when the last descriptor goes away. */
    {
        struct fat32_inode_info *live =
            fat32_live_find_slot(entry_cluster, entry_offset);
        if (live) {
            live->unlinked = 1;
            if (live->owner) live->owner->nlink = 0;
            if (live->open_refs > 0) return 0;   /* close releases the chain */
        }
    }

    /* Free the directory's cluster chain only after the entry is gone. */
    fat32_free_cluster_chain(sbi, found_cluster);
    return 0;
}

/* ================================================================
 * Public cluster allocation API wrappers
 * ================================================================ */

/*
 * fat32_alloc_cluster: Allocate a free cluster and mark it as end-of-chain.
 */
uint32_t fat32_alloc_cluster(struct fat32_sb_info *sbi) {
    return fat32_find_free_cluster(sbi);
}

/* ================================================================
 * FIXED (v4.15.1): P1-B — live-inode registry for unlink-while-open.
 *
 * This driver has no inode cache: every lookup builds a fresh inode object.
 * To find (under fat32_dir_lock) the inode that an open descriptor still
 * holds when its directory entry is about to be removed, every live
 * fat32_inode_info is linked here.  Matching is by the directory slot it was
 * loaded from (parent_cluster = cluster holding the entry, dir_entry_offset =
 * byte offset of the 8.3 record), which is unique for that entry.
 * fat32_live_lock only guards the list links, open_refs and unlinked; it is
 * never held across I/O.
 * ================================================================ */
static spinlock_t fat32_live_lock = { 0 };
static struct fat32_inode_info *fat32_live_list = NULL;
static int fat32_take_size_dirty(struct fat32_inode_info *info);

static void fat32_live_add(struct fat32_inode_info *info) {
    if (!info) return;
    spin_lock(&fat32_live_lock);
    info->live_next = fat32_live_list;
    fat32_live_list = info;
    spin_unlock(&fat32_live_lock);
}

static void fat32_live_remove(struct fat32_inode_info *info) {
    if (!info) return;
    spin_lock(&fat32_live_lock);
    struct fat32_inode_info **pp = &fat32_live_list;
    while (*pp) {
        if (*pp == info) { *pp = info->live_next; info->live_next = NULL; break; }
        pp = &(*pp)->live_next;
    }
    spin_unlock(&fat32_live_lock);
}

/* Find the live inode object loaded from directory slot (cluster, offset). */
static struct fat32_inode_info *fat32_live_find_slot(uint32_t entry_cluster,
                                                     uint32_t entry_offset) {
    struct fat32_inode_info *found = NULL;
    spin_lock(&fat32_live_lock);
    for (struct fat32_inode_info *p = fat32_live_list; p; p = p->live_next) {
        if (p->parent_cluster == entry_cluster &&
            p->dir_entry_offset == entry_offset) { found = p; break; }
    }
    spin_unlock(&fat32_live_lock);
    return found;
}

/*
 * FIXED (v4.15.1): P1-B — perform the deferred release of an inode that was
 * unlinked while open.  Called from fat32_file_close with fat32_dir_lock
 * held, once the last open file object is gone.  Clears its dirty-size slot
 * state implicitly (the inode is being deleted) and returns its cluster chain
 * to the FAT.
 */
static void fat32_unlinked_release_locked(struct fat32_inode_info *info) {
    if (!info || !info->sbi) return;
    if (fat32_cluster_ok(info->sbi, info->first_cluster)) {
        fat32_free_cluster_chain(info->sbi, info->first_cluster);
    }
    info->first_cluster = 0;
    info->file_size = 0;
    (void)fat32_take_size_dirty(info);
}

/* ================================================================
 * Internal: create a VFS inode from FAT32 entry data
 * ================================================================ */

static struct inode *fat32_make_inode(struct fat32_sb_info *sbi,
                                      const char *name,
                                      uint32_t first_cluster,
                                      uint32_t file_size,
                                      uint8_t attr, int is_dir,
                                      struct dentry *dentry) {
    struct fat32_inode_info *info = (struct fat32_inode_info *)
        kmalloc(sizeof(*info));
    if (!info) return NULL;
    memset(info, 0, sizeof(*info));
    info->sbi = sbi;
    info->first_cluster = first_cluster;
    info->file_size = file_size;
    info->attributes = attr;
    info->is_dir = (uint8_t)is_dir;
    sleep_mutex_init(&info->write_lock, "fat32_inode");
    /* FIXED (v4.2.2): per-file write lock (BUG-FS-M4); blocking since v4.12.0 */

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

    /* Copy the name */
    char *name_copy = NULL;
    if (name) {
        size_t name_len = strlen(name);
        name_copy = (char *)kmalloc(name_len + 1);
        if (!name_copy) {
            kfree(inode);
            kfree(info);
            return NULL;
        }
        memcpy(name_copy, name, name_len);
        name_copy[name_len] = '\0';
    }

    inode->name   = name_copy;
    inode->priv   = info;
    inode->dentry = dentry;
    inode->size   = (size_t)file_size;
    info->owner   = inode;             /* FIXED (v4.15.1): P1-B */
    fat32_live_add(info);              /* FIXED (v4.15.1): P1-B */

    /*
     * FIXED (v4.15.1): P3-8 — derive permissions from the FAT attributes
     * instead of leaving mode 0 (the VFS then applied 0644/0755 defaults to
     * everything).  ATTR_READ_ONLY removes the write bits.  FAT stores no
     * uid/gid, so ownership stays root (memset above). */
    {
        int base = is_dir ? 0755 : 0644;
        if (attr & ATTR_READ_ONLY) base &= ~0222;
        inode->mode = base;
    }

    if (is_dir) {
        inode->ops    = &fat32_dir_ops;
        inode->is_dir = 1;
        /* P1-NLINK: FAT has no on-disk link counts; a directory's
         * only truthful count is its "." self-link (root has none). */
        inode->nlink  = 2;
    } else {
        inode->ops    = &fat32_file_ops;
        inode->is_dir = 0;
        inode->nlink  = 1;   /* P1-NLINK: FAT has no hard links */
    }

    return inode;
}

/* ================================================================
 * VFS file operations for FAT32 files
 * ================================================================ */

static int fat32_file_open(struct inode *inode, struct file *filp) {
    (void)filp;
    if (!inode || !inode->priv) return -EINVAL;
    /*
     * FIXED (v4.15.1): P1-B — take an open reference under fat32_dir_lock so
     * unlink() either sees it (and defers the chain release) or has already
     * marked the inode unlinked (and this open fails with ENOENT instead of
     * attaching to a deleted file whose clusters may be gone).
     */
    struct fat32_inode_info *info = (struct fat32_inode_info *)inode->priv;
    fat32_dir_lock_acq();
    if (info->unlinked) {
        fat32_dir_lock_rel();
        return -ENOENT;
    }
    info->open_refs++;
    fat32_dir_lock_rel();
    return 0;
}

/*
 * FIXED (v4.6.0): RPT-§10.5 — persist file_size (and optionally the first
 * cluster) into the 8.3 directory entry.  The old inline update trusted
 * parent_cluster/dir_entry_offset without validating the slot, so a lookup
 * that returned an offset outside the cluster made file_write corrupt an
 * arbitrary sector inside the parent cluster.
 */
static int fat32_store_dir_entry_ex(struct fat32_sb_info *sbi,
                                    struct fat32_inode_info *info,
                                    uint32_t file_size, uint32_t first_cluster,
                                    int set_cluster) {
    if (!sbi || !info) return -EINVAL;
    if (!fat32_cluster_ok(sbi, info->parent_cluster)) return -EIO;
    uint32_t cluster_size = sbi->cluster_size;
    if (info->dir_entry_offset >
        cluster_size - sizeof(struct fat32_dir_entry)) return -EINVAL;

    uint8_t *dir_buf = (uint8_t *)kmalloc(cluster_size);
    if (!dir_buf) return -ENOMEM;
    /* FIXED (v4.13.0): AUDIT-P1-13 — the directory-sector read-modify-write
     * must serialize with other directory writers; it used to run only under
     * the per-INODE io lock, so two files in the same directory could each
     * read the directory cluster, update their own 32-byte slot and write it
     * back, silently losing the other's size/first-cluster update. */
    fat32_dir_lock_acq();
    if (read_cluster(sbi, info->parent_cluster, dir_buf) < 0) {
        fat32_dir_lock_rel();
        kfree(dir_buf);
        return -EIO;
    }

    struct fat32_dir_entry *de =
        (struct fat32_dir_entry *)(dir_buf + info->dir_entry_offset);
    if (de->name[0] == 0x00 || de->name[0] == 0xE5 ||
        de->attr == ATTR_LFN || (de->attr & ATTR_DIRECTORY)) {
        fat32_dir_lock_rel();
        kfree(dir_buf);
        return -EIO;
    }

    de->file_size = file_size;
    if (set_cluster) {
        /* FIXED (v4.15.1): P1-H — callers that truncate must be able to
         * write an EMPTY chain (first_cluster == 0) back into the entry. */
        de->first_cluster_high = (uint16_t)(first_cluster >> 16);
        de->first_cluster_low  = (uint16_t)(first_cluster & 0xFFFF);
    }

    int rc = write_cluster(sbi, info->parent_cluster, dir_buf);
    fat32_dir_lock_rel();
    kfree(dir_buf);
    return rc;
}

static int fat32_store_dir_entry(struct fat32_sb_info *sbi,
                                 struct fat32_inode_info *info,
                                 uint32_t file_size, uint32_t first_cluster) {
    /* first_cluster == 0 means "keep the cluster field as it is" for the
     * historical callers (size-only updates). */
    return fat32_store_dir_entry_ex(sbi, info, file_size, first_cluster,
                                    first_cluster != 0);
}

static ssize_t fat32_file_read(struct file *filp, void *buf, size_t count,
                               off_t *offset) {
    if (!filp || !filp->inode || !filp->inode->priv) return -EINVAL;
    if (!buf || !offset) return -EINVAL;
    /* FIXED (v4.6.0): RPT-§10.5 — reject negative offsets. */
    if (*offset < 0) return -EINVAL;

    struct fat32_inode_info *info = (struct fat32_inode_info *)filp->inode->priv;
    struct fat32_sb_info *sbi = info->sbi;

    /* FIXED (v4.2.2): Per-file lock to protect concurrent reads/writes
     * from corrupting file data and cluster chains.  (BUG-FS-M4)
     * FIXED (v4.11.0): P1-20 — the transfer performs polled device I/O, so
     * the per-inode lock is the cooperative (non-spinning) flavour. */
    fat32_inode_io_lock(info);
    ssize_t ret = fat32_transfer_file(sbi, info->first_cluster, info->file_size,
                                      (uint8_t *)buf, count, (uint64_t)(*offset),
                                      0, NULL);
    if (ret > 0) *offset += (off_t)ret;
    fat32_inode_io_unlock(info);
    return ret;
}

/* ================================================================
 * FIXED (v4.11.0): P2-38 — pending file-size persistence.
 *
 * A write updates the FAT chain and the in-memory size first, then rewrites
 * the 8.3 directory entry.  When that last step failed the old code only
 * logged a warning and forgot about it: the volume silently kept a stale
 * size forever (wrong `ls -l`, truncated `cat`) with no retry.  Remember the
 * inode as "size not persisted" and retry in fat32_file_close(), the last
 * point that still owns the inode.  The table is bounded; if it is full the
 * write path still logs the error (fail visible, not silent).
 * ================================================================ */
#define FAT32_DIRTY_SIZE_SLOTS 16
static struct fat32_inode_info *fat32_dirty_size[FAT32_DIRTY_SIZE_SLOTS];
static spinlock_t fat32_dirty_size_lock = {0};

static void fat32_mark_size_dirty(struct fat32_inode_info *info) {
    if (!info) return;
    spin_lock(&fat32_dirty_size_lock);
    for (int i = 0; i < FAT32_DIRTY_SIZE_SLOTS; i++) {
        if (fat32_dirty_size[i] == info) {
            spin_unlock(&fat32_dirty_size_lock);
            return;
        }
    }
    for (int i = 0; i < FAT32_DIRTY_SIZE_SLOTS; i++) {
        if (!fat32_dirty_size[i]) {
            fat32_dirty_size[i] = info;
            spin_unlock(&fat32_dirty_size_lock);
            return;
        }
    }
    spin_unlock(&fat32_dirty_size_lock);
    log_printf(LOG_LEVEL_ERR,
               "fat32: size-persist retry table full; stale directory size "
               "will remain for this inode\n");
}

/* Returns 1 when the inode had a pending size persist (and clears it). */
static int fat32_take_size_dirty(struct fat32_inode_info *info) {
    if (!info) return 0;
    spin_lock(&fat32_dirty_size_lock);
    for (int i = 0; i < FAT32_DIRTY_SIZE_SLOTS; i++) {
        if (fat32_dirty_size[i] == info) {
            fat32_dirty_size[i] = NULL;
            spin_unlock(&fat32_dirty_size_lock);
            return 1;
        }
    }
    spin_unlock(&fat32_dirty_size_lock);
    return 0;
}

static ssize_t fat32_file_write(struct file *filp, const void *buf, size_t count,
                                off_t *offset) {
    if (!filp || !filp->inode || !filp->inode->priv) return -EINVAL;
    if (!buf || !offset) return -EINVAL;
    /* FIXED (v4.6.0): RPT-§10.5 — reject negative offsets. */
    if (*offset < 0) return -EINVAL;

    struct fat32_inode_info *info = (struct fat32_inode_info *)filp->inode->priv;
    struct fat32_sb_info *sbi = info->sbi;

    /* FIXED (v4.2.2): Per-file lock to protect concurrent writes
     * from corrupting file data and cluster chains.  (BUG-FS-M4)
     * FIXED (v4.11.0): P1-20 — see fat32_inode_io_lock: the whole write
     * (cluster allocation + FAT RMW + data I/O) used to run inside an MCS
     * spinlock, so every other CPU spun for the duration of the transfer. */
    fat32_inode_io_lock(info);

    /* FIXED (v4.15.0): P1-B — O_APPEND offset fix-up under the inode I/O
     * lock, atomic with the write (see ext2/ramfs/tmpfs). */
    if (filp->flags & O_APPEND) *offset = (off_t)info->file_size;

    /* FIXED (v4.6.0): RPT-§10.5 — a file created by another FAT
     * implementation can have first_cluster==0.  Allocate its first cluster
     * and store it in the directory entry before the transfer (the data
     * write path requires an addressable chain). */
    if (count > 0 && !fat32_cluster_ok(sbi, info->first_cluster)) {
        uint32_t nc = fat32_find_free_cluster(sbi);
        if (nc == 0) {
            fat32_inode_io_unlock(info);
            return -ENOSPC;
        }
        /* FIXED (v4.15.1): P1-B — an unlinked-but-open file has no directory
         * entry left to update; its new chain head lives only in the inode
         * cache and is freed at the last close. */
        if (!info->unlinked &&
            fat32_store_dir_entry(sbi, info, info->file_size, nc) < 0) {
            fat32_free_cluster_chain(sbi, nc);
            fat32_inode_io_unlock(info);
            return -EIO;
        }
        info->first_cluster = nc;
    }

    uint64_t new_size = info->file_size;
    ssize_t ret = fat32_transfer_file(sbi, info->first_cluster, info->file_size,
                                      (uint8_t *)buf, count, (uint64_t)(*offset),
                                      1, &new_size);
    if (ret > 0) {
        *offset += (off_t)ret;
        info->file_size = (uint32_t)new_size;
        filp->inode->size = (size_t)new_size;

        /* Bug #20: Update the directory entry with the new file size.
         * FIXED (v4.15.1): P1-B — skipped for a file unlinked while open
         * (the slot is erased; writing it would corrupt a reused slot). */
        if (!info->unlinked &&
            fat32_store_dir_entry(sbi, info, (uint32_t)new_size, 0) < 0) {
            /* FIXED (v4.11.0): P2-38 — do not lose this: retry at close. */
            log_printf(LOG_LEVEL_WARN,
                       "fat32: could not persist file size for inode (parent=%u off=%u); "
                       "will retry on close\n",
                       info->parent_cluster, info->dir_entry_offset);
            fat32_mark_size_dirty(info);
        }
    }
    fat32_inode_io_unlock(info);
    return ret;
}

static int fat32_file_close(struct inode *inode, struct file *filp) {
    (void)filp;
    if (!inode || !inode->priv) return 0;
    struct fat32_inode_info *info = (struct fat32_inode_info *)inode->priv;
    /*
     * FIXED (v4.15.1): P1-B — drop this open file's reference.  If the file
     * was unlinked while open, the LAST close releases its cluster chain
     * (the directory entry is already deleted, so there is no size to
     * persist and the retry below is skipped).
     */
    fat32_dir_lock_acq();
    if (info->open_refs > 0) info->open_refs--;
    if (info->unlinked && info->open_refs == 0) {
        fat32_unlinked_release_locked(info);
        fat32_dir_lock_rel();
        return 0;
    }
    fat32_dir_lock_rel();

    /* FIXED (v4.11.0): P2-38 — retry the directory-entry size persist that a
     * previous write could not complete, so a transient I/O error does not
     * leave the on-disk size permanently stale. */
    if (!info->unlinked && fat32_take_size_dirty(info)) {
        if (fat32_store_dir_entry(info->sbi, info, info->file_size, 0) < 0) {
            log_printf(LOG_LEVEL_ERR,
                       "fat32: file size still not persisted at close "
                       "(parent=%u off=%u, size=%u)\n",
                       info->parent_cluster, info->dir_entry_offset,
                       info->file_size);
            return -EIO;
        }
    }
    return 0;
}

/*
 * FIXED (v4.15.1): P1-H — real truncate for FAT32.
 *
 * O_TRUNC (and ftruncate to 0) used to be silently ignored: sys_open only
 * calls ->truncate when the filesystem provides one, and fat32_file_ops had
 * none.  After `root=fat32` (or on a mounted FAT volume) `echo x > bigfile`
 * therefore overwrote only the first bytes and left the old tail in place —
 * wrong data plus information exposure.  The file's whole cluster chain is
 * now returned to the FAT and the directory entry is rewritten with size 0
 * and first_cluster 0 (entry first, chain second, so a crash in between
 * leaks clusters instead of leaving a live entry pointing at freed data).
 */
static int fat32_file_truncate(struct inode *inode) {
    if (!inode || !inode->priv) return -EINVAL;
    if (inode->is_dir) return -EISDIR;
    struct fat32_inode_info *info = (struct fat32_inode_info *)inode->priv;
    struct fat32_sb_info *sbi = info->sbi;
    if (!sbi) return -EINVAL;

    fat32_inode_io_lock(info);
    uint32_t old_first = info->first_cluster;
    if (!info->unlinked) {
        if (fat32_store_dir_entry_ex(sbi, info, 0, 0, 1) < 0) {
            fat32_inode_io_unlock(info);
            return -EIO;
        }
    }
    info->first_cluster = 0;
    info->file_size = 0;
    inode->size = 0;
    (void)fat32_take_size_dirty(info);
    if (fat32_cluster_ok(sbi, old_first)) {
        fat32_free_cluster_chain(sbi, old_first);
    }
    fat32_inode_io_unlock(info);
    return 0;
}

/*
 * FIXED (v4.15.1): P2-9 — real FAT32 truncate to an arbitrary length.
 *
 * Without a truncate_size op, ftruncate(fd, len) with len != 0 fell through
 * sys_ftruncate's generic branch and only changed inode->size in memory
 * (stat() lied, reads kept returning the old size/data until the dentry was
 * evicted).  This implements the real resize:
 *   - shrink: clusters past ceil(len / cluster_size) are returned to the
 *     FAT, the new last cluster is terminated, and bytes beyond len within
 *     that cluster are zeroed (so a later growth cannot expose old data);
 *   - grow: the chain is extended with zero-filled clusters, and the
 *     directory entry is rewritten with the new size and first cluster.
 * Runs under the per-inode I/O lock; the directory entry is updated last.
 */
static int fat32_truncate_to(struct inode *inode, uint64_t size) {
    if (!inode || !inode->priv) return -EINVAL;
    if (inode->is_dir) return -EISDIR;
    if (size > (uint64_t)UINT32_MAX) return -EFBIG;

    struct fat32_inode_info *info = (struct fat32_inode_info *)inode->priv;
    struct fat32_sb_info *sbi = info->sbi;
    if (!sbi) return -EINVAL;
    uint32_t cs = sbi->cluster_size;
    uint32_t new_size = (uint32_t)size;

    fat32_inode_io_lock(info);

    /* Walk the current chain (bounded by the volume size). */
    uint32_t nclusters = 0, last = 0;
    if (fat32_cluster_ok(sbi, info->first_cluster)) {
        uint32_t c = info->first_cluster;
        while (fat32_cluster_ok(sbi, c) && nclusters <= sbi->total_clusters) {
            last = c;
            nclusters++;
            uint32_t nx = fat32_get_cluster(sbi, c);
            if (!fat32_cluster_ok(sbi, nx)) break;
            c = nx;
        }
    }
    uint32_t need = (new_size + cs - 1) / cs;

    if (need < nclusters) {
        /* Shrink: detach / free the tail [need, nclusters). */
        uint32_t new_last = 0, tail_head = 0;
        uint32_t c = info->first_cluster;
        for (uint32_t i = 0; i < nclusters && fat32_cluster_ok(sbi, c); i++) {
            if (i == need) tail_head = c;
            if (i + 1 == need) new_last = c;
            uint32_t nx = fat32_get_cluster(sbi, c);
            if (!fat32_cluster_ok(sbi, nx)) break;
            c = nx;
        }
        if (need == 0) {
            tail_head = info->first_cluster;
            info->first_cluster = 0;
        } else if (new_last) {
            fat32_set_cluster(sbi, new_last, FAT32_CLUSTER_EOC_MAX);
        }
        if (tail_head) fat32_free_cluster_chain(sbi, tail_head);
    } else if (need > nclusters) {
        /* Grow: extend with zero-filled clusters (sparse tail). */
        uint32_t cur_last = last;
        if (!fat32_cluster_ok(sbi, info->first_cluster)) {
            uint32_t nc = fat32_find_free_cluster(sbi);
            if (nc == 0) { fat32_inode_io_unlock(info); return -ENOSPC; }
            uint8_t *zb = (uint8_t *)kmalloc(cs);
            if (!zb) { fat32_free_cluster_chain(sbi, nc); fat32_inode_io_unlock(info); return -ENOMEM; }
            memset(zb, 0, cs);
            (void)write_cluster(sbi, nc, zb);
            kfree(zb);
            info->first_cluster = nc;
            cur_last = nc;
            nclusters = 1;
        }
        while (nclusters < need) {
            uint32_t nc = fat32_append_cluster(sbi, cur_last);
            if (nc == 0) {
                /* Out of space: keep the clusters already linked (the file
                 * size stays unchanged, so they are just unused slack). */
                fat32_inode_io_unlock(info);
                return -ENOSPC;
            }
            uint8_t *zb = (uint8_t *)kmalloc(cs);
            if (zb) {
                memset(zb, 0, cs);
                (void)write_cluster(sbi, nc, zb);
                kfree(zb);
            }
            cur_last = nc;
            nclusters++;
        }
    }

    /* Zero bytes beyond new_size in the last cluster (if partial). */
    if (need > 0 && (new_size % cs) != 0) {
        uint32_t c = info->first_cluster;
        for (uint32_t i = 0; i + 1 < need && fat32_cluster_ok(sbi, c); i++) {
            uint32_t nx = fat32_get_cluster(sbi, c);
            if (!fat32_cluster_ok(sbi, nx)) { c = 0; break; }
            c = nx;
        }
        if (fat32_cluster_ok(sbi, c)) {
            uint8_t *buf = (uint8_t *)kmalloc(cs);
            if (buf) {
                if (read_cluster(sbi, c, buf) == 0) {
                    uint32_t off = new_size % cs;
                    memset(buf + off, 0, cs - off);
                    (void)write_cluster(sbi, c, buf);
                }
                kfree(buf);
            }
        }
    }

    info->file_size = new_size;
    inode->size = (size_t)new_size;
    (void)fat32_take_size_dirty(info);
    if (!info->unlinked) {
        if (fat32_store_dir_entry_ex(sbi, info, new_size,
                                     info->first_cluster, 1) < 0) {
            fat32_inode_io_unlock(info);
            return -EIO;
        }
    }
    fat32_inode_io_unlock(info);
    return 0;
}

/* FIXED (v4.15.1): P3-8 — persist chmod on FAT as the READ_ONLY attribute
 * (FAT has no permission bits; clearing all write bits maps to ATTR_READ_ONLY,
 * any write bit clears it).  Ownership has no on-disk representation. */
static int fat32_file_chmod(struct inode *inode, int mode) {
    if (!inode || !inode->priv) return -EINVAL;
    struct fat32_inode_info *info = (struct fat32_inode_info *)inode->priv;
    struct fat32_sb_info *sbi = info->sbi;
    if (!sbi) return -EINVAL;
    int ro = ((mode & 0222) == 0) ? 1 : 0;
    if (!info->unlinked) {
        uint32_t cs = sbi->cluster_size;
        if (!fat32_cluster_ok(sbi, info->parent_cluster) ||
            info->dir_entry_offset > cs - sizeof(struct fat32_dir_entry))
            return -EIO;
        int rc = -ENOMEM;
        uint8_t *buf = (uint8_t *)kmalloc(cs);
        if (buf) {
            fat32_dir_lock_acq();
            if (read_cluster(sbi, info->parent_cluster, buf) < 0) {
                rc = -EIO;
            } else {
                struct fat32_dir_entry *de =
                    (struct fat32_dir_entry *)(buf + info->dir_entry_offset);
                if (de->name[0] == 0x00 || de->name[0] == 0xE5 ||
                    de->attr == ATTR_LFN) {
                    rc = -EIO;
                } else {
                    if (ro) de->attr |= ATTR_READ_ONLY;
                    else    de->attr &= (uint8_t)~ATTR_READ_ONLY;
                    rc = write_cluster(sbi, info->parent_cluster, buf) < 0 ? -EIO : 0;
                    if (rc == 0) info->attributes = de->attr;
                }
            }
            fat32_dir_lock_rel();
            kfree(buf);
        }
        if (rc < 0) return rc;
    }
    inode->mode = mode & 0777;
    return 0;
}

/* ================================================================
 * VFS directory lookup callback
 * ================================================================ */

static int fat32_dir_lookup(struct inode *dir, struct dentry *dentry) {
    if (!dir || !dir->priv || !dentry) return -EINVAL;

    struct fat32_inode_info *info = (struct fat32_inode_info *)dir->priv;
    if (!info->is_dir) return -ENOTDIR;

    struct fat32_sb_info *sbi = info->sbi;
    const char *lookup_name = dentry->name;

    uint32_t found_cluster = 0;
    uint32_t found_size = 0;
    uint8_t  found_attr = 0;
    char *resolved_name = NULL;
    uint32_t dir_entry_cluster = 0;
    uint32_t dir_entry_offset = 0;

    int ret = fat32_find_entry(sbi, info->first_cluster, info->file_size,
                               lookup_name, NULL, &found_cluster,
                               &found_size, &found_attr, &resolved_name,
                               &dir_entry_cluster, &dir_entry_offset);
    if (ret < 0) return ret;

    int is_dir = (found_attr & ATTR_DIRECTORY) ? 1 : 0;

    /* Use the resolved name (LFN or 8.3) for the inode */
    const char *inode_name = resolved_name ? resolved_name : lookup_name;

    struct inode *child_inode = fat32_make_inode(sbi, inode_name,
                                                 found_cluster, found_size,
                                                 found_attr, is_dir, dentry);
    if (resolved_name) kfree(resolved_name);

    if (!child_inode) return -ENOMEM;

    /* Bug #20: Track parent directory entry position for file size updates */
    {
        struct fat32_inode_info *child_info = (struct fat32_inode_info *)child_inode->priv;
        if (child_info) {
            child_info->parent_cluster = dir_entry_cluster;
            child_info->dir_entry_offset = dir_entry_offset;
        }
    }

    /* For directories, compute the actual directory size */
    if (is_dir) {
        child_inode->size = fat32_get_dir_size(sbi, found_cluster);
        ((struct fat32_inode_info *)child_inode->priv)->file_size =
            (uint32_t)child_inode->size;
    }

    dentry->inode = child_inode;
    return 0;
}

/* ================================================================
 * VFS directory create / mkdir / rmdir callbacks
 * ================================================================ */

static int fat32_dir_create(struct inode *dir, const char *name, int flags) {
    if (!dir || !dir->priv || !name) return -EINVAL;

    struct fat32_inode_info *info = (struct fat32_inode_info *)dir->priv;
    if (!info->is_dir) return -ENOTDIR;

    struct fat32_sb_info *sbi = info->sbi;

    /* FIXED (v4.6.0): RPT-§10.5 — serialize directory mutation. */
    fat32_dir_lock_acq();

    /* Check if file already exists */
    uint32_t unused_cluster = 0;
    int ret = fat32_find_entry(sbi, info->first_cluster, info->file_size,
                               name, NULL, &unused_cluster, NULL, NULL, NULL,
                               NULL, NULL);
    if (ret == 0) {
        fat32_dir_lock_rel();
        return -EEXIST;
    }

    /*
     * FIXED (v4.15.1): P3-7 — a freshly created EMPTY file must have
     * first_cluster == 0.  The old code always allocated one cluster up
     * front, so every zero-byte file wasted a cluster and failed fsck.fat
     * ("size is 0 but cluster is not free/zero").  The first write path
     * (fat32_file_write) allocates the initial cluster on demand.
     */
    /* new_cluster stays 0: no cluster is allocated for an empty file. */

    /* Find a free slot in the directory */
    int entries_needed = fat32_entries_for_name(name);
    if (entries_needed < 1) {
        fat32_dir_lock_rel();
        return -ENAMETOOLONG;
    }
    uint32_t target_cluster, target_offset;
    ret = fat32_find_free_slot(sbi, info->first_cluster,
                               (uint32_t)entries_needed,
                               &target_cluster, &target_offset);
    if (ret < 0) {
        fat32_dir_lock_rel();
        return ret;
    }

    /* Write the LFN + 8.3 entry (first_cluster = 0: empty file) */
    uint8_t entry_attr = ATTR_ARCHIVE;
    ret = fat32_write_lfn(sbi, target_cluster, target_offset, name,
                          entry_attr, 0, 0);
    if (ret < 0) {
        fat32_dir_lock_rel();
        return ret;
    }

    (void)flags;
    fat32_dir_lock_rel();
    return 0;
}

static int fat32_dir_mkdir(struct inode *dir, const char *name) {
    if (!dir || !dir->priv || !name) return -EINVAL;

    struct fat32_inode_info *info = (struct fat32_inode_info *)dir->priv;
    if (!info->is_dir) return -ENOTDIR;

    struct fat32_sb_info *sbi = info->sbi;
    /* FIXED (v4.6.0): RPT-§10.5 — serialize directory mutation. */
    fat32_dir_lock_acq();
    int ret = fat32_mkdir(sbi, info->first_cluster, name);
    fat32_dir_lock_rel();
    return ret;
}

static int fat32_dir_rmdir(struct inode *dir, const char *name) {
    if (!dir || !dir->priv || !name) return -EINVAL;

    struct fat32_inode_info *info = (struct fat32_inode_info *)dir->priv;
    if (!info->is_dir) return -ENOTDIR;

    struct fat32_sb_info *sbi = info->sbi;
    /* FIXED (v4.6.0): RPT-§10.5 — serialize directory mutation. */
    fat32_dir_lock_acq();
    int ret = fat32_rmdir(sbi, info->first_cluster, name);
    fat32_dir_lock_rel();
    return ret;
}

static int fat32_dir_unlink(struct inode *dir, const char *name) {
    if (!dir || !dir->priv || !name) return -EINVAL;

    struct fat32_inode_info *info = (struct fat32_inode_info *)dir->priv;
    if (!info->is_dir) return -ENOTDIR;

    struct fat32_sb_info *sbi = info->sbi;

    /* FIXED (v4.6.0): RPT-§10.5 — serialize directory mutation. */
    fat32_dir_lock_acq();

    /* Find the entry, including the exact cluster+offset of its slot so the
     * delete cannot hit an unrelated entry that shares the same start
     * cluster (the old walk matched on first_cluster only). */
    uint32_t found_cluster = 0;
    uint8_t  found_attr = 0;
    uint32_t entry_cluster = 0;
    uint32_t entry_offset = 0;

    int ret = fat32_find_entry(sbi, info->first_cluster, info->file_size, name,
                               NULL, &found_cluster,
                               NULL, &found_attr, NULL,
                               &entry_cluster, &entry_offset);
    if (ret < 0) {
        fat32_dir_lock_rel();
        return ret;
    }

    /* Cannot unlink a directory */
    if (found_attr & ATTR_DIRECTORY) {
        fat32_dir_lock_rel();
        return -EISDIR;
    }

    uint32_t cluster_size = sbi->cluster_size;
    if (!fat32_cluster_ok(sbi, entry_cluster) ||
        entry_offset > cluster_size - sizeof(struct fat32_dir_entry)) {
        fat32_dir_lock_rel();
        return -EIO;
    }

    uint8_t *cluster_buf = (uint8_t *)kmalloc(cluster_size);
    if (!cluster_buf) {
        fat32_dir_lock_rel();
        return -ENOMEM;
    }
    if (read_cluster(sbi, entry_cluster, cluster_buf) < 0) {
        kfree(cluster_buf);
        fat32_dir_lock_rel();
        return -EIO;
    }

    struct fat32_dir_entry *de =
        (struct fat32_dir_entry *)(cluster_buf + entry_offset);
    if (de->name[0] == 0xE5 || de->attr == ATTR_LFN) {
        /* Slot changed under us — refuse rather than delete the wrong file. */
        kfree(cluster_buf);
        fat32_dir_lock_rel();
        return -EIO;
    }

    /* Clear the LFN entries immediately preceding this entry (same cluster). */
    {
        uint32_t idx = entry_offset / sizeof(struct fat32_dir_entry);
        for (int j = (int)idx - 1; j >= 0; j--) {
            uint8_t *lr = cluster_buf + (uint32_t)j * sizeof(struct fat32_dir_entry);
            if (lr[11] == ATTR_LFN) lr[0] = 0xE5;
            else break;
        }
    }

    de->name[0] = 0xE5;
    if (write_cluster(sbi, entry_cluster, cluster_buf) < 0) {
        kfree(cluster_buf);
        fat32_dir_lock_rel();
        return -EIO;
    }
    kfree(cluster_buf);

    /* FIXED (v4.15.1): P1-B — POSIX unlink-while-open: never return the
     * cluster chain to the FAT while an open descriptor still references the
     * file.  The old code freed it unconditionally, so the next create()
     * reused the clusters and the lingering fd's I/O crossed into the new
     * file (and its directory-entry size updates hit the deleted slot).
     * With a live open inode we only mark it unlinked; the chain is freed in
     * fat32_file_close() when the last open goes away.  An inode object that
     * exists but is closed is marked too (so a racing open fails with
     * ENOENT) and the chain can be freed right away. */
    {
        struct fat32_inode_info *live =
            fat32_live_find_slot(entry_cluster, entry_offset);
        if (live) {
            live->unlinked = 1;
            if (live->owner) live->owner->nlink = 0;
            if (live->open_refs > 0) {
                fat32_dir_lock_rel();
                return 0;
            }
        }
    }

    /* Free the data chain only after the directory entry is gone. */
    fat32_free_cluster_chain(sbi, found_cluster);

    fat32_dir_lock_rel();
    return 0;
}

/* ================================================================
 * VFS file operations tables
 * ================================================================ */

/* ================================================================
 * L2: directory enumeration (getdents)
 *
 * The FAT32 driver implemented lookup/create/unlink but left
 * `fat32_dir_ops.read` NULL, so `ls` on a mounted volume printed
 * "0 entries" even though `cat <file>` worked.  Directories are rendered
 * as the same ext2_dir_entry records ramfs uses (the layout
 * sys_getdents64 converts to linux_dirent64), with a byte-position
 * stream offset so repeated reads resume where they stopped.
 * ================================================================ */
static int fat32_emit_dirent(uint8_t *out, size_t *used, size_t count,
                             off_t *stream_pos, off_t offset,
                             const char *name, size_t name_len,
                             uint8_t file_type) {
    size_t rec_len = (8 + name_len + 3) & ~3UL;   /* 4-byte aligned */
    off_t start = *stream_pos;
    if (start < offset) {                         /* already consumed */
        *stream_pos = start + (off_t)rec_len;
        return 0;
    }
    if (*used + rec_len > count) return 1;        /* no room — do not consume */

    uint8_t *p = out + *used;
    p[0] = p[1] = p[2] = p[3] = 0;                /* d_ino (synthetic) */
    p[4] = (uint8_t)(rec_len & 0xFF);
    p[5] = (uint8_t)((rec_len >> 8) & 0xFF);
    p[6] = (uint8_t)(name_len & 0xFF);
    p[7] = file_type;                             /* EXT2_FT_* */
    memcpy(p + 8, name, name_len);
    *used += rec_len;
    *stream_pos = start + (off_t)rec_len;
    return 0;
}

static ssize_t fat32_dir_read(struct file *filp, void *buf, size_t count,
                              off_t *offset) {
    if (!filp || !filp->inode || !filp->inode->priv || !buf || !offset) return -1;

    struct fat32_inode_info *info = (struct fat32_inode_info *)filp->inode->priv;
    if (!info->is_dir) return -1;
    struct fat32_sb_info *sbi = info->sbi;
    /*
     * FIXED (v4.11.0): P2-36 — a buffer that cannot hold a single record is
     * EINVAL (getdents64 semantics), and "no room" must never be reported as
     * 0/EOF: user space would silently lose the rest of the directory.
     */
    if (count < 16) return -EINVAL;

    uint32_t cluster_size = sbi->cluster_size;
    uint32_t entries_per_cluster = cluster_size / sizeof(struct fat32_dir_entry);
    uint8_t *cluster_buf = (uint8_t *)kmalloc(cluster_size);
    if (!cluster_buf) return -1;

    uint8_t *out = (uint8_t *)buf;
    size_t used = 0;
    off_t stream_pos = 0;
    int stop = 0;
    int full = 0;       /* stopped because the caller buffer is too small */

    fat32_dir_lock_acq();

    /* "." and ".." (EXT2_FT_DIR = 2) */
    if (fat32_emit_dirent(out, &used, count, &stream_pos, *offset, ".", 1, 2)) {
        stop = 1;
        full = 1;
    }
    if (!stop &&
        fat32_emit_dirent(out, &used, count, &stream_pos, *offset, "..", 2, 2)) {
        stop = 1;
        full = 1;
    }

    struct fat32_lfn_entry lfn_buf[20];
    int lfn_count = 0;
    uint32_t cluster = info->first_cluster;
    uint32_t fat_steps = sbi->total_clusters + 2;

    while (!stop && fat32_cluster_ok(sbi, cluster) && fat_steps-- > 0) {
        if (read_cluster(sbi, cluster, cluster_buf) < 0) break;

        for (uint32_t i = 0; i < entries_per_cluster && !stop; i++) {
            uint8_t *raw = cluster_buf + i * sizeof(struct fat32_dir_entry);
            if (raw[0] == 0x00) { stop = 1; break; }      /* end of directory */
            if (raw[0] == 0xE5) { lfn_count = 0; continue; }  /* deleted */

            uint8_t attr = raw[11];
            if (attr == ATTR_LFN) {
                if (lfn_count < 20) {
                    memcpy(&lfn_buf[lfn_count], raw,
                           sizeof(struct fat32_lfn_entry));
                    lfn_count++;
                }
                continue;
            }

            struct fat32_dir_entry *de = (struct fat32_dir_entry *)raw;
            if (de->attr & ATTR_VOLUME_ID) { lfn_count = 0; continue; }

            char name[256];
            int nl = 0;
            if (lfn_count > 0) {
                /* An LFN block is only valid when every entry carries the
                 * checksum of the 8.3 entry that follows it (FAT spec). */
                uint8_t sum = fat32_checksum(de->name);
                int valid = 1;
                for (int k = 0; k < lfn_count; k++) {
                    if (lfn_buf[k].checksum != sum) { valid = 0; break; }
                }
                if (valid) nl = fat32_read_lfn(lfn_buf, lfn_count,
                                               name, (int)sizeof(name));
            }
            if (nl <= 0) nl = fat32_short_name_to_str(de->name, name);
            lfn_count = 0;
            if (nl <= 0) continue;

            /* "." / ".." were already emitted above */
            if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;

            uint8_t ftype = (attr & ATTR_DIRECTORY) ? 2 : 1;
            if (fat32_emit_dirent(out, &used, count, &stream_pos, *offset,
                                  name, (size_t)nl, ftype)) {
                stop = 1;
                full = 1;
            }
        }

        cluster = fat32_next_cluster(sbi, cluster);
    }

    kfree(cluster_buf);
    fat32_dir_lock_rel();
    *offset = stream_pos;
    if (used == 0) {
        /* Nothing emitted: a true end-of-directory stream returns 0; a buffer
         * too small for the next record returns -EINVAL so the caller never
         * mistakes "no room" for EOF. */
        return full ? -EINVAL : 0;
    }
    return (ssize_t)used;
}

/*
 * FIXED (v4.15.1): P1-B — container release for FAT32 inodes (mirrors what
 * the VFS generic fallback did, plus taking the inode out of the live
 * registry).  Called by vfs_iput() when the last reference is gone.
 */
static void fat32_release_inode(struct inode *inode) {
    if (!inode) return;
    if (inode->priv) {
        struct fat32_inode_info *info = (struct fat32_inode_info *)inode->priv;
        fat32_live_remove(info);
        kfree(info);
        inode->priv = NULL;
    }
    if (inode->symlink_target) kfree(inode->symlink_target);
    if (inode->name) kfree((void *)inode->name);
    if (inode->heap_allocated) kfree(inode);
}

static struct file_ops fat32_file_ops = {
    .open   = fat32_file_open,
    .read   = fat32_file_read,
    .write  = fat32_file_write,
    .close  = fat32_file_close,
    .truncate = fat32_file_truncate,   /* FIXED (v4.15.1): P1-H */
    .truncate_size = fat32_truncate_to, /* FIXED (v4.15.1): P2-9 */
    .chmod  = fat32_file_chmod,        /* FIXED (v4.15.1): P3-8 */
    .lookup = NULL,
    .create = NULL,
    .mkdir  = NULL,
    .rmdir  = NULL,
    .unlink = NULL,
    .release_inode = fat32_release_inode,
};

static struct file_ops fat32_dir_ops = {
    .open   = fat32_file_open,
    .read   = fat32_dir_read,     /* L2: directory enumeration (getdents) */
    .write  = NULL,
    .close  = fat32_file_close,
    .lookup = fat32_dir_lookup,
    .create = fat32_dir_create,
    .mkdir  = fat32_dir_mkdir,
    .rmdir  = fat32_dir_rmdir,
    .unlink = fat32_dir_unlink,
    .chmod  = fat32_file_chmod,        /* FIXED (v4.15.1): P3-8 */
    .release_inode = fat32_release_inode,
};

/* ================================================================
 * fat32_mount: Mount a FAT32 filesystem
 * ================================================================ */

struct super_block *fat32_mount(struct block_device *bdev) {
    if (!bdev) return NULL;

    log_printf(LOG_LEVEL_INFO, "fat32: mounting from '%s'\n", bdev->name);

    /* Allocate filesystem-private data */
    struct fat32_sb_info *sbi = (struct fat32_sb_info *)kmalloc(sizeof(*sbi));
    if (!sbi) return NULL;
    memset(sbi, 0, sizeof(*sbi));
    sbi->bdev = bdev;

    /* FIXED (v4.6.0): RPT-§10.5 — size the BPB buffer by the real device
     * sector size.  The old 512-byte buffer was overrun by a 4K-sector
     * device (the block layer read a whole 4096-byte sector into it). */
    uint8_t *boot_buf = (uint8_t *)kmalloc(bdev->block_size);
    if (!boot_buf) {
        kfree(sbi);
        return NULL;
    }

    if (read_sectors(bdev, 0, 1, boot_buf, bdev->block_size) < 0) {
        log_printf(LOG_LEVEL_ERR, "fat32: failed to read boot sector\n");
        goto fail;
    }

    struct fat32_boot_sector *bs = (struct fat32_boot_sector *)boot_buf;

    /* FIXED (v4.3.5): BUG-NEW-07 — Clearer message when fat32 probe fails. */
    if (bs->boot_signature_2 != 0xAA55) {
        log_printf(LOG_LEVEL_DEBUG,
                   "fat32: no filesystem found (boot_sig=0x%04x, expected 0xAA55)\n",
                   bs->boot_signature_2);
        log_printf(LOG_LEVEL_DEBUG,
                   "fat32: this is normal if the device is not FAT-formatted\n");
        goto fail;
    }

    /* ================================================================
     * FIXED (v4.6.0): RPT-§4.12/§10.5 — validate the whole BPB before any
     * of it can drive an allocation or a FAT index.
     *
     * The critical invariant is:
     *     total_clusters + 2  <=  sectors_per_fat * bytes_per_sector / 4
     * i.e. the FAT table really has an entry for every cluster the BPB
     * claims.  The old code allocated fat_cache from sectors_per_fat but
     * validated cluster numbers against total_clusters only, so a forged
     * (tiny sectors_per_fat, huge total_sectors) image turned any cluster
     * access into a wild 4-byte read/write past the cache.
     * ================================================================ */
    sbi->bytes_per_sector    = bs->bpb.bytes_per_sector;
    sbi->sectors_per_cluster = bs->bpb.sectors_per_cluster;
    sbi->reserved_sectors    = bs->bpb.reserved_sectors;
    sbi->num_fats            = bs->bpb.num_fats;
    sbi->sectors_per_fat     = bs->ebr.sectors_per_fat;
    sbi->root_cluster        = bs->ebr.root_cluster;
    /* M6: FSInfo sits inside the reserved area (usually sector 1).  Ignore
     * a value outside it: a bogus hint must not make us write over the FAT
     * or the boot sector. */
    {
        uint16_t fsi = bs->ebr.fsinfo_sector;
        if (fsi >= 1 && fsi < bs->bpb.reserved_sectors) {
            sbi->fsinfo_sector = fsi;
        } else {
            sbi->fsinfo_sector = 0;
        }
    }

    uint32_t bps = sbi->bytes_per_sector;
    uint32_t spc = sbi->sectors_per_cluster;
    uint64_t total_sectors = bs->bpb.total_sectors_32;
    if (total_sectors == 0) total_sectors = bs->bpb.total_sectors_16;

    /* A sector size other than the device's own logical sector cannot be
     * addressed by this driver; reject explicitly (safe side) instead of
     * mixing two sector units. */
    if (bps != bdev->block_size) {
        log_printf(LOG_LEVEL_ERR,
                   "fat32: BPB bytes_per_sector=%u differs from device sector %u\n",
                   bps, bdev->block_size);
        goto fail;
    }
    if (bps < 512 || bps > 4096 || (bps & (bps - 1)) != 0) {
        log_printf(LOG_LEVEL_ERR, "fat32: unsupported bytes_per_sector %u\n", bps);
        goto fail;
    }
    /* sectors_per_cluster must be a power of two, and one cluster must be
     * representable without overflow (FAT32 allows 512B..64KB clusters). */
    if (spc == 0 || (spc & (spc - 1)) != 0 || spc > 128) {
        log_printf(LOG_LEVEL_ERR, "fat32: invalid sectors_per_cluster %u\n", spc);
        goto fail;
    }
    if ((uint64_t)spc * bps > 65536) {
        log_printf(LOG_LEVEL_ERR, "fat32: cluster size %llu too large\n",
                   (unsigned long long)((uint64_t)spc * bps));
        goto fail;
    }
    if (sbi->num_fats == 0 || sbi->num_fats > 4) {
        log_printf(LOG_LEVEL_ERR, "fat32: invalid num_fats %u\n", sbi->num_fats);
        goto fail;
    }
    if (sbi->reserved_sectors == 0 || sbi->sectors_per_fat == 0) {
        log_printf(LOG_LEVEL_ERR,
                   "fat32: invalid layout (reserved=%u sectors_per_fat=%u)\n",
                   sbi->reserved_sectors, sbi->sectors_per_fat);
        goto fail;
    }
    if (total_sectors == 0 || total_sectors > bdev->total_sectors) {
        log_printf(LOG_LEVEL_ERR,
                   "fat32: total_sectors=%llu beyond device capacity %llu\n",
                   (unsigned long long)total_sectors,
                   (unsigned long long)bdev->total_sectors);
        goto fail;
    }

    /* FAT area + data area must fit inside the declared volume. */
    uint64_t fat_start64 = sbi->reserved_sectors;
    uint64_t fats_bytes_sectors = (uint64_t)sbi->num_fats * sbi->sectors_per_fat;
    uint64_t data_start64 = fat_start64 + fats_bytes_sectors;
    if (data_start64 >= total_sectors) {
        log_printf(LOG_LEVEL_ERR,
                   "fat32: data_start (%llu) >= total_sectors (%llu)\n",
                   (unsigned long long)data_start64,
                   (unsigned long long)total_sectors);
        goto fail;
    }
    uint64_t data_sectors = total_sectors - data_start64;
    uint64_t total_clusters64 = data_sectors / spc;
    if (total_clusters64 == 0 || total_clusters64 > UINT32_MAX) {
        log_printf(LOG_LEVEL_ERR, "fat32: invalid cluster count %llu\n",
                   (unsigned long long)total_clusters64);
        goto fail;
    }
    sbi->fat_start  = (uint32_t)fat_start64;
    sbi->data_start = (uint32_t)data_start64;
    sbi->cluster_size = bps * spc;
    sbi->total_clusters = (uint32_t)total_clusters64;

    /* FAT capacity: number of 32-bit entries the on-disk FAT really holds. */
    uint64_t fat_bytes = (uint64_t)sbi->sectors_per_fat * bps;
    uint64_t fat_entries64 = fat_bytes / 4;
    if (fat_entries64 > UINT32_MAX || fat_entries64 < 3) {
        log_printf(LOG_LEVEL_ERR, "fat32: FAT too small (%llu entries)\n",
                   (unsigned long long)fat_entries64);
        goto fail;
    }
    if (total_clusters64 + 2 > fat_entries64) {
        log_printf(LOG_LEVEL_ERR,
                   "fat32: FAT covers %llu clusters but BPB claims %llu (+2)\n",
                   (unsigned long long)fat_entries64,
                   (unsigned long long)total_clusters64);
        goto fail;
    }
    sbi->fat_entries = (uint32_t)fat_entries64;

    /* Root directory: must be an addressable cluster. */
    if (!fat32_cluster_ok(sbi, sbi->root_cluster)) {
        log_printf(LOG_LEVEL_ERR, "fat32: invalid root_cluster %u\n",
                   sbi->root_cluster);
        goto fail;
    }

    kfree(boot_buf);
    boot_buf = NULL;

    log_printf(LOG_LEVEL_INFO,
               "fat32: BPB parsed (bps=%u, spc=%u, reserved=%u, fats=%u, "
               "spf=%u, root_cluster=%u, total_clusters=%u, fat_entries=%u)\n",
               sbi->bytes_per_sector, sbi->sectors_per_cluster,
               sbi->reserved_sectors, sbi->num_fats, sbi->sectors_per_fat,
               sbi->root_cluster, sbi->total_clusters, sbi->fat_entries);

    /* Optionally cache the FAT into memory.  Only do so for reasonably sized
     * FATs; the per-sector fallback in fat32_get_cluster() is fully bounded
     * by the same geometry checks, so a large volume simply runs uncached. */
    /* FIXED (v4.2.7): BUG-FAT32-OVERFLOW — use uint64_t for the
     * multiplication to avoid overflow on volumes >2TB where
     * sectors_per_fat * bytes_per_sector can exceed 4 GiB. */
    if (fat_bytes <= (uint64_t)(16u << 20)) {
        sbi->fat_cache = (uint32_t *)kmalloc((size_t)fat_bytes);
        if (sbi->fat_cache) {
            uint8_t *fat_buf = (uint8_t *)sbi->fat_cache;
            for (uint32_t i = 0; i < sbi->sectors_per_fat; i++) {
                if (read_sectors(bdev, sbi->fat_start + i, 1,
                                 fat_buf + (size_t)i * bps, bps) < 0) {
                    log_printf(LOG_LEVEL_WARN,
                               "fat32: failed to cache FAT at sector %u\n",
                               (uint32_t)(sbi->fat_start + i));
                    kfree(sbi->fat_cache);
                    sbi->fat_cache = NULL;
                    break;
                }
            }
            if (sbi->fat_cache)
                log_printf(LOG_LEVEL_INFO, "fat32: FAT cached (%llu bytes)\n",
                           (unsigned long long)fat_bytes);
        }
    }

    /* Create the root inode */
    {
        struct inode *root_inode = fat32_make_inode(sbi, "/", sbi->root_cluster,
                                                     0, ATTR_DIRECTORY, 1, NULL);
        if (!root_inode) {
            log_printf(LOG_LEVEL_ERR, "fat32: failed to create root inode\n");
            goto fail;
        }

        /* Compute root directory size */
        uint64_t root_size = fat32_get_dir_size(sbi, sbi->root_cluster);
        if (root_size == 0) {
            /* FIXED (v4.6.0): RPT-§4.12 — an unreadable root chain means the
             * FAT/geometry is inconsistent; do not mount a broken volume. */
            log_printf(LOG_LEVEL_ERR, "fat32: root directory chain unreadable\n");
            /* FIXED (v4.11.0): P1-17 — drop the creator reference through the
             * inode protocol instead of freeing priv+inode by hand: make_inode
             * also kmalloc()s inode->name, which the old code leaked on every
             * failed mount. */
            vfs_iput(root_inode);
            goto fail;
        }
        root_inode->size = (size_t)root_size;
        ((struct fat32_inode_info *)root_inode->priv)->file_size = (uint32_t)root_size;

        /* Create the super_block */
        struct super_block *sb = (struct super_block *)kmalloc(sizeof(*sb));
        if (!sb) {
            /* FIXED (v4.11.0): P1-17 — same complete release as above. */
            vfs_iput(root_inode);
            goto fail;
        }
        memset(sb, 0, sizeof(*sb));
        sb->fs_name = "fat32";
        sb->root    = root_inode;
        sb->sb_data = sbi;

        log_printf(LOG_LEVEL_INFO, "fat32: mounted successfully\n");
        return sb;
    }

fail:
    kfree(boot_buf);
    if (sbi->fat_cache) kfree(sbi->fat_cache);
    kfree(sbi);
    return NULL;
}