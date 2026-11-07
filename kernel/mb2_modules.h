/*
 * mb2_modules.h - Multiboot2 module delivery for AuroraOS (1.0 backlog S6)
 *
 * AuroraOS hangs its filesystem roots off block devices.  The squashfs
 * driver was complete but dead code because nothing ever registered a
 * "squashfs0" device (fs.c only mounts when block_dev_find("squashfs0")
 * succeeds).  This file is the missing delivery path, entirely self-written:
 *
 *   - GRUB2 (Multiboot2) loads /boot/aurora.sqfs from the ISO as a module
 *     (`module2 /boot/aurora.sqfs aurora.sqfs` in the generated grub.cfg);
 *   - mb2_modules_capture() walks the Multiboot2 tag list early in boot,
 *     finds the module tag and COPIES the image into a static kernel buffer.
 *     Copying before the physical-page allocator is initialised is what keeps
 *     the archive safe: GRUB's module memory is inside the "available" RAM
 *     range of the Multiboot2 memory map, so the kernel would otherwise be
 *     free to allocate over it.
 *   - mb2_squashfs_register() publishes that copy as a read-only block
 *     device named "squashfs0" (512-byte sectors), which is exactly what
 *     kernel/fs.c looks for before mounting /squashfs.
 *
 * If no such module is delivered (e.g. an ISO built without it, or the UEFI
 * BOOTX64.EFI path which has no Multiboot2 module list) the block device is
 * simply not registered and the mount is skipped honestly: the default boot
 * path stays green with a "not applicable" self-test line.
 */
#ifndef MB2_MODULES_H
#define MB2_MODULES_H

#include <stdint.h>

/*
 * Capture the Multiboot2 module list.  Call once, early in kernel_main()
 * right after the command line is parsed (before phys_mem_init()).  Only a
 * module whose name contains "aurora.sqfs" is captured.
 * Returns the number of module tags seen (0 on non-Multiboot2/absent).
 */
int mb2_modules_capture(uint32_t magic, const void *mb_info);

/* 1 when the squashfs image was delivered and captured on this boot. */
int mb2_squashfs_present(void);

/* Captured archive name (module string) and real byte length (diagnostics). */
const char *mb2_squashfs_name(void);
uint32_t mb2_squashfs_size(void);

/*
 * Register the captured archive as the read-only block device "squashfs0".
 * Call after slab_init() and before fs_init().
 * Returns 0 on success, -1 when no image is present or registration fails.
 */
int mb2_squashfs_register(void);

/* ================================================================
 * M8: Multiboot2 framebuffer tag (type 8).
 *
 * The BIOS/GRUB path used to ignore the tag completely (the console was
 * VGA text or serial), so a 24/16bpp linear framebuffer was never drawn to.
 * GRUB with `set gfxpayload=1024x768x24` does hand over a real 24bpp VBE
 * mode; capturing the tag is what makes the 24/16bpp pixel paths run on
 * real scanout instead of only in the unit tests.
 * ================================================================ */
struct mb2_fb_info {
    uint64_t addr;        /* physical linear framebuffer */
    uint32_t pitch;       /* bytes per scan line */
    uint32_t width;
    uint32_t height;
    uint8_t  bpp;
    uint8_t  type;        /* 0 indexed, 1 RGB, 2 EGA text */
    uint8_t  red_pos,   red_size;
    uint8_t  green_pos, green_size;
    uint8_t  blue_pos,  blue_size;
    int      valid;
};

/* Fill `out` from the Multiboot2 framebuffer tag.  Returns 1 when a usable
 * RGB framebuffer was described, 0 otherwise (text/absent/unsupported). */
int mb2_framebuffer_capture(uint32_t magic, const void *mb_info,
                            struct mb2_fb_info *out);

#endif /* MB2_MODULES_H */
