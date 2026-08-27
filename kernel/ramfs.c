/*
 * ramfs.c - In-memory filesystem (Phase 1: dentry lookup support)
 *
 * FIXED (v4.1.4): Added ramfs_lock spinlock to protect all linked list
 * operations (lookup, create, mkdir, unlink, write).  Without locking,
 * concurrent SMP access to the children linked list would cause
 * corruption.  (BUG 3.11)
 */
#include "fs.h"
#include "include/log.h"
#include "mem.h"
#include "smp.h"
#include <string.h>

struct ramfs_node {
    struct inode      inode;
    struct ramfs_node *next;     /* next sibling in parent's children list */
    struct ramfs_node *children; /* first child (for directories) */
    char             *data;
};

static struct ramfs_node *ramfs_root = NULL;

/* Protect all ramfs linked list operations (SMP safety) */
static spinlock_t ramfs_lock = {0};

/* Forward declarations for file_ops tables (referenced before definition) */
static struct file_ops ramfs_file_ops;
static struct file_ops ramfs_dir_ops;

/* ================================================================
 * File operations
 * ================================================================ */

static int ramfs_open(struct inode *inode, struct file *filp) {
    (void)inode; (void)filp; return 0;
}

static ssize_t ramfs_read(struct file *filp, void *buf, size_t count,
                          off_t *offset) {
    struct ramfs_node *n = (struct ramfs_node *)filp->inode;
    if (!n || !buf) return -1;
    /*
     * FIXED (v4.2.0): Acquire the ramfs lock to prevent concurrent
     * writes from reallocating n->data while we are reading it.
     * Without this lock, a concurrent ramfs_write could free and
     * replace n->data, causing a use-after-free.  (BUG-FS-H5)
     */
    spin_lock(&ramfs_lock);
    if (*offset >= (off_t)n->inode.size) { spin_unlock(&ramfs_lock); return 0; }
    size_t toread = count;
    if ((size_t)(*offset) + toread > n->inode.size) toread = n->inode.size - (*offset);
    memcpy(buf, n->data + (*offset), toread);
    *offset += toread;
    spin_unlock(&ramfs_lock);
    return toread;
}

static int ramfs_close(struct inode *inode, struct file *filp) {
    (void)inode; (void)filp; return 0;
}

/*
 * ramfs_lookup: Resolve a name within a ramfs directory.
 * Searches the linked list for a matching name.
 */
static int ramfs_lookup(struct inode *dir, struct dentry *dentry) {
    struct ramfs_node *head = (struct ramfs_node *)dir;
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
    struct ramfs_node *head = (struct ramfs_node *)dir;
    if (!head || !head->inode.is_dir || !name) return -1;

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

    n->inode.name = (const char *)kmalloc(strlen(name) + 1);
    if (!n->inode.name) { kfree(n); spin_unlock(&ramfs_lock); return -1; }
    strcpy((char *)n->inode.name, name);

    n->inode.size   = 0;
    n->data         = NULL;
    n->inode.ops    = &ramfs_file_ops;
    n->inode.is_dir = 0;
    n->inode.priv   = NULL;
    n->inode.nlink  = 1;   /* P1-NLINK: no hard links in this kernel */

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
    struct ramfs_node *n = (struct ramfs_node *)filp->inode;
    if (!n || !buf || !offset) return -1;

    /* Guard against negative offset */
    if (*offset < 0) return -1;

    /* No-op write */
    if (count == 0) return 0;

    /* Check for integer overflow: (size_t)(*offset) + count */
    if ((size_t)(*offset) > SIZE_MAX - count) return -1;
    size_t new_size = (size_t)(*offset) + count;

    spin_lock(&ramfs_lock);

    if (new_size > n->inode.size) {
        /* Expand buffer */
        char *new_data = (char *)kmalloc(new_size);
        if (!new_data) { spin_unlock(&ramfs_lock); return -1; }
        if (n->data && n->inode.size > 0)
            memcpy(new_data, n->data, n->inode.size);
        if (n->data) kfree(n->data);
        n->data = new_data;
        n->inode.size = new_size;
    }

    memcpy(n->data + (*offset), buf, count);
    *offset += (off_t)count;

    spin_unlock(&ramfs_lock);
    return (ssize_t)count;
}

/*
 * ramfs_mkdir: Create a directory.
 */
static int ramfs_mkdir(struct inode *dir, const char *name) {
    struct ramfs_node *head = (struct ramfs_node *)dir;
    if (!head || !head->inode.is_dir || !name) return -1;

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

    n->inode.name = (const char *)kmalloc(strlen(name) + 1);
    if (!n->inode.name) { kfree(n); spin_unlock(&ramfs_lock); return -1; }
    strcpy((char *)n->inode.name, name);

    n->inode.size   = 0;
    n->data         = NULL;
    n->inode.ops    = &ramfs_dir_ops;
    n->inode.is_dir = 1;
    n->inode.priv   = NULL;
    n->children     = NULL;

    /* Insert at head of directory children list */
    n->next = head->children;
    head->children = n;

    /* FIXED (v4.5.1): P1-NLINK — real link counts instead of the old
     * size++ misuse: the new empty directory starts at 2 (its own
     * name in the parent + its "." entry) and the parent gains one link
     * from the child's ".." entry. */
    n->inode.nlink  = 2;
    head->inode.nlink++;

    spin_unlock(&ramfs_lock);
    return 0;
}

/*
 * ramfs_unlink: Remove a file (not a directory).
 */
static int ramfs_unlink(struct inode *dir, const char *name) {
    struct ramfs_node *head = (struct ramfs_node *)dir;
    if (!head || !head->inode.is_dir || !name) return -1;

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
            if (cur->inode.name) kfree((void *)cur->inode.name);
            if (cur->data) kfree(cur->data);
            kfree(cur);
            spin_unlock(&ramfs_lock);
            return 0;
        }
        prev = cur;
        cur = cur->next;
    }
    spin_unlock(&ramfs_lock);
    return -1;  /* not found */
}

/*
 * ramfs_rmdir: Remove an empty directory.
 */
static int ramfs_rmdir(struct inode *dir, const char *name) {
    struct ramfs_node *head = (struct ramfs_node *)dir;
    if (!head || !head->inode.is_dir || !name) return -1;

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
            /* P1-NLINK: the removed child's ".." entry no longer links
             * back to this directory. */
            head->inode.nlink--;
            if (cur->inode.name) kfree((void *)cur->inode.name);
            kfree(cur);
            spin_unlock(&ramfs_lock);
            return 0;
        }
        prev = cur;
        cur = cur->next;
    }
    spin_unlock(&ramfs_lock);
    return -1;  /* not found */
}

/*
 * FIXED (v4.5.1): P2-RAMFS-GETDENTS — ramfs directories were
 * unreadable as files (ramfs_dir_ops.read = NULL), so userspace
 * getdents64()/ls on a ramfs directory failed with ENOTDIR.  Render
 * the directory as ext2_dir_entry records (the layout sys_getdents64
 * converts to linux_dirent64): ".", "..", then every child.  The
 * offset is a byte position in this virtual stream, so repeated reads
 * (large directories) resume where the previous read ended.
 */
static int ramfs_emit_dirent(uint8_t *out, size_t *used, size_t count,
                             off_t *stream_pos, off_t offset,
                             const char *name, size_t name_len,
                             uint8_t file_type) {
    size_t rec_len = (8 + name_len + 3) & ~3UL;  /* 4-byte aligned */
    off_t start = *stream_pos;
    *stream_pos = start + (off_t)rec_len;
    if (start < offset) return 0;          /* already consumed */
    if (*used + rec_len > count) return 1; /* no room — caller stops */

    uint8_t *p = out + *used;
    p[0] = p[1] = p[2] = p[3] = 0;         /* d_ino (synthetic: 0) */
    p[4] = (uint8_t)(rec_len & 0xFF);      /* rec_len (LE) */
    p[5] = (uint8_t)((rec_len >> 8) & 0xFF);
    p[6] = (uint8_t)name_len;              /* name_len */
    p[7] = file_type;                      /* EXT2_FT_* */
    memcpy(p + 8, name, name_len);
    *used += rec_len;
    return 0;
}

static ssize_t ramfs_dir_read(struct file *filp, void *buf, size_t count,
                              off_t *offset) {
    struct ramfs_node *dir = (struct ramfs_node *)filp->inode;
    if (!dir || !dir->inode.is_dir || !buf || !offset) return -1;
    if (count < 16) return 0;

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
    return (ssize_t)used;
}

/* P2-TRUNC: truncate a ramfs file to zero length (O_TRUNC). */
static int ramfs_truncate(struct inode *inode) {
    struct ramfs_node *n = (struct ramfs_node *)inode;
    if (!n || n->inode.is_dir) return -1;
    spin_lock(&ramfs_lock);
    if (n->data) {
        kfree(n->data);
        n->data = NULL;
    }
    n->inode.size = 0;
    spin_unlock(&ramfs_lock);
    return 0;
}

static struct file_ops ramfs_file_ops = {
    .open   = ramfs_open,
    .read   = ramfs_read,
    .write  = ramfs_write,
    .close  = ramfs_close,
    .truncate = ramfs_truncate,
    .lookup = NULL,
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
};

/* ================================================================
 * Filesystem operations
 * ================================================================ */

struct super_block *ramfs_create(void) {
    struct ramfs_node *head = (struct ramfs_node *)kmalloc(sizeof(*head));
    if (!head) return NULL;
    memset(head, 0, sizeof(*head));
    head->inode.name  = "";
    head->inode.ops   = &ramfs_dir_ops;  /* root is a directory */
    head->inode.is_dir = 1;
    head->inode.priv  = NULL;
    head->inode.nlink = 2;  /* P1-NLINK: "." self-link (+ ".." counted on parent) */
    head->next = NULL;

    struct super_block *sb = (struct super_block *)kmalloc(sizeof(*sb));
    if (!sb) { kfree(head); return NULL; }
    memset(sb, 0, sizeof(*sb));
    sb->fs_name = "ramfs";
    sb->root    = &head->inode;
    sb->sb_data = head;
    ramfs_root  = head;
    return sb;
}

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

    /* Check for duplicate file names */
    struct ramfs_node *existing = ramfs_root->children;
    while (existing) {
        if (existing->inode.name && strcmp(existing->inode.name, basename) == 0) {
            log_printf(LOG_LEVEL_WARN, "ramfs: duplicate file '%s' ignored\n", basename);
            return -1;
        }
        existing = existing->next;
    }

    struct ramfs_node *n = (struct ramfs_node *)kmalloc(sizeof(*n));
    if (!n) return -1;
    memset(n, 0, sizeof(*n));

    n->inode.name   = kmalloc(strlen(basename) + 1);
    if (!n->inode.name) { kfree(n); return -1; }
    strcpy((char *)n->inode.name, basename);

    n->inode.size = strlen(content);
    n->data = (char *)kmalloc(n->inode.size + 1);
    if (!n->data) { kfree((void *)n->inode.name); kfree(n); return -1; }
    memcpy(n->data, content, n->inode.size);
    n->data[n->inode.size] = '\0';

    n->inode.ops    = &ramfs_file_ops;
    n->inode.is_dir = 0;
    n->inode.priv   = NULL;
    n->inode.nlink  = 1;   /* P1-NLINK */

    /* Insert at head of directory children list */
    n->next = ramfs_root->children;
    ramfs_root->children = n;
    return 0;
}

int ramfs_add_file_data(const char *name, const void *data, size_t size) {
    if (!ramfs_root) return -1;
    if (!name || !data) return -1;

    /* FIXED (v4.3.7): BUG-2C — Extract basename from the path */
    const char *basename = name;
    for (const char *p = name; *p; p++) {
        if (*p == '/') basename = p + 1;
    }
    if (*basename == '\0') return -1;

    /* Check for duplicate file names */
    struct ramfs_node *existing = ramfs_root->children;
    while (existing) {
        if (existing->inode.name && strcmp(existing->inode.name, basename) == 0) {
            log_printf(LOG_LEVEL_WARN, "ramfs: duplicate file '%s' ignored\n", basename);
            return -1;
        }
        existing = existing->next;
    }

    struct ramfs_node *n = (struct ramfs_node *)kmalloc(sizeof(*n));
    if (!n) return -1;
    memset(n, 0, sizeof(*n));

    n->inode.name = kmalloc(strlen(basename) + 1);
    if (!n->inode.name) { kfree(n); return -1; }
    strcpy((char *)n->inode.name, basename);

    n->inode.size = size;
    n->data = (char *)kmalloc(size);
    if (!n->data) { kfree((void *)n->inode.name); kfree(n); return -1; }
    memcpy(n->data, data, size);

    n->inode.ops    = &ramfs_file_ops;
    n->inode.is_dir = 0;
    n->inode.priv   = NULL;
    n->inode.nlink  = 1;   /* P1-NLINK */

    n->next = ramfs_root->children;
    ramfs_root->children = n;
    return 0;
}
