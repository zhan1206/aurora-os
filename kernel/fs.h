/*
 * fs.h - Virtual File System core structures (Phase 1: dentry added)
 */
#ifndef FS_H
#define FS_H

#include <stdint.h>
#include <stddef.h>
#include "types.h"

struct inode;
struct file;
struct dentry;

/* File operations table */
struct file_ops {
    int (*open)(struct inode *inode, struct file *filp);
    ssize_t (*read)(struct file *filp, void *buf, size_t count, off_t *offset);
    ssize_t (*write)(struct file *filp, const void *buf, size_t count, off_t *offset);
    int (*close)(struct inode *inode, struct file *filp);
    /* FIXED (v4.5.1): P2-TRUNC — truncate an open-for-write file to
     * zero length (O_TRUNC).  Implemented by the writable filesystems
     * (ramfs/tmpfs); absent for read-only virtual filesystems. */
    int (*truncate)(struct inode *inode);
    /* FIXED (1.0): FTRUNCATE-REAL — resize an open file to an arbitrary
     * length, growing or shrinking the backing allocation.
     *
     * truncate() above only implements the O_TRUNC "cut to zero" case.
     * Without this callback the VFS fallback merely assigned
     * inode->size = length, which for a memory-backed filesystem left the
     * allocation smaller than the size: the next write copied inode->size
     * bytes out of a capacity-byte block (heap over-read) and a read of
     * the extended region returned stale heap contents.  Filesystems with
     * a real allocation implement it; elsewhere the callback is NULL and
     * the VFS keeps the historical size-only behaviour. */
    int (*truncate_size)(struct inode *inode, size_t size);
    /* Directory operations (for directory inodes) */
    int (*lookup)(struct inode *dir, struct dentry *dentry);
    int (*create)(struct inode *dir, const char *name, int flags);
    int (*mkdir)(struct inode *dir, const char *name);
    int (*rmdir)(struct inode *dir, const char *name);
    int (*unlink)(struct inode *dir, const char *name);
    int (*rename)(struct inode *olddir, const char *oldname,
                  struct inode *newdir, const char *newname);
    int (*chmod)(struct inode *inode, int mode);
    /* FIXED (v4.15.1): P2-10 — persist an ownership change to the backing
     * store.  Without it chown()/fchown() only updated the transient VFS
     * inode; for a disk filesystem (ext2) the change was lost as soon as the
     * dentry was evicted and a fresh inode was read from disk.  @uid / @gid
     * are -1 when unchanged.  NULL = ownership lives only in the VFS inode
     * (ramfs/tmpfs keep the inode embedded and persistent; FAT has no
     * on-disk owner at all). */
    int (*chown)(struct inode *inode, int uid, int gid);
    int (*ioctl)(struct inode *inode, int request, void *arg);
    /* FIXED (v4.6.0): RPT-§4.9 — container release for filesystems that
     * embed struct inode in a larger object (ramfs/tmpfs).  Called by
     * vfs_iput() exactly once, when the last reference is dropped and the
     * inode is no longer bound to any dentry.  The callback must free the
     * whole container (node/pages/name/symlink_target).  Heap-allocated
     * inodes (heap_allocated == 1) whose filesystem leaves this NULL are
     * released generically by the VFS (name/symlink_target/priv/inode).
     * See the inode reference protocol below. */
    void (*release_inode)(struct inode *inode);
};

/* Inode: filesystem object */
struct inode {
    const char      *name;   /* entry name within parent directory */
    void            *priv;   /* fs-private data */
    struct file_ops *ops;    /* operations table */
    struct dentry   *dentry; /* back-pointer to dentry (may be NULL for root) */
    int              is_dir; /* 1 if this inode represents a directory */
    size_t           size;   /* file size in bytes (0 for directories) */
    /* FIXED (v4.2.2): Added device and inode number for inode cache keying */
    uint32_t         dev;    /* device number */
    uint32_t         ino;    /* inode number */
    /* FIXED (v4.2.8): SEC-CHMOD — file permission mode (owner/group/other rwx) */
    int              mode;   /* file permission bits (e.g., 0644, 0755) */
    /* FIXED (v4.5.1): P0-CHOWN — ownership fields for chown/fchown.
     * Default 0 (root) via the inode memset in every allocator. */
    int              uid;    /* owner user id */
    int              gid;    /* owner group id */
    /* FIXED (v4.2.9): BUG-SYMLINK — symlink target path stored in inode */
    char            *symlink_target; /* target path for symlinks (NULL if not a symlink) */
    /* FIXED (v4.5.1): P1-NLINK — real link count.  Files are 1 (this
     * kernel has no hard links); directories are 1 + number of
     * subdirectories (their ".." entry links back to the parent) and
     * start at 2 while empty (own name + ".").  ramfs/tmpfs maintain it
     * on mkdir/rmdir; ext2 reports the on-disk i_links_count; other
     * in-memory filesystems initialize it to their truthful constant. */
    uint32_t         nlink;
    /* FIXED (v4.5.0): P1-INODE-LEAK — set by filesystems that kmalloc()
     * their own inode (ext2/fat32/squashfs/procfs/sysfs/devtmpfs).  Since
     * v4.6.0 this flag only selects the *release strategy* (see the inode
     * reference protocol): heap_allocated == 1 means vfs_iput() owns the
     * inode allocation; 0 means the filesystem's container owns it and the
     * ops->release_inode callback destroys it. */
    int              heap_allocated;
    /* FIXED (v4.6.0): RPT-§4.9 — real inode reference count.  v4.5.0's
     * heap_allocated shortcut freed inodes still referenced by dentries
     * and pseudofs caches (UAF/double-free).  The protocol below is
     * mandatory for every filesystem and is implemented by vfs_iput().
     *
     * INODE REFERENCE PROTOCOL (v4.6.0)
     * ---------------------------------
     *  1. Creation: refcount = 1.  The creator owns that reference.
     *  2. Dentry binding: every dentry whose ->inode points at the inode
     *     holds exactly one reference.  The VFS establishes/drops it in
     *     vfs_lookup()/dentry eviction/invalidation:
     *       - heap-allocated inode returned by an fs lookup callback
     *         (heap_allocated == 1): the creator reference in (1) is
     *         *transferred* to the dentry binding — the VFS does not
     *         increment it again.  A lookup-created inode must therefore
     *         leave the callback with refcount == 1 unless the filesystem
     *         itself keeps an additional reference.
     *       - embedded inode (heap_allocated == 0, ramfs/tmpfs): the
     *         creation reference belongs to the filesystem (the inode is
     *         reachable from its directory tree), so binding a dentry
     *         takes an ADDITIONAL reference (refcount == 2 while cached).
     *  3. Open files: vfs_open() takes one reference for the struct file;
     *     vfs_close() drops exactly that reference (and only after the
     *     last filp reference is gone).
     *  4. Filesystem-internal caches that keep an inode pointer must take
     *     their own reference and drop it when the cache entry dies.
     *     v4.6.0 removed the sysfs/devtmpfs inode caches for this reason.
     *  5. vfs_lookup() returns a *borrowed* pointer protected by the dentry
     *     binding; callers needing it beyond the current lock-free window
     *     use vfs_lookup_ref() and vfs_iput().  The inode cache array of
     *     v4.2.2 is gone — inode lifetime is anchored here, not in a
     *     parallel (dev,ino) table.
     *  6. Release: vfs_iput() drops one reference; at zero, and only when
     *     no dentry binding remains, it calls ops->release_inode() if set,
     *     otherwise frees a heap inode (name/symlink_target/priv/inode).
     *     Embedded inodes without a release callback are NOT freed by the
     *     VFS (the container layout is unknown) — every embedded-inode
     *     filesystem must provide release_inode.
     *  7. Filesystems should populate dev/ino with truthful values so
     *     diagnostics and *at() path reconstruction stay meaningful;
     *     in-memory filesystems use their own device id plus a counter.
     */
    int              refcount;
};

/* Dentry: directory entry cache */
struct dentry {
    const char      *name;    /* component name */
    struct inode    *inode;   /* associated inode (NULL if negative) */
    struct dentry   *parent;  /* parent directory dentry */
    struct dentry   *child;   /* first child dentry (linked list) */
    struct dentry   *next;    /* next sibling dentry */
    struct dentry   *lru_prev; /* LRU list: previous entry */
    struct dentry   *lru_next; /* LRU list: next entry */
    int              refcount;
    int              access_count; /* access count for LRU aging */
    int              flags;    /* DENTRY_FLAG_* bitmask */
};

/* Dentry flags */
#define DENTRY_FLAG_MOUNT    0x01  /* dentry is a mount point; inode is sb->root */
#define DENTRY_FLAG_NEGATIVE 0x02  /* FIXED (v4.1.4): negative dentry (lookup miss) (BUG 4.12) */
#define DENTRY_FLAG_RESOLVING 0x04 /* FIXED (v4.5.0): P1-LOOKUP-RACE — an FS
                                    * lookup callback is in flight for this
                                    * dentry; cache hits must not hand out the
                                    * half-initialized inode. */

/* File open flags */
#define O_RDONLY  0
#define O_WRONLY  1
#define O_RDWR    2
#define O_CREAT   0100
/* FIXED (v4.9.3): C-OEXCL — O_EXCL did not exist in this tree at all, so
 * O_CREAT|O_EXCL (atomic create, used for lock files and "create exactly
 * once" factories) silently behaved like a plain open when the file was
 * already there.  Value matches Linux/asm-generic/fcntl.h. */
#define O_EXCL    0200
#define O_TRUNC   01000
#define O_APPEND  02000
#define O_CLOEXEC 02000000 /* FIXED (v4.5.0): P0-23 — close-on-exec open flag */

/* Open file description */
struct file {
    struct inode *inode;
    void         *private_data;
    off_t         offset;
    int           flags;
    int           refcount;     /* reference count for fork/clone sharing */
    /* FIXED (v4.6.0): RPT-§4.9 — the dentry this file was opened through.
     * vfs_open() pins it (dentry->refcount++) and vfs_close() releases the
     * pin.  v4.5.0 looked the dentry up through inode->dentry at close
     * time; that pointer can be cleared or reused by unlink/dentry
     * invalidation while the file is still open (UAF write).  NULL for
     * files that were not opened by path (pipes, internal). */
    struct dentry *dentry;
};

/* ============ FS initialization (from ramfs.c, embed.c) ============ */
struct super_block *ramfs_create(void);
int ramfs_add_file(const char *name, const char *content);
void embed_init(void);
void fs_init(void);

/* FIXED (v4.15.1): P3-14 — block device backing the mounted root
 * filesystem (NULL when the root is in-memory ramfs).  Used by the shell so
 * `fsck /` checks the real root device instead of falling back to a default. */
struct block_device;
struct block_device *fs_get_root_bdev(void);

/* Superblock: mounted filesystem */
struct super_block {
    const char     *fs_name;
    struct inode   *root;       /* root inode */
    struct dentry  *root_dentry; /* root dentry */
    void           *sb_data;    /* fs-specific data */
};

#endif /* FS_H */
