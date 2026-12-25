/*
 * vfs.c - Virtual File System with dentry cache + multi-level paths
 *
 * Phase 2: LRU dentry eviction + thread-safe locking.
 *   - spinlock_t protects all dentry cache operations.
 *   - LRU linked list tracks access order; oldest unreferenced
 *     dentries are evicted when the cache exceeds MAX_DENTRIES.
 *   - vfs_dentry_evict() is called automatically from dentry_alloc()
 *     and can also be called explicitly via the shell's "vfs-evict" command.
 *
 * FIXED (v4.6.0): RPT-§4.9 — inode lifetime rewrite.  struct inode now
 * carries a real reference count (fs.h protocol).  vfs_close() only drops
 * the file's reference; vfs_iput() drops one reference and destroys the
 * inode only at zero with no dentry binding attached.  The v4.5.0 shortcut
 * ("heap_allocated inode not in the inode cache => kfree immediately")
 * freed inodes that dentries/pseudofs still pointed at (UAF/double-free);
 * it is gone, together with the fake (0,0)-keyed inode cache array.
 * FIXED (v4.6.0): RPT-§10.1 — RESOLVING wait path balanced, dentry eviction
 * checks children, mode 0 no longer means "no permission checks", rename
 * invalidates the dentry cache, filp->refcount is atomic, path depth over
 * the limit fails instead of partially resolving, symlinks are followed,
 * and dentry_path fails on overflow instead of truncating.
 */
#include "vfs.h"
#include "fs.h"
#include "include/log.h"
#include "include/errno.h"
#include "include/userspace.h"
#include "vfs_safe_copy.h"
#include "mem.h"
#include "sched.h"
#include <string.h>
#include <stdint.h>

static struct super_block *root_sb = NULL;
static struct dentry *root_dentry = NULL;

/* ================================================================
 * Dentry cache statistics
 * ================================================================ */
static int dentry_total = 0;    /* current number of cached dentries */
static int dentry_evicted = 0;  /* total evictions since boot */

/* ================================================================
 * VFS spinlock (protects all dentry cache operations)
 *
 * MCS queued lock (MCS-001, v4.5.1) via mcs_lock.h; vfs_lock is a
 * thin wrapper so the 37 call sites keep their name.
 *
 * FIXED (v4.6.0): RPT-§10.1 — the old comment claimed buddy_lock and
 * slab_lock are taken BEFORE vfs_lock.  The actual (and valid) order is
 * the opposite for allocation: the VFS may call kmalloc/kfree while
 * holding vfs_lock, so the nesting is vfs_lock -> slab_lock -> buddy_lock.
 * That is safe because neither allocator ever calls into the VFS (the
 * reverse edge does not exist); the comment now states the real order.
 * ================================================================ */
#include "mcs_lock.h"

static spinlock_t vfs_lock_ = {0};

static inline void vfs_lock(void) {
    spin_lock(&vfs_lock_);
}

static inline void vfs_unlock(void) {
    spin_unlock(&vfs_lock_);
}

/* ================================================================
 * Dentry LRU list
 *
 * Each dentry has an lru_prev/lru_next pointer.
 * The LRU list is a doubly-linked circular list.
 * The list head is a sentinel dentry (lru_head).
 * New dentries are added to the head (most recently used).
 * Eviction removes from the tail (least recently used).
 * ================================================================ */
static struct dentry lru_head;

static void lru_init(void) {
    lru_head.lru_prev = &lru_head;
    lru_head.lru_next = &lru_head;
}

static void lru_add(struct dentry *d) {
    /* Insert at head (most recently used) */
    d->lru_next = lru_head.lru_next;
    d->lru_prev = &lru_head;
    lru_head.lru_next->lru_prev = d;
    lru_head.lru_next = d;
}

static void lru_del(struct dentry *d) {
    /* Remove from LRU list */
    if (d->lru_prev && d->lru_next) {
        d->lru_prev->lru_next = d->lru_next;
        d->lru_next->lru_prev = d->lru_prev;
        d->lru_prev = NULL;
        d->lru_next = NULL;
    }
}

/* Move a dentry to the head of the LRU (mark as recently used) */
static void lru_touch(struct dentry *d) {
    lru_del(d);
    lru_add(d);
}

/* ================================================================
 * Dentry cache
 * ================================================================ */

static struct dentry *dentry_alloc(const char *name, struct dentry *parent) {
    struct dentry *d = (struct dentry *)kmalloc(sizeof(*d));
    if (!d) return NULL;
    memset(d, 0, sizeof(*d));

    /* Copy the name — we own the memory now, caller can free theirs */
    size_t name_len = 0;
    for (const char *p = name; *p; ++p) name_len++;
    char *name_copy = (char *)kmalloc(name_len + 1);
    if (!name_copy) {
        kfree(d);
        return NULL;
    }
    memcpy(name_copy, name, name_len + 1);
    d->name     = name_copy;
    d->parent   = parent;
    d->refcount = 1;
    d->access_count = 1;

    /* Count the new dentry BEFORE inserting it into the LRU: if the cache is
     * over the limit, eviction runs now and must never be able to pick the
     * dentry this function is about to return (it has no path reference
     * yet). */
    dentry_total++;

    /* Evict old dentries if cache is too large.
     *
     * FIXED (v4.1.4): Use vfs_dentry_evict_locked() instead of
     * vfs_dentry_evict() to avoid non-reentrant lock deadlock.
     * dentry_alloc() is called from vfs_lookup() which already holds
     * vfs_lock.  Calling vfs_dentry_evict() → vfs_lock() again would
     * deadlock on a non-reentrant spinlock.  (BUG-002 / 2.3)
     */
    if (dentry_total > MAX_DENTRIES) {
        vfs_dentry_evict_locked();
    }

    /* Insert at head (most recently used) after eviction succeeded. */
    lru_add(d);

    return d;
}

static void dentry_add_child(struct dentry *parent, struct dentry *child) {
    child->next = parent->child;
    parent->child = child;
    child->parent = parent;
}

/* Remove child from parent's child linked list. Must be called under vfs_lock. */
static void dentry_remove_child(struct dentry *child) {
    struct dentry *parent = child->parent;
    if (!parent) return;

    struct dentry **prev = &parent->child;
    struct dentry *cur = parent->child;
    while (cur) {
        if (cur == child) {
            *prev = cur->next;
            child->next = NULL;
            child->parent = NULL;
            return;
        }
        prev = &cur->next;
        cur = cur->next;
    }
}

static struct dentry *dentry_lookup_child(struct dentry *parent,
                                           const char *name) {
    struct dentry *d = parent->child;
    while (d) {
        if (d->name && strcmp(d->name, name) == 0)
            return d;
        d = d->next;
    }
    return NULL;
}

/* Dentries form a tree: a cached child points at its parent.  Freeing a
 * parent while children remain leaves their ->parent dangling.  Eviction
 * therefore never removes a dentry that still has children; the leaves
 * are evicted first (LRU order eventually reaches them). */

/* ================================================================
 * Inode reference protocol helpers (see fs.h for the full contract)
 *
 * All helpers below must be called with vfs_lock held.
 * ================================================================ */

/* Take one reference (saturating; a negative count is an uninitialised
 * legacy inode — treat it as zero before incrementing). */
static void inode_ref_locked(struct inode *inode) {
    if (!inode) return;
    if (inode->refcount < 0) inode->refcount = 0;
    if (inode->refcount < 0x7FFFFFFF) inode->refcount++;
}

/* Is this inode still the target of a live dentry binding? */
static int inode_bound_locked(struct inode *inode) {
    return inode->dentry != NULL && inode->dentry->inode == inode;
}

/* Destroy an inode whose last reference is gone (called without vfs_lock;
 * the inode is unreachable by then).  The filesystem container wins: if
 * ops->release_inode is provided it owns the whole allocation.  Otherwise
 * a heap_allocated inode is a plain VFS allocation. */
static void inode_release(struct inode *inode) {
    if (!inode) return;

    if (inode->ops && inode->ops->release_inode) {
        inode->ops->release_inode(inode);
        return;
    }
    if (inode->heap_allocated) {
        if (inode->symlink_target) {
            kfree(inode->symlink_target);
            inode->symlink_target = NULL;
        }
        if (inode->name) {
            kfree((void *)inode->name);
            inode->name = NULL;
        }
        if (inode->priv) {
            kfree(inode->priv);
            inode->priv = NULL;
        }
        kfree(inode);
        return;
    }
    /* Embedded inode without a release callback: the container layout is
     * unknown to the VFS, so it cannot be freed here.  Every embedded-inode
     * filesystem must provide release_inode (ramfs/tmpfs do). */
    log_printf(LOG_LEVEL_DEBUG,
               "VFS: inode %p reached refcount 0 with no release_inode\n",
               (void *)inode);
}

/* Bind a dentry to an inode and take the binding's reference.
 *
 * The creation reference of a heap-allocated inode returned by a
 * filesystem lookup is transferred to the binding (protocol rule 2), so
 * it is not incremented again.  Embedded inodes keep their filesystem
 * (directory-tree) reference, hence the binding takes an additional one.
 *
 * Also fills in the default permission mode for filesystems that never
 * set one (the disk filesystems before v4.6.0 left it at 0).
 */
static void inode_bind_locked(struct dentry *d, struct inode *inode) {
    if (!d || !inode) return;

    if (inode->heap_allocated) {
        /* Transfer the creator reference; if the filesystem did not
         * initialise it (legacy disk fs), promote the binding reference. */
        if (inode->refcount <= 0) inode->refcount = 1;
    } else {
        inode_ref_locked(inode);
    }

    d->inode = inode;
    inode->dentry = d;
    d->flags &= ~DENTRY_FLAG_NEGATIVE;   /* a bound dentry is positive */

    if (inode->mode == 0) {
        /* No mode set by the filesystem — apply the POSIX defaults instead
         * of the old "0 == skip permission checks" sentinel. */
        inode->mode = inode->is_dir ? 0755 : 0644;
    }
}

/* ================================================================
 * Inode allocation / reference API
 * ================================================================ */

/*
 * vfs_iget: Allocate a new VFS-owned inode with the given identity.
 * Returns it with refcount == 1 (the caller's reference).
 *
 * FIXED (v4.6.0): RPT-§10.1 — the old implementation searched/evicted a
 * (dev,ino) array whose entries were dummy inodes with (0,0) identity and
 * whose references were never released by vfs_close/vfs_dentry_evict;
 * lookups then threw the return value away.  That cache was decorative and
 * was the structural cause of the §4.9 UAF.  Inode lifetime is now owned by
 * struct inode::refcount alone; this function just allocates.
 */
struct inode *vfs_iget(uint32_t dev, uint32_t ino) {
    struct inode *inode = (struct inode *)kmalloc(sizeof(*inode));
    if (!inode) return NULL;
    memset(inode, 0, sizeof(*inode));
    inode->dev             = dev;
    inode->ino             = ino;
    inode->mode            = 0644;
    inode->heap_allocated  = 1;
    inode->refcount        = 1;
    return inode;
}

/*
 * vfs_iput: Release one inode reference.
 *
 * The inode is destroyed only when the count reaches zero AND no dentry
 * binding remains (protocol rule 6).  Destruction happens outside vfs_lock
 * so filesystem release callbacks may take their own locks.
 */
void vfs_iput(struct inode *inode) {
    if (!inode) return;

    int release = 0;
    vfs_lock();
    if (inode->refcount > 0) {
        inode->refcount--;
    }
    if (inode->refcount <= 0 && !inode_bound_locked(inode)) {
        release = 1;
    }
    vfs_unlock();

    if (release) {
        inode_release(inode);
    }
}

/* ================================================================
 * VFS init
 * ================================================================ */

static void dentry_stats_reset(void);

void vfs_init(void) {
    root_sb    = NULL;
    root_dentry = NULL;
    lru_init();
    dentry_stats_reset();
}

static void dentry_stats_reset(void) {
    dentry_total = 0;
    dentry_evicted = 0;
}

struct super_block *vfs_get_root_sb(void) {
    return root_sb;
}

/* ================================================================
 * Mount registry (FIXED v4.7.3, audit B-07)
 *
 * /proc/mounts used to be two hard-coded lines.  Every vfs_mount*() now
 * records its mount point here, and /proc/mounts is rendered from this
 * table, so the file reflects what is actually mounted (/, /proc, /dev,
 * /sys, /tmp, ...).
 * ================================================================ */
#define VFS_MAX_MOUNTS 16
struct vfs_mount_rec {
    char path[64];
    struct super_block *sb;
};
static struct vfs_mount_rec g_mounts[VFS_MAX_MOUNTS];
static int g_mount_count = 0;

static void vfs_mount_record(const char *path, struct super_block *sb) {
    if (!path || !sb) return;
    for (int i = 0; i < g_mount_count; i++) {
        if (strcmp(g_mounts[i].path, path) == 0) {   /* remount: replace */
            g_mounts[i].sb = sb;
            return;
        }
    }
    if (g_mount_count >= VFS_MAX_MOUNTS) return;
    size_t n = 0;
    while (path[n] && n < sizeof(g_mounts[0].path) - 1) {
        g_mounts[g_mount_count].path[n] = path[n];
        n++;
    }
    g_mounts[g_mount_count].path[n] = '\0';
    g_mounts[g_mount_count].sb = sb;
    g_mount_count++;
}

/* Render /proc/mounts content: "<dev> <path> <type> rw 0 0" per mount. */
int vfs_list_mounts(char *buf, size_t size) {
    if (!buf || size < 32) return -1;
    size_t len = 0;
    for (int i = 0; i < g_mount_count; i++) {
        struct super_block *sb = g_mounts[i].sb;
        const char *fs = (sb && sb->fs_name) ? sb->fs_name : "unknown";
        const char *dev = strcmp(g_mounts[i].path, "/") == 0 ? "rootfs" : fs;
        char line[160];
        /* FIXED (v4.14.0): P2-11 — snprintf() returns the length the whole
         * line WOULD have needed, not the number of bytes stored.  The old
         * code fed that value straight into the copy loop below, so a line
         * longer than 159 bytes made it read past the end of this stack
         * buffer.  Clamp the usable length to what was actually written. */
        int n = snprintf(line, sizeof(line), "%s %s %s rw 0 0\n",
                         dev, g_mounts[i].path, fs);
        if (n <= 0) continue;
        size_t line_len = (size_t)n;
        if (line_len >= sizeof(line)) line_len = sizeof(line) - 1;
        for (size_t k = 0; k < line_len && len + 1 < size; k++)
            buf[len++] = line[k];
    }
    buf[len] = '\0';
    return (int)len;
}

int vfs_mount_root(struct super_block *sb) {
    if (!sb || !sb->root) return -1;
    root_sb = sb;

    /* Create root dentry */
    root_dentry = dentry_alloc("/", NULL);
    if (!root_dentry) {
        root_sb = NULL;
        return -1;
    }
    vfs_lock();
    inode_bind_locked(root_dentry, sb->root);
    vfs_unlock();
    sb->root->dentry = root_dentry;
    sb->root_dentry  = root_dentry;

    vfs_mount_record("/", sb);
    log_printf(LOG_LEVEL_INFO, "VFS: mounted root fs '%s'\n", sb->fs_name);
    return 0;
}

/*
 * vfs_mount: Mount a filesystem at a subdirectory path.
 *
 * Resolves the parent directory of the mount point, creates a dentry
 * for the mount point name, and associates it with the superblock's
 * root inode.  The parent directory must already exist (e.g., "/").
 *
 * Example: vfs_mount("/proc", procfs_sb) mounts procfs at /proc.
 */
int vfs_mount(const char *path, struct super_block *sb) {
    if (!root_sb || !root_dentry || !path || !sb || !sb->root)
        return -1;
    if (path[0] != '/')
        return -1;

    /* Find the last slash in the path */
    const char *last_slash = NULL;
    for (const char *p = path; *p; p++) {
        if (*p == '/') last_slash = p;
    }
    /* Since path[0] == '/', last_slash is always at least path */

    const char *mount_name;
    struct inode *parent_inode;

    /* FIXED (v4.4.5): P2-07 — vfs_mount: support nested mount points
     * Previously only root-level mounts (e.g., /proc, /tmp) were supported.
     * Now supports nested mounts like /mnt/data by resolving intermediate
     * path components. */
    if (last_slash != path) {
        /* Nested mount: /mnt/data → parent=/mnt, mount_name=data */
        size_t parent_len = (size_t)(last_slash - path);
        if (parent_len == 0) parent_len = 1;
        char parent_path[256];
        if (parent_len >= sizeof(parent_path)) return -1;
        memcpy(parent_path, path, parent_len);
        parent_path[parent_len] = '\0';
        if (parent_len == 1) parent_path[0] = '/';

        mount_name = last_slash + 1;
        if (*mount_name == '\0') return -1;

        /* FIXED (v4.6.0): RPT-§4.9 — hold a reference on the parent while
         * the mount works on it (vfs_lookup alone is a borrowed pointer). */
        parent_inode = vfs_lookup_ref(parent_path);
        if (!parent_inode) {
            log_printf(LOG_LEVEL_WARN, "VFS: mount parent '%s' not found\n", parent_path);
            return -1;
        }
    } else {
        /* Root-level mount: /proc, /dev — parent is the root inode */
        mount_name = path + 1;
        if (*mount_name == '\0') return -1;
        parent_inode = vfs_lookup_ref("/");
        if (!parent_inode) return -1;
    }

    vfs_lock();

    if (!parent_inode->dentry || parent_inode->dentry->inode != parent_inode) {
        vfs_unlock();
        vfs_iput(parent_inode);
        log_printf(LOG_LEVEL_WARN, "VFS: mount parent lost its dentry\n");
        return -1;
    }
    struct dentry *parent_dentry = parent_inode->dentry;

    /* FIXED (v4.14.0): P1-2 / hardening — vfs_lookup_ref() pins the parent
     * INODE, not its dentry.  dentry_alloc() below runs the LRU evictor
     * while this function still needs parent_dentry as the new dentry's
     * parent and child-list anchor; without a dentry reference the evictor
     * could free it (positive, no children yet, refcount == 1) and the
     * mount would link the new dentry under freed memory.  Pin the parent
     * dentry across the mount; after dentry_add_child() the child link
     * keeps it non-evictable on its own. */
    int parent_dentry_pinned = 0;
    if (parent_dentry->refcount < 0x7FFFFFFF) {
        parent_dentry->refcount++;
        parent_dentry_pinned = 1;
    }

    /* Check if already mounted.  A stale NEGATIVE dentry (a cached lookup
     * miss from before the filesystem was mounted) must not block the
     * mount forever: drop it and create the real mount point.  Anything
     * positive or in active use still rejects the mount. */
    struct dentry *existing = dentry_lookup_child(parent_dentry, mount_name);
    if (existing) {
        int evictable = (!existing->inode &&
                         !(existing->flags & DENTRY_FLAG_RESOLVING) &&
                         existing->refcount <= 1 &&
                         !(existing->flags & DENTRY_FLAG_MOUNT));
        if (!evictable) {
            if (parent_dentry_pinned && parent_dentry->refcount > 0)
                parent_dentry->refcount--;
            vfs_unlock();
            vfs_iput(parent_inode);
            log_printf(LOG_LEVEL_WARN, "VFS: mount point '%s' already exists\n", path);
            return -1;
        }
        /* FIXED (v4.14.0): P1-2 — a negative dentry may still own cached
         * children (lookup("/a/b") cached "b" under "a", then unlink +
         * rmdir invalidated "a" without trimming its subtree).  Freeing
         * such a dentry here left every child's ->parent pointing at freed
         * heap (UAF when the child is later evicted or ".." is walked).
         * Use the same policy as vfs_dentry_evict_locked(): never free a
         * node that still has children.  Unlink it from the parent's child
         * list so the new mount dentry can take the name, but keep the
         * retired node in the LRU; the evictor reclaims the leaves first
         * and then this node once it has no children left.  Its children's
         * ->parent therefore keeps pointing at a live dentry throughout. */
        dentry_remove_child(existing);
        if (existing->child != NULL) {
            log_printf(LOG_LEVEL_WARN,
                       "VFS: mount point '%s': retired stale negative dentry "
                       "with cached children\n", path);
        } else {
            /* FIXED (v4.6.0): RPT-§10.1 — negative dentry no longer blocks mount */
            lru_del(existing);
            if (existing->name) kfree((void *)existing->name);
            kfree(existing);
            dentry_total--;
            dentry_evicted++;
        }
    }

    /* Create dentry for the mount point */
    struct dentry *mount_dentry = dentry_alloc(mount_name, parent_dentry);
    if (!mount_dentry) {
        if (parent_dentry_pinned && parent_dentry->refcount > 0)
            parent_dentry->refcount--;
        vfs_unlock();
        vfs_iput(parent_inode);
        return -1;
    }

    /* Associate with the superblock's root inode.  For heap-allocated
     * filesystem roots the creation reference becomes the mount binding's
     * reference; embedded roots gain one (see fs.h protocol). */
    inode_bind_locked(mount_dentry, sb->root);
    sb->root->dentry = mount_dentry;
    sb->root_dentry = mount_dentry;

    /* Mark this dentry as a mount point so vfs_dentry_evict() never frees
     * it: the inode is the super_block's root inode and freeing it would
     * leave a dangling pointer in sb->root. */
    mount_dentry->flags |= DENTRY_FLAG_MOUNT;

    /* Add to parent's children */
    dentry_add_child(parent_dentry, mount_dentry);
    if (parent_dentry_pinned && parent_dentry->refcount > 0)
        parent_dentry->refcount--;
    vfs_unlock();

    vfs_iput(parent_inode);

    vfs_mount_record(path, sb);
    log_printf(LOG_LEVEL_INFO, "VFS: mounted '%s' at '%s'\n", sb->fs_name, path);
    return 0;
}

/* ================================================================
 * vfs_dentry_evict: LRU-based dentry eviction
 *
 * Evicts unreferenced dentries from the tail of the LRU list.
 * Evicted dentries are freed and the inode reference held by the binding
 * is dropped (the inode is destroyed only if that was its last reference).
 * Evicts at most 16 dentries per call to avoid long lock hold times.
 * ================================================================ */
void vfs_dentry_evict(void) {
    vfs_lock();
    vfs_dentry_evict_locked();
    vfs_unlock();
}

/*
 * vfs_dentry_evict_locked: Internal eviction without lock acquisition.
 * Caller must hold vfs_lock.  Used by dentry_alloc() to avoid
 * non-reentrant lock deadlock when called from vfs_lookup().
 * (BUG-002 / 2.3)
 */
void vfs_dentry_evict_locked(void) {
    int evicted_this_round = 0;
    int max_evict = 16;

    struct dentry *d = lru_head.lru_prev;  /* start from tail (oldest) */
    while (d != &lru_head && evicted_this_round < max_evict) {
        struct dentry *prev = d->lru_prev;

        if (d == root_dentry || (d->flags & DENTRY_FLAG_MOUNT)) {
            d = prev;
            continue;
        }

        /* FIXED (v4.6.0): RPT-§10.1 — never evict a dentry that still has
         * cached children: the children's ->parent would dangle and a later
         * ".." walk (or the eviction of the child itself) would UAF. */
        if (d->child != NULL) {
            d = prev;
            continue;
        }

        /* A dentry currently being resolved by another CPU must not be
         * freed under that lookup's feet. */
        if (d->flags & DENTRY_FLAG_RESOLVING) {
            d = prev;
            continue;
        }

        /* refcount > 1 means an open file (or an in-flight path walk) holds
         * the dentry; refcount == 1 is the plain cache reference and is
         * evictable.  Negative dentries are cache entries too and are
         * reclaimed the same way. */
        if (d->refcount > 1) {
            d = prev;
            continue;
        }

        /* Remove from LRU list and from the parent's child list. */
        lru_del(d);
        dentry_remove_child(d);

        /* FIXED (v4.6.0): RPT-§4.9 — drop the inode reference that this
         * dentry binding held.  Clear the back-pointer first so the iput
         * really is the last owner (the old code kept inode->dentry and
         * then freed the inode). */
        if (d->inode) {
            struct inode *inode = d->inode;
            d->inode = NULL;
            if (inode->dentry == d) inode->dentry = NULL;
            vfs_iput(inode);
        }

        /* Free the name */
        if (d->name) {
            kfree((void *)d->name);
        }

        kfree(d);
        dentry_total--;
        dentry_evicted++;
        evicted_this_round++;

        d = prev;
    }

    if (evicted_this_round > 0) {
        log_printf(LOG_LEVEL_DEBUG, "VFS: evicted %d dentries (total=%d, evicted=%d)\n",
                   evicted_this_round, dentry_total, dentry_evicted);
    }
}

void vfs_dentry_stats(int *total, int *evicted) {
    if (total)   *total   = dentry_total;
    if (evicted) *evicted = dentry_evicted;
}

/* ================================================================
 * Path resolution
 *
 * FIXED (v4.6.0): RPT-§10.1 — rewritten:
 *   - depth over the limit returns NULL (with ENAMETOOLONG), never a
 *     partially resolved inode;
 *   - the RESOLVING spin-wait is lock-balanced (the extra vfs_unlock()
 *     that panicked the MCS lock is gone) and retries no longer bump the
 *     component depth twice;
 *   - symbolic links are followed with a bounded depth, both final and
 *     intermediate;
 *   - ".." navigation takes references so the parent cannot be evicted,
 *     and non-directory intermediates fail with ENOTDIR;
 *   - the final inode keeps a path reference through the last component,
 *     so vfs_lookup_ref() has no eviction window (the old vfs_open TOCTOU).
 * ================================================================ */

/* Maximum number of components accepted in one path */
#define VFS_MAX_COMPONENTS   64
/* Maximum number of symlinks followed while resolving one lookup */
#define VFS_MAX_SYMLINKS     8
/* Path buffer used for symlink expansion (kernel paths are <= 255 bytes
 * through the syscall layer; internal callers stay well below this). */
#define VFS_PATHBUF_SIZE     512

/* Check if a path component is ".." (parent directory navigation).
 * Returns 1 for "..", 2 for ".", 0 for normal names. */
/* FIXED (v4.3.8): VFS-001 — Support ".." parent directory navigation.
 * Previously ".." was rejected as path traversal.  Now we allow it
 * by navigating to the parent dentry during path resolution. */
static int is_special_component(const char *name, size_t len) {
    if (len == 1 && name[0] == '.') return 2;  /* "." : current directory */
    if (len == 2 && name[0] == '.' && name[1] == '.') return 1;  /* ".." : parent */
    return 0;
}

/* Set the per-task errno when there is a current task (VFS is also called
 * from the early boot path before the first task exists). */
static void vfs_set_errno(int err) {
    if (current) current->t_errno = err;
}

/* FIXED (v4.15.1): P1-F — forward declaration for the search-permission
 * check in vfs_lookup_common (defined below with the other DAC helpers). */
static int vfs_access_bits(const struct inode *inode);

/*
 * vfs_lookup_common:
 * @path:        absolute path to resolve
 * @follow_final: follow a symlink in the final component
 * @take_ref:    return the inode with one extra reference for the caller
 *
 * Returns the final inode (borrowed unless take_ref), or NULL.
 */
static struct inode *vfs_lookup_common(const char *path_in, int follow_final,
                                       int take_ref) {
    if (!root_sb || !root_dentry) return NULL;
    if (!path_in || path_in[0] != '/') {
        vfs_set_errno(ENOENT);
        return NULL;
    }

    char pathbuf[VFS_PATHBUF_SIZE];
    char newbuf[VFS_PATHBUF_SIZE];
    size_t plen = strlen(path_in);
    if (plen >= sizeof(pathbuf)) {
        log_printf(LOG_LEVEL_WARN, "VFS: path too long (%zu bytes)\n", plen);
        vfs_set_errno(ENAMETOOLONG);
        return NULL;
    }
    memcpy(pathbuf, path_in, plen + 1);
    char *path = pathbuf;

    int symlinks = 0;

restart_path:
    {
        struct dentry *cur = root_dentry;
        int cur_ref_held = 0;      /* is `cur` pinned by our path reference? */
        /* FIXED (v4.13.0): AUDIT-P1-16 — an inode reference pinning
         * cur->inode while the walk uses it without vfs_lock (filesystem
         * lookup callback, symlink_target / is_dir reads after unlock).
         * Without it, a concurrent unlink/rmdir invalidated the dentry,
         * cleared child->inode and vfs_iput() freed the inode under us. */
        struct inode *cur_ino_pin = NULL;
        struct inode *old_ino_pin = NULL;
        int depth = 0;
        const char *p = path + 1;  /* skip leading '/' */

        while (*p) {
            while (*p == '/') p++;
            if (!*p) break;

            /* Extract next component name */
            const char *start = p;
            while (*p && *p != '/') p++;
            size_t len = (size_t)(p - start);
            if (len == 0) continue;
            if (len > 255) {
                vfs_set_errno(ENAMETOOLONG);
                goto fail;
            }
            if (++depth > VFS_MAX_COMPONENTS) {
                /* FIXED (v4.6.0): RPT-§10.1 — no partial resolution */
                log_printf(LOG_LEVEL_WARN, "VFS: path has more than %d components\n",
                           VFS_MAX_COMPONENTS);
                vfs_set_errno(ENAMETOOLONG);
                goto fail;
            }

            /*
             * FIXED (v4.15.1): P1-F — POSIX search (X) permission on every
             * directory traversed during path resolution.  The walk used to
             * check permissions only on the final node (vfs_open) and W|X of
             * the parent for mutations, never X on intermediate directories:
             * open("/home/alice/public.txt") succeeded straight through a
             * 0700 /home/alice owned by someone else.  Here `cur` is the
             * directory whose entry is about to be looked up; it must be
             * searchable by the caller's filesystem identity (root/fsuid 0
             * bypasses via vfs_access_bits).  "." and ".." are checked too:
             * resolving either requires search permission on the directory.
             */
            if (cur->inode && cur->inode->is_dir &&
                !(vfs_access_bits(cur->inode) & 1)) {
                vfs_set_errno(EACCES);
                goto fail;
            }

            /* FIXED (v4.3.8): VFS-001 — Handle ".." and "." components.
             * ".." navigates to the parent dentry.  If already at root,
             * ".." stays at root (POSIX behavior). */
            int special = is_special_component(start, len);
            if (special == 1) {
                vfs_lock();
                struct dentry *par = cur->parent;
                if (par) {
                    /* The root dentry is immortal (never evicted), so it
                     * needs no path reference; incrementing it would leak
                     * a reference on every ".." that lands on the root. */
                    int track_parent = (par != root_dentry);
                    if (track_parent && par->refcount < 0x7FFFFFFF)
                        par->refcount++;
                    if (cur_ref_held && cur->refcount > 0) cur->refcount--;
                    old_ino_pin = cur_ino_pin;
                    cur_ino_pin = NULL;
                    if (par->inode) {
                        inode_ref_locked(par->inode);
                        cur_ino_pin = par->inode;
                    }
                    cur = par;
                    cur_ref_held = track_parent;
                }
                vfs_unlock();
                if (old_ino_pin) vfs_iput(old_ino_pin);
                continue;
            }
            if (special == 2) {
                continue;  /* "." — stay in the current directory */
            }

            char name[256];
            memcpy(name, start, len);
            name[len] = '\0';

            const char *q = p;
            while (*q == '/') q++;
            int is_final = (*q == '\0');

            int retry = 0;
        retry_component:
            vfs_lock();
            struct dentry *child = dentry_lookup_child(cur, name);

            /* FIXED (v4.13.0): AUDIT-P2-18 — also wait while a NEGATIVE
             * dentry is being resolved: the old `child->inode &&` test let a
             * second lookup run the filesystem callback concurrently on the
             * same not-yet-populated dentry (two inodes created, one leaked). */
            if (child && (child->flags & DENTRY_FLAG_RESOLVING)) {
                /* FIXED (v4.5.0): P1-LOOKUP-RACE — another task is inside the
                 * filesystem lookup callback for this dentry; handing out the
                 * half-initialized inode is a use-after-init bug.  Bounded
                 * spin-wait; fail the lookup rather than return a broken
                 * inode.  FIXED (v4.6.0): RPT-§10.1 — every iteration of the
                 * old loop was already balanced; the unconditional
                 * vfs_unlock() after the loop released a lock this path did
                 * not hold and panic'd the MCS lock.  One balanced wait only.
                 */
                vfs_unlock();
                if (++retry > VFS_MAX_COMPONENTS) {
                    vfs_set_errno(EAGAIN);
                    goto fail;
                }
                int resolved = 0;
                for (int spin = 0; spin < 1000; spin++) {
                    asm volatile ("pause");
                    vfs_lock();
                    resolved = !(child->flags & DENTRY_FLAG_RESOLVING);
                    vfs_unlock();
                    if (resolved) break;
                }
                if (!resolved) {
                    vfs_set_errno(EAGAIN);
                    goto fail;
                }
                goto retry_component;   /* depth counted once per component */
            }

            struct inode *resolved_inode;
            if (child && child->inode) {
                /* Cache hit: take a path reference (protects the inode
                 * through an unlocked symlink walk / final return), replace
                 * the previous path reference and mark the dentry hot. */
                child->access_count++;
                lru_touch(child);
                if (child->refcount < 0x7FFFFFFF) child->refcount++;
                if (cur_ref_held && cur->refcount > 0) cur->refcount--;
                /* FIXED (v4.13.0): AUDIT-P1-16 — pin the inode itself, not
                 * only its dentry; see cur_ino_pin. */
                inode_ref_locked(child->inode);
                old_ino_pin = cur_ino_pin;
                cur_ino_pin = child->inode;
                resolved_inode = child->inode;
                vfs_unlock();
                if (old_ino_pin) vfs_iput(old_ino_pin);
                cur = child;
                cur_ref_held = 1;
            } else {
                /* Cache miss.  Reuse the (possibly negative) dentry. */
                if (!child) {
                    child = dentry_alloc(name, cur);
                    if (!child) {
                        vfs_unlock();
                        vfs_set_errno(ENOMEM);
                        goto fail;
                    }
                    dentry_add_child(cur, child);
                }

                /* Pin the dentry while the fs lookup callback runs without
                 * the VFS lock, and publish RESOLVING so concurrent lookups
                 * of the same name wait instead of using a ghost inode. */
                if (child->refcount < 0x7FFFFFFF) child->refcount++;
                child->flags |= DENTRY_FLAG_RESOLVING;
                vfs_unlock();

                int lookup_ret = -1;
                if (cur->inode && cur->inode->is_dir && cur->inode->ops &&
                    cur->inode->ops->lookup) {
                    lookup_ret = cur->inode->ops->lookup(cur->inode, child);
                }

                vfs_lock();
                child->flags &= ~DENTRY_FLAG_RESOLVING;
                if (lookup_ret < 0 || !child->inode) {
                    /* FIXED (v4.3.7): BUG-2A — check the filesystem lookup
                     * return value; a failed lookup with a ghost inode is a
                     * negative dentry. */
                    if (child->inode) {
                        struct inode *ghost = child->inode;
                        child->inode = NULL;
                        if (ghost->dentry == child) ghost->dentry = NULL;
                        if (ghost->heap_allocated) vfs_iput(ghost);
                    }
                    child->flags |= DENTRY_FLAG_NEGATIVE;
                    if (child->refcount > 0) child->refcount--;
                    if (cur_ref_held && cur->refcount > 0) cur->refcount--;
                    cur_ref_held = 0;   /* fail path must not drop it again */
                    vfs_unlock();
                    vfs_set_errno(ENOENT);
                    goto fail;
                }

                struct inode *ino = child->inode;
                inode_bind_locked(child, ino);
                if (cur_ref_held && cur->refcount > 0) cur->refcount--;
                /* FIXED (v4.13.0): AUDIT-P1-16 — pin the freshly bound inode */
                inode_ref_locked(ino);
                old_ino_pin = cur_ino_pin;
                cur_ino_pin = ino;
                resolved_inode = ino;
                vfs_unlock();
                if (old_ino_pin) vfs_iput(old_ino_pin);
                cur = child;
                cur_ref_held = 1;
            }

            /* --- symbolic link handling --- */
            if (resolved_inode && resolved_inode->symlink_target &&
                !(is_final && !follow_final)) {
                if (++symlinks > VFS_MAX_SYMLINKS) {
                    /* FIXED (v4.15.0): P3-4 — symbol-loop exhaustion is ELOOP,
                     * not ENAMETOOLONG (which is about component length). */
                    vfs_set_errno(ELOOP);
                    goto fail;
                }
                const char *target = resolved_inode->symlink_target;
                size_t tlen = strlen(target);
                const char *rest = p;   /* '/' or '\0' */
                size_t rest_len = strlen(rest);
                size_t nlen;

                if (tlen == 0) {
                    vfs_set_errno(ENOENT);
                    goto fail;
                }

                if (target[0] == '/') {
                    nlen = tlen + rest_len;
                    if (nlen >= sizeof(newbuf)) {
                        vfs_set_errno(ENAMETOOLONG);
                        goto fail;
                    }
                    memcpy(newbuf, target, tlen);
                    memcpy(newbuf + tlen, rest, rest_len + 1);
                } else {
                    /* Relative target: resolve from the symlink's directory,
                     * i.e. the path prefix up to (and including) the slash
                     * before this component. */
                    size_t prefix_len = (size_t)(start - path);
                    nlen = prefix_len + tlen + rest_len;
                    if (nlen >= sizeof(newbuf)) {
                        vfs_set_errno(ENAMETOOLONG);
                        goto fail;
                    }
                    memcpy(newbuf, path, prefix_len);
                    memcpy(newbuf + prefix_len, target, tlen);
                    memcpy(newbuf + prefix_len + tlen, rest, rest_len + 1);
                }

                /* Drop the path reference before restarting the walk; the
                 * resolved path bytes are already in newbuf. */
                if (cur_ref_held) {
                    vfs_lock();
                    if (cur->refcount > 0) cur->refcount--;
                    vfs_unlock();
                    cur_ref_held = 0;
                }
                if (cur_ino_pin) { vfs_iput(cur_ino_pin); cur_ino_pin = NULL; }
                memcpy(pathbuf, newbuf, nlen + 1);
                path = pathbuf;
                goto restart_path;
            }

            if (!is_final && !resolved_inode->is_dir) {
                vfs_set_errno(ENOTDIR);
                goto fail;
            }
        }

        /* End of path: `cur` is the final dentry. */
        struct inode *result = cur->inode;
        if (result && take_ref) {
            vfs_lock();
            inode_ref_locked(result);
            vfs_unlock();
        }
        if (cur_ref_held) {
            vfs_lock();
            if (cur->refcount > 0) cur->refcount--;
            vfs_unlock();
        }
        if (cur_ino_pin) { vfs_iput(cur_ino_pin); cur_ino_pin = NULL; }
        return result;

    fail:
        if (cur_ref_held) {
            vfs_lock();
            if (cur->refcount > 0) cur->refcount--;
            vfs_unlock();
        }
        if (cur_ino_pin) { vfs_iput(cur_ino_pin); cur_ino_pin = NULL; }
        return NULL;
    }
}

struct inode *vfs_lookup(const char *path) {
    return vfs_lookup_common(path, 1, 0);
}

struct inode *vfs_lookup_ref(const char *path) {
    return vfs_lookup_common(path, 1, 1);
}

struct inode *vfs_lookup_nofollow(const char *path) {
    return vfs_lookup_common(path, 0, 0);
}

/* ================================================================
 * vfs_open / vfs_read / vfs_write / vfs_close
 * ================================================================ */

/*
 * vfs_access_bits — the permission class that applies to the caller.
 *
 * FIXED (v4.11.0): AUDIT-P2-25 — the old check tested "any of the 0444/0222
 * bits", so a file created with mode 0700 was readable (and a 0444 file
 * writable) by every user, and the per-inode uid/gid fields had no consumer
 * at all.  POSIX semantics are now applied: root bypasses the permission
 * bits, otherwise the owner/group/other class selected by the caller's
 * effective ids is the only one that decides (no fallback from owner to
 * group, as POSIX specifies).  A kernel-internal open (no current task, e.g.
 * mount-time file creation) is allowed.
 */
static int vfs_access_bits(const struct inode *inode) {
    struct task_struct *t = current;
    if (!t) return 7;
    /*
     * FIXED (v4.15.0): P2-9 — DAC must use the filesystem identity
     * (fsuid/fsgid), not the effective identity: inode ownership is
     * recorded from fsuid/fsgid at creation, and setfsuid()/setfsgid()
     * exist precisely to switch the identity used for filesystem access.
     * The old check let a root task after setfsuid(1000) keep the root DAC
     * bypass and made "filesystem identity switch" a misnomer.
     */
    if (t->fsuid == 0) return 7;             /* fsuid 0: DAC bypass (POSIX) */
    if ((int)t->fsuid == inode->uid) return (inode->mode >> 6) & 7;
    if ((int)t->fsgid == inode->gid) return (inode->mode >> 3) & 7;
    return inode->mode & 7;
}

/*
 * FIXED (v4.13.0): AUDIT-P1-15 — directory mutation authority.  The mode
 * bits were only enforced by vfs_open(); mkdir/unlink/rmdir/rename/create
 * never looked at the parent directory at all, so any euid could create or
 * delete entries in a 0555 directory or unlink a mode-0000 file.
 * POSIX requires write AND search permission on the containing directory.
 */
int vfs_dir_writable(const struct inode *dir) {
    if (!dir || !dir->is_dir) return 0;
    int bits = vfs_access_bits(dir);
    return (bits & 3) == 3;   /* W | X */
}

struct file *vfs_open(const char *path, int flags) {
    /* FIXED (v4.6.0): RPT-§10.1 — resolve with a held inode reference.  The
     * old code did vfs_lookup() (borrowed) and only later touched
     * inode->dentry/refcount; in between another CPU could evict the dentry
     * and free the inode (UAF write).  The reference makes the window safe. */
    struct inode *inode = vfs_lookup_ref(path);
    if (!inode) return NULL;

    /* FIXED (v4.6.0): RPT-§10.1 — mode is no longer a 0-sentinel.  Every
     * inode has a real mode (filesystems set it at creation; the VFS
     * applies 0644/0755 defaults at bind time for disk filesystems).
     * Therefore chmod(path, 0000) really denies access instead of
     * re-opening the file to everyone.  O_ACCMODE decoding was wrong for
     * O_RDWR (it tested the value as a bitmask and skipped the read bit). */
    {
        /* FIXED (v4.11.0): AUDIT-P2-25 — owner/group/other class check
         * instead of "any bit set".  See vfs_access_bits(). */
        int access_mode = flags & 3;   /* O_ACCMODE */
        int bits = vfs_access_bits(inode);
        if ((access_mode == O_RDONLY || access_mode == O_RDWR) &&
            (bits & 4) == 0) {
            vfs_iput(inode);
            vfs_set_errno(EACCES);
            return NULL;
        }
        if ((access_mode == O_WRONLY || access_mode == O_RDWR) &&
            (bits & 2) == 0) {
            vfs_iput(inode);
            vfs_set_errno(EACCES);
            return NULL;
        }
        /* FIXED (v4.15.1): P3-13 — POSIX: opening a directory for writing
         * fails with EISDIR; O_RDONLY stays allowed.  Previously a directory
         * could be opened O_WRONLY (only write() failed later, with whatever
         * stale errno was left) and O_CREAT/O_TRUNC paths did not check the
         * type here either. */
        if (inode->is_dir && (access_mode == O_WRONLY || access_mode == O_RDWR)) {
            vfs_iput(inode);
            vfs_set_errno(EISDIR);
            return NULL;
        }
    }

    struct file *filp = (struct file *)kmalloc(sizeof(*filp));
    if (!filp) {
        vfs_iput(inode);
        return NULL;
    }
    memset(filp, 0, sizeof(*filp));
    filp->inode    = inode;
    filp->flags    = flags;
    filp->refcount = 1;

    /* Pin the dentry this file was opened through (see struct file::dentry).
     * vfs_close() releases this pin regardless of what happens to
     * inode->dentry later (unlink invalidation, rename, eviction). */
    vfs_lock();
    if (inode->dentry && inode->dentry->inode == inode) {
        if (inode->dentry->refcount < 0x7FFFFFFF) inode->dentry->refcount++;
        filp->dentry = inode->dentry;
    }
    vfs_unlock();

    /* Call filesystem-specific open() if available.  The inode is already
     * referenced, so the callback may block/lock freely. */
    if (inode->ops && inode->ops->open) {
        if (inode->ops->open(inode, filp) < 0) {
            if (filp->dentry) {
                vfs_lock();
                if (filp->dentry->refcount > 0) filp->dentry->refcount--;
                vfs_unlock();
            }
            vfs_iput(inode);
            kfree(filp);
            return NULL;
        }
    }

    return filp;
}

/*
 * vfs_is_user_addr: Returns 1 if ptr is in user space, 0 otherwise.
 *
 * FIXED (v4.6.0): RPT-§4.1 — the kernel identity-maps physical 0-1GiB and
 * keeps its own stacks/heap there, so "below 0x800000000000" is NOT a user
 * pointer.  With the hardened user-copy path (>=1GiB + PTE_USER) treating a
 * kernel buffer as a user pointer made exec/read/write fail (ELF segment
 * reads, sysfs callbacks, shell buffers).  User VAs on this kernel live in
 * the low half *above* the identity map.
 */
static int vfs_is_user_addr(const void *ptr) {
    uint64_t a = (uint64_t)(uintptr_t)ptr;
    if (a >= 0x0000800000000000ULL) return 0;   /* kernel high half */
    if (a <  0x0000000040000000ULL) return 0;   /* kernel identity map (0-1GiB) */
    return 1;                                   /* >=1GiB low half = user VA */
}

ssize_t vfs_read(struct file *filp, void *buf, size_t count) {
    if (!filp || !filp->inode || !filp->inode->ops || !filp->inode->ops->read)
        return -1;
    if (!buf || count == 0) return -1;

    /* VFS-SMAP (v4.2.6): If buf is a user-space pointer, use a kernel
     * staging buffer so the filesystem never sees a user pointer.
     * This is transparent to filesystem implementations — they always
     * receive a safe kernel pointer. */
    if (vfs_is_user_addr(buf)) {
        ssize_t total = 0;
        size_t remaining = count;

        while (remaining > 0) {
            size_t chunk = (remaining > VFS_IOBUF_SIZE) ? VFS_IOBUF_SIZE : remaining;

            struct vfs_iobuf iobuf;
            if (vfs_iobuf_init(&iobuf, chunk) < 0)
                return (total > 0) ? total : -1;

            /* Filesystem reads into the safe kernel buffer */
            ssize_t n = filp->inode->ops->read(filp, iobuf.data, chunk, &filp->offset);
            if (n < 0) {
                vfs_iobuf_free(&iobuf);
                return (total > 0) ? total : n;
            }
            if (n == 0) {
                vfs_iobuf_free(&iobuf);
                break;
            }
            /* FIXED (v4.11.0): AUDIT-P2-35 — a filesystem that reports more
             * bytes than the chunk it was given would make `remaining`
             * underflow and turn the loop into a huge-size request. */
            if ((size_t)n > chunk) {
                vfs_iobuf_free(&iobuf);
                return (total > 0) ? total : -1;
            }

            /* Copy from kernel buffer to user space with SMAP protection */
            if (vfs_copy_to_user_safe((char *)buf + total, &iobuf, (size_t)n) < 0) {
                vfs_iobuf_free(&iobuf);
                return (total > 0) ? total : -1;
            }

            vfs_iobuf_free(&iobuf);
            total += n;
            remaining -= (size_t)n;

            /* Short read: filesystem returned less than requested */
            if ((size_t)n < chunk) break;
        }
        return total;
    }

    /* Kernel buffer: call filesystem directly (no SMAP needed) */
    return filp->inode->ops->read(filp, buf, count, &filp->offset);
}

ssize_t vfs_write(struct file *filp, const void *buf, size_t count) {
    if (!filp || !filp->inode || !filp->inode->ops || !filp->inode->ops->write)
        return -1;
    if (!buf || count == 0) return -1;

    /* VFS-SMAP (v4.2.6): If buf is a user-space pointer, copy to a kernel
     * staging buffer before calling the filesystem. The filesystem always
     * receives a safe kernel pointer. */
    if (vfs_is_user_addr(buf)) {
        ssize_t total = 0;
        size_t remaining = count;

        while (remaining > 0) {
            size_t chunk = (remaining > VFS_IOBUF_SIZE) ? VFS_IOBUF_SIZE : remaining;

            struct vfs_iobuf iobuf;
            if (vfs_iobuf_init(&iobuf, chunk) < 0)
                return (total > 0) ? total : -1;

            /* Copy from user space to kernel buffer with SMAP protection */
            if (vfs_copy_from_user_safe(&iobuf, (const char *)buf + total, chunk) < 0) {
                vfs_iobuf_free(&iobuf);
                return (total > 0) ? total : -1;
            }

            /* Filesystem writes from the safe kernel buffer */
            ssize_t n = filp->inode->ops->write(filp, iobuf.data, chunk, &filp->offset);
            if (n < 0) {
                vfs_iobuf_free(&iobuf);
                return (total > 0) ? total : n;
            }
            if (n == 0) {
                vfs_iobuf_free(&iobuf);
                break;
            }
            /* FIXED (v4.11.0): AUDIT-P2-35 — see vfs_read(). */
            if ((size_t)n > chunk) {
                vfs_iobuf_free(&iobuf);
                return (total > 0) ? total : -1;
            }

            vfs_iobuf_free(&iobuf);
            total += n;
            remaining -= (size_t)n;

            /* Short write: filesystem wrote less than requested */
            if ((size_t)n < chunk) break;
        }
        return total;
    }

    /* Kernel buffer: call filesystem directly (no SMAP needed) */
    return filp->inode->ops->write(filp, buf, count, &filp->offset);
}

int vfs_close(struct file *filp) {
    if (!filp) return -1;

    /* FIXED (v4.6.0): RPT-§10.1 — the reference count was decremented with
     * a plain --, while vfs_file_dup() incremented it atomically; two CPUs
     * closing shared fds could both see "last reference" and double-free.
     * Fetch-and-subtract makes the last-close determination atomic.
     * old == 1 means this call owns the last reference.  Every creator now
     * initialises refcount to 1, so old <= 0 can only mean a second close of
     * an already-released file (handled below). */
    int old = __sync_fetch_and_sub(&filp->refcount, 1);
    if (old > 1) return 0;
    if (old <= 0) {
        /*
         * FIXED (v4.11.0): AUDIT-P2-28 — the counter was already zero: some
         * other close already released this struct file.  Proceeding would
         * free the inode, the dentry pin and the struct file a second time.
         * Fail closed instead; every creator now initialises refcount to 1
         * (pipe_create_internal did not, which is what made this reachable).
         */
        log_printf(LOG_LEVEL_WARN,
                   "vfs: double close of struct file %p (refcount underflow)\n",
                   (void *)filp);
        return -1;
    }

    if (filp->inode && filp->inode->ops && filp->inode->ops->close)
        filp->inode->ops->close(filp->inode, filp);

    /* Release the dentry pin taken by vfs_open().  FIXED (v4.6.0): RPT-§4.9
     * — this used to go through filp->inode->dentry, which unlink/rename
     * invalidation may have cleared or repointed (UAF write). */
    if (filp->dentry) {
        vfs_lock();
        if (filp->dentry->refcount > 0) filp->dentry->refcount--;
        vfs_unlock();
        filp->dentry = NULL;
    }

    /* FIXED (v4.2.5): BUG-VFS-REFCOUNT — release the reference held by the
     * struct file.  This is exactly the reference vfs_open() took; the
     * inode is destroyed only if this was the last one (vfs_iput). */
    if (filp->inode) {
        vfs_iput(filp->inode);
        filp->inode = NULL;
    }

    kfree(filp);
    return 0;
}

/*
 * vfs_file_dup: Increment refcount for fork/clone fd sharing.
 * Returns 0 on success, -1 if filp is NULL.
 *
 * FIXED (v4.6.0): RPT-§10.1 — a legacy file with refcount <= 0 is promoted
 * to 2 (the two owners that now exist) instead of being incremented from 0,
 * which made the first close look like the last one.
 */
int vfs_file_dup(struct file *filp) {
    if (!filp) return -1;
    for (;;) {
        int old = filp->refcount;
        int next = (old <= 0) ? 2 : (old + 1);
        if (__sync_bool_compare_and_swap(&filp->refcount, old, next)) break;
    }
    return 0;
}

/* ================================================================
 * Path splitting helpers for the create/remove operations
 * ================================================================ */

/* Split an absolute path into parent path + final component name.
 * Returns 0 on success; the caller supplies both buffers. */
static int vfs_split_path(const char *path, char *parent_path,
                          size_t parent_size, const char **name_out) {
    if (!path || path[0] != '/') return -1;
    const char *last_slash = NULL;
    for (const char *p = path; *p; p++) {
        if (*p == '/') last_slash = p;
    }
    if (!last_slash) return -1;

    size_t parent_len = (size_t)(last_slash - path);
    if (parent_len == 0) parent_len = 1; /* parent is "/" */

    if (parent_len >= parent_size) return -1;
    memcpy(parent_path, path, parent_len);
    parent_path[parent_len] = '\0';
    if (parent_len == 1) parent_path[0] = '/';

    const char *name = last_slash + 1;
    if (*name == '\0') return -1;
    *name_out = name;
    return 0;
}

/* Drop the cached dentry binding for `name` in `dir_inode` after the
 * filesystem removed or renamed the entry.  Takes vfs_lock itself.
 * The inode reference held by the binding is released; an open file keeps
 * the inode alive through its own reference (POSIX unlink-while-open). */
static void vfs_invalidate_dentry(struct inode *dir_inode, const char *name) {
    if (!dir_inode || !name) return;
    vfs_lock();
    struct dentry *pd = dir_inode->dentry;
    if (pd && pd->inode == dir_inode) {
        struct dentry *child = dentry_lookup_child(pd, name);
        if (child && child->inode) {
            struct inode *inode = child->inode;
            child->inode = NULL;
            child->flags |= DENTRY_FLAG_NEGATIVE;
            /* FIXED (v4.6.0): RPT-§4.9 — clear the back-pointer before the
             * iput so the inode can be reclaimed when this was its last
             * reference (the old code left inode->dentry pointing at a
             * dentry that no longer bound it, and later crashed or leaked). */
            if (inode->dentry == child) inode->dentry = NULL;
            vfs_iput(inode);
        }
    }
    vfs_unlock();
}

/* ================================================================
 * vfs_mkdir — Create a directory
 * ================================================================ */
int vfs_mkdir(const char *path) {
    if (!root_sb || !root_dentry || !path || path[0] != '/') return -1;

    char parent_path[256];
    const char *name = NULL;
    if (vfs_split_path(path, parent_path, sizeof(parent_path), &name) != 0) {
        vfs_set_errno(ENAMETOOLONG);
        return -1;
    }

    /* FIXED (v4.6.0): RPT-§10.1 — call the filesystem op without holding
     * vfs_lock (it may do disk I/O and would otherwise stall every path
     * lookup on the system).  The parent reference keeps the inode alive. */
    struct inode *parent = vfs_lookup_ref(parent_path);
    if (!parent) {
        vfs_set_errno(ENOENT);
        return -1;
    }

    int ret = -1;
    if (!parent->is_dir) {
        vfs_set_errno(ENOTDIR);
    } else if (!vfs_dir_writable(parent)) {
        vfs_set_errno(EACCES);      /* FIXED (v4.13.0): AUDIT-P1-15 */
    } else if (!parent->ops || !parent->ops->mkdir) {
        vfs_set_errno(EROFS);
    } else {
        ret = parent->ops->mkdir(parent, name);
        if (ret < 0) vfs_set_errno(EACCES);
    }

    vfs_iput(parent);
    return ret;
}

/*
 * FIXED (v4.14.0): P2-10 — persistent-symlink capability.
 *
 * A symlink in this VFS is an inode carrying ->symlink_target; lookup and
 * readlink consume that field, nothing on disk does.  Only ramfs/tmpfs
 * keep the inode inside a filesystem-owned node ("embedded" inode,
 * heap_allocated == 0) and hand the SAME object back from every lookup,
 * so the target survives dentry eviction and re-lookup.  The ext2 and
 * FAT32 drivers rebuild a fresh heap inode from on-disk metadata on every
 * lookup and never store or read symlink_target (neither has a
 * symlink-create operation): tagging their transient inode used to leave
 * an empty regular file on disk, which silently became the "link" once
 * the dentry was evicted or the system rebooted.  The frozen file_ops
 * table has no capability bit, so the inode lifetime flag is the
 * discriminator here: embedded inodes belong to the filesystem and are
 * returned again after eviction; heap-allocated inodes are per-lookup
 * copies.
 *
 * Disk filesystems therefore fail vfs_symlink() with -EOPNOTSUPP until
 * their own inode operations can really write and read back the target.
 */
static int vfs_fs_supports_symlink(const struct inode *dir) {
    return dir && dir->ops && !dir->heap_allocated;
}

/* ================================================================
 * vfs_symlink — create a symbolic link.
 *
 * FIXED (v4.11.0): AUDIT-FOLLOWUP — sys_symlink()/sys_symlinkat() used to
 * create the link with `vfs_open(linkpath, O_CREAT|O_WRONLY)`, but
 * vfs_open() has no O_CREAT branch (creation lives in sys_open and in
 * vfs_mkdir/vfs_create), so opening a link path that did not exist always
 * failed and both syscalls reported EACCES.  A symlink is represented in
 * this VFS as a zero-length inode whose ->symlink_target carries the target
 * string (the lookup/readlink paths already consume that field), so it is
 * created through the parent directory's create op exactly like a regular
 * file and then tagged.
 *
 * FIXED (v4.14.0): P2-10 — only filesystems whose lookup returns the same
 * inode (and therefore the persisted ->symlink_target) after a dentry
 * eviction may create links; the others report EOPNOTSUPP instead of
 * silently producing an empty regular file.  See
 * vfs_fs_supports_symlink() above.
 *
 * @target/@tlen: target path in KERNEL memory (callers copy from user
 * space first); @tlen excludes the NUL.
 * Returns 0 on success, -1 with errno set (EEXIST/ENOENT/ENOTDIR/EROFS/
 * ENOSPC/ENAMETOOLONG/EOPNOTSUPP).
 * ================================================================ */
int vfs_symlink(const char *target, int tlen, const char *linkpath) {
    if (!target || tlen < 0 || !linkpath || linkpath[0] != '/') {
        vfs_set_errno(EINVAL);
        return -1;
    }
    if (tlen > 255) {
        vfs_set_errno(ENAMETOOLONG);
        return -1;
    }

    char parent_path[256];
    const char *name = NULL;
    if (vfs_split_path(linkpath, parent_path, sizeof(parent_path), &name) != 0) {
        vfs_set_errno(ENAMETOOLONG);
        return -1;
    }

    /* POSIX: never replace an existing object (a dangling link included, so
     * use the no-follow lookup). */
    if (vfs_lookup_nofollow(linkpath) != NULL) {
        vfs_set_errno(EEXIST);
        return -1;
    }

    struct inode *parent = vfs_lookup_ref(parent_path);
    if (!parent) {
        vfs_set_errno(ENOENT);
        return -1;
    }
    if (!parent->is_dir) {
        vfs_iput(parent);
        vfs_set_errno(ENOTDIR);
        return -1;
    }
    if (!vfs_dir_writable(parent)) {   /* FIXED (v4.13.0): AUDIT-P1-15 */
        vfs_iput(parent);
        vfs_set_errno(EACCES);
        return -1;
    }
    if (!parent->ops || !parent->ops->create) {
        vfs_iput(parent);
        vfs_set_errno(EROFS);
        return -1;
    }
    if (!vfs_fs_supports_symlink(parent)) {
        vfs_iput(parent);
        vfs_set_errno(EOPNOTSUPP);
        return -1;
    }
    int ret = parent->ops->create(parent, name, O_WRONLY | O_CREAT);
    vfs_iput(parent);
    if (ret < 0) {
        vfs_set_errno(EEXIST);
        return -1;
    }

    struct inode *inode = vfs_lookup_ref(linkpath);
    if (!inode) {
        vfs_set_errno(ENOENT);
        return -1;
    }
    char *copy = (char *)kmalloc((size_t)tlen + 1);
    if (!copy) {
        vfs_iput(inode);
        vfs_set_errno(ENOMEM);
        return -1;
    }
    memcpy(copy, target, (size_t)tlen);
    copy[tlen] = '\0';
    if (inode->symlink_target) kfree(inode->symlink_target);
    inode->symlink_target = copy;
    inode->size = (size_t)tlen;
    inode->mode = 0777;                 /* POSIX symlink permission bits */
    vfs_iput(inode);
    return 0;
}

/* ================================================================
 * vfs_rmdir — Remove an empty directory
 * ================================================================ */
/* FIXED (v4.15.1): P3-20 — defined below, used by rmdir/unlink/rename. */
static int vfs_sticky_denied(struct inode *dir, const char *target_path);

int vfs_rmdir(const char *path) {
    if (!root_sb || !root_dentry || !path || path[0] != '/') return -1;

    char parent_path[256];
    const char *name = NULL;
    if (vfs_split_path(path, parent_path, sizeof(parent_path), &name) != 0) {
        vfs_set_errno(ENAMETOOLONG);
        return -1;
    }

    /*
     * FIXED (1.0): RMDIR-DOTDOT — POSIX forbids removing "." and "..".
     *
     * Nothing rejected them anywhere (this layer, sys_rmdir, or the ext2 /
     * fat32 / ramfs backends).  rmdir("/a/..") therefore reached the
     * filesystem, deleted the parent directory's ".." entry and released
     * the PARENT's blocks and inode — instant on-disk metadata corruption
     * reachable by any user process.  Reject at the single point every
     * rmdir path goes through.
     */
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        vfs_set_errno(EINVAL);
        return -1;
    }

    struct inode *parent = vfs_lookup_ref(parent_path);
    if (!parent) {
        vfs_set_errno(ENOENT);
        return -1;
    }

    int ret = -1;
    if (!parent->is_dir) {
        vfs_set_errno(ENOTDIR);
    } else if (!vfs_dir_writable(parent)) {
        vfs_set_errno(EACCES);      /* FIXED (v4.13.0): AUDIT-P1-15 */
    } else if (vfs_sticky_denied(parent, path)) {
        vfs_set_errno(EPERM);       /* FIXED (v4.15.1): P3-20 */
    } else if (!parent->ops || !parent->ops->rmdir) {
        vfs_set_errno(EROFS);
    } else {
        ret = parent->ops->rmdir(parent, name);
        if (ret < 0) {
            vfs_set_errno(ENOTEMPTY);
        } else {
            /* FIXED (v4.3.7): BUG-2E/2H — invalidate the dentry cache entry
             * after removing the directory (FIXED v4.6.0: done atomically
             * after the fs op, still before the inode is released). */
            vfs_invalidate_dentry(parent, name);
        }
    }

    vfs_iput(parent);
    return ret;
}

/* ================================================================
 * vfs_unlink — Remove a file (not a directory)
 * ================================================================ */
/*
 * FIXED (v4.15.1): P3-20 — POSIX sticky-bit enforcement (S_ISVTX, 01000).
 * In a sticky directory (e.g. /tmp mode 01777) only the file owner, the
 * directory owner or root may unlink/rmdir/rename an entry.  The mode bit
 * was stored and displayed but never enforced, so any guest could delete
 * another user's files in /tmp.
 */
static int vfs_sticky_denied(struct inode *dir, const char *target_path) {
    if (!dir || !(dir->mode & 01000)) return 0;
    if (!current || target_path == NULL) return 0;
    if (current->fsuid == 0) return 0;
    if ((uint32_t)dir->uid == current->fsuid) return 0;
    struct inode *target = vfs_lookup_ref(target_path);
    if (!target) return 0;          /* absent: the op reports ENOENT itself */
    int ok = ((uint32_t)target->uid == current->fsuid);
    vfs_iput(target);
    return ok ? 0 : 1;
}

int vfs_unlink(const char *path) {
    if (!root_sb || !root_dentry || !path || path[0] != '/') return -1;

    char parent_path[256];
    const char *name = NULL;
    if (vfs_split_path(path, parent_path, sizeof(parent_path), &name) != 0) {
        vfs_set_errno(ENAMETOOLONG);
        return -1;
    }

    /* FIXED (1.0): RMDIR-DOTDOT — "." and ".." are not unlinkable names
     * either; ext2/fat32 would otherwise free the parent's directory
     * blocks through their unlink path. */
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        vfs_set_errno(EINVAL);
        return -1;
    }

    struct inode *parent = vfs_lookup_ref(parent_path);
    if (!parent) {
        vfs_set_errno(ENOENT);
        return -1;
    }

    int ret = -1;
    if (!parent->is_dir) {
        vfs_set_errno(ENOTDIR);
    } else if (!vfs_dir_writable(parent)) {
        vfs_set_errno(EACCES);      /* FIXED (v4.13.0): AUDIT-P1-15 */
    } else if (vfs_sticky_denied(parent, path)) {
        vfs_set_errno(EPERM);       /* FIXED (v4.15.1): P3-20 */
    } else if (!parent->ops || !parent->ops->unlink) {
        vfs_set_errno(EROFS);
    } else {
        ret = parent->ops->unlink(parent, name);
        if (ret < 0) {
            vfs_set_errno(ENOENT);
        } else {
            /* FIXED (v4.3.7): BUG-2E — invalidate the dentry cache entry
             * after removing the file (FIXED v4.6.0: release semantics). */
            vfs_invalidate_dentry(parent, name);
        }
    }

    vfs_iput(parent);
    return ret;
}

/* ================================================================
 * FIXED (v4.5.1): P0-AT — vfs_dentry_path: reconstruct an absolute path
 * from a dentry by walking the parent chain to the root.  100%
 * in-kernel (no path cache lookup, no external state).
 * ================================================================ */
int vfs_dentry_path(struct dentry *d, char *buf, size_t size) {
    if (!d || !buf || size < 2) return -1;

    if (d == root_dentry) {
        buf[0] = '/';
        buf[1] = '\0';
        return 0;
    }

    vfs_lock();

    /* Collect component names from leaf up to the root (bounded). */
    const char *comps[64];
    int n = 0;
    struct dentry *cur = d;
    while (cur && cur != root_dentry) {
        /* FIXED (v4.6.0): RPT-§10.1 — a path deeper than the supported
         * component count must fail; the old code silently truncated it
         * and still returned success. */
        if (n >= (int)(sizeof(comps) / sizeof(comps[0]))) {
            vfs_unlock();
            vfs_set_errno(ENAMETOOLONG);
            return -1;
        }
        if (cur->name) comps[n++] = cur->name;
        cur = cur->parent;
    }
    if (!cur) {   /* detached from the root — cannot reconstruct */
        vfs_unlock();
        return -1;
    }

    size_t pos = 0;
    buf[pos++] = '/';
    for (int i = n - 1; i >= 0; i--) {
        size_t clen = strlen(comps[i]);
        if (pos + clen + 1 >= size) {
            vfs_unlock();
            vfs_set_errno(ENAMETOOLONG);
            return -1;
        }
        memcpy(buf + pos, comps[i], clen);
        pos += clen;
        if (i > 0) buf[pos++] = '/';
    }
    buf[pos] = '\0';
    vfs_unlock();
    return 0;
}

/* ================================================================
 * vfs_rename — Rename a file or directory
 * ================================================================ */
int vfs_rename(const char *oldpath, const char *newpath) {
    if (!root_sb || !root_dentry || !oldpath || !newpath) return -1;
    if (oldpath[0] != '/' || newpath[0] != '/') return -1;

    char old_parent_path[256];
    char new_parent_path[256];
    const char *oldname = NULL;
    const char *newname = NULL;
    if (vfs_split_path(oldpath, old_parent_path, sizeof(old_parent_path), &oldname) != 0)
        return -1;
    if (vfs_split_path(newpath, new_parent_path, sizeof(new_parent_path), &newname) != 0)
        return -1;

    /* FIXED (v4.15.1): P2-11 — neither side may be "." or "..".  The target
     * check was missing: rename("a", "..") created a node literally named
     * ".." (two ".." entries, broken getdents, unlink/rmdir then refused to
     * remove it).  POSIX requires EINVAL (EBUSY for ".." targets). */
    if (strcmp(oldname, ".") == 0 || strcmp(oldname, "..") == 0 ||
        strcmp(newname, ".") == 0 || strcmp(newname, "..") == 0) {
        vfs_set_errno(EINVAL);
        return -1;
    }

    struct inode *olddir = vfs_lookup_ref(old_parent_path);
    if (!olddir) { vfs_set_errno(ENOENT); return -1; }
    struct inode *newdir = vfs_lookup_ref(new_parent_path);
    if (!newdir) { vfs_iput(olddir); vfs_set_errno(ENOENT); return -1; }

    int ret = -1;
    if (olddir->dev != newdir->dev) {
        /*
         * 1.0 backlog S10: POSIX rename is a same-filesystem operation;
         * crossing a mount point must fail with EXDEV (the shell's `mv`
         * then falls back to copy + unlink).  Passing the inodes to the
         * source filesystem's rename callback regardless would hand a
         * foreign directory inode to e.g. ramfs_rename, which casts
         * inode->priv to its own node type.
         */
        vfs_set_errno(EXDEV);
    } else if (!olddir->is_dir || !newdir->is_dir) {
        vfs_set_errno(ENOTDIR);
    } else if (!vfs_dir_writable(olddir) || !vfs_dir_writable(newdir)) {
        vfs_set_errno(EACCES);      /* FIXED (v4.13.0): AUDIT-P1-15 */
    } else if (vfs_sticky_denied(olddir, oldpath) ||
               vfs_sticky_denied(newdir, newpath)) {
        vfs_set_errno(EPERM);       /* FIXED (v4.15.1): P3-20 */
    } else if (!olddir->ops || !olddir->ops->rename) {
        vfs_set_errno(EROFS);
    } else {
        ret = olddir->ops->rename(olddir, oldname, newdir, newname);
        if (ret == 0) {
            /* FIXED (v4.6.0): RPT-§10.1 — vfs_rename did not invalidate the
             * dentry cache (unlink/rmdir did, rename was missed): the old
             * path kept resolving to the moved inode and the same inode
             * could end up with two dentries.  Invalidate both ends. */
            vfs_invalidate_dentry(olddir, oldname);
            vfs_invalidate_dentry(newdir, newname);
        } else {
            vfs_set_errno(EACCES);
        }
    }

    vfs_iput(newdir);
    vfs_iput(olddir);
    return ret;
}

/* ================================================================
 * vfs_chmod — Change file mode
 * ================================================================ */
int vfs_chmod(const char *path, int mode) {
    if (!root_sb || !root_dentry || !path || path[0] != '/') return -1;

    struct inode *inode = vfs_lookup_ref(path);
    if (!inode) {
        vfs_set_errno(ENOENT);
        return -1;
    }
    /* FIXED (v4.13.0): AUDIT-P1-15 — only root or the file owner may change
     * a file's mode; vfs_chmod had no check at all.
     * FIXED (v4.15.1): P2-10 — owner check uses fsuid (filesystem identity). */
    if (current && current->fsuid != 0 && (int)current->fsuid != inode->uid) {
        vfs_iput(inode);
        vfs_set_errno(EPERM);
        return -1;
    }

    /* FIXED (v4.6.0): RPT-§10.1 — store exactly the requested permission
     * bits.  chmod(0000) therefore really means "no access"; it is no
     * longer indistinguishable from the old "mode not initialised"
     * sentinel that disabled the permission check entirely. */
    vfs_lock();
    inode->mode = (inode->mode & ~0777) | (mode & 0777);
    vfs_unlock();

    /* Also delegate to filesystem-specific chmod if available */
    int ret = 0;
    if (inode->ops && inode->ops->chmod) {
        ret = inode->ops->chmod(inode, mode);
    }
    vfs_iput(inode);
    return ret;
}

/* ================================================================
 * vfs_ioctl — Device control operation
 * ================================================================ */
int vfs_ioctl(struct file *filp, int request, void *arg) {
    if (!filp || !filp->inode) return -1;
    if (!filp->inode->ops || !filp->inode->ops->ioctl) return -1;
    return filp->inode->ops->ioctl(filp->inode, request, arg);
}
