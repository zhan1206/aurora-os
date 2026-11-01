/*
 * fb_format.h - pixel-format description for a linear framebuffer
 *
 * The UEFI firmware (GOP) may hand the kernel a framebuffer that is not
 * 32bpp BGRA: real machines frequently boot in 24bpp, and BitMask modes can
 * order the channels arbitrarily (BGR 24bpp is common).  The loader already
 * extracts every channel mask, its position/size, the pixel format and the
 * real pitch from GOP mode information; this header is the kernel-side
 * contract used by the console, by the DRM/compositor paths and by the
 * framebuffer self-test so that one implementation converts 0x00RRGGBB
 * colors into the framebuffer's real layout instead of assuming a fixed
 * 32bpp word.
 *
 * FIXED (v4.7.9): v4.7.5 report §6.6 — the kernel used to write the
 * framebuffer as fixed 32bpp BGRA (uint32_t at x*4, 32-bit scroll copies).
 * On a 24bpp GOP mode every row drifted by 25% and the scroll moved the
 * wrong bytes.  Every pixel operation now goes through this layer.
 */
#ifndef FB_FORMAT_H
#define FB_FORMAT_H

#include <stdint.h>

/* Values of struct fb_format.pixel_format (same encoding as GOP). */
#define FB_PIXEL_RGB_RESERVED  0   /* PixelRedGreenBlueReserved8BitPerColor */
#define FB_PIXEL_BGR_RESERVED  1   /* PixelBlueGreenRedReserved8BitPerColor */
#define FB_PIXEL_BITMASK       2   /* PixelBitMask                          */
#define FB_PIXEL_BLT_ONLY      3   /* no linear frame buffer                */

/*
 * Framebuffer addresses the loader can hand the kernel:
 *
 *  - LEGACY IDENTITY: older loaders publish the physical address of the
 *    linear framebuffer, reachable through the 0..4 GiB identity map
 *    (boot/efi_main.c build_identity_paging).  A descriptor whose last pixel
 *    falls outside that window cannot be written.
 *
 *  - KERNEL VIRTUAL: the v4.7.9 loader maps the GOP framebuffer into the
 *    kernel half at PML4[256] (kernel-half VA base 0xFFFF800000000000,
 *    2 MiB write-through pages) and publishes that virtual address, because
 *    the physical address may sit far above the kernel identity map (OVMF:
 *    0x80000000/0xFD000000) and the mapping is copied verbatim into every
 *    process address space.  This is what keeps the framebuffer console
 *    working from user-task context (the old boot path only shared the
 *    0..1 GiB identity subtree).
 */
#define FB_FORMAT_IDENTITY_LIMIT  0x100000000ULL        /* 0..4 GiB        */
#define FB_FORMAT_KERNEL_VA_BASE  0xFFFF800000000000ULL /* kernel-half VA  */

struct fb_format {
    uint64_t addr;              /* physical == kernel virtual (identity map) */
    uint32_t width;             /* pixels per scanline                       */
    uint32_t height;            /* scanlines                                 */
    uint32_t pitch;             /* bytes per scanline (may exceed width*bpp)  */
    uint8_t  bpp;               /* bits per pixel: 15/16/24/32                */
    uint8_t  pixel_format;      /* FB_PIXEL_*                                 */
    uint8_t  red_size,   red_pos;
    uint8_t  green_size, green_pos;
    uint8_t  blue_size,  blue_pos;
    uint8_t  bytes_per_pixel;   /* (bpp + 7) / 8 — 15bpp is stored in 2 bytes */
};

/*
 * Fill a struct fb_format from the values a bootloader publishes.
 * Channel sizes/positions of 0 are derived from pixel_format when possible
 * (RGB/BGR reserved formats are fixed 8:8:8 layouts).  The descriptor is NOT
 * trusted until fb_format_valid() returns 1.
 */
void fb_format_init(struct fb_format *f, uint64_t addr,
                    uint32_t width, uint32_t height, uint32_t pitch,
                    uint32_t bpp, uint8_t pixel_format,
                    uint8_t red_size, uint8_t red_pos,
                    uint8_t green_size, uint8_t green_pos,
                    uint8_t blue_size, uint8_t blue_pos);

/*
 * Descriptor for a kernel-internal framebuffer (kmalloc'ed client/window
 * buffers, DRM framebuffers created by drm_fb_create()).  Those buffers are
 * always written in one of the fixed kernel conventions, independent of the
 * hardware GOP layout:
 *   32bpp -> BGRX little-endian (raw uint32_t == 0x00RRGGBB, the legacy
 *            AuroraOS convention; byte 3 is reserved/zero),
 *   24bpp -> BGR byte order (blue at lowest address),
 *   16bpp -> RGB565,
 *   15bpp -> XRGB1555.
 * This keeps every client-visible framebuffer format stable while the GOP
 * screen itself can be in any hardware layout.
 */
void fb_format_default(struct fb_format *f, uint64_t addr,
                       uint32_t width, uint32_t height, uint32_t pitch,
                       uint32_t bpp);

/* 1 if the descriptor describes a drawable linear framebuffer: a supported
 * pixel layout, non-wrapping pixel range, and an address the loader actually
 * mapped (legacy <4 GiB identity or the PML4[256] kernel-VA framebuffer
 * window). */
int fb_format_valid(const struct fb_format *f);

/* 1 if pixels are written as 32-bit little-endian 0x00RRGGBB words
 * (8 bits per channel with red at bit 16, green at bit 8, blue at bit 0). */
int fb_format_is_32bpp_bgrx(const struct fb_format *f);

/* Convert a 0x00RRGGBB color into the framebuffer's raw pixel value. */
uint32_t fb_pack_color(const struct fb_format *f, uint32_t rgb);

/* Decode a raw pixel value back to 0x00RRGGBB (used by framebuffer tests). */
uint32_t fb_unpack_color(const struct fb_format *f, uint32_t pixel);

/* Pixel access.  Out-of-range coordinates are ignored / return 0. */
void fb_put_pixel(const struct fb_format *f, uint32_t x, uint32_t y, uint32_t rgb);
uint32_t fb_get_pixel(const struct fb_format *f, uint32_t x, uint32_t y);

/* Filled rectangle, clipped to the screen (64-bit intermediate math, so an
 * absurd width/height can never wrap the clip and write out of bounds). */
void fb_fill_rect(const struct fb_format *f, uint32_t x, uint32_t y,
                  uint32_t w, uint32_t h, uint32_t rgb);

/* Whole screen clear. */
void fb_clear_screen(const struct fb_format *f, uint32_t rgb);

/* Copy one scanline range (raw pixels, format-independent). */
void fb_copy_row(const struct fb_format *f, uint32_t dst_y, uint32_t src_y,
                 uint32_t x0, uint32_t w);

/*
 * Convert/copy a w x h rectangle from one described framebuffer into another,
 * clipping at both edges in both axes.  The fast path (row memcpy) is used
 * when both sides are 32bpp BGRX, so a 32bpp GOP screen keeps the legacy
 * performance; every other layout pair is repacked pixel by pixel.
 */
void fb_blit(const struct fb_format *dst, uint32_t dst_x, uint32_t dst_y,
             const struct fb_format *src, uint32_t src_x, uint32_t src_y,
             uint32_t w, uint32_t h);

/*
 * Blit a kernel-internal 32bpp BGRX buffer (raw uint32_t == 0x00RRGGBB) into
 * a described framebuffer through fb_blit().
 */
void fb_blit_32bpp(const struct fb_format *dst, uint32_t dst_x, uint32_t dst_y,
                   const void *src, uint32_t src_pitch,
                   uint32_t src_w, uint32_t src_h);

/*
 * Scroll the first (rows-1)*line_h pixel rows up by line_h pixel rows and
 * clear the last line_h rows with the given color.  Works for any bpp and
 * moves one memmove per pixel row (not one per pixel), so a 24bpp scroll
 * costs the same number of copies as a 32bpp one.
 */
void fb_console_scroll_up(const struct fb_format *f, uint32_t line_h,
                          uint32_t rows, uint32_t cols, uint32_t clear_rgb);

/*
 * Kernel self-test for the pixel-format layer: exercises 32bpp BGRA/RGBA,
 * 24bpp bit-mask (both channel orders), 16bpp RGB565, 15bpp XRGB1555, a
 * 10:10:10:2 layout (>8-bit channels), a padded pitch, clipping, a simulated
 * 8x16 glyph in 24bpp, a 24bpp console scroll, 32bpp->24bpp blitting and
 * descriptor rejection.  Records PASS/FAIL lines through selftest_check()
 * and returns the number of failed checks.
 */
int fb_format_selftest(void);

#endif /* FB_FORMAT_H */
