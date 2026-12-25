/*
 * fs.c - File system initialization (VFS + RamFS + embedded files)
 *
 * Separated from sched.c to respect single responsibility:
 *   - sched.c: process/task management only
 *   - fs.c:    file system initialization and mounting
 *
 * Mount sequence (S5, 1.0 backlog):
 *   0. If the kernel command line asks for `root=ext2` (optionally
 *      `root=ext2:<device>`, default device vda), mount the ext2
 *      filesystem from the attached virtio-blk disk as "/".  The on-disk
 *      image is the one built by `make disk` (scripts/mk_ext2_disk.sh).
 *      No disk / no ext2 there is reported honestly and falls back to
 *      ramfs; the default boot (no parameter) never takes this path.
 *   1. Otherwise try ext2 from the historical 1 MiB ramdisk0 (always
 *      blank in the default boot, so this normally falls through):
 *      a. Quick-check superblock integrity
 *      b. Mount ext2
 *      c. Initialize journal (WAL) for crash recovery
 *      d. If journal is dirty, replay transactions
 *      e. Run fsck to verify consistency
 *   2. Otherwise fall back to ramfs (in-memory).
 *   3. Mount procfs + devtmpfs (+ sysfs/tmpfs) and embed the image files.
 *
 * The S5 ext2-disk path deliberately SKIPS the journal/fsck stages: they
 * are tuned for the kernel's ramdisk layout (a journal *after*
 * s_blocks_count and fsck repair that writes to the device), while the
 * disk image is a validated, self-contained ext2 filesystem that must
 * not be modified behind the host's back.  This is logged explicitly.
 */
#include "include/log.h"
#include "vfs.h"
#include "fs.h"
#include "pagetable.h"
#include "ext2.h"
#include "include/fat32.h"   /* M6: root=fat32 */
#include "block_dev.h"
#include "procfs.h"
#include "devtmpfs.h"
#include "sysfs.h"
#include "tmpfs.h"
#include "journal.h"
#include "fsck.h"
#include "squashfs.h"
#include "tz.h"            /* S7: install /etc/localtime on the mounted root */
#include "cmdline.h"
#include "include/selftest.h"
#include "mem.h"             /* FIXED (v4.11.0): P1-16 — kmalloc for the sb read */
#include <string.h>

/* ================================================================
 * Journal configuration
 * ================================================================ */
#define JOURNAL_BLOCKS  256   /* 256 ext2 blocks = 256 KB journal area */

/* ================================================================
 * S5: ext2 root disk state (cmdline root=ext2)
 *
 * The disk image is produced by `make disk` (scripts/mk_ext2_disk.sh);
 * /etc/hostname has a fixed content that ext2_root_selftest() checks.
 * ================================================================ */
#define EXT2_DISK_DEFAULT_DEV   "vda"          /* first virtio-blk device */
#define EXT2_ROOT_HOSTNAME      "auroraos-ext2\n"

static int g_ext2_root_requested = 0;   /* cmdline asked for root=ext2 */
static int g_ext2_root_mounted   = 0;   /* disk ext2 is the mounted root */
static struct block_device *g_ext2_root_bdev = NULL;

/* Return the block device name requested by root=ext2 / root=ext2:<dev>,
 * or NULL when the command line did not ask for an ext2 disk root.
 * The historical default `root=/dev/ram0` must NOT match here. */
static const char *fs_ext2_root_request(void) {
    static char value[64];
    if (cmdline_get_value("root", value, sizeof(value)) != 0) return NULL;
    if (strcmp(value, "ext2") == 0) return EXT2_DISK_DEFAULT_DEV;
    if (strncmp(value, "ext2:", 5) == 0 && value[5] != '\0') return value + 5;
    return NULL;
}

/* Read a whole (small) file through the VFS.  0 on success. */
static int fs_read_small_file(const char *path, void *buf, size_t cap,
                              size_t *out_len) {
    struct file *f = vfs_open(path, 0);
    if (!f) return -1;
    size_t size = (f->inode ? f->inode->size : 0);
    if (size > cap) {
        vfs_close(f);
        return -1;
    }
    f->offset = 0;
    ssize_t n = vfs_read(f, buf, size);
    vfs_close(f);
    if (n < 0 || (size_t)n != size) return -1;
    if (out_len) *out_len = size;
    return 0;
}

/* ================================================================
 * fs_mount_pseudo_fs: common tail after a root filesystem is mounted.
 *
 * Mounts procfs at /proc, devtmpfs at /dev, sysfs at /sys and tmpfs at
 * /tmp, publishes the embedded image files, executes /hello when the
 * root filesystem provides it, and mounts squashfs when registered.
 * Extracted so the ramdisk-ext2, disk-ext2 and ramfs paths stay
 * byte-for-byte identical.
 * ================================================================ */
static void fs_mount_pseudo_fs(const char *root_label) {
    /* Mount procfs at /proc */
    procfs_init();

    /* Mount devtmpfs at /dev */
    devtmpfs_init();

    /* Mount sysfs at /sys */
    sysfs_init();

    /* FIXED (v4.3.3): TMPFS-001 — Mount tmpfs at /tmp.
     * Previously used ramfs_create() for /tmp; now uses the
     * proper tmpfs filesystem implementation. */
    tmpfs_init();

    embed_init();

    /* S7: materialise the embedded /etc/localtime TZif image on the mounted
     * root so `date` can read the zone through the ordinary VFS path. */
    (void)timezone_fs_init();

    if (vfs_lookup("/hello")) {
        log_printf(LOG_LEVEL_INFO, "fs: Found /hello in %s, attempting exec\n",
                   root_label);
        int pid = exec_elf("/hello");
        log_printf(LOG_LEVEL_INFO, "fs: exec_elf returned pid=%d\n", pid);
    }

#ifdef MTEST_MODE
    /*
     * M 系列验收：`make iso MTEST=<mode>` 在这条与 /hello 完全相同的、
     * 每次启动都成功的加载路径上再拉起一个 /mstress（模式已编进程序
     * 本身，不依赖 cmdline 或环境传递）。
     */
    if (vfs_lookup("/mstress")) {
        log_printf(LOG_LEVEL_INFO, "mtest: launching /mstress (%s)\n",
                   MTEST_MODE);
        int mpid = exec_elf("/mstress");
        log_printf(LOG_LEVEL_INFO, "mtest: /mstress pid=%d\n", mpid);
    }
#endif

    /* Try to mount squashfs if available */
    {
        struct block_device *sq_bdev = block_dev_find("squashfs0");
        if (sq_bdev) {
            struct super_block *sq_sb = squashfs_mount(sq_bdev);
            if (sq_sb) {
                if (vfs_mount("/squashfs", sq_sb) == 0) {
                    log_printf(LOG_LEVEL_INFO, "fs: squashfs mounted at /squashfs\n");
                }
            }
        }
    }
}

/*
 * FIXED (v4.15.1): P3-14 — resolve "/" to the block device backing the
 * mounted root filesystem (ext2 and fat32 roots only; a ramfs root has no
 * device).  ext2_sb_info / fat32_sb_info both store their bdev pointer; the
 * fat32 copy is reached through include/fat32.h, the ext2 one through the
 * root sb_data layout defined in ext2.c (bdev is the first member). */
struct block_device *fs_get_root_bdev(void) {
    if (g_ext2_root_bdev) return g_ext2_root_bdev;
    struct super_block *root = vfs_get_root_sb();
    if (!root || !root->sb_data || !root->fs_name) return NULL;
    if (strcmp(root->fs_name, "fat32") == 0) {
        struct fat32_sb_info *f = (struct fat32_sb_info *)root->sb_data;
        return f ? f->bdev : NULL;
    }
    if (strcmp(root->fs_name, "ext2") == 0) {
        /* struct ext2_sb_info begins with struct block_device *bdev. */
        return *(struct block_device **)root->sb_data;
    }
    return NULL;
}

/* ================================================================
 * S5: mount the ext2 root disk (root=ext2).
 *
 * Returns a super_block on success, NULL on failure (caller falls back
 * to ramfs with an honest log).  The journal/fsck stages of the ramdisk
 * path are skipped on purpose (see the file header): the disk image is
 * a validated ext2 filesystem and fsck's FIX mode writes to the device.
 * ================================================================ */
static struct super_block *fs_mount_ext2_disk(const char *devname) {
    struct block_device *bdev = block_dev_find(devname);
    if (!bdev) {
        log_printf(LOG_LEVEL_WARN,
                   "fs: root=ext2 requested but no block device '%s' is attached\n",
                   devname);
        return NULL;
    }

    log_printf(LOG_LEVEL_INFO,
               "fs: root=ext2 requested; mounting ext2 from disk '%s' "
               "(%llu sectors)\n", devname,
               (unsigned long long)bdev->total_sectors);
    log_printf(LOG_LEVEL_INFO,
               "fs: journal/fsck skipped for disk root '%s' (on-disk ext2 "
               "image is not the ramdisk layout; it is validated at build "
               "time and must not be modified)\n", devname);

    struct super_block *sb = ext2_mount(bdev);
    if (!sb) {
        log_printf(LOG_LEVEL_ERR, "fs: ext2 mount from '%s' failed\n", devname);
        return NULL;
    }
    g_ext2_root_bdev = bdev;
    return sb;
}


/* ================================================================
 * M6: FAT32 disk root (root=fat32[:device], default vda).
 *
 * The FAT32 write-path acceptance test needs the volume as the root
 * filesystem: a sub-mount at /fat32 goes through a different lookup path
 * (mount-point dentry + subpath walk), while the write benchmark cares
 * about the filesystem, not the mount plumbing.  The option mirrors
 * root=ext2 exactly, including the honest ramfs fallback.
 * ================================================================ */
static const char *fs_fat32_root_request(void) {
    static char value[64];
    if (cmdline_get_value("root", value, sizeof(value)) != 0) return NULL;
    if (strcmp(value, "fat32") == 0) return "vda";
    if (strncmp(value, "fat32:", 6) == 0 && value[6] != '\0') return value + 6;
    return NULL;
}

/* ================================================================
 * Read the 1024-byte ext2 superblock (byte offset 1024) through the block
 * layer for any device logical sector size.
 *
 * FIXED (v4.11.0): P1-16 — the journal initialization below used to read the
 * superblock with a hardcoded "sector 2, 2 sectors, 1024 bytes" request (only
 * valid on a 512-byte-sector device) and then assume a 1 KiB ext2 block size.
 * A real 2K/4K-block volume then received a journal laid out in 1 KiB units:
 * the journal area started *inside* the filesystem, and every later
 * journal_check_bdev(bdev, sbi->block_size) returned "not initialized", so
 * the WAL silently did nothing while the log still claimed it was clean.
 * ================================================================ */
static int fs_read_ext2_sb(struct block_device *bdev, struct ext2_superblock *out) {
    if (!bdev || !out || bdev->block_size == 0) return -1;
    /*
     * FIXED (v4.14.0): P1-6 — this buffer is the destination of
     * block_dev_read(), which on virtio-blk/NVMe is a DMA target.  A
     * 1024-byte kernel-stack array must not be handed to the device: the
     * controller can still write it after an aborted/timeout request.  Use a
     * heap buffer and free it on every exit path.
     */
    uint8_t *raw = (uint8_t *)kmalloc(1024);
    if (!raw) return -1;
    int read_rc = 0;
    if (bdev->block_size <= 1024) {
        if ((1024u % bdev->block_size) != 0) read_rc = -1;
        else {
            uint64_t sector = 1024u / bdev->block_size;
            int count = (int)(1024u / bdev->block_size);
            if (block_dev_read(bdev, raw, sector, count, 1024) < 0)
                read_rc = -1;
        }
    } else {
        uint8_t *tmp = (uint8_t *)kmalloc(bdev->block_size);
        if (!tmp) read_rc = -1;
        else {
            int rc = block_dev_read(bdev, tmp, 0, 1, bdev->block_size);
            if (rc == 0) memcpy(raw, tmp + 1024, 1024);
            kfree(tmp);
            if (rc < 0) read_rc = -1;
        }
    }
    if (read_rc == 0) memcpy(out, raw, sizeof(*out));
    kfree(raw);
    return read_rc;
}

/* ================================================================
 * fs_init — Initialize VFS, RamFS, embedded files, and launch init
 * ================================================================ */
void fs_init(void) {
    vfs_init();

    /* L7 diagnostic: which root= did the command line actually deliver? */
    log_printf(LOG_LEVEL_INFO, "fs: cmdline root='%s'\n",
               cmdline_get_option("root") ? cmdline_get_option("root")
                                          : "(null)");

    /* Phase 0a (M6): explicit root=fat32 -> FAT32 root from the disk. */
    {
        const char *fat_dev = fs_fat32_root_request();
        if (fat_dev) {
            struct block_device *bdev = block_dev_find(fat_dev);
            struct super_block *sb = bdev ? fat32_mount(bdev) : NULL;
            if (sb) {
                vfs_mount_root(sb);
                log_printf(LOG_LEVEL_INFO, "fs: fat32 mounted from %s\n", fat_dev);
                fs_mount_pseudo_fs("fat32");
                return;
            }
            log_printf(LOG_LEVEL_WARN,
                       "fs: root=fat32 requested but '%s' is not a usable "
                       "FAT32 volume, falling back to ramfs\n", fat_dev);
            goto ramfs_fallback;
        }
    }

    /* Phase 0 (S5): explicit root=ext2 -> ext2 root from the disk.
     * The default boot does not carry this option, so this phase is a
     * no-op for every historical boot path. */
    {
        const char *disk_dev = fs_ext2_root_request();
        if (disk_dev) {
            g_ext2_root_requested = 1;
            struct super_block *disk_sb = fs_mount_ext2_disk(disk_dev);
            if (disk_sb) {
                vfs_mount_root(disk_sb);
                g_ext2_root_mounted = 1;
                log_printf(LOG_LEVEL_INFO, "fs: ext2 mounted from %s\n",
                           disk_dev);
                fs_mount_pseudo_fs("ext2");
                return;
            }
            log_printf(LOG_LEVEL_WARN,
                       "fs: root=ext2 requested but no usable ext2 disk is "
                       "mounted, falling back to ramfs\n");
            /* Fall through to the ramfs fallback: do NOT silently probe the
             * blank ramdisk after an explicit disk-root request. */
            goto ramfs_fallback;
        }
    }

    /* Phase 1: Try to mount ext2 from ramdisk if available */
    {
        struct block_device *ramdisk = block_dev_find("ramdisk0");
        if (ramdisk) {
            /*
             * FIXED (1.0): EXT2-EMPTY-RAMDISK — the default ramdisk is a
             * zero-filled 1 MiB buffer: nothing installs a filesystem image
             * into it at boot (the embedded ext2 demo image is used by the
             * ext2 self-test on its own private device).  The old code ran
             * fsck_quick_check() on that empty device, printed
             * "ext2 superblock check failed, attempting recovery" and then
             * ran the backup-superblock search — on every single boot, over a
             * device that never had a filesystem.  That looked like a corrupt
             * disk and hid the real (and correct) behaviour, which is simply
             * "no ext2 image on ramdisk0".
             *
             * A device without the ext2 magic is now skipped outright; the
             * recovery path stays for a ramdisk that really is damaged.
             */
            if (fsck_quick_check(ramdisk) < 0) {
                log_printf(LOG_LEVEL_INFO,
                           "fs: ramdisk0 carries no ext2 image, using ramfs root\n");
                goto ramfs_fallback;
            }
            /* A damaged superblock on a populated ramdisk is handled inside
             * fsck_run() below (it retries from the backup). */

            /*
             * FIXED (v4.15.0): P1-H — journal recovery must run BEFORE the
             * filesystem is mounted.  ext2_mount() caches the superblock,
             * group descriptors and root inode in memory; journal_init()
             * (dirty branch) replays committed blocks from the log and
             * overwrites on-disk metadata.  Mount-first left every cached
             * value stale after a crash-recovery boot: replayed directory
             * entries were invisible to lookup (stale i_size) and a create
             * could rewrite stale block maps (orphan blocks, lost entries).
             * Geometry comes from a raw superblock read (fs_read_ext2_sb),
             * then WAL replay + fsck, and only then the real mount.
             *
             * The journal is placed after the ext2 filesystem area:
             *   journal_start = s_blocks_count (in fs blocks)
             *   journal_size  = remaining blocks, capped at JOURNAL_BLOCKS
             * FIXED (v4.11.0): P1-16 — the block size is read from the
             * volume's superblock, not hardcoded to 1024.
             */
            struct ext2_superblock ext2_sb_hdr;
            uint32_t block_size = 1024;   /* ext2 minimum block size */
            uint64_t ext2_blocks = 0;
            int have_ext2_sb = (fs_read_ext2_sb(ramdisk, &ext2_sb_hdr) == 0 &&
                                ext2_sb_hdr.s_magic == EXT2_SUPER_MAGIC);
            if (have_ext2_sb) {
                ext2_blocks = ext2_sb_hdr.s_blocks_count;
                if (ext2_sb_hdr.s_log_block_size <= 2)
                    block_size = 1024u << ext2_sb_hdr.s_log_block_size;
            }

            uint64_t total_device_blocks = 0;
            if (ramdisk->block_size != 0 &&
                block_size >= ramdisk->block_size &&
                (block_size % ramdisk->block_size) == 0) {
                uint32_t spb = block_size / ramdisk->block_size;
                total_device_blocks = ramdisk->total_sectors / spb;
            } else {
                log_printf(LOG_LEVEL_WARN,
                           "fs: ext2 block size %u incompatible with device "
                           "sector %u, journal disabled\n",
                           block_size, ramdisk->block_size);
                ext2_blocks = 0;
            }

            if (ext2_blocks > 0 && total_device_blocks > ext2_blocks + 8) {
                uint64_t journal_blocks = total_device_blocks - ext2_blocks;
                if (journal_blocks > JOURNAL_BLOCKS) journal_blocks = JOURNAL_BLOCKS;

                log_printf(LOG_LEVEL_INFO, "fs: initializing journal at block %llu (%llu blocks)\n",
                           (unsigned long long)ext2_blocks,
                           (unsigned long long)journal_blocks);

                if (journal_init(ramdisk, ext2_blocks, journal_blocks, block_size, ext2_blocks) == 0) {
                    if (!journal_is_clean()) {
                        log_printf(LOG_LEVEL_WARN, "fs: journal was dirty — recovery performed\n");
                    } else {
                        log_printf(LOG_LEVEL_INFO, "fs: journal initialized (clean)\n");
                    }

                    /* Run fsck to verify filesystem consistency */
                    struct fsck_stats fsck_st;
                    int fsck_result = fsck_run(ramdisk, FSCK_FLAG_FIX, &fsck_st);
                    if (fsck_result == FSCK_OK) {
                        log_printf(LOG_LEVEL_INFO, "fs: fsck passed — filesystem is clean\n");
                    } else if (fsck_result == FSCK_WARN) {
                        log_printf(LOG_LEVEL_WARN, "fs: fsck fixed %u errors\n",
                                   fsck_st.superblock_fixed + fsck_st.groups_fixed +
                                   fsck_st.blocks_fixed + fsck_st.inodes_fixed +
                                   fsck_st.dirs_fixed);
                    } else {
                        log_printf(LOG_LEVEL_ERR, "fs: fsck found %u unfixed errors\n",
                                   fsck_st.superblock_errors + fsck_st.groups_errors +
                                   fsck_st.blocks_errors + fsck_st.inodes_errors +
                                   fsck_st.dirs_errors);
                    }
                } else {
                    log_printf(LOG_LEVEL_WARN, "fs: journal initialization failed — continuing without journal\n");
                }
            } else {
                log_printf(LOG_LEVEL_WARN, "fs: not enough space for journal (ext2=%llu, total=%llu)\n",
                           (unsigned long long)ext2_blocks,
                           (unsigned long long)total_device_blocks);
            }

            /* Now mount: every cache is populated from post-recovery data. */
            struct super_block *ext2_sb = ext2_mount(ramdisk);
            if (ext2_sb) {
                vfs_mount_root(ext2_sb);
                log_printf(LOG_LEVEL_INFO, "fs: ext2 mounted from ramdisk0\n");
                fs_mount_pseudo_fs("ext2");
                return;
            }
            log_printf(LOG_LEVEL_WARN, "fs: ext2 mount from ramdisk0 failed, falling back to ramfs\n");
        }
    }

ramfs_fallback:
    /* Phase 2: Fall back to ramfs (in-memory) */
    {
        struct super_block *ram = ramfs_create();
        if (ram) {
            ramfs_add_file("hello.txt", "This is a ramfs file.\n");
            vfs_mount_root(ram);
            log_printf(LOG_LEVEL_INFO, "fs: RamFS mounted\n");

            fs_mount_pseudo_fs("ramfs");
        }
    }
}

/* ================================================================
 * S5 (1.0 backlog) — ext2 root self-test.
 *
 * Acceptance criterion for S5: "provide disk.img (ext2) and support the
 * root=ext2 boot parameter; with it, / is mounted as ext2".
 *
 * When root=ext2 was requested, this checks the real runtime state:
 *   1. ext2 is the mounted root filesystem;
 *   2. the root block device's raw superblock carries the ext2 magic;
 *   3. /etc/hostname is readable from it;
 *   4. its content is exactly what scripts/mk_ext2_disk.sh wrote
 *      ("auroraos-ext2\n") -- i.e. the file really came from the image.
 *
 * On a boot without root=ext2 the feature is genuinely not applicable
 * (the historical ramfs root is active), so the hook records one
 * explicit SKIP line instead of pretending to pass or failing.
 * ================================================================ */
int ext2_root_selftest(void) {
    if (!g_ext2_root_requested) {
        selftest_check(
            "ext2_root: SKIP (root=ext2 not requested; boot root is the "
            "in-memory ramfs)", 1);
        return 0;
    }

    int failed = 0;

    /* 1. ext2 is the mounted root. */
    struct super_block *root_sb = vfs_get_root_sb();
    int root_is_ext2 = (g_ext2_root_mounted && root_sb && root_sb->fs_name &&
                        strcmp(root_sb->fs_name, "ext2") == 0);
    failed += !selftest_check(
        "ext2_root: root=ext2 requested and ext2 is the mounted root "
        "filesystem", root_is_ext2);

    /* 2. Raw superblock magic on the root block device (the device really
     *    is an ext2 filesystem, independent of the VFS bookkeeping). */
    int magic_ok = 0;
    if (g_ext2_root_bdev &&
        g_ext2_root_bdev->block_size >= 512 &&
        g_ext2_root_bdev->block_size <= 1024) {
        /*
         * FIXED (v4.14.0): P1-6 — same class as fs_read_ext2_sb(): this
         * block_dev_read() is a DMA target on virtio-blk/NVMe, so the
         * superblock buffer must be heap, not a 1 KiB stack array.
         */
        uint8_t *raw_sb = (uint8_t *)kmalloc(1024);
        if (raw_sb) {
            uint64_t sector = 1024u / g_ext2_root_bdev->block_size;
            int count = (int)(1024u / g_ext2_root_bdev->block_size);
            if (block_dev_read(g_ext2_root_bdev, raw_sb, sector, count,
                               1024) == 0) {
                const struct ext2_superblock *esb =
                    (const struct ext2_superblock *)raw_sb;
                magic_ok = (esb->s_magic == EXT2_SUPER_MAGIC);
            }
            kfree(raw_sb);
        }
    }
    failed += !selftest_check(
        "ext2_root: root block device superblock magic is ext2 (0xEF53)",
        magic_ok);

    /* 3. /etc/hostname readable from the ext2 root. */
    char hostname[64];
    size_t hostname_len = 0;
    int readable = (fs_read_small_file("/etc/hostname", hostname,
                                       sizeof(hostname) - 1,
                                       &hostname_len) == 0 &&
                    hostname_len > 0);
    failed += !selftest_check(
        "ext2_root: /etc/hostname is readable from the ext2 root", readable);

    /* 4. ... and its content is the one baked into the disk image. */
    int content_ok = 0;
    if (readable) {
        hostname[hostname_len] = '\0';
        content_ok = (hostname_len == strlen(EXT2_ROOT_HOSTNAME) &&
                      memcmp(hostname, EXT2_ROOT_HOSTNAME, hostname_len) == 0);
    }
    failed += !selftest_check(
        "ext2_root: /etc/hostname content matches the disk image "
        "(\"" "auroraos-ext2" "\")", content_ok);

    return failed;
}
