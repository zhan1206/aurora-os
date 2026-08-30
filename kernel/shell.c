/*
 * shell.c - Built-in kernel shell with enhanced visual design
 *
 * Uses theme.h design tokens for all visual elements.
 * Layout uses layout.h utility functions.
 *
 * Visual features:
 *   - Welcome banner with system info
 *   - Organized help with categories
 *   - Colorized ls with file sizes
 *   - Enhanced ps table with header
 *   - Dashboard-style sysinfo command
 *   - Memory visualization bar
 *   - Colored status indicators
 *   - Theme switching (dark/light/high-contrast)
 *   - Lock screen with time display
 *   - Confirmation dialog for destructive actions
 *   - Error messages with actionable suggestions
 *   - Accessibility mode indicators
 */
#include "console.h"
#include "include/log.h"
#include "include/kstdio.h"
#include "include/theme.h"
#include "include/explain.h"
#include "include/version.h"
#include "include/errno.h"  /* FIXED (v4.3.7): BUG-08 */
#include "include/net.h"   /* FIXED (v4.5.1): P2-PING — ICMP echo API */
#include "pagetable.h"       /* for exec_elf() */
#include "drm.h"             /* FIXED (v4.5.1): P1-GUI — compositor commands */
#include "layout.h"
#include "vfs.h"
#include "sched.h"
#include "signal.h"
#include "mem.h"
#include "perf.h"
#include "module.h"
#include "rtc.h"
#include "syscall.h"
#include <string.h>
#include <stddef.h>

#define PROMPT_USER  "guest"
#define PROMPT_HOST  "aurora"
#define PROMPT_PATH  "~"

/* ================================================================
 * Command history (ring buffer)
 * ================================================================ */
#define HISTORY_MAX  32
#define HISTORY_LEN  128
static char history[HISTORY_MAX][HISTORY_LEN];
static int  history_count = 0;
static int  history_pos   = 0;  /* current position for up/down navigation */
static int  history_idx   = 0;  /* write index */

static void history_add(const char *cmd) {
    if (!cmd || !cmd[0]) return;
    /* Avoid duplicate consecutive entries */
    if (history_count > 0) {
        int prev = (history_idx - 1 + HISTORY_MAX) % HISTORY_MAX;
        if (strcmp(history[prev], cmd) == 0) return;
    }
    /* Copy command into ring buffer */
    size_t i;
    for (i = 0; i < HISTORY_LEN - 1 && cmd[i]; i++)
        history[history_idx][i] = cmd[i];
    history[history_idx][i] = '\0';
    history_idx = (history_idx + 1) % HISTORY_MAX;
    if (history_count < HISTORY_MAX) history_count++;
    history_pos = history_count;  /* reset navigation position */
}

static const char *history_get(int offset) {
    /* offset: 0 = latest, 1 = second latest, etc. */
    if (offset < 0 || offset >= history_count) return NULL;
    int idx = (history_idx - 1 - offset + HISTORY_MAX) % HISTORY_MAX;
    return history[idx];
}

/* History navigation state for line editing */
static int  history_nav_index = -1;  /* -1 = not navigating, 0=latest, 1=second latest... */
static char history_nav_saved[HISTORY_LEN];  /* saved current line before navigation */

/*
 * Callback invoked by console when up/down arrow keys are pressed.
 * direction: -1 = up (older), 1 = down (newer)
 */
static void history_navigate(int direction) {
    if (history_count == 0) return;

    if (direction < 0) {
        /* Up arrow: go to older entry */
        if (history_nav_index == -1) {
            /* First up: save current line */
            const char *cur = console_get_current_line();
            if (cur) {
                size_t i;
                for (i = 0; i < HISTORY_LEN - 1 && cur[i]; i++)
                    history_nav_saved[i] = cur[i];
                history_nav_saved[i] = '\0';
            } else {
                history_nav_saved[0] = '\0';
            }
            history_nav_index = 0;
        } else if (history_nav_index < history_count - 1) {
            history_nav_index++;
        } else {
            return; /* Already at oldest */
        }
    } else {
        /* Down arrow: go to newer entry */
        if (history_nav_index <= 0) {
            /* Back to the saved line */
            console_replace_line(history_nav_saved);
            history_nav_index = -1;
            return;
        }
        history_nav_index--;
    }

    /* Get the history entry and replace line */
    const char *h = history_get(history_nav_index);
    if (h) console_replace_line(h);
}

static void history_reset_nav(void) {
    history_nav_index = -1;
}

/* Forward declarations for utility functions (defined later) */
static void print_int(int x);
static void print_uint64(uint64_t x);
static int  atoi_simple(const char *s);

/* Forward declarations for command functions */
typedef void (*cmd_func_t)(const char *args);
/* FIXED (v4.5.0): P0-22 — Forward declaration: cmd_find() is used by
 * do_autotest_cmd()/run_pipeline() before its definition further down. */
static cmd_func_t cmd_find(const char *name, const char **args);
static void do_help_cmd(const char *args);
static void do_about_cmd(const char *args);
static void do_sysinfo_cmd(const char *args);
static void do_clear_cmd(const char *args);
static void do_lock_cmd(const char *args);
static void do_ps_cmd(const char *args);
static void do_wait_cmd(const char *args);
static void do_mem_cmd(const char *args);
static void do_ls_cmd(const char *args);
static void do_history_cmd(const char *args);
static void do_date_cmd(const char *args);
static void do_touch_cmd(const char *args);
static void do_rm_cmd(const char *args);
static void do_cp_cmd(const char *args);
static void do_welcome_cmd(const char *args);
static void do_a11y(const char *args);
static void do_cat(const char *path);
static void do_echo(const char *args);
static void do_exec(const char *path);
static void do_exit_cmd(const char *args);
static void do_kill(const char *args);
static void do_theme(const char *args);
static void do_perf_cmd(const char *args);
static void do_mod(const char *args);
static void do_uname_cmd(const char *args);
static void do_free_cmd(const char *args);
static void do_uptime_cmd(const char *args);
static void do_env_cmd(const char *args);
static void do_which_cmd(const char *args);
static void do_pwd_cmd(const char *args);
static void do_cd_cmd(const char *args);
static void do_mkdir_cmd(const char *args);
static void do_rmdir_cmd(const char *args);  /* FIXED (v4.3.7): BUG-2H/3H */
static void do_ping_cmd(const char *args);   /* FIXED (v4.3.7): BUG-3E */
static void do_gui_cmd(const char *args);    /* FIXED (v4.3.7): BUG-3F */
static void do_autotest_cmd(const char *args); /* FIXED (v4.3.7): BUG-3G */
static void do_df_cmd(const char *args);
static void do_wc_cmd(const char *args);
static void do_head_cmd(const char *args);
static void do_tail_cmd(const char *args);

struct cmd_entry {
    const char *name;
    cmd_func_t  func;
    const char *help;
};

/* Command table — keep sorted by name for binary search */
static const struct cmd_entry cmd_table[] = {
    { "a11y",    do_a11y,      "Accessibility settings" },
    { "about",   do_about_cmd, "About AuroraOS" },
    { "autotest",do_autotest_cmd,"Replay command history as automated test" }, /* FIXED (v4.3.7): BUG-3G */
    { "cat",     do_cat,       "Display file contents" },
    { "cd",      do_cd_cmd,    "Change current directory" },
    { "clear",   do_clear_cmd, "Clear the screen" },
    { "cp",      do_cp_cmd,    "Copy a file" },
    { "date",    do_date_cmd,  "Show current date/time" },
    { "df",      do_df_cmd,    "Display disk space usage" },
    { "echo",    do_echo,      "Print text to console" },
    { "env",     do_env_cmd,   "Show environment variables" },
    { "exec",    do_exec,      "Execute an ELF program" },
    { "exit",    do_exit_cmd,  "Exit the shell" },
    { "free",    do_free_cmd,  "Display memory usage in human-readable format" },
    { "gui",     do_gui_cmd,    "Launch graphical user interface" },     /* FIXED (v4.3.7): BUG-3F */
    { "head",    do_head_cmd,   "Display first lines of a file" },
    { "help",    do_help_cmd,   "Show available commands" },
    { "history", do_history_cmd,"Show command history" },
    { "kill",    do_kill,       "Send a signal to a process" },
    { "la",      do_ls_cmd,     "Alias for ls -a" },
    { "ll",      do_ls_cmd,     "Alias for ls -l" },
    { "lock",    do_lock_cmd,   "Lock the screen" },
    { "ls",      do_ls_cmd,     "List directory contents" },
    { "mem",     do_mem_cmd,    "Show memory usage" },
    { "mkdir",   do_mkdir_cmd,  "Create a directory" },
    { "mod",     do_mod,        "Module management (list|load|unload)" },
    { "perf",    do_perf_cmd,   "Performance statistics" },
    { "ping",    do_ping_cmd,   "Send ICMP Echo Request to a host" },   /* FIXED (v4.3.7): BUG-3E */
    { "ps",      do_ps_cmd,     "List running processes" },
    { "pwd",     do_pwd_cmd,    "Print working directory" },
    { "rm",      do_rm_cmd,     "Remove a file" },
    { "rmdir",   do_rmdir_cmd,  "Remove an empty directory" },          /* FIXED (v4.3.7): BUG-2H/3H */
    { "sysinfo", do_sysinfo_cmd,"Show system information" },
    { "tail",    do_tail_cmd,  "Display last lines of a file" },
    { "theme",   do_theme,     "Switch color theme" },
    { "touch",   do_touch_cmd, "Create an empty file" },
    { "uname",   do_uname_cmd, "Print system information" },
    { "uptime",  do_uptime_cmd,"Show how long the system has been running" },
    { "wait",    do_wait_cmd,  "Wait for a background process" },
    { "wc",      do_wc_cmd,    "Count lines, words, chars in a file" },
    { "welcome", do_welcome_cmd,"Show welcome message" },
    { "which",   do_which_cmd, "Locate a command" },
};

#define CMD_COUNT (sizeof(cmd_table) / sizeof(cmd_table[0]))

/* ================================================================
 * Tab completion
 * ================================================================ */

/* Count matches for a prefix in the command table */
static int cmd_match_count(const char *prefix, size_t plen) {
    int count = 0;
    for (size_t i = 0; i < CMD_COUNT; i++) {
        if (strncmp(cmd_table[i].name, prefix, plen) == 0) count++;
    }
    return count;
}

/* Find the longest common prefix among all matches */
static void cmd_common_prefix(const char *prefix, size_t plen, char *out, size_t outlen) {
    const char *first = NULL;
    for (size_t i = 0; i < CMD_COUNT; i++) {
        if (strncmp(cmd_table[i].name, prefix, plen) == 0) {
            first = cmd_table[i].name;
            break;
        }
    }
    if (!first) { out[0] = '\0'; return; }

    size_t k;
    for (k = plen; k < outlen - 1 && first[k]; k++) {
        char c = first[k];
        int all_match = 1;
        for (size_t i = 0; i < CMD_COUNT; i++) {
            if (strncmp(cmd_table[i].name, prefix, plen) == 0) {
                if (cmd_table[i].name[k] != c) { all_match = 0; break; }
            }
        }
        if (!all_match) break;
    }
    for (size_t j = 0; j < k && j < outlen - 1; j++)
        out[j] = first[j];
    out[k] = '\0';
}

/* Show all matching commands */
static void cmd_show_matches(const char *prefix, size_t plen) {
    console_putc('\n');
    int count = 0;
    for (size_t i = 0; i < CMD_COUNT; i++) {
        if (strncmp(cmd_table[i].name, prefix, plen) == 0) {
            if (count > 0 && count % 4 == 0) console_putc('\n');
            console_write_ansi(CLR_INFO);
            console_write("  ");
            console_write(cmd_table[i].name);
            console_write_ansi(SGR_RESET);
            /* Pad to 18 chars */
            int len = 0;
            for (const char *p = cmd_table[i].name; *p; p++) len++;
            for (int j = len + 2; j < 18; j++) console_putc(' ');
            count++;
        }
    }
    console_putc('\n');
}

/*
 * Tab completion callback. Invoked by console when Tab is pressed.
 * Completes command names and filenames.
 */
static void tab_complete(void) {
    const char *line = console_get_current_line();
    if (!line) return;

    /* Find the current word being typed */
    /* Walk from start to cursor to find word boundaries */
    int cursor = 0;
    for (int i = 0; line[i]; i++) cursor++;
    /* inbuf_cursor is not accessible here, but we know the cursor is at end */
    /* Actually, we need the cursor position. Let's use a simpler approach: */
    /* Find the last word by scanning from the end of the line */
    size_t linelen = 0;
    while (line[linelen]) linelen++;

    /* Find word start (last space or beginning) */
    size_t word_start = 0;
    for (size_t i = 0; i < linelen; i++) {
        if (line[i] == ' ') word_start = i + 1;
    }

    /* Check if this is the first word (command name) or an argument */
    int is_first_word = 1;
    for (size_t i = 0; i < word_start; i++) {
        if (line[i] != ' ') { is_first_word = 0; break; }
    }

    if (is_first_word || word_start == 0) {
        /* Complete command name */
        const char *prefix = line + word_start;
        size_t plen = linelen - word_start;

        if (plen == 0) {
            /* Show all commands on double tab */
            cmd_show_matches("", 0);
            return;
        }

        int matches = cmd_match_count(prefix, plen);
        if (matches == 0) return;
        if (matches == 1) {
            /* Complete the single match */
            for (size_t i = 0; i < CMD_COUNT; i++) {
                if (strncmp(cmd_table[i].name, prefix, plen) == 0) {
                    /* Replace the suffix */
                    char completed[256];
                    size_t j;
                    for (j = 0; j < word_start && j < 255; j++)
                        completed[j] = line[j];
                    for (size_t k = 0; cmd_table[i].name[k] && j < 255; k++, j++)
                        completed[j] = cmd_table[i].name[k];
                    completed[j] = '\0';
                    console_replace_line(completed);
                    return;
                }
            }
        }
        /* Multiple matches: complete common prefix */
        char common[256];
        cmd_common_prefix(prefix, plen, common, sizeof(common));
        if (common[plen] != '\0') {
            /* Extend with common prefix */
            char completed[256];
            size_t j;
            for (j = 0; j < word_start && j < 255; j++)
                completed[j] = line[j];
            for (size_t k = 0; common[k] && j < 255; k++, j++)
                completed[j] = common[k];
            completed[j] = '\0';
            console_replace_line(completed);
        } else {
            /* Show all matches */
            cmd_show_matches(prefix, plen);
        }
    } else {
        /* Complete filename (argument) */
        const char *prefix = line + word_start;
        size_t plen = linelen - word_start;

        /* Get list of files from VFS */
        struct super_block *sb = vfs_get_root_sb();
        if (!sb || !sb->root_dentry) return;

        /* Collect matching filenames */
        const char *fnames[64];
        int fcount = 0;
        struct dentry *d = sb->root_dentry->child;
        while (d && fcount < 64) {
            if (d->name && strncmp(d->name, prefix, plen) == 0) {
                fnames[fcount++] = d->name;
            }
            d = d->next;
        }

        if (fcount == 0) return;
        if (fcount == 1) {
            char completed[256];
            size_t j;
            for (j = 0; j < word_start && j < 255; j++)
                completed[j] = line[j];
            for (size_t k = 0; fnames[0][k] && j < 255; k++, j++)
                completed[j] = fnames[0][k];
            completed[j] = '\0';
            console_replace_line(completed);
            return;
        }

        /* Show all matching filenames */
        console_putc('\n');
        for (int i = 0; i < fcount; i++) {
            console_write_ansi(SHELL_FILE_COLOR);
            console_write("  ");
            console_write(fnames[i]);
            console_write_ansi(SGR_RESET);
            console_write("  ");
        }
        console_putc('\n');
    }
}

static void do_history(void) {
    if (history_count == 0) {
        console_write_ansi(CLR_MUTED);
        console_write("  No command history\n");
        console_write_ansi(SGR_RESET);
        return;
    }
    for (int i = history_count - 1; i >= 0; i--) {
        const char *h = history_get(history_count - 1 - i);
        if (h) {
            console_write("  ");
            print_int(i + 1);
            console_write("  ");
            console_write_ansi(CLR_MUTED);
            console_write(h);
            console_write_ansi(SGR_RESET);
            console_putc('\n');
        }
    }
}

static const char *state_names[]  = {"RUN", "READY", "BLOCK", "ZOMB", "DEAD"};
static const char *state_colors[] = {
    PS_STATE_RUNNING, PS_STATE_READY, PS_STATE_BLOCKED,
    PS_STATE_ZOMBIE,  PS_STATE_DEAD
};

/* ================================================================
 * Utility helpers
 * ================================================================ */
static void print_int(int x) {
    char num[16];
    if (x < 0) {
        console_putc('-');
        /* Safe negation: handle INT_MIN by using unsigned arithmetic */
        unsigned int ux = (unsigned int)(-(x + 1)) + 1U;
        uitoa(ux, num, sizeof(num));
    } else {
        itoa(x, num, sizeof(num));
    }
    console_write(num);
}

static void print_uint64(uint64_t x) {
    char num[24];
    uitoa(x, num, sizeof(num));
    console_write(num);
}

static int atoi_simple(const char *s) {
    int v = 0;
    int neg = 0;
    if (*s == '-') { neg = 1; s++; }
    while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); s++; }
    return neg ? -v : v;
}

static void print_prompt(void) {
    console_write_ansi(SHELL_PROMPT_USER);
    console_write(PROMPT_USER);
    console_write_ansi(SHELL_PROMPT_AT);
    console_write("@");
    console_write_ansi(SHELL_PROMPT_HOST);
    console_write(PROMPT_HOST);
    console_write_ansi(SHELL_PROMPT_PATH);
    console_write(":");
    console_write(PROMPT_PATH);
    console_write_ansi(SHELL_PROMPT_DOLLAR);
    console_write("$ ");
    console_write_ansi(SGR_RESET);
}

/* ================================================================
 * Tip of the day system
 * ================================================================ */
static const char *tips[] = {
    "Use 'ls' to list files and 'cat <file>' to view them.",
    "Press Tab to auto-complete commands and filenames.",
    "Use Up/Down arrows to navigate through command history.",
    "Type 'theme' to switch between dark, light, and high-contrast modes.",
    "Use 'exec <program>' to run an ELF executable.",
    "Type 'sysinfo' for a system dashboard with memory and process stats.",
    "Press Ctrl+C to interrupt the current foreground process.",
    "Use 'pipe' to create a pipe for inter-process communication.",
    "Type 'a11y' to toggle accessibility features (high contrast, reduced motion).",
    "Use 'lock' to lock the screen with a clock display.",
    "Type 'mem' to see detailed memory usage statistics.",
    "Use 'cp <src> <dst>' to copy files.",
    "Type 'about' to see AuroraOS version and credits.",
    "Use 'echo <text>' to print text to the console.",
    "Type 'welcome' to re-display this welcome screen.",
};
#define TIP_COUNT (sizeof(tips) / sizeof(tips[0]))

static void show_random_tip(void) {
    /* Use a simple pseudo-random seed based on... well, nothing much
     * available at boot. We'll use the first tip on first boot,
     * and cycle through them. */
    static int tip_index = -1;
    if (tip_index < 0) tip_index = 0;
    else tip_index = (tip_index + 1) % TIP_COUNT;

    console_write_ansi(CLR_MUTED);
    console_write("  Tip: ");
    console_write_ansi(SGR_RESET);
    console_write_ansi(CLR_INFO);
    console_write(tips[tip_index]);
    console_write_ansi(SGR_RESET);
    console_putc('\n');
}

/* ================================================================
 * Welcome Banner
 * ================================================================ */
static void show_welcome(void) {
    console_draw_hr(SEP_DOUBLE);
    console_vpad(1);

    console_write_ansi(SHELL_BANNER_FG);
    console_write_centered("Welcome to AuroraOS Shell");
    console_write_ansi(SGR_RESET);
    console_putc('\n');
    console_write_ansi(CLR_MUTED);
    console_write_centered("Type 'help' for available commands");
    console_write_ansi(SGR_RESET);
    console_putc('\n');

    console_vpad(1);
    show_random_tip();
    console_putc('\n');
    console_draw_hr(SEP_DOUBLE);
    console_putc('\n');
}

/* ================================================================
 * Commands
 * ================================================================ */
static void do_help(void) {
    console_draw_box_top_double(" Help - Available Commands ");
    console_write_ansi(SGR_RESET);

    console_write_ansi(CLR_PRIMARY_BOLD);
    console_write("  System Information\n");
    console_write_ansi(SGR_RESET);
    console_write("    help    - Show this help\n");
    console_write("    about   - About AuroraOS\n");
    console_write("    sysinfo - System dashboard\n");
    console_write("    uname   - Print system information\n");
    console_write("    uptime  - Show system uptime\n");
    console_write("    date    - Show current date/time\n");
    console_write("    free    - Display memory usage\n");
    console_write("    df      - Display disk space usage\n");
    console_write("    clear   - Clear screen\n");
    console_write("    lock    - Lock screen\n");
    console_write("    theme   - Switch theme (dark|light|hc)\n");
    console_write("    a11y    - Accessibility (hc|motion)\n");
    console_write("    welcome - Show welcome message\n");

    console_write_ansi(CLR_PRIMARY_BOLD);
    console_write("  Process Management\n");
    console_write_ansi(SGR_RESET);
    console_write("    ps      - List processes\n");
    console_write("    exec    - Run ELF program\n");
    console_write("    wait    - Wait for child\n");
    console_write("    kill    - Send signal to process\n");
    console_write("    exit    - Exit shell (with confirmation)\n");

    console_write_ansi(CLR_PRIMARY_BOLD);
    console_write("  File System\n");
    console_write_ansi(SGR_RESET);
    console_write("    ls      - List files\n");
    console_write("    ll      - List files (ls -l alias)\n");
    console_write("    la      - List files (ls -a alias)\n");
    console_write("    cat     - Show file contents\n");
    console_write("    echo    - Print text\n");
    console_write("    touch   - Create empty file\n");
    console_write("    rm      - Remove a file\n");
    console_write("    cp      - Copy a file\n");
    console_write("    pwd     - Print working directory\n");
    console_write("    cd      - Change directory\n");
    console_write("    mkdir   - Create a directory\n");
    console_write("    wc      - Count lines/words/chars\n");
    console_write("    head    - Show first lines of file\n");
    console_write("    tail    - Show last lines of file\n");

    console_write_ansi(CLR_PRIMARY_BOLD);
    console_write("  Debug / System\n");
    console_write_ansi(SGR_RESET);
    console_write("    mem     - Memory usage\n");
    console_write("    history - Show command history\n");
    console_write("    env     - Show environment variables\n");
    console_write("    which   - Locate a command\n");
    console_write("    perf    - Performance statistics\n");
    console_write("    mod     - Module management\n");

    console_draw_box_bottom_double();
}

static void do_echo(const char *args) {
    if (args && *args) { console_write(args); console_putc('\n'); }
}

static void do_ls(void) {
    struct super_block *sb = vfs_get_root_sb();
    if (!sb || !sb->root_dentry) {
        console_error_with_hint("No filesystem mounted", "Ensure VFS is initialized");
        return;
    }

    /* Count entries first for the header */
    int count = 0;
    struct dentry *d = sb->root_dentry->child;
    while (d) { if (d->name && d->inode) count++; d = d->next; }

    console_write_ansi(CLR_MUTED);
    console_write("  ");
    print_int(count);
    console_write(" entries");
    console_write_ansi(SGR_RESET);
    console_putc('\n');

    console_write_ansi(CLR_MUTED);
    console_write("  Name                    Type       Size\n");
    console_write_ansi(SGR_RESET);
    console_draw_hr(SEP_DOT);

    d = sb->root_dentry->child;
    while (d) {
        if (d->name && d->inode) {
            console_write("  ");
            if (d->inode->is_dir) {
                console_write_ansi(SHELL_DIR_COLOR);
            } else {
                console_write_ansi(SHELL_FILE_COLOR);
            }
            console_write(d->name);
            if (d->inode->is_dir) console_write("/");
            console_write_ansi(SGR_RESET);

            /* Pad name to fixed width */
            int nlen = 0;
            for (const char *p = d->name; *p; ++p) nlen++;
            if (d->inode->is_dir) nlen++; /* for trailing / */
            for (int i = nlen; i < 24; ++i) console_putc(' ');

            /* Type */
            console_write_ansi(CLR_INFO);
            console_write(d->inode->is_dir ? "DIR " : "FILE");
            console_write_ansi(SGR_RESET);

            /* Size: read from inode size field */
            console_write("     ");
            if (!d->inode->is_dir && d->inode->size > 0) {
                size_t fsize = d->inode->size;
                if (fsize < 1024) {
                    print_int((int)fsize);
                    console_write(" B");
                } else {
                    print_int((int)(fsize / 1024));
                    console_write(" KB");
                }
            } else {
                console_write_ansi(CLR_MUTED);
                console_write(d->inode->is_dir ? "   -" : "   ?");
                console_write_ansi(SGR_RESET);
            }

            console_putc('\n');
        }
        d = d->next;
    }
}

static void do_cat(const char *path) {
    if (!path || !*path) {
        console_error_with_hint("cat: missing path", "Usage: cat <filename>");
        return;
    }

    /* Handle /proc/cpuinfo */
    if (strcmp(path, "/proc/cpuinfo") == 0) {
        console_write_ansi(CLR_INFO);
        console_write("processor       : 0\n");
        console_write("vendor_id       : GenuineIntel\n");
        console_write("cpu family      : 6\n");
        console_write("model name      : AuroraOS Virtual CPU @ 2.4GHz\n");
        console_write("cpu MHz         : 2400.000\n");
        console_write("cache size      : 4096 KB\n");
        console_write("physical id     : 0\n");
        console_write("siblings        : 1\n");
        console_write("core id         : 0\n");
        console_write("cpu cores       : 1\n");
        console_write("bogomips        : 4800.00\n");
        console_write_ansi(SGR_RESET);
        return;
    }

    /* Handle /proc/meminfo */
    if (strcmp(path, "/proc/meminfo") == 0) {
        uint64_t total, fre, used;
        mem_get_stats(&total, &fre, &used);
        console_write_ansi(CLR_INFO);
        /* MemTotal in kB */
        console_write("MemTotal:       ");
        print_uint64(total / 1024);
        console_write(" kB\n");
        console_write("MemFree:        ");
        print_uint64(fre / 1024);
        console_write(" kB\n");
        console_write("MemAvailable:   ");
        print_uint64(fre / 1024);
        console_write(" kB\n");
        console_write("Buffers:        0 kB\n");
        console_write("Cached:         0 kB\n");
        /* Swap stats (v4.5.1): real swap subsystem statistics. */
        {
            extern void swap_get_stats(uint64_t *total, uint64_t *used);
            uint64_t stotal = 0, sused = 0;
            swap_get_stats(&stotal, &sused);
            console_write("SwapTotal:       ");
            print_uint64(stotal * 4);
            console_write(" kB\n");
            console_write("SwapFree:        ");
            print_uint64((stotal - sused) * 4);
            console_write(" kB\n");
        }
        console_write_ansi(SGR_RESET);
        return;
    }

    /* Handle /proc/interrupts (CoolPotOS-inspired) */
    if (strcmp(path, "/proc/interrupts") == 0) {
        extern void perf_irq_dump(void);
        perf_irq_dump();
        return;
    }

    /* Handle /proc/filesystems */
    if (strcmp(path, "/proc/filesystems") == 0) {
        console_write_ansi(CLR_INFO);
        console_write("nodev   proc\n");
        console_write("        ramfs\n");
        console_write("        ext2\n");
        console_write_ansi(SGR_RESET);
        return;
    }

    /* Handle /proc/cmdline */
    if (strcmp(path, "/proc/cmdline") == 0) {
        console_write_ansi(CLR_INFO);
        console_write("auroraos console=tty0 root=/dev/ram0 quiet\n");
        console_write_ansi(SGR_RESET);
        return;
    }

    /* Handle /proc/kmsg (CoolPotOS-inspired) */
    if (strcmp(path, "/proc/kmsg") == 0) {
        extern int log_ring_read(char *buf, size_t size);
        char buf[512];
        int len = log_ring_read(buf, sizeof(buf));
        if (len > 0) {
            console_write_ansi(CLR_MUTED);
            for (int i = 0; i < len; i++) console_putc(buf[i]);
            console_write_ansi(SGR_RESET);
        }
        return;
    }

    struct file *f = vfs_open(path, 0);
    if (!f) {
        console_error_with_hint("cat: open failed", "Check if the file exists (use 'ls' to list files)");
        return;
    }
    char buf[128];
    ssize_t r;
    while ((r = vfs_read(f, buf, sizeof(buf))) > 0)
        for (ssize_t i = 0; i < r; ++i) console_putc(buf[i]);
    vfs_close(f);
}

static void do_exec(const char *path) {
    if (!path || !*path) {
        console_error_with_hint("exec: missing path", "Usage: exec <program>");
        return;
    }
    console_write_ansi(CLR_MUTED);
    console_write("Loading ");
    console_write(path);
    console_write("...");
    console_write_ansi(SGR_RESET);
    console_putc('\n');

    int pid = exec_elf(path);
    if (pid < 0) {
        console_error_with_hint("exec failed",
            explain_errno(current->t_errno));
    } else {
        /* FIXED (v4.5.1): P0-USHELL — foreground job semantics: block
         * the kernel shell until the launched program exits.  This is
         * real job control (the launched program becomes the foreground
         * stdin consumer) and makes scripted/interactive use of the
         * userspace shell deterministic. */
        console_write_ansi(SHELL_CMD_OK);
        console_write("Started PID ");
        print_int(pid);
        console_write(" (foreground)\n");
        console_write_ansi(SGR_RESET);
        int status = 0;
        waitpid(pid, &status, 0);
        console_write_ansi(SHELL_CMD_OK);
        console_write("Program PID ");
        print_int(pid);
        console_write(" exited with code ");
        print_int(status);
        console_write_ansi(SGR_RESET);
        console_putc('\n');
    }
}

static void do_ps(void) {
    if (!current) {
        console_error_with_hint("No scheduler running", "System is in early boot stage");
        return;
    }

    /* Count tasks */
    int task_count = 0;
    struct task_struct *t = current;
    do { task_count++; t = t->next; } while (t != current);

    console_write_ansi(CLR_MUTED);
    console_write("  ");
    print_int(task_count);
    console_write(" process(es) running");
    console_write_ansi(SGR_RESET);
    console_putc('\n');

    /* Table header */
    const char *headers[] = {"", "PID", "STATE", "NAME"};
    int widths[] = {2, 6, 8, 20};
    console_draw_table_header(headers, widths, 4);

    t = current;
    do {
        char pid_str[8], state_str[12];
        itoa(t->pid, pid_str, sizeof(pid_str));
        const char *sn = (t->state <= TASK_DEAD) ? state_names[t->state] : "???";
        const char *sc = (t->state <= TASK_DEAD) ? state_colors[t->state] : CLR_ERROR;
        int si = 0;
        while (sn[si] && si < 11) { state_str[si] = sn[si]; si++; }
        state_str[si] = '\0';

        const char *mark = (t == current) ? "*" : " ";
        const char *vals[] = {mark, pid_str, state_str, t->name[0] ? t->name : "-"};
        const char *cols[] = {PS_CURRENT_MARK, NULL, sc, NULL};
        console_draw_table_row(vals, cols, widths, 4);
        t = t->next;
    } while (t != current);
}

static void do_wait(void) {
    int status = 0;
    console_write_ansi(CLR_MUTED);
    console_write("Waiting for child process...");
    console_write_ansi(SGR_RESET);
    console_putc('\n');

    int pid = waitpid(-1, &status, 0);
    if (pid < 0) {
        console_error_with_hint("wait: no children", "No child processes to wait for");
    } else {
        console_write_ansi(SHELL_CMD_OK);
        console_write("Collected PID ");
        print_int(pid);
        console_write(" (exit code ");
        print_int(status);
        console_write(")");
        console_write_ansi(SGR_RESET);
        console_putc('\n');
    }
}

static void do_kill(const char *args) {
    if (!args || !*args) {
        console_error_with_hint("kill: missing arguments", "Usage: kill <pid> [signal]");
        return;
    }
    int pid = atoi_simple(args);
    while (*args >= '0' && *args <= '9') args++;
    while (*args == ' ') args++;
    int sig = SIGKILL;
    if (*args) sig = atoi_simple(args);
    if (sig < 1 || sig >= NSIG) sig = SIGKILL;

    if (do_sys_kill(pid, sig) < 0) {
        console_write_ansi(SHELL_CMD_ERROR);
        console_write("kill: failed");
        console_write_ansi(SGR_RESET);
        console_putc('\n');
    } else {
        console_write_ansi(SHELL_CMD_OK);
        console_write("Signal ");
        print_int(sig);
        console_write(" sent to PID ");
        print_int(pid);
        console_write_ansi(SGR_RESET);
        console_putc('\n');
    }
}

static void do_mem(void) {
    uint64_t total, fre, used;
    mem_get_stats(&total, &fre, &used);

    int pct = total ? (int)(used * 100 / total) : 0;

    console_draw_dash_section("Memory Usage");
    console_write_ansi(MEM_BAR_LABEL);
    console_write("  ");
    console_draw_progress_bar_styled(pct, 50,
        (pct > 80 ? DASH_BAR_CRITICAL : (pct > 50 ? DASH_BAR_LOW : DASH_BAR_FILLED)),
        DASH_BAR_EMPTY, DASH_BAR_BRACKET, MEM_BAR_PCT);
    console_write_ansi(SGR_RESET);
    console_putc('\n');

    console_write("  ");
    console_write_ansi(DASH_LABEL);
    console_write("Total: ");
    console_write_ansi(DASH_VALUE);
    print_uint64(total / 1024);
    console_write(" KiB");
    console_write_ansi(SGR_RESET);
    console_write("  |  ");

    console_write_ansi(DASH_LABEL);
    console_write("Used: ");
    console_write_ansi(DASH_VALUE);
    print_uint64(used / 1024);
    console_write(" KiB");
    console_write_ansi(SGR_RESET);
    console_write("  |  ");

    console_write_ansi(DASH_LABEL);
    console_write("Free: ");
    console_write_ansi(DASH_VALUE);
    print_uint64(fre / 1024);
    console_write(" KiB");
    console_write_ansi(SGR_RESET);
    console_putc('\n');
}

static void do_perf(const char *args) {
    while (*args == ' ') args++;
    if (args && strcmp(args, "reset") == 0) {
        perf_reset();
    } else {
        perf_dump();
    }
}

static void do_sysinfo(void) {
    console_draw_box_top_double(" System Information ");
    console_write_ansi(SGR_RESET);

    /* OS info */
    console_draw_dash_section("  Operating System");
    console_draw_dash_row("Name", "AuroraOS");
    console_draw_dash_row("Version", AURORAOS_VERSION);  /* FIXED (v4.2.8): DOC-SHELL-VERSION */
    console_draw_dash_row("Architecture", "x86_64");
    console_draw_dash_row("Build", "2026-06-20");

    /* Memory */
    uint64_t total, fre, used;
    mem_get_stats(&total, &fre, &used);
    console_draw_dash_section("  Memory");
    {
        char buf[32];
        uitoa(total / 1024, buf, sizeof(buf));
        console_draw_dash_row("Total", buf);
        /* append " KiB" */
        console_write_ansi(DASH_LABEL);
        console_write("  Used.................. ");
        console_write_ansi(DASH_VALUE);
        uitoa(used / 1024, buf, sizeof(buf));
        console_write(buf);
        console_write(" KiB");
        console_write_ansi(SGR_RESET);
        console_putc('\n');
        console_write_ansi(DASH_LABEL);
        console_write("  Free................. ");
        console_write_ansi(DASH_VALUE);
        uitoa(fre / 1024, buf, sizeof(buf));
        console_write(buf);
        console_write(" KiB");
        console_write_ansi(SGR_RESET);
        console_putc('\n');
    }

    /* Tasks */
    if (current) {
        int task_count = 0;
        struct task_struct *t = current;
        do { task_count++; t = t->next; } while (t != current);

        console_draw_dash_section("  Processes");
        {
            char buf[16];
            itoa(task_count, buf, sizeof(buf));
            console_draw_dash_row("Count", buf);
        }
        console_draw_dash_row("Scheduler", "Round Robin");
        console_draw_dash_row("Quantum", "10 ms");
    }

    console_draw_box_bottom_double();
}

static void do_about(void) {
    const char *lines[] = {
        "  " AURORAOS_VERSION,
        "",
        "  Author: AuroraOS Team",
        "  License: MIT",
        "  \"Simplicity is the ultimate sophistication\"",
        "  -- Leonardo da Vinci",
        NULL
    };
    console_draw_box(" About AuroraOS ", lines);
}

static void do_clear(void) {
    console_clear();
}

/* ================================================================
 * Theme switching command (§6 Theme System)
 * ================================================================ */
static void do_theme(const char *args) {
    while (*args == ' ') args++;

    if (!args || !*args) {
        /* Show current theme */
        console_write_ansi(CLR_INFO);
        console_write("Current theme: ");
        console_write_ansi(SGR_RESET);
        if (g_theme_mode == THEME_DARK)          console_write("dark");
        else if (g_theme_mode == THEME_LIGHT)    console_write("light");
        else if (g_theme_mode == THEME_HIGH_CONTRAST) console_write("high-contrast");
        console_putc('\n');
        console_write_ansi(CLR_MUTED);
        console_write("Usage: theme <dark|light|hc>  —  switch theme in real-time\n");
        console_write_ansi(SGR_RESET);
        return;
    }

    if (strcmp(args, "dark") == 0) {
        g_theme_mode = THEME_DARK;
        console_clear();
        console_draw_notification("success", "Theme switched to Dark");
    } else if (strcmp(args, "light") == 0) {
        g_theme_mode = THEME_LIGHT;
        console_clear();
        console_draw_notification("success", "Theme switched to Light");
    } else if (strcmp(args, "hc") == 0 || strcmp(args, "high-contrast") == 0) {
        g_theme_mode = THEME_HIGH_CONTRAST;
        console_clear();
        console_draw_notification("success", "High Contrast mode enabled");
    } else {
        console_error_with_hint("Unknown theme", "Try: dark, light, or hc");
    }
}

/* ================================================================
 * Accessibility: reduced motion toggle
 * ================================================================ */
static void do_a11y(const char *args) {
    while (*args == ' ') args++;

    if (!args || !*args) {
        /* Show current accessibility state */
        console_write_ansi(CLR_INFO);
        console_write("Accessibility settings:\n");
        console_write_ansi(SGR_RESET);
        console_write("  High contrast: ");
        console_write_ansi(theme_is_high_contrast() ? CLR_SUCCESS : CLR_MUTED);
        console_write(theme_is_high_contrast() ? "ON" : "off");
        console_write_ansi(SGR_RESET);
        console_putc('\n');
        console_write("  Reduced motion: ");
        console_write_ansi(g_reduced_motion ? CLR_SUCCESS : CLR_MUTED);
        console_write(g_reduced_motion ? "ON" : "off");
        console_write_ansi(SGR_RESET);
        console_putc('\n');
        console_write_ansi(CLR_MUTED);
        console_write("Usage: a11y <hc|motion>  —  toggle accessibility features\n");
        console_write_ansi(SGR_RESET);
        return;
    }

    if (strcmp(args, "hc") == 0) {
        g_theme_mode = theme_is_high_contrast() ? THEME_DARK : THEME_HIGH_CONTRAST;
        console_clear();
        console_draw_notification("success",
            theme_is_high_contrast() ? "High Contrast enabled" : "High Contrast disabled");
    } else if (strcmp(args, "motion") == 0) {
        g_reduced_motion = !g_reduced_motion;
        g_anim_enabled = !g_reduced_motion;
        console_draw_notification("success",
            g_reduced_motion ? "Reduced motion enabled" : "Reduced motion disabled");
    } else {
        console_error_with_hint("Unknown a11y option", "Try: hc or motion");
    }
}

/* ================================================================
 * Lock screen command (§7.3) — fixed to yield instead of blocking
 * ================================================================ */
static void do_lock(void) {
    char time_str[16];
    char date_str[48];

    if (rtc_format_time(time_str, sizeof(time_str)) == 0 &&
        rtc_format_date(date_str, sizeof(date_str)) == 0) {
        console_draw_lock_screen(time_str, date_str);
    } else {
        console_draw_lock_screen("--:--", "RTC unavailable");
    }

    /* Wait for input by yielding — non-blocking poll loop */
    for (;;) {
        char line[256];
        int len = console_getline(line, sizeof(line));
        if (len > 0) break;
        yield();
    }
    /* After unlock, return to shell */
    console_clear();
    console_draw_notification("info", "Screen unlocked");
}

/* ================================================================
 * Module management command (§Mod)
 * ================================================================ */
static void do_mod(const char *args) {
    while (*args == ' ') args++;

    if (!args || !*args) {
        console_error_with_hint("mod: missing subcommand", "Usage: mod <list|load|unload> [args]");
        return;
    }

    /* Parse subcommand */
    const char *sub = args;
    while (*args && *args != ' ') args++;
    size_t sub_len = (size_t)(args - sub);
    while (*args == ' ') args++;

    if (sub_len == 4 && strncmp(sub, "list", 4) == 0) {
        module_list();
    } else if (sub_len == 4 && strncmp(sub, "load", 4) == 0) {
        if (!*args) {
            console_error_with_hint("mod load: missing path", "Usage: mod load <path>");
            return;
        }
        console_write_ansi("\x1b[90m");
        console_write("Loading module: ");
        console_write(args);
        console_write("...");
        console_write_ansi("\x1b[0m");
        console_putc('\n');

        if (module_load(args) == 0) {
            console_write_ansi("\x1b[32m");
            console_write("Module loaded successfully.");
            console_write_ansi("\x1b[0m");
            console_putc('\n');
        } else {
            console_error_with_hint("mod load: failed to load module", args);
        }
    } else if (sub_len == 6 && strncmp(sub, "unload", 6) == 0) {
        if (!*args) {
            console_error_with_hint("mod unload: missing name", "Usage: mod unload <name>");
            return;
        }
        if (module_unload(args) == 0) {
            console_write_ansi("\x1b[32m");
            console_write("Module unloaded.");
            console_write_ansi("\x1b[0m");
            console_putc('\n');
        } else {
            console_error_with_hint("mod unload: failed", args);
        }
    } else {
        console_error_with_hint("mod: unknown subcommand", "Usage: mod <list|load|unload>");
    }
}

/* ================================================================
 * Enhanced Exit with Confirmation (§5.6)
 * ================================================================ */
static void do_exit_cmd(const char *args) {
    while (*args == ' ') args++;
    int code = (*args) ? atoi_simple(args) : 0;

    /* Confirmation dialog for safety */
    console_draw_confirm_dialog(" Confirm Exit ", "Are you sure you want to exit the shell?");

    char confirm[8];
    int len = 0;
    /* Wait for user input (console_getline is non-blocking) */
    while ((len = console_getline(confirm, sizeof(confirm))) <= 0) {
        yield();
    }

    if (confirm[0] == 'y' || confirm[0] == 'Y') {
        console_write_ansi(SHELL_CMD_WARN);
        console_write("Exiting with code ");
        print_int(code);
        console_write_ansi(SGR_RESET);
        console_putc('\n');
        do_exit_current(code);
    } else {
        console_draw_notification("info", "Exit cancelled");
    }
}

/* ================================================================
 * Login screen (enhanced, §7.2)
 *
 * Layout: centered box with time/date, avatar, input, and
 *         accessibility + power options at bottom.
 * ================================================================ */
static void do_login(void) {
    char line[256];

    /* Read RTC for real-time display */
    char time_str[16];
    char date_str[48];

    if (rtc_format_time(time_str, sizeof(time_str)) != 0) {
        time_str[0] = '1'; time_str[1] = '4'; time_str[2] = ':';
        time_str[3] = '3'; time_str[4] = '0'; time_str[5] = '\0';
    }
    if (rtc_format_date(date_str, sizeof(date_str)) != 0) {
        date_str[0] = '2'; date_str[1] = '0'; date_str[2] = '2'; date_str[3] = '6';
        date_str[4] = '-'; date_str[5] = '0'; date_str[6] = '6';
        date_str[7] = '-'; date_str[8] = '1'; date_str[9] = '9';
        date_str[10] = ' '; date_str[11] = ' ';
        date_str[12] = 'F'; date_str[13] = 'r'; date_str[14] = 'i';
        date_str[15] = 'd'; date_str[16] = 'a'; date_str[17] = 'y';
        date_str[18] = '\0';
    }

    console_vcenter(10);

    /* Time display (large, centered) */
    console_write_ansi(LOGIN_TIME_FG);
    console_write_centered(time_str);
    console_write_ansi(SGR_RESET);
    console_putc('\n');

    /* Date */
    console_write_ansi(LOGIN_DATE_FG);
    console_write_centered(date_str);
    console_write_ansi(SGR_RESET);
    console_putc('\n');

    console_vpad(1);

    /* Login box */
    console_draw_box_top_double(" AuroraOS Login ");
    console_write_ansi(SGR_RESET);

    /* Avatar/preview line */
    console_write_ansi(LOGIN_AVATAR_FG);
    console_write("         (o_o)");
    console_write_ansi(SGR_RESET);
    console_putc('\n');

    console_write_ansi(LOGIN_PROMPT_FG);
    console_write("  Username: ");
    console_write_ansi(SGR_RESET);

    for (;;) {
        int len = console_getline(line, sizeof(line));
        if (len > 0 && strcmp(line, "root") == 0) break;
        if (len > 0 && strcmp(line, "guest") == 0) break;
        if (len > 0) {
            console_write_ansi(LOGIN_ERROR_FG);
            console_write("  Invalid user. Try 'guest' or 'root'");
            console_write_ansi(SGR_RESET);
            console_write("\n  Username: ");
        }
        yield();
    }

    console_draw_box_bottom_double();
    console_vpad(1);

    /* System function buttons */
    console_write_ansi(LOGIN_HINT_FG);
    console_write("  [");
    console_write_ansi(POWER_SHUTDOWN_FG);
    console_write("S");
    console_write_ansi(LOGIN_HINT_FG);
    console_write("]hutdown  [");
    console_write_ansi(POWER_RESTART_FG);
    console_write("R");
    console_write_ansi(LOGIN_HINT_FG);
    console_write("]estart  [");
    console_write_ansi(LOGIN_ACC_FG);
    console_write("A");
    console_write_ansi(LOGIN_HINT_FG);
    console_write("]ccessibility");
    console_write_ansi(SGR_RESET);
    console_vpad(2);

    console_write_ansi(LOGIN_SUCCESS_FG);
    console_write("  Welcome, ");
    console_write(line);
    console_write("!");
    console_write_ansi(SGR_RESET);
    console_vpad(2);
}

/* ================================================================
 * Command table (sorted alphabetically for binary search)
 * ================================================================ */
static void do_date_cmd(const char *args) {
    (void)args;
    struct rtc_time tm;
    if (rtc_read_time(&tm) == 0) {
        /* Use rtc_format_date for the date portion and rtc_format_time for time */
        char date_str[48];
        char time_str[16];
        if (rtc_format_date(date_str, sizeof(date_str)) == 0 &&
            rtc_format_time(time_str, sizeof(time_str)) == 0) {
            console_write_ansi(SHELL_CMD_OK);
            console_write(date_str);
            console_write("  ");
            console_write(time_str);
            /* Append seconds */
            char sec_buf[4];
            if (tm.second < 10) { sec_buf[0] = ':'; sec_buf[1] = '0'; itoa(tm.second, sec_buf + 2, 2); }
            else { sec_buf[0] = ':'; itoa(tm.second, sec_buf + 1, 3); }
            console_write(sec_buf);
            console_write_ansi(SGR_RESET);
            console_putc('\n');
        } else {
            console_write_ansi(SHELL_CMD_WARN);
            console_write("2026-06-19  Friday  (RTC not available)");
            console_write_ansi(SGR_RESET);
            console_putc('\n');
        }
    } else {
        console_write_ansi(SHELL_CMD_WARN);
        console_write("2026-06-19  Friday  (RTC not available)");
        console_write_ansi(SGR_RESET);
        console_putc('\n');
    }
}

static void do_touch_cmd(const char *args) {
    while (*args == ' ') args++;
    if (!*args) {
        console_error_with_hint("touch", "Usage: touch <filename>");
        return;
    }
    /* Use ramfs_add_file to create an empty file */
    extern int ramfs_add_file(const char *name, const char *content);
    if (ramfs_add_file(args, "") == 0) {
        console_write_ansi(SHELL_CMD_OK);
        console_write("Created: ");
        console_write(args);
        console_write_ansi(SGR_RESET);
        console_putc('\n');
    } else {
        console_write_ansi(SHELL_CMD_ERROR);
        console_write("touch: cannot create '");
        console_write(args);
        console_write("'");
        console_write_ansi(SGR_RESET);
        console_putc('\n');
    }
}

static void do_rm_cmd(const char *args) {
    while (*args == ' ') args++;
    if (!*args) {
        console_error_with_hint("rm", "Usage: rm <filename>");
        return;
    }
    if (vfs_unlink(args) == 0) {
        console_write_ansi(SHELL_CMD_OK);
        console_write("Removed: ");
        console_write(args);
        console_write_ansi(SGR_RESET);
        console_putc('\n');
    } else {
        console_write_ansi(SHELL_CMD_ERROR);
        console_write("rm: cannot remove '");
        console_write(args);
        console_write("': No such file or directory");
        console_write_ansi(SGR_RESET);
        console_putc('\n');
    }
}

static void do_cp_cmd(const char *args) {
    /* Parse source and destination paths */
    while (*args == ' ') args++;
    if (!*args) {
        console_error_with_hint("cp", "Usage: cp <source> <dest>");
        return;
    }
    const char *src = args;
    while (*args && *args != ' ') args++;
    if (!*args) {
        console_error_with_hint("cp", "Usage: cp <source> <dest>");
        return;
    }
    size_t src_len = (size_t)(args - src);
    while (*args == ' ') args++;
    const char *dst = args;
    if (!*dst) {
        console_error_with_hint("cp", "Missing destination path");
        return;
    }

    /* Copy source path to a null-terminated buffer (src is not null-terminated
     * because it points into the middle of the original command line) */
    /* FIXED (v4.3.7): BUG-2D — Increased buffer from 256 to 1024 to handle
     * longer paths without truncation. */
    char src_buf[1024];
    size_t copy_len = src_len < sizeof(src_buf) - 1 ? src_len : sizeof(src_buf) - 1;
    memcpy(src_buf, src, copy_len);
    src_buf[copy_len] = '\0';

    /* Read source file and write to destination in streaming mode.
     * Use a 4KB buffer to avoid loading the entire file into memory,
     * which would silently truncate files > 4095 bytes. */
    struct file *fsrc = vfs_open(src_buf, 0);
    if (!fsrc) {
        console_error_with_hint("cp: source not found", src_buf);
        return;
    }

    /* Create/open destination file for writing */
    struct file *fdst = vfs_open(dst, 0);
    if (!fdst) {
        /* Create new file if destination doesn't exist.
         * First create zero-length file, then open and stream-write
         * to avoid truncation for files > 4KB. */
        extern int ramfs_add_file(const char *name, const char *content);
        if (ramfs_add_file(dst, "") != 0) {
            vfs_close(fsrc);
            console_error_with_hint("cp: cannot create destination", dst);
            return;
        }
        fdst = vfs_open(dst, 0);
        if (!fdst) {
            vfs_close(fsrc);
            console_error_with_hint("cp: cannot open created destination", dst);
            return;
        }
    }

    /* Streaming copy: read chunk, write chunk, repeat until EOF.
     * This handles files of any size without truncation. */
    char buf[4096];
    ssize_t total_copied = 0;
    ssize_t r;
    while ((r = vfs_read(fsrc, buf, sizeof(buf))) > 0) {
        ssize_t w = vfs_write(fdst, buf, (size_t)r);
        if (w < 0) {
            console_error_with_hint("cp: write failed", dst);
            vfs_close(fsrc);
            vfs_close(fdst);
            return;
        }
        total_copied += w;
    }
    vfs_close(fsrc);
    vfs_close(fdst);

    if (r < 0) {
        console_error_with_hint("cp: read error", src_buf);
        return;
    }

    console_write_ansi(SHELL_CMD_OK);
    console_write("Copied ");
    console_write_itoa((int)total_copied);
    console_write(" bytes to ");
    console_write(dst);
    console_write_ansi(SGR_RESET);
    console_putc('\n');
}

static void do_welcome_cmd(const char *args) {
    (void)args;
    show_welcome();
}

/* ================================================================
 * New commands: uname, free, uptime, env, which
 * ================================================================ */

static void do_uname(const char *args) {
    console_write_ansi(CLR_INFO);
    console_write("AuroraOS ");
    console_write_ansi(SGR_RESET);
    /* Check for -a flag */
    while (*args == ' ') args++;
    if (*args && strcmp(args, "-a") == 0) {
        console_write("AuroraOS aurora 4.2.8 #1 SMP 2026-06-20 x86_64\n");
    } else {
        console_write("AuroraOS\n");
    }
}

static void do_free(const char *args) {
    (void)args;
    uint64_t total, fre, used;
    mem_get_stats(&total, &fre, &used);

    /* Convert to human-readable KiB */
    uint64_t total_k = total / 1024;
    uint64_t used_k = used / 1024;
    uint64_t free_k = fre / 1024;

    console_write_ansi(CLR_MUTED);
    console_write("               total        used        free\n");
    console_write_ansi(SGR_RESET);

    console_write("Mem:       ");
    print_uint64(total_k);
    console_write(" KiB    ");
    print_uint64(used_k);
    console_write(" KiB    ");
    console_write_ansi(CLR_SUCCESS);
    print_uint64(free_k);
    console_write(" KiB");
    console_write_ansi(SGR_RESET);
    console_putc('\n');

    /* Also show in MiB for larger values */
    if (total_k >= 1024) {
        console_write_ansi(CLR_MUTED);
        console_write("           ");
        print_uint64(total_k / 1024);
        console_write(" MiB        ");
        print_uint64(used_k / 1024);
        console_write(" MiB        ");
        print_uint64(free_k / 1024);
        console_write(" MiB\n");
        console_write_ansi(SGR_RESET);
    }
}

static void do_uptime(const char *args) {
    (void)args;
    uint64_t secs = rtc_get_uptime_seconds();
    uint64_t days = secs / 86400;
    uint64_t hours = (secs % 86400) / 3600;
    uint64_t mins = (secs % 3600) / 60;
    uint64_t remaining_secs = secs % 60;

    console_write_ansi(CLR_INFO);
    console_write("up ");
    if (days > 0) {
        print_uint64(days);
        console_write(" day");
        if (days > 1) console_write("s");
        console_write(", ");
    }
    if (hours < 10) console_putc('0');
    print_uint64(hours);
    console_putc(':');
    if (mins < 10) console_putc('0');
    print_uint64(mins);
    console_putc(':');
    if (remaining_secs < 10) console_putc('0');
    print_uint64(remaining_secs);
    console_write_ansi(SGR_RESET);
    console_putc('\n');
}

/* Simple environment variable store (key=value pairs) — now per-process */
#define ENV_MAX 16

static void env_set(const char *key, const char *val) {
    if (!current) return;
    for (int i = 0; i < current->env_count; i++) {
        if (strcmp(current->env_keys[i], key) == 0) {
            /* Safe copy with bounds: val fits in current->env_vals[i] */
            size_t j;
            for (j = 0; j < sizeof(current->env_vals[i]) - 1 && val[j]; j++)
                current->env_vals[i][j] = val[j];
            current->env_vals[i][j] = '\0';
            return;
        }
    }
    if (current->env_count < ENV_MAX) {
        /* Safe copy with bounds: key fits in current->env_keys[current->env_count] */
        size_t j;
        for (j = 0; j < sizeof(current->env_keys[current->env_count]) - 1 && key[j]; j++)
            current->env_keys[current->env_count][j] = key[j];
        current->env_keys[current->env_count][j] = '\0';
        for (j = 0; j < sizeof(current->env_vals[current->env_count]) - 1 && val[j]; j++)
            current->env_vals[current->env_count][j] = val[j];
        current->env_vals[current->env_count][j] = '\0';
        current->env_count++;
    }
}

static __attribute__((unused)) const char *env_get(const char *key) {
    if (!current) return NULL;
    for (int i = 0; i < current->env_count; i++) {
        if (strcmp(current->env_keys[i], key) == 0) return current->env_vals[i];
    }
    return NULL;
}

static void do_env(const char *args) {
    (void)args;
    if (!current) return;
    /* Initialize some default env vars if not set */
    if (current->env_count == 0) {
        env_set("HOME", "/");
        env_set("USER", "guest");
        env_set("SHELL", "/bin/aurora-sh");
        env_set("PWD", "/");
        env_set("TERM", "aurora-console");
        env_set("PATH", "/bin:/usr/bin");
        env_set("LANG", "en_US.UTF-8");
        env_set("HOSTNAME", "aurora");
    }

    if (current->env_count == 0) {
        console_write_ansi(CLR_MUTED);
        console_write("  No environment variables set\n");
        console_write_ansi(SGR_RESET);
        return;
    }

    for (int i = 0; i < current->env_count; i++) {
        console_write_ansi(CLR_INFO);
        console_write("  ");
        console_write(current->env_keys[i]);
        console_write_ansi(SGR_RESET);
        console_write("=");
        console_write_ansi(CLR_TEXT_PRIMARY);
        console_write(current->env_vals[i]);
        console_write_ansi(SGR_RESET);
        console_putc('\n');
    }
}

static void do_which(const char *args) {
    while (*args == ' ') args++;
    if (!args || !*args) {
        console_error_with_hint("which: missing argument", "Usage: which <command>");
        return;
    }

    /* Check if it's a built-in command */
    for (size_t i = 0; i < CMD_COUNT; i++) {
        if (strcmp(cmd_table[i].name, args) == 0) {
            console_write_ansi(CLR_SUCCESS);
            console_write(args);
            console_write(": shell built-in command\n");
            console_write_ansi(SGR_RESET);
            return;
        }
    }

    /* Check if it's an alias */
    if (strcmp(args, "ll") == 0 || strcmp(args, "la") == 0) {
        console_write_ansi(CLR_SUCCESS);
        console_write(args);
        console_write(": aliased to ls\n");
        console_write_ansi(SGR_RESET);
        return;
    }

    console_write_ansi(CLR_MUTED);
    console_write(args);
    console_write(" not found\n");
    console_write_ansi(SGR_RESET);
}

/* ================================================================
 * pwd: Print current working directory
 * ================================================================ */
static void do_pwd(const char *args) {
    (void)args;
    if (current && current->cwd[0]) {
        console_write_ansi(CLR_INFO);
        console_write(current->cwd);
        console_write_ansi(SGR_RESET);
        console_putc('\n');
    } else {
        console_write("/\n");
    }
}

/* ================================================================
 * cd: Change current working directory
 * ================================================================ */
static void do_cd(const char *args) {
    while (*args == ' ') args++;
    if (!args || !*args) {
        /* cd with no args goes to root */
        if (current) {
            current->cwd[0] = '/';
            current->cwd[1] = '\0';
        }
        return;
    }

    if (!current) return;

    /* Simple path handling */
    if (strcmp(args, "/") == 0) {
        current->cwd[0] = '/';
        current->cwd[1] = '\0';
    } else if (strcmp(args, "..") == 0) {
        /* Go up one directory */
        int len = 0;
        while (current->cwd[len]) len++;
        if (len > 1) {
            /* Find last '/' */
            int last = len - 1;
            while (last > 0 && current->cwd[last] != '/') last--;
            if (last == 0) {
                current->cwd[0] = '/';
                current->cwd[1] = '\0';
            } else {
                current->cwd[last] = '\0';
            }
        }
    } else if (args[0] == '/') {
        /* Absolute path */
        size_t i;
        for (i = 0; args[i] && i < sizeof(current->cwd) - 1; i++)
            current->cwd[i] = args[i];
        current->cwd[i] = '\0';
    } else {
        /* Relative path: append to current cwd */
        int len = 0;
        while (current->cwd[len]) len++;
        if (len > 0 && current->cwd[len - 1] != '/') {
            if ((size_t)len < sizeof(current->cwd) - 1) current->cwd[len++] = '/';
        }
        size_t i;
        for (i = 0; args[i] && (size_t)len + i < sizeof(current->cwd) - 1; i++)
            current->cwd[len + i] = args[i];
        current->cwd[len + i] = '\0';
    }
}

/* ================================================================
 * mkdir: Create a directory
 * ================================================================ */
static void do_mkdir(const char *args) {
    while (*args == ' ') args++;
    if (!args || !*args) {
        console_error_with_hint("mkdir: missing operand", "Usage: mkdir <directory>");
        return;
    }

    /* FIXED (v4.3.7): BUG-2F — Use vfs_mkdir() instead of manually creating
     * dentries and inodes.  The previous code bypassed the VFS layer entirely,
     * creating orphaned dentries that weren't registered in the inode cache
     * or LRU list, and weren't visible to the filesystem's lookup operations. */
    if (vfs_mkdir(args) == 0) {
        console_write_ansi(SHELL_CMD_OK);
        console_write("Created directory: ");
        console_write(args);
        console_write_ansi(SGR_RESET);
        console_putc('\n');
    } else {
        console_write_ansi(SHELL_CMD_ERROR);
        console_write("mkdir: cannot create directory '");
        console_write(args);
        console_write("'");
        console_write_ansi(SGR_RESET);
        console_putc('\n');
    }
}

/* ================================================================
 * df: Display disk space usage
 * ================================================================ */
static void do_df(const char *args) {
    (void)args;
    uint64_t total, fre, used;
    mem_get_stats(&total, &fre, &used);

    console_write_ansi(CLR_MUTED);
    console_write("Filesystem     1K-blocks      Used Available Use%\n");
    console_write_ansi(SGR_RESET);

    console_write("ramfs          ");
    print_uint64(total / 1024);
    console_write("     ");
    print_uint64(used / 1024);
    console_write("     ");
    console_write_ansi(CLR_SUCCESS);
    print_uint64(fre / 1024);
    console_write_ansi(SGR_RESET);
    console_write("   ");
    if (total > 0) {
        print_int((int)(used * 100 / total));
        console_write("%\n");
    } else {
        console_write("0%\n");
    }
}

/* ================================================================
 * wc: Count lines, words, and characters in a file
 * ================================================================ */
static void do_wc(const char *args) {
    while (*args == ' ') args++;
    if (!args || !*args) {
        console_error_with_hint("wc: missing file", "Usage: wc <filename>");
        return;
    }

    struct file *f = vfs_open(args, 0);
    if (!f) {
        console_error_with_hint("wc: cannot open", args);
        return;
    }

    char buf[256];
    ssize_t r;
    int lines = 0, words = 0, chars = 0;
    int in_word = 0;

    while ((r = vfs_read(f, buf, sizeof(buf))) > 0) {
        chars += (int)r;
        for (ssize_t i = 0; i < r; i++) {
            if (buf[i] == '\n') lines++;
            if (buf[i] == ' ' || buf[i] == '\n' || buf[i] == '\t') {
                in_word = 0;
            } else if (!in_word) {
                in_word = 1;
                words++;
            }
        }
    }
    vfs_close(f);

    console_write_ansi(CLR_INFO);
    console_write("  ");
    print_int(lines);
    console_write("  ");
    print_int(words);
    console_write("  ");
    print_int(chars);
    console_write("  ");
    console_write(args);
    console_write_ansi(SGR_RESET);
    console_putc('\n');
}

/* ================================================================
 * head: Display first N lines of a file
 * ================================================================ */
static void do_head(const char *args) {
    while (*args == ' ') args++;
    if (!args || !*args) {
        console_error_with_hint("head: missing file", "Usage: head [-n N] <filename>");
        return;
    }

    int nlines = 10;  /* default: 10 lines */
    const char *filename = args;

    /* Parse -n N flag */
    if (strncmp(args, "-n", 2) == 0) {
        args += 2;
        while (*args == ' ') args++;
        nlines = atoi_simple(args);
        while (*args >= '0' && *args <= '9') args++;
        while (*args == ' ') args++;
        filename = args;
    }

    if (!filename || !*filename) {
        console_error_with_hint("head: missing file", "Usage: head [-n N] <filename>");
        return;
    }

    struct file *f = vfs_open(filename, 0);
    if (!f) {
        console_error_with_hint("head: cannot open", filename);
        return;
    }

    char buf;
    ssize_t r;
    int lines = 0;
    console_write_ansi(CLR_INFO);
    while ((r = vfs_read(f, &buf, 1)) > 0 && lines < nlines) {
        console_putc(buf);
        if (buf == '\n') lines++;
    }
    console_write_ansi(SGR_RESET);
    vfs_close(f);
}

/* ================================================================
 * tail: Display last N lines of a file
 * ================================================================ */
static void do_tail(const char *args) {
    while (*args == ' ') args++;
    if (!args || !*args) {
        console_error_with_hint("tail: missing file", "Usage: tail [-n N] <filename>");
        return;
    }

    int nlines = 10;  /* default: 10 lines */
    const char *filename = args;

    /* Parse -n N flag */
    if (strncmp(args, "-n", 2) == 0) {
        args += 2;
        while (*args == ' ') args++;
        nlines = atoi_simple(args);
        while (*args >= '0' && *args <= '9') args++;
        while (*args == ' ') args++;
        filename = args;
    }

    if (!filename || !*filename) {
        console_error_with_hint("tail: missing file", "Usage: tail [-n N] <filename>");
        return;
    }

    struct file *f = vfs_open(filename, 0);
    if (!f) {
        console_error_with_hint("tail: cannot open", filename);
        return;
    }

    /* Read entire file into memory (simple approach) */
    char fbuf[4096];
    ssize_t total = 0;
    while (total < (ssize_t)sizeof(fbuf) - 1) {
        ssize_t r = vfs_read(f, fbuf + total, 1);
        if (r <= 0) break;
        total++;
    }
    vfs_close(f);
    fbuf[total] = '\0';

    /* Count total lines */
    int total_lines = 0;
    for (ssize_t i = 0; i < total; i++) {
        if (fbuf[i] == '\n') total_lines++;
    }

    /* Find start of last N lines */
    int skip = (total_lines > nlines) ? total_lines - nlines : 0;
    int line_count = 0;
    ssize_t start = 0;
    for (ssize_t i = 0; i < total; i++) {
        if (line_count >= skip) break;
        if (fbuf[i] == '\n') line_count++;
        start = i + 1;
    }

    /* Print from start */
    console_write_ansi(CLR_INFO);
    for (ssize_t i = start; i < total; i++) {
        console_putc(fbuf[i]);
    }
    console_write_ansi(SGR_RESET);
}

/* Wrapper functions for void commands to match cmd_func_t signature */
static void do_help_cmd(const char *args)    { (void)args; do_help(); }
static void do_about_cmd(const char *args)   { (void)args; do_about(); }
static void do_sysinfo_cmd(const char *args) { (void)args; do_sysinfo(); }
static void do_clear_cmd(const char *args)   { (void)args; do_clear(); }
static void do_lock_cmd(const char *args)    { (void)args; do_lock(); }
static void do_ps_cmd(const char *args)      { (void)args; do_ps(); }
static void do_wait_cmd(const char *args)    { (void)args; do_wait(); }
static void do_mem_cmd(const char *args)     { (void)args; do_mem(); }
static void do_ls_cmd(const char *args)      { (void)args; do_ls(); }
static void do_history_cmd(const char *args) { (void)args; do_history(); }
static void do_perf_cmd(const char *args)    { do_perf(args); }
static void do_uname_cmd(const char *args)   { do_uname(args); }
static void do_free_cmd(const char *args)    { do_free(args); }
static void do_uptime_cmd(const char *args)  { do_uptime(args); }
static void do_env_cmd(const char *args)     { do_env(args); }
static void do_which_cmd(const char *args)   { do_which(args); }
static void do_pwd_cmd(const char *args)     { do_pwd(args); }
static void do_cd_cmd(const char *args)      { do_cd(args); }
static void do_mkdir_cmd(const char *args)   { do_mkdir(args); }

/* FIXED (v4.3.7): BUG-2H/3H — rmdir command using vfs_rmdir */
static void do_rmdir_cmd(const char *args) {
    while (*args == ' ') args++;
    if (!args || !*args) {
        console_error_with_hint("rmdir", "Usage: rmdir <directory>");
        return;
    }
    if (vfs_rmdir(args) == 0) {
        console_write_ansi(SHELL_CMD_OK);
        console_write("Removed directory: ");
        console_write(args);
        console_write_ansi(SGR_RESET);
        console_putc('\n');
    } else {
        console_write_ansi(SHELL_CMD_ERROR);
        console_write("rmdir: failed to remove '");
        console_write(args);
        console_write("' (directory not empty or does not exist)");
        console_write_ansi(SGR_RESET);
        console_putc('\n');
    }
}

/* FIXED (v4.5.1): P2-PING — real ICMP echo request with reply detection.
 * Accepts a dotted-quad IPv4 address or a hostname (DNS).  Sends one
 * echo request, polls the network for up to ~2 s, and reports the
 * reply or a timeout. */
static int shell_parse_ipv4(const char *s, uint8_t ip[4]) {
    int parts[4] = {0, 0, 0, 0};
    int n = 0;
    const char *p = s;
    while (*p) {
        if (*p < '0' || *p > '9') {
            if (*p != '.') return -1;
            p++;
            if (n >= 3) return -1;
            n++;
            continue;
        }
        parts[n] = parts[n] * 10 + (*p - '0');
        if (parts[n] > 255) return -1;
        p++;
    }
    if (n != 3) return -1;
    ip[0] = (uint8_t)parts[0];
    ip[1] = (uint8_t)parts[1];
    ip[2] = (uint8_t)parts[2];
    ip[3] = (uint8_t)parts[3];
    return 0;
}

static void do_ping_cmd(const char *args) {
    while (*args == ' ') args++;
    if (!args || !*args) {
        console_error_with_hint("ping", "Usage: ping <host>");
        return;
    }

    char host[128];
    int i = 0;
    while (args[i] && args[i] != ' ' && i < (int)sizeof(host) - 1) {
        host[i] = args[i];
        i++;
    }
    host[i] = '\0';

    uint8_t ip[4];
    if (shell_parse_ipv4(host, ip) != 0) {
        uint32_t ip32 = 0;
        if (dns_resolve(host, &ip32) != 0 || ip32 == 0) {
            console_write_ansi(SHELL_CMD_ERROR);
            console_write("ping: cannot resolve host '");
            console_write(host);
            console_write("'\n");
            console_write_ansi(SGR_RESET);
            return;
        }
        ip[0] = (uint8_t)(ip32 & 0xFF);
        ip[1] = (uint8_t)((ip32 >> 8) & 0xFF);
        ip[2] = (uint8_t)((ip32 >> 16) & 0xFF);
        ip[3] = (uint8_t)((ip32 >> 24) & 0xFF);
    }

    console_write_ansi(CLR_INFO);
    console_write("PING ");
    console_write(host);
    console_write(" (");
    console_write_itoa(ip[0]);
    console_write(".");
    console_write_itoa(ip[1]);
    console_write(".");
    console_write_itoa(ip[2]);
    console_write(".");
    console_write_itoa(ip[3]);
    console_write("): sending 1 ICMP Echo Request\n");
    console_write_ansi(SGR_RESET);

    uint32_t before = net_icmp_echo_reply_recv_count();
    uint16_t seq = 0;
    if (icmp_ping_send(ip, &seq) < 0) {
        console_write_ansi(SHELL_CMD_ERROR);
        console_write("ping: send failed (no route/interface?)\n");
        console_write_ansi(SGR_RESET);
        return;
    }

    /* Poll up to ~2 s (200 ticks at 100 Hz) for the reply counter */
    int replied = 0;
    {
        extern void yield(void);
        uint64_t deadline = perf.uptime_ticks + 200;
        while (perf.uptime_ticks < deadline) {
            net_poll();
            if (net_icmp_echo_reply_recv_count() > before) {
                replied = 1;
                break;
            }
            yield();
        }
    }

    if (replied) {
        console_write_ansi(SHELL_CMD_OK);
        console_write("Reply from ");
        console_write_itoa(ip[0]);
        console_write(".");
        console_write_itoa(ip[1]);
        console_write(".");
        console_write_itoa(ip[2]);
        console_write(".");
        console_write_itoa(ip[3]);
        console_write(": seq=");
        console_write_itoa(seq);
        console_write("\n");
        console_write_ansi(SGR_RESET);
    } else {
        console_write_ansi(SHELL_CMD_ERROR);
        console_write("Request timed out.\n");
        console_write_ansi(SGR_RESET);
    }
}

/* FIXED (v4.5.1): P1-GUI — launch the real DRM compositor.
 * Renders the window tree into the compositor back buffer and presents
 * it on the GOP framebuffer; creates a default demo window on first
 * launch. */
static struct drm_window *g_gui_window = NULL;

static void do_gui_cmd(const char *args) {
    (void)args;
    drm_compositor_init();
    if (!g_gui_window) {
        g_gui_window = drm_window_create(50, 50, 400, 300, "AuroraOS GUI");
        if (!g_gui_window) {
            console_write_ansi(SHELL_CMD_ERROR);
            console_write("gui: no GOP framebuffer available (headless boot)\n");
            console_write_ansi(SGR_RESET);
            return;
        }
        void *fb = drm_window_get_fb(g_gui_window);
        if (fb) {
            drm_fill_rect(fb, g_gui_window->width * 4, 0, 0,
                          g_gui_window->width, g_gui_window->height,
                          0x002E2E3E);
            drm_draw_text(16, 24, "AuroraOS window manager", 0x00E0E0E0);
            drm_draw_text(16, 48, "Type 'exit' to close this demo.", 0x00A0A0A0);
            drm_window_mark_dirty(g_gui_window);
        }
    }
    drm_compositor_render();
    drm_compositor_swap();
    console_write_ansi(CLR_INFO);
    console_write("gui: compositor rendered to the framebuffer (window list active)\n");
    console_write_ansi(SGR_RESET);
}

/* FIXED (v4.3.7): BUG-3G — autotest: replay command history */
static void do_autotest_cmd(const char *args) {
    (void)args;
    if (history_count == 0) {
        console_write_ansi(SHELL_CMD_ERROR);
        console_write("autotest: no commands in history\n");
        console_write_ansi(SGR_RESET);
        return;
    }
    console_write_ansi(CLR_INFO);
    console_write("autotest: replaying ");
    console_write_itoa(history_count);
    console_write(" history entries\n");
    console_write_ansi(SGR_RESET);

    /* Replay from oldest to newest */
    for (int i = history_count - 1; i >= 0; i--) {
        const char *cmd = history_get(i);
        if (cmd && cmd[0]) {
            console_write_ansi(CLR_MUTED);
            console_write("  [");
            console_write_itoa(history_count - i);
            console_write("/");
            console_write_itoa(history_count);
            console_write("] ");
            console_write(cmd);
            console_write_ansi(SGR_RESET);
            console_putc('\n');

            /* Execute the command */
            const char *cmd_args = NULL;
            cmd_func_t func = cmd_find(cmd, &cmd_args);
            if (func) {
                func(cmd_args ? cmd_args : "");
            } else {
                console_write_ansi(SHELL_CMD_ERROR);
                console_write("  autotest: unknown command '");
                console_write(cmd);
                console_write("'\n");
                console_write_ansi(SGR_RESET);
            }
        }
    }
    console_write_ansi(CLR_SUCCESS);
    console_write("autotest: complete\n");
    console_write_ansi(SGR_RESET);
}
static void do_df_cmd(const char *args)      { do_df(args); }
static void do_wc_cmd(const char *args)      { do_wc(args); }
static void do_head_cmd(const char *args)    { do_head(args); }
static void do_tail_cmd(const char *args)    { do_tail(args); }

/* Find command by name using binary search */
static cmd_func_t cmd_find(const char *name, const char **args) {
    /* Find the space separator if any */
    const char *sp = name;
    while (*sp && *sp != ' ') sp++;
    size_t namelen = (size_t)(sp - name);

    int lo = 0, hi = CMD_COUNT - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        int cmp = strncmp(name, cmd_table[mid].name, namelen);
        if (cmp == 0 && cmd_table[mid].name[namelen] == '\0') {
            /* Found: return args (skip space) */
            if (args) *args = (*sp == ' ') ? sp + 1 : sp;
            return cmd_table[mid].func;
        }
        if (cmp < 0) hi = mid - 1;
        else lo = mid + 1;
    }
    return NULL;
}

/* ================================================================
 * Pipeline & Redirection support
 *
 * Parses the command line for:
 *   |  - pipe: connect stdout of left to stdin of right
 *   >  - redirect stdout to file (truncate)
 *   >> - redirect stdout to file (append)
 *   <  - redirect stdin from file
 *   &  - run in background
 *
 * For simple commands (no operators), falls back to the built-in
 * command dispatch. For commands with pipes, forks each segment
 * and connects them via pipe().
 * ================================================================ */

/* Parse a single command segment from the pipeline.
 * Extracts the command name and arguments, and detects redirections.
 * Returns the command string (without redirection operators),
 * and sets outfile and infile if redirection is present. */
static int parse_segment(const char *segment, char *cmd_out, size_t cmd_size,
                         char *outfile, size_t outfile_size,
                         char *infile, size_t infile_size,
                         int *append_out, int *background) {
    const char *p = segment;
    size_t cmd_len = 0;

    *append_out = 0;
    *background = 0;
    if (outfile) outfile[0] = '\0';
    if (infile)  infile[0]  = '\0';

    while (*p) {
        /* Check for output redirection (> or >>) */
        if (*p == '>') {
            if (p[1] == '>') {
                *append_out = 1;
                p += 2;
            } else {
                p++;
            }
            while (*p == ' ') p++;
            /* Extract output filename */
            if (outfile) {
                size_t i = 0;
                while (*p && *p != ' ' && *p != '|' && *p != '<' && *p != '>' && *p != '&' && i < outfile_size - 1) {
                    outfile[i++] = *p++;
                }
                outfile[i] = '\0';
            } else {
                while (*p && *p != ' ' && *p != '|' && *p != '<' && *p != '>' && *p != '&') p++;
            }
            continue;
        }

        /* Check for input redirection (<) */
        if (*p == '<') {
            p++;
            while (*p == ' ') p++;
            if (infile) {
                size_t i = 0;
                while (*p && *p != ' ' && *p != '|' && *p != '>' && *p != '<' && *p != '&' && i < infile_size - 1) {
                    infile[i++] = *p++;
                }
                infile[i] = '\0';
            } else {
                while (*p && *p != ' ' && *p != '|' && *p != '>' && *p != '<' && *p != '&') p++;
            }
            continue;
        }

        /* Check for background operator (&) — must be at end or followed by space */
        if (*p == '&' && (p[1] == '\0' || p[1] == ' ')) {
            *background = 1;
            p++;
            while (*p == ' ') p++;
            continue;
        }

        /* Regular character: copy to command output */
        if (cmd_len < cmd_size - 1) {
            cmd_out[cmd_len++] = *p;
        }
        p++;
    }

    cmd_out[cmd_len] = '\0';

    /* Trim trailing whitespace from command */
    while (cmd_len > 0 && cmd_out[cmd_len - 1] == ' ') {
        cmd_out[--cmd_len] = '\0';
    }

    return (int)cmd_len;
}

/* Execute a pipeline of commands connected by pipes.
 * Handles redirection and background execution.
 * Returns 0 on success, -1 on error. */
static int run_pipeline(const char *line) {
    if (!line || !line[0]) return 0;

    /* Check if the line contains any shell operators */
    int has_pipe = 0, has_redirect = 0, has_bg = 0;
    for (const char *p = line; *p; p++) {
        if (*p == '|') has_pipe = 1;
        if (*p == '>' || *p == '<') has_redirect = 1;
        if (*p == '&' && (p[1] == '\0' || p[1] == ' ')) has_bg = 1;
    }

    /* If no operators, use the simple command dispatch */
    if (!has_pipe && !has_redirect && !has_bg) {
        const char *args = NULL;
        cmd_func_t cmd = cmd_find(line, &args);
        if (cmd) {
            cmd(args);
            return 0;
        } else {
            console_error_with_hint("Command not found", line);
            console_write("  Type 'help' for available commands\n");
            return -1;
        }
    }

    /* For pipelines and redirections, we need to handle them specially.
     * Since built-in commands write directly to the console, we can only
     * pipe external commands (exec'd programs). For simplicity, we handle
     * redirection for built-in commands by temporarily redirecting the
     * console output, and handle pipes by forking external commands.
     *
     * Pipeline segments are separated by '|'.
     * Redirections are within each segment.
     */

    /* Count pipeline segments */
    int num_segments = 1;
    for (const char *p = line; *p; p++) {
        if (*p == '|') num_segments++;
    }

    if (num_segments > 4) {
        console_error_with_hint("Too many pipeline segments", "Maximum 4 segments supported");
        return -1;
    }

    /* Parse each segment */
    char segments[4][256];
    char outfiles[4][128];
    char infiles[4][128];
    int append_flags[4];
    int bg_flags[4];
    int seg_count = 0;

    const char *p = line;
    while (*p && seg_count < num_segments) {
        /* Find the end of this segment (| or end of line) */
        const char *start = p;
        while (*p && *p != '|') p++;

        size_t seg_len = (size_t)(p - start);
        if (seg_len >= sizeof(segments[0])) seg_len = sizeof(segments[0]) - 1;

        char seg_buf[256];
        memcpy(seg_buf, start, seg_len);
        seg_buf[seg_len] = '\0';

        (void)parse_segment(seg_buf, segments[seg_count],
            sizeof(segments[seg_count]), outfiles[seg_count],
            sizeof(outfiles[seg_count]), infiles[seg_count],
            sizeof(infiles[seg_count]), &append_flags[seg_count],
            &bg_flags[seg_count]);

        seg_count++;
        if (*p == '|') p++;
        while (*p == ' ') p++;
    }

    /* Handle redirection for built-in commands (single segment case) */
    if (seg_count == 1 && !has_pipe) {
        char *outfile = outfiles[0][0] ? outfiles[0] : NULL;
        char *infile  = infiles[0][0]  ? infiles[0]  : NULL;
        int background = bg_flags[0];

        /* Handle input redirection for built-in commands */
        if (infile) {
            int fd = fd_open_path(current, infile);
            if (fd < 0) {
                console_error_with_hint("Cannot open input file", infile);
                return -1;
            }
            fd_dup2(current, fd, 0);  /* redirect stdin */
            fd_close(current, fd);
        }

        /* Handle output redirection for built-in commands via console capture */
        if (outfile) {
            console_redirect_begin();
        }

        /* Execute the built-in command */
        const char *args = NULL;
        cmd_func_t cmd = cmd_find(segments[0], &args);
        if (cmd) {
            cmd(args);

            /* If output was redirected, write captured output to file */
            if (outfile && console_redirect_active()) {
                size_t captured_len = 0;
                char cap_buf[4096];
                console_redirect_end(cap_buf, sizeof(cap_buf), &captured_len);

                /* Open/create the output file */
                struct file *f = vfs_open(outfile, 0);
                if (!f) {
                    /* Create new file */
                    extern int ramfs_add_file(const char *name, const char *content);
                    ramfs_add_file(outfile, "");
                    f = vfs_open(outfile, 0);
                }
                if (f) {
                    if (append_flags[0]) {
                        /* For append mode, seek to end of file before writing */
                        /* Read the file to find current size, then write at offset */
                        /* For simplicity, we read existing content, append, and rewrite */
                        char existing[4096];
                        ssize_t existing_len = 0;
                        while (existing_len < (ssize_t)sizeof(existing) - 1) {
                            ssize_t r = vfs_read(f, existing + existing_len, 1);
                            if (r <= 0) break;
                            existing_len++;
                        }
                        existing[existing_len] = '\0';
                        /* Re-open for writing */
                        vfs_close(f);
                        extern int ramfs_add_file(const char *name, const char *content);
                        /* Combine existing + new content */
                        char combined[8192];
                        size_t comb_len = 0;
                        for (ssize_t i = 0; i < existing_len && comb_len < sizeof(combined) - 1; i++)
                            combined[comb_len++] = existing[i];
                        for (size_t i = 0; i < captured_len && comb_len < sizeof(combined) - 1; i++)
                            combined[comb_len++] = cap_buf[i];
                        combined[comb_len] = '\0';
                        ramfs_add_file(outfile, combined);
                    } else {
                        /* Truncate mode: write captured output directly */
                        vfs_write(f, cap_buf, captured_len);
                        vfs_close(f);
                    }
                }
            }
        } else {
            /* If redirection was started but command not found, end it */
            if (outfile && console_redirect_active()) {
                size_t ignored;
                console_redirect_end(NULL, 0, &ignored);
            }

            /* Try as an external command */
            console_write_ansi(CLR_MUTED);
            console_write("Loading ");
            console_write(segments[0]);
            console_write("...");
            console_write_ansi(SGR_RESET);
            console_putc('\n');
            int pid = exec_elf(segments[0]);
            if (pid < 0) {
                console_error_with_hint("Command not found", segments[0]);
                return -1;
            }
            if (!background) {
                int status = 0;
                waitpid(pid, &status, 0);
            }
        }

        return 0;
    }

    /* Multi-segment pipeline: fork and connect via pipes */
    int prev_pipe_read = -1;
    int pids[4] = {-1, -1, -1, -1};

    for (int i = 0; i < seg_count; i++) {
        int pipe_fds[2] = {-1, -1};

        /* Create pipe if this is not the last segment */
        if (i < seg_count - 1) {
            if (sys_pipe(pipe_fds) < 0) {
                console_error_with_hint("pipe creation failed", NULL);
                /* Close all previous pipes */
                if (prev_pipe_read >= 0) fd_close(current, prev_pipe_read);
                return -1;
            }
        }

        /* Fork a child process */
        int pid = sys_fork(0);
        if (pid < 0) {
            console_error_with_hint("fork failed", NULL);
            if (pipe_fds[0] >= 0) fd_close(current, pipe_fds[0]);
            if (pipe_fds[1] >= 0) fd_close(current, pipe_fds[1]);
            if (prev_pipe_read >= 0) fd_close(current, prev_pipe_read);
            return -1;
        }

        if (pid == 0) {
            /* === CHILD PROCESS === */

            /* Connect stdin from previous pipe */
            if (prev_pipe_read >= 0) {
                fd_dup2(current, prev_pipe_read, 0);
                fd_close(current, prev_pipe_read);
            }

            /* Connect stdout to next pipe */
            if (i < seg_count - 1) {
                fd_dup2(current, pipe_fds[1], 1);
                fd_close(current, pipe_fds[0]);
                fd_close(current, pipe_fds[1]);
            }

            /* Handle redirection for this segment */
            if (outfiles[i][0]) {
                struct file *f = vfs_open(outfiles[i], 0);
                if (!f) {
                    extern int ramfs_add_file(const char *name, const char *content);
                    ramfs_add_file(outfiles[i], "");
                    f = vfs_open(outfiles[i], 0);
                }
                if (f) {
                    int fd = fd_alloc(current, f);
                    if (fd >= 0) {
                        fd_dup2(current, fd, 1);
                        fd_close(current, fd);
                    } else {
                        vfs_close(f);
                    }
                }
            }
            if (infiles[i][0]) {
                int fd = fd_open_path(current, infiles[i]);
                if (fd >= 0) {
                    fd_dup2(current, fd, 0);
                    fd_close(current, fd);
                }
            }

            /* Try as built-in command first, then as external */
            const char *args = NULL;
            cmd_func_t cmd = cmd_find(segments[i], &args);
            if (cmd) {
                cmd(args);
                do_exit_current(0);
            } else {
                /* Execute external program */
                int ret = exec_elf(segments[i]);
                if (ret < 0) {
                    console_error_with_hint("exec failed", segments[i]);
                }
                do_exit_current(ret < 0 ? 1 : 0);
            }
        } else {
            /* === PARENT PROCESS === */
            pids[i] = pid;

            /* Close the write end of the current pipe (child uses it) */
            if (i < seg_count - 1) {
                fd_close(current, pipe_fds[1]);
            }

            /* Close the previous pipe's read end */
            if (prev_pipe_read >= 0) {
                fd_close(current, prev_pipe_read);
            }

            /* Save the read end for the next iteration */
            prev_pipe_read = (i < seg_count - 1) ? pipe_fds[0] : -1;
        }
    }

    /* Wait for all children (unless background) */
    int any_background = 0;
    for (int i = 0; i < seg_count; i++) {
        if (bg_flags[i]) any_background = 1;
    }

    if (!any_background) {
        for (int i = 0; i < seg_count; i++) {
            if (pids[i] >= 0) {
                int status = 0;
                waitpid(pids[i], &status, 0);
            }
        }
    } else {
        console_write_ansi(CLR_MUTED);
        for (int i = 0; i < seg_count; i++) {
            if (pids[i] >= 0) {
                console_write("[");
                print_int(i + 1);
                console_write("] ");
                print_int(pids[i]);
                console_putc('\n');
            }
        }
        console_write_ansi(SGR_RESET);
    }

    return 0;
}

/* ================================================================
 * Main loop
 * ================================================================ */
void shell_main(void) {
    char line[256];

    /* Register history navigation callback for line editing */
    console_set_history_callback(history_navigate);
    /* Register tab completion callback */
    console_set_tab_complete_callback(tab_complete);

    /* Login */
    do_login();

    /* Welcome banner */
    show_welcome();

    print_prompt();

    for (;;) {
        int len = console_getline(line, sizeof(line));
        if (len <= 0) { /* no input */ }
        else {
            /* Reset history navigation on new command */
            history_reset_nav();

            if (strcmp(line, "") == 0) {
                /* no-op */
            } else {
                run_pipeline(line);
            }
            /* Add non-empty commands to history */
            if (len > 0 && strcmp(line, "") != 0) history_add(line);
            print_prompt();
        }
        yield();
    }
}