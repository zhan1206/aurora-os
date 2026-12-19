/*
 * journal.h - Write-Ahead Logging (WAL) journal for filesystem metadata
 *
 * Implements a circular journal on a block device to ensure filesystem
 * consistency across crashes.  Uses a write-ahead protocol:
 *   1. Write data blocks to journal (WAL)
 *   2. Write commit record
 *   3. Write data to actual filesystem locations (checkpoint)
 *   4. Mark journal entry as checkpointed
 *
 * On recovery, committed-but-not-checkpointed transactions are replayed.
 *
 * Journal layout on disk:
 *   [Journal Superblock]  (1 block)
 *   [Transaction 0]       (variable size)
 *   [Transaction 1]
 *   ...
 *
 * Each transaction:
 *   [Descriptor block]    (journal_block_header)
 *   [Data block 0]        (journal_data_block)
 *   [Data block 1]
 *   ...
 *   [Commit block]        (journal_commit_record)
 */
#ifndef JOURNAL_H
#define JOURNAL_H

#include <stdint.h>
#include <stddef.h>

/* ================================================================
 * Magic numbers
 * ================================================================ */
#define JOURNAL_MAGIC_SB     0x4A524E4C  /* "JRNL" */
#define JOURNAL_MAGIC_DESC   0x5452414E  /* "TRAN" */
#define JOURNAL_MAGIC_COMMIT 0x434F4D54  /* "COMT" */

/* FIXED (v4.3.3): JRNL-002 — Maximum blocks per transaction */
#define MAX_JOURNAL_BLOCKS   1024

/* ================================================================
 * Journal superblock (first block of journal area)
 * ================================================================ */
struct journal_superblock {
    uint32_t jsb_magic;          /* JOURNAL_MAGIC_SB */
    uint32_t jsb_block_size;     /* must match filesystem block size */
    uint32_t jsb_max_transactions;
    uint64_t jsb_start_block;    /* first journal data block (relative to device) */
    uint64_t jsb_num_blocks;     /* total journal blocks */
    uint64_t jsb_head;           /* next write position (offset from start_block) */
    uint64_t jsb_tail;           /* oldest valid transaction */
    uint64_t jsb_sequence;       /* monotonically increasing transaction ID */
    uint32_t jsb_flags;          /* 0 = clean, 1 = dirty (recovery needed) */
    uint32_t jsb_checksum;       /* simple XOR checksum of previous fields */
    uint32_t jsb_reserved[8];
} __attribute__((packed));

/* ================================================================
 * Transaction descriptor block
 * ================================================================ */
struct journal_block_header {
    uint32_t jbh_magic;          /* JOURNAL_MAGIC_DESC */
    uint64_t jbh_sequence;       /* transaction sequence number */
    uint32_t jbh_num_blocks;     /* number of data blocks in this transaction */
    uint32_t jbh_checksum;       /* checksum of this header */
    uint32_t jbh_reserved[4];
    /*
     * Followed by jbh_num_blocks entries of journal_data_block
     * describing which fs blocks are being journaled.
     */
} __attribute__((packed));

/* ================================================================
 * Transaction ownership (FIXED v4.7.0: only the opening task may nest)
 * ================================================================ */
struct task_struct;

/* ================================================================
 * Data block descriptor
 * ================================================================ */
struct journal_data_block {
    uint64_t jdb_fs_block;       /* target filesystem block number */
    uint32_t jdb_checksum;       /* checksum of the data */
    uint32_t jdb_reserved[2];
    /* Followed by the actual block data (block_size bytes) */
} __attribute__((packed));

/* ================================================================
 * Commit record
 * ================================================================ */
struct journal_commit_record {
    uint32_t jcr_magic;          /* JOURNAL_MAGIC_COMMIT */
    uint64_t jcr_sequence;       /* matches transaction sequence */
    uint32_t jcr_checksum;       /* checksum of this record */
    uint32_t jcr_reserved[4];
} __attribute__((packed));

/* ================================================================
 * In-memory journal handle
 * ================================================================ */
struct journal_handle {
    struct block_device *bdev;
    uint32_t              block_size;
    uint64_t              journal_start;   /* first block of journal area */
    uint64_t              journal_blocks;  /* total journal blocks */
    uint64_t              head;            /* next write position */
    uint64_t              tail;            /* oldest valid */
    uint64_t              sequence;        /* next transaction ID */
    int                   in_transaction;  /* 1 if transaction is active */
    /* FIXED (v4.6.0): RPT-§10.4 — nesting depth.  journal_begin() while a
     * transaction is already active nests instead of failing, and
     * journal_commit() only commits at depth 1.  This lets a filesystem
     * operation (e.g. ext2 create = inode + directory + bitmaps) be wrapped
     * in ONE crash-atomic transaction while the per-block write helper keeps
     * its simple begin/write/commit pattern. */
    int                   txn_depth;
    /* FIXED (v4.7.0): owner of the active transaction.  journal_begin_compound()
     * used to let ANY task join whatever transaction was open, so two tasks
     * writing ext2 concurrently merged their block sets into one descriptor,
     * overwrote txn_data[] pointers (heap leak) and could write the same
     * journal slot twice.  Only the owning task may nest now; anybody else
     * gets -1 and falls back to the direct-write path. */
    struct task_struct   *txn_owner;
    uint32_t              txn_blocks;      /* blocks in current transaction */
    uint32_t              txn_capacity;    /* max blocks in current transaction */
    /* FIXED (v4.11.0): P2-34 — 64-bit target block numbers.  The old
     * uint32_t array truncated journal_write()'s uint64_t fs_block argument,
     * so a filesystem block number beyond 2^32 (a >16 TiB volume with 4K
     * blocks) was journaled to a wrong location.  Replay already carries
     * 64-bit block numbers (journal_data_block::jdb_fs_block); this makes the
     * in-memory transaction match. */
    uint64_t             *txn_fs_blocks;   /* fs block numbers in current txn */
    uint8_t            **txn_data;        /* data buffers for current txn */
    int                   dirty;           /* journal needs recovery */
    uint64_t              fs_total_blocks; /* filesystem total blocks (for replay validation) */
};

/* ================================================================
 * Journal API
 * ================================================================ */

/*
 * journal_init: Initialize or recover a journal on a block device.
 * @bdev:           block device containing the journal
 * @journal_start:  first block of the journal area (device-relative)
 * @journal_blocks: number of blocks reserved for the journal
 * @block_size:     filesystem block size (must match bdev usage)
 * Returns 0 on success, -1 on failure.
 *
 * If the journal superblock exists and is dirty, recovery is attempted.
 * If the journal superblock does not exist, a new one is created.
 */
int journal_init(struct block_device *bdev, uint64_t journal_start,
                 uint64_t journal_blocks, uint32_t block_size,
                 uint64_t fs_total_blocks);

/*
 * journal_begin: Start a new transaction.
 * @max_blocks: maximum number of blocks expected in this transaction
 * Returns 0 on success, -1 if a transaction is already active.
 *
 * Calling journal_begin() while a transaction is active is an error
 * (the self-test asserts this).  Filesystems that need to group several
 * block writes into one crash-atomic transaction use
 * journal_begin_compound()/journal_end_compound() instead.
 */
int journal_begin(uint32_t max_blocks);

/*
 * FIXED (v4.6.0): RPT-§10.4 — compound (nested) transactions.
 * journal_begin_compound() starts a transaction or joins the active one
 * (incrementing the nesting depth).  journal_end_compound() closes one level
 * and only the outermost call actually commits.  While a compound transaction
 * is active, filesystems must add blocks with journal_write() directly (a
 * journal_begin() would correctly fail); journal_compound_active() tells them.
 */
int journal_begin_compound(uint32_t max_blocks);
int journal_end_compound(void);
int journal_compound_active(void);

/*
 * journal_write: Add a block to the current transaction.
 * @fs_block: target filesystem block number
 * @data:     block data (must be block_size bytes)
 * Returns 0 on success, -1 on failure.
 *
 * The data is NOT written to the filesystem yet — only to the journal.
 * Actual filesystem writes happen during journal_commit (checkpoint).
 */
int journal_write(uint64_t fs_block, const void *data);

/*
 * journal_commit: Commit the current transaction.
 * Writes the commit record to the journal, then checkpoints
 * all data blocks to their actual filesystem locations.
 * Returns 0 on success, -1 on failure.
 */
int journal_commit(void);

/*
 * journal_rollback: Abort the current transaction.
 * Discards all blocks written since journal_begin.
 * No data is written to the filesystem.
 * Returns 0 on success, -1 if no transaction is active.
 */
int journal_rollback(void);

/*
 * journal_recover: Replay all committed transactions from the journal.
 * Called automatically by journal_init if the journal is dirty.
 * Returns 0 on success, -1 on failure.
 */
int journal_recover(void);

/*
 * journal_sync: Force all journaled data to the block device.
 * Returns 0 on success.
 */
int journal_sync(void);

/*
 * journal_get_stats: Query journal statistics.
 * @total_blocks:    output: total journal blocks
 * @used_blocks:     output: blocks currently in use
 * @num_transactions: output: number of transactions in journal
 * @dirty:           output: 1 if journal needs recovery
 */
void journal_get_stats(uint64_t *total_blocks, uint64_t *used_blocks,
                       uint64_t *num_transactions, int *dirty);

/*
 * journal_is_clean: Returns 1 if no recovery is needed, 0 otherwise.
 */
int journal_is_clean(void);

/*
 * FIXED (v4.5.0): P1-JOURNAL — journal_check_bdev: 1 when the journal is
 * initialized AND bound to @bdev with a matching block size (i.e., it is
 * safe to route writes through the WAL).  Filesystems call this before
 * journaling; mismatches fall back to direct writes.
 */
int journal_check_bdev(struct block_device *bdev, uint32_t block_size);

/*
 * FIXED (v4.3.3): JRNL-002 — Journal crash recovery validation.
 * Validates a transaction's sequence number, checksum, and block count.
 * Returns 0 on success, -EIO on checksum failure, -EINVAL on invalid data.
 */
int journal_validate_transaction(struct journal_block_header *txn_hdr,
                                  struct journal_data_block *jdbs,
                                  uint32_t num_blocks);

/*
 * FIXED (v4.3.3): JRNL-002 — Self-test with fault injection.
 * Simulates a crash by writing a partial transaction and then
 * recovering.  Verifies that the journal detects and rolls back
 * the incomplete transaction.
 */
void journal_fault_injection_test(void);

/*
 * FIXED (v4.4.1): JRNL-001 — Journal crash recovery test.
 * Creates a test journal entry, simulates a crash by not committing,
 * then verifies that journal replay recovers the entry correctly.
 */
void journal_crash_test(void);

/*
 * FIXED (v4.14.0): P2-12 — park/restore the live journal singleton around
 * self-tests so they cannot hijack the root filesystem's WAL.
 * P0-2/P1-5 — regression test for the real journal_init() dirty-boot path.
 */
void journal_test_isolate(void);
void journal_test_restore(void);
int  journal_boot_recovery_test(void);

#endif /* JOURNAL_H */

/* FIXED (v4.13.0): AUDIT-P2-26 — journal state queries used by ext2's
 * direct-write fallback to tell "occupied/poisoned" from "not present". */
int journal_transaction_open(void);
/* FIXED (v4.15.0): P3-2 — active transaction block capacity (0 = none). */
uint32_t journal_active_capacity(void);
int journal_poisoned(void);
