/*
 * gui.h - windowing ABI shared by the kernel and user programs (L3)
 *
 * The compositor itself lives in drm.c (window tree, z-order, scanout).
 * This header defines the *client* side of it: a small set of syscalls that
 * let a user-space program create a window, map its 32bpp client buffer,
 * draw into it, present it, and receive input events.
 *
 * Design notes:
 *   - window buffers are ordinary kernel heap memory; the client gets the
 *     same physical pages mapped into its address space, so drawing costs no
 *     syscall.  Text is the exception: the 8x16 font lives in the kernel, so
 *     glyphs are blitted by GUI_TEXT (still one syscall per string).
 *   - input is a per-window ring queue filled by drm_input_dispatch_event();
 *     GUI_POLL drains one event and never blocks.
 *   - a window is destroyed when its owner exits (gui_release_pid), so a
 *     crashed application cannot leave a zombie window on screen.
 */
#ifndef AURORA_GUI_H
#define AURORA_GUI_H

#include <stdint.h>
#include <stddef.h>

/* ---- syscall numbers (must match kernel/include/syscall_numbers.h) ---- */
#define SYS_gui_create   340
#define SYS_gui_destroy  341
#define SYS_gui_map      342
#define SYS_gui_present  343
#define SYS_gui_poll     344
#define SYS_gui_text     345
#define SYS_gui_fill     346
#define SYS_gui_move     347

/* ---- limits ---- */
#define GUI_MAX_WINDOWS      16
#define GUI_MAX_TITLE        63
#define GUI_EVENT_QUEUE      64
#define GUI_MAX_DIM          2048

/* ---- input events (mirrors struct drm_input_event, kernel side) ---- */
#define GUI_EV_KEY           1
#define GUI_EV_MOUSE_MOVE    2
#define GUI_EV_MOUSE_BUTTON  3
#define GUI_EV_MOUSE_SCROLL  4
#define GUI_EV_CLOSE         5

struct gui_event {
    int32_t type;
    int32_t key_code;        /* ASCII for printable keys, see GUI_KEY_* */
    int32_t key_modifiers;   /* GUI_MOD_* */
    int32_t mouse_x;         /* window-relative */
    int32_t mouse_y;
    int32_t mouse_button;
    int32_t reserved;
};

#define GUI_MOD_SHIFT  0x01
#define GUI_MOD_CTRL   0x02
#define GUI_MOD_ALT    0x04
#define GUI_MOD_CAPS   0x08

/* Keys that do not have an ASCII code (>= 0x80 keeps them out of ASCII). */
#define GUI_KEY_UP      0x101
#define GUI_KEY_DOWN    0x102
#define GUI_KEY_LEFT    0x103
#define GUI_KEY_RIGHT   0x104
#define GUI_KEY_HOME    0x105
#define GUI_KEY_END     0x106
#define GUI_KEY_PGUP    0x107
#define GUI_KEY_PGDN    0x108
#define GUI_KEY_DELETE  0x109
#define GUI_KEY_ENTER   0x10A
#define GUI_KEY_BACKSPACE 0x10B
#define GUI_KEY_TAB     0x10C
#define GUI_KEY_ESCAPE  0x10D
#define GUI_KEY_F1      0x111

/* ---- kernel-side API (only linked into the kernel; user programs simply
 *      never reference these symbols) ---- */

struct drm_window;
struct drm_input_event;
struct task;

/* Register the syscalls; called from main() after the compositor is up. */
void gui_syscall_init(void);

/* Route one compositor input event into the focused window's client queue. */
void gui_input_push(struct drm_window *win, const struct drm_input_event *ev);

/* Destroy every window owned by @pid (called from the task exit path). */
void gui_release_pid(int pid);

/* Self-test hook (weak symbol table in selftest.c). */
int gui_selftest(void);

#endif /* AURORA_GUI_H */
