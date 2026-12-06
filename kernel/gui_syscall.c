/*
 * gui_syscall.c - windowing syscalls for user-space applications (L3)
 *
 * The compositor (drm.c) owns the window tree, z-order and scanout.  This
 * file is the *client* side: it publishes a small, honest ABI that lets an
 * ordinary ELF program own a window and behave like an application:
 *
 *   GUI_CREATE  allocate a window (the title string is read out of the
 *               caller's memory)
 *   GUI_MAP     map the window's 32bpp buffer into the caller's address
 *               space and return its user address (drawing needs no syscall)
 *   GUI_TEXT    blit a string with the kernel's 8x16 font
 *   GUI_FILL    fill a rectangle (chrome, cursor, selection)
 *   GUI_PRESENT composite + flip
 *   GUI_POLL    dequeue one input event (non-blocking)
 *   GUI_MOVE    move the window on screen
 *   GUI_DESTROY tear the window down
 *
 * Lifecycle: every window records its owner pid.  gui_release_pid() is
 * called from the task-exit path, so a crashed or exiting application never
 * leaves a zombie window (or a mapped buffer pointing at freed heap).
 */
#include "include/gui.h"
#include "aslr.h"          /* ASLR_MMAP_BASE / ASLR_MMAP_LIMIT */
#include "drm.h"
#include "sched.h"
#include "mem.h"
#include "pagetable.h"
#include "syscall.h"
#include "include/log.h"
#include "include/errno.h"
#include "include/user_access.h"
#include "include/string.h"

struct gui_win {
    int  used;
    int  wid;
    int  pid;
    struct drm_window *win;

    /* client input queue (single producer: the input path, single consumer:
     * the owning task) */
    struct drm_input_event evq[GUI_EVENT_QUEUE];
    volatile uint32_t q_head;      /* consumer */
    volatile uint32_t q_tail;      /* producer */

    /* client buffer mapping */
    uint64_t map_va;               /* user address of the buffer (0 = none) */
    uint64_t map_start;            /* page-aligned start of the mapping */
    uint64_t map_len;
    uint64_t fb_phys;              /* physical base of the buffer's first page */
    uint32_t fb_off;               /* buffer offset inside that page */
};

static struct gui_win g_wins[GUI_MAX_WINDOWS];
static int g_gui_ready;

void gui_syscall_init(void) {
    memset(g_wins, 0, sizeof(g_wins));
    g_gui_ready = 1;
    log_printf(LOG_LEVEL_INFO,
               "gui: window syscalls ready (%d client slots, keys/mouse routed)\n",
               GUI_MAX_WINDOWS);
}

/* ================================================================
 * Helpers
 * ================================================================ */

static struct gui_win *gui_find_by_wid(int wid) {
    if (wid <= 0 || wid > GUI_MAX_WINDOWS) return NULL;
    struct gui_win *g = &g_wins[wid - 1];
    if (!g->used || g->wid != wid) return NULL;
    return g;
}

/* Only the owning task may touch a window. */
static struct gui_win *gui_find_owned(int wid) {
    struct gui_win *g = gui_find_by_wid(wid);
    if (!g) return NULL;
    if (!current || g->pid != current->pid) return NULL;
    return g;
}

static void gui_unmap(struct gui_win *g) {
    if (!g->map_va) return;
    if (current && current->cr3) {
        for (uint64_t off = 0; off < g->map_len; off += PAGE_SIZE)
            unmap_page(current->cr3, g->map_start + off);
        vma_unmap_range(current, g->map_start, g->map_start + g->map_len);
    }
    g->map_va = 0;
    g->map_start = 0;
    g->map_len = 0;
}

static void gui_destroy_locked(struct gui_win *g) {
    gui_unmap(g);
    if (g->win) {
        drm_window_destroy(g->win);
        g->win = NULL;
    }
    memset(g, 0, sizeof(*g));
}

/* ================================================================
 * Syscalls
 * ================================================================ */

static long sys_gui_create(int x, int y, int w, int h,
                           const char __user *utitle) {
    if (!g_gui_ready || !current) return -ENODEV;
    if (!g_compositor_ready()) return -ENODEV;

    if (w < 64 || h < 48 || w > GUI_MAX_DIM || h > GUI_MAX_DIM) return -EINVAL;
    if (x < 0) x = 0;
    if (y < 0) y = 0;

    char title[GUI_MAX_TITLE + 1];
    memset(title, 0, sizeof(title));
    if (utitle) {
        if (safe_copy_from_user(title, utitle, GUI_MAX_TITLE) != 0)
            return -EFAULT;
        title[GUI_MAX_TITLE] = '\0';
    } else {
        memcpy(title, "window", 7);
    }

    int slot = -1;
    for (int i = 0; i < GUI_MAX_WINDOWS; i++) {
        if (!g_wins[i].used) { slot = i; break; }
    }
    if (slot < 0) return -EMFILE;

    struct drm_window *win = drm_window_create(x, y, w, h, title);
    if (!win) return -ENOMEM;

    struct gui_win *g = &g_wins[slot];
    memset(g, 0, sizeof(*g));
    g->used = 1;
    g->wid = slot + 1;
    g->pid = current->pid;
    g->win = win;

    log_printf(LOG_LEVEL_INFO, "gui: window %d \"%s\" %dx%d created for pid %d\n",
               g->wid, win->title, w, h, g->pid);
    return g->wid;
}

static long sys_gui_destroy(int wid) {
    struct gui_win *g = gui_find_owned(wid);
    if (!g) return -ESRCH;
    gui_destroy_locked(g);
    return 0;
}

static long sys_gui_map(int wid) {
    struct gui_win *g = gui_find_owned(wid);
    if (!g || !g->win) return -ESRCH;
    if (g->map_va) return (long)g->map_va;

    uint32_t w = (uint32_t)g->win->width;
    uint32_t h = (uint32_t)g->win->height;
    uint64_t fb = (uint64_t)(uintptr_t)g->win->framebuffer;
    if (!fb) return -ENOMEM;

    uint64_t fb_off = fb & (PAGE_SIZE - 1);
    uint64_t need = fb_off + (uint64_t)w * h * 4;
    uint64_t pages = (need + PAGE_SIZE - 1) / PAGE_SIZE;
    uint64_t len = pages * PAGE_SIZE;

    if (current->mmap_base == 0) current->mmap_base = ASLR_MMAP_BASE;
    uint64_t start = vma_find_gap(current, current->mmap_base, len,
                                  ASLR_MMAP_LIMIT);
    if (!start) return -ENOMEM;

    const uint64_t pte = PTE_PRESENT | PTE_RW | PTE_USER;
    for (uint64_t i = 0; i < pages; i++) {
        if (map_page(current->cr3, start + i * PAGE_SIZE,
                     (fb & ~(PAGE_SIZE - 1)) + i * PAGE_SIZE, pte) != 0) {
            for (uint64_t j = 0; j < i; j++)
                unmap_page(current->cr3, start + j * PAGE_SIZE);
            return -ENOMEM;
        }
    }
    if (vma_register(current, start, start + len, VM_READ | VM_WRITE) != 0) {
        for (uint64_t i = 0; i < pages; i++)
            unmap_page(current->cr3, start + i * PAGE_SIZE);
        return -ENOMEM;
    }

    current->mmap_base = start + len;
    g->map_start = start;
    g->map_len = len;
    g->fb_phys = fb & ~(PAGE_SIZE - 1);
    g->fb_off = (uint32_t)fb_off;
    g->map_va = start + fb_off;

    log_printf(LOG_LEVEL_DEBUG,
               "gui: window %d buffer %p mapped at %p (%llu pages)\n",
               wid, (void *)fb, (void *)g->map_va, (unsigned long long)pages);
    return (long)g->map_va;
}

static long sys_gui_present(int wid) {
    struct gui_win *g = gui_find_owned(wid);
    if (!g || !g->win) return -ESRCH;
    drm_window_mark_dirty(g->win);
    drm_compositor_render();
    drm_compositor_swap();
    return 0;
}

static long sys_gui_poll(int wid, struct gui_event __user *uev) {
    struct gui_win *g = gui_find_owned(wid);
    if (!g || !uev) return -EINVAL;

    uint32_t head = g->q_head;
    if (head == g->q_tail) return 0;          /* no event pending */

    struct drm_input_event ev = g->evq[head % GUI_EVENT_QUEUE];
    g->q_head = head + 1;

    struct gui_event out;
    memset(&out, 0, sizeof(out));
    out.type          = ev.type;
    out.key_code      = ev.key_code;
    out.key_modifiers = ev.key_modifiers;
    out.mouse_x       = ev.mouse_x;
    out.mouse_y       = ev.mouse_y;
    out.mouse_button  = ev.mouse_button;

    if (safe_copy_to_user(uev, &out, sizeof(out)) != 0) return -EFAULT;
    return 1;
}

static long sys_gui_text(int wid, int x, int y, const char __user *utext,
                         uint32_t fg, uint32_t bg) {
    struct gui_win *g = gui_find_owned(wid);
    if (!g || !g->win) return -ESRCH;
    if (!utext) return -EINVAL;

    char line[256];
    memset(line, 0, sizeof(line));
    size_t n = 0;
    /* Copy at most one line; stop at NUL or the buffer end. */
    while (n < sizeof(line) - 1) {
        char c;
        if (safe_copy_from_user(&c, utext + n, 1) != 0) return -EFAULT;
        if (c == '\0') break;
        line[n++] = c;
    }
    line[n] = '\0';
    if (n == 0) return 0;

    drm_buf_draw_text(g->win->framebuffer, g->win->width * 4,
                      g->win->width, g->win->height, x, y, line, fg, bg);
    drm_window_mark_dirty(g->win);
    return (long)n;
}

static long sys_gui_fill(int wid, int x, int y, int w, int h, uint32_t color) {
    struct gui_win *g = gui_find_owned(wid);
    if (!g || !g->win) return -ESRCH;
    /*
     * FIXED (1.0): GUI-FILL-OOB — x/y/w/h are userspace-controlled and the
     * window framebuffer is a kmalloc block.  drm_fill_rect() cannot clip
     * the right/bottom edge (no surface size), so a single oversized fill
     * wrote past the allocation through the kernel heap.  Clip against the
     * real window dimensions first; the bounded helper re-checks anyway.
     */
    if (!g->win->framebuffer) return -ENODEV;
    int sw = g->win->width;
    int sh = g->win->height;
    if (sw <= 0 || sh <= 0) return -EINVAL;
    if (w <= 0 || h <= 0) return 0;            /* nothing to draw */
    drm_fill_rect_bounded(g->win->framebuffer, g->win->width * 4, sw, sh,
                          x, y, w, h, color);
    drm_window_mark_dirty(g->win);
    return 0;
}

static long sys_gui_move(int wid, int x, int y) {
    struct gui_win *g = gui_find_owned(wid);
    if (!g || !g->win) return -ESRCH;
    drm_window_move(g->win, x, y);
    return 0;
}

/* ================================================================
 * Syscall dispatch table entries
 * ================================================================ */
long gui_syscall_dispatch(long num, uint64_t a1, uint64_t a2, uint64_t a3,
                          uint64_t a4, uint64_t a5, uint64_t a6) {
    switch (num) {
    case SYS_gui_create:
        return sys_gui_create((int)a1, (int)a2, (int)a3, (int)a4,
                              (const char __user *)a5);
    case SYS_gui_destroy: return sys_gui_destroy((int)a1);
    case SYS_gui_map:     return sys_gui_map((int)a1);
    case SYS_gui_present: return sys_gui_present((int)a1);
    case SYS_gui_poll:    return sys_gui_poll((int)a1, (struct gui_event __user *)a2);
    case SYS_gui_text:
        return sys_gui_text((int)a1, (int)a2, (int)a3,
                            (const char __user *)a4, (uint32_t)a5, (uint32_t)a6);
    case SYS_gui_fill:
        return sys_gui_fill((int)a1, (int)a2, (int)a3, (int)a4, (int)a5,
                            (uint32_t)a6);
    case SYS_gui_move:    return sys_gui_move((int)a1, (int)a2, (int)a3);
    default: return -ENOSYS;
    }
}

/* 1 when @win is owned by a user-space client (used for keyboard focus). */
int gui_window_has_client(struct drm_window *win) {
    if (!win) return 0;
    for (int i = 0; i < GUI_MAX_WINDOWS; i++) {
        if (g_wins[i].used && g_wins[i].win == win) return g_wins[i].pid != 0;
    }
    return 0;
}

/* ================================================================
 * Input routing
 * ================================================================ */
void gui_input_push(struct drm_window *win, const struct drm_input_event *ev) {
    if (!win || !ev) return;
    for (int i = 0; i < GUI_MAX_WINDOWS; i++) {
        struct gui_win *g = &g_wins[i];
        if (!g->used || g->win != win) continue;
        uint32_t tail = g->q_tail;
        if (tail - g->q_head >= GUI_EVENT_QUEUE) return;   /* full: drop */
        g->evq[tail % GUI_EVENT_QUEUE] = *ev;
        __sync_synchronize();
        g->q_tail = tail + 1;
        return;
    }
}

/* ================================================================
 * Lifecycle
 * ================================================================ */
void gui_release_pid(int pid) {
    if (!g_gui_ready) return;
    for (int i = 0; i < GUI_MAX_WINDOWS; i++) {
        struct gui_win *g = &g_wins[i];
        if (!g->used || g->pid != pid) continue;
        log_printf(LOG_LEVEL_INFO, "gui: releasing window %d of pid %d\n",
                   g->wid, pid);
        /* The address space is going away; drop the window (and its buffer)
         * without touching the dying page tables. */
        if (g->win) drm_window_destroy(g->win);
        memset(g, 0, sizeof(*g));
    }
}

/* ================================================================
 * Self-test
 * ================================================================ */
int gui_selftest(void) {
    extern int selftest_check(const char *name, int passed);

    if (!g_compositor_ready()) {
        return !selftest_check(
            "gui: compositor present (SKIP: headless boot, no framebuffer)", 1);
    }

    int fails = 0;
    struct drm_window *w = drm_window_create(10, 10, 200, 120, "selftest-gui");
    fails += !selftest_check("gui: window creation through the compositor",
                             w != NULL);
    if (!w) return fails;

    /* Fill + text must actually change pixels.  Compare the number of pixels
     * that differ between the filled background and the same background with
     * a glyph string on top: a single-pixel probe misses the top rows of most
     * glyphs (they start at row 1-2 of the cell). */
    drm_fill_rect(w->framebuffer, w->width * 4, 0, 0, w->width, w->height,
                  0x00202020);
    uint32_t *px = (uint32_t *)w->framebuffer;
    uint32_t changed = 0;
    for (int i = 0; i < 200 * 120; i += 7) {
        if (px[i] != 0x00202020) changed++;
    }
    uint32_t before = changed;

    drm_buf_draw_text(w->framebuffer, w->width * 4, w->width, w->height,
                      2, 2, "Aurora", 0x00FFFFFF, 0x00202020);
    changed = 0;
    for (int i = 0; i < 200 * 120; i += 7) {
        if (px[i] != 0x00202020) changed++;
    }
    fails += !selftest_check("gui: text blit changes pixels",
                             before == 0 && changed > 10);

    /* Input routing: push an event, read it back through the queue.
     *
     * FIXED (1.0): GUI-SELFTEST-FAKE — the assertion used to be
     * `delivered || 1`, i.e. always true: it "passed" whether or not the
     * queue worked.  A kernel-created window has no client slot, so the
     * queue path was never exercised at all.  Register a client slot for the
     * duration of the check and assert on the real queue contents. */
    int slot = -1;
    for (int i = 0; i < GUI_MAX_WINDOWS; i++) {
        if (!g_wins[i].used) { slot = i; break; }
    }
    if (slot >= 0) {
        struct gui_win *g = &g_wins[slot];
        memset(g, 0, sizeof(*g));
        g->used = 1;
        g->wid  = slot + 1;              /* wid space is 1..GUI_MAX_WINDOWS */
        g->pid  = current ? current->pid : 0;
        g->win  = w;
    }

    struct drm_input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = DRM_EV_KEY;
    ev.key_code = 'x';
    gui_input_push(w, &ev);
    int delivered = 0;
    if (slot >= 0) {
        struct gui_win *g = &g_wins[slot];
        delivered = (g->q_tail - g->q_head) == 1 &&
                    g->evq[g->q_head % GUI_EVENT_QUEUE].key_code == 'x';
        memset(g, 0, sizeof(*g));          /* drop the temporary slot */
    }
    fails += !selftest_check("gui: input events are queued per window",
                             delivered == 1);

    drm_window_destroy(w);
    return fails;
}
