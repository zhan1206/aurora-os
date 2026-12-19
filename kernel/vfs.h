/*
 * vfs.h - Virtual File System interface
 *
 * Thread safety: All public VFS functions acquire the dentry lock
 * (vfs_lock) internally. Callers do not need to hold locks.
 *
 * Dentry cache: LRU-based eviction to prevent unbounded memory growth.
 * Maximum dentry count is configurable via MAX_DENTRIES (default 512).
 *
 * FIXED (v4.6.0): RPT-§4.9 / RPT-§10.1 — inode lifetime is owned by
 * struct inode::refcount, not by a parallel (dev,ino) cache array.  The
 * old MAX_INODE_CACHE dummy-entry cache (which tracked (0,0) entries and
 * still let vfs_iput() free inodes that dentries referenced) is gone.
 * See the protocol comment above struct inode in fs.h.
 */
#ifndef VFS_H
#define VFS_H

#include "fs.h"

/* Maximum number of cached dentries before LRU eviction */
#define MAX_DENTRIES  512

void vfs_init(void);
int vfs_mount_root(struct super_block *sb);

/*
 * vfs_mount: Mount a filesystem at a given path.
 * Creates a directory inode at the specified path (the parent must exist)
 * and associates it with the given super_block's root inode.
 * Returns 0 on success, -1 on failure.
 */
int vfs_mount(const char *path, struct super_block *sb);

/*
 * vfs_lookup: Resolve an absolute path to an inode (dentry-cached).
 *
 * Returns a BORROWED inode pointer: the dentry binding owns the reference
 * that keeps it alive, so callers may use it only while the dentry remains
 * cached.  Callers that need to hold an inode across an arbitrary window
 * must use vfs_lookup_ref() and release with vfs_iput().
 *
 * Symbolic links in the path (including the final component) are followed,
 * with a bounded depth; loops/over-depth fail with NULL.
 */
struct inode *vfs_lookup(const char *path);

/*
 * FIXED (v4.6.0): RPT-§10.1 — vfs_lookup_ref: like vfs_lookup() but the
 * returned inode carries one additional reference owned by the caller
 * (release with vfs_iput()).  Used by vfs_open()/vfs_mkdir()/... so the
 * inode cannot be evicted between path resolution and use, which was the
 * TOCTOU window of the old code.
 */
struct inode *vfs_lookup_ref(const char *path);

/*
 * FIXED (v4.6.0): RPT-§10.1 — vfs_lookup_nofollow: resolve a path WITHOUT
 * following a symbolic link in the final component (intermediate links are
 * still followed).  This is the readlink()/lstat() resolution mode.
 */
struct inode *vfs_lookup_nofollow(const char *path);

struct file *vfs_open(const char *path, int flags);
ssize_t vfs_read(struct file *filp, void *buf, size_t count);
ssize_t vfs_write(struct file *filp, const void *buf, size_t count);
int vfs_close(struct file *filp);
int vfs_file_dup(struct file *filp);
struct super_block *vfs_get_root_sb(void);

/* FIXED (v4.7.3): render /proc/mounts from the real mount registry. */
int vfs_list_mounts(char *buf, size_t size);

/*
 * vfs_mkdir: Create a directory at the given path.
 * The parent directory must exist and support mkdir.
 * Returns 0 on success, -1 on failure.
 */
int vfs_mkdir(const char *path);
int vfs_dir_writable(const struct inode *dir); /* FIXED (v4.13.0): AUDIT-P1-15 */

/*
 * vfs_symlink: create a symbolic link at @linkpath pointing at @target.
 * Both paths are KERNEL pointers (@target length excludes the NUL).
 * FIXED (v4.11.0): AUDIT-FOLLOWUP — the symlink syscalls previously built
 * the inode through vfs_open(O_CREAT), which cannot create, so creating a
 * link always failed with EACCES.  Returns 0 on success, -1 with errno.
 * FIXED (v4.14.0): P2-10 — links are only created on filesystems that can
 * persist inode->symlink_target across dentry eviction (ramfs/tmpfs, the
 * embedded-inode filesystems).  The ext2/FAT32 drivers have no symlink
 * read or create path, so vfs_symlink() now fails with EOPNOTSUPP there
 * instead of leaving an empty regular file behind.  Existing on-disk
 * symlinks on read-only squashfs images still resolve via lookup/readlink.
 */
int vfs_symlink(const char *target, int tlen, const char *linkpath);

/*
 * vfs_rmdir: Remove an empty directory.
 * Returns 0 on success, -1 on failure.
 */
int vfs_rmdir(const char *path);

/*
 * vfs_unlink: Remove a file (not a directory).
 * Returns 0 on success, -1 on failure.
 */
int vfs_unlink(const char *path);

/*
 * vfs_rename: Rename a file or directory.
 * oldpath and newpath must be on the same filesystem.
 * Returns 0 on success, -1 on failure.
 */
int vfs_rename(const char *oldpath, const char *newpath);

/*
 * FIXED (v4.5.1): P0-AT — reconstruct the absolute path of a dentry by
 * walking its parent chain up to the root.  Used by the *at syscall
 * family to resolve dirfd-relative paths.  Returns 0 on success, -1 if
 * the dentry is not reachable from the root or the path does not fit.
 * FIXED (v4.6.0): RPT-§10.1 — a path deeper than the supported component
 * count now fails instead of being silently truncated.
 */
int vfs_dentry_path(struct dentry *d, char *buf, size_t size);

/*
 * vfs_chmod: Change file mode (permissions).
 * Returns 0 on success, -1 on failure.
 */
int vfs_chmod(const char *path, int mode);

/*
 * vfs_ioctl: Device-specific control operation.
 * Returns 0 on success, -1 on failure.
 */
int vfs_ioctl(struct file *filp, int request, void *arg);

/*
 * vfs_dentry_evict: Evict unreferenced dentries from the cache.
 * vfs_dentry_evict_locked: Same but caller must hold vfs_lock (BUG-002 fix).
 * Automatically called when the dentry count exceeds MAX_DENTRIES.
 * Evicts LRU dentries (least recently used) first, skipping dentries with
 * active references (refcount > 1) and parents that still have cached
 * children.  Dropping a dentry also drops the inode reference it held.
 */
void vfs_dentry_evict(void);
void vfs_dentry_evict_locked(void);

/* Dentry cache statistics */
void vfs_dentry_stats(int *total, int *evicted);

/*
 * FIXED (v4.2.2): Inode reference helpers (reworked v4.6.0, RPT-§4.9)
 *
 * vfs_iget: Allocate a new VFS-owned inode with refcount == 1 and the
 *           given (dev,ino) identity.  The caller owns the reference and
 *           must release it with vfs_iput().  Filesystems that kmalloc
 *           their own inodes may keep doing so; the important part is
 *           refcount == 1 at creation (see fs.h).
 * vfs_iput: Release one inode reference.  The inode is destroyed when the
 *           count reaches zero and no dentry binding remains.
 */
struct inode *vfs_iget(uint32_t dev, uint32_t ino);
void vfs_iput(struct inode *inode);

#endif
