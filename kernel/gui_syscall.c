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
 *
 * FIXED (v4.11.0): P1-29 — the client-slot table g_wins[] and the per-window
 * event queues used to be read/written with no lock: gui_input_push() (an IRQ
 * producer) could enqueue into a slot that sys_gui_create()/gui_release_pid()
 * were memset()ing at that very moment.  All client-side state is now
 * protected by the compositor's single GUI lock (g_gui_lock, defined in
 * drm.c), the same lock that protects window lifetime.  One lock means one
 * order: no gui_syscall->drm lock nesting inversion is possible.
 *
 * Locking rules for this file:
 *   - never hold g_gui_lock across a user-memory copy (safe_copy_from_user/
 *     to_user may fault and take the page-fault path) nor across page-table
 *     work (map_page/unmap_page/vma_* can take pt_lock and wait for TLB
 *     shootdown ACKs).  Both are done after dropping the lock.
 *   - every mutation/read of g_wins[], g_gui_ready and a window's state is
 *     inside gui_lock()/gui_unlock().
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

/* FIXED (v4.11.0): P0-8/P1-29 — the one compositor lock (defined in drm.c). */
extern spinlock_t g_gui_lock;

static inline uint64_t gui_lock(void) {
    return spin_lock_irqsave_ex(&g_gui_lock);
}
static inline void gui_unlock(uint64_t flags) {
    spin_unlock_irqrestore_ex(&g_gui_lock, flags);
}

struct gui_win {
    int  used;
    int  wid;
    int  pid;
    struct drm_window *win;

    /* client input queue (all producers/consumers hold g_gui_lock) */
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
    uint64_t flags = gui_lock();
    memset(g_wins, 0, sizeof(g_wins));
    g_gui_ready = 1;
    gui_unlock(flags);
    log_printf(LOG_LEVEL_INFO,
               "gui: window syscalls ready (%d client slots, keys/mouse routed)\n",
               GUI_MAX_WINDOWS);
}

/* ================================================================
 * Helpers (caller holds g_gui_lock)
 * ================================================================ */

static struct gui_win *gui_find_by_wid_locked(int wid) {
    if (wid <= 0 || wid > GUI_MAX_WINDOWS) return NULL;
    struct gui_win *g = &g_wins[wid - 1];
    if (!g->used || g->wid != wid) return NULL;
    return g;
}

/*
 * Only the owning PROCESS may touch a window.
 * FIXED (v4.15.1): P3-30 — ownership compared pid (task id), so a pthread
 * sibling of the creating thread could neither use nor destroy the process's
 * windows (main creates the window, worker draws → EPERM).  Ownership is
 * per thread group: store and compare tgid.
 */
static struct gui_win *gui_find_owned_locked(int wid) {
    struct gui_win *g = gui_find_by_wid_locked(wid);
    if (!g) return NULL;
    if (!current || g->pid != current->tgid) return NULL;
    return g;
}

/*
 * Drop a client buffer mapping.  FIXED (v4.11.0): P0-8 — must be called
 * WITHOUT g_gui_lock: map_page()/unmap_page() take pt_lock and can wait for
 * TLB-shootdown ACKs from other CPUs, so doing this under the GUI lock would
 * invert the GUI->pt_lock order against a page-table holder waiting for this
 * CPU's ACK.
 */
static void gui_unmap_range(uint64_t map_va, uint64_t map_start,
                            uint64_t map_len) {
    if (!map_va || !map_len) return;
    if (current && current->cr3) {
        for (uint64_t off = 0; off < map_len; off += PAGE_SIZE)
            unmap_page(current->cr3, map_start + off);
        vma_unmap_range(current, map_start, map_start + map_len);
    }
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

    /* User-memory copy happens before the lock is taken. */
    char title[GUI_MAX_TITLE + 1];
    memset(title, 0, sizeof(title));
    if (utitle) {
        if (safe_copy_from_user(title, utitle, GUI_MAX_TITLE) != 0)
            return -EFAULT;
        title[GUI_MAX_TITLE] = '\0';
    } else {
        memcpy(title, "window", 7);
    }

    /* Reserve the client slot first (short critical section). */
    uint64_t flags = gui_lock();
    if (!g_gui_ready) {
        gui_unlock(flags);
        return -ENODEV;
    }
    int slot = -1;
    for (int i = 0; i < GUI_MAX_WINDOWS; i++) {
        if (!g_wins[i].used) { slot = i; break; }
    }
    if (slot < 0) {
        gui_unlock(flags);
        return -EMFILE;
    }
    struct gui_win *g = &g_wins[slot];
    memset(g, 0, sizeof(*g));
    g->used = 1;                 /* reserved until drm_window_create returns */
    g->wid = slot + 1;
    g->pid = current->tgid;   /* FIXED (v4.15.1): P3-30 — owning thread group */
    int wid = g->wid;
    gui_unlock(flags);

    /*
     * Create the compositor window WITHOUT the GUI lock: drm_window_create()
     * allocates and clears the client framebuffer (up to GUI_MAX_DIM^2 * 4
     * bytes), which must not run with interrupts off.
     */
    struct drm_window *win = drm_window_create(x, y, w, h, title);

    flags = gui_lock();
    if (!win) {
        memset(g, 0, sizeof(*g));
        gui_unlock(flags);
        return -ENOMEM;
    }
    g->win = win;
    gui_unlock(flags);

    log_printf(LOG_LEVEL_INFO, "gui: window %d \"%s\" %dx%d created for pid %d\n",
               wid, title, w, h, current ? current->pid : 0);
    return wid;
}

static long sys_gui_destroy(int wid) {
    uint64_t map_va = 0, map_start = 0, map_len = 0;
    struct drm_window *win = NULL;

    uint64_t flags = gui_lock();
    struct gui_win *g = gui_find_owned_locked(wid);
    if (!g) {
        gui_unlock(flags);
        return -ESRCH;
    }
    map_va = g->map_va;
    map_start = g->map_start;
    map_len = g->map_len;
    win = g->win;
    memset(g, 0, sizeof(*g));
    gui_unlock(flags);

    /* Address-space work and window teardown happen outside the GUI lock. */
    gui_unmap_range(map_va, map_start, map_len);
    if (win) drm_window_destroy(win);
    return 0;
}

static long sys_gui_map(int wid) {
    uint32_t w, h;
    uint64_t fb;
    uint64_t existing;

    uint64_t flags = gui_lock();
    if (!g_gui_ready) {
        gui_unlock(flags);
        return -ENODEV;
    }
    struct gui_win *g = gui_find_owned_locked(wid);
    if (!g || !g->win) {
        gui_unlock(flags);
        return -ESRCH;
    }
    existing = g->map_va;
    if (existing) {
        gui_unlock(flags);
        return (long)existing;
    }
    w = (uint32_t)g->win->width;
    h = (uint32_t)g->win->height;
    fb = (uint64_t)(uintptr_t)g->win->framebuffer;
    gui_unlock(flags);

    if (!fb) return -ENOMEM;

    uint64_t fb_off = fb & (PAGE_SIZE - 1);
    uint64_t need = fb_off + (uint64_t)w * h * 4;
    uint64_t pages = (need + PAGE_SIZE - 1) / PAGE_SIZE;
    uint64_t len = pages * PAGE_SIZE;

    if (current->mmap_base == 0) current->mmap_base = ASLR_MMAP_BASE;
    uint64_t start = vma_find_gap(current, current->mmap_base, len,
                                  ASLR_MMAP_LIMIT);
    if (!start) return -ENOMEM;

    /*
     * FIXED (v4.14.0): P2-1 — the framebuffer is a kmalloc block owned by
     * the compositor window, not a refcounted user allocation.  Mark every
     * leaf PTE_DONTCOPY so fork leaves a hole, page-table teardown never
     * page_ref_dec()s the compositor's pages (freeing interior pages of an
     * order-N kmalloc block), and munmap/madvise never drop a reference
     * this mapping never took.  The software bit is preserved by mprotect.
     */
    const uint64_t pte = PTE_PRESENT | PTE_RW | PTE_USER | PTE_DONTCOPY;
    for (uint64_t i = 0; i < pages; i++) {
        if (map_page(current->cr3, start + i * PAGE_SIZE,
                     (fb & ~(PAGE_SIZE - 1)) + i * PAGE_SIZE, pte) != 0) {
            for (uint64_t j = 0; j < i; j++)
                unmap_page(current->cr3, start + j * PAGE_SIZE);
            return -ENOMEM;
        }
    }
    /*
     * FIXED (v4.14.0): P2-1 — VM_DONTCOPY mirrors the PTE bit so
     * vma_clone() does not give a fork child a VMA for the parent's
     * framebuffer.  VM_SHM additionally keeps swap_out_any() away from
     * this non-anonymous, kernel-owned mapping.
     */
    if (vma_register(current, start, start + len,
                     VM_READ | VM_WRITE | VM_SHM | VM_DONTCOPY) != 0) {
        for (uint64_t i = 0; i < pages; i++)
            unmap_page(current->cr3, start + i * PAGE_SIZE);
        return -ENOMEM;
    }

    current->mmap_base = start + len;

    /* Publish the mapping.  Only the owning task can destroy/replace its
     * window, so the slot is still ours; the lock still keeps the fields
     * consistent for any concurrent GUI_POLL/input producer. */
    flags = gui_lock();
    g = gui_find_owned_locked(wid);
    if (g && g->win) {
        g->map_start = start;
        g->map_len = len;
        g->fb_phys = fb & ~(PAGE_SIZE - 1);
        g->fb_off = (uint32_t)fb_off;
        g->map_va = start + fb_off;
        existing = g->map_va;
    }
    gui_unlock(flags);

    if (!existing) {
        /* The window disappeared between the two critical sections (only a
         * bogus caller can do that); roll the mapping back. */
        for (uint64_t i = 0; i < pages; i++)
            unmap_page(current->cr3, start + i * PAGE_SIZE);
        vma_unmap_range(current, start, start + len);
        return -ESRCH;
    }

    log_printf(LOG_LEVEL_DEBUG,
               "gui: window %d buffer %p mapped at %p (%llu pages)\n",
               wid, (void *)fb, (void *)existing, (unsigned long long)pages);
    return (long)existing;
}

static long sys_gui_present(int wid) {
    struct drm_window *win = NULL;

    uint64_t flags = gui_lock();
    if (!g_gui_ready) {
        gui_unlock(flags);
        return -ENODEV;
    }
    struct gui_win *g = gui_find_owned_locked(wid);
    if (g && g->win) win = g->win;
    gui_unlock(flags);

    if (!win) return -ESRCH;
    drm_window_mark_dirty(win);
    drm_compositor_render();
    drm_compositor_swap();
    return 0;
}

static long sys_gui_poll(int wid, struct gui_event __user *uev) {
    if (!uev) return -EINVAL;

    struct drm_input_event ev;
    uint64_t flags = gui_lock();
    if (!g_gui_ready) {
        gui_unlock(flags);
        return -ENODEV;
    }
    struct gui_win *g = gui_find_owned_locked(wid);
    if (!g) {
        gui_unlock(flags);
        return -EINVAL;
    }
    uint32_t head = g->q_head;
    if (head == g->q_tail) {
        gui_unlock(flags);
        return 0;          /* no event pending */
    }
    ev = g->evq[head % GUI_EVENT_QUEUE];
    g->q_head = head + 1;
    gui_unlock(flags);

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
    if (!utext) return -EINVAL;

    /* Copy the user string first: the GUI lock must not be held across a
     * potentially faulting user access. */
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

    void *fb;
    uint32_t win_w, win_h;
    struct drm_window *win;

    uint64_t flags = gui_lock();
    if (!g_gui_ready) {
        gui_unlock(flags);
        return -ENODEV;
    }
    struct gui_win *g = gui_find_owned_locked(wid);
    if (!g || !g->win) {
        gui_unlock(flags);
        return -ESRCH;
    }
    win = g->win;
    fb = win->framebuffer;
    win_w = (uint32_t)win->width;
    win_h = (uint32_t)win->height;
    gui_unlock(flags);

    if (!fb) return -ENODEV;
    drm_buf_draw_text(fb, (int)win_w * 4, (int)win_w, (int)win_h,
                      x, y, line, fg, bg);
    drm_window_mark_dirty(win);
    return (long)n;
}

static long sys_gui_fill(int wid, int x, int y, int w, int h, uint32_t color) {
    void *fb;
    int sw, sh;

    uint64_t flags = gui_lock();
    if (!g_gui_ready) {
        gui_unlock(flags);
        return -ENODEV;
    }
    struct gui_win *g = gui_find_owned_locked(wid);
    if (!g || !g->win) {
        gui_unlock(flags);
        return -ESRCH;
    }
    /*
     * FIXED (1.0): GUI-FILL-OOB — x/y/w/h are userspace-controlled and the
     * window framebuffer is a kmalloc block.  drm_fill_rect() cannot clip
     * the right/bottom edge (no surface size), so a single oversized fill
     * wrote past the allocation through the kernel heap.  Clip against the
     * real window dimensions first; the bounded helper re-checks anyway.
     */
    fb = g->win->framebuffer;
    sw = g->win->width;
    sh = g->win->height;
    struct drm_window *win = g->win;
    gui_unlock(flags);

    if (!fb) return -ENODEV;
    if (sw <= 0 || sh <= 0) return -EINVAL;
    if (w <= 0 || h <= 0) return 0;            /* nothing to draw */
    drm_fill_rect_bounded(fb, sw * 4, sw, sh, x, y, w, h, color);
    drm_window_mark_dirty(win);
    return 0;
}

static long sys_gui_move(int wid, int x, int y) {
    struct drm_window *win = NULL;

    uint64_t flags = gui_lock();
    if (!g_gui_ready) {
        gui_unlock(flags);
        return -ENODEV;
    }
    struct gui_win *g = gui_find_owned_locked(wid);
    if (g && g->win) win = g->win;
    gui_unlock(flags);

    if (!win) return -ESRCH;
    drm_window_move(win, x, y);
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
    int owned = 0;
    uint64_t flags = gui_lock();
    for (int i = 0; i < GUI_MAX_WINDOWS; i++) {
        if (g_wins[i].used && g_wins[i].win == win) {
            owned = g_wins[i].pid != 0;
            break;
        }
    }
    gui_unlock(flags);
    return owned;
}

/* ================================================================
 * Input routing
 * ================================================================ */

/* FIXED (v4.11.0): P1-29 — the IRQ producer and sys_gui_poll()/create()/
 * release() now share g_gui_lock, so an event can no longer be queued into a
 * slot that is being created, cleared or reused. */
void gui_input_push(struct drm_window *win, const struct drm_input_event *ev) {
    if (!win || !ev) return;

    uint64_t flags = gui_lock();
    for (int i = 0; i < GUI_MAX_WINDOWS; i++) {
        struct gui_win *g = &g_wins[i];
        if (!g->used || g->win != win) continue;
        uint32_t tail = g->q_tail;
        if (tail - g->q_head >= GUI_EVENT_QUEUE) {
            gui_unlock(flags);
            return;   /* full: drop */
        }
        g->evq[tail % GUI_EVENT_QUEUE] = *ev;
        g->q_tail = tail + 1;
        break;
    }
    gui_unlock(flags);
}

/* ================================================================
 * Lifecycle
 * ================================================================ */
void gui_release_pid(int pid) {
    if (!g_gui_ready) return;

    struct drm_window *dead[GUI_MAX_WINDOWS];
    int dead_wid[GUI_MAX_WINDOWS];
    int ndead = 0;

    uint64_t flags = gui_lock();
    for (int i = 0; i < GUI_MAX_WINDOWS; i++) {
        struct gui_win *g = &g_wins[i];
        if (!g->used || g->pid != pid) continue;
        dead[ndead] = g->win;
        dead_wid[ndead] = g->wid;
        ndead++;
        /* The address space is going away; drop the window (and its buffer)
         * without touching the dying page tables. */
        memset(g, 0, sizeof(*g));
    }
    gui_unlock(flags);

    for (int i = 0; i < ndead; i++) {
        log_printf(LOG_LEVEL_INFO, "gui: releasing window %d of pid %d\n",
                   dead_wid[i], pid);
        if (dead[i]) drm_window_destroy(dead[i]);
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
    uint64_t flags = gui_lock();
    for (int i = 0; i < GUI_MAX_WINDOWS; i++) {
        if (!g_wins[i].used) { slot = i; break; }
    }
    if (slot >= 0) {
        struct gui_win *g = &g_wins[slot];
        memset(g, 0, sizeof(*g));
        g->used = 1;
        g->wid  = slot + 1;              /* wid space is 1..GUI_MAX_WINDOWS */
        g->pid  = current ? current->tgid : 0;   /* FIXED (v4.15.1): P3-30 */
        g->win  = w;
    }
    gui_unlock(flags);

    struct drm_input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = DRM_EV_KEY;
    ev.key_code = 'x';
    gui_input_push(w, &ev);
    int delivered = 0;
    if (slot >= 0) {
        flags = gui_lock();
        struct gui_win *g = &g_wins[slot];
        delivered = (g->q_tail - g->q_head) == 1 &&
                    g->evq[g->q_head % GUI_EVENT_QUEUE].key_code == 'x';
        memset(g, 0, sizeof(*g));          /* drop the temporary slot */
        gui_unlock(flags);
    }
    fails += !selftest_check("gui: input events are queued per window",
                             delivered == 1);

    drm_window_destroy(w);
    return fails;
}
