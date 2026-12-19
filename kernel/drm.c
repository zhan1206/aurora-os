/*
 * drm.c - Direct Rendering Manager / Kernel Mode Setting
 *
 * Provides framebuffer management, display mode setting, and basic
 * 2D rendering primitives.
 *
 * Uses UEFI GOP framebuffer if available, otherwise falls back to
 * VGA text mode console.
 */
#include "drm.h"
#include "include/gui.h"

/* Implemented in gui_syscall.c: route a compositor event to the window's
 * client queue (no-op for kernel-owned windows). */
void gui_input_push(struct drm_window *win, const struct drm_input_event *ev);
#include "mem.h"
#include "include/log.h"
#include "include/errno.h"
#include "console.h"
#include "mcs_lock.h"   /* FIXED (v4.11.0): P0-8 — compositor lock */
#include <string.h>

/* ================================================================
 * Built-in font: 8x16 bitmap font (ASCII 32-126 subset)
 *
 * FIXED (v4.5.1): P4-FONT-ATTRIBUTION — data-source note: the glyph
 * bitmaps below are the classic IBM-compatible 8x16 VGA font (public
 * domain bitmap DATA, not code); all drawing logic (drm_fb_draw_char /
 * drm_fb_draw_text) is self-written.  Public-domain font data is within
 * the project's external-data whitelist (docs/self_development_audit.md
 * §4.4).
 *
 * Each glyph is 16 bytes (8 pixels wide, 16 pixels tall).
 * Bit 7 of each byte = leftmost pixel.
 * ================================================================ */
static const unsigned char font_data[][16] = {
    /* 32 ' ' */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 33 '!' */ {0x00,0x00,0x18,0x3C,0x3C,0x3C,0x18,0x18,0x18,0x00,0x18,0x18,0x00,0x00,0x00,0x00},
    /* 34 '"' */ {0x00,0x66,0x66,0x66,0x24,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 35 '#' */ {0x00,0x00,0x00,0x6C,0x6C,0xFE,0x6C,0x6C,0x6C,0xFE,0x6C,0x6C,0x00,0x00,0x00,0x00},
    /* 36 '$' */ {0x18,0x18,0x7C,0xC6,0xC2,0xC0,0x7C,0x06,0x86,0xC6,0x7C,0x18,0x18,0x00,0x00,0x00},
    /* 37 '%' */ {0x00,0x00,0x00,0x00,0xC2,0xC6,0x0C,0x18,0x30,0x60,0xC6,0x86,0x00,0x00,0x00,0x00},
    /* 38 '&' */ {0x00,0x00,0x38,0x6C,0x6C,0x38,0x76,0xDC,0xCC,0xCC,0xCC,0x76,0x00,0x00,0x00,0x00},
    /* 39 ''' */ {0x00,0x30,0x30,0x30,0x60,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 40 '(' */ {0x00,0x00,0x0C,0x18,0x30,0x30,0x30,0x30,0x30,0x30,0x18,0x0C,0x00,0x00,0x00,0x00},
    /* 41 ')' */ {0x00,0x00,0x30,0x18,0x0C,0x0C,0x0C,0x0C,0x0C,0x0C,0x18,0x30,0x00,0x00,0x00,0x00},
    /* 42 '*' */ {0x00,0x00,0x00,0x00,0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 43 '+' */ {0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x7E,0x18,0x18,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 44 ',' */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x18,0x30,0x00,0x00,0x00},
    /* 45 '-' */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFE,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 46 '.' */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x00,0x00,0x00,0x00},
    /* 47 '/' */ {0x00,0x00,0x00,0x00,0x02,0x06,0x0C,0x18,0x30,0x60,0xC0,0x80,0x00,0x00,0x00,0x00},
    /* 48 '0' */ {0x00,0x00,0x38,0x6C,0xC6,0xC6,0xD6,0xD6,0xC6,0xC6,0x6C,0x38,0x00,0x00,0x00,0x00},
    /* 49 '1' */ {0x00,0x00,0x18,0x38,0x78,0x18,0x18,0x18,0x18,0x18,0x18,0x7E,0x00,0x00,0x00,0x00},
    /* 50 '2' */ {0x00,0x00,0x7C,0xC6,0x06,0x0C,0x18,0x30,0x60,0xC0,0xC6,0xFE,0x00,0x00,0x00,0x00},
    /* 51 '3' */ {0x00,0x00,0x7C,0xC6,0x06,0x06,0x3C,0x06,0x06,0x06,0xC6,0x7C,0x00,0x00,0x00,0x00},
    /* 52 '4' */ {0x00,0x00,0x0C,0x1C,0x3C,0x6C,0xCC,0xFE,0x0C,0x0C,0x0C,0x1E,0x00,0x00,0x00,0x00},
    /* 53 '5' */ {0x00,0x00,0xFE,0xC0,0xC0,0xC0,0xFC,0x06,0x06,0x06,0xC6,0x7C,0x00,0x00,0x00,0x00},
    /* 54 '6' */ {0x00,0x00,0x38,0x60,0xC0,0xC0,0xFC,0xC6,0xC6,0xC6,0xC6,0x7C,0x00,0x00,0x00,0x00},
    /* 55 '7' */ {0x00,0x00,0xFE,0xC6,0x06,0x06,0x0C,0x18,0x30,0x30,0x30,0x30,0x00,0x00,0x00,0x00},
    /* 56 '8' */ {0x00,0x00,0x7C,0xC6,0xC6,0xC6,0x7C,0xC6,0xC6,0xC6,0xC6,0x7C,0x00,0x00,0x00,0x00},
    /* 57 '9' */ {0x00,0x00,0x7C,0xC6,0xC6,0xC6,0x7E,0x06,0x06,0x06,0x0C,0x78,0x00,0x00,0x00,0x00},
    /* 58 ':' */ {0x00,0x00,0x00,0x00,0x18,0x18,0x00,0x00,0x00,0x18,0x18,0x00,0x00,0x00,0x00,0x00},
    /* 59 ';' */ {0x00,0x00,0x00,0x00,0x18,0x18,0x00,0x00,0x00,0x18,0x18,0x30,0x00,0x00,0x00,0x00},
    /* 60 '<' */ {0x00,0x00,0x00,0x06,0x0C,0x18,0x30,0x60,0x30,0x18,0x0C,0x06,0x00,0x00,0x00,0x00},
    /* 61 '=' */ {0x00,0x00,0x00,0x00,0x00,0xFE,0x00,0x00,0xFE,0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 62 '>' */ {0x00,0x00,0x00,0x60,0x30,0x18,0x0C,0x06,0x0C,0x18,0x30,0x60,0x00,0x00,0x00,0x00},
    /* 63 '?' */ {0x00,0x00,0x7C,0xC6,0xC6,0x0C,0x18,0x18,0x18,0x00,0x18,0x18,0x00,0x00,0x00,0x00},
    /* 64 '@' */ {0x00,0x00,0x00,0x7C,0xC6,0xC6,0xDE,0xDE,0xDE,0xDC,0xC0,0x7C,0x00,0x00,0x00,0x00},
    /* 65 'A' */ {0x00,0x00,0x10,0x38,0x6C,0xC6,0xC6,0xFE,0xC6,0xC6,0xC6,0xC6,0x00,0x00,0x00,0x00},
    /* 66 'B' */ {0x00,0x00,0xFC,0x66,0x66,0x66,0x7C,0x66,0x66,0x66,0x66,0xFC,0x00,0x00,0x00,0x00},
    /* 67 'C' */ {0x00,0x00,0x3C,0x66,0xC2,0xC0,0xC0,0xC0,0xC0,0xC2,0x66,0x3C,0x00,0x00,0x00,0x00},
    /* 68 'D' */ {0x00,0x00,0xF8,0x6C,0x66,0x66,0x66,0x66,0x66,0x66,0x6C,0xF8,0x00,0x00,0x00,0x00},
    /* 69 'E' */ {0x00,0x00,0xFE,0x66,0x62,0x68,0x78,0x68,0x60,0x62,0x66,0xFE,0x00,0x00,0x00,0x00},
    /* 70 'F' */ {0x00,0x00,0xFE,0x66,0x62,0x68,0x78,0x68,0x60,0x60,0x60,0xF0,0x00,0x00,0x00,0x00},
    /* 71 'G' */ {0x00,0x00,0x3C,0x66,0xC2,0xC0,0xC0,0xDE,0xC6,0xC6,0x66,0x3A,0x00,0x00,0x00,0x00},
    /* 72 'H' */ {0x00,0x00,0xC6,0xC6,0xC6,0xC6,0xFE,0xC6,0xC6,0xC6,0xC6,0xC6,0x00,0x00,0x00,0x00},
    /* 73 'I' */ {0x00,0x00,0x3C,0x18,0x18,0x18,0x18,0x18,0x18,0x18,0x18,0x3C,0x00,0x00,0x00,0x00},
    /* 74 'J' */ {0x00,0x00,0x1E,0x0C,0x0C,0x0C,0x0C,0x0C,0xCC,0xCC,0xCC,0x78,0x00,0x00,0x00,0x00},
    /* 75 'K' */ {0x00,0x00,0xE6,0x66,0x6C,0x6C,0x78,0x78,0x6C,0x66,0x66,0xE6,0x00,0x00,0x00,0x00},
    /* 76 'L' */ {0x00,0x00,0xF0,0x60,0x60,0x60,0x60,0x60,0x60,0x62,0x66,0xFE,0x00,0x00,0x00,0x00},
    /* 77 'M' */ {0x00,0x00,0xC6,0xEE,0xFE,0xFE,0xD6,0xC6,0xC6,0xC6,0xC6,0xC6,0x00,0x00,0x00,0x00},
    /* 78 'N' */ {0x00,0x00,0xC6,0xE6,0xF6,0xFE,0xDE,0xCE,0xC6,0xC6,0xC6,0xC6,0x00,0x00,0x00,0x00},
    /* 79 'O' */ {0x00,0x00,0x38,0x6C,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0x6C,0x38,0x00,0x00,0x00,0x00},
    /* 80 'P' */ {0x00,0x00,0xFC,0x66,0x66,0x66,0x7C,0x60,0x60,0x60,0x60,0xF0,0x00,0x00,0x00,0x00},
    /* 81 'Q' */ {0x00,0x00,0x38,0x6C,0xC6,0xC6,0xC6,0xC6,0xC6,0xD6,0xDE,0x7C,0x0C,0x0E,0x00,0x00},
    /* 82 'R' */ {0x00,0x00,0xFC,0x66,0x66,0x66,0x7C,0x6C,0x66,0x66,0x66,0xE6,0x00,0x00,0x00,0x00},
    /* 83 'S' */ {0x00,0x00,0x7C,0xC6,0xC6,0x60,0x38,0x0C,0x06,0xC6,0xC6,0x7C,0x00,0x00,0x00,0x00},
    /* 84 'T' */ {0x00,0x00,0xFF,0xDB,0x99,0x18,0x18,0x18,0x18,0x18,0x18,0x3C,0x00,0x00,0x00,0x00},
    /* 85 'U' */ {0x00,0x00,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00,0x00,0x00,0x00},
    /* 86 'V' */ {0x00,0x00,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0x6C,0x38,0x10,0x00,0x00,0x00,0x00},
    /* 87 'W' */ {0x00,0x00,0xC6,0xC6,0xC6,0xC6,0xD6,0xD6,0xD6,0xFE,0xEE,0x6C,0x00,0x00,0x00,0x00},
    /* 88 'X' */ {0x00,0x00,0xC6,0xC6,0x6C,0x38,0x38,0x38,0x6C,0xC6,0xC6,0xC6,0x00,0x00,0x00,0x00},
    /* 89 'Y' */ {0x00,0x00,0x66,0x66,0x66,0x66,0x3C,0x18,0x18,0x18,0x18,0x3C,0x00,0x00,0x00,0x00},
    /* 90 'Z' */ {0x00,0x00,0xFE,0xC6,0x86,0x0C,0x18,0x30,0x60,0xC2,0xC6,0xFE,0x00,0x00,0x00,0x00},
    /* 91 '[' */ {0x00,0x00,0x3C,0x30,0x30,0x30,0x30,0x30,0x30,0x30,0x30,0x3C,0x00,0x00,0x00,0x00},
    /* 92 '\' */ {0x00,0x00,0x00,0x80,0xC0,0xE0,0x70,0x38,0x1C,0x0E,0x06,0x02,0x00,0x00,0x00,0x00},
    /* 93 ']' */ {0x00,0x00,0x3C,0x0C,0x0C,0x0C,0x0C,0x0C,0x0C,0x0C,0x0C,0x3C,0x00,0x00,0x00,0x00},
    /* 94 '^' */ {0x10,0x38,0x6C,0xC6,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 95 '_' */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFF,0x00,0x00},
    /* 96 '`' */ {0x00,0x30,0x30,0x18,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 97 'a' */ {0x00,0x00,0x00,0x00,0x00,0x78,0x0C,0x7C,0xCC,0xCC,0xCC,0x76,0x00,0x00,0x00,0x00},
    /* 98 'b' */ {0x00,0x00,0xE0,0x60,0x60,0x78,0x6C,0x66,0x66,0x66,0x66,0x7C,0x00,0x00,0x00,0x00},
    /* 99 'c' */ {0x00,0x00,0x00,0x00,0x00,0x7C,0xC6,0xC0,0xC0,0xC0,0xC6,0x7C,0x00,0x00,0x00,0x00},
    /* 100 'd' */ {0x00,0x00,0x1C,0x0C,0x0C,0x3C,0x6C,0xCC,0xCC,0xCC,0xCC,0x76,0x00,0x00,0x00,0x00},
    /* 101 'e' */ {0x00,0x00,0x00,0x00,0x00,0x7C,0xC6,0xFE,0xC0,0xC0,0xC6,0x7C,0x00,0x00,0x00,0x00},
    /* 102 'f' */ {0x00,0x00,0x1C,0x36,0x32,0x30,0x78,0x30,0x30,0x30,0x30,0x78,0x00,0x00,0x00,0x00},
    /* 103 'g' */ {0x00,0x00,0x00,0x00,0x00,0x76,0xCC,0xCC,0xCC,0xCC,0xCC,0x7C,0x0C,0xCC,0x78,0x00},
    /* 104 'h' */ {0x00,0x00,0xE0,0x60,0x60,0x6C,0x76,0x66,0x66,0x66,0x66,0xE6,0x00,0x00,0x00,0x00},
    /* 105 'i' */ {0x00,0x00,0x18,0x18,0x00,0x38,0x18,0x18,0x18,0x18,0x18,0x3C,0x00,0x00,0x00,0x00},
    /* 106 'j' */ {0x00,0x00,0x06,0x06,0x00,0x0E,0x06,0x06,0x06,0x06,0x06,0x06,0x66,0x66,0x3C,0x00},
    /* 107 'k' */ {0x00,0x00,0xE0,0x60,0x60,0x66,0x6C,0x78,0x78,0x6C,0x66,0xE6,0x00,0x00,0x00,0x00},
    /* 108 'l' */ {0x00,0x00,0x38,0x18,0x18,0x18,0x18,0x18,0x18,0x18,0x18,0x3C,0x00,0x00,0x00,0x00},
    /* 109 'm' */ {0x00,0x00,0x00,0x00,0x00,0xEC,0xFE,0xD6,0xD6,0xD6,0xD6,0xC6,0x00,0x00,0x00,0x00},
    /* 110 'n' */ {0x00,0x00,0x00,0x00,0x00,0xDC,0x66,0x66,0x66,0x66,0x66,0x66,0x00,0x00,0x00,0x00},
    /* 111 'o' */ {0x00,0x00,0x00,0x00,0x00,0x7C,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00,0x00,0x00,0x00},
    /* 112 'p' */ {0x00,0x00,0x00,0x00,0x00,0xDC,0x66,0x66,0x66,0x66,0x66,0x7C,0x60,0x60,0xF0,0x00},
    /* 113 'q' */ {0x00,0x00,0x00,0x00,0x00,0x76,0xCC,0xCC,0xCC,0xCC,0xCC,0x7C,0x0C,0x0C,0x1E,0x00},
    /* 114 'r' */ {0x00,0x00,0x00,0x00,0x00,0xDC,0x76,0x66,0x60,0x60,0x60,0xF0,0x00,0x00,0x00,0x00},
    /* 115 's' */ {0x00,0x00,0x00,0x00,0x00,0x7C,0xC6,0x60,0x38,0x0C,0xC6,0x7C,0x00,0x00,0x00,0x00},
    /* 116 't' */ {0x00,0x00,0x10,0x30,0x30,0xFC,0x30,0x30,0x30,0x30,0x36,0x1C,0x00,0x00,0x00,0x00},
    /* 117 'u' */ {0x00,0x00,0x00,0x00,0x00,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0x76,0x00,0x00,0x00,0x00},
    /* 118 'v' */ {0x00,0x00,0x00,0x00,0x00,0x66,0x66,0x66,0x66,0x66,0x3C,0x18,0x00,0x00,0x00,0x00},
    /* 119 'w' */ {0x00,0x00,0x00,0x00,0x00,0xC6,0xC6,0xD6,0xD6,0xD6,0xFE,0x6C,0x00,0x00,0x00,0x00},
    /* 120 'x' */ {0x00,0x00,0x00,0x00,0x00,0xC6,0x6C,0x38,0x38,0x38,0x6C,0xC6,0x00,0x00,0x00,0x00},
    /* 121 'y' */ {0x00,0x00,0x00,0x00,0x00,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0x7E,0x06,0x0C,0xF8,0x00},
    /* 122 'z' */ {0x00,0x00,0x00,0x00,0x00,0xFE,0xCC,0x18,0x30,0x60,0xC6,0xFE,0x00,0x00,0x00,0x00},
    /* 123 '{' */ {0x00,0x00,0x0E,0x18,0x18,0x18,0x70,0x18,0x18,0x18,0x18,0x0E,0x00,0x00,0x00,0x00},
    /* 124 '|' */ {0x00,0x00,0x18,0x18,0x18,0x18,0x00,0x18,0x18,0x18,0x18,0x18,0x00,0x00,0x00,0x00},
    /* 125 '}' */ {0x00,0x00,0x70,0x18,0x18,0x18,0x0E,0x18,0x18,0x18,0x18,0x70,0x00,0x00,0x00,0x00},
    /* 126 '~' */ {0x00,0x00,0x76,0xDC,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00},
};

/* ================================================================
 * Global DRM device
 * ================================================================ */
static struct drm_device drm_dev;
static int drm_initialized = 0;

/* ================================================================
 * Internal helpers
 * ================================================================ */

/* Get a framebuffer by ID */
static struct drm_framebuffer *drm_get_fb(int fb_id) {
    for (int i = 0; i < drm_dev.num_fbs; i++) {
        if (drm_dev.framebuffers[i].fb_id == (uint32_t)fb_id &&
            drm_dev.framebuffers[i].buffer) {
            return &drm_dev.framebuffers[i];
        }
    }
    return NULL;
}

/*
 * Describe a DRM framebuffer for the generic pixel-format layer.
 *
 * FIXED (v4.7.9): framebuffer 1 is the GOP scanout, so it must be described
 * with the REAL hardware layout (bpp / channel masks / pitch from the
 * loader).  Kernel-created framebuffers keep the fixed internal conventions
 * documented in fb_format.h (32bpp BGRX words, 24bpp BGR, 16bpp RGB565), so
 * client code does not have to care about the hardware mode.
 */
static void drm_fb_format(const struct drm_framebuffer *fb, struct fb_format *out) {
    if (!fb || !out || !fb->buffer) return;
    if (drm_dev.gop_available && fb->buffer == drm_dev.gop_fb) {
        *out = drm_dev.gop_fmt;
        return;
    }
    fb_format_default(out, (uint64_t)(uintptr_t)fb->buffer,
                      fb->width, fb->height, fb->pitch, fb->bpp);
}

/* Set a pixel in a framebuffer, honouring its real pixel layout. */
static void drm_fb_set_pixel(struct drm_framebuffer *fb, int x, int y, uint32_t color) {
    if (!fb || !fb->buffer) return;
    /* FIXED (v4.3.0): NEW-20 DRM-PIXEL — bounds check prevents OOB
     * framebuffer access from malformed coordinates. */
    if (x < 0 || y < 0 || (uint32_t)x >= fb->width || (uint32_t)y >= fb->height) return;

    /* FIXED (v4.7.9): the old code wrote a raw uint32 for 32bpp and fixed
     * B,G,R bytes for 24bpp regardless of the GOP channel order: a BitMask
     * RGB mode or a 16bpp screen got wrong colors, and the GOP framebuffer
     * itself (24bpp on many real machines) was only ever written as 32bpp.
     * Packing through the descriptor fixes both. */
    struct fb_format fmt;
    drm_fb_format(fb, &fmt);
    fb_put_pixel(&fmt, (uint32_t)x, (uint32_t)y, color);
}

/* ================================================================
 * drm_init: Initialize the DRM subsystem
 * ================================================================ */
void drm_init(void) {
    if (drm_initialized) return;

    memset(&drm_dev, 0, sizeof(drm_dev));

    /* Create a default connector */
    drm_dev.connectors[0].connector_id = 1;
    drm_dev.connectors[0].connector_type = DRM_MODE_CONNECTOR_BuiltIn;
    drm_dev.connectors[0].connected = 0;
    drm_dev.connectors[0].num_modes = 0;
    drm_dev.connectors[0].preferred_mode = NULL;
    drm_dev.num_connectors = 1;

    /* Create a default CRTC */
    drm_dev.crtcs[0].crtc_id = 1;
    drm_dev.crtcs[0].framebuffer = NULL;
    drm_dev.crtcs[0].mode = NULL;
    drm_dev.crtcs[0].x = 0;
    drm_dev.crtcs[0].y = 0;
    drm_dev.crtcs[0].active = 0;
    drm_dev.num_crtcs = 1;

    drm_initialized = 1;
    log_printf(LOG_LEVEL_INFO, "drm: subsystem initialized\n");
}

/* ================================================================
 * drm_init_gop: Initialize DRM with UEFI GOP framebuffer
 *
 * FIXED (v4.7.9): takes the full pixel-format descriptor (bpp, channel
 * masks, pitch) from the loader instead of assuming 32bpp BGRA, so a real
 * machine booting GOP in 24bpp is described correctly.
 * ================================================================ */
void drm_init_gop(const struct fb_format *fmt_desc) {
    if (!fmt_desc) return;
    if (!drm_initialized) drm_init();

    /*
     * FIXED (v4.7.9): never advertise a scanout the pixel-format layer cannot
     * draw.  blt-only modes, an unsupported bpp or a framebuffer outside the
     * loader's 0..4 GiB identity map would fault (or be drawn with a guessed
     * layout) on the first present; DRM stays disabled instead and the
     * console independently falls back to serial/VGA.
     */
    drm_dev.gop_fmt = *fmt_desc;
    if (!fb_format_valid(&drm_dev.gop_fmt)) {
        log_printf(LOG_LEVEL_WARN,
                   "drm: unsupported GOP pixel format (addr=0x%llx %ux%u %ubpp fmt=%u); DRM disabled\n",
                   (unsigned long long)fmt_desc->addr,
                   (unsigned)fmt_desc->width, (unsigned)fmt_desc->height,
                   (unsigned)fmt_desc->bpp, (unsigned)fmt_desc->pixel_format);
        return;
    }

    void *fb_addr = (void *)(uintptr_t)fmt_desc->addr;
    uint32_t width = fmt_desc->width;
    uint32_t height = fmt_desc->height;
    uint32_t pitch = fmt_desc->pitch;
    uint32_t bpp = fmt_desc->bpp;

    drm_dev.gop_fb = fb_addr;
    drm_dev.gop_width = width;
    drm_dev.gop_height = height;
    drm_dev.gop_pitch = pitch;
    drm_dev.gop_bpp = bpp;
    drm_dev.gop_fmt = *fmt_desc;
    drm_dev.gop_available = 1;

    /* Create a framebuffer pointing to the GOP framebuffer */
    if (drm_dev.num_fbs < DRM_MAX_FBS) {
        struct drm_framebuffer *fb = &drm_dev.framebuffers[drm_dev.num_fbs];
        fb->fb_id = (uint32_t)(drm_dev.num_fbs + 1);
        fb->width = width;
        fb->height = height;
        fb->pitch = pitch;
        fb->bpp = bpp;
        fb->buffer = fb_addr;
        fb->size = (size_t)pitch * height;
        fb->refcount = 1;
        drm_dev.num_fbs++;
    }

    /*
     * FIXED (v4.7.9): the old double-buffer staging buffer (a second full
     * resolution copy, e.g. 4 MiB at 1280x800) is gone.  drm_fb_present() now
     * converts/writes the scanout in one pass and the compositor owns its own
     * GOP-layout back buffer, so this allocation only wasted RAM — at
     * 1280x800 the kernel log showed alloc_pages(order=10) failures for both
     * this buffer and the compositor one, which disabled the GUI entirely.
     */
    drm_dev.back_buffer = NULL;
    drm_dev.using_double_buf = 0;

    /* Set up the connector with the GOP display mode */
    drm_dev.connectors[0].connected = DRM_MODE_CONNECTED;
    drm_dev.connectors[0].num_modes = 1;
    drm_dev.connectors[0].modes[0].hdisplay = (uint16_t)width;
    drm_dev.connectors[0].modes[0].vdisplay = (uint16_t)height;
    drm_dev.connectors[0].modes[0].htotal = (uint16_t)(width + 40);
    drm_dev.connectors[0].modes[0].hsync_start = (uint16_t)width;
    drm_dev.connectors[0].modes[0].hsync_end = (uint16_t)(width + 8);
    drm_dev.connectors[0].modes[0].vtotal = (uint16_t)(height + 10);
    drm_dev.connectors[0].modes[0].vsync_start = (uint16_t)height;
    drm_dev.connectors[0].modes[0].vsync_end = (uint16_t)(height + 2);
    drm_dev.connectors[0].modes[0].clock = width * height * 60 / 1000;
    drm_dev.connectors[0].modes[0].flags = 0;
    /* Set mode name */
    {
        int i = 0;
        char *n = drm_dev.connectors[0].modes[0].name;
        n[i++] = '0' + (char)(width / 1000);
        width %= 1000;
        n[i++] = '0' + (char)(width / 100);
        width %= 100;
        n[i++] = '0' + (char)(width / 10);
        n[i++] = '0' + (char)(width % 10);
        n[i++] = 'x';
        n[i++] = '0' + (char)(height / 1000);
        height %= 1000;
        n[i++] = '0' + (char)(height / 100);
        height %= 100;
        n[i++] = '0' + (char)(height / 10);
        n[i++] = '0' + (char)(height % 10);
        /* Copy remaining chars */
        const char *suffix = "@60";
        for (int j = 0; suffix[j] && i < 31; j++) n[i++] = suffix[j];
        n[i] = '\0';
    }
    drm_dev.connectors[0].preferred_mode = &drm_dev.connectors[0].modes[0];

    /* Activate the CRTC with the GOP framebuffer */
    drm_dev.crtcs[0].framebuffer = drm_get_fb(1);
    drm_dev.crtcs[0].mode = &drm_dev.connectors[0].modes[0];
    drm_dev.crtcs[0].active = 1;

    log_printf(LOG_LEVEL_INFO, "drm: GOP framebuffer %ux%u %ubpp initialized\n",
               drm_dev.gop_width, drm_dev.gop_height, drm_dev.gop_bpp);
}

/* ================================================================
 * drm_fb_create: Create a new framebuffer
 * ================================================================ */
int drm_fb_create(uint32_t width, uint32_t height, uint32_t bpp) {
    if (!drm_initialized) return -ENODEV;
    if (drm_dev.num_fbs >= DRM_MAX_FBS) {
        /*
         * FIXED (v4.11.0): P2-49 — a destroyed framebuffer now releases its
         * slot (fb_id = 0), so a full table is not necessarily a failure:
         * look for a recycled hole before reporting ENOSPC.  num_fbs stays
         * the high-water mark so drm_get_fb()/mode-set keeps its bound.
         */
        int hole = -1;
        for (int i = 0; i < drm_dev.num_fbs; i++) {
            if (drm_dev.framebuffers[i].fb_id == 0) { hole = i; break; }
        }
        if (hole < 0) return -ENOSPC;
    }
    if (width == 0 || height == 0) return -EINVAL;
    /* FIXED (v4.6.0): RPT-§12.2 — only the pixel formats the drawing code
     * actually supports, and no 32-bit size/pitch overflow. */
    if (bpp != 16 && bpp != 24 && bpp != 32) return -EINVAL;
    if (width > 16384 || height > 16384) return -EINVAL;

    uint32_t pitch = width * (bpp / 8);
    if (pitch / (bpp / 8) != width) return -EINVAL;
    size_t size = (size_t)pitch * (size_t)height;
    if (size / (size_t)pitch != (size_t)height) return -EINVAL;

    void *buf = kmalloc(size);
    if (!buf) return -ENOMEM;
    memset(buf, 0, size);

    /*
     * FIXED (v4.11.0): P2-49 — reuse the first empty slot (fb_id == 0)
     * instead of always appending at num_fbs.  The old code only cleared
     * fields in drm_fb_destroy(), so num_fbs kept growing and the 9th
     * create/destroy cycle returned -ENOSPC forever.
     */
    int idx = -1;
    for (int i = 0; i < drm_dev.num_fbs; i++) {
        if (drm_dev.framebuffers[i].fb_id == 0) { idx = i; break; }
    }
    if (idx < 0) idx = drm_dev.num_fbs++;
    struct drm_framebuffer *fb = &drm_dev.framebuffers[idx];
    fb->fb_id = (uint32_t)(idx + 1);
    fb->width = width;
    fb->height = height;
    fb->pitch = pitch;
    fb->bpp = bpp;
    fb->buffer = buf;
    fb->size = size;
    fb->refcount = 1;

    log_printf(LOG_LEVEL_INFO, "drm: fb%d created (%ux%u %ubpp)\n",
               fb->fb_id, width, height, bpp);

    return (int)fb->fb_id;
}

/* ================================================================
 * drm_fb_destroy: Destroy a framebuffer
 * ================================================================ */
int drm_fb_destroy(int fb_id) {
    struct drm_framebuffer *fb = drm_get_fb(fb_id);
    if (!fb) return -EINVAL;
    int destroyed_id = (int)fb->fb_id;

    /*
     * FIXED (v4.6.0): RPT-§12.2 — first detach the framebuffer from every
     * CRTC that still scans it out.  The old code freed the pixel buffer
     * and left crtcs[].framebuffer pointing at it, so the next
     * drm_fb_present()/mode set used freed memory.
     */
    for (int i = 0; i < drm_dev.num_crtcs; i++) {
        if (drm_dev.crtcs[i].framebuffer == fb) {
            drm_dev.crtcs[i].framebuffer = NULL;
            drm_dev.crtcs[i].active = 0;
        }
    }

    /* Don't free the GOP framebuffer */
    if (fb->buffer != drm_dev.gop_fb && fb->buffer) {
        kfree(fb->buffer);
    }
    /*
     * FIXED (v4.11.0): P2-49 — clear the slot completely, including fb_id.
     * fb_id == 0 is the "free slot" marker drm_fb_create()/drm_get_fb() key
     * on, so the slot is genuinely recycled instead of the table only ever
     * growing towards DRM_MAX_FBS.
     */
    fb->buffer = NULL;
    fb->refcount = 0;
    fb->fb_id = 0;
    fb->width = 0;
    fb->height = 0;
    fb->pitch = 0;
    fb->bpp = 0;
    fb->size = 0;

    log_printf(LOG_LEVEL_INFO, "drm: fb%d destroyed (slot recycled)\n",
               destroyed_id);
    return 0;
}

/* ================================================================
 * drm_fb_fill_rect: Fill a rectangle with a solid color
 * ================================================================ */
void drm_fb_fill_rect(int fb_id, int x, int y, int w, int h, uint32_t color) {
    struct drm_framebuffer *fb = drm_get_fb(fb_id);
    if (!fb || !fb->buffer || w <= 0 || h <= 0) return;

    /*
     * Clamp to framebuffer bounds using 64-bit math.
     * FIXED (v4.6.0): RPT-§12.2 — `x + w` overflowed int for extreme
     * coordinates, which let the clamp pass and the loop write out of
     * bounds.  Filling a fully off-screen rectangle is a no-op.
     */
    int64_t x0 = x, y0 = y, w0 = w, h0 = h;
    if (x0 < 0) { w0 += x0; x0 = 0; }
    if (y0 < 0) { h0 += y0; y0 = 0; }
    if (w0 <= 0 || h0 <= 0) return;
    if (x0 >= (int64_t)fb->width || y0 >= (int64_t)fb->height) return;
    if (x0 + w0 > (int64_t)fb->width)  w0 = (int64_t)fb->width  - x0;
    if (y0 + h0 > (int64_t)fb->height) h0 = (int64_t)fb->height - y0;
    if (w0 <= 0 || h0 <= 0) return;

    /*
     * FIXED (v4.7.9): fill through the generic layer so the GOP framebuffer
     * is written in its real layout (24bpp/16bpp/BitMask included) instead of
     * the old raw-uint32 loop that sheared rows on a non-32bpp scanout.
     */
    struct fb_format fmt;
    drm_fb_format(fb, &fmt);
    fb_fill_rect(&fmt, (uint32_t)x0, (uint32_t)y0,
                 (uint32_t)w0, (uint32_t)h0, color);
}

/* ================================================================
 * drm_fb_draw_char: Draw a single character using the built-in font
 * ================================================================ */
void drm_fb_draw_char(int fb_id, int x, int y, char c, uint32_t fg, uint32_t bg) {
    struct drm_framebuffer *fb = drm_get_fb(fb_id);
    if (!fb) return;

    /* Bounds check */
    if (x < 0 || y < 0 ||
        x + DRM_FONT_WIDTH > (int)fb->width ||
        y + DRM_FONT_HEIGHT > (int)fb->height) {
        return;
    }

    int glyph_index = (unsigned char)c;
    /* FIXED (v4.3.0): NEW-21 DRM-FONT — bounds check character against
     * font_data array size to prevent OOB access. */
    if (glyph_index < 32 || glyph_index > 126) {
        glyph_index = 32;  /* default to space */
    }
    glyph_index -= 32;  /* font_data starts at ASCII 32 */

    const unsigned char *glyph = font_data[glyph_index];

    for (int row = 0; row < DRM_FONT_HEIGHT; row++) {
        for (int col = 0; col < DRM_FONT_WIDTH; col++) {
            int bit = (glyph[row] >> (7 - col)) & 1;
            drm_fb_set_pixel(fb, x + col, y + row, bit ? fg : bg);
        }
    }
}

/* ================================================================
 * drm_fb_draw_text: Draw a string using the built-in font
 * ================================================================ */
void drm_fb_draw_text(int fb_id, int x, int y, const char *text,
                      uint32_t fg, uint32_t bg) {
    if (!text) return;
    int cx = x;
    for (int i = 0; text[i]; i++) {
        if (text[i] == '\n') {
            cx = x;
            y += DRM_FONT_HEIGHT;
            continue;
        }
        drm_fb_draw_char(fb_id, cx, y, text[i], fg, bg);
        cx += DRM_FONT_WIDTH;
    }
}

/* ================================================================
 * L3: draw text into a raw 32bpp client buffer
 *
 * Window buffers are plain memory (BGRX words, pitch = width * 4); the DRM
 * framebuffer helpers above go through fb_format and a framebuffer id, which
 * a client window does not have.  This is the same 8x16 glyph data, clipped
 * to the client area.
 * ================================================================ */
void drm_buf_draw_text(void *fb, int pitch, int width, int height,
                       int x, int y, const char *text, uint32_t fg,
                       uint32_t bg) {
    if (!fb || !text) return;
    uint8_t *base = (uint8_t *)fb;
    int cx = x;

    for (const char *p = text; *p; p++) {
        if (*p == '\n') { cx = x; y += DRM_FONT_HEIGHT; continue; }
        if (*p == '\r') continue;

        int gi = (unsigned char)*p;
        if (gi < 32 || gi > 126) gi = 32;
        gi -= 32;
        const unsigned char *glyph = font_data[gi];

        for (int row = 0; row < DRM_FONT_HEIGHT; row++) {
            int py = y + row;
            if (py < 0 || py >= height) continue;
            uint32_t *line = (uint32_t *)(base + (size_t)py * (size_t)pitch);
            for (int col = 0; col < DRM_FONT_WIDTH; col++) {
                int px = cx + col;
                if (px < 0 || px >= width) continue;
                int bit = (glyph[row] >> (7 - col)) & 1;
                line[px] = bit ? fg : bg;
            }
        }
        cx += DRM_FONT_WIDTH;
    }
}

/* ================================================================
 * drm_fb_present: Present a framebuffer (double-buffer flip)
 * ================================================================ */
void drm_fb_present(int fb_id) {
    struct drm_framebuffer *fb = drm_get_fb(fb_id);
    if (!fb || !fb->buffer) return;
    if (!drm_dev.gop_available || !drm_dev.gop_fb) return;

    /* The GOP framebuffer is the scanout itself: nothing to copy. */
    if (fb->buffer == drm_dev.gop_fb) return;

    /*
     * FIXED (v4.7.9): present through the pixel-format layer.  The old code
     * raw-memcpy'd fb->size bytes into the GOP framebuffer, which is only
     * correct when both sides share the very same 32bpp layout AND pitch: a
     * client framebuffer presented on a 24bpp GOP screen sheared every row,
     * and a wider client framebuffer copied a pitch-mismatched image.
     *
     * fb_blit() clips the visible top-left rectangle against both surfaces and
     * keeps the legacy row-memcpy fast path when both sides are 32bpp BGRX, so
     * a 32bpp GOP screen behaves exactly as before.
     */
    struct fb_format src;
    drm_fb_format(fb, &src);
    fb_blit(&drm_dev.gop_fmt, 0, 0, &src, 0, 0, fb->width, fb->height);
}

/* ================================================================
 * drm_mode_set: Set the display mode on a CRTC
 * ================================================================ */
int drm_mode_set(int crtc_id, int fb_id, struct drm_mode *mode) {
    if (crtc_id < 1 || crtc_id > drm_dev.num_crtcs) return -EINVAL;

    struct drm_crtc *crtc = &drm_dev.crtcs[crtc_id - 1];
    struct drm_framebuffer *fb = drm_get_fb(fb_id);

    if (!fb) return -EINVAL;

    crtc->framebuffer = fb;
    if (mode) crtc->mode = mode;
    crtc->active = 1;

    return 0;
}

/* ================================================================
 * drm_connector_detect: Detect connected displays
 * ================================================================ */
int drm_connector_detect(void) {
    if (!drm_initialized) return 0;

    int connected = 0;
    for (int i = 0; i < drm_dev.num_connectors; i++) {
        if (drm_dev.connectors[i].connected == DRM_MODE_CONNECTED) {
            connected++;
        }
    }

    /* If GOP is available, ensure the connector is marked as connected */
    if (drm_dev.gop_available && connected == 0) {
        drm_dev.connectors[0].connected = DRM_MODE_CONNECTED;
        connected = 1;
    }

    return connected;
}

/* ================================================================
 * drm_get_device: Get the DRM device for direct access
 * ================================================================ */
struct drm_device *drm_get_device(void) {
    return &drm_dev;
}

/* ================================================================
 * drm_clear_screen: Clear the entire screen
 * ================================================================ */
void drm_clear_screen(uint32_t color) {
    if (!drm_initialized) return;

    struct drm_framebuffer *fb = drm_get_fb(1);
    if (fb) {
        drm_fb_fill_rect(1, 0, 0, (int)fb->width, (int)fb->height, color);
        drm_fb_present(1);
    }
}

/* ================================================================
 * GUI (v4.2.6) — Color palette (Catppuccin Mocha inspired)
 * ================================================================ */
#define GUI_COLOR_BG              0x00241E1E  /* base (dark background) */
#define GUI_COLOR_SURFACE         0x003E2E2E  /* mantle (window bg) */
#define GUI_COLOR_TITLE_ACTIVE    0x00FAB489  /* blue (active title bar) */
#define GUI_COLOR_TITLE_INACTIVE  0x005A5745  /* surface1 (inactive title) */
#define GUI_COLOR_BORDER          0x00705B58  /* surface2 (border) */
#define GUI_COLOR_TEXT_ACTIVE     0x00241E1E  /* base (text on active) */
#define GUI_COLOR_TEXT_INACTIVE   0x00F4D6CD  /* text (text on inactive) */
#define GUI_COLOR_TEXT_DEFAULT    0x00F4D6CD  /* text (default text) */
#define GUI_COLOR_CURSOR          0x00FFFFFF  /* white cursor */
#define GUI_COLOR_CURSOR_OUTLINE  0x00000000  /* black cursor outline */
#define GUI_COLOR_ACCENT          0x00F5E0DC  /* rosewater (accent) */

/* ================================================================
 * GUI (v4.2.6) — Cursor bitmap (12x19 arrow)
 * ================================================================ */
static const unsigned char cursor_bitmap[19][2] = {
    {0x80, 0x00}, {0xC0, 0x00}, {0xE0, 0x00}, {0xF0, 0x00},
    {0xF8, 0x00}, {0xFC, 0x00}, {0xFE, 0x00}, {0xFF, 0x00},
    {0xFF, 0x80}, {0xF8, 0x00}, {0xDC, 0x00}, {0xCE, 0x00},
    {0x87, 0x00}, {0x03, 0x80}, {0x01, 0xC0}, {0x00, 0xE0},
    {0x00, 0x70}, {0x00, 0x38}, {0x00, 0x1C}
};

/* ================================================================
 * GUI (v4.2.6) — Static compositor instance
 * ================================================================ */
static struct drm_compositor g_compositor;
static int g_compositor_initialized = 0;
static int g_input_initialized = 0;

/*
 * FIXED (v4.7.9): pixel layout of the compositor back buffer.  It is a copy
 * of the GOP descriptor with the address/pitch of the kmalloc'ed back buffer,
 * so the compositor can render 24bpp/16bpp modes natively and the swap is a
 * plain copy (the hardware scanout and the back buffer share one layout).
 */
static struct fb_format g_compositor_fmt;

/* ================================================================
 * FIXED (v4.11.0): P0-8 — single compositor lock
 *
 * The window list, active_window, cursor, z-order counter and the window
 * records were touched without any synchronization by task context
 * (gui_create/gui_destroy/gui_present, the idle-loop input poll) and by two
 * hardware interrupt handlers (IRQ1 keyboard, IRQ12 mouse).  A GUI process
 * exiting while the user moved the mouse therefore freed a window under an
 * IRQ that was walking the list: a straightforward UAF.
 *
 * One MCS spinlock now protects all compositor and window state.  It is
 * exported (non-static) because gui_syscall.c's client-slot table and the
 * per-window input queues are part of the same object graph: they must be
 * protected by the same lock or the two sides can disagree about a window's
 * lifetime (P1-29).  Always take it with interrupts disabled
 * (spin_lock_irqsave_ex): IRQ1/IRQ12 take it too, and a task-context holder
 * that left IRQs enabled could be interrupted by a handler that spins on a
 * lock the interrupted frame only releases after the handler returns.
 *
 * Rendering is the one expensive operation that must not run with the lock
 * held (a full-screen paint is milliseconds).  drm_compositor_render()
 * therefore snapshots the visible window records under the lock, paints from
 * that snapshot, and only re-takes the lock to update bookkeeping.  Window
 * records and framebuffers that are destroyed/resized while a render is in
 * flight are retired and freed by the last render that finishes, so the
 * unlocked paint never dereferences freed memory (two-phase destroy).
 * ================================================================ */
spinlock_t g_gui_lock = {0};

static inline uint64_t gui_lock(void) {
    return spin_lock_irqsave_ex(&g_gui_lock);
}
static inline void gui_unlock(uint64_t flags) {
    spin_unlock_irqrestore_ex(&g_gui_lock, flags);
}

/* Maximum number of windows in a compositor.  The render snapshot is a
 * fixed-size array, so the create path enforces this bound (GUI clients are
 * already limited to GUI_MAX_WINDOWS = 16; kernel demo/test windows share
 * the same budget). */
#define DRM_MAX_WINDOWS 32

struct gui_render_snap {
    struct drm_window win;   /* shallow copy of the window record */
    int active;              /* was focused when the snapshot was taken */
};

/* Per-CPU snapshot storage: two CPUs may render concurrently and must not
 * clobber each other's snapshot.  Rendering itself is not re-entrant on one
 * CPU (no call path from render back into render), so one slot per CPU is
 * enough. */
static struct gui_render_snap g_render_snap[MAX_CPUS][DRM_MAX_WINDOWS];
static int g_render_busy;    /* in-flight renders, protected by g_gui_lock */

/* Windows unlinked while a render was in flight.  Their record and
 * framebuffer may still be referenced by that render's snapshot, so they are
 * freed only when the last in-flight render completes. */
static struct drm_window *g_zombie_windows;

/* Framebuffers replaced by drm_window_resize() while a render was in flight
 * (the old pixels may still be blitted by that render). */
#define GUI_MAX_RETIRED_BUFS 8
static void *g_retired_bufs[GUI_MAX_RETIRED_BUFS];
static int g_retired_count;

/* Bounding box painted by the previous render: the next render only has to
 * clear that area instead of the whole screen (P3 dirty-region fix). */
static int g_last_drawn_valid;
static int g_last_drawn_x, g_last_drawn_y, g_last_drawn_w, g_last_drawn_h;

/* Free everything retired while renders were in flight.  Caller holds the
 * lock and g_render_busy has just dropped to zero, so no render can still be
 * looking at these objects. */
static void gui_reap_dead_locked(void) {
    struct drm_window *w = g_zombie_windows;
    g_zombie_windows = NULL;
    while (w) {
        struct drm_window *next = w->next;
        if (w->framebuffer) kfree(w->framebuffer);
        kfree(w);
        w = next;
    }
    for (int i = 0; i < g_retired_count; i++) {
        if (g_retired_bufs[i]) kfree(g_retired_bufs[i]);
        g_retired_bufs[i] = NULL;
    }
    g_retired_count = 0;
}

/* Hand a framebuffer to the deferred-free list.  Returns 0 on success; -1
 * when the (small, resize-only) list is full. */
static int gui_retire_buffer_locked(void *buf) {
    if (!buf) return 0;
    if (g_retired_count >= GUI_MAX_RETIRED_BUFS) return -1;
    g_retired_bufs[g_retired_count++] = buf;
    return 0;
}

/* Is @win still linked into the compositor?  Caller holds the lock. */
static int gui_window_is_linked_locked(const struct drm_window *win) {
    for (const struct drm_window *w = g_compositor.windows; w; w = w->next) {
        if (w == win) return 1;
    }
    return 0;
}

/* ================================================================
 * GUI (v4.2.6) — Internal helpers
 * ================================================================ */

/*
 * Set a pixel on a GUI surface.
 *
 * FIXED (v4.7.9): @fmt is the surface's real pixel layout.  The compositor
 * back buffer is allocated in the GOP layout (see drm_compositor_init), so
 * drawing into it must pack colors through fb_format; passing a NULL @fmt
 * means "kernel-internal 32bpp BGRX word" (window client framebuffers).
 *
 * FIXED (v4.6.0): RPT-§12.2 — the surface dimensions are now passed in and
 * checked, so no drawing primitive can write outside the surface.  The old
 * version only rejected negative coordinates, and callers that were handed
 * a window/screen rectangle extending past the surface wrote past the end
 * of the kmalloc'ed framebuffer.
 */
static void gui_set_pixel(void *fb, int pitch, int width, int height,
                          int x, int y, uint32_t color,
                          const struct fb_format *fmt) {
    if (!fb || pitch <= 0) return;
    if (x < 0 || y < 0 || x >= width || y >= height) return;
    if (fmt) {
        fb_put_pixel(fmt, (uint32_t)x, (uint32_t)y, color);
        return;
    }
    uint32_t *dst = (uint32_t *)((uint8_t *)fb + (uint32_t)y * (uint32_t)pitch
                     + (uint32_t)x * 4);
    *dst = color;
}

/* Get the total window width including frame */
static int win_total_width(struct drm_window *w) {
    return w->width + 2 * DRM_WIN_BORDER;
}

/* Get the total window height including frame */
static int win_total_height(struct drm_window *w) {
    return w->height + DRM_WIN_TITLE_HEIGHT + DRM_WIN_BORDER;
}

/* Check if a point is inside a window's frame rect */
static int win_contains_point(struct drm_window *w, int px, int py) {
    int tw = win_total_width(w);
    int th = win_total_height(w);
    return (px >= w->x && px < w->x + tw && py >= w->y && py < w->y + th);
}

/* Check if a point is in the window's title bar (kept for the
 * focus-on-click path) */
static int win_title_bar_hit(struct drm_window *w, int px, int py)
    __attribute__((unused));
static int win_title_bar_hit(struct drm_window *w, int px, int py) {
    int tw = win_total_width(w);
    return (px >= w->x && px < w->x + tw &&
            py >= w->y && py < w->y + DRM_WIN_TITLE_HEIGHT);
}

/* Check if a point is in the window's client area (kept for the
 * focus-on-click path) */
static int win_client_hit(struct drm_window *w, int px, int py)
    __attribute__((unused));
static int win_client_hit(struct drm_window *w, int px, int py) {
    return (px >= w->x + DRM_WIN_BORDER &&
            px < w->x + DRM_WIN_BORDER + w->width &&
            py >= w->y + DRM_WIN_TITLE_HEIGHT &&
            py < w->y + DRM_WIN_TITLE_HEIGHT + w->height);
}

/*
 * Blit a 32bpp client framebuffer to the compositor back buffer, clipped to
 * the screen in both axes.
 *
 * FIXED (v4.7.9): the back buffer now has the GOP pixel layout (which may be
 * 24bpp/16bpp), so the client's 32bpp BGRX pixels are converted through
 * fb_format instead of memcpy'ing uint32 rows into a possibly narrower
 * scanout.  When the GOP layout is 32bpp BGRX the conversion is a row memcpy
 * fast path (fb_blit), i.e. the old behaviour.
 *
 * FIXED (v4.6.0): RPT-§12.2 — a window moved partially or fully off-screen
 * used to make this loop write rows/columns outside screen_fb (a kmalloc'ed
 * backing store), corrupting the kernel heap.  Off-screen parts are now
 * skipped instead. */
static void gui_blit_fb(struct drm_window *w, void *screen_fb,
                        int screen_w, int screen_h, int screen_pitch,
                        const struct fb_format *fmt) {
    if (!w || !w->framebuffer || !screen_fb) return;

    int src_pitch = w->width * 4;
    int dst_x = w->x + DRM_WIN_BORDER;
    int dst_y = w->y + DRM_WIN_TITLE_HEIGHT;

    int start_col = 0, start_row = 0;
    if (dst_x < 0) start_col = -dst_x;
    if (dst_y < 0) start_row = -dst_y;

    int end_col = w->width;
    if (dst_x + end_col > screen_w) end_col = screen_w - dst_x;
    int end_row = w->height;
    if (dst_y + end_row > screen_h) end_row = screen_h - dst_y;

    if (start_col >= end_col || start_row >= end_row) return;

    if (fmt) {
        const uint8_t *src = (const uint8_t *)w->framebuffer +
                             (uint32_t)start_row * (uint32_t)src_pitch +
                             (uint32_t)start_col * 4;
        fb_blit_32bpp(fmt,
                      (uint32_t)(dst_x + start_col),
                      (uint32_t)(dst_y + start_row),
                      src, (uint32_t)src_pitch,
                      (uint32_t)(end_col - start_col),
                      (uint32_t)(end_row - start_row));
        return;
    }

    size_t row_bytes = (size_t)(end_col - start_col) * 4;
    for (int row = start_row; row < end_row; row++) {
        const uint32_t *src = (const uint32_t *)((const uint8_t *)w->framebuffer
                             + (uint32_t)row * (uint32_t)src_pitch)
                             + start_col;
        uint32_t *dst = (uint32_t *)((uint8_t *)screen_fb
                       + (uint32_t)(dst_y + row) * (uint32_t)screen_pitch
                       + (uint32_t)(dst_x + start_col) * 4);
        memcpy(dst, src, row_bytes);
    }
}

/* Draw a single character on a GUI surface (pixels outside the surface are
 * clipped individually).  @fmt is the surface layout, or NULL for a
 * kernel-internal 32bpp BGRX buffer. */
static void gui_draw_char(void *fb, int pitch, int surface_w, int surface_h,
                          int x, int y, char c, uint32_t fg,
                          const struct fb_format *fmt) {
    if (!fb) return;
    int glyph_index = (unsigned char)c;
    if (glyph_index < 32 || glyph_index > 126) glyph_index = 32;
    glyph_index -= 32;

    const unsigned char *glyph = font_data[glyph_index];
    for (int row = 0; row < DRM_FONT_HEIGHT; row++) {
        for (int col = 0; col < DRM_FONT_WIDTH; col++) {
            if ((glyph[row] >> (7 - col)) & 1) {
                gui_set_pixel(fb, pitch, surface_w, surface_h,
                              x + col, y + row, fg, fmt);
            }
        }
    }
}

/* Remove a window from the compositor's linked list.
 * FIXED (v4.11.0): P0-8 — callers must hold g_gui_lock. */
static void compositor_remove_window(struct drm_compositor *comp, struct drm_window *w) {
    if (!comp->windows) return;
    if (comp->windows == w) {
        comp->windows = w->next;
        w->next = NULL;
        return;
    }
    struct drm_window *prev = comp->windows;
    while (prev->next && prev->next != w) prev = prev->next;
    if (prev->next == w) {
        prev->next = w->next;
        w->next = NULL;
    }
}

/* Insert a window into the compositor list sorted by z_order ascending.
 * FIXED (v4.11.0): P0-8 — callers must hold g_gui_lock. */
static void compositor_insert_sorted(struct drm_compositor *comp, struct drm_window *w) {
    w->next = NULL;
    if (!comp->windows || comp->windows->z_order > w->z_order) {
        w->next = comp->windows;
        comp->windows = w;
        return;
    }
    struct drm_window *cur = comp->windows;
    while (cur->next && cur->next->z_order <= w->z_order) cur = cur->next;
    w->next = cur->next;
    cur->next = w;
}

/*
 * Clipped rectangle fill on an explicit GUI surface.
 *
 * FIXED (v4.7.9): @fmt is the surface layout, or NULL for a kernel-internal
 * 32bpp BGRX buffer (window client framebuffers).  The compositor back
 * buffer carries the GOP layout, so its fills pack through fb_format.
 *
 * FIXED (v4.6.0): RPT-§12.2 — every GUI rectangle is now clipped against
 * the real surface dimensions (negative origin, overflow past the right/
 * bottom edge, and 64-bit intermediate math against int overflow).  The
 * unbounded public drm_fill_rect() remains only for callers that own a
 * buffer and pass coordinates inside it (main.c/shell.c window back
 * buffers); all compositor drawing uses this bounded version.
 */
static void gui_fill_rect(void *fb, int pitch, int surface_w, int surface_h,
                          int x, int y, int w, int h, uint32_t color,
                          const struct fb_format *fmt) {
    if (!fb || pitch <= 0 || w <= 0 || h <= 0) return;

    int64_t x0 = x, y0 = y, w0 = w, h0 = h;
    if (x0 < 0) { w0 += x0; x0 = 0; }
    if (y0 < 0) { h0 += y0; y0 = 0; }
    if (w0 <= 0 || h0 <= 0) return;
    if (x0 >= surface_w || y0 >= surface_h) return;
    if (x0 + w0 > (int64_t)surface_w) w0 = (int64_t)surface_w - x0;
    if (y0 + h0 > (int64_t)surface_h) h0 = (int64_t)surface_h - y0;
    if (w0 <= 0 || h0 <= 0) return;

    if (fmt) {
        fb_fill_rect(fmt, (uint32_t)x0, (uint32_t)y0,
                     (uint32_t)w0, (uint32_t)h0, color);
        return;
    }

    for (int64_t row = 0; row < h0; row++) {
        uint32_t *dst = (uint32_t *)((uint8_t *)fb
                         + (uint32_t)(y0 + row) * (uint32_t)pitch
                         + (uint32_t)x0 * 4);
        for (int64_t col = 0; col < w0; col++) dst[col] = color;
    }
}

/* ================================================================
 * FIXED (v4.11.0): P0-8 — compositor internals that require g_gui_lock
 *
 * The functions below all assume the caller holds g_gui_lock.  They are the
 * only places that walk or mutate the window list outside the public API, so
 * the locking rule stays in one place.
 * ================================================================ */

/* Union a clipped rectangle into a bounding box (64-bit: window coordinates
 * are user-controlled ints and x + width can overflow 32 bits). */
static void gui_bbox_union(int64_t *x0, int64_t *y0, int64_t *x1, int64_t *y1,
                           int64_t x, int64_t y, int64_t w, int64_t h,
                           int screen_w, int screen_h) {
    if (w <= 0 || h <= 0) return;
    int64_t ex = x + w, ey = y + h;
    if (ex <= 0 || ey <= 0 || x >= screen_w || y >= screen_h) return;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (ex > screen_w) ex = screen_w;
    if (ey > screen_h) ey = screen_h;
    if (x < *x0) *x0 = x;
    if (y < *y0) *y0 = y;
    if (ex > *x1) *x1 = ex;
    if (ey > *y1) *y1 = ey;
}

/*
 * Draw one window's chrome (border, title bar, title) plus its client
 * framebuffer onto the scanout.  @w may be a snapshot copy; it must not be
 * the live list node.  Caller holds g_gui_lock, but the function only touches
 * the immutable screen geometry and the passed record, so it is also safe to
 * call from the unlocked paint phase of drm_compositor_render().
 */
static void gui_render_window(struct drm_window *w, int is_active) {
    if (!w || !g_compositor.initialized || !g_compositor.screen_fb) return;
    if (!w->visible) return;

    uint32_t title_color = is_active ? GUI_COLOR_TITLE_ACTIVE
                                     : GUI_COLOR_TITLE_INACTIVE;
    uint32_t text_color  = is_active ? GUI_COLOR_TEXT_ACTIVE
                                     : GUI_COLOR_TEXT_INACTIVE;
    uint32_t border_color = GUI_COLOR_BORDER;

    int sw = g_compositor.screen_width;
    int sh = g_compositor.screen_height;
    int pitch = g_compositor.screen_pitch;
    void *fb = g_compositor.screen_fb;

    int total_w = win_total_width(w);
    int total_h = win_total_height(w);

    /*
     * FIXED (v4.6.0): RPT-§12.2 — all three fills and the title text are
     * clipped to the real surface; a window dragged to any edge or fully
     * off-screen can no longer write outside screen_fb.
     */
    gui_fill_rect(fb, pitch, sw, sh,
                  w->x, w->y, total_w, total_h, border_color,
                  &g_compositor_fmt);

    gui_fill_rect(fb, pitch, sw, sh,
                  w->x + DRM_WIN_BORDER,
                  w->y + DRM_WIN_BORDER,
                  total_w - 2 * DRM_WIN_BORDER,
                  DRM_WIN_TITLE_HEIGHT - DRM_WIN_BORDER,
                  title_color, &g_compositor_fmt);

    gui_fill_rect(fb, pitch, sw, sh,
                  w->x + DRM_WIN_BORDER,
                  w->y + DRM_WIN_TITLE_HEIGHT,
                  total_w - 2 * DRM_WIN_BORDER,
                  total_h - DRM_WIN_TITLE_HEIGHT - DRM_WIN_BORDER,
                  GUI_COLOR_BG, &g_compositor_fmt);

    /* Client framebuffer (32bpp BGRX) converted to the scanout layout. */
    gui_blit_fb(w, fb, sw, sh, pitch, &g_compositor_fmt);

    /* Title text, centred vertically in the title bar. */
    int title_y = w->y + (DRM_WIN_TITLE_HEIGHT - DRM_FONT_HEIGHT) / 2;
    int title_x = w->x + DRM_WIN_BORDER + 8;
    for (const char *p = w->title; *p; p++) {
        gui_draw_char(fb, pitch, sw, sh, title_x, title_y, *p, text_color,
                      &g_compositor_fmt);
        title_x += DRM_FONT_WIDTH;
    }
}

/* Draw the mouse cursor (12x19 arrow with a 1px outline) at an absolute
 * screen position.  Clipped by gui_set_pixel. */
static void gui_draw_cursor(void *fb, int sw, int sh, int pitch,
                            int cx, int cy) {
    for (int row = 0; row < 19; row++) {
        for (int col = 0; col < 12; col++) {
            int byte_idx = col / 8;
            int bit_idx = 7 - (col % 8);
            if (!(cursor_bitmap[row][byte_idx] & (1 << bit_idx))) continue;
            for (int dy = -1; dy <= 1; dy++) {
                for (int dx = -1; dx <= 1; dx++) {
                    if (dx == 0 && dy == 0) continue;
                    gui_set_pixel(fb, pitch, sw, sh,
                                  cx + col + dx, cy + row + dy,
                                  GUI_COLOR_CURSOR_OUTLINE,
                                  &g_compositor_fmt);
                }
            }
            gui_set_pixel(fb, pitch, sw, sh, cx + col, cy + row,
                          GUI_COLOR_CURSOR, &g_compositor_fmt);
        }
    }
}

/* Topmost window containing (x,y); caller holds g_gui_lock. */
static struct drm_window *gui_find_window_at_locked(int x, int y) {
    struct drm_window *found = NULL;
    for (struct drm_window *w = g_compositor.windows; w; w = w->next) {
        if (w->visible && win_contains_point(w, x, y)) {
            found = w;  /* keep going: the last match is the topmost */
        }
    }
    return found;
}

/* Raise to the top of the z-order; caller holds g_gui_lock. */
static void gui_raise_window_locked(struct drm_window *w) {
    if (!w) return;
    compositor_remove_window(&g_compositor, w);
    w->z_order = g_compositor.next_z_order++;
    compositor_insert_sorted(&g_compositor, w);
    w->dirty = 1;
}

/* Focus @w; caller holds g_gui_lock.  Copies the new title into @title_out
 * (so the caller can log after dropping the lock). */
static int gui_focus_window_locked(struct drm_window *w, char *title_out,
                                   size_t title_size) {
    if (!w || g_compositor.active_window == w) return 0;
    struct drm_window *old = g_compositor.active_window;
    g_compositor.active_window = w;
    if (old) old->dirty = 1;
    w->dirty = 1;
    if (title_out && title_size) {
        size_t i;
        for (i = 0; i + 1 < title_size && w->title[i]; i++)
            title_out[i] = w->title[i];
        title_out[i] = '\0';
    }
    return 1;
}

/* Deliver a mouse event to the window under the cursor; caller holds
 * g_gui_lock.  Coordinates are window-relative (client area), matching the
 * gui_event contract. */
static void gui_emit_mouse_locked(int type, int button) {
    struct drm_window *w = gui_find_window_at_locked(g_compositor.cursor_x,
                                                    g_compositor.cursor_y);
    if (!w) return;

    struct drm_input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = type;
    ev.mouse_x = g_compositor.cursor_x - (w->x + DRM_WIN_BORDER);
    ev.mouse_y = g_compositor.cursor_y - (w->y + DRM_WIN_TITLE_HEIGHT);
    if (ev.mouse_x < 0) ev.mouse_x = 0;
    if (ev.mouse_y < 0) ev.mouse_y = 0;
    if (ev.mouse_x >= w->width)  ev.mouse_x = w->width - 1;
    if (ev.mouse_y >= w->height) ev.mouse_y = w->height - 1;
    ev.mouse_button = button;
    gui_input_push(w, &ev);
}

/* ================================================================
 * FIXED (v4.5.1): P1-GUI — the compositor is a real window manager:
 * drm_compositor_init() below creates the back buffer, the window
 * tree API (create/destroy/move/resize/raise) is implemented, and
 * drm_compositor_render()/drm_compositor_swap() present the window
 * stack to the GOP framebuffer.  The old unused compositor_init()
 * dead code was deleted.
 * ================================================================ */

/* ================================================================
 * GUI (v4.2.6) — Compositor
 * ================================================================ */

void drm_compositor_init(void) {
    if (g_compositor_initialized) return;

    struct drm_device *dev = drm_get_device();
    if (!dev || !dev->gop_available) {
        log_printf(LOG_LEVEL_WARN, "drm: compositor requires GOP framebuffer\n");
        return;
    }
    if (!fb_format_valid(&dev->gop_fmt)) {
        log_printf(LOG_LEVEL_WARN,
                   "drm: compositor disabled: unsupported GOP pixel format\n");
        return;
    }
    void *scanout = (void *)(uintptr_t)dev->gop_fmt.addr;
    if (!scanout) {
        log_printf(LOG_LEVEL_WARN, "drm: compositor disabled: no scanout mapping\n");
        return;
    }

    /* FIXED (v4.11.0): P0-8 — publish the initialized state under the lock so
     * a racing render/input path never observes a half-initialized
     * compositor. */
    uint64_t flags = gui_lock();
    if (g_compositor_initialized) {
        gui_unlock(flags);
        return;
    }

    memset(&g_compositor, 0, sizeof(g_compositor));
    g_compositor.screen_width = (int)dev->gop_width;
    g_compositor.screen_height = (int)dev->gop_height;
    g_compositor.screen_pitch = (int)dev->gop_pitch;

    /*
     * FIXED (v4.7.9): render straight into the loader's framebuffer mapping
     * instead of kmalloc'ing a full-resolution back buffer.
     *
     * The old code allocated gop_pitch * gop_height (4 MiB at 1280x800, an
     * order-10 block) and on UEFI boots both that allocation and the legacy
     * DRM double buffer failed with "alloc_pages: out of memory (order=10)",
     * disabling the compositor and spamming the log on every boot.  The
     * loader now maps the scanout into the kernel half (PML4[256]) and copies
     * that mapping into every process address space, so drawing directly is
     * correct from both kernel and user-task context, costs no memory and
     * needs no present copy.
     */
    g_compositor.screen_fb = scanout;

    /* The drawing surface is the scanout itself: same layout, same pitch. */
    g_compositor_fmt = dev->gop_fmt;

    g_compositor.cursor_x = g_compositor.screen_width / 2;
    g_compositor.cursor_y = g_compositor.screen_height / 2;
    g_compositor.cursor_visible = 1;
    g_compositor.next_z_order = 1;
    g_compositor.initialized = 1;
    g_compositor_initialized = 1;
    gui_unlock(flags);

    log_printf(LOG_LEVEL_INFO, "drm: compositor initialized (%dx%d, %ubpp GOP layout, direct scanout)\n",
               g_compositor.screen_width, g_compositor.screen_height,
               (unsigned)dev->gop_fmt.bpp);
}

void drm_compositor_render(void) {
    if (!g_compositor.initialized || !g_compositor.screen_fb) return;

    int cpu = current_cpu_id();
    if (cpu < 0 || cpu >= MAX_CPUS) cpu = 0;
    struct gui_render_snap *snap = g_render_snap[cpu];

    /*
     * Phase 1 (locked, short): copy the visible window records and the few
     * compositor fields the paint needs.  No pixel is written here.
     */
    uint64_t flags = gui_lock();
    if (!g_compositor.initialized || !g_compositor.screen_fb) {
        gui_unlock(flags);
        return;
    }
    int sw = g_compositor.screen_width;
    int sh = g_compositor.screen_height;
    int pitch = g_compositor.screen_pitch;
    void *screen = g_compositor.screen_fb;
    int cursor_visible = g_compositor.cursor_visible;
    int cursor_x = g_compositor.cursor_x;
    int cursor_y = g_compositor.cursor_y;

    int count = 0;
    for (struct drm_window *w = g_compositor.windows; w; w = w->next) {
        if (!w->visible) continue;
        if (count >= DRM_MAX_WINDOWS) break;   /* cannot happen (create cap) */
        snap[count].win = *w;
        snap[count].win.next = NULL;
        snap[count].active = (w == g_compositor.active_window);
        /*
         * FIXED (v4.12.0): §8 #15 — the comment here claimed the damage was
         * "consumed by this frame", which was not true: `dirty` is never read
         * anywhere (`dirty_region_*` were write-only fields and are gone), and
         * this compositor has no per-window backing store — the frame is
         * rebuilt from the window list every time, so every visible window
         * must be drawn whether or not it changed.  Clearing the flag here is
         * only hygiene (the writer also sets it); it does not select work.
         * Registered in LIMITATIONS.md as "full-frame repaint, dirty unused".
         */
        w->dirty = 0;                          /* hygiene only: see note above */
        count++;
    }

    /* Previous frame's painted area: only that has to be cleared. */
    int clear_x = 0, clear_y = 0, clear_w = sw, clear_h = sh;
    if (g_last_drawn_valid) {
        clear_x = g_last_drawn_x;
        clear_y = g_last_drawn_y;
        clear_w = g_last_drawn_w;
        clear_h = g_last_drawn_h;
    }
    g_render_busy++;
    gui_unlock(flags);

    /*
     * Phase 2 (unlocked): paint.  Window records and their framebuffers stay
     * valid because drm_window_destroy()/drm_window_resize() retire them while
     * g_render_busy != 0 instead of freeing them (see gui_reap_dead_locked).
     */
    gui_fill_rect(screen, pitch, sw, sh, clear_x, clear_y, clear_w, clear_h,
                  GUI_COLOR_BG, &g_compositor_fmt);

    int64_t nx0 = sw, ny0 = sh, nx1 = 0, ny1 = 0;
    for (int i = 0; i < count; i++) {
        gui_render_window(&snap[i].win, snap[i].active);
        gui_bbox_union(&nx0, &ny0, &nx1, &ny1,
                       snap[i].win.x, snap[i].win.y,
                       win_total_width(&snap[i].win),
                       win_total_height(&snap[i].win), sw, sh);
    }
    if (cursor_visible) {
        gui_bbox_union(&nx0, &ny0, &nx1, &ny1,
                       cursor_x - 1, cursor_y - 1, 14, 21, sw, sh);
        gui_draw_cursor(screen, sw, sh, pitch, cursor_x, cursor_y);
    }

    /* Phase 3 (locked, short): end the render and reap anything retired. */
    flags = gui_lock();
    g_render_busy--;
    if (nx1 > nx0 && ny1 > ny0) {
        g_last_drawn_valid = 1;
        g_last_drawn_x = (int)nx0;
        g_last_drawn_y = (int)ny0;
        g_last_drawn_w = (int)(nx1 - nx0);
        g_last_drawn_h = (int)(ny1 - ny0);
    } else {
        g_last_drawn_valid = 0;
    }
    if (g_render_busy == 0) gui_reap_dead_locked();
    gui_unlock(flags);
}

void drm_compositor_swap(void) {
    if (!g_compositor.initialized || !g_compositor.screen_fb) return;

    struct drm_device *dev = drm_get_device();
    if (!dev || !dev->gop_available || !dev->gop_fb) return;

    /*
     * FIXED (v4.7.9): the compositor renders straight into the scanout
     * mapping, so the present is a no-op when the surface IS the scanout.
     * The copy is kept only as the safe fallback if a future caller gives the
     * compositor a separate back buffer again.
     */
    if (g_compositor.screen_fb == dev->gop_fb) return;

    size_t copy_size = (size_t)dev->gop_pitch * dev->gop_height;
    memcpy(dev->gop_fb, g_compositor.screen_fb, copy_size);
}

/* ================================================================
 * GUI (v4.2.6) — Window Management
 *
 * FIXED (v4.11.0): P0-8 — every entry point below takes g_gui_lock around
 * its list/field mutation, and destroy is two-phase: the record is unlinked
 * (and the focus updated) under the lock, but the memory is only freed
 * immediately when no render is in flight; otherwise it is retired and freed
 * by the last render to finish (gui_reap_dead_locked).
 * ================================================================ */

struct drm_window *drm_window_create(int x, int y, int w, int h, const char *title) {
    if (!g_compositor.initialized) return NULL;
    if (w <= 0 || h <= 0) return NULL;
    /* FIXED (v4.6.0): RPT-§12.2 — reject sizes whose byte count would
     * overflow the 32-bit size math. */
    if (w > 16384 || h > 16384) return NULL;

    size_t fb_size = (size_t)w * (size_t)h * 4;
    if (fb_size / (size_t)4 / (size_t)w != (size_t)h) return NULL;

    struct drm_window *win = (struct drm_window *)kmalloc(sizeof(struct drm_window));
    if (!win) return NULL;
    memset(win, 0, sizeof(struct drm_window));

    win->x = x;
    win->y = y;
    win->width = w;
    win->height = h;
    win->visible = 1;
    win->dirty = 1;

    /* Set title */
    if (title) {
        int i;
        for (i = 0; i < 63 && title[i]; i++) win->title[i] = title[i];
        win->title[i] = '\0';
    }

    /* Allocate client framebuffer (32bpp) and paint its background before
     * publishing the window: both are long operations and must not run with
     * the compositor lock held.
     *
     * FIXED (v4.15.0): P2-14 — allocate whole pages, zero ALL of them, and
     * force the page-allocator path (> PAGE_SIZE) so the buffer is page
     * aligned.  GUI_MAP maps the buffer to user space page-rounded from
     * its page-aligned base: a kmalloc(fb_size) left the tail of the last
     * page (and, for slab-sized buffers, the head of the first page)
     * unmapped-but-readable stale heap contents to any unprivileged GUI
     * client. */
    size_t fb_alloc = (fb_size + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1);
    if (fb_alloc <= PAGE_SIZE) fb_alloc += PAGE_SIZE;   /* page-aligned path */
    if (fb_alloc < fb_size) { kfree(win); return NULL; }
    win->framebuffer = kmalloc(fb_alloc);
    if (!win->framebuffer) {
        kfree(win);
        return NULL;
    }
    memset(win->framebuffer, 0, fb_alloc);
    gui_fill_rect(win->framebuffer, w * 4, w, h, 0, 0, w, h,
                  GUI_COLOR_SURFACE, NULL);

    uint64_t flags = gui_lock();
    if (!g_compositor.initialized) {
        gui_unlock(flags);
        kfree(win->framebuffer);
        kfree(win);
        return NULL;
    }
    /* FIXED (v4.11.0): P0-8 — the render snapshot is a fixed-size array, so
     * the window count is bounded here instead of silently truncating a
     * frame later. */
    int count = 0;
    for (struct drm_window *it = g_compositor.windows; it; it = it->next) count++;
    if (count >= DRM_MAX_WINDOWS) {
        gui_unlock(flags);
        kfree(win->framebuffer);
        kfree(win);
        return NULL;
    }

    win->z_order = g_compositor.next_z_order++;
    compositor_insert_sorted(&g_compositor, win);
    if (!g_compositor.active_window) g_compositor.active_window = win;
    gui_unlock(flags);

    log_printf(LOG_LEVEL_INFO, "drm: window \"%s\" created (%dx%d) at (%d,%d)\n",
               win->title, w, h, x, y);
    return win;
}

void drm_window_destroy(struct drm_window *window) {
    if (!window) return;

    char title[64];
    title[0] = '\0';
    void *fb = NULL;
    int defer;

    uint64_t flags = gui_lock();
    /* A stale/double destroy must not corrupt the list or double-free. */
    if (!gui_window_is_linked_locked(window)) {
        gui_unlock(flags);
        return;
    }
    {
        int i;
        for (i = 0; i + 1 < (int)sizeof(title) && window->title[i]; i++)
            title[i] = window->title[i];
        title[i] = '\0';
    }
    compositor_remove_window(&g_compositor, window);
    if (g_compositor.active_window == window)
        g_compositor.active_window = g_compositor.windows;
    window->visible = 0;
    window->dirty = 0;

    defer = (g_render_busy > 0);
    if (defer) {
        /* A render may still be blitting this window's framebuffer from its
         * snapshot.  Keep the record (with its buffer) on the zombie list;
         * the last render to finish frees it. */
        window->next = g_zombie_windows;
        g_zombie_windows = window;
    } else {
        fb = window->framebuffer;
        window->framebuffer = NULL;
    }
    gui_unlock(flags);

    if (!defer) {
        if (fb) kfree(fb);
        kfree(window);
    }
    log_printf(LOG_LEVEL_INFO, "drm: window \"%s\" destroyed\n", title);
}

void drm_window_move(struct drm_window *window, int x, int y) {
    if (!window) return;
    uint64_t flags = gui_lock();
    if (gui_window_is_linked_locked(window)) {
        window->x = x;
        window->y = y;
        window->dirty = 1;
    }
    gui_unlock(flags);
}

void drm_window_resize(struct drm_window *window, int w, int h) {
    if (!window || w <= 0 || h <= 0) return;
    if (w > 16384 || h > 16384) return;

    /* FIXED (v4.6.0): RPT-§12.2 — 32-bit size math overflow check. */
    size_t new_size = (size_t)w * (size_t)h * 4;
    if (new_size / (size_t)4 / (size_t)w != (size_t)h) return;

    /* FIXED (v4.15.0): P2-14 — page-rounded, page-aligned, fully zeroed
     * (same reasoning as drm_window_create: GUI_MAP exposes whole pages). */
    size_t new_alloc = (new_size + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1);
    if (new_alloc <= PAGE_SIZE) new_alloc += PAGE_SIZE;
    if (new_alloc < new_size) return;
    void *new_fb = kmalloc(new_alloc);
    if (!new_fb) return;
    memset(new_fb, 0, new_alloc);

    void *old_fb = NULL;
    int retire_failed = 0;
    uint64_t flags = gui_lock();
    if (!gui_window_is_linked_locked(window) || !window->framebuffer) {
        gui_unlock(flags);
        kfree(new_fb);
        return;
    }

    /* Copy old content (clamped).  NOTE: a GUI client that mapped the old
     * buffer through GUI_MAP keeps that mapping; the syscall ABI has no
     * resize, so there is no supported caller that could observe this. */
    int copy_w = (w < window->width) ? w : window->width;
    int copy_h = (h < window->height) ? h : window->height;
    int old_pitch = window->width * 4;
    int new_pitch = w * 4;
    for (int row = 0; row < copy_h; row++) {
        uint32_t *src = (uint32_t *)((uint8_t *)window->framebuffer + (uint32_t)row * (uint32_t)old_pitch);
        uint32_t *dst = (uint32_t *)((uint8_t *)new_fb + (uint32_t)row * (uint32_t)new_pitch);
        for (int col = 0; col < copy_w; col++) {
            dst[col] = src[col];
        }
    }

    /* Fill new area with background */
    if (w > window->width) {
        gui_fill_rect(new_fb, new_pitch, w, h, window->width, 0,
                      w - window->width, h, GUI_COLOR_SURFACE, NULL);
    }
    if (h > window->height) {
        gui_fill_rect(new_fb, new_pitch, w, h, 0, window->height,
                      w, h - window->height, GUI_COLOR_SURFACE, NULL);
    }

    old_fb = window->framebuffer;
    window->framebuffer = new_fb;
    window->width = w;
    window->height = h;
    window->dirty = 1;
    if (g_render_busy > 0) {
        /* A render may still be reading the old pixels: defer the free. */
        if (gui_retire_buffer_locked(old_fb) == 0) old_fb = NULL;
        else retire_failed = 1;
    }
    gui_unlock(flags);

    if (old_fb) kfree(old_fb);
    if (retire_failed) {
        log_printf(LOG_LEVEL_WARN,
                   "drm: resize retired-buffer table full; old framebuffer leaked\n");
    }
    log_printf(LOG_LEVEL_INFO, "drm: window \"%s\" resized to %dx%d\n", window->title, w, h);
}

void drm_window_raise(struct drm_window *window) {
    if (!window) return;
    uint64_t flags = gui_lock();
    if (gui_window_is_linked_locked(window)) gui_raise_window_locked(window);
    gui_unlock(flags);
}

void drm_window_set_title(struct drm_window *window, const char *title) {
    if (!window || !title) return;
    uint64_t flags = gui_lock();
    if (gui_window_is_linked_locked(window)) {
        int i;
        for (i = 0; i < 63 && title[i]; i++) window->title[i] = title[i];
        window->title[i] = '\0';
        window->dirty = 1;
    }
    gui_unlock(flags);
}

void *drm_window_get_fb(struct drm_window *window) {
    if (!window) return NULL;
    uint64_t flags = gui_lock();
    void *fb = window->framebuffer;
    gui_unlock(flags);
    return fb;
}

void drm_window_mark_dirty(struct drm_window *window) {
    if (!window) return;
    uint64_t flags = gui_lock();
    if (gui_window_is_linked_locked(window)) window->dirty = 1;
    gui_unlock(flags);
}

/* ================================================================
 * GUI (v4.2.6) — Input Event System
 *
 * FIXED (v4.11.0): P0-8 — the input entry points are the bridge between IRQ
 * context and the compositor.  They take g_gui_lock around every access to
 * the window tree/cursor and never do long work under it (no rendering, no
 * logging beyond a level-filtered debug line).
 * ================================================================ */

void drm_input_init(void) {
    if (g_input_initialized) return;
    g_input_initialized = 1;
    log_printf(LOG_LEVEL_INFO, "drm: input subsystem initialized\n");
}

void drm_input_handle_key(int key_code, int pressed) {
    if (!g_compositor.initialized) return;
    if (!pressed) return;  /* Only handle key press, not release */

    /* Alt+Tab: cycle through windows */
    /* Tab scancode = 0x0F, Alt modifier */
    (void)key_code;
    /* Actual Alt+Tab handling is done in keyboard.c which calls drm_input_cycle_focus */
}

/*
 * FIXED (1.0): GUI-MOUSE-APP — deliver pointer events to the application.
 *
 * Until now only DRM_EV_KEY ever reached a client queue (keyboard.c was the
 * single caller of drm_input_dispatch_event()); mouse motion and buttons were
 * consumed by the window manager only, so gui_event.mouse_x/mouse_y/
 * mouse_button were always 0 in userspace and GUI_POLL could never see a
 * click.  Everything below the router already existed (per-window queues,
 * hit-testing, cursor clamping) — only the wiring was missing.
 *
 * Coordinates are WINDOW-RELATIVE (client area), matching gui_event's
 * documented contract; a position on the frame/title bar is clamped into the
 * client area so an application never sees a negative offset.
 */
void drm_input_handle_mouse_move(int dx, int dy) {
    uint64_t flags = gui_lock();
    if (!g_compositor.initialized) {
        gui_unlock(flags);
        return;
    }
    g_compositor.cursor_x += dx;
    g_compositor.cursor_y += dy;
    if (g_compositor.cursor_x < 0) g_compositor.cursor_x = 0;
    if (g_compositor.cursor_y < 0) g_compositor.cursor_y = 0;
    if (g_compositor.cursor_x >= g_compositor.screen_width)
        g_compositor.cursor_x = g_compositor.screen_width - 1;
    if (g_compositor.cursor_y >= g_compositor.screen_height)
        g_compositor.cursor_y = g_compositor.screen_height - 1;

    /* FIXED (1.0): GUI-MOUSE-APP — the window under the cursor learns about
     * the move.  Only motion counts; the event carries the absolute position
     * in window coordinates, so a client does not have to integrate deltas. */
    if (dx != 0 || dy != 0) gui_emit_mouse_locked(DRM_EV_MOUSE_MOVE, 0);
    gui_unlock(flags);
}

void drm_input_handle_mouse_button(int button, int pressed) {
    char title[64];
    int focused = 0;
    title[0] = '\0';

    uint64_t flags = gui_lock();
    if (!g_compositor.initialized) {
        gui_unlock(flags);
        return;
    }

    /* FIXED (1.0): GUI-MOUSE-APP — deliver the button (press and release,
     * with 1=left/2=middle/3=right as the compositor numbers them) to the
     * window under the cursor BEFORE the focus change, so the click reaches
     * the window the user actually pressed on. */
    if (button) gui_emit_mouse_locked(DRM_EV_MOUSE_BUTTON, button);

    if (pressed) {
        struct drm_window *w = gui_find_window_at_locked(g_compositor.cursor_x,
                                                        g_compositor.cursor_y);
        if (w) {
            gui_raise_window_locked(w);
            focused = gui_focus_window_locked(w, title, sizeof(title));
        }
    }
    gui_unlock(flags);

    if (focused) {
        log_printf(LOG_LEVEL_INFO, "drm: focus changed to \"%s\"\n", title);
    }
}

struct drm_window *drm_find_window_at(int x, int y) {
    uint64_t flags = gui_lock();
    struct drm_window *found = NULL;
    if (g_compositor.initialized) found = gui_find_window_at_locked(x, y);
    gui_unlock(flags);
    return found;
}

void drm_input_focus_window(struct drm_window *window) {
    char title[64];
    int focused = 0;
    title[0] = '\0';

    uint64_t flags = gui_lock();
    if (g_compositor.initialized && gui_window_is_linked_locked(window)) {
        focused = gui_focus_window_locked(window, title, sizeof(title));
    }
    gui_unlock(flags);

    if (focused) {
        log_printf(LOG_LEVEL_INFO, "drm: focus changed to \"%s\"\n", title);
    }
}

void drm_input_dispatch_event(struct drm_input_event *event) {
    if (!event) return;

    char title[64];
    title[0] = '\0';
    int delivered = 0;

    uint64_t flags = gui_lock();
    if (g_compositor.initialized && g_compositor.active_window) {
        struct drm_window *target = g_compositor.active_window;
        /* L3: deliver to the client that owns the focused window.  Windows
         * created by the kernel (demo/shell) have no client slot and are
         * simply ignored by the queue. */
        gui_input_push(target, event);
        {
            int i;
            for (i = 0; i + 1 < (int)sizeof(title) && target->title[i]; i++)
                title[i] = target->title[i];
            title[i] = '\0';
        }
        delivered = 1;
    }
    gui_unlock(flags);

    /* Level-filtered debug trace; the title was snapshotted under the lock so
     * no window field is dereferenced after it could be destroyed. */
    if (delivered && event->type == DRM_EV_KEY) {
        log_printf(LOG_LEVEL_DEBUG, "drm: key event code=%d mod=%d -> \"%s\"\n",
                   event->key_code, event->key_modifiers, title);
    }
}

/*
 * FIXED (v4.11.0): P2-43 — keyboard input from IRQ1.
 *
 * keyboard.c used to read the compositor (focus check) and then separately
 * dispatch the event, so a window destroyed in between could be dereferenced.
 * This entry point performs both steps in one critical section and only tells
 * the caller whether the GUI consumed the key; the console path stays
 * outside the compositor lock.  IRQ-safe: taken with IRQs disabled.
 */
int drm_input_queue_key(int key_code, int key_modifiers) {
    int consumed = 0;

    uint64_t flags = gui_lock();
    if (g_compositor.initialized && g_compositor.active_window) {
        struct drm_window *target = g_compositor.active_window;
        extern int gui_window_has_client(struct drm_window *win);
        if (gui_window_has_client(target)) {
            struct drm_input_event ev;
            memset(&ev, 0, sizeof(ev));
            ev.type = DRM_EV_KEY;
            ev.key_code = key_code;
            ev.key_modifiers = key_modifiers;
            gui_input_push(target, &ev);
            consumed = 1;
        }
    }
    gui_unlock(flags);
    return consumed;
}

/* Cycle focus to the next visible window (for Alt+Tab).
 * FIXED (v4.11.0): P0-8 — the render is issued after the lock is dropped;
 * P2-43 defers the whole call out of IRQ1 (keyboard.c) into task context. */
void drm_input_cycle_focus(void) {
    char title[64];
    int changed = 0;
    title[0] = '\0';

    uint64_t flags = gui_lock();
    if (g_compositor.initialized && g_compositor.windows) {
        struct drm_window *cur = g_compositor.active_window;
        struct drm_window *next = (cur && cur->next) ? cur->next
                                                      : g_compositor.windows;
        if (next && next != cur) {
            gui_raise_window_locked(next);
            changed = gui_focus_window_locked(next, title, sizeof(title));
        }
    }
    gui_unlock(flags);

    if (changed) {
        log_printf(LOG_LEVEL_INFO, "drm: focus changed to \"%s\"\n", title);
        /* Render and present immediately so the change is visible */
        drm_compositor_render();
        drm_compositor_swap();
    }
}

/* FIXED (v4.11.0): P0-8 — consistent, locked snapshot of the compositor
 * state for the task-context input poll (gui_input.c) to compare against its
 * last rendered state.  The returned struct is a plain copy; its `windows`
 * pointer must only be compared, never dereferenced without the lock. */
int drm_compositor_snapshot(struct drm_compositor *out) {
    if (!out) return 0;
    uint64_t flags = gui_lock();
    if (!g_compositor.initialized) {
        memset(out, 0, sizeof(*out));
        gui_unlock(flags);
        return 0;
    }
    *out = g_compositor;
    gui_unlock(flags);
    return 1;
}


/* ================================================================
 * GUI (v4.2.6) — Drawing Primitives
 * ================================================================ */

void drm_draw_rect(int x, int y, int w, int h, uint32_t color) {
    if (!g_compositor.initialized || !g_compositor.screen_fb) return;
    gui_fill_rect(g_compositor.screen_fb, g_compositor.screen_pitch,
                  g_compositor.screen_width, g_compositor.screen_height,
                  x, y, w, h, color, &g_compositor_fmt);
}

void drm_draw_line(int x1, int y1, int x2, int y2, uint32_t color) {
    if (!g_compositor.initialized || !g_compositor.screen_fb) return;

    int dx = x2 - x1;
    int dy = y2 - y1;
    int abs_dx = (dx < 0) ? -dx : dx;
    int abs_dy = (dy < 0) ? -dy : dy;
    int sx = (dx > 0) ? 1 : (dx < 0) ? -1 : 0;
    int sy = (dy > 0) ? 1 : (dy < 0) ? -1 : 0;
    int sw = g_compositor.screen_width;
    int sh = g_compositor.screen_height;

    if (abs_dx >= abs_dy) {
        int err = abs_dx / 2;
        int y = y1;
        for (int x = x1; ; x += sx) {
            gui_set_pixel(g_compositor.screen_fb, g_compositor.screen_pitch,
                          sw, sh, x, y, color, &g_compositor_fmt);
            if (x == x2) break;
            err -= abs_dy;
            if (err < 0) { y += sy; err += abs_dx; }
        }
    } else {
        int err = abs_dy / 2;
        int x = x1;
        for (int y = y1; ; y += sy) {
            gui_set_pixel(g_compositor.screen_fb, g_compositor.screen_pitch,
                          sw, sh, x, y, color, &g_compositor_fmt);
            if (y == y2) break;
            err -= abs_dx;
            if (err < 0) { x += sx; err += abs_dy; }
        }
    }
}

void drm_draw_text(int x, int y, const char *text, uint32_t color) {
    if (!g_compositor.initialized || !g_compositor.screen_fb || !text) return;
    int sw = g_compositor.screen_width;
    int sh = g_compositor.screen_height;
    int cx = x;
    for (int i = 0; text[i]; i++) {
        if (text[i] == '\n') {
            cx = x;
            y += DRM_FONT_HEIGHT;
            continue;
        }
        gui_draw_char(g_compositor.screen_fb, g_compositor.screen_pitch,
                      sw, sh, cx, y, text[i], color, &g_compositor_fmt);
        cx += DRM_FONT_WIDTH;
    }
}

void drm_draw_window_frame(struct drm_window *window) {
    if (!window) return;
    /* FIXED (v4.11.0): P0-8 — locked wrapper around gui_render_window(); the
     * compositor's own render path uses snapshot copies and calls the internal
     * helper directly, without the lock. */
    uint64_t flags = gui_lock();
    if (g_compositor.initialized && g_compositor.screen_fb &&
        gui_window_is_linked_locked(window)) {
        gui_render_window(window, window == g_compositor.active_window);
    }
    gui_unlock(flags);
}

/* ================================================================
 * Bounded rectangle fill for user-controlled geometry.
 *
 * FIXED (1.0): GUI-FILL-OOB — sys_gui_fill() passed the userspace x/y/w/h
 * straight into drm_fill_rect(), which never clips the right/bottom edge
 * (it cannot: the surface size is not a parameter).  One call such as
 * gui_fill(0, 0, 0, 0x7fffffff, 0x7fffffff, c) then wrote linearly past the
 * kmalloc'd window framebuffer, i.e. through the kernel heap.
 *
 * This wrapper reuses the compositor's clipping logic (gui_fill_rect with a
 * NULL format = kernel 32bpp BGRX buffer) so there is exactly one clipper.
 * ================================================================ */
void drm_fill_rect_bounded(void *fb, int pitch, int surface_w, int surface_h,
                           int x, int y, int w, int h, uint32_t color) {
    gui_fill_rect(fb, pitch, surface_w, surface_h, x, y, w, h, color, NULL);
}

/*
 * Raw rectangle fill (public, caller owns the buffer).
 * The surface size is unknown here, so only the negative side can be
 * clipped; the compositor and window creation paths use gui_fill_rect()
 * with explicit dimensions.  FIXED (v4.6.0): RPT-§12.2.
 */
void drm_fill_rect(void *fb, int pitch, int x, int y, int w, int h, uint32_t color) {
    if (!fb || pitch <= 0 || w <= 0 || h <= 0) return;

    int64_t x0 = x, y0 = y, w0 = w, h0 = h;
    if (x0 < 0) { w0 += x0; x0 = 0; }
    if (y0 < 0) { h0 += y0; y0 = 0; }
    if (w0 <= 0 || h0 <= 0) return;

    for (int64_t row = 0; row < h0; row++) {
        uint32_t *dst = (uint32_t *)((uint8_t *)fb
                         + (uint32_t)(y0 + row) * (uint32_t)pitch
                         + (uint32_t)x0 * 4);
        for (int64_t col = 0; col < w0; col++) dst[col] = color;
    }
}

struct drm_compositor *drm_get_compositor(void) {
    return g_compositor.initialized ? &g_compositor : NULL;
}

/* ================================================================
 * L3: compositor availability
 *
 * The windowing syscalls must fail cleanly (ENODEV) instead of drawing into
 * a NULL surface when the firmware booted us in text mode.
 * ================================================================ */
int g_compositor_ready(void) {
    return g_compositor.initialized ? 1 : 0;
}

/* L3: does the focused window have a user-space client attached?  The
 * keyboard driver asks this to decide between "typing goes to the app" and
 * "typing goes to the kernel shell".
 * FIXED (v4.11.0): P0-8 — evaluated under g_gui_lock (IRQ1 may call it). */
int drm_keyboard_focus_owned(void) {
    extern int gui_window_has_client(struct drm_window *win);
    int owned = 0;
    uint64_t flags = gui_lock();
    if (g_compositor.initialized && g_compositor.active_window) {
        owned = gui_window_has_client(g_compositor.active_window);
    }
    gui_unlock(flags);
    return owned;
}
