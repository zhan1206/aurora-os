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
    /* Directory operations (for directory inodes) */
    int (*lookup)(struct inode *dir, struct dentry *dentry);
    int (*create)(struct inode *dir, const char *name, int flags);
    int (*mkdir)(struct inode *dir, const char *name);
    int (*rmdir)(struct inode *dir, const char *name);
    int (*unlink)(struct inode *dir, const char *name);
    int (*rename)(struct inode *olddir, const char *oldname,
                  struct inode *newdir, const char *newname);
    int (*chmod)(struct inode *inode, int mode);
    int (*ioctl)(struct inode *inode, int request, void *arg);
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
     * their own inode (ext2/fat32/squashfs/procfs/sysfs/devtmpfs).  When
     * such an inode is not present in the vfs inode cache, vfs_iput()
     * frees inode+priv directly instead of leaking them.  Never set for
     * embedded inodes (ramfs/tmpfs embed struct inode in their node). */
    int              heap_allocated;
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
};

/* ============ FS initialization (from ramfs.c, embed.c) ============ */
struct super_block *ramfs_create(void);
int ramfs_add_file(const char *name, const char *content);
void embed_init(void);
void fs_init(void);

/* Superblock: mounted filesystem */
struct super_block {
    const char     *fs_name;
    struct inode   *root;       /* root inode */
    struct dentry  *root_dentry; /* root dentry */
    void           *sb_data;    /* fs-specific data */
};

#endif /* FS_H */
