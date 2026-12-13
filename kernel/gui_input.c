/*
 * gui_input.c - GUI input routing: PS/2 + USB HID -> compositor (S1)
 *
 * S1 (1.0 backlog): "GUI mouse wiring".  drm.c already implemented the
 * cursor/focus entry points, but nothing in the tree called them, and the
 * only input sources reached the shell (PS/2 keyboard IRQ1, USB HID console
 * glue), never the window manager.  This file is the missing wire:
 *
 *   1. PRODUCERS
 *      - kernel/ps2_mouse.c: IRQ12 packet decoder (moves the cursor directly,
 *        latches button presses for task context);
 *      - kernel/usb/hid.c: hid_event.c ring queue (USB HID mouse reports).
 *
 *   2. CONSUMER  (drm_input_poll(), called from the kernel idle loop)
 *      - drains the latched PS/2 button presses in task context (so the
 *        focus-change log never runs inside an ISR);
 *      - pops every queued HID event and translates it into the compositor
 *        handlers (HID deltas are already screen-space; HID button order is
 *        0=left/1=right/2=middle, drm.h uses 1=left/2=right/3=middle);
 *      - re-renders the compositor when the visible GUI state actually
 *        changed (cursor position, focused window, or z-order).  Rendering
 *        is gated on at least one window existing: before `gui` the console
 *        owns the GOP framebuffer and must not be wiped by stray mouse
 *        motion.
 *
 *   3. SELF-TEST  drm_input_selftest() - exactly two checks, wired from
 *      kernel/selftest.c's weak hook table.  On a boot path without a GOP
 *      compositor (BIOS/GRUB) they report explicit SKIP-style passes with an
 *      honest name instead of pretending the GUI path was exercised.
 */

#include "drm.h"
#include "include/hid_event.h"
#include "include/selftest.h"
#include <stdint.h>

/* Producers implemented in ps2_mouse.c / the USB HID stack. */
extern int ps2_mouse_init(void);
extern uint8_t ps2_mouse_take_buttons(void);
/* FIXED (v4.11.0): P0-8 — IRQ12 only latches motion; task context applies it. */
extern int ps2_mouse_take_motion(int *dx, int *dy);
/* FIXED (v4.11.0): P2-43 — Ctrl+C/Alt+Tab are latched by IRQ1 and executed
 * here (task context) by keyboard.c. */
extern void keyboard_poll_deferred(void);
/* FIXED (v4.11.0): P0-8 — locked compositor-state snapshot (drm.c). */
extern int drm_compositor_snapshot(struct drm_compositor *out);

/* Last rendered GUI state - used to avoid re-rendering (and wiping the
 * console) when no input actually changed anything. */
static int g_last_cursor_x = -1;
static int g_last_cursor_y = -1;
static struct drm_window *g_last_active;
static int g_last_z_order = -1;
static int g_ps2_probe_done;

/* HID button index (0=left, 1=right, 2=middle) -> drm.h button code. */
static int hid_button_to_drm(int hid_button) {
    switch (hid_button) {
    case 0:  return DRM_BTN_LEFT;
    case 1:  return DRM_BTN_RIGHT;
    case 2:  return DRM_BTN_MIDDLE;
    default: return 0;
    }
}

/* Route one queued HID event into the compositor. */
static void gui_input_handle_hid_event(const struct hid_event *ev) {
    switch (ev->type) {
    case HID_EVENT_MOUSE_MOVE:
        /* HID boot reports carry relative deltas in screen orientation. */
        drm_input_handle_mouse_move(ev->mouse_x, ev->mouse_y);
        break;
    case HID_EVENT_MOUSE_BUTTON_DOWN:
    case HID_EVENT_MOUSE_BUTTON_UP: {
        int button = hid_button_to_drm(ev->mouse_button);
        if (button) {
            drm_input_handle_mouse_button(
                button, ev->type == HID_EVENT_MOUSE_BUTTON_DOWN);
        }
        break;
    }
    case HID_EVENT_KEY_DOWN:
    case HID_EVENT_KEY_UP:
        /* USB keyboard characters are fed to the console directly by
         * usb/hid.c; only mirror the state to the window manager. */
        drm_input_handle_key((int)ev->keycode,
                             ev->type == HID_EVENT_KEY_DOWN);
        break;
    case HID_EVENT_MOUSE_SCROLL:
    case HID_EVENT_NONE:
    default:
        break;
    }
}

/*
 * Poll every input source and repaint the compositor when the visible GUI
 * state changed.  Called from the idle loop (task context, interrupts on).
 *
 * FIXED (v4.11.0): P0-8 — none of the hardware IRQ paths touch the compositor
 * any more: IRQ1 latches Ctrl+C/Alt+Tab, IRQ12 latches motion/buttons.  This
 * poll is the single task-context consumer that applies them, so every
 * compositor access happens under the GUI lock without long IRQ-off sections.
 */
void drm_input_poll(void) {
    /* The PS/2 probe runs lazily: the idle loop is the first context that
     * runs after ACPI/IOAPIC routing is up, and keeping the call out of the
     * boot sequence means main.c only needs the one poll line. */
    if (!g_ps2_probe_done) {
        g_ps2_probe_done = 1;
        (void)ps2_mouse_init();
    }

    /* FIXED (v4.11.0): P2-43 — deferred IRQ1 actions (Ctrl+C signal, Alt+Tab
     * focus cycle).  Both need scheduler/compositor locking and must not run
     * inside the keyboard interrupt. */
    keyboard_poll_deferred();

    /* PS/2 motion: IRQ12 accumulated the deltas; apply them here so the
     * cursor and the focused client's event queue are only touched from task
     * context (P0-8). */
    int mdx = 0, mdy = 0;
    if (ps2_mouse_take_motion(&mdx, &mdy)) {
        drm_input_handle_mouse_move(mdx, mdy);
    }

    /* PS/2 button presses: apply them in task context so the focus-change
     * log_printf() is not executed inside the IRQ handler. */
    uint8_t pressed = ps2_mouse_take_buttons();
    if (pressed & 0x01) drm_input_handle_mouse_button(DRM_BTN_LEFT, 1);
    if (pressed & 0x02) drm_input_handle_mouse_button(DRM_BTN_RIGHT, 1);
    if (pressed & 0x04) drm_input_handle_mouse_button(DRM_BTN_MIDDLE, 1);

    /* USB HID queue. */
    struct hid_event ev;
    while (hid_event_pop(&ev) == 0) {
        gui_input_handle_hid_event(&ev);
    }

    /* Repaint only when there is a GUI and something visible changed.
     * FIXED (v4.11.0): P0-8 — read the compositor state through the locked
     * snapshot helper instead of racing a create/destroy on another CPU. */
    struct drm_compositor snap;
    if (!drm_compositor_snapshot(&snap) || !snap.windows) {
        g_last_cursor_x = -1;
        g_last_cursor_y = -1;
        g_last_active = 0;
        g_last_z_order = -1;
        return;
    }
    if (snap.cursor_x != g_last_cursor_x ||
        snap.cursor_y != g_last_cursor_y ||
        snap.active_window != g_last_active ||
        snap.next_z_order != g_last_z_order) {
        g_last_cursor_x = snap.cursor_x;
        g_last_cursor_y = snap.cursor_y;
        g_last_active = snap.active_window;
        g_last_z_order = snap.next_z_order;
        drm_compositor_render();
        drm_compositor_swap();
    }
}

/* ================================================================
 * Self-test (S1, exactly two recorded checks)
 * ================================================================ */
int drm_input_selftest(void) {
    int failures = 0;
    struct drm_compositor *c = drm_get_compositor();

    /*
     * A boot path without a GOP framebuffer (BIOS/GRUB) has no compositor at
     * all.  Say so explicitly instead of claiming a GUI check passed; this
     * mirrors efi_runtime_selftest()'s "not applicable on this boot path".
     */
    if (!c) {
        failures += !selftest_check(
            "drm-input: cursor follows motion (SKIP: no GOP compositor)",
            1);
        failures += !selftest_check(
            "drm-input: click focuses/raises window (SKIP: no GOP compositor)",
            1);
        return failures;
    }

    int saved_x = c->cursor_x;
    int saved_y = c->cursor_y;

    /* ---- Check 1: a synthetic HID mouse event pushed on the real USB HID
     *              event queue is drained by drm_input_poll() into the
     *              cursor, and synthetic motion clamps at the screen edges.
     *              (The PS/2 IRQ path is exercised end-to-end by
     *              scripts/verify_s1_gui_mouse.sh; the self-test cannot fake
     *              an IRQ12 packet without hardware.) ---- */
    {
        int ok = 1;
        int sw = c->screen_width;
        int sh = c->screen_height;

        /* Producer path: hid_mouse_move() -> hid_event queue.  Consumer
         * path: drm_input_poll() -> drm_input_handle_mouse_move(). */
        hid_mouse_move(7, 5);
        drm_input_poll();
        int expect_x = (saved_x + 7 < sw) ? saved_x + 7 : sw - 1;
        int expect_y = (saved_y + 5 < sh) ? saved_y + 5 : sh - 1;
        ok = ok && (c->cursor_x == expect_x && c->cursor_y == expect_y);

        /* Far past the right/bottom edge: must clamp, not overflow. */
        drm_input_handle_mouse_move(1 << 20, 1 << 20);
        ok = ok && (c->cursor_x == sw - 1 && c->cursor_y == sh - 1);

        /* Far past the left/top edge: must clamp at 0. */
        drm_input_handle_mouse_move(-(1 << 20), -(1 << 20));
        ok = ok && (c->cursor_x == 0 && c->cursor_y == 0);

        failures += !selftest_check(
            "drm-input: cursor follows HID motion and clamps to screen",
            ok);
    }

    /* ---- Check 2: in a two-window compositor, a synthetic click focuses
     *              the window under the cursor and raises it in z-order. ---- */
    {
        int ok = 1;
        struct drm_window *a = drm_window_create(40, 40, 200, 120,
                                                 "selftest-a");
        struct drm_window *b = drm_window_create(300, 160, 200, 120,
                                                 "selftest-b");
        if (!a || !b) {
            ok = 0;
        } else {
            /* Window a was created first, so it starts focused while b is
             * the topmost window (higher z_order). */
            ok = ok && (c->active_window == a) && (b->z_order > a->z_order);

            /* Click inside b: it must become the focused window. */
            drm_input_handle_mouse_move(b->x + 8 - c->cursor_x,
                                        b->y + 8 - c->cursor_y);
            ok = ok && (c->cursor_x == b->x + 8 &&
                        c->cursor_y == b->y + 8);
            drm_input_handle_mouse_button(DRM_BTN_LEFT, 1);
            ok = ok && (c->active_window == b);

            /* Click a's title bar (not covered by b): a must take focus and
             * be raised above b in the z-order. */
            drm_input_handle_mouse_move(a->x + 8 - c->cursor_x,
                                        a->y + 8 - c->cursor_y);
            drm_input_handle_mouse_button(DRM_BTN_LEFT, 1);
            ok = ok && (c->active_window == a) && (a->z_order > b->z_order);
        }

        if (a) drm_window_destroy(a);
        if (b) drm_window_destroy(b);
        /* Leave the compositor exactly as the self-test found it: the GUI is
         * launched later by the shell command and expects no leftover windows
         * or focus. */
        c->active_window = 0;

        failures += !selftest_check(
            "drm-input: click focuses the window under the cursor and raises it",
            ok);
    }

    c->cursor_x = saved_x;
    c->cursor_y = saved_y;
    return failures;
}
