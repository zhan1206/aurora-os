/*
 * ramfs.c - In-memory filesystem (Phase 1: dentry lookup support)
 *
 * FIXED (v4.1.4): Added ramfs_lock spinlock to protect all linked list
 * operations (lookup, create, mkdir, unlink, write).  Without locking,
 * concurrent SMP access to the children linked list would cause
 * corruption.  (BUG 3.11)
 *
 * FIXED (v4.6.0): RPT-§4.9 / RPT-§10.2 — inode references are real now:
 *   - every node/inode is created with refcount == 1 (the directory-tree
 *     reference owned by ramfs) and a real (dev,ino) identity, mode
 *     0644/0755 and a non-zero permission mode;
 *   - unlink/rmdir drop the tree reference but never free a node that is
 *     still referenced by a dentry binding or an open file (POSIX
 *     unlink-while-open: data stays readable until the last close);
 *   - the last reference triggers ramfs_release_inode(), called by
 *     vfs_iput() through ops->release_inode, which frees data/name/node.
 */
#include "fs.h"
#include "vfs.h"
#include "include/log.h"
#include "include/errno.h"   /* FIXED (v4.11.0): P1-22 — EFBIG/ENOSPC */
#include "mem.h"
#include "smp.h"
#include <string.h>

/* Device id for in-memory ramfs instances (diagnostics / *at paths). */
#define RAMFS_DEV_ID   0x00000100u

/* ================================================================
 * FIXED (v4.11.0): P1-22 — bounded memory use for a memory filesystem.
 *
 * ramfs keeps each file in ONE kmalloc() block, so a sparse write such as
 * `lseek(fd, 100 GiB); write(fd, "x", 1)` used to request a 100 GiB heap
 * allocation and even a "reasonable" sparse offset could drain the kernel
 * heap on a 128 MiB machine (the write only fails once the heap is already
 * gone).  Two hard limits are enforced:
 *   - per file: RAMFS_MAX_FILE_BYTES -> EFBIG before anything is allocated;
 *   - whole filesystem: at most 1/4 of physical RAM (>= 4 MiB floor, never
 *     more than half of RAM) -> ENOSPC, tracked exactly in
 *     ramfs_alloc_bytes (the sum of every live node's `capacity`, including
 *     the boot-time embedded files).
 * Growth is geometric (capacity doubles towards the request, capped at the
 * per-file limit) so appending is amortised O(n) instead of the old
 * exact-size realloc that copied the whole file on every write (P3
 * RAMFS-WRITE-QUADRATIC).
 * ================================================================ */
#define RAMFS_MAX_FILE_BYTES  (64u * 1024u * 1024u)

static size_t ramfs_alloc_bytes = 0;   /* guarded by ramfs_lock */

/* Budget in bytes: a quarter of physical RAM, floored at 4 MiB, never more
 * than half of RAM (the kernel's own heap needs the rest). */
static size_t ramfs_total_budget(void) {
    uint64_t total = 0;
    mem_get_stats(&total, NULL, NULL);
    uint64_t budget = total / 4;
    if (budget < 4u * 1024u * 1024u) budget = 4u * 1024u * 1024u;
    if (total != 0 && budget > total / 2) budget = total / 2;
    if (budget < PAGE_SIZE) budget = PAGE_SIZE;
    return (size_t)budget;
}

struct ramfs_node {
    struct inode      inode;
    struct ramfs_node *next;     /* next sibling in parent's children list */
    struct ramfs_node *children; /* first child (for directories) */
    char             *data;
    /* FIXED (v4.9.3): C-FTRUNC-BOUNDS — bytes actually allocated at `data`.
     * `inode.size` is what the user asked for and can be changed
     * independently of the allocation (ftruncate()/O_TRUNC grew it without
     * reallocating), so every read/write must be bounded by THIS value.
     * Before it existed, ramfs_read() copied `inode.size` bytes out of a
     * smaller heap block: ftruncate(fd, 100) on a 10-byte file made the very
     * next read a kernel-heap out-of-bounds read (information disclosure). */
    size_t            capacity;
};

static struct ramfs_node *ramfs_root = NULL;

/* Protect all ramfs linked list operations (SMP safety) */
static spinlock_t ramfs_lock = {0};

/* Unique inode numbers within RAMFS_DEV_ID */
static uint32_t ramfs_next_ino = 1;

/* Free a node's data block; keeps the global byte accounting in sync.
 * Caller holds ramfs_lock.  (FIXED (v4.11.0): P1-22) */
static void ramfs_free_data_locked(struct ramfs_node *n) {
    if (n->data) kfree(n->data);
    n->data = NULL;
    if (ramfs_alloc_bytes >= n->capacity) ramfs_alloc_bytes -= n->capacity;
    else ramfs_alloc_bytes = 0;
    n->capacity = 0;
}

/* Forward declarations for file_ops tables (referenced before definition) */
static struct file_ops ramfs_file_ops;
static struct file_ops ramfs_dir_ops;

/* ================================================================
 * Inode initialization / release (v4.6.0 inode reference protocol)
 * ================================================================ */

/*
 * Fill a fresh node's inode.  The caller owns the creation reference.
 *
 * FIXED (v4.14.0): P0-3 — @uid/@gid are explicit.  New namespace objects
 * created by a process take the caller's filesystem ids (fsuid/fsgid), while
 * the root directory and kernel-embedded files stay root-owned (0/0).  The
 * VFS DAC checks (vfs_access_bits) compare against these fields, so leaving
 * them zero made every guest-created file/directory root-owned and denied
 * the guest access to its own /tmp entries.
 */
static void ramfs_inode_init(struct ramfs_node *n, const char *name,
                             int is_dir, uint32_t uid, uint32_t gid) {
    n->inode.name     = name;
    n->inode.priv     = n;
    n->inode.ops      = is_dir ? &ramfs_dir_ops : &ramfs_file_ops;
    n->inode.is_dir   = is_dir;
    n->inode.mode     = is_dir ? 0755 : 0644;
    n->inode.uid      = (int)uid;
    n->inode.gid      = (int)gid;
    n->inode.nlink    = is_dir ? 2 : 1;
    n->inode.refcount = 1;               /* creation / directory-tree ref */
    n->inode.dev      = RAMFS_DEV_ID;
    n->inode.ino      = ramfs_next_ino++;
}

/* Release the whole node (called by vfs_iput through release_inode). */
static void ramfs_release_inode(struct inode *inode) {
    if (!inode) return;
    struct ramfs_node *n = (struct ramfs_node *)inode->priv;
    if (!n) n = (struct ramfs_node *)inode;   /* inode is the first member */

    spin_lock(&ramfs_lock);
    const char *name = inode->name;
    char *target     = inode->symlink_target;
    ramfs_free_data_locked(n);   /* FIXED (v4.11.0): P1-22 — accounting */
    inode->name = NULL;
    inode->symlink_target = NULL;
    spin_unlock(&ramfs_lock);

    /* The root inode's name is a static "" literal; every other name was
     * kmalloc'd by ramfs. */
    if (name && name[0] != '\0') kfree((void *)name);
    if (target) kfree(target);
    kfree(n);
}

/* ================================================================
 * File operations
 * ================================================================ */

static int ramfs_open(struct inode *inode, struct file *filp) {
    (void)inode; (void)filp; return 0;
}

static ssize_t ramfs_read(struct file *filp, void *buf, size_t count,
                          off_t *offset) {
    struct ramfs_node *n = (struct ramfs_node *)filp->inode->priv;
    if (!n || !buf) return -1;
    /*
     * FIXED (v4.2.0): Acquire the ramfs lock to prevent concurrent
     * writes from reallocating n->data while we are reading it.
     * Without this lock, a concurrent ramfs_write could free and
     * replace n->data, causing a use-after-free.  (BUG-FS-H5)
     */
    spin_lock(&ramfs_lock);
    /* FIXED (v4.9.3): C-FTRUNC-BOUNDS — never trust inode.size alone: it can
     * be larger than the allocation (see struct ramfs_node.capacity).  Reads
     * are bounded by the LOGICAL size, but the bytes that come from past the
     * allocation are supplied as zeros (POSIX hole semantics) instead of
     * being copied out of unrelated heap memory. */
    size_t logical = (size_t)n->inode.size;
    if (*offset < 0 || (size_t)(*offset) >= logical) {
        spin_unlock(&ramfs_lock);
        return 0;
    }
    size_t toread = count;
    if ((size_t)(*offset) + toread > logical)
        toread = logical - (size_t)(*offset);
    if (toread > 0) {
        size_t off = (size_t)(*offset);
        if (off >= n->capacity) {
            memset(buf, 0, toread);
        } else {
            size_t in_alloc = toread;
            if (off + in_alloc > n->capacity) in_alloc = n->capacity - off;
            memcpy(buf, n->data + off, in_alloc);
            if (in_alloc < toread) memset((uint8_t *)buf + in_alloc, 0,
                                          toread - in_alloc);
        }
    }
    *offset += (off_t)toread;
    spin_unlock(&ramfs_lock);
    return (ssize_t)toread;
}

static int ramfs_close(struct inode *inode, struct file *filp) {
    (void)inode; (void)filp; return 0;
}

/*
 * ramfs_lookup: Resolve a name within a ramfs directory.
 * Searches the linked list for a matching name.
 */
static int ramfs_lookup(struct inode *dir, struct dentry *dentry) {
    struct ramfs_node *head = (struct ramfs_node *)dir->priv;
    if (!head || !dentry) return -1;
    spin_lock(&ramfs_lock);
    struct ramfs_node *n = head->children;  /* first child */

    while (n) {
        if (n->inode.name && strcmp(n->inode.name, dentry->name) == 0) {
            dentry->inode = &n->inode;
            n->inode.dentry = dentry;
            spin_unlock(&ramfs_lock);
            return 0;
        }
        n = n->next;  /* next sibling */
    }
    spin_unlock(&ramfs_lock);
    return -1;  /* not found (negative dentry) */
}

/*
 * ramfs_create_file: Create a new file in a ramfs directory.
 * Called when O_CREAT is specified and the file does not exist.
 * Returns 0 on success, -1 on failure.
 *
 * FIXED (v4.1.6): Renamed from ramfs_create to ramfs_create_file
 * to avoid conflict with the external ramfs_create(void) declared
 * in fs.h (BUG 6.4).
 */
static int ramfs_create_file(struct inode *dir, const char *name, int flags) {
    (void)flags;
    struct ramfs_node *head = (struct ramfs_node *)dir->priv;
    if (!head || !head->inode.is_dir || !name) return -1;
    /* FIXED (v4.14.0): P0-3 — the new file belongs to the creating task. */
    uint32_t owner_uid = current ? current->fsuid : 0;
    uint32_t owner_gid = current ? current->fsgid : 0;

    spin_lock(&ramfs_lock);

    /* Check for duplicate name */
    struct ramfs_node *existing = head->children;
    while (existing) {
        if (existing->inode.name && strcmp(existing->inode.name, name) == 0) {
            spin_unlock(&ramfs_lock);
            return -1;  /* Already exists */
        }
        existing = existing->next;
    }

    struct ramfs_node *n = (struct ramfs_node *)kmalloc(sizeof(*n));
    if (!n) { spin_unlock(&ramfs_lock); return -1; }
    memset(n, 0, sizeof(*n));

    char *name_copy = (char *)kmalloc(strlen(name) + 1);
    if (!name_copy) { kfree(n); spin_unlock(&ramfs_lock); return -1; }
    strcpy(name_copy, name);

    ramfs_inode_init(n, name_copy, 0, owner_uid, owner_gid);
    n->data         = NULL;

    /* Insert at head of directory children list */
    n->next = head->children;
    head->children = n;

    spin_unlock(&ramfs_lock);
    return 0;
}

/*
 * ramfs_write: Write data to a ramfs file.
 * If the write extends beyond current file size, the buffer is expanded.
 */
static ssize_t ramfs_write(struct file *filp, const void *buf, size_t count,
                           off_t *offset) {
    struct ramfs_node *n = (struct ramfs_node *)filp->inode->priv;
    if (!n || !buf || !offset) return -1;

    /* No-op write */
    if (count == 0) return 0;

    /*
     * FIXED (v4.15.0): P1-B — O_APPEND is resolved under the filesystem
     * lock, together with the write itself.  The syscall layer used to set
     * filp->offset = inode->size before vfs_write() took any lock, so two
     * appenders could sample the same end and the second overwrote the
     * first.  (A sole-appender fast path is not enough: POSIX makes the
     * offset fix-up atomic with respect to OTHER writers.)
     */
    spin_lock(&ramfs_lock);
    if (filp->flags & O_APPEND) *offset = (off_t)n->inode.size;

    /* Guard against negative offset */
    if (*offset < 0) { spin_unlock(&ramfs_lock); return -1; }

    /* Check for integer overflow: (size_t)(*offset) + count */
    if ((size_t)(*offset) > SIZE_MAX - count) { spin_unlock(&ramfs_lock); return -1; }
    size_t new_size = (size_t)(*offset) + count;

    /*
     * FIXED (v4.11.0): P1-22 — reject an impossible file size before any
     * allocation.  Without this a sparse write at a huge offset reached
     * kmalloc(huge), draining/failing the kernel heap.
     */
    if (new_size > RAMFS_MAX_FILE_BYTES) { spin_unlock(&ramfs_lock); return -EFBIG; }

    if (new_size > n->capacity) {
        /*
         * FIXED (v4.11.0): P1-22 — geometric growth (amortised O(n) append,
         * was exact-size realloc = O(n^2)) with a hard per-file cap and a
         * filesystem-wide budget.
         */
        size_t grow_to = new_size;
        if (n->capacity > 0) {
            size_t geo = n->capacity;
            while (geo < new_size && geo <= RAMFS_MAX_FILE_BYTES / 2) geo <<= 1;
            if (geo > new_size) grow_to = geo;
            if (grow_to > RAMFS_MAX_FILE_BYTES) grow_to = RAMFS_MAX_FILE_BYTES;
        }

        size_t budget = ramfs_total_budget();
        size_t extra  = grow_to - n->capacity;
        if (ramfs_alloc_bytes > budget || extra > budget - ramfs_alloc_bytes) {
            spin_unlock(&ramfs_lock);
            return -ENOSPC;
        }

        char *new_data = (char *)kmalloc(grow_to);
        if (!new_data) { spin_unlock(&ramfs_lock); return -ENOMEM; }
        /*
         * FIXED (v4.7.2): zero the hole between the old end of file and the
         * write offset.  A sparse write (pwrite at offset 4096 on an empty
         * file) used to expose whatever the freshly kmalloc'd block held —
         * i.e. stale heap contents from a previous allocation (audit S-B5).
         *
         * FIXED (1.0): RAMFS-WRITE-OVERREAD — copy only min(capacity, size)
         * bytes from the old block; ftruncate() can grow the logical size
         * beyond the allocation, so the allocation is the hard copy bound.
         */
        memset(new_data, 0, grow_to);
        size_t have = (n->capacity < n->inode.size) ? n->capacity : n->inode.size;
        if (have > grow_to) have = grow_to;
        if (n->data && have > 0) memcpy(new_data, n->data, have);
        if (n->data) kfree(n->data);
        ramfs_alloc_bytes += extra;
        n->data = new_data;
        n->capacity = grow_to;
    }

    memcpy(n->data + (*offset), buf, count);
    if (new_size > n->inode.size) n->inode.size = new_size;
    *offset += (off_t)count;

    spin_unlock(&ramfs_lock);
    return (ssize_t)count;
}

/*
 * ramfs_mkdir: Create a directory.
 */
static int ramfs_mkdir(struct inode *dir, const char *name) {
    struct ramfs_node *head = (struct ramfs_node *)dir->priv;
    if (!head || !head->inode.is_dir || !name) return -1;
    /* FIXED (v4.14.0): P0-3 — the new directory belongs to the creator. */
    uint32_t owner_uid = current ? current->fsuid : 0;
    uint32_t owner_gid = current ? current->fsgid : 0;

    spin_lock(&ramfs_lock);

    /* Check for duplicate name */
    struct ramfs_node *existing = head->children;
    while (existing) {
        if (existing->inode.name && strcmp(existing->inode.name, name) == 0) {
            spin_unlock(&ramfs_lock);
            return -1;
        }
        existing = existing->next;
    }

    struct ramfs_node *n = (struct ramfs_node *)kmalloc(sizeof(*n));
    if (!n) { spin_unlock(&ramfs_lock); return -1; }
    memset(n, 0, sizeof(*n));

    char *name_copy = (char *)kmalloc(strlen(name) + 1);
    if (!name_copy) { kfree(n); spin_unlock(&ramfs_lock); return -1; }
    strcpy(name_copy, name);

    ramfs_inode_init(n, name_copy, 1, owner_uid, owner_gid);
    n->children     = NULL;

    /* Insert at head of directory children list */
    n->next = head->children;
    head->children = n;

    /* FIXED (v4.5.1): P1-NLINK — real link counts instead of the old
     * size++ misuse: the new empty directory starts at 2 (its own
     * name in the parent + its "." entry) and the parent gains one link
     * from the child's ".." entry. */
    head->inode.nlink++;

    spin_unlock(&ramfs_lock);
    return 0;
}

/*
 * ramfs_unlink: Remove a file (not a directory).
 *
 * FIXED (v4.6.0): RPT-§10.2 — the old code kfree'd the node immediately,
 * so open()→unlink()→read() read freed heap.  The node is now unlinked from
 * the directory and its tree reference dropped; the last reference (dentry
 * binding / open file) destroys it in ramfs_release_inode().
 */
static int ramfs_unlink(struct inode *dir, const char *name) {
    struct ramfs_node *head = (struct ramfs_node *)dir->priv;
    if (!head || !head->inode.is_dir || !name) return -1;

    struct ramfs_node *victim = NULL;

    spin_lock(&ramfs_lock);

    struct ramfs_node *prev = NULL;
    struct ramfs_node *cur = head->children;
    while (cur) {
        if (cur->inode.name && strcmp(cur->inode.name, name) == 0) {
            if (cur->inode.is_dir) { spin_unlock(&ramfs_lock); return -1; }
            if (prev)
                prev->next = cur->next;
            else
                head->children = cur->next;
            cur->next = NULL;
            cur->inode.nlink = 0;
            victim = cur;
            break;
        }
        prev = cur;
        cur = cur->next;
    }
    spin_unlock(&ramfs_lock);

    if (!victim) return -1;

    /* Drop the directory-tree reference through the generic VFS helper:
     * that serializes with every other reference change (vfs_lock) and
     * destroys the node only when no dentry/open-file reference is left. */
    vfs_iput(&victim->inode);
    return 0;
}

/*
 * ramfs_rmdir: Remove an empty directory.
 *
 * FIXED (v4.6.0): RPT-§10.2 — same deferred-destroy rule as unlink (a
 * directory can be the cwd/dirfd of a process, so references may outlive
 * the removal).
 */
static int ramfs_rmdir(struct inode *dir, const char *name) {
    struct ramfs_node *head = (struct ramfs_node *)dir->priv;
    if (!head || !head->inode.is_dir || !name) return -1;
    /* FIXED (1.0): RMDIR-DOTDOT — never resolve "." or ".." here. */
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return -1;

    struct ramfs_node *victim = NULL;

    spin_lock(&ramfs_lock);

    struct ramfs_node *prev = NULL;
    struct ramfs_node *cur = head->children;
    while (cur) {
        if (cur->inode.name && strcmp(cur->inode.name, name) == 0) {
            if (!cur->inode.is_dir) { spin_unlock(&ramfs_lock); return -1; }
            if (cur->children) { spin_unlock(&ramfs_lock); return -1; }
            if (prev)
                prev->next = cur->next;
            else
                head->children = cur->next;
            cur->next = NULL;
            /* P1-NLINK: the removed child's ".." entry no longer links
             * back to this directory. */
            head->inode.nlink--;
            cur->inode.nlink = 0;
            victim = cur;
            break;
        }
        prev = cur;
        cur = cur->next;
    }
    spin_unlock(&ramfs_lock);

    if (!victim) return -1;

    vfs_iput(&victim->inode);   /* deferred destroy (see unlink) */
    return 0;
}

/*
 * FIXED (v4.14.0): P1-9 — is @target a directory inside @root's subtree?
 *
 * The old rename cycle check walked the caller-visible dentry parent chain
 * without any lock: dentry eviction could free the next link while it was
 * being followed (UAF read), and a newdir whose dentry had already been
 * detached (newdir->dentry == NULL) silently skipped the check and allowed
 * a directory to be moved into its own subtree (fail-open).
 *
 * ramfs_lock already serializes every mutation of the children lists (this
 * is the lock the rename itself runs under), so the filesystem's own tree is
 * the authoritative, race-free structure to inspect.  Walking children
 * downward needs no dentry and no vfs_lock (which is private to vfs.c and
 * not exported).  The depth bound is the VFS path component limit: anything
 * deeper cannot be named by a path, and hitting the bound is treated as
 * "contains" so the caller refuses the rename (fail-closed) rather than
 * recursing without bound.  Caller must hold ramfs_lock.
 */
#define RAMFS_MAX_DIR_DEPTH 64
static int ramfs_subtree_contains(struct ramfs_node *root,
                                  struct ramfs_node *target, int depth) {
    if (!root || !target) return 1;             /* no proven absence */
    if (root == target) return 1;
    if (depth >= RAMFS_MAX_DIR_DEPTH) return 1;  /* fail closed */
    for (struct ramfs_node *c = root->children; c; c = c->next) {
        if (c == target) return 1;
        if (c->inode.is_dir &&
            ramfs_subtree_contains(c, target, depth + 1))
            return 1;
    }
    return 0;
}

/* ================================================================
 * ramfs_rename: rename/move an entry within one ramfs instance
 *
 * 1.0 backlog S10: ramfs had no rename operation at all, so
 * SYS_RENAME -> vfs_rename -> dir->ops->rename could never work on the
 * default ramfs root (the shell's `mv` was impossible).  This implements
 * POSIX rename inside ramfs:
 *   - the source entry is detached from its directory first,
 *   - an existing target is replaced (file -> file, dir -> empty dir only),
 *   - a moved directory keeps the parent link counts right,
 *   - the node's inode (and therefore any open file) is preserved.
 * Everything happens under ramfs_lock; the replaced node is released after
 * the lock is dropped so that open descriptors on it stay valid (the same
 * deferred-destroy contract unlink/rmdir use).
 * ================================================================ */
static int ramfs_rename(struct inode *olddir, const char *oldname,
                        struct inode *newdir, const char *newname) {
    if (!olddir || !newdir || !oldname || !newname) return -1;
    /* Both directories must belong to this ramfs instance: vfs_rename()
     * already rejects cross-filesystem moves, but the ops pointer is the
     * definitive check before casting priv to struct ramfs_node. */
    if (olddir->ops != &ramfs_dir_ops || newdir->ops != &ramfs_dir_ops) {
        return -1;
    }

    struct ramfs_node *oldh = (struct ramfs_node *)olddir->priv;
    struct ramfs_node *newh = (struct ramfs_node *)newdir->priv;
    if (!oldh || !newh || !oldh->inode.is_dir || !newh->inode.is_dir) {
        return -1;
    }

    char *name_copy = (char *)kmalloc(strlen(newname) + 1);
    if (!name_copy) return -1;
    strcpy(name_copy, newname);

    int same_dir = (oldh == newh);
    struct ramfs_node *moved = NULL;
    struct ramfs_node *replaced = NULL;

    spin_lock(&ramfs_lock);

    /* Locate the source node. */
    struct ramfs_node *prev = NULL;
    struct ramfs_node *cur = oldh->children;
    while (cur) {
        if (cur->inode.name && strcmp(cur->inode.name, oldname) == 0) {
            moved = cur;
            break;
        }
        prev = cur;
        cur = cur->next;
    }
    if (!moved) {
        spin_unlock(&ramfs_lock);
        kfree(name_copy);
        return -1;
    }

    /*
     * Refuse moving a directory into its own subtree (would detach the
     * subtree from the namespace and make the walk loop).
     * FIXED (v4.14.0): P1-9 — check the authoritative children tree under
     * ramfs_lock (see ramfs_subtree_contains) instead of following dentry
     * parent pointers without a lock.  A missing dentry is refused
     * explicitly (fail-closed) rather than letting the check be skipped.
     */
    if (moved->inode.is_dir) {
        if (newdir->dentry == NULL ||
            ramfs_subtree_contains(moved, newh, 0)) {
            spin_unlock(&ramfs_lock);
            kfree(name_copy);
            return -1;
        }
    }

    /* Detach the source from its old directory. */
    if (prev) prev->next = moved->next;
    else oldh->children = moved->next;
    moved->next = NULL;

    /* Look the target up again (the list may have changed above). */
    struct ramfs_node *tprev = NULL;
    struct ramfs_node *tcur = newh->children;
    while (tcur) {
        if (tcur->inode.name && strcmp(tcur->inode.name, newname) == 0) {
            replaced = tcur;
            break;
        }
        tprev = tcur;
        tcur = tcur->next;
    }

    if (replaced) {
        int ok = 1;
        if (replaced->inode.is_dir) {
            /* POSIX: a directory can only replace an empty directory. */
            if (!moved->inode.is_dir || replaced->children != NULL) ok = 0;
        } else if (moved->inode.is_dir) {
            ok = 0;   /* directory cannot replace a file */
        }
        if (!ok) {
            /* Put the source back where it was (list order is irrelevant,
             * only the namespace contents matter). */
            moved->next = oldh->children;
            oldh->children = moved;
            spin_unlock(&ramfs_lock);
            kfree(name_copy);
            return -1;
        }
        if (tprev) tprev->next = replaced->next;
        else newh->children = replaced->next;
        replaced->next = NULL;
        replaced->inode.nlink = 0;
        if (replaced->inode.is_dir) newh->inode.nlink--;
    }

    /* Directory moved between parents: the ".." links change. */
    if (moved->inode.is_dir && !same_dir) {
        oldh->inode.nlink--;
        newh->inode.nlink++;
    }

    kfree((void *)moved->inode.name);
    moved->inode.name = name_copy;

    /* Insert at the head of the target directory. */
    moved->next = newh->children;
    newh->children = moved;

    spin_unlock(&ramfs_lock);

    if (replaced) vfs_iput(&replaced->inode);   /* deferred destroy */
    return 0;
}

/*
 * FIXED (v4.5.1): P2-RAMFS-GETDENTS — ramfs directories were
 * unreadable as files (ramfs_dir_ops.read = NULL), so userspace
 * getdents64()/ls on a ramfs directory failed with ENOTDIR.  Render
 * the directory as ext2_dir_entry records (the layout sys_getdents64
 * converts to linux_dirent64): ".", "..", then every child.  The
 * offset is a byte position in this virtual stream, so repeated reads
 * (large directories) resume where the previous read ended.
 *
 * FIXED (v4.6.0): RPT-§10.2 — the old helper advanced the stream position
 * before checking whether the entry fit, so an entry that did not fit in
 * the caller's buffer was consumed and lost forever.  The position now
 * advances only for entries that are actually returned (or were already
 * returned in an earlier call).
 */
static int ramfs_emit_dirent(uint8_t *out, size_t *used, size_t count,
                             off_t *stream_pos, off_t offset,
                             const char *name, size_t name_len,
                             uint8_t file_type) {
    size_t rec_len = (8 + name_len + 3) & ~3UL;  /* 4-byte aligned */
    off_t start = *stream_pos;
    if (start < offset) {                       /* already consumed */
        *stream_pos = start + (off_t)rec_len;
        return 0;
    }
    if (*used + rec_len > count) return 1;      /* no room — do not consume */

    uint8_t *p = out + *used;
    p[0] = p[1] = p[2] = p[3] = 0;         /* d_ino (synthetic: 0) */
    p[4] = (uint8_t)(rec_len & 0xFF);      /* rec_len (LE) */
    p[5] = (uint8_t)((rec_len >> 8) & 0xFF);
    p[6] = (uint8_t)name_len;              /* name_len */
    p[7] = file_type;                      /* EXT2_FT_* */
    memcpy(p + 8, name, name_len);
    *used += rec_len;
    *stream_pos = start + (off_t)rec_len;
    return 0;
}

static ssize_t ramfs_dir_read(struct file *filp, void *buf, size_t count,
                              off_t *offset) {
    struct ramfs_node *dir = (struct ramfs_node *)filp->inode->priv;
    if (!dir || !dir->inode.is_dir || !buf || !offset) return -1;
    /* FIXED (v4.11.0): P2-36 — too small for one dirent is EINVAL, not EOF. */
    if (count < 16) return -EINVAL;

    uint8_t *out = (uint8_t *)buf;
    size_t used = 0;
    off_t stream_pos = 0;
    int stop = 0;

    spin_lock(&ramfs_lock);

    /* "." and ".." (EXT2_FT_DIR = 2) */
    if (ramfs_emit_dirent(out, &used, count, &stream_pos, *offset, ".", 1, 2))
        stop = 1;
    if (!stop &&
        ramfs_emit_dirent(out, &used, count, &stream_pos, *offset, "..", 2, 2))
        stop = 1;

    /* children: EXT2_FT_REG_FILE = 1, EXT2_FT_DIR = 2 */
    for (struct ramfs_node *n = dir->children; !stop && n; n = n->next) {
        const char *nm = n->inode.name;
        if (!nm) continue;
        size_t nl = strlen(nm);
        if (nl == 0 || nl > 255) continue;
        if (ramfs_emit_dirent(out, &used, count, &stream_pos, *offset,
                              nm, nl, n->inode.is_dir ? 2 : 1))
            stop = 1;
    }

    *offset = stream_pos;
    spin_unlock(&ramfs_lock);
    /* FIXED (v4.11.0): P2-36 — entries remain but none fit: -EINVAL. */
    if (used == 0 && stop) return -EINVAL;
    return (ssize_t)used;
}

/* P2-TRUNC: truncate a ramfs file to zero length (O_TRUNC). */
static int ramfs_truncate(struct inode *inode) {
    struct ramfs_node *n = (struct ramfs_node *)inode->priv;
    if (!n || n->inode.is_dir) return -1;
    spin_lock(&ramfs_lock);
    ramfs_free_data_locked(n);   /* FIXED (v4.11.0): P1-22 — accounting */
    n->inode.size = 0;
    spin_unlock(&ramfs_lock);
    return 0;
}

/*
 * FIXED (1.0): FTRUNCATE-REAL — resize to an arbitrary length.
 *
 * ftruncate(fd, N) for N != 0 used to fall through to a bare
 * `inode->size = N` in the VFS with no allocation behind it.  The file then
 * had size > capacity, and the next write copied `inode->size` bytes out of
 * a `capacity`-byte block: a kernel heap over-read whose tail (stale heap
 * contents from a previous allocation) was then written into the file
 * visible to userspace.
 *
 * Growing allocates exactly N bytes and zero-fills them, so the extended
 * region reads as zeros as POSIX requires and no heap residue is exposed.
 * Shrinking keeps the first min(capacity, N) bytes.
 */
static int ramfs_truncate_size(struct inode *inode, size_t size) {
    struct ramfs_node *n = (struct ramfs_node *)inode->priv;
    if (!n || n->inode.is_dir) return -1;

    /* FIXED (v4.11.0): P1-22 — ftruncate() may not create an allocation
     * larger than the per-file limit either. */
    if (size > RAMFS_MAX_FILE_BYTES) return -EFBIG;

    spin_lock(&ramfs_lock);

    char *new_data = NULL;
    if (size > 0) {
        /* Budget: only the additional bytes count against the limit.
         * (FIXED (v4.11.0): P1-22 — a shrink or resize-within-allocation has
         * extra == 0 and must never be refused for budget reasons.) */
        size_t budget = ramfs_total_budget();
        size_t extra = (size > n->capacity) ? size - n->capacity : 0;
        if (extra > 0 &&
            (ramfs_alloc_bytes > budget || extra > budget - ramfs_alloc_bytes)) {
            spin_unlock(&ramfs_lock);
            return -ENOSPC;
        }
        new_data = (char *)kmalloc(size);
        if (!new_data) { spin_unlock(&ramfs_lock); return -ENOMEM; }
        memset(new_data, 0, size);

        /* Neither n->data nor the logical size is trustworthy as a copy
         * length: the allocation is the hard bound, the size is the
         * logical one.  Take the smaller of the two, then clamp to the
         * new (possibly smaller) length. */
        size_t have = (n->capacity < n->inode.size) ? n->capacity : n->inode.size;
        if (have > size) have = size;
        if (n->data && have) memcpy(new_data, n->data, have);
    }

    if (n->data) kfree(n->data);
    n->data = new_data;
    /* Keep the global accounting exact across the resize. */
    if (ramfs_alloc_bytes >= n->capacity) ramfs_alloc_bytes -= n->capacity;
    else ramfs_alloc_bytes = 0;
    n->capacity = size;
    ramfs_alloc_bytes += size;
    n->inode.size = size;

    spin_unlock(&ramfs_lock);
    return 0;
}

static struct file_ops ramfs_file_ops = {
    .open   = ramfs_open,
    .read   = ramfs_read,
    .write  = ramfs_write,
    .close  = ramfs_close,
    .truncate = ramfs_truncate,
    .truncate_size = ramfs_truncate_size,
    .lookup = NULL,
    .release_inode = ramfs_release_inode,   /* FIXED (v4.6.0): RPT-§4.9 */
};

static struct file_ops ramfs_dir_ops = {
    .open   = ramfs_open,
    .read   = ramfs_dir_read,  /* FIXED (v4.5.1): P2-RAMFS-GETDENTS */
    .write  = NULL,
    .close  = ramfs_close,
    .lookup = ramfs_lookup,
    .create = ramfs_create_file,
    .mkdir  = ramfs_mkdir,
    .unlink = ramfs_unlink,
    .rmdir  = ramfs_rmdir,
    .rename = ramfs_rename,    /* 1.0 backlog S10: `mv` on the ramfs root */
    .release_inode = ramfs_release_inode,   /* FIXED (v4.6.0): RPT-§4.9 */
};

/* ================================================================
 * Filesystem operations
 * ================================================================ */

struct super_block *ramfs_create(void) {
    struct ramfs_node *head = (struct ramfs_node *)kmalloc(sizeof(*head));
    if (!head) return NULL;
    memset(head, 0, sizeof(*head));
    /* Root of the filesystem: kernel-owned (uid/gid 0), never the caller. */
    ramfs_inode_init(head, "", 1, 0, 0);   /* root: static name, tree reference */
    head->inode.nlink = 2;  /* P1-NLINK: "." self-link (+ ".." counted on parent) */
    head->next = NULL;

    struct super_block *sb = (struct super_block *)kmalloc(sizeof(*sb));
    if (!sb) {
        kfree(head);
        return NULL;
    }
    memset(sb, 0, sizeof(*sb));
    sb->fs_name = "ramfs";
    sb->root    = &head->inode;
    sb->sb_data = head;
    ramfs_root  = head;
    return sb;
}

/*
 * FIXED (v4.6.0): RPT-§10.2 — ramfs_add_file()/ramfs_add_file_data() are
 * boot-time helpers (they always create nodes in the ramfs root), but they
 * are now serialized by ramfs_lock and create fully initialised inodes
 * (refcount, mode, dev/ino) like every other path.  The shell also calls
 * ramfs_add_file() at runtime, so the lock is not merely documentary.
 */

int ramfs_add_file(const char *name, const char *content) {
    if (!ramfs_root) return -1;
    if (!name) return -1;
    /* Allow empty content (will create a zero-length file) */
    if (!content) content = "";

    /* FIXED (v4.3.7): BUG-2C — Extract basename from the path.
     * Callers (touch, cp, etc.) pass full paths like "/dir/file",
     * but the inode name should be just "file".  Without this,
     * the file is stored with name "/dir/file" and vfs_lookup
     * can never find it (it searches for "file" in the directory). */
    const char *basename = name;
    for (const char *p = name; *p; p++) {
        if (*p == '/') basename = p + 1;
    }
    if (*basename == '\0') return -1;  /* path ends with '/', no filename */

    /* FIXED (v4.11.0): P1-22 — boot/runtime file injection obeys the same
     * per-file and global budgets as write(). */
    size_t content_len = strlen(content);
    size_t want = content_len + 1;   /* content + NUL */
    if (want > RAMFS_MAX_FILE_BYTES) return -1;

    spin_lock(&ramfs_lock);

    /* Check for duplicate file names */
    struct ramfs_node *existing = ramfs_root->children;
    while (existing) {
        if (existing->inode.name && strcmp(existing->inode.name, basename) == 0) {
            spin_unlock(&ramfs_lock);
            log_printf(LOG_LEVEL_WARN, "ramfs: duplicate file '%s' ignored\n", basename);
            return -1;
        }
        existing = existing->next;
    }

    {
        size_t budget = ramfs_total_budget();
        if (ramfs_alloc_bytes > budget || want > budget - ramfs_alloc_bytes) {
            spin_unlock(&ramfs_lock);
            return -1;
        }
    }

    struct ramfs_node *n = (struct ramfs_node *)kmalloc(sizeof(*n));
    if (!n) { spin_unlock(&ramfs_lock); return -1; }
    memset(n, 0, sizeof(*n));

    char *name_copy = (char *)kmalloc(strlen(basename) + 1);
    if (!name_copy) { kfree(n); spin_unlock(&ramfs_lock); return -1; }
    strcpy(name_copy, basename);

    /* Kernel-embedded / boot-injected image files remain root-owned. */
    ramfs_inode_init(n, name_copy, 0, 0, 0);
    n->inode.size = content_len;
    n->data = (char *)kmalloc(want);
    if (!n->data) {
        kfree(name_copy);
        kfree(n);
        spin_unlock(&ramfs_lock);
        return -1;
    }
    memcpy(n->data, content, content_len);
    n->data[content_len] = '\0';
    /* FIXED (v4.9.3): C-FTRUNC-BOUNDS — record what was really allocated. */
    n->capacity = want;
    ramfs_alloc_bytes += want;   /* FIXED (v4.11.0): P1-22 */

    /* Insert at head of directory children list */
    n->next = ramfs_root->children;
    ramfs_root->children = n;

    spin_unlock(&ramfs_lock);
    return 0;
}

int ramfs_add_file_data(const char *name, const void *data, size_t size) {
    if (!ramfs_root) return -1;
    if (!name || !data) return -1;

    /* FIXED (v4.11.0): P1-22 — same limits as write(): per-file cap and the
     * filesystem-wide budget (the embedded user programs are injected
     * through this path at boot). */
    if (size > RAMFS_MAX_FILE_BYTES) return -1;

    /* FIXED (v4.3.7): BUG-2C — Extract basename from the path */
    const char *basename = name;
    for (const char *p = name; *p; p++) {
        if (*p == '/') basename = p + 1;
    }
    if (*basename == '\0') return -1;

    spin_lock(&ramfs_lock);

    /* Check for duplicate file names */
    struct ramfs_node *existing = ramfs_root->children;
    while (existing) {
        if (existing->inode.name && strcmp(existing->inode.name, basename) == 0) {
            spin_unlock(&ramfs_lock);
            log_printf(LOG_LEVEL_WARN, "ramfs: duplicate file '%s' ignored\n", basename);
            return -1;
        }
        existing = existing->next;
    }

    {
        size_t budget = ramfs_total_budget();
        if (ramfs_alloc_bytes > budget || size > budget - ramfs_alloc_bytes) {
            spin_unlock(&ramfs_lock);
            return -1;
        }
    }

    struct ramfs_node *n = (struct ramfs_node *)kmalloc(sizeof(*n));
    if (!n) { spin_unlock(&ramfs_lock); return -1; }
    memset(n, 0, sizeof(*n));

    char *name_copy = (char *)kmalloc(strlen(basename) + 1);
    if (!name_copy) { kfree(n); spin_unlock(&ramfs_lock); return -1; }
    strcpy(name_copy, basename);

    /* Kernel-embedded / boot-injected image files remain root-owned. */
    ramfs_inode_init(n, name_copy, 0, 0, 0);
    n->inode.size = size;
    n->data = (char *)kmalloc(size);
    if (!n->data) {
        kfree(name_copy);
        kfree(n);
        spin_unlock(&ramfs_lock);
        return -1;
    }
    memcpy(n->data, data, size);
    /* FIXED (v4.9.3): C-FTRUNC-BOUNDS — record what was really allocated. */
    n->capacity = size;
    ramfs_alloc_bytes += size;   /* FIXED (v4.11.0): P1-22 */

    n->next = ramfs_root->children;
    ramfs_root->children = n;

    spin_unlock(&ramfs_lock);
    return 0;
}
