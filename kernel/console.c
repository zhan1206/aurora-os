/*
 * console.c - VGA text mode console with ANSI escape support
 *
 * Uses theme.h design tokens for default visual attributes.
 * When booted via UEFI GOP, uses framebuffer-based console.
 */
#include "console.h"
#include "fb_format.h"
#include "include/log.h"
#include "include/portio.h"
#include "include/theme.h"
#include "smp.h"
#include "mcs_lock.h"   /* FIXED (v4.12.0): P1-1 — CLI-first irqsave pair */
#include <stdint.h>
#include <string.h>

#define VGA_BUF ((volatile uint16_t *)0xB8000)

/*
 * FIXED (v4.11.0): P1-1 — console lock discipline.
 *
 * The console locks used to be taken with spin_lock_irqsave_ex(), i.e. cli
 * first and then spin: a CPU waiting on the console lock sat with interrupts
 * disabled and could not answer a TLB-shootdown IPI, which is exactly the
 * failure mode pagetable.c fixed in v4.7.5 by acquiring the lock BEFORE
 * masking interrupts.  These wrappers apply the same discipline here.
 *
 * It stays deadlock-free with IRQ re-entry because the window between
 * spin_lock() and mcs_irq_save() is a couple of instructions, the critical
 * section has not touched any state yet, and the MCS lock identifies the
 * interrupting IRQ as the same owner and admits it as a recursion.  In IRQ
 * context IF is already 0, so the two forms are identical there.
 */
/*
 * FIXED (v4.12.0): P1-1 (unification half) — these wrappers used "acquire,
 * then CLI".  They are now thin aliases of mcs_lock.h's CLI-first pair, so
 * the console path and the generic primitive have one ordering.  See the
 * long note in mem.c: the "lock then cli" order lets an IRQ that lands in the
 * one-instruction window be mistaken for a recursive acquisition (MCS keys
 * the holder on the current task, which an interrupt does not change) and it
 * walks into the critical section.  Console output is reachable from IRQ
 * context (log_printf from handlers), so this lock is exactly the case where
 * that window matters.
 */
static inline uint64_t console_lock_irqsave(spinlock_t *lock) {
    return spin_lock_irqsave_ex(lock);
}

static inline void console_unlock_irqrestore(spinlock_t *lock, uint64_t flags) {
    spin_unlock_irqrestore_ex(lock, flags);
}

/* Default VGA attribute: light grey text on black background */
#define DEFAULT_VGA_ATTR  ((uint8_t)((VGA_BLACK << 4) | VGA_LIGHT_GREY))

static int cursor_row = 0;
static int cursor_col = 0;
static int cursor_visible = 1;
static uint8_t current_attr = DEFAULT_VGA_ATTR;

/* ================================================================
 * Console output redirection buffer
 *
 * When active, all console_write/console_putc output is captured
 * in a kernel buffer instead of being written to the screen.
 * Used by the shell for implementing > and >> redirection with
 * built-in commands.  Maximum capture size is 64 KiB.
 * ================================================================ */
#define CONSOLE_REDIRECT_BUF_SIZE 65536
static char  *g_redirect_buf = NULL;
static size_t g_redirect_len = 0;
static int    g_redirect_active = 0;

/*
 * FIXED (v4.11.0): P2-41 — console_write (printk) and console_write_ansi
 * (the shell's ANSI-coloured output) mutate the same cursor/attribute state
 * and the same cells.  They now share this lock, so a printk line can no
 * longer be torn by an ANSI write (or vice versa).  Declared up here because
 * the redirection API below uses it too.
 */
static spinlock_t console_write_lock = {0};

/*
 * FIXED (v4.13.0): AUDIT-P0-3 — the redirection state (active flag, buffer
 * pointer, length) used to be mutated by console_redirect_end() under
 * console_write_lock, while console_putc() read/wrote the same buffer with
 * NO lock at all (console_putc is also reached from console_write() while
 * console_write_lock is held, and directly from the line editor / itoa).
 * On SMP, an AP running redirect_end() could kfree the 64 KiB buffer while
 * a BSP producer that had just passed the active check wrote into it — a
 * heap UAF write.  The redirection buffer now has its own short-held lock:
 *  - console_putc() captures a character under it and releases it at once;
 *  - redirect_end() clears active, copies the text and detaches the buffer
 *    under the lock, then frees the detached buffer outside the lock
 *    (kmalloc/kfree are not called with a spinlock held);
 *  - redirect_begin() allocates before taking the lock.
 * Lock order: console_write_lock -> console_redirect_lock (putc called from
 * console_write); begin/end take only the redirection lock, so no cycle.
 */
static spinlock_t console_redirect_lock = {0};

void console_redirect_begin(void) {
    extern void *kmalloc(size_t size);
    extern void kfree(void *ptr);
    char *nb = (char *)kmalloc(CONSOLE_REDIRECT_BUF_SIZE);
    uint64_t irq = console_lock_irqsave(&console_redirect_lock);
    if (nb && !g_redirect_buf) g_redirect_buf = nb;
    else if (g_redirect_buf) { /* already have a buffer: free the new one below */ }
    if (g_redirect_buf) {
        g_redirect_len = 0;
        g_redirect_active = 1;
    }
    int spare = (nb && g_redirect_buf != nb);
    console_unlock_irqrestore(&console_redirect_lock, irq);
    if (spare) kfree(nb);
}

/*
 * FIXED (v4.11.0): P3 — the 64 KiB capture buffer had no release path: once
 * a shell redirection had been used the allocation stayed for the lifetime of
 * the machine.  The end of a redirection is the natural release point (the
 * text has been copied into the caller's buffer by then), so the buffer is
 * freed here and re-allocated by the next console_redirect_begin().
 * FIXED (v4.13.0): AUDIT-P0-3 — the buffer is detached under the redirection
 * lock and freed after the unlock, so no producer can still be inside it.
 */
void console_redirect_end(char *buf, size_t bufsize, size_t *out_len) {
    extern void kfree(void *ptr);
    uint64_t irq = console_lock_irqsave(&console_redirect_lock);
    g_redirect_active = 0;
    if (out_len) *out_len = g_redirect_len;
    if (buf && bufsize > 0 && g_redirect_buf && g_redirect_len > 0) {
        size_t copy = g_redirect_len;
        if (copy >= bufsize) copy = bufsize - 1;
        for (size_t i = 0; i < copy; i++) buf[i] = g_redirect_buf[i];
        buf[copy] = '\0';
    }
    g_redirect_len = 0;
    char *old = g_redirect_buf;
    g_redirect_buf = NULL;
    console_unlock_irqrestore(&console_redirect_lock, irq);
    if (old) kfree(old);
}

int console_redirect_active(void) {
    return __atomic_load_n(&g_redirect_active, __ATOMIC_ACQUIRE);
}

/* ================================================================
 * Framebuffer state (for UEFI GOP boot)
 *
 * FIXED (v4.7.9): the raw geometry (address/width/height/pitch/bpp) is no
 * longer duplicated here — g_fb_fmt is the single source of truth and every
 * pixel operation goes through fb_format.c, which understands bpp, masks and
 * pitch.  Only the text-cell grid stays separate.
 * ================================================================ */
static int      g_use_fb = 0;            /* 1 = framebuffer, 0 = VGA */
static uint32_t g_fb_cols = 80;          /* text columns */
static uint32_t g_fb_rows = 25;          /* text rows */

/* Font dimensions */
#define FB_FONT_W  8
#define FB_FONT_H  16

/* ================================================================
 * 8x16 bitmap font (ASCII 32-126, 95 characters)
 *
 * Each character is 16 bytes, each byte is one row of 8 pixels.
 * Bit 7 (MSB) = leftmost pixel, bit 0 = rightmost pixel.
 * ================================================================ */
static const uint8_t font_8x16[95][16] = {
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
    /* 84 'T' */ {0x00,0x00,0x7E,0x7E,0x5A,0x18,0x18,0x18,0x18,0x18,0x18,0x3C,0x00,0x00,0x00,0x00},
    /* 85 'U' */ {0x00,0x00,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00,0x00,0x00,0x00},
    /* 86 'V' */ {0x00,0x00,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0x6C,0x38,0x10,0x00,0x00,0x00,0x00},
    /* 87 'W' */ {0x00,0x00,0xC6,0xC6,0xC6,0xC6,0xD6,0xD6,0xD6,0xFE,0xEE,0x6C,0x00,0x00,0x00,0x00},
    /* 88 'X' */ {0x00,0x00,0xC6,0xC6,0x6C,0x7C,0x38,0x38,0x7C,0x6C,0xC6,0xC6,0x00,0x00,0x00,0x00},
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
    /* 102 'f' */ {0x00,0x00,0x38,0x6C,0x64,0x60,0xF0,0x60,0x60,0x60,0x60,0xF0,0x00,0x00,0x00,0x00},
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

/*
 * Framebuffer helpers.
 *
 * FIXED (v4.7.9): the drawing primitives are the generic, format-aware ones
 * from fb_format.c.  The console used to write raw 32-bit words at
 * x * 4 and copy 32-bit words when scrolling, which is only correct for
 * 32bpp BGRA: on a real machine that boots GOP in 24bpp every pixel was
 * written at the wrong offset (rows drifted) and the scroll copied the
 * wrong bytes (v4.7.5 report §6.6).  fb_format.c understands bpp, the
 * channel masks and the pitch, so the same console code now renders
 * correctly on 32bpp, 24bpp and 16bpp GOP modes.
 */
static struct fb_format g_fb_fmt;   /* active GOP framebuffer layout */

static void con_fb_put_pixel(uint32_t x, uint32_t y, uint32_t color) {
    fb_put_pixel(&g_fb_fmt, x, y, color);
}

static void con_fb_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                             uint32_t color) {
    fb_fill_rect(&g_fb_fmt, x, y, w, h, color);
}

/* ================================================================
 * Framebuffer helper: draw a character at cell position
 * ================================================================ */
static void fb_draw_char(int col, int row, char c, uint32_t fg, uint32_t bg) {
    int px = col * FB_FONT_W;
    int py = row * FB_FONT_H;

    /* Draw background */
    con_fb_fill_rect((uint32_t)px, (uint32_t)py, FB_FONT_W, FB_FONT_H, bg);

    if (c < 32 || c > 126) return;

    const uint8_t *glyph = font_8x16[c - 32];
    for (int gy = 0; gy < FB_FONT_H; gy++) {
        uint8_t row_bits = glyph[gy];
        for (int gx = 0; gx < FB_FONT_W; gx++) {
            if (row_bits & (0x80 >> gx)) {
                con_fb_put_pixel((uint32_t)(px + gx), (uint32_t)(py + gy), fg);
            }
        }
    }
}

/* ================================================================
 * Framebuffer helper: scroll up one line
 * ================================================================ */
static void fb_scroll_up(void) {
    fb_console_scroll_up(&g_fb_fmt, FB_FONT_H, g_fb_rows, g_fb_cols, 0x00000000);
}

/* ================================================================
 * Framebuffer: update hardware cursor (no-op for framebuffer)
 * ================================================================ */
static void fb_update_cursor(void) {
    /* Framebuffer cursor is drawn as part of the character cell.
     * We could draw a blinking underline, but for now this is a no-op. */
}

/* ================================================================
 * Framebuffer: initialize console
 * ================================================================ */
void console_init_fb(uint64_t fb_addr, uint32_t width, uint32_t height,
                     uint32_t pitch, uint32_t bpp, uint8_t pixel_format,
                     uint8_t red_mask_size, uint8_t red_mask_pos,
                     uint8_t green_mask_size, uint8_t green_mask_pos,
                     uint8_t blue_mask_size, uint8_t blue_mask_pos) {
    fb_format_init(&g_fb_fmt, fb_addr, width, height, pitch, bpp,
                   pixel_format, red_mask_size, red_mask_pos,
                   green_mask_size, green_mask_pos,
                   blue_mask_size, blue_mask_pos);

    if (!fb_format_valid(&g_fb_fmt)) {
        /*
         * The firmware gave a mode the kernel cannot draw through a linear
         * framebuffer (e.g. PixelBltOnly, or a bpp the layer does not
         * support).  Do not scribble a guessed layout into it: keep the
         * serial console and say why.
         */
        g_use_fb = 0;
        log_printf(LOG_LEVEL_WARN,
                   "console: unsupported GOP pixel format (bpp=%u fmt=%u); "
                   "serial console only\n",
                   (unsigned)bpp, (unsigned)pixel_format);
        return;
    }

    g_use_fb = 1;

    /* Calculate text dimensions.
     * FIXED (v4.6.0): RPT-§15.1 — the old code forced fb consoles up to
     * at least 80x25 cells.  On a GOP mode smaller than 640x400 that
     * claimed more cells than the framebuffer has pixels and the cell
     * writer wrote past the end of the screen; the true cell count is
     * the floor of the pixel size divided by the font size (with a
     * minimum of one so the console is always usable). */
    g_fb_cols = width / FB_FONT_W;
    g_fb_rows = height / FB_FONT_H;
    if (g_fb_cols == 0) g_fb_cols = 1;
    if (g_fb_rows == 0) g_fb_rows = 1;

    /* Clear screen to black */
    fb_clear_screen(&g_fb_fmt, 0x00000000);

    cursor_row = 0;
    cursor_col = 0;
    current_attr = 0x07;
    cursor_visible = 1;

    log_printf(LOG_LEVEL_INFO,
               "console: framebuffer %ux%u %ubpp pitch=%u fmt=%u "
               "(R%u@%u G%u@%u B%u@%u), %dx%d text cells\n",
               (unsigned)width, (unsigned)height, (unsigned)bpp,
               (unsigned)pitch, (unsigned)pixel_format,
               (unsigned)red_mask_size, (unsigned)red_mask_pos,
               (unsigned)green_mask_size, (unsigned)green_mask_pos,
               (unsigned)blue_mask_size, (unsigned)blue_mask_pos,
               (int)g_fb_cols, (int)g_fb_rows);
}

/* ================================================================
 * Hardware cursor
 * ================================================================ */
static void update_hw_cursor(void) {
    if (g_use_fb) {
        fb_update_cursor();
        return;
    }
    uint16_t pos = (uint16_t)(cursor_row * COLS + cursor_col);
    outb(0x3D4, 0x0F);
    outb(0x3D5, (uint8_t)(pos & 0xFF));
    outb(0x3D4, 0x0E);
    outb(0x3D5, (uint8_t)((pos >> 8) & 0xFF));
}

/* ================================================================
 * VGA/framebuffer output spinlock
 *
 * Protects all writes to the VGA buffer and framebuffer from
 * concurrent access on multi-CPU systems. Without this lock,
 * simultaneous console output from multiple cores can cause
 * screen corruption.
 *
 * NOTE: spinlock_t is defined in sched.h (included via smp.h).
 * ================================================================ */

static spinlock_t console_out_lock = {0};

/* Console output is reachable from interrupt context: the timer handler
 * can emit diagnostics, and any log line printed from an IRQ handler
 * would otherwise re-enter this lock while the interrupted frame holds
 * it — a self-deadlock that froze BOTH CPUs on the first cross-core
 * console write (v3 audit V-03).  put_cell_raw() therefore takes the
 * lock with interrupts disabled and restores IF before returning. */

/* ================================================================
 * Cell operations
 * ================================================================ */
static void put_cell_raw(int r, int c, char ch, uint8_t attr) {
    /* FIXED (v4.3.0): NEW-23 VGA-BOUNDS — bounds check cursor position
     * before writing to VGA buffer to prevent buffer overflow.
     * FIXED (v4.6.0): RPT-§15.1 — the bound must be the ACTIVE console
     * geometry: the framebuffer can be 128x48 (old code silently dropped
     * every cell past column 80) or smaller than 80x25 (old code wrote
     * past the framebuffer). */
    int max_rows = g_use_fb ? (int)g_fb_rows : ROWS;
    int max_cols = g_use_fb ? (int)g_fb_cols : COLS;
    if (r < 0 || r >= max_rows || c < 0 || c >= max_cols) return;

    uint64_t irq = console_lock_irqsave(&console_out_lock);
    if (g_use_fb) {
        /* Convert VGA attribute to framebuffer colors */
        uint8_t fg_idx = attr & 0x0F;
        uint8_t bg_idx = (attr >> 4) & 0x0F;

        /* VGA 16-color palette to RGB */
        static const uint32_t vga_palette[16] = {
            0x00000000, /* 0: Black */
            0x000000AA, /* 1: Blue */
            0x0000AA00, /* 2: Green */
            0x0000AAAA, /* 3: Cyan */
            0x00AA0000, /* 4: Red */
            0x00AA00AA, /* 5: Magenta */
            0x00AA5500, /* 6: Brown */
            0x00AAAAAA, /* 7: Light Grey */
            0x00555555, /* 8: Dark Grey */
            0x005555FF, /* 9: Light Blue */
            0x0055FF55, /* 10: Light Green */
            0x0055FFFF, /* 11: Light Cyan */
            0x00FF5555, /* 12: Light Red */
            0x00FF55FF, /* 13: Light Magenta */
            0x00FFFF55, /* 14: Yellow */
            0x00FFFFFF, /* 15: White */
        };

        uint32_t fg = vga_palette[fg_idx];
        uint32_t bg = vga_palette[bg_idx];

        fb_draw_char(c, r, ch, fg, bg);
        console_unlock_irqrestore(&console_out_lock, irq);
        return;
    }

    int idx = r * COLS + c;
    VGA_BUF[idx] = (uint16_t)ch | ((uint16_t)attr << 8);
    console_unlock_irqrestore(&console_out_lock, irq);
}

int console_get_rows(void) {
    return g_use_fb ? (int)g_fb_rows : ROWS;
}

int console_get_cols(void) {
    return g_use_fb ? (int)g_fb_cols : COLS;
}

void console_putc_attr(int row, int col, char c, uint8_t attr) {
    if (row < 0 || row >= console_get_rows() || col < 0 || col >= console_get_cols())
        return;
    put_cell_raw(row, col, c, attr);
}

static void scroll_up(void) {
    /* FIXED (v4.6.0): RPT-§15.1 — scrolling rewrote the whole screen
     * without console_out_lock, so an interrupt that printed a cell in
     * the middle of the row move could be erased/moved to the wrong row
     * (visible tearing).  Take the same lock the cell writer takes. */
    uint64_t irq = console_lock_irqsave(&console_out_lock);

    if (g_use_fb) {
        fb_scroll_up();
        console_unlock_irqrestore(&console_out_lock, irq);
        return;
    }

    /* Use memcpy for bulk row move (160 bytes per row) */
    for (int r = 1; r < ROWS; ++r) {
        memcpy((uint16_t *)&VGA_BUF[(r-1)*COLS],
               (const uint16_t *)&VGA_BUF[r*COLS],
               COLS * sizeof(uint16_t));
    }
    /* Clear last row */
    uint16_t blank = (uint16_t)' ' | ((uint16_t)current_attr << 8);
    for (int c = 0; c < COLS; ++c) {
        VGA_BUF[(ROWS-1)*COLS + c] = blank;
    }
    console_unlock_irqrestore(&console_out_lock, irq);
}

/* ================================================================
 * Cursor control
 * ================================================================ */
void console_set_cursor(int row, int col) {
    int max_rows = g_use_fb ? (int)g_fb_rows : ROWS;
    int max_cols = g_use_fb ? (int)g_fb_cols : COLS;
    if (row < 0) row = 0;
    if (row >= max_rows) row = max_rows - 1;
    if (col < 0) col = 0;
    if (col >= max_cols) col = max_cols - 1;
    cursor_row = row;
    cursor_col = col;
    if (cursor_visible) update_hw_cursor();
}

void console_get_cursor(int *row, int *col) {
    if (row) *row = cursor_row;
    if (col) *col = cursor_col;
}

void console_hide_cursor(void) {
    cursor_visible = 0;
    if (g_use_fb) return;
    outb(0x3D4, 0x0A);
    outb(0x3D5, 0x20);
}

void console_show_cursor(void) {
    cursor_visible = 1;
    if (g_use_fb) return;
    outb(0x3D4, 0x0A);
    outb(0x3D5, 0x00);
    update_hw_cursor();
}

/* ================================================================
 * Screen control
 * ================================================================ */
void console_clear(void) {
    /*
     * FIXED (v4.11.0): P2-41 — the whole-screen clear (and the cursor reset
     * that belongs to it) must be atomic against the per-cell writers,
     * otherwise an IRQ-context log line printed during the clear can be
     * erased half-way through the screen and the cursor left inconsistent.
     */
    uint64_t irq = console_lock_irqsave(&console_out_lock);
    if (g_use_fb) {
        fb_clear_screen(&g_fb_fmt, 0x00000000);
        cursor_row = 0; cursor_col = 0;
        console_unlock_irqrestore(&console_out_lock, irq);
        return;
    }
    /* Optimized: use bulk memset-like fill instead of nested loops */
    uint16_t fill = (uint16_t)' ' | ((uint16_t)current_attr << 8);
    for (int i = 0; i < ROWS * COLS; ++i)
        VGA_BUF[i] = fill;
    cursor_row = 0; cursor_col = 0;
    update_hw_cursor();
    console_unlock_irqrestore(&console_out_lock, irq);
}

void console_clear_to_end(void) {
    if (g_use_fb) {
        int max_cols = (int)g_fb_cols;
        for (int c = cursor_col; c < max_cols; c++)
            put_cell_raw(cursor_row, c, ' ', current_attr);
        for (int r = cursor_row + 1; r < (int)g_fb_rows; r++)
            for (int c = 0; c < max_cols; c++)
                put_cell_raw(r, c, ' ', current_attr);
        return;
    }
    uint16_t fill = (uint16_t)' ' | ((uint16_t)current_attr << 8);
    int r = cursor_row, c = cursor_col;

    /* Clear rest of current row */
    for (; c < COLS; ++c)
        put_cell_raw(r, c, ' ', current_attr);

    /* Bulk-fill remaining rows */
    for (r = cursor_row + 1; r < ROWS; ++r) {
        for (c = 0; c < COLS; ++c)
            VGA_BUF[r * COLS + c] = fill;
    }
}

void console_set_fg(uint8_t color) {
    current_attr = (current_attr & 0xF0) | (color & 0x0F);
}

void console_set_bg(uint8_t color) {
    current_attr = (current_attr & 0x0F) | ((color & 0x0F) << 4);
}

void console_reset_attr(void) {
    current_attr = 0x07;
}

uint8_t console_get_attr(void) {
    return current_attr;
}

/* ================================================================
 * Character output
 * ================================================================ */

void console_putc(char c) {
    /* If redirection is active, capture output to buffer instead of screen.
     * FIXED (v4.13.0): AUDIT-P0-3 — capture under the redirection lock (the
     * same lock redirect_end() uses to clear active and detach the buffer). */
    {
        uint64_t rirq = console_lock_irqsave(&console_redirect_lock);
        if (g_redirect_active && g_redirect_buf) {
            if (g_redirect_len < CONSOLE_REDIRECT_BUF_SIZE - 1) {
                g_redirect_buf[g_redirect_len++] = c;
            }
            console_unlock_irqrestore(&console_redirect_lock, rirq);
            return;
        }
        console_unlock_irqrestore(&console_redirect_lock, rirq);
    }

    /* FIXED (v4.5.1): P0-SERIAL-MIRROR — echo the character to COM1 so
     * a serial terminal (QEMU -nographic) sees the console output. */
    {
        extern int console_serial_mirror;
        extern void serial_echo(char c);
        if (console_serial_mirror) serial_echo(c);
    }

    int max_cols = g_use_fb ? (int)g_fb_cols : COLS;
    int max_rows = g_use_fb ? (int)g_fb_rows : ROWS;

    if (c == '\n') {
        cursor_col = 0; cursor_row++;
        if (cursor_row >= max_rows) { scroll_up(); cursor_row = max_rows - 1; }
        if (cursor_visible) update_hw_cursor();
        return;
    }
    if (c == '\r') { cursor_col = 0; if (cursor_visible) update_hw_cursor(); return; }
    if (c == '\b') {
        if (cursor_col > 0) {
            cursor_col--;
            put_cell_raw(cursor_row, cursor_col, ' ', current_attr);
        }
        if (cursor_visible) update_hw_cursor();
        return;
    }
    if (c == '\t') {
        int spaces = 8 - (cursor_col % 8);
        for (int i = 0; i < spaces; ++i) console_putc(' ');
        return;
    }
    put_cell_raw(cursor_row, cursor_col, c, current_attr);
    cursor_col++;
    if (cursor_col >= max_cols) {
        cursor_col = 0; cursor_row++;
        if (cursor_row >= max_rows) { scroll_up(); cursor_row = max_rows - 1; }
    }
    if (cursor_visible) update_hw_cursor();
}

/* FIXED (v4.3.0): NEW-24 CONSOLE-LOCK — separate lock for console_write
 * to prevent interleaved SMP console output without deadlocking with
 * the per-cell console_out_lock used by put_cell_raw.
 * FIXED (v4.11.0): P2-41 — the lock itself is declared above the
 * redirection API so redirect_begin/end can serialize against writers. */

void console_write(const char *s) {
    /* IRQ-safe for the same reason as console_out_lock. */
    uint64_t irq = console_lock_irqsave(&console_write_lock);
    for (size_t i = 0; s && s[i]; ++i) console_putc(s[i]);
    console_unlock_irqrestore(&console_write_lock, irq);
}

/* ================================================================
 * console_write_itoa: Write an integer to the console as decimal.
 * Used by shell for outputting numeric values.
 * ================================================================ */
void console_write_itoa(int value) {
    if (value == 0) {
        console_putc('0');
        return;
    }
    /* FIXED (v4.6.0): RPT-§15.1 — `value = -value` for INT_MIN is signed
     * overflow (UB).  Convert through unsigned arithmetic instead. */
    uint64_t uv;
    if (value < 0) {
        console_putc('-');
        uv = (uint64_t)(-(value + 1)) + 1ULL;
    } else {
        uv = (uint64_t)value;
    }
    char buf[12];
    int i = 0;
    while (uv > 0 && i < (int)sizeof(buf)) {
        buf[i++] = (char)('0' + (int)(uv % 10));
        uv /= 10;
    }
    while (i > 0) {
        console_putc(buf[--i]);
    }
}

/* ================================================================
 * ANSI escape sequence parser
 *
 * Supported sequences:
 *   ESC [ n m        — SGR (Select Graphic Rendition)
 *   ESC [ n A/B/C/D  — Cursor up/down/forward/back
 *   ESC [ n ; m H/f  — Cursor position
 *   ESC [ 2 J        — Clear screen
 *   ESC [ K          — Clear to end of line
 *   ESC [ ? 25 l/h   — Hide/show cursor
 *   ESC [ s/u        — Save/restore cursor position
 * ================================================================ */
void console_write_ansi(const char *s) {
    if (!s) return;
    /*
     * FIXED (v4.11.0): P2-41 — the ANSI parser mutates cursor_row/col,
     * current_attr and the cells with no lock at all, while printk can run
     * concurrently from any CPU/IRQ.  Serialize the whole escape sequence
     * against console_write() with the shared console write lock (a sequence
     * is one logical write; interleaving a printk line inside it produced
     * torn SGR state and misplaced cells).
     */
    uint64_t irq = console_lock_irqsave(&console_write_lock);
    int saved_row = 0, saved_col = 0;
    int max_rows = g_use_fb ? (int)g_fb_rows : ROWS;
    int max_cols = g_use_fb ? (int)g_fb_cols : COLS;

    while (*s) {
        if (*s == '\x1b' && s[1] == '[') {
            s += 2; /* skip ESC [ */
            /* Parse numeric parameters */
            int params[4] = {0, 0, 0, 0};
            int np = 0;
            int has_qmark = 0;

            if (*s == '?') { has_qmark = 1; s++; }

            while (*s >= '0' && *s <= '9') {
                params[np] = (params[np] < 100000) ? (params[np] * 10 + (*s - '0')) : params[np]; /* FIXED v4.13.0: P2-33 saturate */
                s++;
            }
            while (*s == ';' && np < 3) {
                np++; s++;
                while (*s >= '0' && *s <= '9') {
                    params[np] = (params[np] < 100000) ? (params[np] * 10 + (*s - '0')) : params[np]; /* FIXED v4.13.0: P2-33 saturate */
                    s++;
                }
            }

            char cmd = *s;
            if (cmd) s++;

            switch (cmd) {
                case 'm': /* SGR */
                    for (int i = 0; i <= np; ++i) {
                        int p = params[i];
                        if (p == 0) console_reset_attr();
                        else if (p == 1) current_attr |= 0x08; /* bold→bright */
                        else if (p >= 30 && p <= 37) {
                            current_attr = (current_attr & 0xF0) | (uint8_t)(p - 30);
                        }
                        else if (p >= 40 && p <= 47) {
                            current_attr = (current_attr & 0x0F) | (uint8_t)((p - 40) << 4);
                        }
                        else if (p >= 90 && p <= 97) {
                            current_attr = (current_attr & 0xF0) | (uint8_t)(p - 90 + 8);
                        }
                        else if (p >= 100 && p <= 107) {
                            current_attr = (current_attr & 0x0F) | (uint8_t)((p - 100 + 8) << 4);
                        }
                    }
                    break;

                case 'A': /* cursor up */
                    cursor_row -= (params[0] > 0 ? params[0] : 1);
                    if (cursor_row < 0) cursor_row = 0;
                    if (cursor_visible) update_hw_cursor();
                    break;

                case 'B': /* cursor down */
                    cursor_row += (params[0] > 0 ? params[0] : 1);
                    if (cursor_row >= max_rows) cursor_row = max_rows - 1;
                    if (cursor_visible) update_hw_cursor();
                    break;

                case 'C': /* cursor forward */
                    cursor_col += (params[0] > 0 ? params[0] : 1);
                    if (cursor_col >= max_cols) cursor_col = max_cols - 1;
                    if (cursor_visible) update_hw_cursor();
                    break;

                case 'D': /* cursor back */
                    cursor_col -= (params[0] > 0 ? params[0] : 1);
                    if (cursor_col < 0) cursor_col = 0;
                    if (cursor_visible) update_hw_cursor();
                    break;

                case 'H': case 'f': /* cursor position (1-based) */
                    cursor_row = (params[0] > 0 ? params[0] - 1 : 0);
                    cursor_col = (np >= 1 && params[1] > 0 ? params[1] - 1 : 0);
                    if (cursor_row >= max_rows) cursor_row = max_rows - 1;
                    if (cursor_col >= max_cols) cursor_col = max_cols - 1;
                    if (cursor_visible) update_hw_cursor();
                    break;

                case 'J': /* erase display */
                    if (params[0] == 2) console_clear();
                    break;

                case 'K': /* erase line to end */
                    for (int c = cursor_col; c < max_cols; ++c)
                        put_cell_raw(cursor_row, c, ' ', current_attr);
                    break;

                case 's': /* save cursor */
                    saved_row = cursor_row;
                    saved_col = cursor_col;
                    break;

                case 'u': /* restore cursor */
                    cursor_row = saved_row;
                    cursor_col = saved_col;
                    if (cursor_visible) update_hw_cursor();
                    break;

                case 'h': /* set mode */
                    if (has_qmark && params[0] == 25) console_show_cursor();
                    break;

                case 'l': /* reset mode */
                    if (has_qmark && params[0] == 25) console_hide_cursor();
                    break;

                default:
                    break;
            }
        } else {
            console_putc(*s++);
        }
    }
    console_unlock_irqrestore(&console_write_lock, irq);
}

/* ================================================================
 * Init
 * ================================================================ */

/* Input buffer lock (declared before console_init which uses it) */
static spinlock_t inbuf_lock;     /* protects inbuf from SMP concurrent access */

void console_init(void) {
    uint16_t fill = (uint16_t)' ' | ((uint16_t)0x07 << 8);
    for (int i = 0; i < ROWS * COLS; ++i) VGA_BUF[i] = fill;
    cursor_row = 0; cursor_col = 0;
    current_attr = 0x07;
    spin_init(&inbuf_lock);
    update_hw_cursor();
}

/* ================================================================
 * Input with line editing (escape sequence support)
 *
 * Supports:
 *   - Left/Right arrows, Home/End for cursor movement
 *   - Backspace / Delete for character removal
 *   - Insert character at cursor position
 *   - Escape sequence parsing via simple state machine
 *
 * Escape sequences recognized:
 *   ESC [ A     — Up arrow (history)
 *   ESC [ B     — Down arrow (history)
 *   ESC [ C     — Right arrow
 *   ESC [ D     — Left arrow
 *   ESC [ H     — Home
 *   ESC [ F     — End
 *   ESC [ 3 ~   — Delete
 *   ESC [ 2 ~   — Insert (toggle)
 * ================================================================ */
#define INBUF_SIZE 256
static char inbuf[INBUF_SIZE];
static int  inbuf_len    = 0;   /* current length of line */
static int  inbuf_cursor = 0;   /* cursor position within line (0..inbuf_len) */

/*
 * FIXED (v4.11.0): P2-42 — console_get_current_line() used to return a
 * pointer straight into inbuf after dropping the lock, so the keyboard IRQ
 * (or another CPU's input path) could rewrite the line between the return and
 * the caller's first read.  The public API keeps its signature (the shell
 * callbacks use it from inside the editor), but now returns a copy taken
 * under the lock.  The copy is overwritten by the next call, so callers that
 * need to keep it must copy it themselves.
 */
static char inbuf_snapshot[INBUF_SIZE];

/* FIXED (v4.7.0): password entry mode — see console_input_char(). */
static int console_echo_masked = 0;

/*
 * FIXED (v4.7.7): terminal ECHO flag.  ioctl(TCSETS) used to be accepted and
 * discarded, so `stty -echo`-style programs had no effect.  The line editor
 * now consults this flag before echoing (console_set_echo()).
 */
static int console_echo_enabled = 1;

void console_set_echo(int on) { console_echo_enabled = on ? 1 : 0; }
int  console_get_echo(void)    { return console_echo_enabled; }

void console_set_echo_mask(int on) {
    uint64_t irq = console_lock_irqsave(&inbuf_lock);
    /*
     * FIXED (v4.11.0): P2-56 — masked mode only edits at the end of the line
     * (it ignores arrows/Home/End), so entering it with the cursor in the
     * middle left inbuf_cursor and inbuf_len describing different positions:
     * a later backspace shortened the buffer from the end but erased a '*'
     * at the cursor, and repeated edits drifted ("writes inside the buffer
     * but the line gets progressively wrong").  Synchronize the cursor to the
     * line end on entry.
     */
    if (on && !console_echo_masked) inbuf_cursor = inbuf_len;
    console_echo_masked = on ? 1 : 0;
    console_unlock_irqrestore(&inbuf_lock, irq);
}
/*
 * FIXED (v4.6.0): RPT-§15.1 — a completed line used to stay in inbuf
 * while it awaited console_getline(); the next keystroke (the shell loop
 * keeps polling serial/keyboard) then overwrote it before the reader
 * consumed it, losing or mixing commands.  Completed lines now go to a
 * two-entry FIFO and editing restarts in inbuf, so there is always a
 * consistent line for the reader and for the next edit.
 */
#define READY_QUEUE 2
static char ready_line[READY_QUEUE][INBUF_SIZE];
static int  ready_len[READY_QUEUE];
static int  ready_head  = 0;
static int  ready_count = 0;
static int  insert_mode  = 1;   /* 1 = insert, 0 = overwrite */

/* Escape sequence state machine */
#define ESC_STATE_NORMAL   0
#define ESC_STATE_ESC      1
#define ESC_STATE_CSI      2
#define ESC_STATE_CSI_PARAM 3
#define ESC_STATE_CSI_TILDE 4
static int  esc_state = ESC_STATE_NORMAL;
static int  esc_params[3];
static int  esc_param_idx = 0;

/* FIXED (v4.5.1): P1-CONSOLE-WAKE — blocked console reader registration
 * (declared here so console_input_char can fire the wakeup; the
 * register function lives next to console_getline). */
static void *g_console_reader = NULL;
static void (*g_console_wake)(void *) = NULL;
/* FIXED (v4.11.0): P2-43 — pid of the foreground console consumer, captured
 * at registration time so the Ctrl+C path never dereferences a task pointer
 * that may already have exited (a killed blocked reader unregisters late). */
static int g_console_reader_pid = 0;

/* Forward declaration for line history callback */
static void (*line_history_cb)(int direction) = 0;

/* Tab completion callback */
static void (*tab_complete_cb)(void) = 0;

/* Redraw the line from cursor to end, clearing trailing chars */
static void line_redraw_from_cursor(int old_len) {
    int saved_row, saved_col;
    console_get_cursor(&saved_row, &saved_col);
    int max_cols = g_use_fb ? (int)g_fb_cols : COLS;

    /* Write from cursor position to end of current buffer */
    for (int i = inbuf_cursor; i < inbuf_len; i++) {
        console_putc(inbuf[i]);
    }
    /* Clear any leftover characters from the old (longer) line */
    for (int i = inbuf_len; i < old_len + 1; i++) {
        console_putc(' ');
    }
    /* Restore cursor to correct position */
    int cur_row = saved_row, cur_col = saved_col;
    for (int i = inbuf_cursor; i < inbuf_len; i++) {
        cur_col++;
        if (cur_col >= max_cols) { cur_col = 0; cur_row++; }
    }
    console_set_cursor(cur_row, cur_col);
}

void console_set_history_callback(void (*cb)(int direction)) {
    line_history_cb = cb;
}

void console_set_tab_complete_callback(void (*cb)(void)) {
    tab_complete_cb = cb;
}

/*
 * Replace the entire current input line with new text.
 * Used by history navigation and tab completion.
 */
void console_replace_line(const char *new_text) {
    if (!new_text) return;

    /* FIXED (v4.6.0): RPT-§15.1 — the replace path mutated inbuf and the
     * cursor while keyboard IRQs could enter the editor; the editor lock
     * is now taken with interrupts disabled (nested-safe, the callbacks
     * invoked from console_input_char already hold it). */
    uint64_t irq = console_lock_irqsave(&inbuf_lock);
    int max_cols = g_use_fb ? (int)g_fb_cols : COLS;

    /* Clear current line visually: move cursor to beginning, clear to end */
    /* Move cursor back to start of line */
    int row, col;
    console_get_cursor(&row, &col);
    int steps = inbuf_cursor;
    for (int i = 0; i < steps; i++) {
        if (col > 0) col--;
        else if (row > 0) { row--; col = max_cols - 1; }
    }
    console_set_cursor(row, col);

    /* Clear the line visually */
    int old_len = inbuf_len;
    for (int i = 0; i < old_len + 1; i++) console_putc(' ');

    /* Reset cursor to start of line */
    console_set_cursor(row, col);

    /* Copy new text to buffer */
    inbuf_len = 0;
    for (; *new_text && inbuf_len < INBUF_SIZE - 1; new_text++) {
        inbuf[inbuf_len++] = *new_text;
        console_putc(*new_text);
    }
    inbuf[inbuf_len] = '\0';
    inbuf_cursor = inbuf_len;
    console_unlock_irqrestore(&inbuf_lock, irq);
}

/* Get the current input line content (for history save/restore).
 * FIXED (v4.11.0): P2-42 — returns a snapshot copy taken under inbuf_lock,
 * not a pointer into the live edit buffer. */
const char *console_get_current_line(void) {
    uint64_t irq = console_lock_irqsave(&inbuf_lock);
    if (inbuf_len < 0 || inbuf_len >= INBUF_SIZE) inbuf_len = 0;
    inbuf[inbuf_len] = '\0';
    for (int i = 0; i <= inbuf_len; i++) inbuf_snapshot[i] = inbuf[i];
    console_unlock_irqrestore(&inbuf_lock, irq);
    return inbuf_snapshot;
}

void console_input_char(char c) {
    int max_cols = g_use_fb ? (int)g_fb_cols : COLS;

    /* FIXED (v4.6.0): RPT-§15.1 — IRQ-safe acquire.  The MCS lock treats
     * same-CPU re-entry as recursion, so the old plain spin_lock() let a
     * keyboard IRQ walk into the editor while a task was editing. */
    uint64_t irq = console_lock_irqsave(&inbuf_lock);

    /*
     * FIXED (v4.7.0): password mode.  The login prompt needs a line whose
     * characters are NOT echoed; masking at the output stage after the
     * line was collected (console_getline) would be too late, because the
     * editor echoes every keystroke as it arrives.  In this mode the
     * editor stores the characters, echoes one '*', ignores escape/arrow
     * editing, and erases one column per backspace.
     */
    if (console_echo_masked) {
        if (c == '\r' || c == '\n') goto submit_line;
        if (c == '\b') {
            /*
             * FIXED (v4.11.0): P2-56 — masked editing is line-end only: erase
             * the last stored character and force the cursor to the (new) end
             * instead of decrementing two counters that may disagree.
             */
            if (inbuf_len > 0) {
                inbuf_len--;
                if (inbuf_cursor > inbuf_len) inbuf_cursor = inbuf_len;
                console_putc('\b');
                console_putc(' ');
                console_putc('\b');
            }
            console_unlock_irqrestore(&inbuf_lock, irq);
            return;
        }
        if (c < ' ' || c == 0x7f) {   /* ignore control/ESC bytes */
            console_unlock_irqrestore(&inbuf_lock, irq);
            return;
        }
        if (inbuf_len < INBUF_SIZE - 1) {
            inbuf[inbuf_len++] = c;
            inbuf_cursor = inbuf_len;
            console_putc('*');
        }
        console_unlock_irqrestore(&inbuf_lock, irq);
        return;
    }

    /* --- Escape sequence state machine --- */
    if (esc_state == ESC_STATE_NORMAL && c == '\x1b') {
        esc_state = ESC_STATE_ESC;
        console_unlock_irqrestore(&inbuf_lock, irq);
        return;
    }
    if (esc_state == ESC_STATE_ESC) {
        if (c == '[') {
            esc_state = ESC_STATE_CSI;
            esc_params[0] = esc_params[1] = esc_params[2] = 0;
            esc_param_idx = 0;
            console_unlock_irqrestore(&inbuf_lock, irq);
            return;
        }
        esc_state = ESC_STATE_NORMAL;
        console_unlock_irqrestore(&inbuf_lock, irq);
        return;
    }
    if (esc_state == ESC_STATE_CSI) {
        if (c >= '0' && c <= '9') {
            esc_params[esc_param_idx] = (esc_params[esc_param_idx] < 100000) ? (esc_params[esc_param_idx] * 10 + (c - '0')) : esc_params[esc_param_idx]; /* FIXED v4.13.0: P2-33 */
            console_unlock_irqrestore(&inbuf_lock, irq);
            return;
        }
        if (c == ';') {
            if (esc_param_idx < 2) esc_param_idx++;
            console_unlock_irqrestore(&inbuf_lock, irq);
            return;
        }
        /* Final character of CSI sequence */
        int p0 = esc_params[0];
        esc_state = ESC_STATE_NORMAL;

        switch (c) {
            case 'A': /* Up arrow — history */
                if (line_history_cb) line_history_cb(-1);
                console_unlock_irqrestore(&inbuf_lock, irq);
                return;
            case 'B': /* Down arrow — history */
                if (line_history_cb) line_history_cb(1);
                console_unlock_irqrestore(&inbuf_lock, irq);
                return;
            case 'C': /* Right arrow */
                if (inbuf_cursor < inbuf_len) {
                    inbuf_cursor++;
                    int row, col;
                    console_get_cursor(&row, &col);
                    col++;
                    if (col >= max_cols) { col = 0; row++; }
                    console_set_cursor(row, col);
                }
                console_unlock_irqrestore(&inbuf_lock, irq);
                return;
            case 'D': /* Left arrow */
                if (inbuf_cursor > 0) {
                    inbuf_cursor--;
                    int row, col;
                    console_get_cursor(&row, &col);
                    if (col > 0) col--;
                    else if (row > 0) { row--; col = max_cols - 1; }
                    console_set_cursor(row, col);
                }
                console_unlock_irqrestore(&inbuf_lock, irq);
                return;
            case 'H': /* Home */
                if (inbuf_cursor > 0) {
                    /* Move cursor back by inbuf_cursor positions */
                    int row, col;
                    console_get_cursor(&row, &col);
                    int steps = inbuf_cursor;
                    for (int i = 0; i < steps; i++) {
                        if (col > 0) col--;
                        else if (row > 0) { row--; col = max_cols - 1; }
                    }
                    console_set_cursor(row, col);
                    inbuf_cursor = 0;
                }
                console_unlock_irqrestore(&inbuf_lock, irq);
                return;
            case 'F': /* End */
                if (inbuf_cursor < inbuf_len) {
                    int row, col;
                    console_get_cursor(&row, &col);
                    int steps = inbuf_len - inbuf_cursor;
                    for (int i = 0; i < steps; i++) {
                        col++;
                        if (col >= max_cols) { col = 0; row++; }
                    }
                    console_set_cursor(row, col);
                    inbuf_cursor = inbuf_len;
                }
                console_unlock_irqrestore(&inbuf_lock, irq);
                return;
            case '~':
                if (p0 == 3) { /* Delete key */
                    if (inbuf_cursor < inbuf_len) {
                        int old_len = inbuf_len;
                        for (int i = inbuf_cursor; i < inbuf_len - 1; i++)
                            inbuf[i] = inbuf[i + 1];
                        inbuf_len--;
                        line_redraw_from_cursor(old_len);
                    }
                }
                console_unlock_irqrestore(&inbuf_lock, irq);
                return;
            default:
                console_unlock_irqrestore(&inbuf_lock, irq);
                return;
        }
    }

    /* --- Normal character processing --- */
    if (c == '\r' || c == '\n') {
submit_line:
        console_putc('\n');
        /* FIXED (v4.6.0): RPT-§15.1 — hand the finished line to the
         * reader FIFO before resetting the editor, so later keystrokes
         * cannot rewrite a line the consumer has not read yet. */
        if (ready_count < READY_QUEUE) {
            int slot = (ready_head + ready_count) % READY_QUEUE;
            int len = inbuf_len;
            if (len > INBUF_SIZE - 1) len = INBUF_SIZE - 1;
            memcpy(ready_line[slot], inbuf, (size_t)len);
            ready_line[slot][len] = '\0';
            ready_len[slot] = len;
            ready_count++;
        }
        inbuf_len = 0;
        inbuf_cursor = 0;
        console_unlock_irqrestore(&inbuf_lock, irq);

        /* FIXED (v4.5.1): P1-CONSOLE-WAKE — wake the blocked console
         * reader (if any) so sys_read(fd=0) can return the new line. */
        /*
         * FIXED (v4.7.6): wake WITHOUT consuming the registration.
         *
         * The old code cleared g_console_reader/g_console_wake the moment it
         * woke the reader.  The woken task then re-blocked (an empty line
         * looked like "no data" to the read loop) with no registration left,
         * so every later line queued up with nobody to wake: `exec /shell`
         * followed by one bare Return lost the console forever (audit
         * v4.7.5 P1, reproduced with a gdbstub snapshot: reader=0x0,
         * ready_count=1).  The reader owns the lifetime of its registration
         * and clears it with console_unregister_reader() when it stops.
         */
        if (g_console_reader && g_console_wake) {
            g_console_wake(g_console_reader);
        }
        return;
    }
    if (c == '\b') {
        if (inbuf_cursor > 0) {
            int old_len = inbuf_len;
            /* Shift characters left */
            for (int i = inbuf_cursor - 1; i < inbuf_len - 1; i++)
                inbuf[i] = inbuf[i + 1];
            inbuf_len--;
            inbuf_cursor--;
            /* Move cursor back one */
            int row, col;
            console_get_cursor(&row, &col);
            if (col > 0) col--;
            else if (row > 0) { row--; col = max_cols - 1; }
            console_set_cursor(row, col);
            line_redraw_from_cursor(old_len);
        }
        console_unlock_irqrestore(&inbuf_lock, irq);
        return;
    }
    /* Tab completion: invoke callback if registered, else expand to spaces */
    if (c == '\t') {
        if (tab_complete_cb) {
            tab_complete_cb();
        } else {
            /* Default: expand tab to spaces */
            int spaces = 8 - (inbuf_cursor % 8);
            for (int i = 0; i < spaces && inbuf_len < INBUF_SIZE - 1; i++) {
                if (insert_mode && inbuf_cursor < inbuf_len) {
                    int old_len = inbuf_len;
                    for (int j = inbuf_len; j > inbuf_cursor; j--)
                        inbuf[j] = inbuf[j - 1];
                    inbuf[inbuf_cursor] = ' ';
                    inbuf_len++;
                    inbuf_cursor++;
                    console_putc(' ');
                    line_redraw_from_cursor(old_len);
                } else {
                    if (inbuf_cursor == inbuf_len) {
                        inbuf[inbuf_len++] = ' ';
                        inbuf_cursor = inbuf_len;
                        console_putc(' ');
                    } else {
                        inbuf[inbuf_cursor] = ' ';
                        inbuf_cursor++;
                        console_putc(' ');
                    }
                }
            }
        }
        console_unlock_irqrestore(&inbuf_lock, irq);
        return;
    }
    /* Ignore other control characters */
    if (c < ' ') {
        console_unlock_irqrestore(&inbuf_lock, irq);
        return;
    }

    if (inbuf_len < INBUF_SIZE - 1) {
        if (insert_mode && inbuf_cursor < inbuf_len) {
            /* Insert mode: shift right, then insert */
            int old_len = inbuf_len;
            for (int i = inbuf_len; i > inbuf_cursor; i--)
                inbuf[i] = inbuf[i - 1];
            inbuf[inbuf_cursor] = c;
            inbuf_len++;
            inbuf_cursor++;
            if (console_echo_enabled) console_putc(c);
            line_redraw_from_cursor(old_len);
        } else {
            /* Overwrite mode or at end of line */
            if (inbuf_cursor == inbuf_len) {
                inbuf[inbuf_len++] = c;
                inbuf_cursor = inbuf_len;
                if (console_echo_enabled) console_putc(c);
            } else {
                inbuf[inbuf_cursor] = c;
                inbuf_cursor++;
                if (console_echo_enabled) console_putc(c);
            }
        }
    }
    console_unlock_irqrestore(&inbuf_lock, irq);
}

int console_getline(char *buf, size_t buflen) {
    if (!buf || buflen == 0) return 0;
    uint64_t irq = console_lock_irqsave(&inbuf_lock);
    if (ready_count == 0) {
        console_unlock_irqrestore(&inbuf_lock, irq);
        return 0;
    }
    int slot = ready_head;
    size_t len = (size_t)ready_len[slot];
    if (len > buflen - 1) len = buflen - 1;
    memcpy(buf, ready_line[slot], len);
    buf[len] = '\0';
    ready_head = (ready_head + 1) % READY_QUEUE;
    ready_count--;
    console_unlock_irqrestore(&inbuf_lock, irq);
    return (int)len;
}

int console_has_input(void) {
    uint64_t irq = console_lock_irqsave(&inbuf_lock);
    int ready = ready_count > 0;
    console_unlock_irqrestore(&inbuf_lock, irq);
    return ready;
}

/*
 * FIXED (v4.12.0): §6.A A1 — FIONREAD used to report a hard-coded 1 whenever
 * any line was queued, so `read(fd, buf, FIONREAD_result)` style callers and
 * any polling loop sized their buffer from a lie, and a caller could not tell
 * "one short line" from "the whole queue".  This reports the number of bytes
 * the console layer can actually hand out right now: the complete queued
 * lines (their stored lengths) plus the bytes already typed on the line being
 * edited, which a canonical read will deliver once Enter is pressed.
 *
 * It is still an upper bound in one respect — the reader consumes whole lines,
 * so a caller that reads a single line may get less than the total — which is
 * the same approximation Linux makes for a tty in canonical mode.
 */
int console_available_bytes(void) {
    uint64_t irq = console_lock_irqsave(&inbuf_lock);
    int avail = 0;
    for (int i = 0; i < ready_count; i++) {
        int slot = (ready_head + i) % READY_QUEUE;
        avail += ready_len[slot];
    }
    avail += inbuf_len;
    console_unlock_irqrestore(&inbuf_lock, irq);
    return avail;
}

/*
 * FIXED (v4.6.0): RPT-§15.1 — public IRQ-safe input-lock protocol (see
 * console.h).  Driver/keyboard code and any multi-step editor operation
 * must use these so keyboard IRQs cannot re-enter the editor.
 */
void console_input_lock_irqsave(unsigned long *flags) {
    if (!flags) return;
    *flags = (unsigned long)console_lock_irqsave(&inbuf_lock);
}

void console_input_unlock_irqrestore(unsigned long flags) {
    console_unlock_irqrestore(&inbuf_lock, (uint64_t)flags);
}

/* FIXED (v4.5.1): P1-CONSOLE-WAKE — reader registration (see console.h) */
void console_register_reader(void *task, void (*wake)(void *task)) {
    uint64_t irq = console_lock_irqsave(&inbuf_lock);
    g_console_reader = task;
    g_console_wake = wake;
    /* FIXED (v4.11.0): P2-43 — remember the pid (the task pointer can be
     * unregistered/reused after exit; the pid is what the Ctrl+C path needs). */
    struct task_struct *t = (struct task_struct *)task;
    g_console_reader_pid = (t && t->pid > 0) ? t->pid : 0;
    console_unlock_irqrestore(&inbuf_lock, irq);
}

/*
 * FIXED (v4.11.0): P2-43 — pid of the task currently consuming console input
 * (0 when nobody is reading).  Used by the deferred Ctrl+C handling to pick
 * the foreground job without scanning task names from IRQ context.
 */
int console_get_reader_pid(void) {
    uint64_t irq = console_lock_irqsave(&inbuf_lock);
    int pid = g_console_reader_pid;
    console_unlock_irqrestore(&inbuf_lock, irq);
    return pid;
}

/*
 * FIXED (v4.7.6): the reader unregisters itself when it stops reading.
 * Only the owner may clear the slot — a stale unregister from a task that
 * was woken and then exited must not drop a newer reader's registration.
 * Pass NULL to force-clear (boot paths / diagnostics).
 */
void console_unregister_reader(void *task) {
    uint64_t irq = console_lock_irqsave(&inbuf_lock);
    if (!task || g_console_reader == task) {
        g_console_reader = NULL;
        g_console_wake = NULL;
        g_console_reader_pid = 0;
    }
    console_unlock_irqrestore(&inbuf_lock, irq);
}

/* FIXED (v4.5.1): P0-USHELL — feed serial RX bytes into the normal
 * console line editor.  '\r' (serial Enter) is translated to '\n' so a
 * terminal's Return key ends the line like the PS/2 keyboard does.
 *
 * FIXED (v4.5.1): P1-SERIAL-DRAIN — drain the WHOLE RX FIFO per poll.
 * The previous one-byte-per-poll behaviour (idle loop polls once per
 * tick) could not keep up with the 16-byte 16550 FIFO while the CPU
 * was busy in exec/filesystem code: bytes — usually the '\r' line
 * terminators — were dropped and successive shell commands merged
 * into one line ("exec /dynhelloexec /syscall_test"). */
void console_poll_serial(void) {
    extern int serial_getc(void);
    for (int i = 0; i < 64; ++i) {
        int c = serial_getc();
        if (c < 0) break;
        if (c == '\r') c = '\n';
        console_input_char((char)c);
    }
}
