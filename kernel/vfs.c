/*
 * vfs.c - Virtual File System with dentry cache + multi-level paths
 *
 * Phase 2: LRU dentry eviction + thread-safe locking.
 *   - spinlock_t protects all dentry cache operations.
 *   - LRU linked list tracks access order; oldest unreferenced
 *     dentries are evicted when the cache exceeds MAX_DENTRIES.
 *   - vfs_dentry_evict() is called automatically from dentry_alloc()
 *     and can also be called explicitly via the shell's "vfs-evict" command.
 */
#include "vfs.h"
#include "fs.h"
#include "include/log.h"
#include "include/userspace.h"
#include "vfs_safe_copy.h"
#include "mem.h"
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
 * Lock ordering: vfs_lock is always acquired AFTER buddy_lock
 * and slab_lock when both are needed (consistent with mem.c convention).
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

    /* Add to LRU and increment counter */
    lru_add(d);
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

    return d;
}

static void dentry_add_child(struct dentry *parent, struct dentry *child) {
    child->next = parent->child;
    parent->child = child;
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

/* ================================================================
 * FIXED (v4.2.2): Inode cache
 *
 * Simple array-based inode cache with LRU eviction.
 * Caches inodes by (device, inode_number) key.
 * Uses a global histogram-like LRU counter for eviction ordering.
 * Protected by vfs_lock.
 * ================================================================ */

struct inode_cache_entry {
    uint32_t      dev;          /* device number */
    uint32_t      ino;          /* inode number */
    struct inode *inode;        /* cached inode pointer */
    int           refcount;     /* reference count */
    uint32_t      last_access;  /* LRU timestamp (counter) */
};

static struct inode_cache_entry inode_cache[MAX_INODE_CACHE];
static uint32_t ino_lru_counter = 0;  /* global LRU timestamp counter */

void vfs_inode_cache_init(void) {
    for (int i = 0; i < MAX_INODE_CACHE; i++) {
        inode_cache[i].dev = 0;
        inode_cache[i].ino = 0;
        inode_cache[i].inode = NULL;
        inode_cache[i].refcount = 0;
        inode_cache[i].last_access = 0;
    }
    ino_lru_counter = 0;
}

/*
 * vfs_iget: Get or create a cached inode by (dev, ino) key.
 *
 * Searches the inode cache for a matching entry. If found, increments
 * the reference count, updates the LRU timestamp, and returns the cached
 * inode. If not found, allocates a new inode, finds a free slot (or evicts
 * the LRU entry with refcount == 0), and returns the new inode.
 *
 * Must be called under vfs_lock.
 */
struct inode *vfs_iget(uint32_t dev, uint32_t ino) {
    int i;
    int empty_slot = -1;
    uint32_t oldest_time = 0xFFFFFFFF;
    int oldest_slot = -1;

    /* Search for an existing entry with matching (dev, ino) */
    for (i = 0; i < MAX_INODE_CACHE; i++) {
        if (inode_cache[i].inode != NULL &&
            inode_cache[i].dev == dev &&
            inode_cache[i].ino == ino) {
            /* Cache hit: increment refcount and update LRU */
            inode_cache[i].refcount++;
            inode_cache[i].last_access = ++ino_lru_counter;
            /* Handle counter wrap-around by resetting all timestamps */
            if (ino_lru_counter == 0) {
                for (int j = 0; j < MAX_INODE_CACHE; j++) {
                    inode_cache[j].last_access = 0;
                }
                ino_lru_counter = 1;
                inode_cache[i].last_access = 1;
            }
            return inode_cache[i].inode;
        }
        /* Track empty slots */
        if (inode_cache[i].inode == NULL) {
            if (empty_slot < 0) empty_slot = i;
        }
        /* Track LRU candidate for eviction (only entries with refcount == 0) */
        if (inode_cache[i].inode != NULL &&
            inode_cache[i].refcount == 0 &&
            inode_cache[i].last_access < oldest_time) {
            oldest_time = inode_cache[i].last_access;
            oldest_slot = i;
        }
    }

    /* Cache miss: need to allocate a new inode and find a slot */
    struct inode *new_inode = (struct inode *)kmalloc(sizeof(*new_inode));
    if (!new_inode) return NULL;
    memset(new_inode, 0, sizeof(*new_inode));
    new_inode->dev = dev;
    new_inode->ino = ino;
    /* FIXED (v4.2.8): BUG-FILE-PERM — set default permissions (0644 for files, 0755 for dirs) */
    new_inode->mode = 0644;

    /* Determine which slot to use */
    int slot = empty_slot;
    if (slot < 0) {
        /* No empty slot: evict the LRU entry with refcount == 0 */
        if (oldest_slot < 0) {
            /* All entries are referenced — cannot evict */
            kfree(new_inode);
            return NULL;
        }
        /* Free the evicted inode */
        struct inode *old = inode_cache[oldest_slot].inode;
        if (old) {
            if (old->name) kfree((void *)old->name);
            if (old->priv) kfree(old->priv);
            kfree(old);
        }
        slot = oldest_slot;
    }

    /* Fill the cache entry */
    inode_cache[slot].dev = dev;
    inode_cache[slot].ino = ino;
    inode_cache[slot].inode = new_inode;
    inode_cache[slot].refcount = 1;
    inode_cache[slot].last_access = ++ino_lru_counter;
    /* Handle counter wrap-around */
    if (ino_lru_counter == 0) {
        for (int j = 0; j < MAX_INODE_CACHE; j++) {
            inode_cache[j].last_access = 0;
        }
        ino_lru_counter = 1;
        inode_cache[slot].last_access = 1;
    }

    return new_inode;
}

/*
 * vfs_iput: Release an inode reference.
 *
 * Decrements the reference count of the cached inode. When the refcount
 * reaches 0, the cache entry becomes eligible for LRU eviction (the inode
 * itself is not freed until evicted by a subsequent vfs_iget allocation).
 *
 * Must be called under vfs_lock.
 */
void vfs_iput(struct inode *inode) {
    if (!inode) return;

    for (int i = 0; i < MAX_INODE_CACHE; i++) {
        if (inode_cache[i].inode == inode) {
            if (inode_cache[i].refcount > 0) {
                inode_cache[i].refcount--;
            }
            return;
        }
    }

    /* FIXED (v4.5.0): P1-INODE-LEAK — the old code silently dropped
     * references to inodes that were never inserted in the inode cache.
     * Filesystems that kmalloc their own inode (ext2/fat32/squashfs/
     * procfs/sysfs/devtmpfs) mark it heap_allocated; free it here so
     * dentry eviction cannot leak inode+priv.  Embedded inodes (ramfs/
     * tmpfs) never set the flag and are untouched. */
    if (inode->heap_allocated) {
        if (inode->priv) kfree(inode->priv);
        kfree(inode);
    }
}

/* ================================================================
 * VFS init
 * ================================================================ */

void vfs_init(void) {
    root_sb    = NULL;
    root_dentry = NULL;
    lru_init();
    vfs_inode_cache_init();
    dentry_total = 0;
    dentry_evicted = 0;
}

struct super_block *vfs_get_root_sb(void) {
    return root_sb;
}

int vfs_mount_root(struct super_block *sb) {
    if (!sb || !sb->root) return -1;
    root_sb = sb;

    /* Create root dentry */
    root_dentry = dentry_alloc("/", NULL);
    if (!root_dentry) return -1;
    root_dentry->inode = sb->root;
    sb->root->dentry = root_dentry;
    sb->root_dentry  = root_dentry;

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
    struct dentry *parent_dentry;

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

        /* Resolve the parent directory via vfs_lookup */
        struct inode *parent_inode = vfs_lookup(parent_path);
        if (!parent_inode) {
            log_printf(LOG_LEVEL_WARN, "VFS: mount parent '%s' not found\n", parent_path);
            return -1;
        }
        if (!parent_inode->dentry) {
            log_printf(LOG_LEVEL_WARN, "VFS: mount parent '%s' has no dentry\n", parent_path);
            return -1;
        }
        parent_dentry = parent_inode->dentry;
    } else {
        /* Root-level mount: /proc, /dev — parent is root dentry */
        mount_name = path + 1;
        if (*mount_name == '\0') return -1;
        parent_dentry = root_dentry;
    }

    /* Check if already mounted */
    vfs_lock();
    struct dentry *existing = dentry_lookup_child(parent_dentry, mount_name);
    if (existing) {  /* FIXED: reject any existing dentry, including negative ones */
        vfs_unlock();
        log_printf(LOG_LEVEL_WARN, "VFS: mount point '%s' already exists\n", path);
        return -1;
    }

    /* Create dentry for the mount point */
    struct dentry *mount_dentry = dentry_alloc(mount_name, parent_dentry);
    if (!mount_dentry) { vfs_unlock(); return -1; }

    /* Associate with the superblock's root inode */
    mount_dentry->inode = sb->root;
    sb->root->dentry = mount_dentry;
    sb->root_dentry = mount_dentry;

    /*
     * BUGFIX: Mark this dentry as a mount point so vfs_dentry_evict()
     * does not free the inode.  The inode is the super_block's root
     * inode — freeing it would leave a dangling pointer in sb->root.
     */
    mount_dentry->flags |= DENTRY_FLAG_MOUNT;

    /*
     * NOTE: Inode reference counting for mount points is not yet
     * implemented.  When a filesystem is mounted, the root inode's
     * refcount should be incremented to prevent it from being freed
     * while the mount is active.  Currently, the DENTRY_FLAG_MOUNT
     * flag protects the inode from eviction, but a proper refcount
     * would also protect against explicit inode free operations.
     * vfs_umount() should decrement the refcount when unmounting.
     */

    /* Add to parent's children */
    dentry_add_child(parent_dentry, mount_dentry);
    vfs_unlock();

    log_printf(LOG_LEVEL_INFO, "VFS: mounted '%s' at '%s'\n", sb->fs_name, path);
    return 0;
}

/* ================================================================
 * vfs_dentry_evict: LRU-based dentry eviction
 *
 * Evicts unreferenced (refcount <= 1) dentries from the tail of
 * the LRU list. Evicted dentries are freed along with their
 * associated inode if the inode is not referenced elsewhere.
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

        /*
         * Skip root dentry, mount dentries, and dentries with active references.
         * FIXED (v4.1.4): Also evict negative dentries (lookup misses) that have
         * refcount == 0, even if they don't have active references.  Negative
         * dentries without any references are stale and should be removed to
         * prevent memory leaks.  (BUG 4.12)
         */
        if (d == root_dentry || (d->flags & DENTRY_FLAG_MOUNT)) {
            d = prev;
            continue;
        }
        if (d->refcount > 1) {
            d = prev;
            continue;
        }
        /* Evict negative dentries with refcount == 0 (stale lookup misses) */
        if (d->refcount == 0 && !(d->flags & DENTRY_FLAG_NEGATIVE)) {
            d = prev;
            continue;
        }

        /* Remove from LRU list */
        lru_del(d);

        /* Remove from parent's child linked list to prevent use-after-free
         * when parent's dentry is later traversed via dentry_lookup_child. */
        dentry_remove_child(d);

        /* FIXED (v4.2.2): Release the inode reference via vfs_iput
         * instead of directly freeing the inode. The inode cache
         * tracks the reference count and will free the inode when
         * its refcount reaches 0 and the cache needs space for a
         * new entry (LRU eviction in vfs_iget). */
        if (d->inode && !(d->flags & DENTRY_FLAG_MOUNT)) {
            /* Only release the inode if its dentry back-pointer still
             * points to this dentry. If two dentries share the same
             * inode, evicting one must not release the inode. */
            if (d->inode->dentry == d) {
                vfs_iput(d->inode);
            }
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
 * vfs_lookup: Multi-level path resolution with dentry cache
 *
 * Path components are separated by '/'.
 * Walks the dentry tree from root, creating new dentries as needed.
 * For each component, asks the parent inode's lookup() op to
 * resolve the child (if not already cached in dentry).
 *
 * Security: Rejects path traversal attempts (".." components).
 * Paths must be absolute (start with '/').
 * Component names are limited to 255 bytes.
 *
 * Returns the inode for the final component, or NULL.
 * ================================================================ */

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

/* FIXED (v4.2.2): Global inode number counter for assigning unique inode numbers */
static uint32_t next_ino = 1;

struct inode *vfs_lookup(const char *path) {
    if (!root_sb || !root_dentry) return NULL;
    if (!path || path[0] != '/') return NULL;

    /* Reject paths that are too long (security: prevent buffer overflow) */
    size_t path_len = 0;
    for (const char *q = path; *q; q++) path_len++;
    if (path_len > 4096) {
        log_printf(LOG_LEVEL_WARN, "VFS: path too long (%zu bytes)\n", path_len);
        return NULL;
    }

    struct dentry *cur = root_dentry;
    const char *p = path + 1;  /* skip leading '/' */

    /* Handle root path "/" */
    /* FIXED (v4.2.2): Use vfs_iget to track root inode reference */
    if (*p == '\0') {
        if (cur->inode) {
            vfs_lock();
            vfs_iget(cur->inode->dev, cur->inode->ino);
            vfs_unlock();
        }
        return cur->inode;
    }

    /*
     * FIXED (v4.1.8): Path depth counter to prevent stack overflow
     * from deeply nested or circular paths. (M-11)
     */
    int max_depth = 64;
    int depth = 0;

    while (*p && depth < max_depth) {
retry_component:  /* FIXED (v4.5.0): P1-LOOKUP-RACE — retry point for the
                   * resolving-dentry spin-wait in the cache-hit path. */
        depth++;
        /* Extract next component name */
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - start);
        if (len == 0) { p++; continue; }  /* skip "//" */
        if (len > 255) return NULL;        /* component too long */

        /* FIXED (v4.3.8): VFS-001 — Handle ".." and "." components.
         * ".." navigates to the parent dentry.  If already at root,
         * ".." stays at root (POSIX behavior). */
        int special = is_special_component(start, len);
        if (special == 1) {
            /* ".." — navigate to parent dentry */
            if (cur->parent) {
                cur = cur->parent;
            }
            /* If at root, ".." stays at root */
            if (*p == '/') p++;
            continue;
        }
        if (special == 2) {
            /* "." — skip, stay in current directory */
            if (*p == '/') p++;
            continue;
        }

        /* Use stack buffer to avoid kmalloc for temporary name */
        char name[256];
        memcpy(name, start, len);
        name[len] = '\0';

        /* Look up in dentry cache (under vfs_lock) */
        vfs_lock();
        struct dentry *child = dentry_lookup_child(cur, name);

        if (child && child->inode && (child->flags & DENTRY_FLAG_RESOLVING)) {
            /* FIXED (v4.5.0): P1-LOOKUP-RACE — another task is inside the
             * filesystem lookup callback for this dentry; handing out the
             * half-initialized inode (ops/priv not yet filled) is a
             * use-after-init bug.  Bounded spin-wait for the resolution
             * to finish; if it does not (pathological case), fail the
             * lookup rather than return a broken inode. */
            vfs_unlock();
            for (int spin = 0; spin < 1000; spin++) {
                asm volatile ("pause");
                vfs_lock();
                if (!(child->flags & DENTRY_FLAG_RESOLVING)) {
                    vfs_unlock();
                    goto retry_component;
                }
                vfs_unlock();
            }
            vfs_unlock();
            return NULL;
        }

        if (child && child->inode) {
            /*
             * FIXED (v4.2.2): Cache hit — increment inode refcount
             * via vfs_iget and mark dentry as recently used.
             */
            child->access_count++;
            lru_touch(child);
            vfs_iget(child->inode->dev, child->inode->ino);
            vfs_unlock();
            cur = child;
        } else {
            /*
             * FIXED (v4.2.2): Cache miss — pre-allocate an inode via
             * vfs_iget before calling the filesystem's lookup. This
             * ensures the inode is tracked in the inode cache with a
             * proper reference count from the start.
             */
            if (!child) {
                child = dentry_alloc(name, cur);
                if (!child) { vfs_unlock(); return NULL; }
                dentry_add_child(cur, child);
            }

            /* Pre-allocate an inode from the cache */
            struct inode *pre_inode = vfs_iget(0, ++next_ino);
            if (!pre_inode) {
                /* Cache full and all entries referenced — fall back */
                child->flags |= DENTRY_FLAG_RESOLVING;
                vfs_unlock();
                if (cur->inode && cur->inode->ops && cur->inode->ops->lookup) {
                    cur->inode->ops->lookup(cur->inode, child);
                }
                vfs_lock();
                child->flags &= ~DENTRY_FLAG_RESOLVING;
                if (!child->inode) {
                    child->flags |= DENTRY_FLAG_NEGATIVE;
                    vfs_unlock();
                    return NULL;
                }
                child->inode->dentry = child;
                vfs_unlock();
                cur = child;
                if (*p == '/') p++;
                continue;
            }
            child->inode = pre_inode;

            /* Increment parent dentry refcount to prevent eviction
             * while the lock is released for the filesystem callback.
             * FIXED (v4.1.8): Prevent overflow of refcount. (L-5) */
            if (cur->refcount < 0x7FFFFFFF) cur->refcount++;
            /* FIXED (v4.5.0): P1-LOOKUP-RACE — mark the dentry as under
             * resolution before releasing the lock so concurrent lookups
             * of the same name cannot grab the half-initialized inode. */
            child->flags |= DENTRY_FLAG_RESOLVING;
            vfs_unlock();

            /* Ask parent inode to resolve this component (outside lock).
             * The filesystem's lookup op fills in the pre-allocated inode
             * (sets ops, priv, name, is_dir, size, etc.). */
            int lookup_ret = -1;
            if (cur->inode && cur->inode->ops && cur->inode->ops->lookup) {
                lookup_ret = cur->inode->ops->lookup(cur->inode, child);
            }

            vfs_lock();
            child->flags &= ~DENTRY_FLAG_RESOLVING;
            /* Decrement parent refcount now that we hold the lock again */
            if (cur->refcount > 0) cur->refcount--;

            /*
             * FIXED (v4.3.7): BUG-2A — Check the filesystem lookup return value.
             * If lookup fails (returns < 0), the filesystem may not have set
             * child->inode to NULL, leaving the pre-allocated inode as a "ghost"
             * that doesn't correspond to any actual file.  Explicitly set
             * child->inode to NULL so the negative-dentry path below cleans up
             * the pre-allocated inode and marks the dentry as negative.
             */
            if (lookup_ret < 0) {
                child->inode = NULL;
            }

            /*
             * FIXED (v4.2.2): If the filesystem allocated its own inode
             * (overwriting child->inode), release our pre-allocated inode
             * and use the filesystem's one instead.
             */
            if (child->inode != pre_inode) {
                vfs_iput(pre_inode);
            }

            if (!child->inode) {
                /*
                 * Negative dentry: component not found.
                 * FIXED (v4.1.4): Mark as negative so it can be evicted
                 * by vfs_dentry_evict.  Negative dentries speed up
                 * repeated lookups of non-existent paths but must be
                 * evictable to prevent memory leaks.  (BUG 4.12)
                 */
                child->flags |= DENTRY_FLAG_NEGATIVE;
                vfs_unlock();
                return NULL;
            }

            /* Set the inode->dentry back-pointer so file operations
             * can reference the dentry for refcount tracking. */
            child->inode->dentry = child;
            vfs_unlock();

            cur = child;
        }

        if (*p == '/') p++;
    }

    return cur->inode;
}

/* ================================================================
 * vfs_open / vfs_read / vfs_close (unchanged API)
 * ================================================================ */

struct file *vfs_open(const char *path, int flags) {
    struct inode *inode = vfs_lookup(path);
    if (!inode) return NULL;

    /* FIXED (v4.2.8): SEC-CHMOD — check file permissions before opening.
     * Only enforce when mode != 0 (i.e., chmod has been called or the
     * filesystem set a non-zero mode).  mode == 0 means "no permission
     * restrictions" (backward compatibility with files that predate
     * permission support). */
    if (inode->mode) {
        int access_mode = (flags & O_RDWR) ? 2 : ((flags & O_WRONLY) ? 1 : 0);
        if ((inode->mode & 0444) == 0 && access_mode == 0) {
            return NULL; /* read not allowed */
        }
        if ((inode->mode & 0222) == 0 && access_mode == 1) {
            return NULL; /* write not allowed */
        }
        if ((inode->mode & 0222) == 0 && access_mode == 2) {
            return NULL; /* read+write: write permission required */
        }
    }

    struct file *filp = (struct file *)kmalloc(sizeof(*filp));
    if (!filp) return NULL;
    memset(filp, 0, sizeof(*filp));
    filp->inode    = inode;
    filp->flags    = flags;
    filp->refcount = 1;

    /* Call filesystem-specific open() if available.
     * NOTE: refcount increment is deferred until after open() succeeds,
     * to avoid leaking refcount on open() failure (H1 fix). */
    if (inode->ops && inode->ops->open) {
        if (inode->ops->open(inode, filp) < 0) {
            kfree(filp);
            return NULL;
        }
    }

    /* Increment dentry refcount to prevent eviction while this file
     * is open. Each vfs_open increments refcount by 1; vfs_close
     * decrements it when the last file reference is dropped. This
     * ensures dentry stays in cache while any file is open.
     * FIXED: reverted incorrect condition (refcount==0 is never true
     * since dentry_alloc initializes to 1). The original simple
     * increment was correct — each open/close pair balances. */
    vfs_lock();
    if (inode->dentry) {
        /* FIXED (v4.1.8): Prevent overflow of refcount. (L-5) */
        if (inode->dentry->refcount < 0x7FFFFFFF)
            inode->dentry->refcount++;
    }
    vfs_unlock();

    return filp;
}

/* VFS-SMAP (v4.2.6) */
/*
 * vfs_is_user_addr: Returns 1 if ptr is in user space, 0 otherwise.
 * User space is defined as addresses below 0x0000800000000000ULL.
 */
static int vfs_is_user_addr(const void *ptr) {
    return ((uint64_t)(uintptr_t)ptr < 0x0000800000000000ULL);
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
    if (filp->refcount <= 0) return -1;

    /* Only actually close when last reference is dropped */
    if (--filp->refcount > 0) return 0;

    if (filp->inode && filp->inode->ops && filp->inode->ops->close)
        filp->inode->ops->close(filp->inode, filp);

    /* Decrement dentry refcount to allow eviction when no files
     * reference this dentry. */
    vfs_lock();
    if (filp->inode && filp->inode->dentry) {
        if (filp->inode->dentry->refcount > 0)
            filp->inode->dentry->refcount--;
    }
    /* FIXED (v4.2.5): BUG-VFS-REFCOUNT — release the inode cache reference
     * that was acquired by vfs_iget() in vfs_lookup(). Without this, the
     * inode refcount never drops to zero and the inode is never evicted. */
    if (filp->inode) {
        vfs_iput(filp->inode);
    }
    vfs_unlock();

    kfree(filp);
    return 0;
}

/*
 * vfs_file_dup: Increment refcount for fork/clone fd sharing.
 * Returns 0 on success, -1 if filp is NULL.
 */
int vfs_file_dup(struct file *filp) {
    if (!filp) return -1;
    if (filp->refcount <= 0) return -1;
    __sync_fetch_and_add(&filp->refcount, 1);
    return 0;
}

/* ================================================================
 * vfs_mkdir — Create a directory
 * ================================================================ */
int vfs_mkdir(const char *path) {
    if (!root_sb || !root_dentry || !path || path[0] != '/') return -1;

    /* Find the parent directory and the new directory name */
    const char *last_slash = NULL;
    for (const char *p = path; *p; p++) {
        if (*p == '/') last_slash = p;
    }
    /* FIXED (v4.5.1): P1-MKDIR-ROOT — `last_slash == path` was rejected,
     * which made EVERY single-component absolute path ("/syctestdir")
     * fail: for such paths the only slash is the leading one.  The
     * parent_len==1 ("/" parent) case below already handles it. */
    if (!last_slash) return -1;

    /* Extract parent path */
    size_t parent_len = (size_t)(last_slash - path);
    if (parent_len == 0) parent_len = 1; /* parent is "/" */

    char parent_path[256];
    if (parent_len >= sizeof(parent_path)) return -1;
    memcpy(parent_path, path, parent_len);
    parent_path[parent_len] = '\0';
    if (parent_len == 1) parent_path[0] = '/';

    const char *name = last_slash + 1;
    if (*name == '\0') return -1;

    struct inode *parent = vfs_lookup(parent_path);
    if (!parent) return -1;
    if (!parent->is_dir) return -1;
    if (!parent->ops || !parent->ops->mkdir) return -1;

    vfs_lock();
    int ret = parent->ops->mkdir(parent, name);
    vfs_unlock();
    return ret;
}

/* ================================================================
 * vfs_rmdir — Remove an empty directory
 * ================================================================ */
int vfs_rmdir(const char *path) {
    if (!root_sb || !root_dentry || !path || path[0] != '/') return -1;

    /* Find the parent directory and the directory name */
    const char *last_slash = NULL;
    for (const char *p = path; *p; p++) {
        if (*p == '/') last_slash = p;
    }
    /* P1-MKDIR-ROOT: single-component absolute paths ("/syctestdir") have
     * only the leading slash — do not reject them here; the parent_len==1
     * ("/" parent) case below handles them correctly. */
    if (!last_slash) return -1;

    size_t parent_len = (size_t)(last_slash - path);
    if (parent_len == 0) parent_len = 1;

    char parent_path[256];
    if (parent_len >= sizeof(parent_path)) return -1;
    memcpy(parent_path, path, parent_len);
    parent_path[parent_len] = '\0';
    if (parent_len == 1) parent_path[0] = '/';

    const char *name = last_slash + 1;
    if (*name == '\0') return -1;

    struct inode *parent = vfs_lookup(parent_path);
    if (!parent) return -1;
    if (!parent->is_dir) return -1;
    if (!parent->ops || !parent->ops->rmdir) return -1;

    vfs_lock();
    int ret = parent->ops->rmdir(parent, name);
    /* FIXED (v4.3.7): BUG-2E/2H — Invalidate dentry cache entry after
     * removing the directory.  Without this, subsequent lookups return
     * the stale cached dentry instead of re-querying the filesystem. */
    if (ret == 0) {
        struct dentry *child = parent->dentry ?
            dentry_lookup_child(parent->dentry, name) : NULL;
        if (child) {
            if (child->inode) {
                if (child->inode->dentry == child) {
                    vfs_iput(child->inode);
                }
                child->inode = NULL;
            }
            child->flags |= DENTRY_FLAG_NEGATIVE;
        }
    }
    vfs_unlock();
    return ret;
}

/* ================================================================
 * vfs_unlink — Remove a file (not a directory)
 * ================================================================ */
int vfs_unlink(const char *path) {
    if (!root_sb || !root_dentry || !path || path[0] != '/') return -1;

    const char *last_slash = NULL;
    for (const char *p = path; *p; p++) {
        if (*p == '/') last_slash = p;
    }
    /* P1-MKDIR-ROOT: single-component absolute paths have only the
     * leading slash — the parent_len==1 handling below covers them. */
    if (!last_slash) return -1;

    size_t parent_len = (size_t)(last_slash - path);
    if (parent_len == 0) parent_len = 1;

    char parent_path[256];
    if (parent_len >= sizeof(parent_path)) return -1;
    memcpy(parent_path, path, parent_len);
    parent_path[parent_len] = '\0';
    if (parent_len == 1) parent_path[0] = '/';

    const char *name = last_slash + 1;
    if (*name == '\0') return -1;

    struct inode *parent = vfs_lookup(parent_path);
    if (!parent) return -1;
    if (!parent->is_dir) return -1;
    if (!parent->ops || !parent->ops->unlink) return -1;

    vfs_lock();
    int ret = parent->ops->unlink(parent, name);
    /* FIXED (v4.3.7): BUG-2E — Invalidate dentry cache entry after
     * removing the file.  Without this, subsequent lookups return
     * the stale cached dentry instead of re-querying the filesystem. */
    if (ret == 0) {
        struct dentry *child = parent->dentry ?
            dentry_lookup_child(parent->dentry, name) : NULL;
        if (child) {
            if (child->inode) {
                if (child->inode->dentry == child) {
                    vfs_iput(child->inode);
                }
                child->inode = NULL;
            }
            child->flags |= DENTRY_FLAG_NEGATIVE;
        }
    }
    vfs_unlock();
    return ret;
}

/* ================================================================
 * FIXED (v4.5.1): P0-AT — vfs_dentry_path: reconstruct an absolute path
 * from a dentry by walking the parent chain to the root.  100%
 * in-kernel (no path cache lookup, no external state).
 * ================================================================ */
int vfs_dentry_path(struct dentry *d, char *buf, size_t size) {
    if (!d || !buf || size < 2) return -1;

    /* Collect component names from leaf up to the root (bounded). */
    const char *comps[64];
    int n = 0;
    struct dentry *cur = d;
    while (cur && cur != root_dentry && n < 64) {
        if (cur->name) comps[n++] = cur->name;
        cur = cur->parent;
    }
    if (!cur) return -1;  /* detached from the root — cannot reconstruct */

    size_t pos = 0;
    buf[pos++] = '/';
    for (int i = n - 1; i >= 0; i--) {
        size_t clen = strlen(comps[i]);
        if (pos + clen + 1 >= size) return -1;
        memcpy(buf + pos, comps[i], clen);
        pos += clen;
        if (i > 0) buf[pos++] = '/';
    }
    buf[pos] = '\0';
    return 0;
}

/* ================================================================
 * vfs_rename — Rename a file or directory
 * ================================================================ */
int vfs_rename(const char *oldpath, const char *newpath) {
    if (!root_sb || !root_dentry || !oldpath || !newpath) return -1;
    if (oldpath[0] != '/' || newpath[0] != '/') return -1;

    /* Parse old path */
    const char *old_slash = NULL;
    for (const char *p = oldpath; *p; p++) {
        if (*p == '/') old_slash = p;
    }
    if (!old_slash || old_slash == oldpath) return -1;

    size_t old_parent_len = (size_t)(old_slash - oldpath);
    if (old_parent_len == 0) old_parent_len = 1;
    char old_parent_path[256];
    if (old_parent_len >= sizeof(old_parent_path)) return -1;
    memcpy(old_parent_path, oldpath, old_parent_len);
    old_parent_path[old_parent_len] = '\0';
    if (old_parent_len == 1) old_parent_path[0] = '/';
    const char *oldname = old_slash + 1;
    if (*oldname == '\0') return -1;  /* FIXED (v4.2.0): reject empty filename (BUG-FS-M2) */

    /* Parse new path */
    const char *new_slash = NULL;
    for (const char *p = newpath; *p; p++) {
        if (*p == '/') new_slash = p;
    }
    if (!new_slash || new_slash == newpath) return -1;

    size_t new_parent_len = (size_t)(new_slash - newpath);
    if (new_parent_len == 0) new_parent_len = 1;
    char new_parent_path[256];
    if (new_parent_len >= sizeof(new_parent_path)) return -1;
    memcpy(new_parent_path, newpath, new_parent_len);
    new_parent_path[new_parent_len] = '\0';
    if (new_parent_len == 1) new_parent_path[0] = '/';
    const char *newname = new_slash + 1;
    if (*newname == '\0') return -1;  /* FIXED (v4.2.0): reject empty filename (BUG-FS-M2) */

    struct inode *olddir = vfs_lookup(old_parent_path);
    struct inode *newdir = vfs_lookup(new_parent_path);
    if (!olddir || !newdir) return -1;
    if (!olddir->is_dir || !newdir->is_dir) return -1;
    if (!olddir->ops || !olddir->ops->rename) return -1;

    vfs_lock();
    int ret = olddir->ops->rename(olddir, oldname, newdir, newname);
    vfs_unlock();
    return ret;
}

/* ================================================================
 * vfs_chmod — Change file mode
 * ================================================================ */
int vfs_chmod(const char *path, int mode) {
    if (!root_sb || !root_dentry || !path || path[0] != '/') return -1;

    struct inode *inode = vfs_lookup(path);
    if (!inode) return -1;

    /* FIXED (v4.2.8): SEC-CHMOD — store the permission mode to the inode */
    inode->mode = (inode->mode & ~0777) | (mode & 0777);

    /* Also delegate to filesystem-specific chmod if available */
    if (inode->ops && inode->ops->chmod) {
        return inode->ops->chmod(inode, mode);
    }
    return 0;
}

/* ================================================================
 * vfs_ioctl — Device control operation
 * ================================================================ */
int vfs_ioctl(struct file *filp, int request, void *arg) {
    if (!filp || !filp->inode) return -1;
    if (!filp->inode->ops || !filp->inode->ops->ioctl) return -1;
    return filp->inode->ops->ioctl(filp->inode, request, arg);
}
