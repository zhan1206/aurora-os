/*
 * keyboard.c - PS/2 keyboard driver with modifier keys + multi-byte scancodes (FIXED)
 *
 * Fixes:
 *   - Shift/Ctrl/Alt modifier key state tracking (Report §7.2, issue #1)
 *   - Multi-byte scancode state machine (E0 prefix, E1 prefix) (Report §7.2, issue #2)
 *   - Shift-modified character map (uppercase, symbols)
 *   - Caps Lock tracking
 *   - Ctrl key combinations (Ctrl+C → detected and logged)
 *     (Report §7.2, issue #3)
 */

#include "include/log.h"
#include "include/portio.h"
#include "include/print.h"
#include "console.h"
#include "sched.h"
#include "signal.h"
#include "pagetable.h"   /* FIXED (v4.11.0): P2-43 — get_kernel_cr3() */
#include "perf.h"
#include "drm.h"
#include "include/gui.h"   /* L3: GUI_KEY_* / GUI_MOD_* */
#include <stdint.h>
#include <string.h>

/* FIXED (v4.11.0): P2-43 — foreground-job inputs, consumed in task context. */
extern int console_get_reader_pid(void);
/* FIXED (v4.11.0): P0-8 — compositor key routing in one critical section
 * (implemented in drm.c; drm.h is not extended to keep the change local). */
extern int drm_input_queue_key(int key_code, int key_modifiers);

/*
 * Deferred IRQ-side work (P2-43/P0-8).  IRQ1 must stay minimal: it latches
 * these and the idle-loop input poll (gui_input.c) performs the actual
 * compositor repaint and signal delivery in task context.
 */
static volatile int g_sigint_pending;      /* Ctrl+C pressed */
static volatile int g_sigint_target_pid;   /* task running at that moment */
static volatile int g_alt_tab_pending;     /* Alt+Tab focus cycle requested */

/* ================================================================
 * Modifier key state
 * ================================================================ */
#define MOD_LSHIFT   0x01
#define MOD_RSHIFT   0x02
#define MOD_LCTRL    0x04
#define MOD_RCTRL    0x08
#define MOD_LALT     0x10
#define MOD_RALT     0x20
#define MOD_CAPSLOCK 0x40
#define MOD_NUMLOCK  0x80

/* NOTE: Keyboard modifier state is shared across all processes.  // FIXED (v4.3.0): NEW-30 KB-MODIFIER
 * This is inherently a hardware limitation - there is only one keyboard.
 * Full virtualization would require per-process virtual keyboard state.
 *
 * FIXED (v4.5.0): P3-KBD-LOCK — audit noted these globals are unlocked.
 * Invariant: every access below is inside the IRQ1 handler (interrupt
 * context, IF cleared by the interrupt gate, single delivery path via
 * the PIC).  There is no task-context reader, so the state is in
 * practice serialized; adding a spinlock here would risk a self-deadlock
 * (IRQ spinning on a lock held by the interrupted context).  If a
 * task-context reader (e.g. ioctl to query modifiers) is ever added,
 * protect these with irq_save + spinlock on BOTH sides. */
static uint8_t modifiers = 0;
static uint8_t caps_lock_on = 0;

/* E0/E1 prefix state machine */
static int e0_prefix = 0;  /* 0=normal, 1=E0 seen, 2=E1 seen */
/* FIXED (v4.6.0): RPT-§11.3 — remaining bytes of the Pause/Break
 * sequence, which starts with E1 and is six bytes long. */
static int e1_remaining = 0;

/* E0-prefixed key scancodes (make codes) */
#define SC_E0_UP      0x48
#define SC_E0_DOWN    0x50
#define SC_E0_LEFT    0x4B
#define SC_E0_RIGHT   0x4D
#define SC_E0_HOME    0x47
#define SC_E0_END     0x4F
#define SC_E0_PGUP    0x49
#define SC_E0_PGDN    0x51
#define SC_E0_INSERT  0x52
#define SC_E0_DELETE  0x53

/* Generate ANSI escape sequence for special keys */
static void send_ansi_seq(const char *seq) {
    for (; *seq; seq++) console_input_char(*seq);
}

/* Scancode → base character map (unshifted) */
static const char scancode_base[128] = {
      0,  27, '1','2','3','4','5','6','7','8','9','0','-','=','\b','\t',
    'q','w','e','r','t','y','u','i','o','p','[',']','\n',  0,'a','s',
    'd','f','g','h','j','k','l',';','\'','`',  0,'\\','z','x','c','v',
    'b','n','m',',','.','/',  0,'*',  0,' ',  0,
    /* F1-F10 */
     0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    /* numlock, scrolllock */
     0,  0,
    /* keypad 7,8,9,-,4,5,6,+,1,2,3,0,del */
    '7','8','9','-','4','5','6','+','1','2','3','0','.',
     0,  0,  0,
    /* F11, F12 */
     0,  0,
};

/* Shifted character map — must match scancode_base size (128) */
static const char scancode_shifted[] = {
      0,  27, '!','@','#','$','%','^','&','*','(',')','_','+','\b','\t',
    'Q','W','E','R','T','Y','U','I','O','P','{','}','\n',  0,'A','S',
    'D','F','G','H','J','K','L',':','"','~',  0,'|','Z','X','C','V',
    'B','N','M','<','>','?',  0,'*',  0,' ',  0,
      0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
      0,  0,
    '7','8','9','-','4','5','6','+','1','2','3','0','.',
      0,  0,  0,
      0,  0,
    /* Pad to 128 entries to match scancode_base */
      0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
      0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
      0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
};

/* ================================================================
 * Modifier scancode ranges
 * ================================================================ */
#define SC_LCTRL   0x1D
#define SC_LSHIFT  0x2A
#define SC_RSHIFT  0x36
#define SC_LALT    0x38
#define SC_CAPSLOCK 0x3A
#define SC_RCTRL_E0 0x1D  /* E0 prefix */
#define SC_RALT_E0  0x38  /* E0 prefix */
#define SC_EXTENDED 0xE0

/* ================================================================
 * Keyboard interrupt handler
 * ================================================================ */

void keyboard_c_handler(void *stack) {
    (void)stack;

    /* Performance counter: count each keyboard interrupt */
    perf_inc(PERF_IRQ_COUNT);
    /* FIXED (v4.7.3): per-vector counter for /proc/interrupts (audit B-07). */
    perf_irq_inc(33, "keyboard");

    uint8_t sc = inb(0x60);

    /* --- Multi-byte prefix handling --- */
    /*
     * FIXED (v4.6.0): RPT-§11.3 — the Pause/Break key sends the six-byte
     * sequence E1 1D 45 E1 9D C5.  Only the first byte used to be treated
     * as a prefix; the remaining bytes leaked into the normal scancode
     * path, perturbing the prefix state.  Swallow the rest of the sequence.
     */
    if (e1_remaining > 0) {
        e1_remaining--;
        if (e1_remaining == 0) e0_prefix = 0;
        return;
    }
    if (sc == 0xE0) {
        e0_prefix = 1;
        return;
    }
    if (sc == 0xE1) {
        e0_prefix = 2;      /* Pause/Break sequence (E1 1D 45 E1 9D C5) */
        e1_remaining = 5;
        return;
    }

    /* --- Break code detection (bit 7 set) --- */
    int is_break = (sc & 0x80) != 0;
    uint8_t make_code = sc & 0x7F;

    /* --- Modifier key handling --- */
    if (!e0_prefix) {
        switch (make_code) {
            case SC_LSHIFT:
                if (is_break) modifiers &= ~MOD_LSHIFT;
                else          modifiers |= MOD_LSHIFT;
                goto done;
            case SC_RSHIFT:
                if (is_break) modifiers &= ~MOD_RSHIFT;
                else          modifiers |= MOD_RSHIFT;
                goto done;
            case SC_LCTRL:
                if (is_break) modifiers &= ~MOD_LCTRL;
                else          modifiers |= MOD_LCTRL;
                goto done;
            case SC_LALT:
                if (is_break) modifiers &= ~MOD_LALT;
                else          modifiers |= MOD_LALT;
                goto done;
            case SC_CAPSLOCK:
                if (!is_break) {
                    caps_lock_on ^= 1;
                }
                goto done;
        }
    } else {
        /* E0-prefixed modifier keys */
        switch (make_code) {
            case SC_RCTRL_E0:
                if (is_break) modifiers &= ~MOD_RCTRL;
                else          modifiers |= MOD_RCTRL;
                goto done;
            case SC_RALT_E0:
                if (is_break) modifiers &= ~MOD_RALT;
                else          modifiers |= MOD_RALT;
                goto done;
        }
    }

    /* --- Regular key: only process make codes --- */
    if (is_break) goto done;
    /* Bounds check: reject scancodes >= 128 to prevent OOB access
     * to scancode_base[128] and scancode_shifted[128] arrays. */
    if (make_code >= 128) goto done;

    /* --- E0-prefixed special keys --- */
    if (e0_prefix == 1) {
        switch (make_code) {
            case SC_E0_UP:    send_ansi_seq("\x1b[A");  goto done;
            case SC_E0_DOWN:  send_ansi_seq("\x1b[B");  goto done;
            case SC_E0_RIGHT: send_ansi_seq("\x1b[C");  goto done;
            case SC_E0_LEFT:  send_ansi_seq("\x1b[D");  goto done;
            case SC_E0_HOME:  send_ansi_seq("\x1b[H");  goto done;
            case SC_E0_END:   send_ansi_seq("\x1b[F");  goto done;
            case SC_E0_DELETE:send_ansi_seq("\x1b[3~"); goto done;
            case SC_E0_PGUP:  /* not handled in console */  goto done;
            case SC_E0_PGDN:  /* not handled in console */  goto done;
            case SC_E0_INSERT:/* toggle insert mode */      goto done;
            default: break;
        }
    }

    /* --- Determine shift state --- */
    int shifted = (modifiers & (MOD_LSHIFT | MOD_RSHIFT)) != 0;

    /* Caps Lock inverts shift for letters */
    int is_letter = (make_code >= 16 && make_code <= 25) ||  /* Q-P */
                    (make_code >= 30 && make_code <= 38) ||  /* A-L */
                    (make_code >= 44 && make_code <= 50);    /* Z-M */
    if (is_letter && caps_lock_on) shifted = !shifted;

    /* --- Map scancode to character --- */
    char ch;
    if (shifted && make_code < sizeof(scancode_shifted)) {
        ch = scancode_shifted[make_code];
    } else if (make_code < sizeof(scancode_base)) {
        ch = scancode_base[make_code];
    } else {
        ch = 0;
    }

    if (ch == 0) goto done;  /* unmapped key */

    /*
     * L3: when the focused compositor window belongs to a user-space client,
     * the keyboard belongs to that application, not to the kernel console.
     *
     * The app gets the *unmodified* character plus the modifier bits, so
     * Ctrl+S arrives as ('s', MOD_CTRL) instead of the ASCII control code
     * that the console path below would produce.  Extended (E0-prefixed)
     * navigation keys carry GUI_KEY_* codes because they have no ASCII
     * representation.
     *
     * FIXED (v4.11.0): P0-8 — drm_input_queue_key() performs the focus check
     * and the queue push in ONE compositor critical section, so a window
     * destroyed between the two can never be dereferenced by IRQ1.
     */
    {
        int gk = 0;
        if (e0_prefix) {
            switch (make_code) {
            case 0x48: gk = GUI_KEY_UP;     break;
            case 0x50: gk = GUI_KEY_DOWN;   break;
            case 0x4B: gk = GUI_KEY_LEFT;   break;
            case 0x4D: gk = GUI_KEY_RIGHT;  break;
            case 0x47: gk = GUI_KEY_HOME;   break;
            case 0x4F: gk = GUI_KEY_END;    break;
            case 0x49: gk = GUI_KEY_PGUP;   break;
            case 0x51: gk = GUI_KEY_PGDN;   break;
            case 0x53: gk = GUI_KEY_DELETE; break;
            default:   gk = 0;              break;
            }
        } else {
            switch (make_code) {
            case 0x01: gk = GUI_KEY_ESCAPE;    break;
            case 0x0E: gk = GUI_KEY_BACKSPACE; break;
            case 0x0F: gk = GUI_KEY_TAB;       break;
            case 0x1C: gk = GUI_KEY_ENTER;     break;
            default:   gk = (unsigned char)ch; break;
            }
        }
        if (gk) {
            int gmods =
                (((modifiers & (MOD_LSHIFT | MOD_RSHIFT)) ? GUI_MOD_SHIFT : 0) |
                 ((modifiers & (MOD_LCTRL | MOD_RCTRL)) ? GUI_MOD_CTRL : 0) |
                 ((modifiers & (MOD_LALT | MOD_RALT)) ? GUI_MOD_ALT : 0) |
                 (caps_lock_on ? GUI_MOD_CAPS : 0));
            if (drm_input_queue_key(gk, gmods)) goto done;
        }
    }

    /* --- Ctrl combinations --- */
    if (modifiers & (MOD_LCTRL | MOD_RCTRL)) {
        /* Ctrl+letter → ASCII control character */
        if (ch >= 'a' && ch <= 'z') {
            ch = ch - 'a' + 1;   /* Ctrl+A = 1, Ctrl+C = 3, etc. */
        } else if (ch >= 'A' && ch <= 'Z') {
            ch = ch - 'A' + 1;
        } else if (ch >= '[' && ch <= '_') {
            ch = ch - '[' + 27;  /* Ctrl+[ = ESC (27) */
        }
        /* Ctrl+C → SIGINT for the foreground job.
         *
         * FIXED (v4.11.0): P2-43 — IRQ1 only latches the request (and the pid
         * that was running when the key was pressed); the signal delivery is
         * deferred to task context by keyboard_poll_deferred().  The old code
         * decided the target by searching for "shell" as a substring of
         * current->name and then called do_sys_kill() from the interrupt
         * handler: the name match is both racy (a task may be exiting while
         * its name is read) and semantically wrong (kernel threads are named
         * "kthread"/"shell" by accident of who created them), and signal
         * delivery takes scheduler/signal locks that do not belong in IRQ1. */
        if (ch == 3) {
            g_sigint_target_pid = current ? current->pid : 0;
            __sync_synchronize();
            g_sigint_pending = 1;
        }
    }

    /* GUI (v4.2.6) — Alt+Tab: cycle window focus.
     * FIXED (v4.11.0): P0-8 — raising a window and repainting the whole
     * screen must not run in IRQ1; latch it for keyboard_poll_deferred(). */
    if ((modifiers & (MOD_LALT | MOD_RALT)) && make_code == 0x0F) {
        g_alt_tab_pending = 1;
        goto done;
    }

    /* --- Feed character to console --- */
    console_input_char(ch);

done:
    e0_prefix = 0;  /* reset prefix state */
}

/* ================================================================
 * FIXED (v4.11.0): P2-43 — deferred IRQ-side actions
 *
 * Everything that needs the compositor, the scheduler or the signal code is
 * deferred out of IRQ1 into task context.  gui_input.c's drm_input_poll()
 * (idle loop, interrupts on) calls this once per poll.
 *
 * SIGINT target selection is pid-based: the foreground job is the task that
 * registered as the console's input consumer (the process reading fd 0) if
 * there is one, otherwise the task that was running when Ctrl+C was pressed.
 * Kernel tasks (the shell, idle/kthreads) run on the kernel page tables and
 * are not killable foreground jobs — that replaces the old name-substring
 * shell test with a structural test.
 * ================================================================ */
void keyboard_poll_deferred(void) {
    if (__sync_lock_test_and_set(&g_alt_tab_pending, 0)) {
        drm_input_cycle_focus();
    }

    if (!__sync_lock_test_and_set(&g_sigint_pending, 0)) return;

    int target = g_sigint_target_pid;
    int pid = console_get_reader_pid();
    if (pid <= 0) pid = target;
    if (pid <= 0) return;

    struct task_struct *t = task_get_by_pid(pid);
    if (!t) return;

    /* Kernel tasks live on the kernel page tables; never signal them from a
     * Ctrl+C (the shell would die at its own prompt). */
    int is_kernel_task = (t->cr3 == 0) || (t->cr3 == get_kernel_cr3());
    if (!is_kernel_task) {
        log_printf(LOG_LEVEL_INFO, "keyboard: Ctrl+C -> SIGINT pid %d\n", pid);
        do_sys_kill(pid, SIGINT);
    }
    task_put(t);
}

void keyboard_init(void) {
    modifiers = 0;
    caps_lock_on = 0;
    e0_prefix = 0;
    e1_remaining = 0;
    g_sigint_pending = 0;
    g_sigint_target_pid = 0;
    g_alt_tab_pending = 0;
    log_printf(LOG_LEVEL_INFO, "keyboard: initialized (modifier keys + E0 prefix support)\n");
}
