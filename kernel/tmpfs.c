/*
 * tmpfs.c - Memory-backed temporary filesystem
 *
 * FIXED (v4.3.3): TMPFS-001 — Implement tmpfs filesystem.
 * Previously /tmp was mounted as RamFS instead of tmpfs.
 * tmpfs is a memory-backed filesystem that supports all VFS operations
 * without persistence.  It uses the slab allocator for metadata and
 * alloc_pages() for file data.
 *
 * FIXED (v4.6.0): RPT-§4.9 / RPT-§10.2 —
 *   - real inode reference counting with deferred destruction (POSIX
 *     unlink-while-open: data and pages survive until the last close);
 *   - page indexes / page-array sizes are size_t (the old uint32_t
 *     truncated >= 16 TiB offsets and the "size updated but data lost"
 *     success return);
 *   - directory reads no longer consume entries that did not fit;
 *   - initialisation failure paths release the root node instead of
 *     leaking a dangling global.
 */
#include "tmpfs.h"
#include "fs.h"
#include "vfs.h"
#include "mem.h"
#include "smp.h"
#include "include/log.h"
#include "include/errno.h"   /* FIXED (v4.11.0): P1-22 — EFBIG/ENOSPC/ENOMEM */
#include <string.h>
#include <stdint.h>

/* Device id for tmpfs instances (diagnostics / *at paths). */
#define TMPFS_DEV_ID   0x00000200u

/* ================================================================
 * FIXED (v4.11.0): P1-22 — bounded sparse-write allocation.
 *
 * tmpfs stores file data in individually allocated pages indexed by a flat
 * pointer array, so `lseek(fd, 100 GiB); write(fd, "x", 1)` used to grow the
 * page array to 100 GiB/4 KiB = 25 Mi entries (a 200 MiB kmalloc!) before a
 * single data page was needed — one syscall could drain the kernel heap, and
 * the sparse "hole" walk also touched every intermediate slot.
 *
 * Three limits now apply:
 *   - per file: TMPFS_MAX_FILE_BYTES -> EFBIG (also bounds the page array
 *     itself to 16 Ki entries = 128 KiB, and growth is geometric so a long
 *     append does not realloc the array on every write);
 *   - data pages: at most 1/4 of physical RAM (>= 4 MiB floor, never more
 *     than half of RAM) -> ENOSPC when the page budget is exhausted,
 *     tracked exactly in tmpfs_total_pages;
 *   - one page-array growth is bounded by the per-file limit instead of by
 *     the caller's offset (a huge offset is rejected by the per-file cap
 *     before any allocation).
 * ================================================================ */
#define TMPFS_MAX_FILE_BYTES  (64u * 1024u * 1024u)
/* Initial page-array capacity: growing in geometric steps keeps appending
 * amortised O(n) and avoids a 4 KiB allocation for every two-page file. */
#define TMPFS_PAGE_TABLE_INIT 256u

static size_t tmpfs_total_pages = 0;   /* live data pages, guarded by tmpfs_lock */

/* Data-page budget: a quarter of physical RAM, floored at 4 MiB, never more
 * than half of RAM.  Returned in pages. */
static size_t tmpfs_page_budget(void) {
    uint64_t total = 0;
    mem_get_stats(&total, NULL, NULL);
    uint64_t bytes = total / 4;
    if (bytes < 4u * 1024u * 1024u) bytes = 4u * 1024u * 1024u;
    if (total != 0 && bytes > total / 2) bytes = total / 2;
    size_t pages = (size_t)(bytes / PAGE_SIZE);
    if (pages == 0) pages = 1;
    return pages;
}

/* ================================================================
 * tmpfs inode private data
 *
 * FIXED (v4.3.8): TMPFS-002 — Use page cache (alloc_page) instead of
 * kmalloc for file data.  Each file's data is stored in an array of
 * page pointers, allowing sparse files, swap awareness, and mmap
 * compatibility with the kernel page cache.
 * ================================================================ */
struct tmpfs_inode {
    struct inode inode;  /* FIXED (v4.4.2): BUILD-11 — add inode member */
    uint32_t ino;
    uint32_t mode;
    uint32_t uid, gid;
    uint64_t atime, mtime, ctime;
    uint32_t nlink;  /* FIXED (v4.3.3): TMPFS-001 — proper nlink tracking */
    void    **pages;  /* FIXED (v4.3.8): TMPFS-002 — page array instead of kmalloc */
    /* FIXED (v4.6.0): RPT-§10.2 — was uint32_t: a 64-bit offset write above
     * 4 GiB of pages truncated the count and silently dropped data while
     * still updating i_size. */
    size_t   num_pages; /* number of allocated page slots */
    struct tmpfs_inode *next;     /* next sibling in parent's children list */
    struct tmpfs_inode *children; /* first child (for directories) */
};

/* ================================================================
 * Static state
 * ================================================================ */
static struct tmpfs_inode *tmpfs_root = NULL;
static spinlock_t tmpfs_lock = {0};
static uint32_t tmpfs_next_ino = 1;

/* Forward declarations */
static struct file_ops tmpfs_file_ops;
static struct file_ops tmpfs_dir_ops;

/* ================================================================
 * Inode initialization / release (v4.6.0 inode reference protocol)
 * ================================================================ */

/*
 * FIXED (v4.14.0): P0-3 — @uid/@gid are explicit and stored in BOTH the
 * private node and the embedded VFS inode (the VFS DAC checks read
 * inode.uid/gid).  Callers: create/mkdir pass the creating task's
 * fsuid/fsgid; the tmpfs root is owned by root (0/0).
 */
static void tmpfs_inode_init(struct tmpfs_inode *n, const char *name,
                             int is_dir, uint32_t uid, uint32_t gid) {
    n->ino            = tmpfs_next_ino++;
    n->mode           = is_dir ? 0755 : 0644;
    n->uid            = uid;
    n->gid            = gid;
    n->nlink          = is_dir ? 2 : 1;
    n->inode.name     = name;
    n->inode.priv     = n;
    n->inode.ops      = is_dir ? &tmpfs_dir_ops : &tmpfs_file_ops;
    n->inode.is_dir   = is_dir;
    n->inode.mode     = (int)n->mode;
    n->inode.uid      = (int)uid;
    n->inode.gid      = (int)gid;
    n->inode.nlink    = n->nlink;
    n->inode.size     = 0;
    n->inode.refcount = 1;               /* creation / directory-tree ref */
    n->inode.dev      = TMPFS_DEV_ID;
    n->inode.ino      = n->ino;
    n->pages          = NULL;
    n->num_pages      = 0;
}

/* Free all data pages of a node.  Called from the release callback. */
static void tmpfs_free_pages_locked(struct tmpfs_inode *n) {
    size_t freed = 0;
    if (n->pages) {
        for (size_t i = 0; i < n->num_pages; i++) {
            if (n->pages[i]) {
                free_page(n->pages[i]);
                n->pages[i] = NULL;
                freed++;
            }
        }
        kfree(n->pages);
        n->pages = NULL;
    }
    n->num_pages = 0;
    /* FIXED (v4.11.0): P1-22 — keep the global page accounting exact. */
    if (tmpfs_total_pages >= freed) tmpfs_total_pages -= freed;
    else tmpfs_total_pages = 0;
}

/* Release the whole node (called by vfs_iput through release_inode). */
static void tmpfs_release_inode(struct inode *inode) {
    if (!inode) return;
    struct tmpfs_inode *n = (struct tmpfs_inode *)inode->priv;
    if (!n) n = (struct tmpfs_inode *)inode;   /* inode is the first member */

    spin_lock(&tmpfs_lock);
    const char *name = inode->name;
    char *target     = inode->symlink_target;
    inode->name = NULL;
    inode->symlink_target = NULL;
    tmpfs_free_pages_locked(n);
    spin_unlock(&tmpfs_lock);

    /* Root's name is the static "" literal; all other names are kmalloc'd. */
    if (name && name[0] != '\0') kfree((void *)name);
    if (target) kfree(target);
    kfree(n);
}

/* ================================================================
 * File operations
 * ================================================================ */

static int tmpfs_open(struct inode *inode, struct file *filp) {
    (void)inode; (void)filp; return 0;
}

static ssize_t tmpfs_read(struct file *filp, void *buf, size_t count,
                          off_t *offset) {
    struct tmpfs_inode *n = (struct tmpfs_inode *)filp->inode->priv;
    if (!n || !buf || !offset) return -1;

    spin_lock(&tmpfs_lock);
    if (*offset < 0 || *offset >= (off_t)n->inode.size) {
        spin_unlock(&tmpfs_lock);
        return 0;
    }

    /* FIXED (v4.3.8): TMPFS-002 — Read from page cache instead of kmalloc buffer.
     * Compute page index and offset, copy from each page in the chain. */
    size_t toread = count;
    if ((size_t)(*offset) + toread > n->inode.size)
        toread = n->inode.size - (size_t)(*offset);

    size_t total = 0;
    char *dst = (char *)buf;
    off_t cur_off = *offset;

    while (total < toread) {
        size_t page_idx = (size_t)(cur_off / (off_t)PAGE_SIZE);
        size_t page_off = (size_t)(cur_off % (off_t)PAGE_SIZE);
        size_t chunk = toread - total;
        if (page_off + chunk > PAGE_SIZE) chunk = PAGE_SIZE - page_off;

        if (page_idx >= n->num_pages || !n->pages || !n->pages[page_idx]) {
            /* Sparse region: read zeros */
            memset(dst + total, 0, chunk);
        } else {
            memcpy(dst + total, (char *)n->pages[page_idx] + page_off, chunk);
        }
        total += chunk;
        cur_off += (off_t)chunk;
    }

    *offset += (off_t)total;
    spin_unlock(&tmpfs_lock);
    return (ssize_t)total;
}

static ssize_t tmpfs_write(struct file *filp, const void *buf, size_t count,
                           off_t *offset) {
    struct tmpfs_inode *n = (struct tmpfs_inode *)filp->inode->priv;
    if (!n || !buf || !offset) return -1;
    if (count == 0) return 0;

    /*
     * FIXED (v4.15.0): P1-B — O_APPEND offset fix-up is atomic with the
     * write: sampled under tmpfs_lock right before the size checks.
     */
    spin_lock(&tmpfs_lock);
    if (filp->flags & O_APPEND) *offset = (off_t)n->inode.size;
    if (*offset < 0) { spin_unlock(&tmpfs_lock); return -1; }

    if ((size_t)(*offset) > SIZE_MAX - count) { spin_unlock(&tmpfs_lock); return -1; }
    size_t new_size = (size_t)(*offset) + count;

    /*
     * FIXED (v4.11.0): P1-22 — reject an impossible file size before any
     * allocation.  Without this a sparse write at a huge offset grew the
     * page-pointer array to huge_offset/PAGE_SIZE entries (lseek(100 GiB)
     * => 200 MiB kmalloc) just to store one data page.
     */
    if (new_size > TMPFS_MAX_FILE_BYTES) { spin_unlock(&tmpfs_lock); return -EFBIG; }

    /* FIXED (v4.3.8): TMPFS-002 — Use alloc_page for page cache.
     * Allocate pages as needed for the write range.  Each page is
     * independently allocated and freed, supporting sparse files
     * and swap awareness.
     *
     * FIXED (v4.6.0): RPT-§10.2 — page count is size_t and both the
     * multiplication and the page-array growth are overflow-checked, so a
     * huge offset either allocates correctly or fails with ENOMEM/EFBIG
     * instead of silently truncating data.
     * FIXED (v4.11.0): P1-22 — geometric, per-file-bounded growth. */
    size_t needed_pages = (new_size + PAGE_SIZE - 1) / PAGE_SIZE;
    if (needed_pages > TMPFS_MAX_FILE_BYTES / PAGE_SIZE) {
        spin_unlock(&tmpfs_lock);
        return -EFBIG;
    }
    if (needed_pages > n->num_pages) {
        size_t target = n->num_pages ? n->num_pages : TMPFS_PAGE_TABLE_INIT;
        while (target < needed_pages) {
            size_t next = target * 2;
            if (next < target || next > TMPFS_MAX_FILE_BYTES / PAGE_SIZE) {
                target = needed_pages;
                break;
            }
            target = next;
        }
        if (target > SIZE_MAX / sizeof(void *)) {
            spin_unlock(&tmpfs_lock);
            return -EFBIG;
        }
        /* Grow the page pointer array */
        void **new_pages = (void **)kmalloc(target * sizeof(void *));
        if (!new_pages) { spin_unlock(&tmpfs_lock); return -ENOMEM; }
        if (n->pages) {
            memcpy(new_pages, n->pages, n->num_pages * sizeof(void *));
            kfree(n->pages);
        }
        /* Initialize new slots to NULL */
        for (size_t i = n->num_pages; i < target; i++) {
            new_pages[i] = NULL;
        }
        n->pages = new_pages;
        n->num_pages = target;
    }

    /*
     * FIXED (v4.7.2): remember the pre-write size so the sparse hole
     * [old_size, offset) can be zeroed once the pages exist.  alloc_page()
     * returns reused memory, which used to leak stale contents through a
     * hole punched by a seek-then-write sequence (audit S-B5).
     */
    size_t tmpfs_old_size = n->inode.size;

    /* Allocate pages for the write range */
    int budget_hit = 0;
    int alloc_failed = 0;
    size_t budget_pages = tmpfs_page_budget();
    size_t start_page = (size_t)(*offset) / PAGE_SIZE;
    size_t end_page = (new_size + PAGE_SIZE - 1) / PAGE_SIZE;
    if (end_page > n->num_pages) end_page = n->num_pages;
    for (size_t pi = start_page; pi < end_page; pi++) {
        if (!n->pages[pi]) {
            /*
             * FIXED (v4.11.0): P1-22 — the filesystem-wide page budget is
             * enforced before every page allocation; the write loop below
             * then stores what fits and reports the partial length.
             */
            if (tmpfs_total_pages >= budget_pages) {
                budget_hit = 1;
                break;
            }
            n->pages[pi] = alloc_page();
            if (!n->pages[pi]) {
                alloc_failed = 1;
                break;
            }
            tmpfs_total_pages++;
        }
    }

    /* Zero the hole that the seek skipped over (if any). */
    if ((size_t)(*offset) > tmpfs_old_size) {
        size_t hs = tmpfs_old_size;
        size_t he = (size_t)(*offset);
        while (hs < he) {
            size_t pi = hs / PAGE_SIZE;
            size_t po = hs % PAGE_SIZE;
            size_t chunk = PAGE_SIZE - po;
            if (chunk > he - hs) chunk = he - hs;
            if (pi < n->num_pages && n->pages[pi])
                memset((char *)n->pages[pi] + po, 0, chunk);
            hs += chunk;
        }
    }

    /* Write data page by page */
    size_t total = 0;
    const char *src = (const char *)buf;
    off_t cur_off = *offset;

    while (total < count) {
        size_t page_idx = (size_t)(cur_off / (off_t)PAGE_SIZE);
        size_t page_off = (size_t)(cur_off % (off_t)PAGE_SIZE);
        size_t chunk = count - total;
        if (page_off + chunk > PAGE_SIZE) chunk = PAGE_SIZE - page_off;

        if (page_idx < n->num_pages && n->pages[page_idx]) {
            memcpy((char *)n->pages[page_idx] + page_off, src + total, chunk);
        } else {
            /* Allocation failed above (or a sparse hole): stop cleanly with
             * the data that could be stored.
             * FIXED (v4.9.3): C-TMPFS-PARTIAL — a partial write must still
             * publish what it stored: the early return left inode.size and the
             * file offset untouched, so the bytes that HAD been copied into
             * the page cache were unreachable (and a later write at the old
             * offset silently overwrote them). */
            if (total > 0) {
                size_t reached = (size_t)(*offset) + total;
                if (reached > n->inode.size) n->inode.size = reached;
                *offset += (off_t)total;
                n->mtime = 1;   /* "modified" marker; see the note below */
            }
            spin_unlock(&tmpfs_lock);
            /* FIXED (v4.11.0): P1-22 — a failed/partial write now reports
             * the real reason: ENOSPC when the page budget ran out, ENOMEM
             * when the page allocator failed. */
            if (total > 0) return (ssize_t)total;
            if (budget_hit) return -ENOSPC;
            return alloc_failed ? -ENOMEM : -EIO;
        }
        total += chunk;
        cur_off += (off_t)chunk;
    }

    if (new_size > n->inode.size)
        n->inode.size = new_size;
    *offset += (off_t)count;
    /* FIXED (v4.9.3): C-TMPFS-MTIME — this wrote 0 with a comment claiming it
     * updated mtime, i.e. it cleared the value it claimed to set.  tmpfs has
     * no wall clock access here, so a write records a non-zero "modified"
     * marker rather than a timestamp; the field is only read back for
     * diagnostics. */
    n->mtime = 1;

    spin_unlock(&tmpfs_lock);
    return (ssize_t)count;
}

static int tmpfs_close(struct inode *inode, struct file *filp) {
    (void)inode; (void)filp; return 0;
}

/* ================================================================
 * Directory operations
 * ================================================================ */

static int tmpfs_lookup(struct inode *dir, struct dentry *dentry) {
    struct tmpfs_inode *head = (struct tmpfs_inode *)dir->priv;
    if (!head || !dentry) return -1;
    spin_lock(&tmpfs_lock);
    struct tmpfs_inode *n = head->children;

    while (n) {
        if (n->inode.name && strcmp(n->inode.name, dentry->name) == 0) {
            dentry->inode = &n->inode;
            n->inode.dentry = dentry;
            spin_unlock(&tmpfs_lock);
            return 0;
        }
        n = n->next;
    }
    spin_unlock(&tmpfs_lock);
    return -1;
}

static int tmpfs_create_file(struct inode *dir, const char *name, int flags) {
    (void)flags;
    struct tmpfs_inode *head = (struct tmpfs_inode *)dir->priv;
    if (!head || !head->inode.is_dir || !name) return -1;
    /* FIXED (v4.14.0): P0-3 — new file is owned by the creating task. */
    uint32_t owner_uid = current ? current->fsuid : 0;
    uint32_t owner_gid = current ? current->fsgid : 0;

    spin_lock(&tmpfs_lock);

    struct tmpfs_inode *existing = head->children;
    while (existing) {
        if (existing->inode.name && strcmp(existing->inode.name, name) == 0) {
            spin_unlock(&tmpfs_lock);
            return -1;
        }
        existing = existing->next;
    }

    struct tmpfs_inode *n = (struct tmpfs_inode *)kmalloc(sizeof(*n));
    if (!n) { spin_unlock(&tmpfs_lock); return -1; }
    memset(n, 0, sizeof(*n));

    char *name_copy = (char *)kmalloc(strlen(name) + 1);
    if (!name_copy) { kfree(n); spin_unlock(&tmpfs_lock); return -1; }
    strcpy(name_copy, name);

    tmpfs_inode_init(n, name_copy, 0, owner_uid, owner_gid);

    n->next = head->children;
    head->children = n;

    spin_unlock(&tmpfs_lock);
    return 0;
}

static int tmpfs_mkdir(struct inode *dir, const char *name) {
    struct tmpfs_inode *head = (struct tmpfs_inode *)dir->priv;
    if (!head || !head->inode.is_dir || !name) return -1;
    /* FIXED (v4.14.0): P0-3 — new directory is owned by the creating task. */
    uint32_t owner_uid = current ? current->fsuid : 0;
    uint32_t owner_gid = current ? current->fsgid : 0;

    spin_lock(&tmpfs_lock);

    struct tmpfs_inode *existing = head->children;
    while (existing) {
        if (existing->inode.name && strcmp(existing->inode.name, name) == 0) {
            spin_unlock(&tmpfs_lock);
            return -1;
        }
        existing = existing->next;
    }

    struct tmpfs_inode *n = (struct tmpfs_inode *)kmalloc(sizeof(*n));
    if (!n) { spin_unlock(&tmpfs_lock); return -1; }
    memset(n, 0, sizeof(*n));

    char *name_copy = (char *)kmalloc(strlen(name) + 1);
    if (!name_copy) { kfree(n); spin_unlock(&tmpfs_lock); return -1; }
    strcpy(name_copy, name);

    tmpfs_inode_init(n, name_copy, 1, owner_uid, owner_gid);
    n->children = NULL;

    /* FIXED (v4.3.3): TMPFS-001 — increment parent nlink for ".." */
    head->nlink++;
    head->inode.nlink++;

    n->next = head->children;
    head->children = n;

    spin_unlock(&tmpfs_lock);
    return 0;
}

/*
 * FIXED (v4.6.0): RPT-§10.2 — unlink/rmdir used to free the node (and its
 * pages) immediately even when a dentry binding or an open file still
 * referenced it: open()→unlink()→read() and write() after unlink touched
 * freed memory.  The node is now detached from the directory, its
 * directory-tree reference is dropped through vfs_iput(), and the release
 * callback frees the pages only at the last reference.
 */
static int tmpfs_unlink(struct inode *dir, const char *name) {
    struct tmpfs_inode *head = (struct tmpfs_inode *)dir->priv;
    if (!head || !head->inode.is_dir || !name) return -1;

    struct tmpfs_inode *victim = NULL;

    spin_lock(&tmpfs_lock);

    struct tmpfs_inode *prev = NULL;
    struct tmpfs_inode *cur = head->children;
    while (cur) {
        if (cur->inode.name && strcmp(cur->inode.name, name) == 0) {
            if (cur->inode.is_dir) { spin_unlock(&tmpfs_lock); return -1; }
            if (prev)
                prev->next = cur->next;
            else
                head->children = cur->next;
            cur->next = NULL;
            cur->nlink = 0;
            cur->inode.nlink = 0;
            victim = cur;
            break;
        }
        prev = cur;
        cur = cur->next;
    }
    spin_unlock(&tmpfs_lock);

    if (!victim) return -1;

    vfs_iput(&victim->inode);
    return 0;
}

static int tmpfs_rmdir(struct inode *dir, const char *name) {
    struct tmpfs_inode *head = (struct tmpfs_inode *)dir->priv;
    if (!head || !head->inode.is_dir || !name) return -1;
    /* FIXED (1.0): RMDIR-DOTDOT — never resolve "." or ".." here. */
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return -1;

    struct tmpfs_inode *victim = NULL;

    spin_lock(&tmpfs_lock);

    struct tmpfs_inode *prev = NULL;
    struct tmpfs_inode *cur = head->children;
    while (cur) {
        if (cur->inode.name && strcmp(cur->inode.name, name) == 0) {
            if (!cur->inode.is_dir) { spin_unlock(&tmpfs_lock); return -1; }
            if (cur->children) { spin_unlock(&tmpfs_lock); return -1; }
            if (prev)
                prev->next = cur->next;
            else
                head->children = cur->next;
            cur->next = NULL;
            /* FIXED (v4.3.3): TMPFS-001 — decrement parent nlink */
            head->nlink--;
            head->inode.nlink--;
            cur->nlink = 0;
            cur->inode.nlink = 0;
            victim = cur;
            break;
        }
        prev = cur;
        cur = cur->next;
    }
    spin_unlock(&tmpfs_lock);

    if (!victim) return -1;

    vfs_iput(&victim->inode);
    return 0;
}

/*
 * FIXED (v4.14.0): P1-9 — subtree containment on the tmpfs children tree,
 * evaluated with tmpfs_lock held (the same lock that serializes every
 * mutation of the tree and this rename).  The old dentry parent-chain walk
 * was lockless (eviction could free a link -> UAF read) and was silently
 * skipped when newdir->dentry == NULL (fail-open).  Walking the real
 * children lists avoids the dentry lifetime problem entirely; vfs_lock is
 * private to vfs.c, so no external locking helper is needed.  Depth is
 * bounded by the VFS path-component limit and overflow fails closed.
 */
#define TMPFS_MAX_DIR_DEPTH 64
static int tmpfs_subtree_contains(struct tmpfs_inode *root,
                                  struct tmpfs_inode *target, int depth) {
    if (!root || !target) return 1;                 /* no proven absence */
    if (root == target) return 1;
    if (depth >= TMPFS_MAX_DIR_DEPTH) return 1;     /* fail closed */
    for (struct tmpfs_inode *c = root->children; c; c = c->next) {
        if (c == target) return 1;
        if (c->inode.is_dir &&
            tmpfs_subtree_contains(c, target, depth + 1))
            return 1;
    }
    return 0;
}

/* ================================================================
 * tmpfs_rename: rename/move an entry within one tmpfs instance
 *
 * 1.0 backlog S10: /tmp is tmpfs, so `mv /tmp/... /tmp/...` needs a real
 * rename operation here too (ramfs gets the same treatment in ramfs.c).
 * Same contract as ramfs_rename: detach the source, replace an existing
 * non-directory target (or an empty directory), keep ".." link counts for
 * moved directories, and drop the replaced node's tree reference only
 * after the lock is released (open files keep working).
 * ================================================================ */
static int tmpfs_rename(struct inode *olddir, const char *oldname,
                        struct inode *newdir, const char *newname) {
    if (!olddir || !newdir || !oldname || !newname) return -1;
    if (olddir->ops != &tmpfs_dir_ops || newdir->ops != &tmpfs_dir_ops) {
        return -1;
    }

    struct tmpfs_inode *oldh = (struct tmpfs_inode *)olddir->priv;
    struct tmpfs_inode *newh = (struct tmpfs_inode *)newdir->priv;
    if (!oldh || !newh || !oldh->inode.is_dir || !newh->inode.is_dir) {
        return -1;
    }

    char *name_copy = (char *)kmalloc(strlen(newname) + 1);
    if (!name_copy) return -1;
    strcpy(name_copy, newname);

    int same_dir = (oldh == newh);
    struct tmpfs_inode *moved = NULL;
    struct tmpfs_inode *replaced = NULL;

    spin_lock(&tmpfs_lock);

    struct tmpfs_inode *prev = NULL;
    struct tmpfs_inode *cur = oldh->children;
    while (cur) {
        if (cur->inode.name && strcmp(cur->inode.name, oldname) == 0) {
            moved = cur;
            break;
        }
        prev = cur;
        cur = cur->next;
    }
    if (!moved) {
        spin_unlock(&tmpfs_lock);
        kfree(name_copy);
        return -1;
    }

    /*
     * Moving a directory into its own subtree would detach it from the
     * namespace.  FIXED (v4.14.0): P1-9 — authoritative children-tree check
     * under tmpfs_lock; a NULL dentry now refuses the rename (fail-closed).
     */
    if (moved->inode.is_dir) {
        if (newdir->dentry == NULL ||
            tmpfs_subtree_contains(moved, newh, 0)) {
            spin_unlock(&tmpfs_lock);
            kfree(name_copy);
            return -1;
        }
    }

    if (prev) prev->next = moved->next;
    else oldh->children = moved->next;
    moved->next = NULL;

    struct tmpfs_inode *tprev = NULL;
    struct tmpfs_inode *tcur = newh->children;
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
            if (!moved->inode.is_dir || replaced->children != NULL) ok = 0;
        } else if (moved->inode.is_dir) {
            ok = 0;
        }
        if (!ok) {
            moved->next = oldh->children;
            oldh->children = moved;
            spin_unlock(&tmpfs_lock);
            kfree(name_copy);
            return -1;
        }
        if (tprev) tprev->next = replaced->next;
        else newh->children = replaced->next;
        replaced->next = NULL;
        replaced->nlink = 0;
        replaced->inode.nlink = 0;
        if (replaced->inode.is_dir) {
            newh->nlink--;
            newh->inode.nlink--;
        }
    }

    if (moved->inode.is_dir && !same_dir) {
        oldh->nlink--;
        oldh->inode.nlink--;
        newh->nlink++;
        newh->inode.nlink++;
    }

    kfree((void *)moved->inode.name);
    moved->inode.name = name_copy;

    moved->next = newh->children;
    newh->children = moved;

    spin_unlock(&tmpfs_lock);

    if (replaced) vfs_iput(&replaced->inode);   /* deferred destroy */
    return 0;
}

/* ================================================================
 * FIXED (v4.5.1): P2-TMPFS-GETDENTS — tmpfs directories were
 * unreadable (tmpfs_dir_ops.read = NULL), so userspace getdents64/ls
 * failed (errno 1).  Same fix as ramfs: render the directory as
 * ext2_dir_entry records (".", "..", children) with byte-offset
 * continuation for large directories.
 *
 * FIXED (v4.6.0): RPT-§10.2 — only entries that fit are consumed; the old
 * helper advanced the stream position before the capacity check, silently
 * losing one entry per too-small buffer.
 * ================================================================ */
static int tmpfs_emit_dirent(uint8_t *out, size_t *used, size_t count,
                             off_t *stream_pos, off_t offset,
                             const char *name, size_t name_len,
                             uint8_t file_type) {
    size_t rec_len = (8 + name_len + 3) & ~3UL;
    off_t start = *stream_pos;
    if (start < offset) {                   /* already consumed */
        *stream_pos = start + (off_t)rec_len;
        return 0;
    }
    if (*used + rec_len > count) return 1;  /* no room — do not consume */

    uint8_t *p = out + *used;
    p[0] = p[1] = p[2] = p[3] = 0;
    p[4] = (uint8_t)(rec_len & 0xFF);
    p[5] = (uint8_t)((rec_len >> 8) & 0xFF);
    p[6] = (uint8_t)name_len;
    p[7] = file_type;
    memcpy(p + 8, name, name_len);
    *used += rec_len;
    *stream_pos = start + (off_t)rec_len;
    return 0;
}

static ssize_t tmpfs_dir_read(struct file *filp, void *buf, size_t count,
                              off_t *offset) {
    struct tmpfs_inode *dir = (struct tmpfs_inode *)filp->inode->priv;
    if (!dir || !dir->inode.is_dir || !buf || !offset) return -1;
    /* FIXED (v4.11.0): P2-36 — too small for one dirent is EINVAL, not EOF. */
    if (count < 16) return -EINVAL;

    uint8_t *out = (uint8_t *)buf;
    size_t used = 0;
    off_t stream_pos = 0;
    int stop = 0;

    spin_lock(&tmpfs_lock);

    if (tmpfs_emit_dirent(out, &used, count, &stream_pos, *offset, ".", 1, 2))
        stop = 1;
    if (!stop &&
        tmpfs_emit_dirent(out, &used, count, &stream_pos, *offset, "..", 2, 2))
        stop = 1;

    for (struct tmpfs_inode *n = dir->children; !stop && n; n = n->next) {
        const char *nm = n->inode.name;
        if (!nm) continue;
        size_t nl = strlen(nm);
        if (nl == 0 || nl > 255) continue;
        if (tmpfs_emit_dirent(out, &used, count, &stream_pos, *offset,
                              nm, nl, n->inode.is_dir ? 2 : 1))
            stop = 1;
    }

    *offset = stream_pos;
    spin_unlock(&tmpfs_lock);
    /* FIXED (v4.11.0): P2-36 — entries remain but none fit: -EINVAL. */
    if (used == 0 && stop) return -EINVAL;
    return (ssize_t)used;
}

/* ================================================================
 * File operations tables
 * ================================================================ */

/* P2-TRUNC: truncate a tmpfs file to zero length (O_TRUNC) — free all
 * page-cache pages and reset the size. */
static int tmpfs_truncate(struct inode *inode) {
    struct tmpfs_inode *n = (struct tmpfs_inode *)inode->priv;
    if (!n || n->inode.is_dir) return -1;
    spin_lock(&tmpfs_lock);
    tmpfs_free_pages_locked(n);
    n->inode.size = 0;
    spin_unlock(&tmpfs_lock);
    return 0;
}

/*
 * FIXED (1.0): FTRUNCATE-REAL — arbitrary-length resize for tmpfs.
 *
 * Growing needs no allocation (tmpfs is sparse: a missing or NULL page slot
 * reads as zeros, see tmpfs_read).  Shrinking releases the pages past the new
 * end and zeroes the tail of the last surviving page — without that last
 * step a shrink-then-grow would expose the old bytes after the former EOF.
 */
static int tmpfs_truncate_size(struct inode *inode, size_t size) {
    struct tmpfs_inode *n = (struct tmpfs_inode *)inode->priv;
    if (!n || n->inode.is_dir) return -1;

    /* FIXED (v4.11.0): P1-22 — a logical size beyond the per-file cap would
     * later need a page array that the cap is supposed to bound. */
    if (size > TMPFS_MAX_FILE_BYTES) return -EFBIG;

    spin_lock(&tmpfs_lock);

    if (size < n->inode.size) {
        size_t keep = (size + PAGE_SIZE - 1) / PAGE_SIZE;
        size_t freed = 0;
        for (size_t i = keep; i < n->num_pages; i++) {
            if (n->pages && n->pages[i]) {
                free_page(n->pages[i]);
                n->pages[i] = NULL;
                freed++;
            }
        }
        /* FIXED (v4.11.0): P1-22 — keep the global page accounting exact. */
        if (tmpfs_total_pages >= freed) tmpfs_total_pages -= freed;
        else tmpfs_total_pages = 0;
        size_t tail = size % PAGE_SIZE;
        if (tail && keep > 0 && n->pages && keep <= n->num_pages &&
            n->pages[keep - 1]) {
            memset((char *)n->pages[keep - 1] + tail, 0, PAGE_SIZE - tail);
        }
    }
    n->inode.size = size;

    spin_unlock(&tmpfs_lock);
    return 0;
}

static struct file_ops tmpfs_file_ops = {
    .open   = tmpfs_open,
    .read   = tmpfs_read,
    .write  = tmpfs_write,
    .close  = tmpfs_close,
    .truncate = tmpfs_truncate,
    .truncate_size = tmpfs_truncate_size,
    .lookup = NULL,
    .release_inode = tmpfs_release_inode,   /* FIXED (v4.6.0): RPT-§4.9 */
};

static struct file_ops tmpfs_dir_ops = {
    .open   = tmpfs_open,
    .read   = tmpfs_dir_read,  /* FIXED (v4.5.1): P2-TMPFS-GETDENTS */
    .write  = NULL,
    .close  = tmpfs_close,
    .lookup = tmpfs_lookup,
    .create = tmpfs_create_file,
    .mkdir  = tmpfs_mkdir,
    .unlink = tmpfs_unlink,
    .rmdir  = tmpfs_rmdir,
    .rename = tmpfs_rename,    /* 1.0 backlog S10: `mv` on /tmp */
    .release_inode = tmpfs_release_inode,   /* FIXED (v4.6.0): RPT-§4.9 */
};

/* ================================================================
 * tmpfs_create: Create a new tmpfs super block
 * ================================================================ */
struct super_block *tmpfs_create(void) {
    struct tmpfs_inode *head = (struct tmpfs_inode *)kmalloc(sizeof(*head));
    if (!head) return NULL;
    memset(head, 0, sizeof(*head));

    /* Root of tmpfs: kernel-owned (uid/gid 0). */
    tmpfs_inode_init(head, "", 1, 0, 0);   /* root: static name, tree reference */
    /*
     * FIXED (v4.14.0): P0-3 — /tmp is the shared temporary directory:
     * world-writable with the sticky bit (01777), root-owned.  Guest login
     * must be able to create entries here (mkdir /tmp/d, cp, mv, rm); the
     * sticky bit is recorded in both mode copies even though the VFS does
     * not enforce deletion restrictions yet.
     */
    head->mode = 01777;
    head->inode.mode = 01777;
    head->inode.nlink = 2;
    head->nlink = 2;
    head->next = NULL;
    head->children = NULL;

    struct super_block *sb = (struct super_block *)kmalloc(sizeof(*sb));
    if (!sb) {
        kfree(head);
        return NULL;
    }
    memset(sb, 0, sizeof(*sb));
    sb->fs_name = "tmpfs";
    sb->root    = &head->inode;
    sb->sb_data = head;
    tmpfs_root  = head;

    return sb;
}

/* ================================================================
 * tmpfs_init: Create tmpfs and mount it at /tmp
 * ================================================================ */
void tmpfs_init(void) {
    /*
     * FIXED (v4.14.0): P0-3 — tmpfs_create() gives the root inode
     * (this is the /tmp directory mounted below) uid/gid 0 and mode 01777,
     * so a logged-in guest can create/remove its own entries there.
     */
    struct super_block *tmpfs_sb = tmpfs_create();
    if (!tmpfs_sb) {
        log_printf(LOG_LEVEL_ERR, "tmpfs: failed to create super block\n");
        return;
    }

    if (vfs_mount("/tmp", tmpfs_sb) < 0) {
        /* FIXED (v4.6.0): RPT-§10.2 — release the root node and super block
         * instead of leaking them and leaving tmpfs_root dangling (the
         * global is only meaningful when the filesystem is mounted). */
        log_printf(LOG_LEVEL_ERR, "tmpfs: failed to mount at /tmp\n");
        struct tmpfs_inode *root = (struct tmpfs_inode *)tmpfs_sb->sb_data;
        tmpfs_root = NULL;
        if (root) {
            struct inode *ri = &root->inode;
            if (ri->name && ri->name[0] != '\0') kfree((void *)ri->name);
            kfree(root);
        }
        kfree(tmpfs_sb);
        return;
    }

    log_printf(LOG_LEVEL_INFO, "tmpfs: mounted at /tmp\n");
}
