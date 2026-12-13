/*
 * sysfs.c - Kernel object information filesystem
 *
 * Provides a virtual filesystem mounted at /sys that exposes kernel
 * information to userspace. Each entry is backed by a callback function
 * that generates content on read.
 *
 * Layout:
 *   /sys/kernel/version  - kernel version string
 *   /sys/kernel/ostype   - OS type name
 *
 * FIXED (v4.6.0): RPT-§4.9 / RPT-§10.3 —
 *   - the per-entry `cached_inode` pointer is gone.  Every lookup creates a
 *     fresh inode with refcount == 1 (a real mode and (dev,ino) identity);
 *     the dentry cache is the only cache.  The old cached_inode was written
 *     without ever taking a reference, so the v4.5.0 vfs_iput() shortcut
 *     freed it on the first close while the cache and the dentry kept using
 *     it: `cat /sys/kernel/ostype` twice was a use-after-free, and the next
 *     dentry eviction was a double free;
 *   - sysfs directories implement getdents;
 *   - hostname writes are serialized and an over-long name is rejected
 *     instead of being silently truncated.
 */

#include "fs.h"
#include "vfs.h"
#include "include/version.h"
#include "include/log.h"
#include "include/errno.h"
#include "include/userspace.h"
/* FIXED (v4.3.6): UA-001 */
#include "include/user_access.h"
/* FIXED (v4.11.0): P2-33 — pagetable.h is no longer needed here: the read
 * path used it only for stac()/clac(), and the VFS staging contract means
 * sysfs read/write callbacks always receive kernel pointers. */
#include "mem.h"
#include "mcs_lock.h"   /* FIXED (v4.6.0): RPT-§10.3 — spinlock_t/sysfs_lock */
#include <string.h>
#include <stdint.h>

/* FIXED (v4.3.3): SYSFS-001 — Global hostname for sysfs write support */
static char g_hostname[64] = "aurora";
/* FIXED (v4.6.0): RPT-§10.3 — serializes hostname writers/readers so a
 * concurrent read cannot observe a half-updated name. */
static spinlock_t sysfs_lock = {0};

/* Device id for sysfs (diagnostics / *at paths). */
#define SYSFS_DEV_ID   0x00000400u
static uint32_t sysfs_next_ino = 1;

/* Forward declarations for file_ops tables (referenced before definition) */
static struct file_ops sysfs_file_ops;
static struct file_ops sysfs_dir_ops;

/* ================================================================
 * sysfs entry types
 * ================================================================ */
typedef int (*sysfs_read_fn)(char *buf, size_t size);

struct sysfs_entry {
    const char    *name;
    int            is_dir;
    sysfs_read_fn  read_fn;
    struct sysfs_entry *children;  /* linked list */
    struct sysfs_entry *next;
};

/* ================================================================
 * Inode private data for sysfs
 * ================================================================ */
struct sysfs_inode_data {
    struct sysfs_entry *entry;
};

/* ================================================================
 * File operations
 * ================================================================ */

/* FIXED (v4.5.0): P0-22 — ssize_t return to match struct file_ops.read
 * (incompatible-pointer-type error at sysfs_file_ops init). */
static ssize_t sysfs_read(struct file *filp, void *buf, size_t count, off_t *offset) {
    if (!filp || !filp->inode || !buf || !offset) return -1;
    if (*offset < 0) return -1;

    struct sysfs_inode_data *d = (struct sysfs_inode_data *)filp->inode->priv;
    if (!d || !d->entry || !d->entry->read_fn) return -1;

    /* Use a stack buffer for small sysfs entries */
    char tmp[512];
    int len = d->entry->read_fn(tmp, sizeof(tmp));
    if (len < 0) return -1;

    if (*offset >= (off_t)len) return 0;
    size_t toread = count;
    if ((size_t)(*offset) + toread > (size_t)len)
        toread = (size_t)len - (size_t)(*offset);
    /*
     * FIXED (v4.11.0): P2-33 — no stac()/clac() around the copy.
     *
     * VFS contract (see vfs_read()/vfs_write()): a filesystem read/write
     * callback always receives a KERNEL pointer — vfs_read() stages user
     * buffers through vfs_iobuf first and passes the staging buffer down.
     * The old stac()/clac() pair here was therefore decorative (and the
     * sysfs_write() callback right below already documents and follows the
     * same contract).  Wrapping an unconditional kernel copy in AC=1 only
     * widened the SMAP window and left the AC state to be restored by a
     * later clac(); plain memcpy is correct and consistent with every other
     * filesystem callback.
     */
    memcpy(buf, tmp + (*offset), toread);
    *offset += (off_t)toread;
    return (ssize_t)toread;
}

/* FIXED (v4.3.3): SYSFS-001 — Enable sysfs write support.
 * Previously sysfs was read-only with a SMAP bug in the write path.
 * Now enables safe write for specific attribute files. */
static ssize_t sysfs_write(struct file *filp, const void *buf, size_t count,
                           off_t *offset) {
    if (!filp || !buf || count == 0) return -EINVAL;
    if (!filp->inode || !filp->inode->name) return -ENOENT;

    struct sysfs_inode_data *d = (struct sysfs_inode_data *)filp->inode->priv;
    if (!d || !d->entry) return -ENOENT;

    /* FIXED (v4.6.0): RPT-§4.1 follow-up — VFS staging contract: read/write
     * callbacks ALWAYS receive kernel pointers (vfs_write copies user data
     * into a kernel staging buffer first).  Calling copy_from_user() here
     * re-validated the already-safe kernel buffer against the hardened
     * PTE_USER/1GiB rule and rejected every user write with EFAULT.
     * Use a plain memcpy; the staging layer owns the user/kernel boundary. */
    char tmp[256];
    size_t len = (count > 255) ? 255 : count;
    memcpy(tmp, buf, len);
    tmp[len] = '\0';

    (void)offset;  /* sysfs writes don't use offset */

    /* Parse and apply the write */
    if (strcmp(d->entry->name, "hostname") == 0) {
        size_t hlen = len;
        /* Strip trailing newline if present */
        if (hlen > 0 && tmp[hlen - 1] == '\n') hlen--;
        /* FIXED (v4.6.0): RPT-§10.3 — reject over-long hostnames instead of
         * silently truncating them, and update under the sysfs lock. */
        if (hlen >= sizeof(g_hostname)) return -ENAMETOOLONG;
        spin_lock(&sysfs_lock);
        memcpy(g_hostname, tmp, hlen);
        g_hostname[hlen] = '\0';
        spin_unlock(&sysfs_lock);
        return (ssize_t)len;
    }
    /* For other sysfs files, return -EROFS (read-only) */
    return -EROFS;
}

static int sysfs_open(struct inode *inode, struct file *filp) {
    (void)inode; (void)filp; return 0;
}

static int sysfs_close(struct inode *inode, struct file *filp) {
    (void)inode; (void)filp; return 0;
}

/* ================================================================
 * Inode construction (v4.6.0 reference protocol)
 * ================================================================ */
static struct inode *sysfs_alloc_inode(struct sysfs_entry *entry,
                                       struct dentry *dentry) {
    if (!entry) return NULL;
    struct inode *inode = (struct inode *)kmalloc(sizeof(*inode));
    if (!inode) return NULL;
    memset(inode, 0, sizeof(*inode));
    /* FIXED (v4.7.0): mark the inode as heap-owned so vfs_iput() actually
     * releases it (and its priv/name) at the last reference.  Without this
     * flag every lookup-created inode in this pseudo-filesystem leaked
     * forever — a busy /proc walk exhausted the slab. */
    inode->heap_allocated = 1;

    struct sysfs_inode_data *cd =
        (struct sysfs_inode_data *)kmalloc(sizeof(*cd));
    if (!cd) { kfree(inode); return NULL; }
    memset(cd, 0, sizeof(*cd));
    cd->entry = entry;

    char *name_copy = NULL;
    if (entry->name) {
        size_t nlen = strlen(entry->name);
        name_copy = (char *)kmalloc(nlen + 1);
        if (!name_copy) { kfree(cd); kfree(inode); return NULL; }
        memcpy(name_copy, entry->name, nlen + 1);
    }

    inode->name     = name_copy;
    inode->priv     = cd;
    inode->is_dir   = entry->is_dir;
    inode->ops      = entry->is_dir ? &sysfs_dir_ops : &sysfs_file_ops;
    inode->mode     = entry->is_dir ? 0555 : 0644;
    inode->nlink    = entry->is_dir ? 2 : 1;
    inode->refcount = 1;                 /* creation reference */
    inode->dev      = SYSFS_DEV_ID;
    inode->ino      = sysfs_next_ino++;
    if (dentry) {
        inode->dentry = dentry;
        dentry->inode = inode;
    }
    return inode;
}

static int sysfs_lookup(struct inode *dir, struct dentry *dentry) {
    struct sysfs_inode_data *d = (struct sysfs_inode_data *)dir->priv;
    if (!d || !d->entry || !dentry) return -1;

    struct sysfs_entry *child = d->entry->children;
    while (child) {
        if (child->name && strcmp(child->name, dentry->name) == 0) {
            /* FIXED (v4.6.0): RPT-§4.9 — no cached_inode anymore; every
             * lookup creates a properly referenced inode (the dentry cache
             * deduplicates repeated accesses). */
            struct inode *inode = sysfs_alloc_inode(child, dentry);
            if (!inode) return -1;
            return 0;
        }
        child = child->next;
    }
    return -1;
}

/* ================================================================
 * Directory reads (getdents support)
 *
 * FIXED (v4.6.0): RPT-§10.3 — sysfs dir_ops.read was NULL, so getdents on
 * /sys and /sys/kernel failed.  Same ext2_dir_entry rendering as procfs.
 * ================================================================ */
static int sysfs_emit_dirent(uint8_t *out, size_t *used, size_t count,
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

static ssize_t sysfs_dir_read(struct file *filp, void *buf, size_t count,
                              off_t *offset) {
    if (!filp || !filp->inode || !filp->inode->is_dir || !buf || !offset)
        return -1;
    /*
     * FIXED (v4.11.0): P2-36 — a getdents buffer that cannot hold even the
     * smallest record is a caller error, not end-of-directory.  Returning 0
     * made userspace treat a too-small buffer as EOF and silently lose every
     * remaining entry; report -EINVAL instead.
     */
    if (count < 16) return -EINVAL;

    struct sysfs_inode_data *d = (struct sysfs_inode_data *)filp->inode->priv;
    if (!d || !d->entry) return -1;

    uint8_t *out = (uint8_t *)buf;
    size_t used = 0;
    off_t stream_pos = 0;
    int stop = 0;

    if (sysfs_emit_dirent(out, &used, count, &stream_pos, *offset, ".", 1, 2))
        stop = 1;
    if (!stop &&
        sysfs_emit_dirent(out, &used, count, &stream_pos, *offset, "..", 2, 2))
        stop = 1;

    for (struct sysfs_entry *child = d->entry->children; !stop && child;
         child = child->next) {
        if (!child->name) continue;
        size_t nl = strlen(child->name);
        if (nl == 0 || nl > 255) continue;
        if (sysfs_emit_dirent(out, &used, count, &stream_pos, *offset,
                              child->name, nl, child->is_dir ? 2 : 1))
            stop = 1;
    }

    *offset = stream_pos;
    /* FIXED (v4.11.0): P2-36 — no room for ANY record while entries remain:
     * tell the caller instead of reporting a bogus EOF. */
    if (used == 0 && stop) return -EINVAL;
    return (ssize_t)used;
}

static struct file_ops sysfs_file_ops = {
    .open   = sysfs_open,
    .read   = sysfs_read,
    .write  = sysfs_write,
    .close  = sysfs_close,
    .lookup = NULL,
};

static struct file_ops sysfs_dir_ops = {
    .open   = sysfs_open,
    .read   = sysfs_dir_read,   /* FIXED (v4.6.0): RPT-§10.3 getdents */
    .write  = NULL,
    .close  = sysfs_close,
    .lookup = sysfs_lookup,
};

/* ================================================================
 * Callback functions for sysfs entries
 * ================================================================ */

static int read_version(char *buf, size_t size) {
    (void)size;
    const char *s = AURORAOS_VERSION;
    size_t len = 0;
    for (const char *p = s; *p; p++) len++;
    if (len >= size) len = size - 1;
    memcpy(buf, s, len);
    buf[len] = '\n';
    return (int)(len + 1);
}

/* FIXED (v4.2.7): BUG-OSTYPE-OVERFLOW — When size==0, the old code
 * computed len = size - 1 = (size_t)-1, causing a huge memcpy that
 * smashed the kernel stack.  Now we cap len at size and handle the
 * zero-size case gracefully. */
static int read_ostype(char *buf, size_t size) {
    const char *s = "AuroraOS\n";
    size_t len = 0;
    for (const char *p = s; *p; p++) len++;
    if (len > size) len = size;
    if (len > 0) memcpy(buf, s, len);
    return (int)len;
}

/* FIXED (v4.3.3): SYSFS-001 — Hostname reader now uses g_hostname */
static int read_hostname(char *buf, size_t size) {
    char local[64];
    spin_lock(&sysfs_lock);
    memcpy(local, g_hostname, sizeof(local));
    spin_unlock(&sysfs_lock);

    size_t len = 0;
    for (const char *p = local; *p; p++) len++;
    if (size < 2) return 0;
    if (len + 1 >= size) len = size - 2;
    memcpy(buf, local, len);
    buf[len] = '\n';
    return (int)(len + 1);
}

/* POSIX (v4.2.6): CPU online reader */
static int read_cpu_online(char *buf, size_t size) {
    (void)size;
    const char *s = "0\n";
    size_t len = 0;
    for (const char *p = s; *p; p++) len++;
    if (len >= size) len = size - 1;
    memcpy(buf, s, len);
    return (int)len;
}

/* POSIX (v4.2.6): CPU possible reader */
static int read_cpu_possible(char *buf, size_t size) {
    (void)size;
    const char *s = "0-3\n";
    size_t len = 0;
    for (const char *p = s; *p; p++) len++;
    if (len >= size) len = size - 1;
    memcpy(buf, s, len);
    return (int)len;
}

/* ================================================================
 * sysfs entry tree definition
 * ================================================================ */

/* POSIX (v4.2.6): CPU devices children */
static struct sysfs_entry cpu_children[] = {
    { "online",   0, read_cpu_online,   NULL, NULL },
    { "possible", 0, read_cpu_possible, NULL, NULL },
    { NULL, 0, NULL, NULL, NULL }
};

static struct sysfs_entry kernel_children[] = {
    { "version",  0, read_version,  NULL, NULL },
    { "ostype",   0, read_ostype,   NULL, NULL },
    { "hostname", 0, read_hostname, NULL, NULL },  /* POSIX (v4.2.6) */
    { NULL, 0, NULL, NULL, NULL }
};

static struct sysfs_entry devices_children[] = {
    { "cpu", 1, NULL, cpu_children, NULL },  /* POSIX (v4.2.6) */
    { NULL, 0, NULL, NULL, NULL }
};

static struct sysfs_entry root_children[] = {
    { "kernel",  1, NULL, kernel_children,   NULL },
    { "devices", 1, NULL, devices_children,  NULL },  /* POSIX (v4.2.6) */
    { NULL, 0, NULL, NULL, NULL }
};

static struct sysfs_entry sysfs_root_entry = {
    "", 1, NULL, root_children, NULL
};

/* Link the children lists */
static void sysfs_link_children(void) {
    for (int j = 0; root_children[j].name; j++) {
        if (j + 1 < (int)(sizeof(root_children) / sizeof(root_children[0])) &&
            root_children[j + 1].name)
            root_children[j].next = &root_children[j + 1];
    }
    for (int j = 0; kernel_children[j].name; j++) {
        if (j + 1 < (int)(sizeof(kernel_children) / sizeof(kernel_children[0])) &&
            kernel_children[j + 1].name)
            kernel_children[j].next = &kernel_children[j + 1];
    }
    /* POSIX (v4.2.6): Link new children arrays */
    for (int j = 0; devices_children[j].name; j++) {
        if (j + 1 < (int)(sizeof(devices_children) / sizeof(devices_children[0])) &&
            devices_children[j + 1].name)
            devices_children[j].next = &devices_children[j + 1];
    }
    for (int j = 0; cpu_children[j].name; j++) {
        if (j + 1 < (int)(sizeof(cpu_children) / sizeof(cpu_children[0])) &&
            cpu_children[j + 1].name)
            cpu_children[j].next = &cpu_children[j + 1];
    }
}

/* ================================================================
 * sysfs_create: Create the sysfs filesystem super block
 * ================================================================ */

struct super_block *sysfs_create(void) {
    sysfs_link_children();

    /* Root inode: "" name is heap-allocated by sysfs_alloc_inode so the
     * generic release path is uniform. */
    struct inode *root_inode = sysfs_alloc_inode(&sysfs_root_entry, NULL);
    if (!root_inode) return NULL;

    struct super_block *sb = (struct super_block *)kmalloc(sizeof(*sb));
    if (!sb) {
        struct sysfs_inode_data *d = (struct sysfs_inode_data *)root_inode->priv;
        if (root_inode->name) kfree((void *)root_inode->name);
        if (d) kfree(d);
        kfree(root_inode);
        return NULL;
    }
    memset(sb, 0, sizeof(*sb));

    sb->fs_name = "sysfs";
    sb->root    = root_inode;
    sb->sb_data = NULL;

    return sb;
}

/* ================================================================
 * sysfs_init: Create sysfs and mount it at /sys
 * ================================================================ */

void sysfs_init(void) {
    struct super_block *sys_sb = sysfs_create();
    if (!sys_sb) {
        log_printf(LOG_LEVEL_ERR, "sysfs: failed to create super block\n");
        return;
    }

    if (vfs_mount("/sys", sys_sb) < 0) {
        /* FIXED (v4.6.0): RPT-§10.2 — release the root inode instead of
         * leaking it when the mount fails. */
        log_printf(LOG_LEVEL_ERR, "sysfs: failed to mount at /sys\n");
        struct inode *root = sys_sb->root;
        if (root) {
            struct sysfs_inode_data *d = (struct sysfs_inode_data *)root->priv;
            if (root->name) kfree((void *)root->name);
            if (d) kfree(d);
            kfree(root);
        }
        kfree(sys_sb);
        return;
    }

    log_printf(LOG_LEVEL_INFO, "sysfs: mounted at /sys\n");
}
