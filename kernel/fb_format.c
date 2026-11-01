/*
 * fb_format.c - generic linear-framebuffer pixel packing and drawing.
 *
 * Implementation notes:
 *   - The framebuffer is reached through the kernel's identity map, so the
 *     raw physical address is usable directly (see boot/efi_main.c: the
 *     loader-built PML4 identity-maps 0..4 GiB and the kernel keeps it).
 *     fb_format_valid() therefore refuses descriptors whose last pixel would
 *     fall outside that window instead of faulting on the first draw.
 *   - Pixel layout is little-endian: the pixel value is stored as
 *     bytes_per_pixel consecutive bytes, least significant byte first, which
 *     is what x86 firmware/display controllers use.  15bpp is stored in two
 *     bytes (15 real bits + 1 unused), so bytes_per_pixel is (bpp + 7) / 8.
 *   - Channel masks may be wider than 8 bits (10:10:10:2 RGB modes): values
 *     are scaled with bit replication so 0xFF maps onto the full channel mask
 *     and decoding a packed value round-trips through 0x00RRGGBB exactly.
 *   - All drawing entry points clamp to the screen with 64-bit intermediate
 *     math, so a console whose cell grid is larger than the framebuffer — or
 *     an absurd rectangle from a caller — cannot write out of bounds.
 */
#include "fb_format.h"
#include "include/selftest.h"
#include "include/log.h"
#include <string.h>

/* Widest single channel the layer supports (10:10:10:2 needs 10). */
#define FB_FORMAT_MAX_CHANNEL_BITS 16u

/* (1 << size) - 1 without undefined shifts for size >= 32. */
static uint32_t chan_mask_bits(uint8_t size) {
    if (size == 0) return 0;
    if (size >= 32) return 0xFFFFFFFFu;
    return (1u << size) - 1u;
}

/* Scale an 8-bit channel value to a channel of @size bits. */
static uint32_t scale_8_to_bits(uint32_t v, uint8_t size) {
    v &= 0xFF;
    if (size == 0) return 0;
    if (size == 8) return v;
    if (size > 8) {
        if (size > FB_FORMAT_MAX_CHANNEL_BITS) size = (uint8_t)FB_FORMAT_MAX_CHANNEL_BITS;
        uint32_t shift = (uint32_t)size - 8u;
        /* Put the source bits at the top of the channel and replicate the
         * high bits into the low ones: 0xFF -> all ones, so pure red stays
         * the full red mask instead of 1020/1023 of it. */
        return (v << shift) | (v >> (16u - size));
    }
    return (v * chan_mask_bits(size) + 127u) / 255u;
}

/* Inverse of scale_8_to_bits(). */
static uint32_t scale_bits_to_8(uint32_t v, uint8_t size) {
    if (size == 0) return 0;
    if (size == 8) return v & 0xFF;
    if (size > 8) {
        if (size > FB_FORMAT_MAX_CHANNEL_BITS) size = (uint8_t)FB_FORMAT_MAX_CHANNEL_BITS;
        return (v >> ((uint32_t)size - 8u)) & 0xFF;
    }
    uint32_t mask = chan_mask_bits(size);
    return ((v & mask) * 255u + mask / 2u) / mask;
}

void fb_format_init(struct fb_format *f, uint64_t addr,
                    uint32_t width, uint32_t height, uint32_t pitch,
                    uint32_t bpp, uint8_t pixel_format,
                    uint8_t red_size, uint8_t red_pos,
                    uint8_t green_size, uint8_t green_pos,
                    uint8_t blue_size, uint8_t blue_pos) {
    if (!f) return;
    memset(f, 0, sizeof(*f));
    f->addr = addr;
    f->width = width;
    f->height = height;
    f->pitch = pitch;
    f->bpp = (bpp > 0xFFu) ? 0xFFu : (uint8_t)bpp;
    f->pixel_format = pixel_format;

    /* The two "reserved" GOP formats are fixed 8:8:8 layouts; firmware is
     * allowed to publish zero masks for them.  Derive the masks instead of
     * trusting whatever sizes the loader passed. */
    switch (pixel_format) {
    case FB_PIXEL_RGB_RESERVED:
        red_size = 8; red_pos = 0;
        green_size = 8; green_pos = 8;
        blue_size = 8; blue_pos = 16;
        break;
    case FB_PIXEL_BGR_RESERVED:
        blue_size = 8; blue_pos = 0;
        green_size = 8; green_pos = 8;
        red_size = 8; red_pos = 16;
        break;
    default:
        break;
    }

    f->red_size = red_size;
    f->red_pos = red_pos;
    f->green_size = green_size;
    f->green_pos = green_pos;
    f->blue_size = blue_size;
    f->blue_pos = blue_pos;

    /* FIXED (v4.7.9): 15bpp is stored in TWO bytes, not one.  The old
     * bpp/8 truncation gave bytes_per_pixel == 1 for a 15bpp mode and the
     * layer would have written every second pixel into padding. */
    f->bytes_per_pixel = (uint8_t)((f->bpp + 7u) / 8u);
}

void fb_format_default(struct fb_format *f, uint64_t addr,
                       uint32_t width, uint32_t height, uint32_t pitch,
                       uint32_t bpp) {
    if (!f) return;
    fb_format_init(f, addr, width, height, pitch, bpp,
                   FB_PIXEL_BITMASK, 0, 0, 0, 0, 0, 0);
    switch (bpp) {
    case 32:  /* legacy AuroraOS convention: raw uint32_t == 0x00RRGGBB */
        f->pixel_format = FB_PIXEL_BGR_RESERVED;
        f->red_size = 8;   f->red_pos = 16;
        f->green_size = 8; f->green_pos = 8;
        f->blue_size = 8;  f->blue_pos = 0;
        break;
    case 24:  /* BGR byte order: blue at the lowest address */
        f->red_size = 8;   f->red_pos = 16;
        f->green_size = 8; f->green_pos = 8;
        f->blue_size = 8;  f->blue_pos = 0;
        break;
    case 16:  /* RGB565 */
        f->red_size = 5;   f->red_pos = 11;
        f->green_size = 6; f->green_pos = 5;
        f->blue_size = 5;  f->blue_pos = 0;
        break;
    case 15:  /* XRGB1555, one unused bit */
        f->red_size = 5;   f->red_pos = 10;
        f->green_size = 5; f->green_pos = 5;
        f->blue_size = 5;  f->blue_pos = 0;
        break;
    default:
        break;
    }
    f->bytes_per_pixel = (uint8_t)((f->bpp + 7u) / 8u);
}

int fb_format_is_32bpp_bgrx(const struct fb_format *f) {
    if (!f) return 0;
    if (f->bpp != 32 || f->bytes_per_pixel != 4) return 0;
    return f->red_size == 8 && f->red_pos == 16 &&
           f->green_size == 8 && f->green_pos == 8 &&
           f->blue_size == 8 && f->blue_pos == 0;
}

int fb_format_valid(const struct fb_format *f) {
    if (!f) return 0;
    if (f->addr == 0) return 0;
    if (f->width == 0 || f->height == 0) return 0;

    /* FB_PIXEL_BLT_ONLY (and any unknown format) has no linear framebuffer. */
    if (f->pixel_format != FB_PIXEL_RGB_RESERVED &&
        f->pixel_format != FB_PIXEL_BGR_RESERVED &&
        f->pixel_format != FB_PIXEL_BITMASK) {
        return 0;
    }
    if (f->bpp != 15 && f->bpp != 16 && f->bpp != 24 && f->bpp != 32) return 0;
    if (f->bpp % 8 != 0 && f->bpp != 15) return 0;
    if (f->bytes_per_pixel != (uint8_t)((f->bpp + 7u) / 8u)) return 0;
    if (f->pitch == 0) return 0;
    if ((uint64_t)f->pitch < (uint64_t)f->width * f->bytes_per_pixel) return 0;

    if (f->red_size == 0 && f->green_size == 0 && f->blue_size == 0) return 0;

    const uint8_t sizes[3] = { f->red_size, f->green_size, f->blue_size };
    const uint8_t poss[3]  = { f->red_pos, f->green_pos, f->blue_pos };
    for (int i = 0; i < 3; i++) {
        if (sizes[i] > FB_FORMAT_MAX_CHANNEL_BITS) return 0;
        if ((uint32_t)poss[i] + (uint32_t)sizes[i] > (uint32_t)f->bpp) return 0;
    }

    /*
     * The pixel range must not wrap the 64-bit address space, and the base
     * address must be one the loader really mapped:
     *   - a physical address inside the legacy 0..4 GiB identity window, or
     *   - a kernel-half virtual address from the loader's PML4[256]
     *     framebuffer mapping (fb_format.h).
     * FIXED (v4.7.9): the first version only accepted the 0..4 GiB identity
     * window, which rejects the loader's kernel-VA framebuffer — the console
     * would then silently fall back to serial even though the screen is
     * mapped.  The v4.7.9 loader installs the mapping at PML4[256] and
     * publishes that kernel-half virtual address (VA base 0xFFFF800000000000,
     * see boot/efi_main.c build_fb_mapping()).
     */
    {
        uint64_t row_bytes = (uint64_t)f->width * f->bytes_per_pixel;
        uint64_t span = (uint64_t)(f->height - 1u) * f->pitch;
        uint64_t last;
        if (span > UINT64_MAX - row_bytes) return 0;
        last = span + row_bytes;
        if (f->addr > UINT64_MAX - last) return 0;
        if (f->addr >= FB_FORMAT_KERNEL_VA_BASE) {
            /* Kernel-half mapping: the loader guarantees it. */
        } else if (f->addr < FB_FORMAT_IDENTITY_LIMIT &&
                   last <= FB_FORMAT_IDENTITY_LIMIT - f->addr) {
            /* Legacy physical framebuffer inside the identity map. */
        } else {
            return 0;
        }
    }
    return 1;
}

uint32_t fb_pack_color(const struct fb_format *f, uint32_t rgb) {
    if (!f) return 0;
    uint32_t r = (rgb >> 16) & 0xFF;
    uint32_t g = (rgb >> 8) & 0xFF;
    uint32_t b = rgb & 0xFF;
    uint32_t pixel = 0;
    pixel |= (scale_8_to_bits(r, f->red_size) & chan_mask_bits(f->red_size))
             << f->red_pos;
    pixel |= (scale_8_to_bits(g, f->green_size) & chan_mask_bits(f->green_size))
             << f->green_pos;
    pixel |= (scale_8_to_bits(b, f->blue_size) & chan_mask_bits(f->blue_size))
             << f->blue_pos;
    return pixel;
}

uint32_t fb_unpack_color(const struct fb_format *f, uint32_t pixel) {
    if (!f) return 0;
    uint32_t r = scale_bits_to_8((pixel >> f->red_pos) &
                                 chan_mask_bits(f->red_size), f->red_size);
    uint32_t g = scale_bits_to_8((pixel >> f->green_pos) &
                                 chan_mask_bits(f->green_size), f->green_size);
    uint32_t b = scale_bits_to_8((pixel >> f->blue_pos) &
                                 chan_mask_bits(f->blue_size), f->blue_size);
    return (r << 16) | (g << 8) | b;
}

static uint8_t *fb_pixel_ptr(const struct fb_format *f, uint32_t x, uint32_t y) {
    return (uint8_t *)(uintptr_t)f->addr + (uint64_t)y * f->pitch +
           (uint64_t)x * f->bytes_per_pixel;
}

void fb_put_pixel(const struct fb_format *f, uint32_t x, uint32_t y, uint32_t rgb) {
    if (!f || x >= f->width || y >= f->height) return;
    uint32_t pixel = fb_pack_color(f, rgb);
    uint8_t *p = fb_pixel_ptr(f, x, y);
    switch (f->bytes_per_pixel) {
    case 2:
        *(uint16_t *)p = (uint16_t)pixel;
        break;
    case 3:
        p[0] = (uint8_t)(pixel & 0xFF);
        p[1] = (uint8_t)((pixel >> 8) & 0xFF);
        p[2] = (uint8_t)((pixel >> 16) & 0xFF);
        break;
    case 4:
        *(uint32_t *)p = pixel;
        break;
    default:
        break;
    }
}

uint32_t fb_get_pixel(const struct fb_format *f, uint32_t x, uint32_t y) {
    if (!f || x >= f->width || y >= f->height) return 0;
    const uint8_t *p = fb_pixel_ptr(f, x, y);
    uint32_t pixel = 0;
    switch (f->bytes_per_pixel) {
    case 2:  pixel = *(const uint16_t *)p; break;
    case 3:  pixel = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16); break;
    case 4:  pixel = *(const uint32_t *)p; break;
    default: break;
    }
    return fb_unpack_color(f, pixel);
}

void fb_fill_rect(const struct fb_format *f, uint32_t x, uint32_t y,
                  uint32_t w, uint32_t h, uint32_t rgb) {
    if (!f || w == 0 || h == 0) return;
    if (f->bytes_per_pixel < 2 || f->bytes_per_pixel > 4) return;

    /* FIXED (v4.7.9): 64-bit clip.  `x + w` used to be 32-bit: a huge w from
     * a caller wrapped the sum small, the "> width" test passed, and the
     * loop then wrote billions of pixels past the framebuffer. */
    uint64_t x0 = x, y0 = y, w0 = w, h0 = h;
    if (x0 >= f->width || y0 >= f->height) return;
    if (x0 + w0 > f->width)  w0 = (uint64_t)f->width  - x0;
    if (y0 + h0 > f->height) h0 = (uint64_t)f->height - y0;
    if (w0 == 0 || h0 == 0) return;

    uint32_t pixel = fb_pack_color(f, rgb);
    for (uint64_t row = 0; row < h0; row++) {
        uint8_t *p = fb_pixel_ptr(f, (uint32_t)x0, (uint32_t)(y0 + row));
        switch (f->bytes_per_pixel) {
        case 2: {
            uint16_t *v = (uint16_t *)p;
            for (uint64_t col = 0; col < w0; col++) v[col] = (uint16_t)pixel;
            break;
        }
        case 3:
            for (uint64_t col = 0; col < w0; col++) {
                p[col * 3 + 0] = (uint8_t)(pixel & 0xFF);
                p[col * 3 + 1] = (uint8_t)((pixel >> 8) & 0xFF);
                p[col * 3 + 2] = (uint8_t)((pixel >> 16) & 0xFF);
            }
            break;
        case 4: {
            uint32_t *v = (uint32_t *)p;
            for (uint64_t col = 0; col < w0; col++) v[col] = pixel;
            break;
        }
        default:
            return;
        }
    }
}

void fb_clear_screen(const struct fb_format *f, uint32_t rgb) {
    if (!f) return;
    fb_fill_rect(f, 0, 0, f->width, f->height, rgb);
}

void fb_copy_row(const struct fb_format *f, uint32_t dst_y, uint32_t src_y,
                 uint32_t x0, uint32_t w) {
    if (!f || dst_y >= f->height || src_y >= f->height || w == 0) return;
    if (x0 >= f->width) return;
    uint64_t x = x0, len = w;
    if (x + len > f->width) len = (uint64_t)f->width - x;
    if (len == 0) return;
    uint8_t *dst = fb_pixel_ptr(f, (uint32_t)x, dst_y);
    uint8_t *src = fb_pixel_ptr(f, (uint32_t)x, src_y);
    memmove(dst, src, (size_t)len * f->bytes_per_pixel);
}

void fb_blit(const struct fb_format *dst, uint32_t dst_x, uint32_t dst_y,
             const struct fb_format *src, uint32_t src_x, uint32_t src_y,
             uint32_t w, uint32_t h) {
    if (!dst || !src || w == 0 || h == 0) return;
    if (!fb_format_valid(dst) || !fb_format_valid(src)) return;
    if (dst_x >= dst->width || dst_y >= dst->height) return;
    if (src_x >= src->width || src_y >= src->height) return;

    /* Clip the source rectangle against both surfaces. */
    if (w > dst->width - dst_x)  w = dst->width - dst_x;
    if (w > src->width - src_x)  w = src->width - src_x;
    if (h > dst->height - dst_y) h = dst->height - dst_y;
    if (h > src->height - src_y) h = src->height - src_y;
    if (w == 0 || h == 0) return;

    if (fb_format_is_32bpp_bgrx(dst) && fb_format_is_32bpp_bgrx(src)) {
        /* Legacy fast path: identical word layout, copy whole scanlines. */
        for (uint32_t row = 0; row < h; row++) {
            uint8_t *d = (uint8_t *)(uintptr_t)dst->addr +
                         (uint64_t)(dst_y + row) * dst->pitch +
                         (uint64_t)dst_x * dst->bytes_per_pixel;
            const uint8_t *s = (const uint8_t *)(uintptr_t)src->addr +
                               (uint64_t)(src_y + row) * src->pitch +
                               (uint64_t)src_x * src->bytes_per_pixel;
            memcpy(d, s, (size_t)w * dst->bytes_per_pixel);
        }
        return;
    }

    for (uint32_t row = 0; row < h; row++) {
        for (uint32_t col = 0; col < w; col++) {
            uint32_t color = fb_get_pixel(src, src_x + col, src_y + row);
            fb_put_pixel(dst, dst_x + col, dst_y + row, color);
        }
    }
}

void fb_blit_32bpp(const struct fb_format *dst, uint32_t dst_x, uint32_t dst_y,
                   const void *src, uint32_t src_pitch,
                   uint32_t src_w, uint32_t src_h) {
    struct fb_format sf;
    if (!dst || !src || src_w == 0 || src_h == 0) return;
    fb_format_default(&sf, (uint64_t)(uintptr_t)src, src_w, src_h, src_pitch, 32);
    fb_blit(dst, dst_x, dst_y, &sf, 0, 0, src_w, src_h);
}

void fb_console_scroll_up(const struct fb_format *f, uint32_t line_h,
                          uint32_t rows, uint32_t cols, uint32_t clear_rgb) {
    if (!f || line_h == 0 || rows < 2 || cols == 0) return;
    uint64_t text_w = (uint64_t)cols * 8u;
    if (text_w > f->width) text_w = f->width;
    if (text_w == 0) return;

    /* Move text line r+1 onto r.  One memmove per pixel row: a 24bpp/16bpp
     * scroll therefore copies the same number of bytes as a 32bpp one, it
     * just copies fewer bytes per row. */
    for (uint32_t r = 0; r + 1 < rows; r++) {
        uint64_t dst_y = (uint64_t)r * line_h;
        uint64_t src_y = dst_y + line_h;
        for (uint32_t y = 0; y < line_h; y++) {
            if (dst_y + y >= f->height || src_y + y >= f->height) break;
            fb_copy_row(f, (uint32_t)(dst_y + y), (uint32_t)(src_y + y),
                        0, (uint32_t)text_w);
        }
    }
    {
        uint64_t last_y = (uint64_t)(rows - 1u) * line_h;
        if (last_y < f->height) {
            fb_fill_rect(f, 0, (uint32_t)last_y, (uint32_t)text_w, line_h,
                         clear_rgb);
        }
    }
}

/* ================================================================
 * Self-test
 *
 * FIXED (v4.7.9): the first draft of this self-test contained two wrong
 * expectations — the 32bpp BGRX and padded-pitch assertions expected the raw
 * word in RGB order (0x00332211 / 0x00563412) although a little-endian
 * B,G,R layout stores 0x00112233 / 0x00123456.  Both would have printed
 * [FAIL] and turned the boot verdict into "Selftest FAILED".  The checks
 * below derive the expected bytes from the layout description and now also
 * cover 15bpp, >8-bit channels, a real 24bpp glyph/scroll/blit path and
 * descriptor rejection.
 * ================================================================ */

#define FB_TEST_BUF_BYTES  (16u * 48u * 4u)   /* widest fixture: 16x48 32bpp */
#define FB_TEST_GUARD      64u

static uint8_t g_fb_test_buf[FB_TEST_BUF_BYTES + FB_TEST_GUARD]
    __attribute__((aligned(8)));
static int g_fb_test_fails;

static void fb_test_check(const char *name, int cond) {
    selftest_check(name, cond);
    if (!cond) g_fb_test_fails++;
}

/* Reset the fixture and paint the trailing guard with a known pattern. */
static void fb_test_reset(void) {
    memset(g_fb_test_buf, 0, sizeof(g_fb_test_buf));
    memset(g_fb_test_buf + FB_TEST_BUF_BYTES, 0x5A, FB_TEST_GUARD);
}

/* 1 if nothing wrote past the end of the fixture. */
static int fb_test_guard_ok(void) {
    for (uint32_t i = 0; i < FB_TEST_GUARD; i++) {
        if (g_fb_test_buf[FB_TEST_BUF_BYTES + i] != 0x5A) return 0;
    }
    return 1;
}

/* Raw pixel word at (x, y) without decoding, for byte-level assertions. */
static uint32_t fb_test_raw(const struct fb_format *f, uint32_t x, uint32_t y) {
    const uint8_t *p = (const uint8_t *)(uintptr_t)f->addr +
                       (uint64_t)y * f->pitch +
                       (uint64_t)x * f->bytes_per_pixel;
    switch (f->bytes_per_pixel) {
    case 2: return *(const uint16_t *)p;
    case 3: return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                    ((uint32_t)p[2] << 16);
    case 4: return *(const uint32_t *)p;
    default: return 0;
    }
}

/* A 8x16 'A' glyph, the same bitmap the console font carries. */
static const uint8_t fb_test_glyph_A[16] = {
    0x00, 0x00, 0x10, 0x38, 0x6C, 0xC6, 0xC6, 0xFE,
    0xC6, 0xC6, 0xC6, 0xC6, 0x00, 0x00, 0x00, 0x00,
};

int fb_format_selftest(void) {
    struct fb_format f;
    const uint64_t base = (uint64_t)(uintptr_t)g_fb_test_buf;

    g_fb_test_fails = 0;

    /* ---- 32bpp BGRX (the classic OVMF GOP mode) ---- */
    fb_test_reset();
    fb_format_init(&f, base, 16, 16, 16 * 4, 32,
                   FB_PIXEL_BGR_RESERVED, 0, 0, 0, 0, 0, 0);
    fb_test_check("fb: 32bpp BGRX descriptor valid", fb_format_valid(&f));
    fb_test_check("fb: 32bpp BGRX derives 8:8:8 masks",
                  f.red_size == 8 && f.red_pos == 16 &&
                  f.green_size == 8 && f.green_pos == 8 &&
                  f.blue_size == 8 && f.blue_pos == 0);
    fb_put_pixel(&f, 1, 1, 0x00112233);
    /* Little-endian BGRX: byte0=B(0x33), byte1=G(0x22), byte2=R(0x11). */
    fb_test_check("fb: 32bpp BGRX packs B,G,R at bits 0/8/16",
                  (fb_test_raw(&f, 1, 1) & 0x00FFFFFFu) == 0x00112233u);
    fb_test_check("fb: 32bpp BGRX round-trip decode",
                  fb_get_pixel(&f, 1, 1) == 0x00112233);

    /* ---- 32bpp RGBX (PixelRedGreenBlueReserved8BitPerColor) ---- */
    fb_test_reset();
    fb_format_init(&f, base, 16, 16, 16 * 4, 32,
                   FB_PIXEL_RGB_RESERVED, 0, 0, 0, 0, 0, 0);
    fb_put_pixel(&f, 0, 0, 0x00446688);
    /* R at bits 0, G at 8, B at 16 -> raw word 0x00886644. */
    fb_test_check("fb: 32bpp RGBX packs R,G,B at bits 0/8/16",
                  (fb_test_raw(&f, 0, 0) & 0x00FFFFFFu) == 0x00886644u);
    fb_test_check("fb: 32bpp RGBX round-trip decode",
                  fb_get_pixel(&f, 0, 0) == 0x00446688);

    /* ---- 24bpp BitMask, BGR byte order (bpp=24, pitch 3*width) ---- */
    fb_test_reset();
    fb_format_init(&f, base, 16, 16, 16 * 3, 24,
                   FB_PIXEL_BITMASK, 8, 16, 8, 8, 8, 0);
    fb_test_check("fb: 24bpp BGR descriptor valid", fb_format_valid(&f));
    fb_put_pixel(&f, 2, 3, 0x00AABBCC);
    {
        const uint8_t *p = g_fb_test_buf + 3 * 16 * 3 + 2 * 3;
        fb_test_check("fb: 24bpp BGR writes 3 bytes B,G,R",
                      p[0] == 0xCC && p[1] == 0xBB && p[2] == 0xAA);
    }
    fb_test_check("fb: 24bpp BGR round-trip decode",
                  fb_get_pixel(&f, 2, 3) == 0x00AABBCC);

    /* ---- 24bpp BitMask, RGB byte order (real-machine variant) ---- */
    fb_test_reset();
    fb_format_init(&f, base, 16, 16, 16 * 3, 24,
                   FB_PIXEL_BITMASK, 8, 0, 8, 8, 8, 16);
    fb_put_pixel(&f, 0, 0, 0x00CCBBAA);
    {
        const uint8_t *p = g_fb_test_buf;
        fb_test_check("fb: 24bpp RGB writes 3 bytes R,G,B",
                      p[0] == 0xCC && p[1] == 0xBB && p[2] == 0xAA);
    }

    /* ---- 24bpp fill_rect across rows with a padded pitch ---- */
    fb_test_reset();
    fb_format_init(&f, base, 8, 8, 32, 24,
                   FB_PIXEL_BITMASK, 8, 16, 8, 8, 8, 0);
    fb_fill_rect(&f, 2, 1, 4, 3, 0x00112233);
    fb_test_check("fb: 24bpp fill_rect honours pitch and clips",
                  fb_test_raw(&f, 2, 1) == 0x00112233u &&
                  fb_test_raw(&f, 5, 3) == 0x00112233u &&
                  fb_test_raw(&f, 6, 1) == 0u &&
                  fb_test_raw(&f, 2, 0) == 0u &&
                  fb_test_guard_ok());

    /* ---- 24bpp simulated 8x16 glyph cell, byte-exact ---- */
    fb_test_reset();
    fb_format_init(&f, base, 16, 16, 16 * 3, 24,
                   FB_PIXEL_BITMASK, 8, 16, 8, 8, 8, 0);
    fb_fill_rect(&f, 0, 0, 8, 16, 0x00000000);
    for (uint32_t row = 0; row < 16; row++) {
        for (uint32_t col = 0; col < 8; col++) {
            if (fb_test_glyph_A[row] & (0x80u >> col)) {
                fb_put_pixel(&f, col, row, 0x00FFFFFF);
            }
        }
    }
    {
        int ok = 1;
        for (uint32_t row = 0; row < 16; row++) {
            for (uint32_t col = 0; col < 8; col++) {
                uint32_t want = (fb_test_glyph_A[row] & (0x80u >> col))
                                ? 0x00FFFFFFu : 0u;
                if (fb_test_raw(&f, col, row) != want) ok = 0;
            }
        }
        /* Neighbouring cell and the bytes past the fixture must be untouched. */
        if (fb_test_raw(&f, 8, 0) != 0 || !fb_test_guard_ok()) ok = 0;
        fb_test_check("fb: 24bpp 8x16 glyph bitmap bytes match the bits", ok);
    }

    /* ---- 24bpp console scroll: rows move up, last line is cleared ---- */
    fb_test_reset();
    fb_format_init(&f, base, 16, 48, 16 * 3, 24,
                   FB_PIXEL_BITMASK, 8, 16, 8, 8, 8, 0);
    fb_fill_rect(&f, 0, 0, 16, 16, 0x00FF0000);   /* text line 0: red   */
    fb_fill_rect(&f, 0, 16, 16, 16, 0x0000FF00);  /* text line 1: green */
    fb_fill_rect(&f, 0, 32, 16, 16, 0x000000FF);  /* text line 2: blue  */
    fb_console_scroll_up(&f, 16, 3, 2, 0x00000000);
    fb_test_check("fb: 24bpp console scroll moves rows and clears last line",
                  fb_get_pixel(&f, 0, 0) == 0x0000FF00 &&
                  fb_get_pixel(&f, 0, 16) == 0x000000FF &&
                  fb_get_pixel(&f, 0, 32) == 0x00000000 &&
                  fb_test_guard_ok());

    /* ---- 16bpp RGB565 (BitMask mode) ---- */
    fb_test_reset();
    fb_format_init(&f, base, 16, 16, 16 * 2, 16,
                   FB_PIXEL_BITMASK, 5, 11, 6, 5, 5, 0);
    fb_test_check("fb: 16bpp RGB565 descriptor valid", fb_format_valid(&f));
    fb_put_pixel(&f, 3, 2, 0x00FF0000);   /* pure red */
    fb_test_check("fb: 16bpp RGB565 red is 0xF800",
                  fb_test_raw(&f, 3, 2) == 0xF800u);
    fb_put_pixel(&f, 3, 2, 0x0000FF00);   /* pure green */
    fb_test_check("fb: 16bpp RGB565 green is 0x07E0",
                  fb_test_raw(&f, 3, 2) == 0x07E0u);
    fb_test_check("fb: 16bpp RGB565 round-trip green",
                  fb_get_pixel(&f, 3, 2) == 0x0000FF00);

    /* ---- 15bpp XRGB1555: stored in two bytes, not one ---- */
    fb_test_reset();
    fb_format_init(&f, base, 16, 16, 16 * 2, 15,
                   FB_PIXEL_BITMASK, 5, 10, 5, 5, 5, 0);
    fb_test_check("fb: 15bpp XRGB1555 descriptor valid (2-byte pixels)",
                  fb_format_valid(&f) && f.bytes_per_pixel == 2);
    fb_put_pixel(&f, 0, 0, 0x00FF0000);
    fb_test_check("fb: 15bpp XRGB1555 red packs to 0x7C00",
                  fb_test_raw(&f, 0, 0) == 0x7C00u);
    fb_put_pixel(&f, 0, 0, 0x0000FF00);
    fb_test_check("fb: 15bpp XRGB1555 round-trip green",
                  fb_get_pixel(&f, 0, 0) == 0x0000FF00);

    /* ---- 10:10:10:2 style masks: channels wider than 8 bits ---- */
    fb_test_reset();
    fb_format_init(&f, base, 16, 16, 16 * 4, 32,
                   FB_PIXEL_BITMASK, 10, 20, 10, 10, 10, 0);
    fb_put_pixel(&f, 2, 2, 0x00FFFFFF);
    fb_test_check("fb: 10:10:10:2 white fills all channel bits",
                  (fb_test_raw(&f, 2, 2) & 0x3FFFFFFFu) == 0x3FFFFFFFu &&
                  fb_get_pixel(&f, 2, 2) == 0x00FFFFFF);
    fb_put_pixel(&f, 2, 2, 0x00804020);
    fb_test_check("fb: 10:10:10:2 mid color round-trips exactly",
                  fb_get_pixel(&f, 2, 2) == 0x00804020);

    /* ---- Padded pitch: rows start at y*pitch, not y*width*bpp ---- */
    fb_test_reset();
    fb_format_init(&f, base, 4, 4, 32, 32,
                   FB_PIXEL_BGR_RESERVED, 0, 0, 0, 0, 0, 0);
    fb_put_pixel(&f, 1, 2, 0x00123456);
    fb_test_check("fb: padded pitch honoured",
                  fb_test_raw(&f, 1, 2) == 0x00123456u &&
                  fb_test_raw(&f, 2, 2) == 0u &&
                  fb_test_raw(&f, 1, 3) == 0u);

    /* ---- Clipping: out-of-range writes must not touch memory ---- */
    fb_test_reset();
    fb_format_init(&f, base, 16, 16, 16 * 4, 32,
                   FB_PIXEL_BGR_RESERVED, 0, 0, 0, 0, 0, 0);
    fb_put_pixel(&f, 15, 15, 0x00A5A5A5);
    fb_put_pixel(&f, 16, 16, 0x00FFFFFF);
    fb_fill_rect(&f, 10, 10, 100, 100, 0x00FFFFFF);
    fb_test_check("fb: out-of-range writes are clipped",
                  fb_get_pixel(&f, 15, 15) == 0x00FFFFFF &&
                  fb_get_pixel(&f, 9, 10) == 0x00000000 &&
                  fb_test_guard_ok());

    /* ---- Clipping: an overflowing rectangle must be clipped in 64 bits ---- */
    fb_test_reset();
    fb_format_init(&f, base, 16, 16, 16 * 4, 32,
                   FB_PIXEL_BGR_RESERVED, 0, 0, 0, 0, 0, 0);
    fb_fill_rect(&f, 10, 10, 0xFFFFFFF6u, 0xFFFFFFF6u, 0x00FFFFFF);
    fb_test_check("fb: overflowing rectangle clipped (no 32-bit wrap)",
                  fb_get_pixel(&f, 15, 15) == 0x00FFFFFF &&
                  fb_get_pixel(&f, 9, 10) == 0x00000000 &&
                  fb_test_guard_ok());

    /* ---- fb_blit_32bpp: 32bpp BGRX source into a 24bpp BGR dst ---- */
    fb_test_reset();
    fb_format_init(&f, base, 8, 8, 8 * 3, 24,
                   FB_PIXEL_BITMASK, 8, 16, 8, 8, 8, 0);
    {
        uint32_t srcbuf[4 * 4] __attribute__((aligned(8)));
        memset(srcbuf, 0, sizeof(srcbuf));
        srcbuf[0 * 4 + 0] = 0x00112233;   /* (0,0) */
        srcbuf[1 * 4 + 2] = 0x00AABBCC;   /* (2,1) */
        fb_blit_32bpp(&f, 2, 1, srcbuf, 4 * 4, 4, 4);
        fb_test_check("fb: fb_blit_32bpp converts 32bpp BGRX to 24bpp BGR",
                      fb_test_raw(&f, 2, 1) == 0x00112233u &&
                      fb_test_raw(&f, 4, 2) == 0x00AABBCCu &&
                      fb_test_raw(&f, 0, 0) == 0u &&
                      fb_test_raw(&f, 7, 4) == 0u &&
                      fb_test_guard_ok());
    }

    /* ---- fb_format_default: kernel-internal 32bpp is legacy BGRX ---- */
    fb_test_reset();
    fb_format_default(&f, base, 16, 16, 16 * 4, 32);
    fb_put_pixel(&f, 0, 0, 0x00112233);
    fb_test_check("fb: fb_format_default 32bpp is the legacy BGRX word",
                  fb_format_valid(&f) && fb_format_is_32bpp_bgrx(&f) &&
                  fb_test_raw(&f, 0, 0) == 0x00112233u);

    /* ---- Invalid descriptors must be rejected, not trusted ---- */
    {
        int ok = 1;
        struct fb_format bad;

        fb_format_init(&bad, base, 16, 16, 16 * 4, 8, FB_PIXEL_BITMASK,
                       0, 0, 0, 0, 0, 0);              /* 8bpp unsupported */
        ok = ok && !fb_format_valid(&bad);

        fb_format_init(&bad, base, 16, 16, 16 * 4, 48, FB_PIXEL_BITMASK,
                       8, 16, 8, 8, 8, 0);             /* 48bpp unsupported */
        ok = ok && !fb_format_valid(&bad);

        fb_format_init(&bad, base, 16, 16, 16 * 4 - 1, 32,
                       FB_PIXEL_BGR_RESERVED, 0, 0, 0, 0, 0, 0);
        ok = ok && !fb_format_valid(&bad);              /* pitch too small */

        fb_format_init(&bad, 0, 16, 16, 16 * 4, 32,
                       FB_PIXEL_BGR_RESERVED, 0, 0, 0, 0, 0, 0);
        ok = ok && !fb_format_valid(&bad);              /* no address */

        fb_format_init(&bad, FB_FORMAT_IDENTITY_LIMIT - 16, 16, 16, 64, 32,
                       FB_PIXEL_BGR_RESERVED, 0, 0, 0, 0, 0, 0);
        ok = ok && !fb_format_valid(&bad);  /* outside the 0..4GiB identity map */

        fb_format_init(&bad, FB_FORMAT_IDENTITY_LIMIT, 16, 16, 64, 32,
                       FB_PIXEL_BGR_RESERVED, 0, 0, 0, 0, 0, 0);
        ok = ok && !fb_format_valid(&bad);  /* 4 GiB is not mapped either */

        fb_format_init(&bad, base, 16, 16, 64, 32, FB_PIXEL_BITMASK,
                       24, 8, 8, 8, 8, 0);             /* channel > 16 bits */
        ok = ok && !fb_format_valid(&bad);

        fb_format_init(&bad, base, 16, 16, 64, 32, FB_PIXEL_BITMASK,
                       8, 30, 8, 8, 8, 0);             /* does not fit in pixel */
        ok = ok && !fb_format_valid(&bad);

        fb_format_init(&bad, base, 16, 16, 16 * 4, 32,
                       FB_PIXEL_BITMASK, 0, 0, 0, 0, 0, 0);
        ok = ok && !fb_format_valid(&bad);              /* all masks zero */

        fb_format_init(&bad, base, 16, 16, 16 * 4, 32,
                       FB_PIXEL_BGR_RESERVED, 0, 0, 0, 0, 0, 0);
        ok = ok && fb_format_valid(&bad);               /* sanity: valid one */
        fb_test_check("fb: invalid descriptors rejected", ok);
    }

    /* ---- The v4.7.9 loader publishes the scanout as a kernel-half VA ---- */
    fb_format_init(&f, FB_FORMAT_KERNEL_VA_BASE + 0x100000u, 16, 16, 64, 32,
                   FB_PIXEL_BGR_RESERVED, 0, 0, 0, 0, 0, 0);
    fb_test_check("fb: loader kernel-VA framebuffer descriptor accepted",
                  fb_format_valid(&f));

    /* BltOnly must be rejected (no linear framebuffer to write). */
    fb_format_init(&f, 0x100000, 16, 16, 16 * 4, 32,
                   FB_PIXEL_BLT_ONLY, 0, 0, 0, 0, 0, 0);
    fb_test_check("fb: BltOnly descriptor rejected", !fb_format_valid(&f));

    if (g_fb_test_fails) {
        log_printf(LOG_LEVEL_ERR, "fb: pixel-format self-test: %d failure(s)\n",
                   g_fb_test_fails);
    }
    return g_fb_test_fails;
}
