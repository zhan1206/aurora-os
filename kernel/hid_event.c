/*
 * hid_event.c - HID Event Routing
 *
 * FIXED (v4.3.8): GUI-002 — HID event routing from USB/serial to GUI event queue.
 * Provides a ring buffer queue for mouse and keyboard events.
 * Events are pushed by HID drivers and popped by the compositor/window manager.
 */

#include "include/types.h"
#include "mem.h"
#include "mcs_lock.h"
#include "include/log.h"
#include "include/hid_event.h"
#include <string.h>  /* FIXED (v4.4.2): BUILD-05 — for memcpy */

#define HID_EVENT_QUEUE_SIZE 256

/* FIXED (v4.4.2): BUILD-08 — struct hid_event defined in hid_event.h, duplicate removed */
static struct hid_event g_event_queue[HID_EVENT_QUEUE_SIZE];
static int g_event_head = 0;
static int g_event_tail = 0;
static int g_event_count = 0;

/*
 * FIXED (v4.6.0): RPT-§11.3 — the ring indices were updated without any
 * synchronization.  Producers (USB HID poll in the idle loop) and
 * consumers (GUI tasks) run in different contexts, so a concurrent push
 * and pop could corrupt head/tail/count.  Use an IRQ-safe spinlock so the
 * queue is safe even if a future producer runs from an interrupt handler.
 */
static spinlock_t g_event_lock;

int hid_event_push(struct hid_event *ev) {
    if (!ev) return -1;
    uint64_t flags = spin_lock_irqsave_ex(&g_event_lock);
    if (g_event_count >= HID_EVENT_QUEUE_SIZE) {
        spin_unlock_irqrestore_ex(&g_event_lock, flags);
        return -1;
    }
    memcpy(&g_event_queue[g_event_tail], ev, sizeof(*ev));
    g_event_tail = (g_event_tail + 1) % HID_EVENT_QUEUE_SIZE;
    g_event_count++;
    spin_unlock_irqrestore_ex(&g_event_lock, flags);
    return 0;
}

int hid_event_pop(struct hid_event *ev) {
    if (!ev) return -1;
    uint64_t flags = spin_lock_irqsave_ex(&g_event_lock);
    if (g_event_count == 0) {
        spin_unlock_irqrestore_ex(&g_event_lock, flags);
        return -1;
    }
    memcpy(ev, &g_event_queue[g_event_head], sizeof(*ev));
    g_event_head = (g_event_head + 1) % HID_EVENT_QUEUE_SIZE;
    g_event_count--;
    spin_unlock_irqrestore_ex(&g_event_lock, flags);
    return 0;
}

int hid_event_available(void) {
    uint64_t flags = spin_lock_irqsave_ex(&g_event_lock);
    int n = g_event_count;
    spin_unlock_irqrestore_ex(&g_event_lock, flags);
    return n;
}

/* Keyboard helpers */
void hid_key_down(uint32_t keycode) {
    struct hid_event ev = {0};
    ev.type = HID_EVENT_KEY_DOWN;
    ev.keycode = keycode;
    hid_event_push(&ev);
}
void hid_key_up(uint32_t keycode) {
    struct hid_event ev = {0};
    ev.type = HID_EVENT_KEY_UP;
    ev.keycode = keycode;
    hid_event_push(&ev);
}
void hid_mouse_move(int x, int y) {
    struct hid_event ev = {0};
    ev.type = HID_EVENT_MOUSE_MOVE;
    ev.mouse_x = x;
    ev.mouse_y = y;
    hid_event_push(&ev);
}
void hid_mouse_button(int button, int down) {
    struct hid_event ev = {0};
    ev.type = down ? HID_EVENT_MOUSE_BUTTON_DOWN : HID_EVENT_MOUSE_BUTTON_UP;
    ev.mouse_button = button;
    hid_event_push(&ev);
}
void hid_mouse_scroll(int dz) {
    struct hid_event ev = {0};
    ev.type = HID_EVENT_MOUSE_SCROLL;
    ev.mouse_dz = dz;
    hid_event_push(&ev);
}