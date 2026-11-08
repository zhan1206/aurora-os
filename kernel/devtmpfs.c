/*
 * devtmpfs.c - /dev virtual filesystem implementation
 *
 * Inspired by CoolPotOS's devtmpfs. Provides a simple device
 * filesystem that auto-creates device nodes in /dev.
 *
 * Each device file is backed by a function that handles read/write
 * operations. Uses the existing VFS infrastructure.
 *
 * FIXED (v4.6.0): RPT-§4.9 / RPT-§10.3 —
 *   - the 16-slot name-hash inode cache is gone (hash collisions silently
 *     replaced the cached inode, and entries were never referenced, so the
 *     v4.5.0 vfs_iput() shortcut freed inodes the cache/dentries still
 *     pointed at).  Lookups now create properly referenced inodes and the
 *     dentry cache is the only cache;
 *   - /dev and /dev/usb implement getdents;
 *   - /dev/random no longer busy-waits forever in kernel mode on CPUs
 *     without RDRAND: after a bounded number of hardware failures it
 *     degrades to an in-kernel software generator (documented below);
 *   - a failed mount releases the root inode instead of leaking it.
 */

#include "devtmpfs.h"
#include "block_dev.h"   /* L2: /dev/sd0 raw block access */
#include "fs.h"
#include "vfs.h"
#include "mem.h"
#include "console.h"
#include "include/log.h"
#include "include/errno.h"
#include "include/hid_event.h"  /* FIXED (v4.5.0): P1-DEADLINKS */
#include <string.h>
#include <stdint.h>

/* ================================================================
 * Device entry types
 * ================================================================ */
#define DEV_TYPE_NULL    0
#define DEV_TYPE_ZERO    1
#define DEV_TYPE_CONSOLE 2
#define DEV_TYPE_TTY     3
#define DEV_TYPE_RANDOM  4
#define DEV_TYPE_URANDOM 5
#define DEV_TYPE_STDIN   6   /* POSIX (v4.2.6) */
#define DEV_TYPE_STDOUT  7   /* POSIX (v4.2.6) */
#define DEV_TYPE_STDERR  8   /* POSIX (v4.2.6) */
#define DEV_TYPE_USB_KBD  9   /* FIXED (v4.3.2): USB-001 */
#define DEV_TYPE_USB_MOUSE 10 /* FIXED (v4.3.2): USB-001 */
#define DEV_TYPE_BLK     11   /* L2: raw block device (USB mass storage) */

/* Device id for devtmpfs (diagnostics / *at paths). */
#define DEVTMPFS_DEV_ID   0x00000500u
static uint32_t devtmpfs_next_ino = 1;

struct dev_entry {
    const char *name;
    int         type;
};

/* ================================================================
 * Device inode private data
 * ================================================================ */
/* FIXED (v4.3.8): USB-002 — Add subdirectory support for /dev/usb/.
 * The 'subdir' field identifies the USB subdirectory so that lookups
 * under /dev/usb/ can find kbd0/mouse0 device nodes. */
struct devtmpfs_inode_data {
    int type;  /* DEV_TYPE_* (-1 for directories) */
    int subdir; /* 0=normal device, 1=/dev/usb subdirectory */
};

/* ================================================================
 * Device table
 * ================================================================ */
static struct dev_entry dev_entries[] = {
    { "null",    DEV_TYPE_NULL    },
    { "zero",    DEV_TYPE_ZERO    },
    { "console", DEV_TYPE_CONSOLE },
    { "tty",     DEV_TYPE_TTY     },
    { "random",  DEV_TYPE_RANDOM  },
    { "urandom", DEV_TYPE_URANDOM },
    /* POSIX (v4.2.6): stdio symbolic devices */
    { "stdin",   DEV_TYPE_STDIN   },
    { "stdout",  DEV_TYPE_STDOUT  },
    { "stderr",  DEV_TYPE_STDERR  },
    /* FIXED (v4.3.2): USB-001 — USB HID device nodes */
    { "kbd0",   DEV_TYPE_USB_KBD   },
    { "mouse0", DEV_TYPE_USB_MOUSE },
    /* L2: /dev/sd0 is the first USB mass-storage medium.  Reads and writes
     * go straight to the block layer, so `cat /dev/sd0` shows raw sectors
     * and a filesystem tool can operate on the device. */
    { "sd0",    DEV_TYPE_BLK      },
    { NULL,      0                },  /* sentinel */
};

/* ================================================================
 * Forward declarations
 * ================================================================ */
static struct file_ops devtmpfs_file_ops;
static struct file_ops devtmpfs_dir_ops;
static int devtmpfs_lookup(struct inode *dir, struct dentry *dentry);

/* ================================================================
 * Device read/write handlers
 * ================================================================ */

/*
 * dev_null_read: Always returns EOF (0 bytes).
 */
static ssize_t dev_null_read(struct file *filp, void *buf, size_t count,
                             off_t *offset) {
    (void)filp; (void)buf; (void)count; (void)offset;
    return 0;  /* EOF */
}

/*
 * dev_null_write: Discards all data (returns count as if written).
 */
/*
 * L2: raw block-device access for /dev/sdN.
 *
 * The node is backed by the block layer (block_dev_find), so a read at
 * offset X returns the bytes the medium holds at X.  Unaligned requests are
 * served from a one-sector bounce buffer; aligned multi-sector requests go
 * straight into the caller's buffer.
 */
static ssize_t dev_blk_read(struct file *filp, void *buf, size_t count,
                            off_t *offset) {
    (void)filp;
    extern struct block_device *block_dev_find(const char *name);
    extern int block_dev_read(struct block_device *bdev, void *buf,
                              uint64_t sector, int count, size_t len);
    struct block_device *bdev = block_dev_find("sd0");
    if (!bdev || !buf || !offset || count == 0) return 0;

    size_t done = 0;
    uint8_t *out = (uint8_t *)buf;
    uint8_t *tmp = (uint8_t *)kmalloc(bdev->block_size);
    if (!tmp) return -1;

    while (done < count) {
        uint64_t pos = (uint64_t)(*offset + (off_t)done);
        uint64_t sector = pos / bdev->block_size;
        uint32_t off = (uint32_t)(pos % bdev->block_size);
        if (sector >= bdev->total_sectors * (bdev->block_size / 512)) break;

        if (off == 0 && (count - done) >= bdev->block_size) {
            if (block_dev_read(bdev, out + done, sector, 1,
                               bdev->block_size) != 0) break;
            done += bdev->block_size;
        } else {
            if (block_dev_read(bdev, tmp, sector, 1, bdev->block_size) != 0) break;
            size_t n = bdev->block_size - off;
            if (n > count - done) n = count - done;
            memcpy(out + done, tmp + off, n);
            done += n;
        }
    }
    kfree(tmp);
    *offset += (off_t)done;
    return (ssize_t)done;
}

static ssize_t dev_blk_write(struct file *filp, const void *buf, size_t count,
                             off_t *offset) {
    (void)filp;
    extern struct block_device *block_dev_find(const char *name);
    extern int block_dev_write(struct block_device *bdev, const void *buf,
                               uint64_t sector, int count, size_t len);
    struct block_device *bdev = block_dev_find("sd0");
    if (!bdev || !buf || !offset || count == 0) return 0;

    size_t done = 0;
    const uint8_t *in = (const uint8_t *)buf;
    uint8_t *tmp = (uint8_t *)kmalloc(bdev->block_size);
    if (!tmp) return -1;

    while (done < count) {
        uint64_t pos = (uint64_t)(*offset + (off_t)done);
        uint64_t sector = pos / bdev->block_size;
        uint32_t off = (uint32_t)(pos % bdev->block_size);
        if (sector >= bdev->total_sectors * (bdev->block_size / 512)) break;

        if (off == 0 && (count - done) >= bdev->block_size) {
            if (block_dev_write(bdev, in + done, sector, 1,
                                bdev->block_size) != 0) break;
            done += bdev->block_size;
        } else {
            /* Read-modify-write for a partial sector. */
            if (block_dev_read(bdev, tmp, sector, 1, bdev->block_size) != 0) break;
            size_t n = bdev->block_size - off;
            if (n > count - done) n = count - done;
            memcpy(tmp + off, in + done, n);
            if (block_dev_write(bdev, tmp, sector, 1, bdev->block_size) != 0) break;
            done += n;
        }
    }
    kfree(tmp);
    *offset += (off_t)done;
    return (ssize_t)done;
}

static ssize_t dev_null_write(struct file *filp, const void *buf, size_t count,
                              off_t *offset) {
    (void)filp; (void)buf; (void)offset;
    return (ssize_t)count;  /* Silently discard */
}

/*
 * dev_zero_read: Returns zero-filled buffer.
 */
static ssize_t dev_zero_read(struct file *filp, void *buf, size_t count,
                             off_t *offset) {
    (void)filp; (void)offset;
    if (!buf || count == 0) return 0;
    memset(buf, 0, count);
    return (ssize_t)count;
}

/*
 * dev_zero_write: Discards data (like /dev/null).
 */
static ssize_t dev_zero_write(struct file *filp, const void *buf, size_t count,
                              off_t *offset) {
    (void)filp; (void)buf; (void)offset;
    return (ssize_t)count;
}

/*
 * dev_console_read: Read from console input (blocking line read).
 */
static ssize_t dev_console_read(struct file *filp, void *buf, size_t count,
                                off_t *offset) {
    (void)filp; (void)offset;
    if (!buf || count == 0) return 0;

    /* Block until a line is available from the console */
    int len = console_getline((char *)buf, count);
    if (len <= 0) return 0;
    return (ssize_t)len;
}

/*
 * dev_console_write: Write to the console.
 */
static ssize_t dev_console_write(struct file *filp, const void *buf, size_t count,
                                 off_t *offset) {
    (void)filp; (void)offset;
    if (!buf || count == 0) return 0;

    const char *cbuf = (const char *)buf;
    for (size_t i = 0; i < count; i++) {
        console_putc(cbuf[i]);
    }
    return (ssize_t)count;
}

/*
 * rdrand32: Get a 32-bit random value using RDRAND instruction.
 * Returns 1 on success, 0 if RDRAND is not available or failed.
 *
 * FIXED (v4.1.4): Added retry limit to prevent infinite loop on CPUs
 * without RDRAND support.  RDRAND can fail transiently when the hardware
 * RNG is exhausted, but on CPUs without RDRAND, CF is always 0.  The
 * instruction itself is encoded as `rdrand` which faults (#UD) on CPUs
 * that do not support it; callers guard with the CPUID feature bit (the
 * fallback below covers the non-support case reported by the caller).
 */
static int rdrand32(uint32_t *val) {
    uint8_t ok_byte = 0;
    int retries = 0;
    asm volatile (
        "1:\n\t"
        "rdrand %0\n\t"
        "setc %1\n\t"
        "testb %1, %1\n\t"
        "jnz 2f\n\t"
        "incl %2\n\t"
        "cmpl $10, %2\n\t"
        "jl 1b\n\t"
        "2:\n\t"
        : "=r"(*val), "=qm"(ok_byte), "+r"(retries)
        :
        : "cc"
    );
    return ok_byte;
}

/*
 * dev_has_rdrand: CPUID leaf 1, ECX bit 30.  Executing `rdrand` on a CPU
 * without the feature raises #UD — the v4.1.4 retry loop only bounded the
 * "CF==0" case and would still fault on such CPUs.  Cache the capability.
 */
static int dev_has_rdrand(void) {
    static int cached = -1;
    if (cached < 0) {
        uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
        asm volatile ("cpuid"
                      : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                      : "a"(1), "c"(0));
        (void)eax; (void)ebx; (void)edx;
        cached = (ecx & (1u << 30)) ? 1 : 0;
    }
    return cached;
}

/*
 * Software random fallback.
 *
 * FIXED (v4.6.0): RPT-§10.3 — /dev/random used to `continue` forever when
 * RDRAND failed (CPUs without RDRAND, `make run` without `-cpu max`):
 * an un-preemptible infinite loop in kernel mode.  The hardware path is
 * now bounded and, when it yields nothing, the remaining bytes come from
 * this self-contained xorshift64* generator seeded from the TSC and kernel
 * addresses.  It is not a CSPRNG, but it never blocks the kernel; the
 * degradation is logged once.
 */
static uint64_t dev_rand_state = 0;
static int dev_rand_warned = 0;

static uint64_t dev_rand_next(void) {
    uint64_t x = dev_rand_state;
    if (x == 0) {
        uint32_t lo = 0, hi = 0;
        asm volatile ("rdtsc" : "=a"(lo), "=d"(hi));
        x = ((uint64_t)hi << 32) | (uint64_t)lo;
        x ^= (uint64_t)(uintptr_t)&dev_rand_state;
        if (x == 0) x = 0x9E3779B97F4A7C15ULL;
    }
    /* xorshift64* */
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    dev_rand_state = x;
    return x * 2685821657736338717ULL;
}

/*
 * dev_random_read: Read random bytes.
 *
 * /dev/urandom and /dev/random share one implementation: hardware RDRAND
 * first (bounded retries per word), then the software fallback for the
 * rest.  A read therefore never loops indefinitely in the kernel.
 */
static ssize_t dev_random_read(struct file *filp, void *buf, size_t count,
                                off_t *offset, int blocking) {
    (void)filp; (void)offset;
    if (!buf || count == 0) return 0;

    uint8_t *dst = (uint8_t *)buf;
    size_t remaining = count;

    if (dev_has_rdrand()) {
        while (remaining > 0) {
            uint32_t rand_val;
            if (!rdrand32(&rand_val)) break;    /* bounded inside rdrand32 */
            size_t copy = (remaining < 4) ? remaining : 4;
            memcpy(dst, &rand_val, copy);
            dst += copy;
            remaining -= copy;
        }
    }

    if (remaining > 0) {
        if (!dev_rand_warned) {
            dev_rand_warned = 1;
            log_printf(LOG_LEVEL_WARN,
                       "devtmpfs: RDRAND unavailable, using software PRNG "
                       "fallback for /dev/%s\n",
                       blocking ? "random" : "urandom");
        }
        while (remaining > 0) {
            uint64_t rv = dev_rand_next();
            size_t copy = (remaining < sizeof(rv)) ? remaining : sizeof(rv);
            memcpy(dst, &rv, copy);
            dst += copy;
            remaining -= copy;
        }
    }

    return (ssize_t)count;
}

/*
 * dev_random_write: Discard data (like /dev/null).
 */
static ssize_t dev_random_write(struct file *filp, const void *buf, size_t count,
                                off_t *offset) {
    (void)filp; (void)buf; (void)offset;
    return (ssize_t)count;
}

/* FIXED (v4.5.0): P1-DEADLINKS — the USB HID device handlers were
 * empty ("USB HID driver not connected").  hid_poll() (main.c idle
 * loop) feeds the hid_event queue; these readers now drain it.  The
 * queue is shared: the keyboard reader consumes only key events
 * (dropping mouse events), the mouse reader only mouse events. */
static ssize_t dev_usb_kbd_read(struct file *filp, void *buf, size_t count,
                                off_t *offset) {
    (void)filp; (void)offset;
    if (!buf || count == 0) return 0;

    struct hid_event ev;
    for (int i = 0; i < 16; i++) {
        if (hid_event_pop(&ev) != 0) return 0;  /* queue empty */
        if (ev.type == HID_EVENT_KEY_DOWN) {
            ((uint8_t *)buf)[0] = (uint8_t)(ev.keycode & 0xFF);
            return 1;
        }
        /* Mouse event in the shared queue: drop it (mouse reader's job). */
    }
    return 0;  /* No key events available */
}

static ssize_t dev_usb_kbd_write(struct file *filp, const void *buf, size_t count,
                                 off_t *offset) {
    (void)filp; (void)buf; (void)offset;
    return (ssize_t)count;  /* Discard writes (keyboard is input-only) */
}

static ssize_t dev_usb_mouse_read(struct file *filp, void *buf, size_t count,
                                  off_t *offset) {
    (void)filp; (void)offset;
    if (!buf || count < 3) return 0;

    struct hid_event ev;
    for (int i = 0; i < 16; i++) {
        if (hid_event_pop(&ev) != 0) return 0;  /* queue empty */
        if (ev.type == HID_EVENT_MOUSE_MOVE) {
            uint8_t *out = (uint8_t *)buf;
            out[0] = (uint8_t)(ev.mouse_dz & 0xFF);
            out[1] = (uint8_t)(ev.mouse_x & 0xFF);
            out[2] = (uint8_t)(ev.mouse_y & 0xFF);
            return 3;
        }
        /* Key event in the shared queue: drop it (kbd reader's job). */
    }
    return 0;  /* No mouse events available */
}

static ssize_t dev_usb_mouse_write(struct file *filp, const void *buf, size_t count,
                                   off_t *offset) {
    (void)filp; (void)buf; (void)offset;
    return (ssize_t)count;  /* Discard writes (mouse is input-only) */
}

/* ================================================================
 * Devtmpfs file operations
 * ================================================================ */

static int devtmpfs_open(struct inode *inode, struct file *filp) {
    (void)inode; (void)filp;
    return 0;
}

static ssize_t devtmpfs_read(struct file *filp, void *buf, size_t count,
                             off_t *offset) {
    if (!filp || !filp->inode || !buf) return -EINVAL;

    struct devtmpfs_inode_data *data =
        (struct devtmpfs_inode_data *)filp->inode->priv;
    if (!data) return -EINVAL;

    switch (data->type) {
        case DEV_TYPE_NULL:    return dev_null_read(filp, buf, count, offset);
        case DEV_TYPE_ZERO:    return dev_zero_read(filp, buf, count, offset);
        case DEV_TYPE_CONSOLE: return dev_console_read(filp, buf, count, offset);
        case DEV_TYPE_TTY:     return dev_console_read(filp, buf, count, offset);
        case DEV_TYPE_RANDOM:  return dev_random_read(filp, buf, count, offset, 1);
        case DEV_TYPE_URANDOM: return dev_random_read(filp, buf, count, offset, 0);
        /* POSIX (v4.2.6): stdin maps to fd 0 (console input) */
        case DEV_TYPE_STDIN:   return dev_console_read(filp, buf, count, offset);
        /* POSIX (v4.2.6): stdout/stderr return EOF on read (output-only) */
        case DEV_TYPE_STDOUT:
        case DEV_TYPE_STDERR:  return 0;  /* EOF on read */
        /* FIXED (v4.3.2): USB-001 — USB HID device nodes */
        case DEV_TYPE_USB_KBD:   return dev_usb_kbd_read(filp, buf, count, offset);
        case DEV_TYPE_BLK:       return dev_blk_read(filp, buf, count, offset);
        case DEV_TYPE_USB_MOUSE: return dev_usb_mouse_read(filp, buf, count, offset);
        default:               return -ENXIO;
    }
}

static ssize_t devtmpfs_write(struct file *filp, const void *buf, size_t count,
                              off_t *offset) {
    if (!filp || !filp->inode || !buf) return -EINVAL;

    struct devtmpfs_inode_data *data =
        (struct devtmpfs_inode_data *)filp->inode->priv;
    if (!data) return -EINVAL;

    switch (data->type) {
        case DEV_TYPE_NULL:    return dev_null_write(filp, buf, count, offset);
        case DEV_TYPE_ZERO:    return dev_zero_write(filp, buf, count, offset);
        case DEV_TYPE_CONSOLE: return dev_console_write(filp, buf, count, offset);
        case DEV_TYPE_TTY:     return dev_console_write(filp, buf, count, offset);
        case DEV_TYPE_RANDOM:  return dev_random_write(filp, buf, count, offset);
        case DEV_TYPE_URANDOM: return dev_random_write(filp, buf, count, offset);
        /* POSIX (v4.2.6): stdin discards writes (input-only) */
        case DEV_TYPE_STDIN:   return dev_null_write(filp, buf, count, offset);
        /* POSIX (v4.2.6): stdout/stderr write to console */
        case DEV_TYPE_STDOUT:
        case DEV_TYPE_STDERR:  return dev_console_write(filp, buf, count, offset);
        /* FIXED (v4.3.2): USB-001 — USB HID device nodes */
        case DEV_TYPE_USB_KBD:   return dev_usb_kbd_write(filp, buf, count, offset);
        case DEV_TYPE_BLK:       return dev_blk_write(filp, buf, count, offset);
        case DEV_TYPE_USB_MOUSE: return dev_usb_mouse_write(filp, buf, count, offset);
        default:               return -ENXIO;
    }
}

static int devtmpfs_close(struct inode *inode, struct file *filp) {
    (void)inode; (void)filp;
    return 0;
}

/* ================================================================
 * Inode construction (v4.6.0 reference protocol)
 * ================================================================ */
static struct inode *devtmpfs_alloc_inode(const char *name, int type,
                                          int subdir, int is_dir,
                                          struct dentry *dentry) {
    struct inode *inode = (struct inode *)kmalloc(sizeof(*inode));
    if (!inode) return NULL;
    memset(inode, 0, sizeof(*inode));
    /* FIXED (v4.7.0): mark the inode as heap-owned so vfs_iput() actually
     * releases it (and its priv/name) at the last reference.  Without this
     * flag every lookup-created inode in this pseudo-filesystem leaked
     * forever — a busy /proc walk exhausted the slab. */
    inode->heap_allocated = 1;

    struct devtmpfs_inode_data *data =
        (struct devtmpfs_inode_data *)kmalloc(sizeof(*data));
    if (!data) { kfree(inode); return NULL; }
    memset(data, 0, sizeof(*data));
    data->type   = type;
    data->subdir = subdir;

    char *name_copy = NULL;
    if (name) {
        size_t nlen = strlen(name);
        name_copy = (char *)kmalloc(nlen + 1);
        if (!name_copy) { kfree(data); kfree(inode); return NULL; }
        memcpy(name_copy, name, nlen + 1);
    }

    inode->name     = name_copy;
    inode->priv     = data;
    inode->is_dir   = is_dir;
    inode->ops      = is_dir ? &devtmpfs_dir_ops : &devtmpfs_file_ops;
    inode->mode     = is_dir ? 0755 : 0666;
    inode->nlink    = is_dir ? 2 : 1;
    inode->refcount = 1;                 /* creation reference */
    inode->dev      = DEVTMPFS_DEV_ID;
    inode->ino      = devtmpfs_next_ino++;
    if (dentry) {
        inode->dentry = dentry;
        dentry->inode = inode;
    }
    return inode;
}

/* ================================================================
 * Directory reads (getdents support)
 *
 * FIXED (v4.6.0): RPT-§10.3 — devtmpfs dir_ops.read was NULL, so getdents
 * on /dev and /dev/usb failed.  Same ext2_dir_entry rendering as procfs.
 * ================================================================ */
static int devtmpfs_emit_dirent(uint8_t *out, size_t *used, size_t count,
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

static ssize_t devtmpfs_dir_read(struct file *filp, void *buf, size_t count,
                                 off_t *offset) {
    if (!filp || !filp->inode || !filp->inode->is_dir || !buf || !offset)
        return -1;
    if (count < 16) return 0;

    struct devtmpfs_inode_data *d =
        (struct devtmpfs_inode_data *)filp->inode->priv;
    if (!d) return -1;

    uint8_t *out = (uint8_t *)buf;
    size_t used = 0;
    off_t stream_pos = 0;
    int stop = 0;

    if (devtmpfs_emit_dirent(out, &used, count, &stream_pos, *offset, ".", 1, 2))
        stop = 1;
    if (!stop &&
        devtmpfs_emit_dirent(out, &used, count, &stream_pos, *offset, "..", 2, 2))
        stop = 1;

    for (int i = 0; dev_entries[i].name && !stop; i++) {
        struct dev_entry *e = &dev_entries[i];
        int is_usb = (e->type == DEV_TYPE_USB_KBD ||
                      e->type == DEV_TYPE_USB_MOUSE);
        /* /dev root lists non-USB nodes + the usb directory; /dev/usb
         * lists only the USB nodes. */
        if (d->subdir) {
            if (!is_usb) continue;
        } else {
            if (is_usb) continue;
        }
        if (devtmpfs_emit_dirent(out, &used, count, &stream_pos, *offset,
                                 e->name, strlen(e->name), 1))
            stop = 1;
    }

    if (!stop && !d->subdir) {
        if (devtmpfs_emit_dirent(out, &used, count, &stream_pos, *offset,
                                 "usb", 3, 2))
            stop = 1;
    }

    *offset = stream_pos;
    return (ssize_t)used;
}

/* ================================================================
 * File operations tables
 * ================================================================ */

static struct file_ops devtmpfs_file_ops = {
    .open   = devtmpfs_open,
    .read   = devtmpfs_read,
    .write  = devtmpfs_write,
    .close  = devtmpfs_close,
    .lookup = NULL,
};

static struct file_ops devtmpfs_dir_ops = {
    .open   = devtmpfs_open,
    .read   = devtmpfs_dir_read,   /* FIXED (v4.6.0): RPT-§10.3 getdents */
    .write  = NULL,
    .close  = devtmpfs_close,
    .lookup = devtmpfs_lookup,
};

/* ================================================================
 * lookup: Resolve a name within the devtmpfs root directory
 * ================================================================ */

static int devtmpfs_lookup(struct inode *dir, struct dentry *dentry) {
    if (!dir || !dentry || !dentry->name) return -EINVAL;

    /* FIXED (v4.3.8): USB-002 — Check if the parent is a devtmpfs subdirectory.
     * If dir->priv->subdir is set, we are inside /dev/usb/ and should
     * look up the device name (kbd0, mouse0) in the device table. */
    struct devtmpfs_inode_data *dir_data =
        (struct devtmpfs_inode_data *)dir->priv;
    int is_subdir = (dir_data && dir_data->subdir);

    /* FIXED (v4.6.0): RPT-§4.9 / RPT-§10.3 — the 16-slot name hash cache was
     * removed: collisions replaced live cached inodes (leaking them) and the
     * entries held no reference.  The dentry cache now deduplicates lookups;
     * each miss creates a referenced inode owned by the dentry binding. */

    /* FIXED (v4.3.8): USB-002 — Handle /dev/usb directory lookup.
     * When looking up "usb" in the root, create a directory inode. */
    if (!is_subdir && strcmp(dentry->name, "usb") == 0) {
        struct inode *inode = devtmpfs_alloc_inode("usb", -1, 1, 1, dentry);
        if (!inode) return -ENOMEM;
        return 0;
    }

    /* Search the device entry table */
    for (int i = 0; dev_entries[i].name != NULL; i++) {
        struct dev_entry *e = &dev_entries[i];
        if (strcmp(e->name, dentry->name) == 0) {
            /* FIXED (v4.3.8): USB-002 — Only match USB devices
             * (kbd0, mouse0) when looking up inside the /dev/usb/
             * subdirectory.  Non-USB devices are only visible at
             * the /dev/ root level. */
            if (is_subdir) {
                if (e->type != DEV_TYPE_USB_KBD &&
                    e->type != DEV_TYPE_USB_MOUSE) {
                    continue;  /* Skip non-USB devices in /dev/usb/ */
                }
            } else {
                if (e->type == DEV_TYPE_USB_KBD ||
                    e->type == DEV_TYPE_USB_MOUSE) {
                    continue;  /* Skip USB devices at /dev/ root */
                }
            }

            struct inode *inode = devtmpfs_alloc_inode(e->name, e->type, 0, 0,
                                                       dentry);
            if (!inode) return -ENOMEM;
            return 0;
        }
    }

    return -ENOENT;  /* Not found */
}

/* ================================================================
 * devtmpfs_create: Create the devtmpfs filesystem super block
 * ================================================================ */

struct super_block *devtmpfs_create(void) {
    /* Root inode: "" name is heap-allocated by devtmpfs_alloc_inode so the
     * generic release path is uniform. */
    struct inode *root_inode = devtmpfs_alloc_inode("", -1, 0, 1, NULL);
    if (!root_inode) return NULL;

    struct super_block *sb = (struct super_block *)kmalloc(sizeof(*sb));
    if (!sb) {
        struct devtmpfs_inode_data *d =
            (struct devtmpfs_inode_data *)root_inode->priv;
        if (root_inode->name) kfree((void *)root_inode->name);
        if (d) kfree(d);
        kfree(root_inode);
        return NULL;
    }
    memset(sb, 0, sizeof(*sb));

    sb->fs_name = "devtmpfs";
    sb->root = root_inode;
    sb->sb_data = NULL;

    return sb;
}

/* ================================================================
 * FIXED (v4.3.2): USB-001 — Create /dev/usb device nodes.
 * FIXED (v4.3.8): USB-002 — Device nodes are now at /dev/usb/kbd0
 * and /dev/usb/mouse0 (subdirectory), not flat at /dev/usb_kbd0.
 * The /dev/usb/ directory is created and the lookup function handles
 * the subdirectory lookup transparently.
 *
 * FIXED (v4.6.0): RPT-§10.3 — the old body called vfs_mkdir("/dev/usb"),
 * which could never succeed (devtmpfs has no mkdir op; the directory is
 * virtual and materialises on lookup).  Drop the dead call and document it.
 * ================================================================ */
void devtmpfs_create_usb_nodes(void) {
    log_printf(LOG_LEVEL_INFO,
               "devtmpfs: /dev/usb/kbd0 and /dev/usb/mouse0 device nodes are "
               "virtual (materialised on lookup)\n");
}

/* ================================================================
 * devtmpfs_init: Create devtmpfs and mount it at /dev
 * ================================================================ */

void devtmpfs_init(void) {
    struct super_block *dev_sb = devtmpfs_create();
    if (!dev_sb) {
        log_printf(LOG_LEVEL_ERR, "devtmpfs: failed to create super block\n");
        return;
    }

    if (vfs_mount("/dev", dev_sb) < 0) {
        /* FIXED (v4.6.0): RPT-§10.2 — release the root inode instead of
         * leaking it when the mount fails. */
        log_printf(LOG_LEVEL_ERR, "devtmpfs: failed to mount at /dev\n");
        struct inode *root = dev_sb->root;
        if (root) {
            struct devtmpfs_inode_data *d =
                (struct devtmpfs_inode_data *)root->priv;
            if (root->name) kfree((void *)root->name);
            if (d) kfree(d);
            kfree(root);
        }
        kfree(dev_sb);
        return;
    }

    log_printf(LOG_LEVEL_INFO, "devtmpfs: mounted at /dev\n");

    /* FIXED (v4.3.2): USB-001 — Create USB device nodes after mount */
    devtmpfs_create_usb_nodes();
}
