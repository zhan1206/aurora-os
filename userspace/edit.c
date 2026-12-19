/*
 * edit.c - AuroraOS text editor (L3 reference application)
 *
 * A real, interactive program: it owns a window on the kernel's compositor,
 * maps the window's pixel buffer into its own address space, draws its own
 * chrome with those pixels, blits text through the kernel's font service,
 * runs a key-driven editing loop with a live cursor, and saves the buffer
 * back through the VFS.
 *
 * Keys:
 *   printable      insert
 *   Enter          split line
 *   Backspace      delete before the cursor
 *   Delete         delete under the cursor
 *   Arrows/Home/End/PgUp/PgDn   move the cursor
 *   Ctrl+S         save
 *   Ctrl+Q         quit (also the window's close path)
 *
 * Usage:  edit [file]
 *
 * The program is deliberately freestanding: no libc beyond AuroraOS's own
 * userspace/libc.c, no dynamic allocation for the document, no floating
 * point.  Every drawing primitive is either a mapped-buffer write or one of
 * the four windowing syscalls defined in kernel/include/gui.h.
 */
#include "libc.h"
#include "../kernel/include/gui.h"

/* ---- geometry ---- */
#define WIN_W        640
#define WIN_H        420
#define LINE_H       16
#define CHAR_W       8
#define GUTTER_W     36
#define STATUS_H     22
#define TEXT_W       (WIN_W - GUTTER_W - 8)
#define TEXT_ROWS    ((WIN_H - STATUS_H) / LINE_H)
#define TEXT_COLS    (TEXT_W / CHAR_W)

/* ---- document limits (static: the loader maps .bss for us) ---- */
#define MAX_LINES    240
#define MAX_COLS     120
#define PATH_MAX     128

/* ---- palette (32bpp BGRX words) ---- */
#define C_BG         0x001E1E1E
#define C_GUTTER     0x00262626
#define C_GUTTER_FG  0x00808080
#define C_TEXT       0x00E0E0E0
#define C_CURSOR     0x007EC850
#define C_STATUS_BG  0x00303030
#define C_STATUS_FG  0x00C0C0C0
#define C_ACCENT     0x007EC850

static char doc[MAX_LINES][MAX_COLS];
static int  n_lines = 1;
static int  cur_line = 0;
static int  cur_col = 0;
static int  top_line = 0;
static int  dirty = 0;
static char path[PATH_MAX] = "untitled";

static int  wid = -1;
static volatile unsigned int *fb;     /* mapped client buffer (BGRX) */

/* ================================================================
 * Small helpers
 * ================================================================ */

static int slen(const char *s) {
    int n = 0;
    while (s[n]) n++;
    return n;
}

static void scopy(char *dst, const char *src, int max) {
    int i = 0;
    while (src[i] && i < max - 1) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

static void iprint(char *out, int v) {
    char tmp[12];
    int n = 0;
    if (v == 0) { out[0] = '0'; out[1] = '\0'; return; }
    while (v > 0 && n < 11) { tmp[n++] = (char)('0' + v % 10); v /= 10; }
    int k = 0;
    while (n > 0) out[k++] = tmp[--n];
    out[k] = '\0';
}

/* Draw a string with the kernel font service. */
static void draw_text(int x, int y, const char *s, unsigned int fg,
                      unsigned int bg) {
    if (!s || !*s) return;
    gui_text(wid, x, y, s, fg, bg);
}

/* Fill a rectangle directly in the mapped buffer (no syscall). */
static void fill_px(int x, int y, int w, int h, unsigned int color) {
    if (!fb) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > WIN_W) w = WIN_W - x;
    if (y + h > WIN_H) h = WIN_H - y;
    if (w <= 0 || h <= 0) return;
    for (int row = 0; row < h; row++) {
        unsigned int *line = (unsigned int *)((char *)fb + (y + row) * WIN_W * 4);
        for (int col = 0; col < w; col++) line[x + col] = color;
    }
}

/* ================================================================
 * Rendering
 * ================================================================ */

static void draw_status(void) {
    int y = WIN_H - STATUS_H;
    fill_px(0, y, WIN_W, STATUS_H, C_STATUS_BG);
    fill_px(0, y, WIN_W, 2, C_ACCENT);

    char buf[96];
    char num[12];
    int p = 0;

    const char *name = path;
    while (*name && p < 40) buf[p++] = *name++;
    if (dirty) { buf[p++] = ' '; buf[p++] = '*'; }
    buf[p] = '\0';

    draw_text(8, y + 5, buf, C_STATUS_FG, C_STATUS_BG);

    /* line:col on the right */
    p = 0;
    const char *tag = "ln ";
    while (*tag) buf[p++] = *tag++;
    iprint(num, cur_line + 1); scopy(buf + p, num, 12); p += slen(num);
    buf[p++] = ',';
    buf[p++] = ' ';
    iprint(num, cur_col + 1); scopy(buf + p, num, 12); p += slen(num);
    buf[p] = '\0';
    draw_text(WIN_W - 8 - slen(buf) * CHAR_W, y + 5, buf, C_STATUS_FG,
              C_STATUS_BG);

    /* Ctrl+S hint on the left of the counter */
    draw_text(WIN_W - 190, y + 5, "C-s save  C-q quit", 0x00909090, C_STATUS_BG);
}

static void draw_all(void) {
    /* client background */
    fill_px(0, 0, WIN_W, WIN_H, C_BG);
    /* gutter */
    fill_px(0, 0, GUTTER_W, WIN_H - STATUS_H, C_GUTTER);
    fill_px(GUTTER_W - 2, 0, 2, WIN_H - STATUS_H, 0x003A3A3A);

    for (int row = 0; row < TEXT_ROWS; row++) {
        int line = top_line + row;
        if (line >= n_lines) break;
        int y = row * LINE_H + 2;

        char num[12];
        iprint(num, line + 1);
        draw_text(GUTTER_W - 8 - slen(num) * CHAR_W, y, num,
                  (line == cur_line) ? C_ACCENT : C_GUTTER_FG, C_GUTTER);

        /* only the visible slice of the line */
        char vis[TEXT_COLS + 1];
        int n = slen(doc[line]);
        if (n > TEXT_COLS) n = TEXT_COLS;
        for (int i = 0; i < n; i++) vis[i] = doc[line][i];
        vis[n] = '\0';
        draw_text(GUTTER_W, y, vis, C_TEXT, C_BG);
    }

    /* caret: a 2px bar at the cursor cell */
    if (cur_line >= top_line && cur_line < top_line + TEXT_ROWS) {
        int row = cur_line - top_line;
        int x = GUTTER_W + cur_col * CHAR_W;
        fill_px(x, row * LINE_H + 2, 2, LINE_H - 2, C_CURSOR);
    }

    draw_status();
    gui_present(wid);
}

/* ================================================================
 * Editing
 * ================================================================ */

static void clamp_cursor(void) {
    if (cur_line < 0) cur_line = 0;
    if (cur_line >= n_lines) cur_line = n_lines - 1;
    int len = slen(doc[cur_line]);
    if (cur_col > len) cur_col = len;
    if (cur_col < 0) cur_col = 0;
}

static void scroll_into_view(void) {
    if (cur_line < top_line) top_line = cur_line;
    if (cur_line >= top_line + TEXT_ROWS) top_line = cur_line - TEXT_ROWS + 1;
    if (top_line < 0) top_line = 0;
}

static void insert_char(char c) {
    int len = slen(doc[cur_line]);
    if (len >= MAX_COLS - 1) return;
    for (int i = len; i >= cur_col; i--) doc[cur_line][i + 1] = doc[cur_line][i];
    doc[cur_line][cur_col] = c;
    cur_col++;
    dirty = 1;
}

static void backspace(void) {
    if (cur_col > 0) {
        int len = slen(doc[cur_line]);
        for (int i = cur_col - 1; i < len; i++) doc[cur_line][i] = doc[cur_line][i + 1];
        cur_col--;
        dirty = 1;
        return;
    }
    if (cur_line == 0) return;
    /* join with the previous line */
    int prev_len = slen(doc[cur_line - 1]);
    int len = slen(doc[cur_line]);
    if (prev_len + len < MAX_COLS) {
        for (int i = 0; i <= len; i++) doc[cur_line - 1][prev_len + i] = doc[cur_line][i];
        for (int l = cur_line; l < n_lines - 1; l++)
            for (int i = 0; i < MAX_COLS; i++) doc[l][i] = doc[l + 1][i];
        n_lines--;
    }
    cur_line--;
    cur_col = prev_len;
    dirty = 1;
}

static void delete_char(void) {
    int len = slen(doc[cur_line]);
    if (cur_col >= len) return;
    for (int i = cur_col; i < len; i++) doc[cur_line][i] = doc[cur_line][i + 1];
    dirty = 1;
}

static void newline(void) {
    if (n_lines >= MAX_LINES) return;
    for (int l = n_lines; l > cur_line + 1; l--)
        for (int i = 0; i < MAX_COLS; i++) doc[l][i] = doc[l - 1][i];
    n_lines++;

    int len = slen(doc[cur_line]);
    int tail = 0;
    for (int i = cur_col; i <= len; i++) doc[cur_line + 1][tail++] = doc[cur_line][i];
    doc[cur_line][cur_col] = '\0';
    cur_line++;
    cur_col = 0;
    dirty = 1;
}

/* ================================================================
 * File I/O
 * ================================================================ */

static void load_file(const char *name) {
    scopy(path, name, PATH_MAX);
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        /* new file: start with one empty line */
        doc[0][0] = '\0';
        n_lines = 1;
        return;
    }

    char chunk[512];
    long n;
    int line = 0, col = 0;
    n_lines = 1;
    while ((n = read(fd, chunk, sizeof(chunk))) > 0) {
        for (long i = 0; i < n; i++) {
            char c = chunk[i];
            if (c == '\r') continue;
            if (c == '\n') {
                doc[line][col] = '\0';
                if (line + 1 < MAX_LINES) { line++; col = 0; n_lines = line + 1; }
                continue;
            }
            if (col < MAX_COLS - 1) doc[line][col++] = c;
        }
    }
    doc[line][col] = '\0';
    close(fd);
    dirty = 0;
}

static int save_file(void) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0) return -1;

    for (int l = 0; l < n_lines; l++) {
        int len = slen(doc[l]);
        if (len > 0 && write(fd, doc[l], (unsigned long)len) != len) {
            close(fd);
            return -1;
        }
        if (write(fd, "\n", 1) != 1) { close(fd); return -1; }
    }
    close(fd);
    dirty = 0;
    return 0;
}

/* ================================================================
 * Main loop
 * ================================================================ */

static int is_printable(int c) {
    return c >= 32 && c < 127;
}

int main(int argc, char **argv) {
    if (argc > 1 && argv[1] && argv[1][0]) load_file(argv[1]);

    wid = gui_create(40, 30, WIN_W, WIN_H,
                     (argc > 1 && argv[1]) ? argv[1] : "Aurora Edit");
    if (wid < 0) {
        printf("edit: no compositor (gui_create failed, errno=%d)\n", errno);
        printf("edit: this build needs a framebuffer boot (GRUB gfxpayload)\n");
        return 1;
    }

    long map = gui_map(wid);
    if (map < 0) {
        gui_destroy(wid);
        printf("edit: gui_map failed (%ld)\n", map);
        return 1;
    }
    fb = (volatile unsigned int *)map;

    if (n_lines == 1 && doc[0][0] == '\0' && argc <= 1) {
        /* First-run cheat sheet, so an empty launch is not a blank window. */
        const char *help[] = {
            "AuroraOS edit - reference GUI application",
            "",
            "  type to insert, arrows to move",
            "  C-s saves, C-q quits",
            "",
            "This window is a real client of the kernel compositor:",
            "  - the pixel buffer is mapped into this process",
            "  - keys arrive through the per-window event queue",
            "  - text is blitted with the kernel 8x16 font",
        };
        for (unsigned i = 0; i < sizeof(help) / sizeof(help[0]); i++)
            scopy(doc[i], help[i], MAX_COLS);
        n_lines = (int)(sizeof(help) / sizeof(help[0]));
        cur_line = n_lines - 1;
        cur_col = 0;
    }

    draw_all();

    for (;;) {
        struct gui_event ev;
        int r = gui_poll(wid, &ev);
        /*
         * FIXED (v4.15.0): P3-11 — the old order tested r <= 0 first and
         * then `if (r < 0) break`, which was dead code: a persistent error
         * (window destroyed, syscall failure) was treated as "no event" and
         * spun the event loop at ~125 Hz forever.  Distinguish the three
         * outcomes: error -> quit, nothing pending -> short sleep, event ->
         * handle it.
         */
        if (r < 0) break;
        if (r == 0) {
            /* Nothing pending: sleep briefly so the kernel's idle loop can
             * run (it is what polls the keyboard into the compositor). */
            usleep(8000);
            continue;
        }

        if (ev.type == GUI_EV_CLOSE) break;
        if (ev.type != GUI_EV_KEY) continue;

        int key = ev.key_code;
        int ctrl = (ev.key_modifiers & GUI_MOD_CTRL) != 0;
        int changed = 0;

        if (ctrl && (key == 's' || key == 'S')) {
            if (save_file() == 0) draw_all();
            continue;
        }
        if (ctrl && (key == 'q' || key == 'Q')) break;

        switch (key) {
        case GUI_KEY_UP:    if (cur_line > 0) { cur_line--; changed = 1; } break;
        case GUI_KEY_DOWN:  if (cur_line + 1 < n_lines) { cur_line++; changed = 1; } break;
        case GUI_KEY_LEFT:
            if (cur_col > 0) cur_col--;
            else if (cur_line > 0) { cur_line--; cur_col = slen(doc[cur_line]); }
            changed = 1;
            break;
        case GUI_KEY_RIGHT: {
            int len = slen(doc[cur_line]);
            if (cur_col < len) cur_col++;
            else if (cur_line + 1 < n_lines) { cur_line++; cur_col = 0; }
            changed = 1;
            break;
        }
        case GUI_KEY_HOME:  cur_col = 0; changed = 1; break;
        case GUI_KEY_END:   cur_col = slen(doc[cur_line]); changed = 1; break;
        case GUI_KEY_PGUP:  cur_line -= TEXT_ROWS; changed = 1; break;
        case GUI_KEY_PGDN:  cur_line += TEXT_ROWS; changed = 1; break;
        case GUI_KEY_BACKSPACE: backspace(); changed = 1; break;
        case GUI_KEY_DELETE: delete_char(); changed = 1; break;
        case GUI_KEY_ENTER: newline(); changed = 1; break;
        case GUI_KEY_TAB:
            for (int i = 0; i < 4; i++) insert_char(' ');
            changed = 1;
            break;
        default:
            if (is_printable(key)) { insert_char((char)key); changed = 1; }
            break;
        }

        if (changed) {
            clamp_cursor();
            scroll_into_view();
            draw_all();
        }
    }

    gui_destroy(wid);
    return 0;
}
