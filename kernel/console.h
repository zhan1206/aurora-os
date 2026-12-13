/*
 * console.h - VGA text mode console with ANSI escape support
 *
 * Also supports framebuffer-based console when booted via UEFI GOP.
 */
#ifndef CONSOLE_H
#define CONSOLE_H

#include <stddef.h>
#include <stdint.h>

#define ROWS 25
#define COLS 80

/* FIXED (v4.6.0): RPT-§15.1 — the VGA constants ROWS/COLS are only the
 * geometry of the text-mode fallback.  The framebuffer console can be
 * 128x48 or smaller than 80x25, so cell bounds must come from the active
 * console.  Callers that lay out screens (panic, boot UI) use these. */
int console_get_rows(void);
int console_get_cols(void);

/* VGA 16-color palette */
enum vga_color {
    VGA_BLACK        = 0,
    VGA_BLUE         = 1,
    VGA_GREEN        = 2,
    VGA_CYAN         = 3,
    VGA_RED          = 4,
    VGA_MAGENTA      = 5,
    VGA_BROWN        = 6,
    VGA_LIGHT_GREY   = 7,
    VGA_DARK_GREY    = 8,
    VGA_LIGHT_BLUE   = 9,
    VGA_LIGHT_GREEN  = 10,
    VGA_LIGHT_CYAN   = 11,
    VGA_LIGHT_RED    = 12,
    VGA_LIGHT_MAGENTA= 13,
    VGA_YELLOW       = 14,
    VGA_WHITE        = 15,
};

/* ANSI→VGA color mapping for 16 standard colors */
#define ANSI_BLACK   0
#define ANSI_RED     1
#define ANSI_GREEN   2
#define ANSI_YELLOW  3
#define ANSI_BLUE    4
#define ANSI_MAGENTA 5
#define ANSI_CYAN    6
#define ANSI_WHITE   7

/* Initialize VGA text mode console */
void console_init(void);

/* Initialize framebuffer-based console (for UEFI GOP boot).
 *
 * FIXED (v4.7.9): the real GOP mode can be 24bpp or an arbitrary BitMask
 * layout; the loader publishes the channel masks/positions, the pixel format
 * and the true pitch, and the console must honour them instead of assuming
 * 32bpp BGRA (v4.7.5 report §6.6). */
void console_init_fb(uint64_t fb_addr, uint32_t width, uint32_t height,
                     uint32_t pitch, uint32_t bpp, uint8_t pixel_format,
                     uint8_t red_mask_size, uint8_t red_mask_pos,
                     uint8_t green_mask_size, uint8_t green_mask_pos,
                     uint8_t blue_mask_size, uint8_t blue_mask_pos);

void console_putc(char c);
void console_write(const char *s);
/* FIXED (v4.7.0): mask typed characters (password entry).  While enabled the
 * line editor echoes '*' and ignores escape/arrow editing. */
void console_set_echo_mask(int on);

/* Raw cell write with explicit VGA attribute */
void console_putc_attr(int row, int col, char c, uint8_t attr);

/* Write string with ANSI escape sequence parsing */
void console_write_ansi(const char *s);

/* Cursor control */
void console_set_cursor(int row, int col);
void console_get_cursor(int *row, int *col);
void console_hide_cursor(void);
void console_show_cursor(void);

/* Screen control */
void console_clear(void);
void console_clear_to_end(void);
void console_set_fg(uint8_t color);
void console_set_bg(uint8_t color);
void console_reset_attr(void);

/* Get current VGA attribute */
uint8_t console_get_attr(void);

/* Input */
void console_input_char(char c);
int  console_getline(char *buf, size_t buflen);
int  console_has_input(void);
/* FIXED (v4.12.0): §6.A A1 — bytes the console can hand out now (queued line
 * lengths + the line under edit).  FIONREAD reports this instead of 0/1. */
int  console_available_bytes(void);
void console_poll_serial(void); /* FIXED (v4.5.1): P0-USHELL — feed serial RX into the editor */

/*
 * FIXED (v4.6.0): RPT-§15.1 — the line-editor state was protected by a
 * plain spin_lock shared with keyboard IRQ context.  The MCS lock treats
 * same-CPU re-entry as *recursion* and lets the interrupt straight into
 * the critical section, so a keystroke IRQ could corrupt inbuf/cursor
 * while a task was editing.  Driver side (keyboard.c) now takes the
 * editor state through console_input_char(), which itself uses the
 * irqsave form below; these two helpers are the public protocol for any
 * other caller that must hold the input lock across several editor
 * operations.  Always pair them.
 */
void console_input_lock_irqsave(unsigned long *flags);
void console_input_unlock_irqrestore(unsigned long flags);

/* FIXED (v4.5.1): P1-CONSOLE-WAKE — a blocked console reader registers
 * itself here; when a line becomes ready the wake callback fires so the
 * reader task can be re-READIED (sys_read's fd-0 path).  At most one
 * reader is supported (single foreground console consumer). */
void console_register_reader(void *task, void (*wake)(void *task));
void console_set_history_callback(void (*cb)(int direction));
void console_set_tab_complete_callback(void (*cb)(void));
void console_replace_line(const char *new_text);
const char *console_get_current_line(void);

/* Output redirection (for shell > / >> operators with built-in commands) */
void console_redirect_begin(void);
void console_redirect_end(char *buf, size_t bufsize, size_t *out_len);
int  console_redirect_active(void);

/* Integer to string output */
void console_write_itoa(int value);

#endif
