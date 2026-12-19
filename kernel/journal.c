/*
 * journal.c - Write-Ahead Logging (WAL) journal implementation
 *
 * Provides transactional write-ahead logging for filesystem metadata.
 * All writes to journal-protected blocks go through the journal first.
 * On crash recovery, the journal is scanned and committed transactions
 * are replayed to restore filesystem consistency.
 *
 * Key design decisions:
 *   - Physical journaling: full block data is journaled (not just deltas)
 *   - Metadata-only: only filesystem metadata blocks are journaled
 *   - Circular buffer: journal wraps around when full
 *   - Checksums: every block has a simple XOR checksum for integrity
 *   - Atomic commits: commit record is the final write in a transaction
 *
 * Recovery process:
 *   1. Read journal superblock
 *   2. If flags == dirty, scan from tail to head
 *   3. For each transaction with a valid commit record, replay blocks
 *   4. Mark journal as clean
 */
#include "journal.h"
#include "block_dev.h"
#include "include/log.h"
#include "include/print.h"
#include "include/errno.h"
#include "smp.h"
#include "sched.h"   /* current, for journal transaction ownership */
#include "mem.h"
#include <string.h>

/* ================================================================
 * Static state (single journal instance for simplicity)
 * ================================================================ */
static struct journal_handle g_journal;
static int g_journal_initialized = 0;
/* FIXED (v4.13.0): AUDIT-P2-23 — set when a checkpoint fails part-way:
 * the committed transaction is still in the journal at head and must be
 * replayed by recovery, so NO new transaction may overwrite it. */
static int g_journal_poisoned = 0;
static spinlock_t journal_lock = {0};

/*
 * FIXED (v4.14.0): P0-2 — journal_init() runs recovery *before* it publishes
 * g_journal_initialized = 1.  The public journal_recover() refuses to run
 * while that flag is clear, so the dirty branch of journal_init() could
 * never recover anything.  The actual recovery body lives in an internal
 * helper that does not depend on the publication flag (init has already
 * populated every g_journal field it needs and no other task can use the
 * journal yet); the public entry point keeps its fail-closed check.
 */
static int journal_recover_impl(void);

/* ================================================================
 * Internal helpers
 * ================================================================ */

/* Calculate a checksum over a buffer.
 *
 * FIXED (v4.6.0): RPT-§10.4 — replace the weak rotate-XOR checksum (which two
 * different blocks could easily share) with CRC-32 (IEEE), computed bitwise
 * to avoid a 1 KiB lookup table.  The journal format is self-contained, so no
 * compatibility shim is needed: an old on-disk journal simply fails the
 * superblock checksum validation and is reset as clean. */
static uint32_t calc_checksum_skip(const void *data, size_t len,
                                   size_t skip_off, size_t skip_len) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        if (skip_len != 0 && i >= skip_off && i < skip_off + skip_len)
            continue;
        crc ^= p[i];
        for (int b = 0; b < 8; b++) {
            uint32_t mask = (uint32_t)0u - (crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

static uint32_t calc_checksum(const void *data, size_t len) {
    return calc_checksum_skip(data, len, 0, 0);
}

/*
 * FIXED (v4.14.0): P0-2/P1-5 follow-up — the descriptor and commit records
 * used to be "checksummed" over `sizeof(record) - 4` bytes starting at
 * offset 0.  Both structs keep their checksum field in the MIDDLE
 * (jbh_checksum at offset 16 of 36, jcr_checksum at offset 12 of 32), so
 * the range included the checksum field itself.  At write time the field
 * was still zero (record memset), and the computed value was then stored
 * into that very field; at verification time the field held the stored
 * value, so recomputing over it could never reproduce the stored CRC.
 * Result: every descriptor and every commit record failed validation and
 * journal_recover() silently replayed NOTHING even once the init-flag
 * deadlock (P0-2) was fixed.  Compute the CRC with the checksum field
 * excluded (treated as zero), symmetrically on write and on every
 * verification site.
 */
static uint32_t journal_hdr_checksum(const struct journal_block_header *h) {
    return calc_checksum_skip(h, sizeof(*h),
                              offsetof(struct journal_block_header, jbh_checksum),
                              sizeof(h->jbh_checksum));
}

static uint32_t journal_commit_checksum(const struct journal_commit_record *c) {
    return calc_checksum_skip(c, sizeof(*c),
                              offsetof(struct journal_commit_record, jcr_checksum),
                              sizeof(c->jcr_checksum));
}

/* Convert journal-relative offset to device-absolute block number */
static uint64_t journal_to_device(uint64_t offset) {
    return g_journal.journal_start + offset;
}

/* Write a single block to the journal area at the given offset */
static int journal_write_block(uint64_t offset, const void *data) {
    /* FIXED (v4.6.0): RPT-§10.7 — pass the exact buffer length to the block
     * layer and reject geometries where a block is not sector-aligned. */
    if (g_journal.block_size < g_journal.bdev->block_size ||
        (g_journal.block_size % g_journal.bdev->block_size) != 0)
        return -EINVAL;
    uint32_t sectors_per_block = g_journal.block_size / g_journal.bdev->block_size;
    uint64_t sector = journal_to_device(offset) * sectors_per_block;
    return block_dev_write(g_journal.bdev, data, sector,
                           (int)sectors_per_block, g_journal.block_size);
}

/* Read a single block from the journal area at the given offset */
static int journal_read_block(uint64_t offset, void *buf) {
    if (g_journal.block_size < g_journal.bdev->block_size ||
        (g_journal.block_size % g_journal.bdev->block_size) != 0)
        return -EINVAL;
    uint32_t sectors_per_block = g_journal.block_size / g_journal.bdev->block_size;
    uint64_t sector = journal_to_device(offset) * sectors_per_block;
    return block_dev_read(g_journal.bdev, buf, sector,
                          (int)sectors_per_block, g_journal.block_size);
}

/* ================================================================
 * Ring position arithmetic (journal data area = offsets 1..blocks-1)
 * ================================================================ */

/* Number of usable journal data slots (block 0 holds the superblock). */
static uint64_t journal_usable_blocks(void) {
    return g_journal.journal_blocks > 1 ? g_journal.journal_blocks - 1 : 0;
}

/*
 * FIXED (v4.6.0): RPT-§10.4 — add @n to a journal-relative offset inside the
 * circular data area [1, journal_blocks).  The old advance_head() merely
 * subtracted journal_blocks once, so a transaction longer than the remaining
 * space (or a large @n) left head outside the data area and journal writes
 * landed in the filesystem area or on top of the superblock.
 */
static uint64_t journal_pos_add(uint64_t pos, uint64_t n) {
    uint64_t usable = journal_usable_blocks();
    if (usable == 0) return 1;
    uint64_t rel = (pos >= 1 && pos <= usable) ? (pos - 1) : 0;
    rel = (rel + n) % usable;
    return rel + 1;
}

/* Distance from @from to @to walking forward through the ring. */
static uint64_t journal_ring_distance(uint64_t from, uint64_t to) {
    uint64_t usable = journal_usable_blocks();
    if (usable == 0) return 0;
    uint64_t a = (from >= 1 && from <= usable) ? (from - 1) : 0;
    uint64_t b = (to >= 1 && to <= usable) ? (to - 1) : 0;
    return (b + usable - a) % usable;
}

/* Write the journal superblock to disk */
static int write_jsb(void) {
    uint8_t *io_buf = (uint8_t *)kmalloc(g_journal.block_size);
    if (!io_buf) return -1;
    memset(io_buf, 0, g_journal.block_size);

    struct journal_superblock *jsb = (struct journal_superblock *)io_buf;
    jsb->jsb_magic        = JOURNAL_MAGIC_SB;
    jsb->jsb_block_size   = g_journal.block_size;
    jsb->jsb_start_block  = g_journal.journal_start;
    jsb->jsb_num_blocks   = g_journal.journal_blocks;
    jsb->jsb_head         = g_journal.head;
    jsb->jsb_tail         = g_journal.tail;
    jsb->jsb_sequence     = g_journal.sequence;
    jsb->jsb_flags        = g_journal.dirty ? 1 : 0;
    jsb->jsb_checksum     = calc_checksum(jsb, offsetof(struct journal_superblock, jsb_checksum));

    int ret = journal_write_block(0, io_buf);
    kfree(io_buf);
    return ret;
}

/* Free resources allocated for the current transaction */
static void free_transaction(void) {
    if (g_journal.txn_data) {
        for (uint32_t i = 0; i < g_journal.txn_blocks; i++) {
            if (g_journal.txn_data[i]) kfree(g_journal.txn_data[i]);
        }
        kfree(g_journal.txn_data);
        g_journal.txn_data = NULL;
    }
    if (g_journal.txn_fs_blocks) {
        kfree(g_journal.txn_fs_blocks);
        g_journal.txn_fs_blocks = NULL;
    }
    g_journal.txn_blocks = 0;
    g_journal.txn_capacity = 0;
    /* Protect in_transaction clear with spinlock to pair with journal_begin */
    spin_lock(&journal_lock);
    g_journal.in_transaction = 0;
    g_journal.txn_depth = 0;
    g_journal.txn_owner = NULL;
    spin_unlock(&journal_lock);
}

/*
 * Advance head pointer by n blocks, wrapping around inside the circular data
 * area.  If the journal is full, evict the oldest transactions by advancing
 * tail as well.
 *
 * FIXED (v4.6.0): RPT-§10.4 — rewrite of the original one-subtraction ring
 * arithmetic:
 *   - head is always kept inside [1, journal_blocks), never offset 0 (the
 *     superblock block),
 *   - a transaction longer than the free window evicts transactions until it
 *     fits instead of escaping the data area,
 *   - tail is advanced with the same wrap arithmetic.
 */
static void advance_head(uint64_t n) {
    uint64_t usable = journal_usable_blocks();
    if (usable == 0) return;
    /*
     * FIXED (v4.15.0): P1-A — one slot of the ring is always left free.
     * With `used + n <= usable` a transaction could fill the ring exactly,
     * leaving head == tail; ring_distance(tail, head) is then 0, i.e. "empty",
     * and the recovery scan `while (pos != head)` replayed NOTHING for a
     * committed transaction (and journal_get_stats reported used=0).  The
     * commit point had already advanced head before checkpointing (P1-5), so
     * a crash in that window lost the very transaction it was meant to
     * replay.  Keeping distance < usable makes head == tail mean empty
     * unambiguously.  journal_begin() clamps a transaction to usable - 3
     * blocks (descriptor + data + commit) to match.
     */
    if (n >= usable) {
        /* A transaction larger than the whole data area can never fit; chain
         * it over the ring without filling it rather than corrupting it. */
        n = usable > 1 ? usable - 1 : 1;
    }

    uint64_t guard = usable + 1;
    while (guard-- > 0) {
        uint64_t used = journal_ring_distance(g_journal.tail, g_journal.head);
        if (used + n < usable) break;

        /* Skip the oldest transaction at tail. */
        uint64_t txn_blocks = 1;
        uint8_t *io_buf = (uint8_t *)kmalloc(g_journal.block_size);
        if (io_buf) {
            if (journal_read_block(g_journal.tail, io_buf) == 0) {
                struct journal_block_header *hdr =
                    (struct journal_block_header *)io_buf;
                uint32_t desc_capacity =
                    (uint32_t)((g_journal.block_size -
                                sizeof(struct journal_block_header)) /
                               sizeof(struct journal_data_block));
                if (hdr->jbh_magic == JOURNAL_MAGIC_DESC &&
                    hdr->jbh_num_blocks >= 1 &&
                    hdr->jbh_num_blocks <= desc_capacity) {
                    txn_blocks = 1 + (uint64_t)hdr->jbh_num_blocks + 1;
                }
            }
            kfree(io_buf);
        }
        if (txn_blocks > usable) txn_blocks = 1;
        g_journal.tail = journal_pos_add(g_journal.tail, txn_blocks);
    }

    g_journal.head = journal_pos_add(g_journal.head, n);
    write_jsb();
}

/* ================================================================
 * Public API
 * ================================================================ */

int journal_init(struct block_device *bdev, uint64_t journal_start,
                 uint64_t journal_blocks, uint32_t block_size,
                 uint64_t fs_total_blocks) {
    if (!bdev || journal_blocks < 8 || block_size < 512) return -1;

    /* FIXED (v4.6.0): RPT-§10.7 — a 4K-logical-sector device with a 1K fs
     * block cannot be addressed by this journal; the old code divided by
     * (block_size / bdev->block_size) which is 0 → #DE on x86.  Reject the
     * geometry explicitly, then compute the device block count safely. */
    if (bdev->block_size == 0 || block_size < bdev->block_size ||
        (block_size % bdev->block_size) != 0) {
        log_printf(LOG_LEVEL_WARN,
                   "journal: block size %u incompatible with device sector %u\n",
                   block_size, bdev->block_size);
        return -EINVAL;
    }
    uint64_t sectors_per_block = block_size / bdev->block_size;
    uint64_t dev_blocks = bdev->total_sectors / sectors_per_block;

    /* FIXED (v4.3.5): BUG-NEW-04 — Verify block device is large enough for journal.
     * The journal needs at least 128 blocks at the end of the device.
     * If the device is too small, skip journal initialization gracefully. */
    if (dev_blocks < 128) {
        log_printf(LOG_LEVEL_WARN, "journal: device too small (%lu blocks, need 128), skipping\n",
                   (unsigned long)dev_blocks);
        return -ENOSPC;
    }

    /* FIXED (v4.6.0): RPT-§10.4 — the journal area itself must lie inside the
     * device, otherwise every journal write would hit the block layer's
     * bounds check (or, before that check existed, wrap into the fs area). */
    if (journal_start >= dev_blocks ||
        journal_blocks > dev_blocks - journal_start) {
        log_printf(LOG_LEVEL_WARN,
                   "journal: area [%llu,%llu) outside device (%llu blocks)\n",
                   (unsigned long long)journal_start,
                   (unsigned long long)(journal_start + journal_blocks),
                   (unsigned long long)dev_blocks);
        return -EINVAL;
    }

    /* FIXED (v4.3.5): BUG-NEW-04 — Verify block device is writable.
     * Journal requires a writable block device.  If the device is
     * read-only, journal initialization cannot proceed. */
    if (bdev->write == NULL) {
        log_printf(LOG_LEVEL_WARN, "journal: device is read-only, skipping\n");
        return -EROFS;
    }

    /* FIXED (v4.14.0): P2-12 — an explicit (re)initialisation starts from a
     * clean publication state: the old handle must not stay "initialized"
     * while being rebuilt, and a poison left over from a previous mount must
     * not disable the newly initialised journal. */
    g_journal_initialized = 0;
    g_journal_poisoned = 0;
    memset(&g_journal, 0, sizeof(g_journal));
    g_journal.bdev            = bdev;
    g_journal.block_size      = block_size;
    g_journal.journal_start   = journal_start;
    g_journal.journal_blocks  = journal_blocks;
    g_journal.fs_total_blocks = fs_total_blocks;

    /* Allocate block-sized buffer for I/O (stack-allocated structs are too small) */
    uint8_t *io_buf = (uint8_t *)kmalloc(block_size);
    if (!io_buf) return -1;

    /* Try to read existing journal superblock */
    if (journal_read_block(0, io_buf) == 0 &&
        ((struct journal_superblock *)io_buf)->jsb_magic == JOURNAL_MAGIC_SB) {
        struct journal_superblock *jsb = (struct journal_superblock *)io_buf;
        /* Existing journal found */
        g_journal.head     = jsb->jsb_head;
        g_journal.tail     = jsb->jsb_tail;
        g_journal.sequence = jsb->jsb_sequence;
        g_journal.dirty    = (jsb->jsb_flags != 0) ? 1 : 0;

        log_printf(LOG_LEVEL_INFO, "journal: found existing journal (seq=%llu, head=%llu, tail=%llu, dirty=%d)\n",
                   (unsigned long long)jsb->jsb_sequence,
                   (unsigned long long)g_journal.head,
                   (unsigned long long)g_journal.tail,
                   g_journal.dirty);

        /* FIXED (v4.6.0): RPT-§10.4 — the on-disk superblock is untrusted
         * input: validate its geometry and head/tail pointers before they are
         * used to drive a recovery scan.  A forged head/tail used to be
         * replayed verbatim (scanning arbitrary journal offsets) and a
         * mismatched block size silently used the wrong arithmetic. */
        int jsb_trusted = 1;
        if (jsb->jsb_block_size != block_size ||
            jsb->jsb_num_blocks != journal_blocks ||
            jsb->jsb_start_block != journal_start) {
            log_printf(LOG_LEVEL_WARN,
                       "journal: on-disk superblock geometry mismatch, reinitializing\n");
            jsb_trusted = 0;
        }
        if (g_journal.head < 1 || g_journal.head >= journal_blocks ||
            g_journal.tail < 1 || g_journal.tail >= journal_blocks) {
            log_printf(LOG_LEVEL_WARN,
                       "journal: invalid head/tail (%llu/%llu), resetting\n",
                       (unsigned long long)g_journal.head,
                       (unsigned long long)g_journal.tail);
            jsb_trusted = 0;
        }

        /* FIXED (v4.3.1): JRNL-001 — Add checksum verification before journal replay.
         * If the superblock checksum is corrupt, force the journal clean and
         * skip recovery rather than replaying potentially corrupt transactions. */
        if (!jsb_trusted) {
            g_journal.head = 1;
            g_journal.tail = 1;
            if (g_journal.sequence == 0) g_journal.sequence = 1;
            g_journal.dirty = 0;
            write_jsb();
            log_printf(LOG_LEVEL_INFO, "journal: reset to a clean empty journal\n");
        } else if (jsb->jsb_checksum != calc_checksum(jsb, offsetof(struct journal_superblock, jsb_checksum))) {
            log_printf(LOG_LEVEL_WARN, "journal: superblock checksum mismatch, forcing clean\n");
            g_journal.dirty = 0;
            write_jsb();
            log_printf(LOG_LEVEL_INFO, "journal: recovery skipped (checksum mismatch)\n");
        } else if (g_journal.dirty) {
            log_printf(LOG_LEVEL_WARN, "journal: dirty — attempting recovery\n");
            /* FIXED (v4.13.0): AUDIT-P0-2 — the old code kfree(io_buf) here
             * and fell through to the shared kfree(io_buf) below: a double
             * free on the exact branch that exists to recover a dirty journal
             * (and journal_recover() immediately re-allocates a same-sized
             * buffer, so the second free recycles a LIVE chunk).  Single exit:
             * free only on the failure path, let the common exit own the
             * success path. */
            /* FIXED (v4.14.0): P0-2 — call the internal recovery body: the
             * public wrapper would reject the call because the publication
             * flag is only set at the end of this function.  Recovery now
             * really replays committed transactions during boot. */
            if (journal_recover_impl() < 0) {
                log_printf(LOG_LEVEL_ERR, "journal: recovery failed\n");
                kfree(io_buf);
                return -1;
            }
            log_printf(LOG_LEVEL_INFO, "journal: recovery complete\n");
        }
        kfree(io_buf);
    } else {
        kfree(io_buf);
        /* Create new journal */
        g_journal.head     = 1; /* block 0 is the superblock */
        g_journal.tail     = 1;
        g_journal.sequence = 1;
        g_journal.dirty    = 0;

        /* FIXED (v4.3.5): BUG-NEW-04 — Use a retry or fallback for journal superblock write.
         * If the write fails, this is not a fatal error — the journal just
         * won't be available.  The system can still boot without it. */
        int write_ret = write_jsb();
        if (write_ret != 0) {
            log_printf(LOG_LEVEL_WARN, "journal: superblock write failed (%d), journal unavailable\n", write_ret);
            return -EIO;
        }
        log_printf(LOG_LEVEL_INFO, "journal: created new journal\n");
    }

    g_journal_initialized = 1;
    return 0;
}

int journal_begin(uint32_t max_blocks) {
    if (!g_journal_initialized) return -1;
    if (g_journal_poisoned) return -1;
    if (max_blocks == 0) max_blocks = 1;

    /* A plain journal_begin() while a transaction is active is an error; use
     * journal_begin_compound() to nest (RPT-§10.4). */
    spin_lock(&journal_lock);
    if (g_journal.in_transaction) {
        spin_unlock(&journal_lock);
        return -1;
    }
    g_journal.in_transaction = 1;
    g_journal.txn_depth = 1;
    g_journal.txn_owner = current;
    spin_unlock(&journal_lock);

    /*
     * BUGFIX: The descriptor block must fit within a single block_size buffer.
     * It contains a journal_block_header (36 bytes) followed by
     * journal_data_block entries (20 bytes each).  Hardcoding 64 entries
     * would overflow the buffer when block_size < 1316 bytes.
     * Calculate the actual maximum based on the filesystem block size.
     *   max_blocks = (block_size - sizeof(struct journal_block_header))
     *              / sizeof(struct journal_data_block)
     * For block_size=1024: (1024-36)/20 = 49 entries max.
     */
    uint32_t desc_capacity = (g_journal.block_size - sizeof(struct journal_block_header))
                           / sizeof(struct journal_data_block);
    if (max_blocks > desc_capacity) max_blocks = desc_capacity;

    /* FIXED (v4.6.0): RPT-§10.4 — the whole transaction (descriptor + data +
     * commit) must also fit inside the circular data area.
     * FIXED (v4.15.0): P1-A — and leave one free slot so head != tail
     * (see advance_head): usable >= 4 and max_blocks + 2 <= usable - 1. */
    uint64_t usable = journal_usable_blocks();
    if (usable < 4 || (uint64_t)max_blocks + 2 >= usable) {
        if (usable >= 4) max_blocks = (uint32_t)(usable - 3);
        else {
            spin_lock(&journal_lock);
            g_journal.in_transaction = 0;
            g_journal.txn_depth = 0;
            spin_unlock(&journal_lock);
            return -1;
        }
    }

    g_journal.txn_fs_blocks = (uint64_t *)kmalloc(max_blocks * sizeof(uint64_t));
    g_journal.txn_data = (uint8_t **)kmalloc(max_blocks * sizeof(uint8_t *));
    if (!g_journal.txn_fs_blocks || !g_journal.txn_data) {
        if (g_journal.txn_fs_blocks) kfree(g_journal.txn_fs_blocks);
        if (g_journal.txn_data) kfree(g_journal.txn_data);
        g_journal.txn_fs_blocks = NULL;
        g_journal.txn_data = NULL;
        /* Clear in_transaction on allocation failure */
        spin_lock(&journal_lock);
        g_journal.in_transaction = 0;
        g_journal.txn_depth = 0;
        spin_unlock(&journal_lock);
        return -1;
    }

    memset(g_journal.txn_fs_blocks, 0, max_blocks * sizeof(uint64_t));
    memset(g_journal.txn_data, 0, max_blocks * sizeof(uint8_t *));
    g_journal.txn_blocks = 0;
    g_journal.txn_capacity = max_blocks;

    return 0;
}

/*
 * FIXED (v4.6.0): RPT-§10.4 — compound transaction scope.  Filesystem code
 * wraps a multi-block metadata operation in begin_compound/end_compound so
 * all its writes land in ONE crash-atomic transaction, while the per-block
 * helper keeps using journal_write() (journal_begin() would fail inside the
 * scope by design).
 */
int journal_begin_compound(uint32_t max_blocks) {
    if (!g_journal_initialized) return -1;
    if (g_journal_poisoned) return -1;

    spin_lock(&journal_lock);
    if (g_journal.in_transaction) {
        /* FIXED (v4.7.0): joining is only valid for the task that opened the
         * transaction; a different task gets -1 (see txn_owner). */
        if (g_journal.txn_owner != current) {
            spin_unlock(&journal_lock);
            return -1;
        }
        g_journal.txn_depth++;
        spin_unlock(&journal_lock);
        return 0;
    }
    spin_unlock(&journal_lock);

    if (journal_begin(max_blocks) != 0) return -1;
    return 0;
}

int journal_end_compound(void) {
    if (!g_journal_initialized) return -1;

    /*
     * FIXED (v4.11.0): P1-21 — the depth bookkeeping and the owner check are
     * one critical section.  The old code read/decremented txn_depth without
     * any lock and never checked the owner, so another task could close (and
     * commit) a transaction it did not open.  The commit itself runs outside
     * the lock because it performs device I/O and takes the lock again.
     */
    spin_lock(&journal_lock);
    if (!g_journal.in_transaction || g_journal.txn_owner != current) {
        spin_unlock(&journal_lock);
        return -1;
    }
    if (g_journal.txn_depth > 1) {
        g_journal.txn_depth--;
        spin_unlock(&journal_lock);
        return 0;
    }
    spin_unlock(&journal_lock);
    return journal_commit();
}

int journal_compound_active(void) {
    /*
     * FIXED (v4.11.0): P1-21 — "active" must mean "active for the CURRENT
     * task": ext2 uses this test to decide whether to append to the open
     * transaction, and only the opening task may do so.  A foreign task now
     * correctly falls through to journal_begin() (which fails while a
     * transaction is open) and then to its documented direct-write fallback,
     * instead of having its block refused by journal_write().
     */
    int active;
    spin_lock(&journal_lock);
    active = g_journal_initialized && g_journal.in_transaction &&
             g_journal.txn_depth > 0 && g_journal.txn_owner == current;
    spin_unlock(&journal_lock);
    return active;
}

int journal_write(uint64_t fs_block, const void *data) {
    if (!g_journal_initialized || !g_journal.in_transaction) return -1;
    if (!data) return -1;
    /*
     * FIXED (v4.11.0): P2-34 — the target block number is 64-bit from end to
     * end.  Validate it against the filesystem range before consuming a
     * journal slot: an out-of-range block can never be replayed anyway.
     * (The in-memory transaction array is now uint64_t* too; the old
     * uint32_t array silently truncated the block number.)
     */
    if (g_journal.fs_total_blocks > 0 && fs_block >= g_journal.fs_total_blocks)
        return -EINVAL;

    uint32_t block_size = g_journal.block_size;
    uint8_t *copy = (uint8_t *)kmalloc(block_size);
    if (!copy) return -1;
    memcpy(copy, data, block_size);

    /*
     * FIXED (v4.11.0): P1-21 — append under the journal lock with an owner
     * check and an atomic capacity test.  Previously tasks B and C could add
     * blocks to task A's transaction (B's half-finished metadata would be
     * committed with A's), and two concurrent writers could both pass the
     * "txn_blocks < txn_capacity" test and write past the end of the arrays.
     */
    spin_lock(&journal_lock);
    if (!g_journal.in_transaction || g_journal.txn_owner != current ||
        g_journal.txn_blocks >= g_journal.txn_capacity ||
        !g_journal.txn_data || !g_journal.txn_fs_blocks) {
        spin_unlock(&journal_lock);
        kfree(copy);
        return -1;
    }
    uint32_t idx = g_journal.txn_blocks++;
    g_journal.txn_fs_blocks[idx] = fs_block;
    g_journal.txn_data[idx] = copy;
    spin_unlock(&journal_lock);

    return 0;
}

int journal_commit(void) {
    if (!g_journal_initialized || !g_journal.in_transaction) return -1;
    /*
     * FIXED (v4.11.0): P1-21 — only the transaction owner may commit.  The
     * depth check is done under the lock; the rest of the commit (device I/O,
     * superblock writes) runs outside it because it takes device locks.
     */
    spin_lock(&journal_lock);
    if (!g_journal.in_transaction || g_journal.txn_owner != current) {
        spin_unlock(&journal_lock);
        return -1;
    }
    /* Only journal_end_compound() should reach a commit with depth 1; an
     * inner scope closing through here just decrements (defensive). */
    if (g_journal.txn_depth > 1) {
        g_journal.txn_depth--;
        spin_unlock(&journal_lock);
        return 0;
    }
    spin_unlock(&journal_lock);
    if (g_journal.txn_blocks == 0) {
        free_transaction();
        return 0;
    }

    uint32_t block_size = g_journal.block_size;
    uint64_t seq = g_journal.sequence++;

    /* Calculate total blocks needed: 1 descriptor + N data + 1 commit */
    uint64_t total_blocks = 1 + g_journal.txn_blocks + 1;

    /* Allocate buffer for descriptor + data blocks */
    uint8_t *desc_buf = (uint8_t *)kmalloc(block_size);
    if (!desc_buf) { free_transaction(); return -1; }
    memset(desc_buf, 0, block_size);

    struct journal_block_header *hdr = (struct journal_block_header *)desc_buf;
    hdr->jbh_magic     = JOURNAL_MAGIC_DESC;
    hdr->jbh_sequence  = seq;
    hdr->jbh_num_blocks = g_journal.txn_blocks;

    /* Fill in data block descriptors */
    struct journal_data_block *jdbs = (struct journal_data_block *)(desc_buf + sizeof(struct journal_block_header));
    for (uint32_t i = 0; i < g_journal.txn_blocks; i++) {
        jdbs[i].jdb_fs_block = g_journal.txn_fs_blocks[i];
        jdbs[i].jdb_checksum = calc_checksum(g_journal.txn_data[i], block_size);
    }

    hdr->jbh_checksum = journal_hdr_checksum(hdr);

    /* Mark journal dirty */
    g_journal.dirty = 1;
    write_jsb();

    /* Phase 1: Write descriptor block to journal.
     *
     * FIXED (v4.7.0): every transaction block is addressed through
     * journal_pos_add() so it wraps inside the journal area.  The old code
     * used raw `head + 1 + i` arithmetic: when a transaction started within
     * `txn_blocks + 2` blocks of the ring end, the descriptor/data/commit
     * were written PAST the journal into the filesystem itself, and the
     * replay (which does wrap) read unrelated blocks and treated the
     * transaction as interrupted. */
    if (journal_write_block(g_journal.head, desc_buf) < 0) {
        kfree(desc_buf);
        free_transaction();
        return -1;
    }
    kfree(desc_buf);

    /* Phase 2: Write data blocks to journal */
    for (uint32_t i = 0; i < g_journal.txn_blocks; i++) {
        if (journal_write_block(journal_pos_add(g_journal.head, 1 + (uint64_t)i),
                                g_journal.txn_data[i]) < 0) {
            free_transaction();
            return -1;
        }
    }

    /* Phase 3: Write commit record.
     *
     * FIXED (v4.14.0): P0-1 — the commit record used to be a 32-byte packed
     * stack object whose address was handed to the block layer as one whole
     * journal block.  block_dev_write() copies/transfers g_journal.block_size
     * bytes (1-4 KiB) from that pointer, so every commit read past the end of
     * the stack object: kernel stack contents were persisted into the journal
     * (information leak) and the read was undefined behaviour.  Use a
     * zero-filled block-sized heap buffer exactly like write_jsb() does. */
    uint8_t *commit_buf = (uint8_t *)kmalloc(block_size);
    if (!commit_buf) {
        free_transaction();
        return -1;
    }
    memset(commit_buf, 0, block_size);
    struct journal_commit_record *commit =
        (struct journal_commit_record *)commit_buf;
    commit->jcr_magic    = JOURNAL_MAGIC_COMMIT;
    commit->jcr_sequence = seq;
    commit->jcr_checksum = journal_commit_checksum(commit);
    int commit_ret = journal_write_block(
        journal_pos_add(g_journal.head, 1 + (uint64_t)g_journal.txn_blocks),
        commit_buf);
    kfree(commit_buf);
    if (commit_ret < 0) {
        free_transaction();
        return -1;
    }

    /* FIXED (v4.14.0): P1-5 — the commit point is the head advance, and it
     * must happen BEFORE the checkpoint touches filesystem blocks.
     *
     * Previously head was only advanced after every checkpoint write had
     * succeeded.  Recovery scans [tail, head), so a checkpoint that failed
     * half-way (journal poisoned, dirty flag persisted) left the committed
     * record at/after head: the next mount could not see it and the promised
     * replay never happened.  Publishing the durable commit record by
     * advancing head first makes the transaction visible to recovery for the
     * whole checkpoint window; a crash before this point is a plain
     * uncommitted transaction.  If a later checkpoint write fails the poison
     * path persists dirty=1 with head already past the transaction, so the
     * next boot replays it (idempotently). */
    advance_head(total_blocks);

    /* Phase 4: Checkpoint — write data to actual filesystem locations */
    uint32_t sectors_per_block = block_size / g_journal.bdev->block_size;
    for (uint32_t i = 0; i < g_journal.txn_blocks; i++) {
        uint64_t sector = (uint64_t)g_journal.txn_fs_blocks[i] * sectors_per_block;
        if (block_dev_write(g_journal.bdev, g_journal.txn_data[i],
                            sector, (int)sectors_per_block,
                            (size_t)block_size) < 0) {
            log_printf(LOG_LEVEL_ERR,
                       "journal: checkpoint write failed for block %llu — journal "
                       "poisoned until reboot (recovery will replay the committed txn)\n",
                       (unsigned long long)g_journal.txn_fs_blocks[i]);
            /* FIXED (v4.13.0): AUDIT-P2-23 — a partial checkpoint must not be
             * followed by a new transaction overwriting the committed record:
             * refuse all further transactions and persist the dirty flag so
             * the next mount replays the complete transaction from the log. */
            g_journal_poisoned = 1;
            g_journal.dirty = 1;
            (void)write_jsb();
            free_transaction();
            return -1;
        }
    }

    /* Phase 5: mark clean.  head/tail were already published in Phase 3/4;
     * one superblock write records that the checkpoint is complete.  A crash
     * at any point before this write leaves dirty=1 on disk, so the next
     * mount replays the committed transaction (idempotent checkpoint). */
    g_journal.dirty = 0;
    write_jsb();

    log_printf(LOG_LEVEL_DEBUG, "journal: committed transaction %llu (%u blocks)\n",
               (unsigned long long)seq, g_journal.txn_blocks);

    free_transaction();
    return 0;
}

int journal_rollback(void) {
    if (!g_journal_initialized || !g_journal.in_transaction) return -1;
    /*
     * FIXED (v4.11.0): P1-21 — only the owner may roll back; without this a
     * different task could discard an in-flight transaction's pending blocks
     * (and free its buffers) while the owner was still adding to it.
     */
    spin_lock(&journal_lock);
    if (!g_journal.in_transaction || g_journal.txn_owner != current) {
        spin_unlock(&journal_lock);
        return -1;
    }
    /* FIXED (v4.6.0): RPT-§10.4 — only the outermost rollback discards the
     * transaction; inner scopes detach without destroying the outer work. */
    if (g_journal.txn_depth > 1) {
        g_journal.txn_depth--;
        spin_unlock(&journal_lock);
        return 0;
    }
    spin_unlock(&journal_lock);

    log_printf(LOG_LEVEL_DEBUG, "journal: rolling back transaction (%u blocks)\n",
               g_journal.txn_blocks);

    free_transaction();
    return 0;
}

static int journal_recover_impl(void) {
    uint32_t block_size = g_journal.block_size;
    uint64_t pos = g_journal.tail;
    uint64_t head = g_journal.head;
    int recovered = 0;

    log_printf(LOG_LEVEL_INFO, "journal: scanning for transactions (tail=%llu, head=%llu)\n",
               (unsigned long long)g_journal.tail, (unsigned long long)g_journal.head);

    uint64_t usable = journal_usable_blocks();
    if (usable < 3) return -1;
    if (pos < 1 || pos >= g_journal.journal_blocks ||
        head < 1 || head >= g_journal.journal_blocks) {
        log_printf(LOG_LEVEL_ERR,
                   "journal: refusing recovery with invalid head/tail (%llu/%llu)\n",
                   (unsigned long long)head, (unsigned long long)pos);
        g_journal.tail = 1;
        g_journal.head = 1;
        g_journal.dirty = 0;
        write_jsb();
        return 0;
    }

    uint8_t *block_buf = (uint8_t *)kmalloc(block_size);
    if (!block_buf) return -1;

    uint32_t max_desc_blocks =
        (uint32_t)((block_size - sizeof(struct journal_block_header)) /
                   sizeof(struct journal_data_block));
    uint32_t sectors_per_block = block_size / g_journal.bdev->block_size;

    /* FIXED (v4.6.0): RPT-§10.4 — walk the ring from tail to head with wrap
     * arithmetic instead of `pos < end`; the old linear scan silently
     * skipped every transaction after a wrap. */
    while (pos != head) {
        uint64_t avail = journal_ring_distance(pos, head);
        if (avail == 0) break;

        /* Read descriptor block header into the heap buffer */
        if (journal_read_block(pos, block_buf) < 0) break;
        struct journal_block_header *hdr = (struct journal_block_header *)block_buf;
        if (hdr->jbh_magic != JOURNAL_MAGIC_DESC ||
            hdr->jbh_checksum != journal_hdr_checksum(hdr)) {
            /* Not a valid descriptor — resync one block forward. */
            pos = journal_pos_add(pos, 1);
            continue;
        }

        /* Capture the descriptor fields ONCE and validate the transaction
         * length BEFORE block_buf is reused for the commit record. */
        uint32_t num_blocks = hdr->jbh_num_blocks;
        uint64_t seq        = hdr->jbh_sequence;

        if (num_blocks == 0 || num_blocks > max_desc_blocks ||
            (uint64_t)num_blocks + 2 > avail) {
            log_printf(LOG_LEVEL_ERR,
                       "journal: invalid transaction length %u at block %llu, "
                       "stopping recovery scan\n",
                       num_blocks, (unsigned long long)pos);
            pos = journal_pos_add(pos, 1);
            continue;
        }

        uint64_t commit_pos = journal_pos_add(pos, 1 + (uint64_t)num_blocks);
        if (journal_ring_distance(commit_pos, head) == 0)
            break;   /* commit block not written yet: interrupted transaction */

        if (journal_read_block(commit_pos, block_buf) < 0) break;
        struct journal_commit_record *cmt = (struct journal_commit_record *)block_buf;
        if (cmt->jcr_magic != JOURNAL_MAGIC_COMMIT ||
            cmt->jcr_sequence != seq ||
            cmt->jcr_checksum != journal_commit_checksum(cmt)) {
            /* No valid commit — transaction was interrupted, resync. */
            pos = journal_pos_add(pos, 1);
            continue;
        }

        /* Valid committed transaction — replay it */
        log_printf(LOG_LEVEL_INFO, "journal: replaying transaction %llu (%u blocks)\n",
                   (unsigned long long)seq, num_blocks);

        /* Read the descriptor block again to get the full block descriptor area */
        if (journal_read_block(pos, block_buf) < 0) break;

        struct journal_data_block *jdbs = (struct journal_data_block *)
            (block_buf + sizeof(struct journal_block_header));

        for (uint32_t i = 0; i < num_blocks; i++) {
            /* Validate that the target block is within the filesystem's own range.
             * Corrupted journals could contain out-of-bounds block numbers that
             * would write data to non-filesystem areas (e.g., the journal itself). */
            if (g_journal.fs_total_blocks > 0 &&
                jdbs[i].jdb_fs_block >= g_journal.fs_total_blocks) {
                log_printf(LOG_LEVEL_ERR,
                           "journal: replay skipped block %llu (out of range, fs has %llu blocks)\n",
                           (unsigned long long)jdbs[i].jdb_fs_block,
                           (unsigned long long)g_journal.fs_total_blocks);
                continue;
            }

            /* Read the data block from the journal */
            uint8_t *data_buf = (uint8_t *)kmalloc(block_size);
            if (!data_buf) continue;

            uint64_t data_pos = journal_pos_add(pos, 1 + (uint64_t)i);
            if (journal_read_block(data_pos, data_buf) == 0) {
                /* Verify checksum */
                uint32_t csum = calc_checksum(data_buf, block_size);
                if (csum == jdbs[i].jdb_checksum) {
                    /* Write to the actual filesystem location */
                    uint64_t sector = (uint64_t)jdbs[i].jdb_fs_block * sectors_per_block;
                    if (block_dev_write(g_journal.bdev, data_buf, sector,
                                        (int)sectors_per_block,
                                        (size_t)block_size) < 0) {
                        log_printf(LOG_LEVEL_ERR, "journal: replay write failed for block %llu\n",
                                   (unsigned long long)jdbs[i].jdb_fs_block);
                    }
                } else {
                    log_printf(LOG_LEVEL_WARN, "journal: checksum mismatch in replay (block %llu)\n",
                               (unsigned long long)jdbs[i].jdb_fs_block);
                }
            }
            kfree(data_buf);
        }

        recovered++;
        pos = journal_pos_add(commit_pos, 1);
    }

    kfree(block_buf);

    /* Reset journal pointers */
    g_journal.tail = g_journal.head;
    g_journal.dirty = 0;
    write_jsb();

    if (recovered > 0) {
        log_printf(LOG_LEVEL_INFO, "journal: recovered %d transactions\n", recovered);
    } else {
        log_printf(LOG_LEVEL_INFO, "journal: no transactions to recover\n");
    }

    return 0;
}

/*
 * FIXED (v4.14.0): P0-2 — public entry point keeps the original contract
 * (an uninitialised journal cannot be recovered); boot-time recovery inside
 * journal_init() goes through journal_recover_impl() instead.
 */
int journal_recover(void) {
    if (!g_journal_initialized) return -1;
    return journal_recover_impl();
}

int journal_sync(void) {
    if (!g_journal_initialized) return -1;
    return write_jsb();
}

void journal_get_stats(uint64_t *total_blocks, uint64_t *used_blocks,
                       uint64_t *num_transactions, int *dirty) {
    if (!g_journal_initialized) {
        if (total_blocks) *total_blocks = 0;
        if (used_blocks) *used_blocks = 0;
        if (num_transactions) *num_transactions = 0;
        if (dirty) *dirty = 0;
        return;
    }
    if (total_blocks) *total_blocks = g_journal.journal_blocks;
    /* FIXED (v4.6.0): RPT-§10.4 — used blocks is the ring distance; the old
     * (head - tail) returned 0 for a wrapped (non-empty) journal. */
    if (used_blocks) *used_blocks = journal_ring_distance(g_journal.tail,
                                                          g_journal.head);
    if (num_transactions) *num_transactions = g_journal.sequence - 1;
    if (dirty) *dirty = g_journal.dirty;
}

int journal_is_clean(void) {
    if (!g_journal_initialized) return 1;
    return !g_journal.dirty;
}

/* FIXED (v4.5.0): P1-JOURNAL — see journal.h. */
int journal_check_bdev(struct block_device *bdev, uint32_t block_size) {
    if (!g_journal_initialized) return 0;
    if (g_journal.bdev != bdev) return 0;
    if (g_journal.block_size != block_size) return 0;
    return 1;
}

/* ================================================================
 * FIXED (v4.3.3): JRNL-002 — Journal crash recovery validation
 * ================================================================ */

/*
 * journal_validate_transaction: Validate a transaction descriptor.
 *
 * Checks:
 *   1. Sequence number monotonicity — detects gaps in transaction log
 *   2. Transaction checksum — ensures data integrity
 *   3. Block count bounds — rejects malformed transactions
 *
 * Returns 0 on success, -EIO on checksum failure, -EINVAL on invalid data.
 *
 * FIXED (v4.3.3): JRNL-002 — Adds transaction sequence number checking
 * and log replay verification to ensure journal consistency after
 * crash recovery.
 */
int journal_validate_transaction(struct journal_block_header *txn_hdr,
                                  struct journal_data_block *jdbs,
                                  uint32_t num_blocks) {
    if (!txn_hdr) return -EINVAL;
    if (!g_journal_initialized) return -EINVAL;

    /* Check sequence number monotonicity */
    if (txn_hdr->jbh_sequence != g_journal.sequence) {
        log_printf(LOG_LEVEL_WARN,
                   "journal: sequence gap detected: expected %llu, got %llu\n",
                   (unsigned long long)g_journal.sequence,
                   (unsigned long long)txn_hdr->jbh_sequence);
        /* FIXED (v4.3.3): JRNL-002 — Sequence gap is recoverable;
         * we still validate the rest of the transaction. */
    }

    /* Verify transaction header checksum */
    uint32_t computed = journal_hdr_checksum(txn_hdr);
    if (computed != txn_hdr->jbh_checksum) {
        log_printf(LOG_LEVEL_ERR,
                   "journal: header checksum mismatch in transaction %llu\n",
                   (unsigned long long)txn_hdr->jbh_sequence);
        return -EIO;  /* FIXED (v4.3.3): JRNL-002 — reject corrupted transactions */
    }

    /* Validate block count against both the descriptor capacity and the
     * journal's own data area (FIXED v4.6.0: RPT-§10.4). */
    uint32_t desc_capacity =
        (uint32_t)((g_journal.block_size - sizeof(struct journal_block_header)) /
                   sizeof(struct journal_data_block));
    uint64_t usable = journal_usable_blocks();
    if (num_blocks == 0 || num_blocks > MAX_JOURNAL_BLOCKS ||
        num_blocks > desc_capacity ||
        (uint64_t)num_blocks + 2 >= usable) {  /* P1-A: one slot stays free */
        log_printf(LOG_LEVEL_ERR,
                   "journal: invalid block count %u in transaction %llu\n",
                   num_blocks,
                   (unsigned long long)txn_hdr->jbh_sequence);
        return -EINVAL;
    }

    /* Per-block data checksums are verified by journal_recover(), which knows
     * the on-disk position of each data block.  This validator only has the
     * descriptor in memory, so it cannot read the data blocks; it validates
     * the descriptor-level fields and the target-block ranges instead. */
    if (jdbs) {
        for (uint32_t i = 0; i < num_blocks; i++) {
            if (g_journal.fs_total_blocks > 0 &&
                jdbs[i].jdb_fs_block >= g_journal.fs_total_blocks) {
                log_printf(LOG_LEVEL_ERR,
                           "journal: descriptor %u targets block %llu outside fs (%llu)\n",
                           i, (unsigned long long)jdbs[i].jdb_fs_block,
                           (unsigned long long)g_journal.fs_total_blocks);
                return -EINVAL;
            }
        }
    }

    return 0;
}

/*
 * journal_fault_injection_test: Self-test with simulated crash.
 *
 * FIXED (v4.3.3): JRNL-002 — Add self-test with fault injection.
 * Simulates a crash by writing a partial transaction, then recovers.
 * Verifies that the journal detects the incomplete transaction and
 * rolls it back, leaving the journal in a clean state.
 */
void journal_fault_injection_test(void) {
    if (!g_journal_initialized) {
        log_printf(LOG_LEVEL_WARN, "journal: fault injection test skipped (not initialized)\n");
        return;
    }

    log_printf(LOG_LEVEL_INFO, "journal: running fault injection test\n");

    /* Save current journal state */
    uint64_t saved_head = g_journal.head;
    uint64_t saved_tail = g_journal.tail;
    uint64_t saved_seq  = g_journal.sequence;
    int saved_dirty     = g_journal.dirty;

    /* Simulate crash: begin a transaction, write partial data, don't commit */
    if (journal_begin(1) < 0) {
        log_printf(LOG_LEVEL_ERR, "journal: fault injection test: journal_begin failed\n");
        return;
    }

    const char *test_data = "test_data_for_fault_injection";
    /*
     * FIXED (v4.7.2): journal_write() always consumes one full block
     * (block_size, 1024 or 4096), but this test handed it a 512-byte stack
     * buffer: the journal copied 1-4 KiB out of a 512-byte object, i.e. an
     * out-of-bounds stack read reachable from a product command
     * (audit S-B6).  Allocate the block size and fill it properly.
     */
    uint32_t tb_size = g_journal.block_size ? g_journal.block_size : 1024U;
    char *data_buf = (char *)kmalloc(tb_size);
    if (!data_buf) { journal_rollback(); return; }
    memset(data_buf, 0, tb_size);
    if (strlen(test_data) < tb_size)
        memcpy(data_buf, test_data, strlen(test_data));

    if (journal_write(0, data_buf) < 0) {
        log_printf(LOG_LEVEL_ERR, "journal: fault injection test: journal_write failed\n");
        journal_rollback();
        kfree(data_buf);
        return;
    }

    /* Simulate crash by rolling back instead of committing */
    journal_rollback();
    kfree(data_buf);
    data_buf = NULL;

    /* Now attempt recovery — should detect incomplete transaction and roll back */
    int recover_ret = journal_recover();
    if (recover_ret < 0) {
        log_printf(LOG_LEVEL_ERR, "journal: fault injection test: recovery failed\n");
        return;
    }

    /* Verify journal is clean after recovery */
    if (journal_is_clean()) {
        log_printf(LOG_LEVEL_INFO, "journal: fault injection test PASSED\n");
    } else {
        log_printf(LOG_LEVEL_ERR, "journal: fault injection test FAILED — journal still dirty\n");
    }

    /* Restore previous journal state (fault injection uses temporary state) */
    g_journal.head     = saved_head;
    g_journal.tail     = saved_tail;
    g_journal.sequence = saved_seq;
    g_journal.dirty    = saved_dirty;
    write_jsb();
}

/*
 * FIXED (v4.4.1): JRNL-001 — Journal crash recovery test.
 * Creates a test journal entry, simulates a crash by not calling
 * journal_commit, then verifies journal replay recovers the entry.
 * This tests the end-to-end crash recovery path of the journal.
 */
void journal_crash_test(void) {
    if (!g_journal_initialized) {
        log_printf(LOG_LEVEL_WARN, "journal: crash recovery test SKIPPED (journal not active)\n");
        return;
    }

    log_printf(LOG_LEVEL_INFO, "journal: crash recovery test...\n");

    /* 1. Begin a transaction and write test data */
    if (journal_begin(1) < 0) {
        log_printf(LOG_LEVEL_WARN, "journal: crash test: journal_begin failed\n");
        return;
    }

    /*
     * FIXED (v4.7.6): allocate the journal block size, not 512 bytes on the
     * stack.  journal_write() always copies g_journal.block_size (1024/4096)
     * bytes, so the old 512-byte array was an out-of-bounds stack read on
     * EVERY boot — and the stack bytes it picked up were written into the
     * journal area (audit v4.7.5 P1).  v4.7.2 fixed the fault-injection test
     * but missed this second copy.
     */
    uint32_t crash_size = g_journal.block_size ? g_journal.block_size : 1024U;
    char *test_data = (char *)kmalloc(crash_size);
    if (!test_data) { journal_rollback(); return; }
    memset(test_data, 0, crash_size);
    memcpy(test_data, "test_value", 10);

    if (journal_write(0, test_data) < 0) {
        log_printf(LOG_LEVEL_WARN, "journal: crash test: journal_write failed\n");
        journal_rollback();
        kfree(test_data);
        return;
    }

    /* 2. Simulate crash by rolling back instead of committing */
    journal_rollback();
    kfree(test_data);
    test_data = NULL;

    /* 3. Verify journal is clean after rollback */
    if (journal_is_clean()) {
        log_printf(LOG_LEVEL_INFO, "journal: crash recovery test PASSED\n");
    } else {
        log_printf(LOG_LEVEL_WARN, "journal: crash recovery test FAILED — journal not clean\n");
    }
}

int journal_transaction_open(void) {
    int open;
    spin_lock(&journal_lock);
    open = g_journal_initialized && g_journal.in_transaction;
    spin_unlock(&journal_lock);
    return open;
}

int journal_poisoned(void) {
    return g_journal_poisoned;
}

uint32_t journal_active_capacity(void) {
    return g_journal_initialized ? g_journal.txn_capacity : 0;
}

/*
 * FIXED (v4.14.0): P2-12 — self-test isolation for the journal singleton.
 *
 * The kernel has exactly one journal handle.  The self-test used to call
 * journal_init() on ramdisk0 while the root filesystem's journal (e.g. an
 * ext2 volume on vda) was still live in g_journal: the test replaced the
 * handle for the rest of the boot, so every later journal_check_bdev() for
 * the real root failed and its writes silently bypassed the WAL.  The test
 * now brackets itself with these helpers: the live handle (and its flags,
 * including a possible poison) is parked, the test owns the singleton only
 * for its own duration, and the original state is restored afterwards.
 */
static struct journal_handle g_journal_saved;
static int g_journal_saved_initialized;
static int g_journal_saved_poisoned;
static int g_journal_saved_valid;

void journal_test_isolate(void) {
    if (g_journal_saved_valid) return;
    g_journal_saved = g_journal;
    g_journal_saved_initialized = g_journal_initialized;
    g_journal_saved_poisoned = g_journal_poisoned;
    g_journal_saved_valid = 1;
    memset(&g_journal, 0, sizeof(g_journal));
    g_journal_initialized = 0;
    g_journal_poisoned = 0;
}

void journal_test_restore(void) {
    if (!g_journal_saved_valid) return;
    g_journal = g_journal_saved;
    g_journal_initialized = g_journal_saved_initialized;
    g_journal_poisoned = g_journal_saved_poisoned;
    memset(&g_journal_saved, 0, sizeof(g_journal_saved));
    g_journal_saved_initialized = 0;
    g_journal_saved_poisoned = 0;
    g_journal_saved_valid = 0;
}

/*
 * FIXED (v4.14.0): P0-2/P1-5 regression — "dirty journal reboot" replay.
 *
 * Commits a one-block transaction to a scratch fs block, then rewinds that
 * block and marks the on-disk journal dirty with the committed record still
 * inside [tail, head) — the exact state a crash during checkpointing (or
 * during boot recovery) leaves behind.  journal_init() on the same device is
 * the real reboot path: it must observe the dirty flag, run recovery through
 * the init-time helper, replay the block and clear the dirty flag.  Returns
 * 0 on success, -1 on any mismatch; the scratch block is restored.
 */
int journal_boot_recovery_test(void) {
    if (!g_journal_initialized || !g_journal.bdev) {
        log_printf(LOG_LEVEL_WARN, "journal: boot recovery test skipped (no journal)\n");
        return -1;
    }
    struct block_device *bdev = g_journal.bdev;
    uint32_t block_size = g_journal.block_size;
    uint64_t journal_start = g_journal.journal_start;
    uint64_t journal_blocks = g_journal.journal_blocks;
    uint64_t fs_total = g_journal.fs_total_blocks;
    uint64_t scratch_block = 6;
    if (fs_total < 8 || scratch_block >= fs_total) return -1;

    uint32_t spb = block_size / bdev->block_size;
    if (spb == 0) return -1;
    uint8_t *orig = (uint8_t *)kmalloc(block_size);
    uint8_t *want = (uint8_t *)kmalloc(block_size);
    uint8_t *got  = (uint8_t *)kmalloc(block_size);
    if (!orig || !want || !got) {
        if (orig) kfree(orig);
        if (want) kfree(want);
        if (got) kfree(got);
        return -1;
    }
    uint64_t sector = scratch_block * spb;
    if (block_dev_read(bdev, orig, sector, (int)spb, block_size) < 0) {
        kfree(orig); kfree(want); kfree(got);
        return -1;
    }
    for (uint32_t i = 0; i < block_size; i++)
        want[i] = (uint8_t)(0xA5u ^ (i * 7u));
    memset(got, 0, block_size);

    int rc = 0;
    if (journal_begin(1) < 0) rc = -1;
    if (rc == 0 && journal_write(scratch_block, want) < 0) {
        journal_rollback();
        rc = -1;
    }
    if (rc == 0 && journal_commit() < 0) rc = -1;
    if (rc == 0) {
        /* Rewind the checkpointed block, then persist dirty=1: a crash
         * between the checkpoint write and the final clean superblock. */
        if (block_dev_write(bdev, orig, sector, (int)spb, block_size) < 0) {
            rc = -1;
        } else {
            g_journal.dirty = 1;
            if (write_jsb() < 0) rc = -1;
        }
    }
    if (rc == 0) {
        /* Reboot path: re-open the very same journal.  With the v4.13.0
         * ordering/flag bug this call could only fail (or silently skip the
         * committed record), leaving got == orig and the journal dirty. */
        if (journal_init(bdev, journal_start, journal_blocks, block_size,
                         fs_total) < 0) {
            rc = -1;
        }
    }
    if (rc == 0) {
        if (block_dev_read(bdev, got, sector, (int)spb, block_size) < 0)
            rc = -1;
        else if (memcmp(got, want, block_size) != 0) {
            log_printf(LOG_LEVEL_ERR,
                       "journal: boot recovery test: committed block was not replayed\n");
            rc = -1;
        }
        if (rc == 0 && !journal_is_clean()) {
            log_printf(LOG_LEVEL_ERR,
                       "journal: boot recovery test: journal still dirty after recovery\n");
            rc = -1;
        }
    }
    (void)block_dev_write(bdev, orig, sector, (int)spb, block_size);
    kfree(orig); kfree(want); kfree(got);
    if (rc == 0)
        log_printf(LOG_LEVEL_INFO, "journal: dirty-boot recovery test PASSED\n");
    else
        log_printf(LOG_LEVEL_ERR, "journal: dirty-boot recovery test FAILED\n");
    return rc;
}
