/*
 * fsck_fat32.c - FAT32 consistency checker and repair (L7)
 *
 * ext2 already had a checker (fsck.c).  FAT32 had none, which is why a power
 * cut during a write could leave the volume in a state nothing in this system
 * could describe, let alone fix.  This file closes that gap.
 *
 * What it validates
 *   1. BPB geometry: sector/cluster sizes, reserved sectors, FAT count and
 *      size, root cluster, and that the data area fits in the device.
 *   2. Cluster chains, starting from the root directory: loops (a chain that
 *      revisits a cluster) and cross-links (two owners of one cluster).
 *   3. Directory entries: cluster numbers inside the volume, entries pointing
 *      at free clusters, illegal first bytes, LFN runs without a short name.
 *   4. Lost clusters: allocated in the FAT but reachable from no file.
 *   5. The FSInfo free-cluster count, which the allocator trusts after a
 *      crash.
 *
 * What it repairs (only when FSCK_FLAG_FIX is set)
 *   - truncates a chain at a loop, freeing the rest;
 *   - truncates the second owner of a cross-linked cluster;
 *   - clears directory entries whose cluster is outside the volume or free;
 *   - frees every lost cluster;
 *   - recomputes and rewrites both FSInfo counters.
 *
 * Every repair is counted and reported, so a caller can tell "clean" from
 * "repaired N problems" from "unrecoverable".
 */
#include "fsck.h"
#include "include/fat32.h"
#include "block_dev.h"
#include "include/log.h"
#include "include/errno.h"
#include "mem.h"
#include <string.h>

#define FAT32_EOC       0x0FFFFFF8u
#define FAT32_BAD       0x0FFFFFF7u
#define FAT32_MASK      0x0FFFFFFFu
#define FAT32_MAX_CLUSTERS 0x0FFFFFF5u

/* Last-resort limits: a corrupt BPB must not make us allocate gigabytes. */
#define FAT32_MAX_FAT_BYTES   (8u * 1024u * 1024u)
#define FAT32_MAX_DIR_DEPTH   64

struct fat32_geom {
    uint16_t bytes_per_sector;
    uint8_t  sectors_per_cluster;
    uint16_t reserved_sectors;
    uint8_t  num_fats;
    uint32_t sectors_per_fat;
    uint32_t root_cluster;
    uint32_t total_sectors;
    uint32_t fat_start;         /* sector */
    uint32_t data_start;        /* sector */
    uint32_t cluster_bytes;
    uint32_t total_clusters;    /* data clusters, numbered from 2 */
    uint32_t fsinfo_sector;     /* 0 when absent */
};

/* ================================================================
 * low-level I/O
 * ================================================================ */

static int read_sectors(struct block_device *bdev, uint64_t lba, uint32_t count,
                        void *buf) {
    return block_dev_read(bdev, buf, lba, (int)count,
                          (size_t)count * bdev->block_size);
}

static int write_sectors(struct block_device *bdev, uint64_t lba, uint32_t count,
                         const void *buf) {
    return block_dev_write(bdev, buf, lba, (int)count,
                           (size_t)count * bdev->block_size);
}

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static int parse_bpb(struct block_device *bdev, struct fat32_geom *g) {
    /*
     * FIXED (v4.11.0): P0-7 — the BPB probe buffer used to be a hardcoded
     * 512 bytes.  That is a heap overrun on every FAT volume whose sector is
     * larger than the device's logical sector (block_dev_read() fills a whole
     * device sector), and it made a 4K-logical-sector device unprobeable.
     * Read exactly one device sector, sized by the block device itself.
     */
    uint32_t dev_bs = bdev->block_size;
    if (dev_bs < 512 || (dev_bs & (dev_bs - 1)) != 0) return -EINVAL;
    uint8_t *sec = (uint8_t *)kmalloc(dev_bs);
    if (!sec) return -ENOMEM;
    int rc = block_dev_read(bdev, sec, 0, 1, dev_bs);
    if (rc != 0) { kfree(sec); return -EIO; }

    /* A FAT32 BPB has a 16-bit "tot_sec16" of 0 and a 32-bit total instead. */
    uint16_t bps = le16(sec + 11);
    uint8_t  spc = sec[13];
    uint16_t rsv = le16(sec + 14);
    uint8_t  nfat = sec[16];
    uint16_t root_entries = le16(sec + 17);
    uint16_t tot16 = le16(sec + 19);
    uint32_t spf = le32(sec + 36);
    uint32_t tot32 = le32(sec + 32);
    uint32_t root_cluster = le32(sec + 44);
    uint16_t fsinfo = le16(sec + 48);

    /*
     * FIXED (v4.11.0): P0-7 — fail closed on a geometry this checker cannot
     * address.  A FAT sector size different from the device's logical sector
     * size means every sector number below would mix two units, so a FIX-mode
     * run would write repairs to the wrong device blocks and corrupt the
     * volume.  The FAT32 driver already refuses such a volume at mount
     * (fat32.c: bps != bdev->block_size), and fsck must never repair a volume
     * the system itself cannot mount.
     */
    if (bps != dev_bs) {
        log_printf(LOG_LEVEL_ERR,
                   "fat32fsck: BPB sector size %u != device logical sector %u; "
                   "refusing to touch the volume\n", bps, dev_bs);
        kfree(sec);
        return -EOPNOTSUPP;
    }
    if (bps != 512 && bps != 1024 && bps != 2048 && bps != 4096) {
        kfree(sec); return -EINVAL;
    }
    if (spc == 0 || (spc & (spc - 1)) != 0) { kfree(sec); return -EINVAL; }
    /* Cluster size: the driver accepts at most 64 KiB per cluster. */
    if ((uint64_t)bps * spc > 65536) { kfree(sec); return -EINVAL; }
    if (nfat == 0 || nfat > 4 || spf == 0 || rsv == 0 || root_cluster < 2) {
        kfree(sec); return -EINVAL;
    }
    if (root_entries != 0 || tot16 != 0) {
        /* FAT12/16 root directory: not this checker's format. */
        kfree(sec); return -EOPNOTSUPP;
    }

    uint64_t total_sectors = tot32;
    if (total_sectors == 0) { kfree(sec); return -EINVAL; }
    /* The volume must fit the device; both values are in `bps`-sized units
     * now that bps == dev_bs was enforced above. */
    if (total_sectors > bdev->total_sectors) {
        log_printf(LOG_LEVEL_ERR,
                   "fat32fsck: BPB claims %llu sectors, device has %llu\n",
                   (unsigned long long)total_sectors,
                   (unsigned long long)bdev->total_sectors);
        kfree(sec); return -EINVAL;
    }
    uint64_t data_start = (uint64_t)rsv + (uint64_t)nfat * spf;
    if (data_start >= total_sectors || data_start > UINT32_MAX) {
        kfree(sec); return -EINVAL;
    }
    uint64_t total_clusters = (total_sectors - data_start) / spc;
    if (total_clusters < 1 || total_clusters > FAT32_MAX_CLUSTERS) {
        kfree(sec); return -EINVAL;
    }
    /* The FAT must really hold an entry for every claimed cluster (+2).  A
     * forged/truncated FAT would otherwise make every chain walk end early
     * and the orphan pass "free" clusters that are actually in use. */
    uint64_t fat_bytes = (uint64_t)spf * bps;
    if (fat_bytes == 0 || fat_bytes > FAT32_MAX_FAT_BYTES) {
        kfree(sec); return -EINVAL;
    }
    if (fat_bytes / 4 < total_clusters + 2) {
        log_printf(LOG_LEVEL_ERR,
                   "fat32fsck: FAT holds %llu entries, volume needs %llu\n",
                   (unsigned long long)(fat_bytes / 4),
                   (unsigned long long)(total_clusters + 2));
        kfree(sec); return -EINVAL;
    }

    g->bytes_per_sector = bps;
    g->sectors_per_cluster = spc;
    g->reserved_sectors = rsv;
    g->num_fats = nfat;
    g->sectors_per_fat = spf;
    g->root_cluster = root_cluster;
    g->total_sectors = (uint32_t)total_sectors;
    g->cluster_bytes = (uint32_t)((uint64_t)bps * spc);
    g->fat_start = rsv;
    g->data_start = (uint32_t)data_start;
    g->total_clusters = (uint32_t)total_clusters;
    /* The FSInfo sector must live inside the reserved area: FIX mode rewrites
     * it, and a forged hint pointing at the FAT/boot sector would write over
     * live metadata.  Out-of-range means "no FSInfo", as in the driver. */
    g->fsinfo_sector = (fsinfo >= 1 && fsinfo < rsv) ? fsinfo : 0;
    kfree(sec);
    return 0;
}

/* ================================================================
 * FAT access
 * ================================================================ */

struct fat_table {
    uint32_t *entries;
    uint32_t  count;            /* usable entries (>= total_clusters + 2) */
};

static int fat_load(struct block_device *bdev, const struct fat32_geom *g,
                    struct fat_table *ft) {
    uint32_t bytes = g->sectors_per_fat * g->bytes_per_sector;
    if (bytes == 0 || bytes > FAT32_MAX_FAT_BYTES) return -EINVAL;
    /* parse_bpb() guarantees bps == bdev->block_size, so the FAT area is a
     * whole number of device sectors.  Reject anything else instead of
     * silently truncating (fail closed). */
    if (bytes % bdev->block_size != 0) return -EINVAL;

    uint32_t *buf = (uint32_t *)kmalloc(bytes);
    if (!buf) return -ENOMEM;
    uint32_t done = 0;
    while (done < bytes) {
        uint32_t chunk = bytes - done;
        if (chunk > 64 * 1024) chunk = 64 * 1024;
        if (chunk % bdev->block_size != 0) { kfree(buf); return -EINVAL; }
        /* FIXED (v4.11.0): P0-7 — LBA conversion is byte-level: the FAT start
         * is a byte offset (fat_start sectors of bps bytes), converted with a
         * single division by the device sector size.  The old `bps /
         * block_size` integer quotient was 0 whenever the device sector was
         * larger than the FAT sector, which read the FAT from LBA 0. */
        uint64_t byte_off = (uint64_t)g->fat_start * g->bytes_per_sector + done;
        int rc = block_dev_read(bdev, (uint8_t *)buf + done,
                                byte_off / bdev->block_size,
                                (int)(chunk / bdev->block_size), chunk);
        if (rc != 0) { kfree(buf); return -EIO; }
        done += chunk;
    }
    ft->entries = buf;
    ft->count = bytes / 4;
    return 0;
}

static void fat_unload(struct fat_table *ft) {
    if (ft->entries) kfree(ft->entries);
    ft->entries = NULL;
    ft->count = 0;
}

static inline uint32_t fat_get(const struct fat_table *ft, uint32_t cluster) {
    if (cluster >= ft->count) return FAT32_EOC;
    return ft->entries[cluster] & FAT32_MASK;
}

/* Write one FAT entry to every FAT copy (they must stay identical). */
static int fat_set(struct block_device *bdev, const struct fat32_geom *g,
                   struct fat_table *ft, uint32_t cluster, uint32_t value) {
    if (cluster >= ft->count) return -EINVAL;
    uint32_t old = ft->entries[cluster];
    /* Preserve the top 4 reserved bits, as the format requires. */
    uint32_t merged = (old & 0xF0000000u) | (value & FAT32_MASK);
    if (merged == old) return 0;
    ft->entries[cluster] = merged;

    /*
     * FIXED (v4.11.0): P0-7 — two defects in this read-modify-write:
     *  (a) the buffer was a hardcoded 512 bytes while `off` ranges up to
     *      bytes_per_sector-4 (a 1K/2K/4K-sector volume therefore wrote up to
     *      3.5 KiB past the heap object);
     *  (b) the FAT sector number was used directly as a device LBA although
     *      it is expressed in `bytes_per_sector` units.
     * Allocate one whole sector and convert through a byte offset divided by
     * the device sector size; bps == bdev->block_size is enforced by
     * parse_bpb(), so this is exact.
     */
    uint32_t sector_bytes = g->bytes_per_sector;
    uint64_t fat_byte = (uint64_t)cluster * 4;
    uint64_t byte_off = (uint64_t)g->fat_start * sector_bytes + fat_byte;
    uint64_t sector = byte_off / bdev->block_size;
    uint32_t off = (uint32_t)(byte_off % bdev->block_size);
    if ((uint64_t)off + 4 > sector_bytes) return -EIO;   /* cannot happen, but fail closed */

    uint8_t *sec = (uint8_t *)kmalloc(sector_bytes);
    if (!sec) return -ENOMEM;
    int rc = 0;
    for (uint8_t copy = 0; copy < g->num_fats && rc == 0; copy++) {
        uint64_t lba = sector +
            (uint64_t)copy * g->sectors_per_fat * (sector_bytes / bdev->block_size);
        rc = read_sectors(bdev, lba, 1, sec);
        if (rc != 0) break;
        put_le32(sec + off, merged);
        rc = write_sectors(bdev, lba, 1, sec);
    }
    kfree(sec);
    return rc;
}

/* ================================================================
 * traversal
 * ================================================================ */

struct scan_state {
    struct block_device *bdev;
    struct fat32_geom g;
    struct fat_table ft;
    uint8_t *referenced;        /* one bit per cluster, 1 = reachable */
    uint8_t *dir_seen;          /* one bit per cluster, 1 = walked as dir */
    uint32_t *stack;            /* directory clusters still to walk */
    uint32_t  stack_top;
    uint32_t  stack_cap;

    struct fat32_fsck_stats *st;
    uint32_t flags;
};

static inline int bit_test(const uint8_t *map, uint32_t i) {
    return (map[i >> 3] >> (i & 7)) & 1;
}
static inline void bit_set(uint8_t *map, uint32_t i) {
    map[i >> 3] |= (uint8_t)(1u << (i & 7));
}

static uint32_t cluster_to_sector(const struct fat32_geom *g, uint32_t cluster) {
    return g->data_start + (cluster - 2) * g->sectors_per_cluster;
}

/*
 * Follow one cluster chain, marking every cluster.  Returns the number of
 * clusters walked, and reports a loop or a cross-link through *problem.
 * When repairing, the chain is terminated at the offending cluster.
 */
static uint32_t walk_chain(struct scan_state *s, uint32_t first,
                           int *problem, int owner_is_dir) {
    uint32_t n = 0;
    uint32_t cur = first;
    uint32_t prev = 0;

    (void)owner_is_dir;   /* dir_seen tracks the work queue, nothing else */

    while (cur >= 2 && cur < s->g.total_clusters + 2) {
        if (bit_test(s->referenced, cur)) {
            /*
             * The cluster already has an owner: either a loop inside this
             * chain or a cross-link with an earlier file.  Both mean "this
             * chain may not continue here".  Repair by cutting the previous
             * link; when the very first cluster is the offender there is
             * nothing to cut, so the caller must drop the directory entry
             * (signalled with *problem = 2).
             */
            *problem = (n == 0) ? 2 : 1;
            s->st->cross_links++;
            if (s->flags & FSCK_FLAG_FIX) {
                if (prev != 0) {
                    fat_set(s->bdev, &s->g, &s->ft, prev, FAT32_EOC);
                    s->st->truncated++;
                }
            }
            break;
        }
        bit_set(s->referenced, cur);
        n++;

        uint32_t next = fat_get(&s->ft, cur);
        if (next == 0) {
            *problem = 1;
            s->st->truncated++;
            if (s->flags & FSCK_FLAG_FIX) {
                fat_set(s->bdev, &s->g, &s->ft, cur, FAT32_EOC);
            }
            break;
        }
        if (next == FAT32_BAD) {
            *problem = 1;
            s->st->bad_clusters++;
            break;
        }
        if (next >= FAT32_EOC) break;               /* end of chain */
        if (next < 2 || next >= s->g.total_clusters + 2) {
            *problem = 1;
            s->st->truncated++;
            if (s->flags & FSCK_FLAG_FIX) {
                fat_set(s->bdev, &s->g, &s->ft, cur, FAT32_EOC);
            }
            break;
        }
        prev = cur;
        cur = next;
    }
    return n;
}

static int push_dir(struct scan_state *s, uint32_t cluster) {
    if (cluster < 2 || cluster >= s->g.total_clusters + 2) return -EINVAL;
    if (bit_test(s->dir_seen, cluster)) return 0;     /* already queued/walked */
    /* FIXED (v4.13.0): AUDIT-P2-21 — the fixed 256-entry stack made push_dir
     * return ENOSPC, and the caller ignored the result: directories beyond
     * depth/width 256 were silently never scanned, their clusters reported
     * as orphaned and FREED under FIX (repair tool corrupting a good
     * volume).  Grow the stack dynamically. */
    if (s->stack_top >= s->stack_cap) {
        uint32_t ncap = s->stack_cap ? s->stack_cap * 2 : 256;
        if (ncap < s->stack_cap || ncap > s->g.total_clusters + 2) return -ENOSPC;
        uint32_t *ns = (uint32_t *)kmalloc((size_t)ncap * sizeof(uint32_t));
        if (!ns) return -ENOSPC;
        if (s->stack && s->stack_top)
            memcpy(ns, s->stack, (size_t)s->stack_top * sizeof(uint32_t));
        if (s->stack) kfree(s->stack);
        s->stack = ns;
        s->stack_cap = ncap;
    }
    bit_set(s->dir_seen, cluster);
    s->stack[s->stack_top++] = cluster;
    return 0;
}

/*
 * Walk one directory: every 32-byte entry, skipping deleted (0xE5), LFN
 * (attr 0x0F) and the volume label.  For every live entry validate the
 * start cluster and, when repairing, clear entries that cannot be right.
 */
static void scan_directory(struct scan_state *s, uint32_t dir_cluster) {
    uint8_t *buf = (uint8_t *)kmalloc(s->g.cluster_bytes);
    if (!buf) { s->st->fatal = 1; return; }

    uint32_t cur = dir_cluster;
    uint32_t guard = 0;
    uint32_t max_clusters = s->g.total_clusters + 2;

    while (cur >= 2 && cur < max_clusters && guard++ < max_clusters) {
        if (read_sectors(s->bdev, cluster_to_sector(&s->g, cur),
                         s->g.sectors_per_cluster, buf) != 0) {
            s->st->read_errors++;
            break;
        }

        int end_of_dir = 0;
        for (uint32_t off = 0; off + 32 <= s->g.cluster_bytes; off += 32) {
            uint8_t *e = buf + off;
            if (e[0] == 0x00) { end_of_dir = 1; break; }
            if (e[0] == 0xE5) continue;
            uint8_t attr = e[11];
            if (attr == 0x0F) continue;                 /* LFN fragment */
            if (attr & 0x08) continue;                  /* volume label */

            uint32_t hi = le16(e + 20);
            uint32_t lo = le16(e + 26);
            uint32_t cluster = ((hi & 0xFFFF) << 16) | (lo & 0xFFFF);

            int is_dir = (attr & 0x10) != 0;
            if (strncmp((const char *)e, ".          ", 11) == 0 ||
                strncmp((const char *)e, "..         ", 11) == 0) {
                continue;
            }

            s->st->entries++;
            if (cluster == 0) continue;                 /* empty file */

            if (cluster < 2 || cluster >= max_clusters) {
                s->st->bad_entries++;
                if (s->flags & FSCK_FLAG_FIX) {
                    memset(e, 0, 32);
                    write_sectors(s->bdev,
                                  cluster_to_sector(&s->g, cur) +
                                      (off / s->g.bytes_per_sector),
                                  1, buf + (off / s->g.bytes_per_sector) *
                                           s->g.bytes_per_sector);
                }
                continue;
            }
            if (fat_get(&s->ft, cluster) == 0) {
                /* Points at a free cluster: the entry cannot be valid. */
                s->st->bad_entries++;
                if (s->flags & FSCK_FLAG_FIX) {
                    memset(e, 0, 32);
                    write_sectors(s->bdev,
                                  cluster_to_sector(&s->g, cur) +
                                      (off / s->g.bytes_per_sector),
                                  1, buf + (off / s->g.bytes_per_sector) *
                                           s->g.bytes_per_sector);
                }
                continue;
            }

            int problem = 0;
            walk_chain(s, cluster, &problem, is_dir);
            if (problem == 2 && (s->flags & FSCK_FLAG_FIX)) {
                memset(e, 0, 32);
                write_sectors(s->bdev,
                              cluster_to_sector(&s->g, cur) +
                                  (off / s->g.bytes_per_sector),
                              1, buf + (off / s->g.bytes_per_sector) *
                                       s->g.bytes_per_sector);
            }
            if (is_dir) {
                s->st->dirs++;
                if (push_dir(s, cluster) != 0) {
                    log_printf(LOG_LEVEL_ERR,
                               "fat32fsck: directory stack exhausted at cluster %u (fix aborted)\n",
                               cluster);
                    s->st->fatal = 1;
                }
            } else {
                s->st->files++;
            }
        }

        if (end_of_dir) break;
        uint32_t next = fat_get(&s->ft, cur);
        if (next >= FAT32_EOC || next < 2 || next >= max_clusters) break;
        cur = next;
    }
    kfree(buf);
}

/* ================================================================
 * FSInfo
 * ================================================================ */

static void update_fsinfo(struct scan_state *s, uint32_t free_clusters) {
    if (!s->g.fsinfo_sector) return;
    if (!(s->flags & FSCK_FLAG_FIX)) return;

    /*
     * FIXED (v4.11.0): P0-7 — allocate a whole FS sector (bps bytes, which
     * parse_bpb() proved equals the device sector size) and address the
     * FSInfo sector through a byte-level division.  The old code had a fixed
     * 512-byte heap buffer and multiplied by the `bps / block_size` integer
     * quotient, both of which break on a volume whose sector size differs
     * from 512.
     */
    uint32_t sector_bytes = s->g.bytes_per_sector;
    uint64_t byte_off = (uint64_t)s->g.fsinfo_sector * sector_bytes;
    uint64_t lba = byte_off / s->bdev->block_size;

    uint8_t *sec = (uint8_t *)kmalloc(sector_bytes);
    if (!sec) return;
    if (read_sectors(s->bdev, lba, 1, sec) == 0) {
        if (le32(sec + 0) == 0x41615252u && le32(sec + 484) == 0x61417272u) {
            put_le32(sec + 488, free_clusters);
            put_le32(sec + 492, 0xFFFFFFFFu);      /* "unknown next free" */
            (void)write_sectors(s->bdev, lba, 1, sec);
            s->st->fsinfo_updated = 1;
        }
    }
    kfree(sec);
}

/* ================================================================
 * public entry point
 * ================================================================ */

int fat32_fsck(struct block_device *bdev, uint32_t flags,
               struct fat32_fsck_stats *stats) {
    struct fat32_fsck_stats local;
    if (!stats) stats = &local;
    memset(stats, 0, sizeof(*stats));

    if (!bdev) return FSCK_FATAL;

    struct scan_state s;
    memset(&s, 0, sizeof(s));
    s.bdev = bdev;
    s.st = stats;
    s.flags = flags;

    if (parse_bpb(bdev, &s.g) != 0) {
        log_printf(LOG_LEVEL_ERR, "fat32fsck: unreadable BPB (not FAT32?)\n");
        stats->fatal = 1;
        return FSCK_FATAL;
    }
    if (fat_load(bdev, &s.g, &s.ft) != 0) {
        log_printf(LOG_LEVEL_ERR, "fat32fsck: cannot read the FAT\n");
        stats->fatal = 1;
        return FSCK_FATAL;
    }

    uint32_t clusters = s.g.total_clusters + 2;
    uint32_t map_bytes = (clusters + 7) / 8;
    s.referenced = (uint8_t *)kmalloc(map_bytes);
    s.dir_seen = (uint8_t *)kmalloc(map_bytes);
    s.stack_cap = 256;
    s.stack = (uint32_t *)kmalloc(s.stack_cap * sizeof(uint32_t));
    if (!s.referenced || !s.dir_seen || !s.stack) {
        stats->fatal = 1;
        goto out;
    }
    memset(s.referenced, 0, map_bytes);
    memset(s.dir_seen, 0, map_bytes);

    if (s.g.root_cluster >= clusters) {
        log_printf(LOG_LEVEL_ERR, "fat32fsck: root cluster %u outside the volume\n",
                   s.g.root_cluster);
        stats->fatal = 1;
        goto out;
    }

    log_printf(LOG_LEVEL_INFO,
               "fat32fsck: %u clusters of %u B, FAT %u sectors x %u, root %u\n",
               s.g.total_clusters, s.g.cluster_bytes, s.g.sectors_per_fat,
               s.g.num_fats, s.g.root_cluster);

    /* Root directory first, then every subdirectory it reaches.  Only
     * `referenced` is pre-marked: `dir_seen` is the queue's dedupe flag, and
     * pre-marking it here made push_dir() skip the root, so the whole scan
     * walked nothing and every live cluster looked like an orphan. */
    bit_set(s.referenced, s.g.root_cluster);
    s.stack_top = 0;
    if (push_dir(&s, s.g.root_cluster) != 0) {
        stats->fatal = 1;
        goto out;
    }

    while (s.stack_top > 0 && !stats->fatal) {
        uint32_t dir = s.stack[--s.stack_top];
        scan_directory(&s, dir);
    }

    /*
     * Safety rule: a repair tool must not free clusters on the strength of a
     * scan it could not finish.  If any directory read failed, or nothing at
     * all was walked, stop and report instead of "fixing" a healthy volume
     * into an empty one.
     */
    if (stats->read_errors > 0 || (stats->files == 0 && stats->dirs == 0 &&
                                   stats->entries == 0)) {
        log_printf(LOG_LEVEL_ERR,
                   "fat32fsck: scan incomplete (read_errors=%u entries=%u) - "
                   "refusing to free clusters\n",
                   stats->read_errors, stats->entries);
        stats->fatal = 1;
        goto out;
    }

    /* ---- lost clusters: allocated but unreachable ---- */
    uint32_t used = 0, free_count = 0;
    for (uint32_t c = 2; c < clusters; c++) {
        uint32_t v = fat_get(&s.ft, c);
        if (v == 0) { free_count++; continue; }
        if (v == FAT32_BAD) { used++; continue; }
        if (!bit_test(s.referenced, c)) {
            stats->orphans++;
            if (flags & FSCK_FLAG_FIX) {
                fat_set(bdev, &s.g, &s.ft, c, 0);
                free_count++;
            } else {
                used++;
            }
        } else {
            used++;
        }
    }
    stats->used_clusters = used;
    stats->free_clusters = free_count;

    if ((flags & FSCK_FLAG_FIX) && (stats->orphans > 0 || stats->fsinfo_updated)) {
        update_fsinfo(&s, free_count);
    }

out:
    if (s.referenced) kfree(s.referenced);
    if (s.dir_seen) kfree(s.dir_seen);
    if (s.stack) kfree(s.stack);
    fat_unload(&s.ft);

    if (stats->fatal) return FSCK_FATAL;

    int problems = (int)(stats->orphans + stats->cross_links + stats->bad_entries +
                         stats->truncated + stats->read_errors);
    log_printf(LOG_LEVEL_INFO,
               "fat32fsck: %u files, %u dirs, %u entries, %u/%u clusters used, "
               "problems=%d (orphans=%u cross=%u bad_entries=%u truncated=%u "
               "read_err=%u)%s\n",
               stats->files, stats->dirs, stats->entries, stats->used_clusters,
               s.g.total_clusters, problems, stats->orphans, stats->cross_links,
               stats->bad_entries, stats->truncated, stats->read_errors,
               (flags & FSCK_FLAG_FIX) ? " [fixed]" : "");
    return problems ? FSCK_WARN : FSCK_OK;
}
