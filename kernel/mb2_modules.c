/*
 * mb2_modules.c - Multiboot2 module -> "squashfs0" block device (S6)
 *
 * See mb2_modules.h for the design rationale.  The archive is captured into
 * a static BSS buffer before the physical allocator exists, then exposed to
 * the (unchanged) squashfs driver through the normal block-device interface:
 *
 *   GRUB2 multiboot2  ->  module2 /boot/aurora.sqfs
 *     -> Multiboot2 module tag (type 3, physical start/end + name string)
 *     -> mb2_modules_capture() memcpy into g_sqfs_image[] (zero padded to a
 *        512-byte sector boundary)
 *     -> mb2_squashfs_register() block_device "squashfs0", block_size=512
 *     -> kernel/fs.c finds squashfs0 -> squashfs_mount() -> /squashfs
 */
#include "mb2_modules.h"
#include "block_dev.h"
#include "include/log.h"
#include "include/string.h"
#include "mem.h"

#include <stdint.h>
#include <stddef.h>

/* Multiboot2 constants (spec §3.6). */
#define MB2_BOOT_MAGIC       0x36D76289u
#define MB2_TAG_END          0u
#define MB2_TAG_MODULE       3u     /* {type,size,mod_start,mod_end,string} */
#define MB2_TAG_ALIGN        8u
#define MB2_MAX_TOTAL        0x10000u
#define MB2_HEADER_SIZE      8u
#define MB2_MODULE_HEADER    16u    /* tag header + mod_start + mod_end */

/* The loader-built identity map covers physical 0..1 GiB while kernel_main()
 * runs; module bodies must live there to be copyable through a plain pointer
 * (same limit cmdline.c uses). */
#define MB2_IDENTITY_LIMIT   0x40000000ULL

/* Squashfs image size cap.  The acceptance image is a few KiB; 256 KiB keeps
 * the BSS cost tiny and rejects an absurd/corrupt module tag instead of
 * producing a block device over a truncated archive. */
#define MB2_SQFS_MAX         (256u * 1024u)

/* Squashfs 4.0 superblock magic "hsqs" (little endian on disk). */
#define SQFS_MAGIC_LE        0x73717368u

#define SQFS_MODULE_NAME     "aurora.sqfs"
#define SQFS_MODULE_NAME_LEN (sizeof(SQFS_MODULE_NAME) - 1)

/* Static, zero-padded copy of the delivered archive (see header). */
static uint8_t  g_sqfs_image[MB2_SQFS_MAX] __attribute__((aligned(512)));
static uint32_t g_sqfs_size;        /* padded byte length (multiple of 512) */
static uint32_t g_sqfs_real_size;   /* real archive length */
static int      g_sqfs_present;
static char     g_sqfs_name[96];

/* Private block-device data: where the archive copy lives and how long it is. */
struct mb2_sqfs_priv {
    const uint8_t *data;
    uint32_t       size;   /* padded length in bytes */
};

static struct mb2_sqfs_priv g_sqfs_priv;

/* ================================================================
 * Multiboot2 module scan
 * ================================================================ */

/* Does the NUL-terminated module string contain "aurora.sqfs"?  Bounded by
 * the tag size so a non-terminated string can never make us read past it. */
static int mb2_name_matches(const char *str, uint32_t maxlen) {
    for (uint32_t i = 0; i + SQFS_MODULE_NAME_LEN <= maxlen && str[i]; i++) {
        uint32_t j = 0;
        while (j < SQFS_MODULE_NAME_LEN &&
               i + j < maxlen && str[i + j] == SQFS_MODULE_NAME[j]) {
            j++;
        }
        if (j == SQFS_MODULE_NAME_LEN) return 1;
    }
    return 0;
}

/* Copy the module body into the static staging buffer.  Returns 1 on success. */
static int mb2_capture_image(uint32_t mod_start, uint32_t mod_end,
                             const char *name, uint32_t name_len) {
    if (mod_end <= mod_start) return 0;
    if (mod_start < 0x1000 ||
        (uint64_t)mod_start >= MB2_IDENTITY_LIMIT ||
        (uint64_t)mod_end > MB2_IDENTITY_LIMIT) {
        log_printf(LOG_LEVEL_WARN,
                   "mb2: module '%s' at phys 0x%x..0x%x is outside the "
                   "identity window; not captured\n",
                   name, (unsigned)mod_start, (unsigned)mod_end);
        return 0;
    }
    uint32_t image_len = mod_end - mod_start;
    if (image_len > MB2_SQFS_MAX) {
        log_printf(LOG_LEVEL_WARN,
                   "mb2: module '%s' is %u bytes (> %u cap); not captured\n",
                   name, (unsigned)image_len, (unsigned)MB2_SQFS_MAX);
        return 0;
    }

    /* Round the block-device capacity up to whole 512-byte sectors; the tail
     * is zeroed, so a driver read that crosses the archive end cannot expose
     * unrelated kernel memory. */
    uint32_t padded = (image_len + 511u) & ~511u;
    memset(g_sqfs_image, 0, padded);
    memcpy(g_sqfs_image, (const void *)(uintptr_t)mod_start, image_len);

    if (*(const uint32_t *)g_sqfs_image != SQFS_MAGIC_LE) {
        log_printf(LOG_LEVEL_WARN,
                   "mb2: module '%s' is not a squashfs image (magic 0x%08x); "
                   "not captured\n",
                   name, *(const uint32_t *)g_sqfs_image);
        return 0;
    }

    g_sqfs_size = padded;
    g_sqfs_real_size = image_len;
    g_sqfs_present = 1;

    uint32_t n = 0;
    while (n < sizeof(g_sqfs_name) - 1 && n < name_len && name[n]) {
        g_sqfs_name[n] = name[n];
        n++;
    }
    g_sqfs_name[n] = '\0';

    log_printf(LOG_LEVEL_INFO,
               "mb2: captured squashfs module '%s' (%u bytes at phys 0x%x)\n",
               g_sqfs_name, (unsigned)image_len, (unsigned)mod_start);
    return 1;
}

int mb2_modules_capture(uint32_t magic, const void *mb_info) {
    g_sqfs_present = 0;
    g_sqfs_size = 0;
    g_sqfs_real_size = 0;
    g_sqfs_name[0] = '\0';

    if (magic != MB2_BOOT_MAGIC || !mb_info) {
        /* UEFI loader path (or Multiboot1): there is no Multiboot2 module
         * list.  The squashfs delivery is honestly absent here. */
        log_printf(LOG_LEVEL_INFO,
                   "mb2: no Multiboot2 module list on this boot path "
                   "(squashfs delivery not applicable)\n");
        return 0;
    }

    uintptr_t base = (uintptr_t)mb_info;
    if (base < 0x1000 || base >= MB2_IDENTITY_LIMIT || (base & 3u) != 0) {
        log_printf(LOG_LEVEL_WARN, "mb2: bogus Multiboot2 info pointer %p\n",
                   mb_info);
        return 0;
    }
    uint32_t total = *(const uint32_t *)mb_info;
    if (total < MB2_HEADER_SIZE + MB2_HEADER_SIZE || total > MB2_MAX_TOTAL) {
        log_printf(LOG_LEVEL_WARN, "mb2: implausible tag area size %u\n",
                   (unsigned)total);
        return 0;
    }

    int modules = 0;
    uint32_t off = MB2_HEADER_SIZE;
    /* The tag list is bounded by total and by a hard walk cap: a corrupt size
     * field can only end the walk, never loop forever. */
    for (int guard = 0; guard < 256; guard++) {
        if (off + MB2_HEADER_SIZE > total) break;
        const uint32_t *tag = (const uint32_t *)(uintptr_t)(base + off);
        uint32_t type = tag[0];
        uint32_t size = tag[1];
        if (type == MB2_TAG_END) break;
        if (size < MB2_HEADER_SIZE || off + size > total) break;

        if (type == MB2_TAG_MODULE && size >= MB2_MODULE_HEADER) {
            uint32_t mod_start = tag[2];
            uint32_t mod_end = tag[3];
            const char *name = (const char *)(uintptr_t)(base + off + MB2_MODULE_HEADER);
            uint32_t name_len = size - MB2_MODULE_HEADER;
            modules++;
            if (!g_sqfs_present &&
                mb2_name_matches(name, name_len)) {
                (void)mb2_capture_image(mod_start, mod_end, name, name_len);
            }
        }

        uint32_t advance = (size + MB2_TAG_ALIGN - 1u) & ~(MB2_TAG_ALIGN - 1u);
        if (advance < MB2_HEADER_SIZE) break;
        off += advance;
    }

    if (!g_sqfs_present) {
        log_printf(LOG_LEVEL_INFO,
                   "mb2: %d Multiboot2 module(s) delivered, no squashfs image "
                   "(honest skip: /squashfs will not be mounted)\n", modules);
    }
    return modules;
}

/* ================================================================
 * M8: Multiboot2 framebuffer tag (type 8)
 * ================================================================ */
#define MB2_TAG_FRAMEBUFFER  8u
#define MB2_FB_MIN_SIZE      32u    /* through framebuffer_type + reserved */
#define MB2_FB_PALETTE_HDR   4u     /* palette_num_colors + 1 pad, after 32 */

int mb2_framebuffer_capture(uint32_t magic, const void *mb_info,
                            struct mb2_fb_info *out) {
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    if (magic != MB2_BOOT_MAGIC || !mb_info) return 0;

    uint8_t *base = (uint8_t *)(uintptr_t)mb_info;
    uint32_t total = *(const uint32_t *)(uintptr_t)base;
    if (total < MB2_HEADER_SIZE || total > (16u << 20)) return 0;

    uint32_t off = MB2_HEADER_SIZE;
    for (int guard = 0; guard < 256; guard++) {
        if (off + MB2_HEADER_SIZE > total) break;
        const uint32_t *tag = (const uint32_t *)(uintptr_t)(base + off);
        uint32_t type = tag[0];
        uint32_t size = tag[1];
        if (type == MB2_TAG_END) break;
        if (size < MB2_HEADER_SIZE || off + size > total) break;

        if (type == MB2_TAG_FRAMEBUFFER && size >= MB2_FB_MIN_SIZE) {
            const uint8_t *p = (const uint8_t *)tag;
            out->addr   = *(const uint64_t *)(const void *)(p + 8);
            out->pitch  = *(const uint32_t *)(const void *)(p + 16);
            out->width  = *(const uint32_t *)(const void *)(p + 20);
            out->height = *(const uint32_t *)(const void *)(p + 24);
            out->bpp    = p[28];
            out->type   = p[29];
            if (out->type == 1 && size >= MB2_FB_MIN_SIZE + 6) {
                out->red_pos   = p[32];
                out->red_size  = p[33];
                out->green_pos = p[34];
                out->green_size= p[35];
                out->blue_pos  = p[36];
                out->blue_size = p[37];
            }
            (void)MB2_FB_PALETTE_HDR;
            out->valid = (out->type == 1 && out->addr != 0 &&
                          out->width >= 320 && out->height >= 200 &&
                          out->pitch >= out->width * 2 &&
                          out->bpp >= 15 && out->bpp <= 32);
            log_printf(LOG_LEVEL_INFO,
                       "mb2: framebuffer %ux%u %ubpp type=%u pitch=%u addr=0x%llx "
                       "(masks r%d@%u g%d@%u b%d@%u)\n",
                       out->width, out->height, out->bpp, out->type,
                       out->pitch, (unsigned long long)out->addr,
                       out->red_size, out->red_pos, out->green_size,
                       out->green_pos, out->blue_size, out->blue_pos);
            return out->valid;
        }

        uint32_t advance = (size + MB2_TAG_ALIGN - 1u) & ~(MB2_TAG_ALIGN - 1u);
        if (advance < MB2_HEADER_SIZE) break;
        off += advance;
    }
    return 0;
}

int mb2_squashfs_present(void) {
    return g_sqfs_present;
}

const char *mb2_squashfs_name(void) {
    return g_sqfs_name;
}

uint32_t mb2_squashfs_size(void) {
    return g_sqfs_real_size;
}

/* ================================================================
 * Block device over the captured copy
 * ================================================================ */

static int mb2_sqfs_read(struct block_device *bdev, void *buf, uint64_t sector,
                         int count) {
    struct mb2_sqfs_priv *p = (struct mb2_sqfs_priv *)bdev->priv;
    if (!p || !p->data || !buf || count <= 0) return -1;
    uint64_t off = sector * (uint64_t)bdev->block_size;
    uint64_t bytes = (uint64_t)count * (uint64_t)bdev->block_size;
    if (off > (uint64_t)p->size || bytes > (uint64_t)p->size - off) return -1;
    memcpy(buf, p->data + off, (size_t)bytes);
    return 0;
}

int mb2_squashfs_register(void) {
    if (!g_sqfs_present) return -1;

    struct block_device *bdev = (struct block_device *)kmalloc(sizeof(*bdev));
    if (!bdev) {
        log_printf(LOG_LEVEL_ERR,
                   "mb2: out of memory registering squashfs0\n");
        return -1;
    }
    memset(bdev, 0, sizeof(*bdev));
    strncpy(bdev->name, "squashfs0", sizeof(bdev->name) - 1);

    g_sqfs_priv.data = g_sqfs_image;
    g_sqfs_priv.size = g_sqfs_size;

    bdev->block_size    = 512;
    bdev->total_sectors = g_sqfs_size / 512u;
    bdev->read          = mb2_sqfs_read;
    bdev->write         = NULL;
    bdev->ioctl         = NULL;
    bdev->priv          = &g_sqfs_priv;

    if (block_dev_register(bdev) < 0) {
        kfree(bdev);
        log_printf(LOG_LEVEL_ERR,
                   "mb2: failed to register the squashfs0 block device\n");
        return -1;
    }
    log_printf(LOG_LEVEL_INFO,
               "mb2: registered 'squashfs0' over the captured module image "
               "(%llu sectors x 512 bytes)\n",
               (unsigned long long)bdev->total_sectors);
    return 0;
}
