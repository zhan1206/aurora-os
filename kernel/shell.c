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
#include "block_dev.h"
#include "fsck.h"      /* L7: fsck command dispatch */   /* M7: blktest/blkverify */
#include "ext2.h"      /* FIXED (v4.15.1): P2-1 — mounted ext2 maintenance window */
#include "rtc.h"
#include "tz.h"              /* S7: local time / UTC formatting */
#include "syscall.h"
#include "elf.h"
#include "user.h"
#include "shell.h"
#include <string.h>
#include <stddef.h>

/* Static-ELF loader exported by kernel/elfloader.c (disk-fs).
 * FIXED (v4.6.0): RPT-S14.4 - the kernel shell needs argv-capable spawn for
 * statically linked programs; exec_elf() only takes a path.  This symbol is
 * the loader's public argv entry point; the shell declares it here because
 * it is not yet in a public header (requested from the disk-fs owner). */
extern void *elf_load_pie(const char *path, char *const argv[],
                          char *const envp[], uint64_t *pml4_out,
                          uint64_t *stack_out);

#define PROMPT_USER  "guest"
/*
 * FIXED (v4.7.2): the prompt and USER env var were hard-coded to "guest",
 * so a root session printed guest@aurora and `env` reported USER=guest
 * (audit D-8/S-D11).  The login name is stored here instead.
 */
static char sh_session_user[32] = PROMPT_USER;

/* ================================================================
 * FIXED (v4.14.0): P0-3 — guest/root is a real DAC boundary.
 *
 * create_task() zero-fills a fresh task_struct, so every task it creates
 * starts with euid == 0.  The kernel shell task is one of those tasks
 * (main.c: create_task(shell_main)) and its built-ins call the VFS as
 * `current`; the login name used to change only the prompt.  A guest could
 * therefore rm/cp/touch/mkdir/rmdir/bigwrite root-owned files and
 * `exec /shell` produced a full-root user task.
 *
 * The session identity now lives in sh_session_user and is applied to
 * `current` for every shell action, then restored:
 *
 *   root : uid/euid/suid = 0, gid/egid/sgid = 0, fsuid/fsgid = 0
 *   guest: uid/euid/suid = SHELL_UID_GUEST (1000),
 *          gid/egid/sgid = SHELL_GID_GUEST (1000),
 *          fsuid/fsgid = 1000, cap_effective = cap_permitted = 0
 *
 * All of uid/euid/suid (and gid/egid/sgid, fsuid/fsgid) are set so a guest
 * cannot use the saved ids to seteuid(0) back, and the capability sets are
 * emptied so the guest task carries no authority after the switch.  Nothing
 * is persistent: sh_cred_restore_session() puts the shell's own (root,
 * empty-cap) credentials back before it blocks in waitpid().
 *
 * This is what makes the existing VFS DAC checks (vfs_open/vfs_create/
 * vfs_unlink/vfs_mkdir/vfs_rmdir/vfs_rename/vfs_dir_writable) bind the
 * shell's rm/cp/touch/mkdir/rmdir/bigwrite, redirections, cat and friends:
 * they all derive the caller's class from current->euid/egid.  Every task
 * spawned by sh_spawn() is created while the session identity is applied
 * and inherits it via create_user_task_from_entry() — there is no window in
 * which it runs as euid 0.
 *
 * do_login() additionally calls sh_prepare_tmp_dir() in the root context
 * (before any command): /tmp becomes 01777 so a guest has a scratch
 * directory, while root-owned system files/directories stay 0755/0644 and
 * remain off-limits to the guest through the same DAC checks.
 * ================================================================ */
struct sh_cred_saved {
    uint32_t uid, euid, suid;
    uint32_t gid, egid, sgid;
    uint32_t fsuid, fsgid;
    uint32_t groups[16];
    int      ngroups;
    uint32_t umask_value;
    uint64_t cap_effective;
    uint64_t cap_permitted;
};

static int sh_session_is_root(void) {
    return strcmp(sh_session_user, "root") == 0;
}

/* Apply the logged-in session's identity to `current`, saving the previous
 * credentials in @s.  Every call must be paired with
 * sh_cred_restore_session(@s), on every return path.  The window may yield
 * or block (e.g. a built-in handler waiting for console input); `current`
 * is per-task, so tasks scheduled in the meantime keep their own
 * credentials. */
static void sh_cred_enter_session(struct sh_cred_saved *s) {
    if (!s || !current) return;

    s->uid  = current->uid;   s->euid = current->euid; s->suid = current->suid;
    s->gid  = current->gid;   s->egid = current->egid; s->sgid = current->sgid;
    s->fsuid = current->fsuid; s->fsgid = current->fsgid;
    memcpy(s->groups, current->groups, sizeof(s->groups));
    s->ngroups       = current->ngroups;
    s->umask_value   = current->umask_value;
    s->cap_effective = current->cap_effective;
    s->cap_permitted = current->cap_permitted;

    if (sh_session_is_root()) {
        /* Root session: uid/gid 0 throughout.  The capability sets stay as
         * the shell task was created (create_task() grants none). */
        current->uid = current->euid = current->suid = (uint32_t)SHELL_UID_ROOT;
        current->gid = current->egid = current->sgid = (uint32_t)SHELL_GID_ROOT;
        current->fsuid = (uint32_t)SHELL_UID_ROOT;
        current->fsgid = (uint32_t)SHELL_GID_ROOT;
    } else {
        current->uid = current->euid = current->suid = (uint32_t)SHELL_UID_GUEST;
        current->gid = current->egid = current->sgid = (uint32_t)SHELL_GID_GUEST;
        current->fsuid = (uint32_t)SHELL_UID_GUEST;
        current->fsgid = (uint32_t)SHELL_GID_GUEST;
        current->cap_effective = 0;
        current->cap_permitted = 0;
        current->umask_value   = 022;
        current->ngroups       = 0;
        memset(current->groups, 0, sizeof(current->groups));
    }
}

static void sh_cred_restore_session(const struct sh_cred_saved *s) {
    if (!s || !current) return;
    current->uid  = s->uid;   current->euid = s->euid; current->suid = s->suid;
    current->gid  = s->gid;   current->egid = s->egid; current->sgid = s->sgid;
    current->fsuid = s->fsuid; current->fsgid = s->fsgid;
    memcpy(current->groups, s->groups, sizeof(s->groups));
    current->ngroups       = s->ngroups;
    current->umask_value   = s->umask_value;
    current->cap_effective = s->cap_effective;
    current->cap_permitted = s->cap_permitted;
}

unsigned int shell_session_uid(void) {
    return sh_session_is_root() ? SHELL_UID_ROOT : SHELL_UID_GUEST;
}

unsigned int shell_session_gid(void) {
    return sh_session_is_root() ? SHELL_GID_ROOT : SHELL_GID_GUEST;
}

/* Did the last VFS call fail because the caller lacks authority?  The VFS
 * stores EACCES/EPERM in current->t_errno; show that to the user instead
 * of a generic "cannot ..." message. */
static int sh_perm_denied(void) {
    return current && (current->t_errno == EACCES || current->t_errno == EPERM);
}

/* Remove a shell-internal pipeline scratch file with the session's
 * authority (never with the kernel shell's own root euid). */
static void sh_session_unlink(const char *path) {
    struct sh_cred_saved saved;
    sh_cred_enter_session(&saved);
    (void)vfs_unlink(path);
    sh_cred_restore_session(&saved);
}

/*
 * FIXED (v4.14.0): P0-3 — make /tmp a session scratch directory.
 *
 * Called from do_login() once the login has been accepted, while `current`
 * is still the kernel shell's root context and before either session
 * credential switch.  The VFS decides directory authority from
 * inode->mode (vfs_access_bits()): 01777 gives the guest W|X on /tmp so
 * userland programs can create their own files there, while root-owned
 * system files elsewhere stay 0755/0644 and remain off-limits.
 *
 * vfs_chmod() stores only mode & 0777 (its mask drops 01000), so the sticky
 * bit is applied to the in-memory inode after the chmod.  (The current VFS
 * does not enforce the sticky bit itself; 01777 is stored conventionally.)
 * Best-effort: a missing /tmp or a failed chmod never blocks login.
 */
static void sh_prepare_tmp_dir(void) {
    if (!current || current->euid != 0) return;
    (void)vfs_chmod("/tmp", 01777);
    struct inode *ino = vfs_lookup_ref("/tmp");
    if (!ino) return;
    if (ino->is_dir)
        ino->mode = (ino->mode & ~07777) | 01777;
    vfs_iput(ino);
}

/*
 * FIXED (v4.7.2): constant-time comparison for the login hash and a wipe of
 * the plaintext buffers afterwards (audit S-D10).  strcmp() on the hex
 * digest leaks the matching prefix length through timing, and the typed
 * password used to stay in pw[] and in the console ring buffer.
 */
static void sh_wipe(void *p, size_t n) {
    volatile unsigned char *v = (volatile unsigned char *)p;
    while (n--) *v++ = 0;
}

static int sh_ct_equal(const char *a, const char *b, size_t n) {
    unsigned char diff = 0;
    for (size_t i = 0; i < n; i++) diff |= (unsigned char)(a[i] ^ b[i]);
    return diff == 0;
}
#define PROMPT_HOST  "aurora"
#define PROMPT_PATH  "~"

/* Pipeline parser limits (shared by shell_run_program()/run_pipeline()). */
#define SH_MAX_SEGMENTS 4
#define SH_MAX_ARGS     12

/* Utility helpers defined below; history_add() needs the integer printer. */
static void print_int(int x);
static int  atoi_simple(const char *s);

/* ================================================================
 * Command history (ring buffer)
 * ================================================================ */
#define HISTORY_MAX  32
/* FIXED (v4.6.0): RPT-S14.4 - HISTORY_LEN was 128 while the line editor
 * accepts 255 characters, so every longer command was silently truncated in
 * the history ring (and autotest then replayed a different command). */
#define HISTORY_LEN  256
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
    /* FIXED (v4.6.0): RPT-S14.4 - do not truncate silently. */
    if (cmd[i] != '\0') {
        console_write_ansi(CLR_MUTED);
        console_write("  [history: command truncated to ");
        print_int(HISTORY_LEN - 1);
        console_write(" characters]\n");
        console_write_ansi(SGR_RESET);
    }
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
/* do_autotest_cmd() replays history through the pipeline engine. */
static int run_pipeline(const char *line);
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
static void do_ping6_cmd(const char *args);  /* 1.0 backlog S3: IPv6 ping6 */
static void do_gui_cmd(const char *args);    /* FIXED (v4.3.7): BUG-3F */
static void do_autotest_cmd(const char *args); /* FIXED (v4.3.7): BUG-3G */
static void do_df_cmd(const char *args);
static void do_blktest_cmd(const char *args);
static void do_blkverify_cmd(const char *args);
static void do_fsck_cmd(const char *args);   /* L7: ext2 + FAT32 consistency check */
static void do_bigwrite_cmd(const char *args);
static void do_bigread_cmd(const char *args);
static void do_wc_cmd(const char *args);
static void do_head_cmd(const char *args);
static void do_tail_cmd(const char *args);
/* FIXED (v4.7.11): reachable firmware power-off / reset. */
static void do_poweroff_cmd(const char *args);
static void do_reboot_cmd(const char *args);
extern int  acpi_shutdown(void);
extern void acpi_reboot(void);

struct cmd_entry {
    const char *name;
    cmd_func_t  func;
    const char *help;
    /* FIXED (v4.13.0): AUDIT-P1-4 — 1 = root-only.  Until v4.13.0 the login
     * name only changed the prompt: guest could load kernel modules, write
     * raw block devices, run fsck -FIX, power off or signal arbitrary
     * processes exactly like root. */
    unsigned char root_only;
};

/* Command table — keep sorted by name for binary search */
static const struct cmd_entry cmd_table[] = {
    { "a11y",    do_a11y,      "Accessibility settings" , 0 },
    { "about",   do_about_cmd, "About AuroraOS" , 0 },
    { "autotest",do_autotest_cmd,"Replay command history as automated test" , 0 }, /* FIXED (v4.3.7): BUG-3G */
    { "cat",     do_cat,       "Display file contents" , 0 },
    { "cd",      do_cd_cmd,    "Change current directory" , 0 },
    { "clear",   do_clear_cmd, "Clear the screen" , 0 },
    { "cp",      do_cp_cmd,    "Copy a file" , 0 },
    { "date",    do_date_cmd,  "Show current date/time (date -u for UTC)" , 0 },
    { "df",      do_df_cmd,    "Display disk space usage" , 0 },
    { "blktest", do_blktest_cmd,"Block device write+readback (blktest [dev])", 1 },
    { "blkverify",do_blkverify_cmd,"Verify a blktest pattern survived reboot (blkverify [dev])", 1 },
    { "bigwrite", do_bigwrite_cmd,"Write a large patterned file (bigwrite <path> <MiB>) — M6" , 0 },
    { "bigread",  do_bigread_cmd, "Verify a bigwrite file (bigread <path> <MiB>) — M6" , 0 },
    { "echo",    do_echo,      "Print text to console" , 0 },
    { "env",     do_env_cmd,   "Show environment variables" , 0 },
    { "exec",    do_exec,      "Execute an ELF program" , 0 },
    { "exit",    do_exit_cmd,  "Exit the shell" , 0 },
    { "free",    do_free_cmd,  "Display memory usage in human-readable format" , 0 },
    { "fsck",    do_fsck_cmd,  "Check+repair a filesystem (fsck [dev|mountpoint])", 1 },
    { "gui",     do_gui_cmd,    "Launch graphical user interface" , 0 },     /* FIXED (v4.3.7): BUG-3F */
    { "head",    do_head_cmd,   "Display first lines of a file" , 0 },
    { "help",    do_help_cmd,   "Show available commands" , 0 },
    { "history", do_history_cmd,"Show command history" , 0 },
    { "kill",    do_kill,       "Send a signal to a process", 1 },
    { "la",      do_ls_cmd,     "Alias for ls -a" , 0 },
    { "ll",      do_ls_cmd,     "Alias for ls -l" , 0 },
    /* FIXED (v4.14.0): P2-20 — lock is root-only.  A guest could otherwise
     * lock the console with a passphrase of its choosing and leave the next
     * root user locked out (the passphrase is not an authentication
     * boundary; root alone may start the lock screen). */
    { "lock",    do_lock_cmd,   "Lock the screen (lock [passphrase])" , 1 },
    { "ls",      do_ls_cmd,     "List directory contents" , 0 },
    { "mem",     do_mem_cmd,    "Show memory usage" , 0 },
    { "mkdir",   do_mkdir_cmd,  "Create a directory" , 0 },
    { "mod",     do_mod,        "Module management (list|load|unload)", 1 },
    { "perf",    do_perf_cmd,   "Performance statistics" , 0 },
    { "ping",    do_ping_cmd,   "Send ICMP Echo Request to a host" , 0 },   /* FIXED (v4.3.7): BUG-3E */
    { "ping6",   do_ping6_cmd,  "Send ICMPv6 Echo Request (IPv6, e.g. ping6 ::1)" , 0 }, /* 1.0 S3 */
    { "poweroff",do_poweroff_cmd,"Power off (UEFI ResetSystem, else ACPI S5)", 1 },
    { "ps",      do_ps_cmd,     "List running processes" , 0 },
    { "pwd",     do_pwd_cmd,    "Print working directory" , 0 },
    { "reboot",  do_reboot_cmd, "Reboot (UEFI ResetSystem, else FADT reset)", 1 },
    { "rm",      do_rm_cmd,     "Remove a file" , 0 },
    { "rmdir",   do_rmdir_cmd,  "Remove an empty directory" , 0 },          /* FIXED (v4.3.7): BUG-2H/3H */
    { "sysinfo", do_sysinfo_cmd,"Show system information" , 0 },
    { "tail",    do_tail_cmd,  "Display last lines of a file" , 0 },
    { "theme",   do_theme,     "Switch color theme" , 0 },
    { "touch",   do_touch_cmd, "Create an empty file" , 0 },
    { "uname",   do_uname_cmd, "Print system information" , 0 },
    { "uptime",  do_uptime_cmd,"Show how long the system has been running" , 0 },
    { "wait",    do_wait_cmd,  "Wait for a background process" , 0 },
    { "wc",      do_wc_cmd,    "Count lines, words, chars in a file" , 0 },
    { "welcome", do_welcome_cmd,"Show welcome message" , 0 },
    { "which",   do_which_cmd, "Locate a command" , 0 },
};

#define CMD_COUNT (sizeof(cmd_table) / sizeof(cmd_table[0]))

/* ================================================================
 * Shell path / fd helpers
 *
 * FIXED (v4.6.0): RPT-S14.4 - the kernel shell used to consult the VFS root
 * dentry for `ls`/Tab and to reject/accepted `cd` targets without ever
 * resolving them.  These helpers give every command the same cwd-relative,
 * `.`/`..`-aware path semantics, and a single fd-1/0 redirection layer used
 * by the pipeline engine below.
 * ================================================================ */
static const char *sh_cwd(void) {
    if (current && current->cwd[0] == '/') return current->cwd;
    return "/";
}

/* Canonicalise `in` (absolute or cwd-relative) into an absolute path.
 * Components "." are dropped and ".." pops the previous component. */
static int sh_abs_path(const char *in, char *out, size_t outlen) {
    if (!in || !out || outlen < 2) return -1;
    if (!*in) in = "/";

    out[0] = '/';
    out[1] = '\0';
    size_t olen = 1;

    /* Process the cwd first for relative inputs, then the input itself. */
    for (int pass = 0; pass < 2; pass++) {
        const char *p;
        if (pass == 0) {
            if (in[0] == '/') continue;
            p = sh_cwd();
        } else {
            p = in;
        }
        while (*p) {
            while (*p == '/') p++;
            if (!*p) break;
            const char *start = p;
            while (*p && *p != '/') p++;
            size_t clen = (size_t)(p - start);

            if (clen == 1 && start[0] == '.') continue;
            if (clen == 2 && start[0] == '.' && start[1] == '.') {
                if (olen > 1) {
                    while (olen > 1 && out[olen - 1] != '/') olen--;
                    if (olen > 1) olen--;
                    out[olen] = '\0';
                }
                continue;
            }
            if (olen + clen + 2 > outlen) return -1;
            if (olen > 1) out[olen++] = '/';
            for (size_t i = 0; i < clen; i++) out[olen++] = start[i];
            out[olen] = '\0';
        }
    }
    return 0;
}

/* Split an absolute path into parent directory + final component. */
static int sh_split_parent(const char *path, char *parent, size_t pcap,
                           const char **name) {
    if (!path || path[0] != '/' || !parent || !name) return -1;
    const char *slash = NULL;
    for (const char *p = path; *p; p++)
        if (*p == '/') slash = p;
    if (!slash || slash[1] == '\0') return -1;
    size_t plen = (size_t)(slash - path);
    if (plen == 0) plen = 1;
    if (plen >= pcap) return -1;
    memcpy(parent, path, plen);
    parent[plen] = '\0';
    if (plen == 1) parent[0] = '/';
    *name = slash + 1;
    return 0;
}

/*
 * Open an output file for `> path` / `>> path`, creating it through the VFS
 * (parent directory aware) and truncating or seeking to EOF as requested.
 * FIXED (v4.6.0): RPT-S14.4 - the old code called ramfs_add_file() which
 * only ever attached the basename at the root, returned -1 for an existing
 * name (so `>>` lost everything) and never truncated (`>` left the old
 * tail).  This uses real VFS create/open + inode->ops->truncate.
 */
static struct file *sh_open_output(const char *path, int append) {
    if (!path || path[0] != '/') return NULL;
    struct file *f = vfs_open(path, O_WRONLY);
    if (!f) {
        char parent[256];
        const char *name = NULL;
        if (sh_split_parent(path, parent, sizeof(parent), &name) != 0)
            return NULL;
        struct inode *dir = vfs_lookup_ref(parent);
        if (!dir) return NULL;
        int ok = dir->is_dir && dir->ops && dir->ops->create;
        /* FIXED (v4.14.0): P0-3 — creating a child entry requires W|X on
         * the parent directory.  This helper used to call ops->create()
         * directly and thereby bypassed the vfs_dir_writable() check that
         * sys_open(O_CREAT) performs; the shell's `>`/`>>` redirection could
         * therefore create files in a root-owned 0755 directory from a
         * guest session.  Same check as vfs_mkdir()/sys_open(). */
        if (ok && !vfs_dir_writable(dir)) {
            if (current) current->t_errno = EACCES;
            ok = 0;
        }
        if (ok)
            ok = (dir->ops->create(dir, name, O_WRONLY | O_CREAT) >= 0);
        vfs_iput(dir);
        if (!ok) return NULL;
        f = vfs_open(path, O_WRONLY);
        if (!f) return NULL;
    }
    if (f->inode && f->inode->is_dir) {
        vfs_close(f);
        return NULL;   /* cannot redirect stdout into a directory */
    }
    if (f->inode && !f->inode->is_dir) {
        if (append) {
            f->offset = (off_t)f->inode->size;
        } else {
            /* The vfs_open(path, O_WRONLY) above already enforced the
             * inode's write permission for the current session, so the
             * direct truncate op here is authorised (POSIX: O_TRUNC with
             * O_WRONLY/O_RDWR requires write permission).  Do not call this
             * helper without that open. */
            if (f->inode->ops && f->inode->ops->truncate)
                (void)f->inode->ops->truncate(f->inode);
            f->offset = 0;
        }
    }
    return f;
}

/* Create `abs` if it does not exist, without truncating an existing file
 * (touch semantics). */
static int sh_touch_path(const char *abs) {
    struct file *f = vfs_open(abs, O_WRONLY);
    if (f) { vfs_close(f); return 0; }
    char parent[256];
    const char *name = NULL;
    if (sh_split_parent(abs, parent, sizeof(parent), &name) != 0) return -1;
    struct inode *dir = vfs_lookup_ref(parent);
    if (!dir) return -1;
    int ok = dir->is_dir && dir->ops && dir->ops->create;
    /* FIXED (v4.14.0): P0-3 — same directory-authority check as
     * sh_open_output(): `touch`/`bigwrite` must not create an entry in a
     * directory the caller is not allowed to write. */
    if (ok && !vfs_dir_writable(dir)) {
        if (current) current->t_errno = EACCES;
        ok = 0;
    }
    if (ok) ok = (dir->ops->create(dir, name, O_WRONLY | O_CREAT) >= 0);
    vfs_iput(dir);
    return ok ? 0 : -1;
}

/* One decoded directory entry: the shared getdents record layout used by
 * ramfs/tmpfs/devtmpfs/procfs/sysfs/ext2/fat32/squashfs (rec_len at +4,
 * name_len at +6, file_type at +7, name at +8). */
struct sh_dir_entry {
    char    name[64];
    uint8_t type;          /* EXT2_FT_* (1 regular, 2 directory, 7 symlink) */
};

/*
 * sh_dir_entries — enumerate @abs through its open file.
 *
 * FIXED (v4.11.0): AUDIT-P1-42 — reference-safe by construction: vfs_open()
 * pins the inode, vfs_close() releases it, and no dentry cache pointer is
 * dereferenced after the lookup.  Returns the number of entries (>= 0) or -1
 * when the path cannot be opened/read as a directory.
 */
static int sh_dir_entries(const char *abs, struct sh_dir_entry *out, int max) {
    if (!abs || !out || max <= 0) return -1;
    struct file *df = vfs_open(abs, 0);
    if (!df) return -1;
    if (!df->inode || !df->inode->is_dir) {
        vfs_close(df);
        return -1;              /* opening a file must not look like an empty dir */
    }
    int count = 0;
    uint8_t buf[1024];
    long n;
    while (count < max && (n = (long)vfs_read(df, buf, sizeof(buf))) > 0) {
        long off = 0;
        while (off + 8 <= n && count < max) {
            uint16_t rec_len = (uint16_t)buf[off + 4] |
                               ((uint16_t)buf[off + 5] << 8);
            uint8_t name_len = buf[off + 6];
            if (rec_len < 8 || off + (long)rec_len > n) break;
            if (name_len > 0 && name_len < (uint8_t)sizeof(out[0].name) &&
                (long)name_len + 8 <= (long)rec_len) {
                const char *nm = (const char *)&buf[off + 8];
                int dot = (name_len == 1 && nm[0] == '.') ||
                          (name_len == 2 && nm[0] == '.' && nm[1] == '.');
                if (!dot) {
                    memcpy(out[count].name, nm, name_len);
                    out[count].name[name_len] = '\0';
                    out[count].type = buf[off + 7];
                    count++;
                }
            }
            off += rec_len;
        }
    }
    vfs_close(df);
    return count;
}

/* Write a KERNEL buffer to fd, dispatching files vs the console. */
static long sh_fd_write(int fd, const void *buf, size_t count) {
    if (!current || !buf || count == 0) return 0;
    struct file *f = fd_get_file(current, fd);
    if (f) { long r = vfs_write(f, buf, count); fd_put_file(f); return r; }
    if (fd >= 0 && fd <= 2) {
        const char *p = (const char *)buf;
        for (size_t i = 0; i < count; i++) console_putc(p[i]);
        return (long)count;
    }
    return -1;
}

static long sh_fd_read(int fd, void *buf, size_t count) {
    if (!current || !buf || count == 0) return 0;
    struct file *f = fd_get_file(current, fd);
    if (f) { long r = vfs_read(f, buf, count); fd_put_file(f); return r; }
    if (fd == 0) return console_getline(buf, count);
    return -1;
}

/* Read a command's input: file if @f, otherwise the (possibly redirected)
 * standard input. */
static long sh_input_read(struct file *f, void *buf, size_t count) {
    if (f) return vfs_read(f, buf, count);
    return sh_fd_read(0, buf, count);
}

/* Install @f at @target (0/1/2) in the current task's fd table.
 * ALWAYS consumes @f (closing it on failure), so callers must not close it
 * after this call. */
static int sh_redirect_current(int target, struct file *f) {
    if (!f) return -1;
    int tmpfd = fd_file_install(current, f);
    if (tmpfd < 0) {
        vfs_close(f);
        return -1;
    }
    if (fd_dup2(current, tmpfd, target) < 0) {
        fd_close(current, tmpfd);
        return -1;
    }
    fd_close(current, tmpfd);
    return 0;
}

static int sh_save_fd(int fd) {
    return fd_dup(current, fd);
}

static void sh_restore_fd(int fd, int saved) {
    if (saved >= 0) {
        fd_dup2(current, saved, fd);
        fd_close(current, saved);
    }
}

/* Captured output of a builtin when stdout is redirected (64 KiB, the
 * console capture buffer's documented limit). */
static char g_sh_capture[65536];

/*
 * External program spawn with argv and fd redirection.
 *
 * FIXED (v4.6.0): RPT-S14.4/S14.3 - the kernel shell used to fork() user
 * children, which cannot work from a kernel task (current_tf == NULL => the
 * child's trapframe stays zero and sysretq returns to RIP 0).  The shell now
 * loads the program and creates one user task directly, then installs the
 * redirected descriptors into that task before it is allowed to run
 * (preemption is disabled across create+install).  No sys_fork is used.
 */
static int sh_has_interp(const char *path) {
    struct file *f = vfs_open(path, 0);
    if (!f) return -1;
    Elf64_Ehdr eh;
    f->offset = 0;
    ssize_t r = vfs_read(f, &eh, sizeof(eh));
    if (r != (ssize_t)sizeof(eh) ||
        eh.e_ident[0] != 0x7f || eh.e_ident[1] != 'E' ||
        eh.e_ident[2] != 'L' || eh.e_ident[3] != 'F' ||
        eh.e_phnum == 0 || eh.e_phnum > 128 ||
        eh.e_phentsize != sizeof(Elf64_Phdr)) {
        vfs_close(f);
        return -1;
    }
    Elf64_Phdr *ph = (Elf64_Phdr *)kmalloc((size_t)eh.e_phnum * sizeof(*ph));
    if (!ph) { vfs_close(f); return -1; }
    f->offset = eh.e_phoff;
    r = vfs_read(f, ph, (size_t)eh.e_phnum * sizeof(*ph));
    int found = -1;
    if (r == (ssize_t)((size_t)eh.e_phnum * sizeof(*ph))) {
        found = 0;
        for (int i = 0; i < eh.e_phnum; i++)
            if (ph[i].p_type == PT_INTERP) { found = 1; break; }
    }
    kfree(ph);
    vfs_close(f);
    return found;
}

static const char *sh_basename(const char *path) {
    const char *base = path;
    for (const char *p = path; p && *p; p++)
        if (*p == '/') base = p + 1;
    return (*base) ? base : "user";
}

/*
 * Load the ELF and publish its task.  This runs in the caller's credential
 * context; sh_spawn() below calls it with the logged-in session identity
 * applied, so the redirection opens, the ELF/interpreter reads and the
 * credential snapshot made by create_user_task_from_entry() are all those
 * of the session (guest: uid 1000 / no capabilities), never the kernel
 * shell task's euid 0.
 */
static int sh_spawn_load(const char *path, char *const argv[],
                         const char *in_path, const char *out_path, int append) {
    struct file *fin = NULL;
    struct file *fout = NULL;

    if (in_path) {
        fin = vfs_open(in_path, 0);
        if (!fin) {
            if (sh_perm_denied())
                console_error_with_hint("cannot open input file (permission denied)", in_path);
            else
                console_error_with_hint("cannot open input file", in_path);
            return -1;
        }
    }
    if (out_path) {
        fout = sh_open_output(out_path, append);
        if (!fout) {
            if (fin) vfs_close(fin);
            if (sh_perm_denied())
                console_error_with_hint("cannot create output file (permission denied)", out_path);
            else
                console_error_with_hint("cannot create output file", out_path);
            return -1;
        }
    }

    int interp = sh_has_interp(path);
    if (interp < 0) {
        if (fin) vfs_close(fin);
        if (fout) vfs_close(fout);
        console_error_with_hint("exec: not a loadable ELF", path);
        return -1;
    }

    /* FIXED (v4.13.0): AUDIT-P2-37 — hand the redirection files to the
     * spawn hook consumed by create_user_task_from_entry() before the task
     * is published; never patch the child after it can already run. */
    if (fin)  { current->spawn_stdin  = fin;  fin  = NULL; }
    if (fout) { current->spawn_stdout = fout; fout = NULL; }

    int pid = -1;
    preempt_disable();
    if (interp) {
        /* FIXED (v4.12.0): §6.D D14 — the PT_INTERP half now receives the
         * shell's argv/envp too (exec_elf() had no argument vector at all, so
         * a dynamically linked program started from here saw argc == 1). */
        pid = exec_elf_argv(path, argv, NULL);
    } else {
        uint64_t pml4 = 0, stack = 0;
        void *entry = elf_load_pie(path, argv, NULL, &pml4, &stack);
        if (entry)
            pid = create_user_task_from_entry((void (*)(void))entry,
                                              pml4, stack);
        /*
         * FIXED (v4.15.1): P2-4 — if the spawn itself failed after a
         * successful load, the new image's VMAs are still parked on the
         * shell task (elf_load_pie handed them over; create_user_task_from_entry
         * is the transfer point).  Drop them instead of accumulating one
         * list per failed `exec`.  (On elf_load_pie failure the loader has
         * already rolled its VMAs back.)
         */
        if (entry && pid < 0) {
            extern void vma_free_all(struct task_struct *task);
            vma_free_all(current);
        }
    }

    if (pid >= 0) {
        struct task_struct *child = task_get_by_pid(pid);
        if (child) {
            const char *base = sh_basename(path);
            size_t n = 0;
            for (; base[n] && n < sizeof(child->name) - 1; n++)
                child->name[n] = base[n];
            child->name[n] = '\0';
            task_put(child);
        }
    }
    preempt_enable();

    /* Spawn failed before the hook was consumed: reclaim the hand-off. */
    if (pid < 0) {
        if (current->spawn_stdin)  { vfs_close(current->spawn_stdin);  current->spawn_stdin  = NULL; }
        if (current->spawn_stdout) { vfs_close(current->spawn_stdout); current->spawn_stdout = NULL; }
    }
    if (fin) vfs_close(fin);
    if (fout) vfs_close(fout);
    if (pid < 0) {
        console_error_with_hint("exec failed", path);
        return -1;
    }
    return pid;
}

static int sh_spawn(const char *path, char *const argv[],
                    const char *in_path, const char *out_path, int append,
                    int background, int *pid_out) {
    struct sh_cred_saved saved;
    int pid;

    /*
     * FIXED (v4.14.0): P0-3 — run the whole load under the session's
     * credentials.  This covers the vfs_open() of the redirection files,
     * sh_has_interp(), exec_elf_argv() and elf_load_pie() (including the
     * ld.so interpreter reads) and, crucially,
     * create_user_task_from_entry()'s credential snapshot.
     *
     * The child is created (and published by sched_start_task() inside
     * create_user_task_from_entry()) BEFORE the credentials are restored:
     * it inherits the guest identity from `current` and can never be
     * scheduled as euid 0.  The restore happens as soon as sh_spawn_load()
     * returns; the waitpid() below then runs with the credentials that were
     * current on entry (root for a bare `/program` command, or the session
     * identity when called from the `exec` built-in whose handler window is
     * still open).  Every path out of sh_spawn_load() (success or failure)
     * reaches the restore below; sh_spawn_load() neither blocks nor changes
     * credentials itself.
     */
    sh_cred_enter_session(&saved);
    pid = sh_spawn_load(path, argv, in_path, out_path, append);
    sh_cred_restore_session(&saved);
    if (pid < 0)
        return -1;

    if (pid_out) *pid_out = pid;
    if (background) {
        console_write_ansi(CLR_MUTED);
        console_write("[");
        print_int(pid);
        console_write("] ");
        console_write(path);
        console_write_ansi(SGR_RESET);
        console_putc('\n');
        return 0;
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return 0;
}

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
        /* Complete a filename in the CURRENT working directory.
         * FIXED (v4.6.0): RPT-S14.4 - the old code only ever scanned the
         * VFS root dentry, so Tab ignored `cd` completely; it also stopped
         * silently after 64 names.  Resolve the typed directory part
         * against current->cwd, list up to 128 entries and say so when the
         * list is longer. */
        const char *word = line + word_start;
        size_t plen = linelen - word_start;

        const char *last_slash = NULL;
        for (size_t i = 0; i < plen; i++)
            if (word[i] == '/') last_slash = word + i;

        char absdir[256];
        const char *base = word;
        size_t blen = plen;
        if (last_slash) {
            size_t dlen = (size_t)(last_slash - word) + 1;
            char typed_dir[192];
            if (dlen >= sizeof(typed_dir)) return;
            for (size_t i = 0; i < dlen; i++) typed_dir[i] = word[i];
            typed_dir[dlen] = '\0';
            char joined[256];
            if (typed_dir[0] == '/') {
                memcpy(joined, typed_dir, dlen + 1);
            } else {
                int n = snprintf(joined, sizeof(joined), "%s/%s",
                                 sh_cwd(), typed_dir);
                if (n <= 0 || (size_t)n >= sizeof(joined)) return;
            }
            if (sh_abs_path(joined, absdir, sizeof(absdir)) != 0) return;
            base = last_slash + 1;
            blen = plen - dlen;
        } else {
            if (sh_abs_path(sh_cwd(), absdir, sizeof(absdir)) != 0) return;
        }

        /* FIXED (v4.11.0): AUDIT-P1-42 — enumerate through the directory's
         * open file (reference-safe) instead of walking a borrowed dentry
         * chain that another CPU may evict while we print. */
        static struct sh_dir_entry dent_buf[129];
        /* FIXED (v4.14.0): P0-3 — tab completion is a VFS directory read on
         * the shell task; do it with the session's credentials so it cannot
         * list a directory the guest has no read permission for. */
        struct sh_cred_saved saved;
        sh_cred_enter_session(&saved);
        int total = sh_dir_entries(absdir, dent_buf, 129);
        sh_cred_restore_session(&saved);
        if (total < 0) return;
        int truncated = (total > 128);
        if (truncated) total = 128;
        int fcount = 0;
        for (int i = 0; i < total; i++) {
            if (strncmp(dent_buf[i].name, base, blen) == 0) {
                if (fcount != i) dent_buf[fcount] = dent_buf[i];
                fcount++;
            }
        }

        if (fcount == 0) return;
        if (fcount == 1) {
            char completed[256];
            size_t j = 0;
            for (; j < word_start && j < sizeof(completed) - 1; j++)
                completed[j] = line[j];
            /* Keep the directory part exactly as typed. */
            for (size_t k = 0; k < plen - blen && j < sizeof(completed) - 1;
                 k++, j++)
                completed[j] = word[k];
            for (size_t k = 0; dent_buf[0].name[k] &&
                               j < sizeof(completed) - 1; k++, j++)
                completed[j] = dent_buf[0].name[k];
            if (dent_buf[0].type == 2 /* EXT2_FT_DIR */) {
                if (j < sizeof(completed) - 1) completed[j++] = '/';
            } else {
                if (j < sizeof(completed) - 1) completed[j++] = ' ';
            }
            completed[j] = '\0';
            console_replace_line(completed);
            return;
        }

        /* Show all matching filenames */
        console_putc('\n');
        for (int i = 0; i < fcount; i++) {
            console_write_ansi(SHELL_FILE_COLOR);
            console_write("  ");
            console_write(dent_buf[i].name);
            console_write_ansi(SGR_RESET);
            console_write("  ");
        }
        console_putc('\n');
        if (truncated) {
            console_write_ansi(CLR_MUTED);
            console_write("  (more than 128 matches; refine the prefix)\n");
            console_write_ansi(SGR_RESET);
        }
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
    console_write(sh_session_user);
    console_write_ansi(SHELL_PROMPT_AT);
    console_write("@");
    console_write_ansi(SHELL_PROMPT_HOST);
    console_write(PROMPT_HOST);
    console_write_ansi(SHELL_PROMPT_PATH);
    console_write(":");
    console_write(sh_cwd());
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
    console_write("    date    - Show current date/time (date -u for UTC)\n");
    console_write("    free    - Display memory usage\n");
    console_write("    df      - Display disk space usage\n");
    console_write("    clear   - Clear screen\n");
    console_write("    lock    - Lock screen (root only)\n");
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
    console_write("    ping6   - Send ICMPv6 Echo Request (IPv6, e.g. ping6 ::1)\n");

    console_draw_box_bottom_double();
}

static void do_echo(const char *args) {
    if (args && *args) { console_write(args); console_putc('\n'); }
}

static void do_ls(const char *args) {
    while (args && *args == ' ') args++;

    char path[256];
    if (args && *args) {
        if (sh_abs_path(args, path, sizeof(path)) != 0) {
            console_error_with_hint("ls: path too long", args);
            return;
        }
    } else if (sh_abs_path(sh_cwd(), path, sizeof(path)) != 0) {
        console_error_with_hint("ls: cannot resolve cwd", sh_cwd());
        return;
    }

    /* FIXED (v4.11.0): AUDIT-P1-42 — no borrowed dentry here any more.  The
     * enumeration below opens the directory and holds its inode reference for
     * the whole read; "not a directory" is detected there (OPENFAIL). */

    /*
     * FIXED (v4.7.0): enumerate through the filesystem's directory stream
     * instead of the dentry cache.
     *
     * The old implementation walked dir->child, which only contains names
     * that some earlier vfs_lookup() happened to materialise.  Every file
     * embedded at boot through ramfs_add_file_data() (shell, syscall_test,
     * cat, echo, ls, dynhello, libdyn.so, ld.so) therefore did not appear
     * in `ls /` at all — while `exec /syscall_test` worked, because exec
     * performs a lookup on demand.  The count and the listing shared the
     * same filter, so even "N entries" was wrong.
     *
     * Reading the directory returns the same ext2_dir_entry records that
     * getdents64() hands to userspace (ramfs and ext2 both render this
     * layout), so the kernel shell and /bin/ls now agree.
     */
    #define LS_MAX_ENTRIES 96
    #define LS_NAME_MAX    64
    static struct sh_dir_entry ls_ents[LS_MAX_ENTRIES];
    static char names[LS_MAX_ENTRIES][LS_NAME_MAX];
    int total = sh_dir_entries(path, ls_ents, LS_MAX_ENTRIES);
    if (total < 0) {
        console_error_with_hint("ls: not a directory", path);
        return;
    }
    int count = total;
    for (int i = 0; i < count; i++) {
        int ci = 0;
        while (ls_ents[i].name[ci] && ci < LS_NAME_MAX - 1) {
            names[i][ci] = ls_ents[i].name[ci];
            ci++;
        }
        names[i][ci] = '\0';
    }

    console_write_ansi(CLR_MUTED);
    console_write("  ");
    print_int(count);
    console_write(" entries in ");
    console_write(path);
    console_write_ansi(SGR_RESET);
    console_putc('\n');

    console_write_ansi(CLR_MUTED);
    console_write("  Name                    Type       Size\n");
    console_write_ansi(SGR_RESET);
    console_draw_hr(SEP_DOT);

    for (int i = 0; i < count; i++) {
        char full[320];
        int p = 0;
        while (path[p] && p < (int)sizeof(full) - 2) { full[p] = path[p]; p++; }
        if (p > 0 && full[p - 1] != '/') full[p++] = '/';
        int k = 0;
        while (names[i][k] && p < (int)sizeof(full) - 1) full[p++] = names[i][k++];
        full[p] = '\0';

        /* FIXED (v4.11.0): AUDIT-P1-42 — hold an explicit inode reference
         * across the entire row (several console writes can block on the
         * console lock); a borrowed vfs_lookup() inode may be evicted on SMP
         * with an on-disk root, and the console I/O makes that window long. */
        struct inode *ino = vfs_lookup_ref(full);

        console_write("  ");
        if (ino && ino->is_dir) console_write_ansi(SHELL_DIR_COLOR);
        else console_write_ansi(SHELL_FILE_COLOR);
        console_write(names[i]);
        if (ino && ino->is_dir) console_write("/");
        console_write_ansi(SGR_RESET);

        int nlen = k + ((ino && ino->is_dir) ? 1 : 0);
        for (int j = nlen; j < 24; ++j) console_putc(' ');

        console_write_ansi(CLR_INFO);
        console_write(!ino ? "?   " : (ino->is_dir ? "DIR " : "FILE"));
        console_write_ansi(SGR_RESET);

        console_write("     ");
        if (ino && !ino->is_dir && ino->size > 0) {
            size_t fsize = ino->size;
            if (fsize < 1024) {
                print_int((int)fsize);
                console_write(" B");
            } else {
                print_int((int)(fsize / 1024));
                console_write(" KB");
            }
        } else {
            console_write_ansi(CLR_MUTED);
            console_write(!ino ? "   ?" : (ino->is_dir ? "   -" : "   ?"));
            console_write_ansi(SGR_RESET);
        }
        console_putc('\n');
        if (ino) vfs_iput(ino);   /* FIXED (v4.11.0): AUDIT-P1-42 */
    }
}

static void do_cat(const char *path) {
    /* FIXED (v4.6.0): RPT-S14.4 - resolve the operand against the cwd and,
     * with no operand, read fd 0 (this is what makes `cat /f | ...` and
     * `cat < file` meaningful for the built-in). */
    if (!path || !*path) {
        char sbuf[128];
        long n;
        while ((n = sh_fd_read(0, sbuf, sizeof(sbuf))) > 0) {
            if (sh_fd_write(1, sbuf, (size_t)n) < 0) break;
        }
        return;
    }
    char rpath[256];
    if (sh_abs_path(path, rpath, sizeof(rpath)) != 0) {
        console_error_with_hint("cat: path too long", path);
        return;
    }
    path = rpath;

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
    /*
     * FIXED (v4.7.3): /proc/filesystems is no longer special-cased here.
     *
     * The shell printed its own three-line list and never consulted procfs,
     * so the file disagreed with the kernel's real filesystem set (and with
     * procfs's own renderer).  Falling through to the VFS path means there
     * is exactly one source of truth (audit B-07).
     */

    /* Handle /proc/cmdline */
    if (strcmp(path, "/proc/cmdline") == 0) {
        console_write_ansi(CLR_INFO);
        console_write("auroraos console=tty0 root=/dev/ram0 quiet\n");
        console_write_ansi(SGR_RESET);
        return;
    }

    /* Handle /proc/kmsg (CoolPotOS-inspired) */
    if (strcmp(path, "/proc/kmsg") == 0) {
        /* FIXED (v4.14.0): P0-3 — /proc/kmsg is mode 0400 in procfs (audit
         * P2-20).  This built-in shortcut reads the log ring directly,
         * bypassing vfs_open()'s DAC check, so a guest could still read the
         * kernel log.  The command runs with the session identity on
         * current: only euid 0 (root session) may use the shortcut. */
        if (!current || current->euid != 0) {
            console_error_with_hint("cat: /proc/kmsg: permission denied", "root only");
            return;
        }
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

/* ================================================================
 * Program execution helpers
 * ================================================================ */

/*
 * FIXED (v4.5.2): R-03 — resolve a user-typed program path against the
 * shell's current working directory.
 *
 * vfs_lookup() only accepts ABSOLUTE paths (it returns NULL for anything
 * whose first byte is not '/'), so the documented `exec hello` form could
 * never find /hello: exec_elf() bailed out with -1 and the shell printed
 * the useless "exec failed / Unknown error" (t_errno is 0 on that path),
 * even though the very same binary auto-execs fine at boot from fs.c
 * using the absolute path "/hello".
 *
 * Accepts absolute paths unchanged, prefixes the cwd for relative ones
 * ("/binary" when cwd is "/").  Returns `out`, or NULL when unusable.
 */
static const char *shell_resolve_path(const char *in, char *out, size_t outlen) {
    if (!in || !out || outlen < 2) return NULL;
    while (*in == ' ') in++;                 /* tolerate stray leading blanks */
    if (!*in) return NULL;

    size_t n = 0;
    if (in[0] != '/') {                      /* relative: prefix the cwd */
        const char *cwd = (current && current->cwd[0]) ? current->cwd : "/";
        if (cwd[0] != '/') {                 /* defensive: cwd is absolute */
            if (n < outlen - 1) out[n++] = '/';
        }
        for (size_t i = 0; cwd[i] && n < outlen - 1; i++) out[n++] = cwd[i];
        if (n > 0 && out[n - 1] != '/' && n < outlen - 1) out[n++] = '/';
    }
    for (size_t i = 0; in[i] && n < outlen - 1; i++) out[n++] = in[i];
    while (n > 0 && out[n - 1] == ' ') n--;  /* `exec hello ` — trailing blank */
    out[n] = '\0';
    return (n > 0) ? out : NULL;
}

/*
 * Does `path` exist and open for reading?  Uses vfs_open/vfs_close rather
 * than vfs_lookup() because vfs_lookup() hands back a REFERENCED inode
 * that the caller must release with vfs_iput(); open/close keeps the inode
 * refcount balanced for what is only a probe.
 */
static int shell_program_exists(const char *path) {
    struct file *f = vfs_open(path, 0);
    if (!f) return 0;
    vfs_close(f);
    return 1;
}

/*
 * FIXED (v4.5.2): R-03 — run an ELF program from the kernel shell.
 *
 * `what` is the path as typed by the user (absolute or relative); it is
 * resolved against the cwd and the child is waited for (foreground job
 * semantics, see v4.5.1 P0-USHELL).  Returns 0 when the program was
 * started, -1 otherwise.  Failures are diagnosed accurately instead of
 * always blaming t_errno (which is 0 here and printed "Unknown error").
 */
static int shell_run_program(const char *what) {
    if (!what || !*what) return -1;

    /* FIXED (v4.6.0): RPT-S14.4/S14.3 - the old code treated the entire
     * argument string as a file name (`exec hello world` looked for a file
     * called "hello world") and then called exec_elf(), which only carries
     * argv[0] anyway.  Parse a real argument vector and use the argv-capable
     * spawn path (static ELFs get the full argv; dynamically linked ones
     * still use the kernel's PT_INTERP path, whose public API carries no
     * argv - see FIX-userspace.md). */
    char work[256];
    snprintf(work, sizeof(work), "%s", what);
    char *argv[SH_MAX_ARGS + 1];
    int argc = 0;
    char *p = work;
    while (*p && argc < SH_MAX_ARGS) {
        while (*p == ' ') p++;
        if (!*p) break;
        argv[argc++] = p;
        while (*p && *p != ' ') p++;
        if (*p) *p++ = '\0';
    }
    argv[argc] = NULL;
    if (argc == 0) {
        console_error_with_hint("exec: invalid path", "Usage: exec <program>");
        return -1;
    }

    char path[256];
    if (!shell_resolve_path(argv[0], path, sizeof(path))) {
        console_error_with_hint("exec: invalid path", "Usage: exec <program>");
        return -1;
    }
    argv[0] = path;

    console_write_ansi(CLR_MUTED);
    console_write("Loading ");
    console_write(path);
    console_write("...");
    console_write_ansi(SGR_RESET);
    console_putc('\n');

    if (!shell_program_exists(path)) {
        if (sh_perm_denied())
            console_error_with_hint("exec: permission denied", path);
        else
            console_error_with_hint("exec: no such program",
                "Type 'ls /' to list the embedded programs (hello, shell, ...)");
        return -1;
    }

    int pid = -1;
    if (sh_spawn(path, argv, NULL, NULL, 0, 0, &pid) != 0)
        return -1;
    console_write_ansi(SHELL_CMD_OK);
    console_write("Program PID ");
    print_int(pid);
    console_write(" exited (foreground)\n");
    console_write_ansi(SGR_RESET);
    return 0;
}

static void do_exec(const char *path) {
    if (!path || !*path) {
        console_error_with_hint("exec: missing path", "Usage: exec <program>");
        return;
    }
    shell_run_program(path);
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

        /* FIXED (v4.5.2): R-03 — real process names.  create_task()
         * zero-fills task->name and the boot path only names the idle and
         * init tasks, so every task launched or created afterwards used to
         * render as "-".  Tasks now get names where they are created
         * (shell_main() names the shell, exec_elf() names the program);
         * for any task still unnamed, report its real class instead of a
         * bare "-": kernel tasks created by create_task() run on the kernel
         * page tables, user tasks created from an ELF image do not. */
        const char *nm = t->name;
        if (!nm[0]) nm = (t->cr3 == get_kernel_cr3()) ? "kthread" : "user";

        const char *mark = (t == current) ? "*" : " ";
        const char *vals[] = {mark, pid_str, state_str, nm};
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

/* Strict positive decimal parser for command arguments. */
static int sh_parse_uint(const char *s, int *out) {
    while (*s == ' ') s++;
    if (*s < '0' || *s > '9') return -1;
    unsigned long v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (unsigned long)(*s - '0');
        if (v > 0x7FFFFFFFUL) return -1;
        s++;
    }
    while (*s == ' ') s++;
    if (*s != '\0') return -1;
    *out = (int)v;
    return 0;
}

static void do_kill(const char *args) {
    if (!args || !*args) {
        console_error_with_hint("kill: missing arguments", "Usage: kill <pid> [signal]");
        return;
    }
    /* FIXED (v4.6.0): RPT-S14.4 - atoi() turned `kill abc` into kill(0,...),
     * which signals the whole process group (and can hit the idle task).
     * Require a positive numeric pid and a numeric signal; never send to
     * pid <= 0. */
    int pid = 0;
    const char *p = args;
    while (*p == ' ') p++;
    const char *end = p;
    while (*end >= '0' && *end <= '9') end++;
    char pidbuf[16];
    size_t plen = (size_t)(end - p);
    if (plen == 0 || plen >= sizeof(pidbuf)) {
        console_error_with_hint("kill: invalid pid", "Usage: kill <pid> [signal]");
        return;
    }
    for (size_t i = 0; i < plen; i++) pidbuf[i] = p[i];
    pidbuf[plen] = '\0';
    if (sh_parse_uint(pidbuf, &pid) != 0 || pid <= 0) {
        console_error_with_hint("kill: invalid pid", "PID must be a positive decimal number");
        return;
    }

    int sig = SIGTERM;
    while (*end == ' ') end++;
    if (*end) {
        if (sh_parse_uint(end, &sig) != 0 || sig < 1 || sig >= NSIG) {
            console_error_with_hint("kill: invalid signal", "Signal must be 1..NSIG-1");
            return;
        }
    }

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
    if (!args) args = "";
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
    /* FIXED (v4.7.3): a hard-coded date that disagreed with `uname -a`
     * (which prints BUILD_DATE).  One source of truth (audit D-04). */
    console_draw_dash_row("Build", BUILD_DATE);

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
        /* FIXED (v4.7.0): the scheduler is vruntime/RB-tree based; the label
         * still said "Round Robin" (the report flagged the mismatch). */
        console_draw_dash_row("Scheduler", "CFS (vruntime RB-tree)");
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
    if (!args) args = "";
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
    if (!args) args = "";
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
 *
 * FIXED (v4.12.0): §6.D D10 — the lock screen released on ANY keypress: it
 * was a screen saver with a "locked" label, not a lock.  Unlocking now
 * requires a passphrase, read with echo masked so the typed text is not
 * displayed (console_set_echo_mask), and a wrong entry keeps the screen
 * locked.  `lock` with no argument asks for the literal word "unlock"
 * (`lock <word>` picks a different one for the session).
 *
 * Scope, stated honestly: this is a console lock against a casual passer-by.
 * It is not an authentication boundary — the shell already runs as the
 * logged-in user, there is no password database to check against, and a reboot
 * clears it.  LIMITATIONS.md records that explicitly rather than implying
 * more.
 *
 * FIXED (v4.14.0): P2-20 — the dispatch entry for `lock` is root_only, so a
 * guest session is refused with "permission denied (root only)" and cannot
 * leave the next root user locked behind a passphrase of its choosing.
 * ================================================================ */
static void do_lock(const char *secret) {
    char time_str[16];
    char date_str[48];

    const char *expected = (secret && *secret) ? secret : "unlock";

    if (rtc_format_time(time_str, sizeof(time_str)) == 0 &&
        rtc_format_date(date_str, sizeof(date_str)) == 0) {
        console_draw_lock_screen(time_str, date_str);
    } else {
        console_draw_lock_screen("--:--", "RTC unavailable");
    }

    for (;;) {
        char line[256];

        /* Prompt without echoing what is typed. */
        console_write_ansi(SGR_RESET);
        console_write("\nPassphrase: ");
        console_set_echo_mask(1);
        int len = console_getline(line, sizeof(line));
        console_set_echo_mask(0);
        if (len < 0) len = 0;

        if (len > 0 && strcmp(line, expected) == 0) break;

        if (len > 0) {
            console_draw_notification("error", "Wrong passphrase");
        } else {
            /* No complete line yet: yield and poll again (non-blocking). */
            yield();
        }
        /* Redraw the lock face so a failed attempt leaves no trace of the
         * prompt geometry on screen. */
        if (rtc_format_time(time_str, sizeof(time_str)) == 0 &&
            rtc_format_date(date_str, sizeof(date_str)) == 0) {
            console_draw_lock_screen(time_str, date_str);
        } else {
            console_draw_lock_screen("--:--", "RTC unavailable");
        }
    }

    /* After unlock, return to shell */
    console_clear();
    console_draw_notification("info", "Screen unlocked");
}

/* ================================================================
 * Module management command (§Mod)
 * ================================================================ */
static void do_mod(const char *args) {
    if (!args) args = "";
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
    if (!args) args = "";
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
    char pw[72];

    /*
     * FIXED (v4.7.0): the login screen used to accept any username equal to
     * "root" or "guest" and never asked for a password — there was no
     * authentication at all (audit M-3).  "root" now requires a password;
     * "guest" stays password-less (documented, and it is the account the
     * automated smoke tests use).  The password itself is never stored:
     * only SHA-256("AuroraOS-login-v1:" + password) is compiled in, using
     * the kernel's own SHA-256 (module_sign.c).  The default root password
     * is documented in README.md ("aurora"); change it by replacing the
     * hash below.  Input is masked by the console line editor.
     */
    extern void aurora_sha256(const void *data, size_t len, uint8_t out[32]);
    extern void console_set_echo_mask(int on);
    static const char root_pw_hash[65] =
        "e788f2d17ed69fa128a222f1138800a9202348b2a82011b91c28891baa9f88f5";

    /* Read the wall clock for the banner.
     * FIXED (1.0): LOGIN-TZ — render in the system timezone (/etc/localtime)
     * so the banner and the shell's `date` agree; the old code printed the raw
     * RTC (UTC) here while `date` printed local time. */
    char time_str[16];
    char date_str[48];

    extern int tz_login_strings(char *time_out, size_t time_size,
                                char *date_out, size_t date_size);
    if (tz_login_strings(time_str, sizeof(time_str),
                         date_str, sizeof(date_str)) != 0) {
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
        if (len > 0 && (strcmp(line, "root") == 0 || strcmp(line, "guest") == 0)) {
            if (strcmp(line, "guest") == 0) break;
            int ok = 0;
            for (int attempt = 0; attempt < 3 && !ok; attempt++) {
                console_write("\n  Password: ");
                console_set_echo_mask(1);
                int n = 0;
                while (n == 0) {
                    n = console_getline(pw, sizeof(pw));
                    if (n == 0) yield();
                }
                console_set_echo_mask(0);
                console_putc('\n');

                char salted[96];
                static const char salt[] = "AuroraOS-login-v1:";
                size_t sl = sizeof(salt) - 1;
                size_t pl = strlen(pw);
                if (pl > sizeof(salted) - sl - 1) pl = sizeof(salted) - sl - 1;
                memcpy(salted, salt, sl);
                memcpy(salted + sl, pw, pl);
                salted[sl + pl] = '\0';

                uint8_t digest[32];
                aurora_sha256(salted, sl + pl, digest);
                static const char hx[] = "0123456789abcdef";
                char hex[65];
                for (int i = 0; i < 32; i++) {
                    hex[i * 2]     = hx[digest[i] >> 4];
                    hex[i * 2 + 1] = hx[digest[i] & 0x0F];
                }
                hex[64] = '\0';
                if (sh_ct_equal(hex, root_pw_hash, 64)) ok = 1;
                else console_write("  Incorrect password\n");
                /* Do not leave the plaintext (or its salted copy) in RAM. */
                sh_wipe(salted, sizeof(salted));
                sh_wipe(pw, sizeof(pw));
            }
            if (ok) break;
            /* FIXED (v4.13.0): P3 #44 — slow down repeated failed root logins. */
            for (int _d = 0; _d < 200; _d++) yield();
            console_write("  Username: ");
            continue;
        }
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

    /* FIXED (v4.7.2): remember who logged in (see print_prompt/env). */
    {
        size_t n = 0;
        while (line[n] && n < sizeof(sh_session_user) - 1) {
            sh_session_user[n] = line[n];
            n++;
        }
        sh_session_user[n] = '\0';
    }
    /* FIXED (v4.14.0): P0-3 — both sessions get a usable /tmp scratch
     * directory.  Runs as root before any session credential switch;
     * best-effort, never blocks the login. */
    sh_prepare_tmp_dir();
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
    /*
     * S7: `date` prints LOCAL time from /etc/localtime with an abbreviation
     * and UTC-offset marker; `date -u` prints the same instant in UTC marked
     * "UTC".  Both are rendered from the kernel's UTC wall clock
     * (rtc_get_timeval(), fed by UEFI GetTime or the CMOS RTC) through the
     * self-written TZ layer (kernel/tz.c).
     */
    int use_utc = 0;
    if (args) {
        while (*args == ' ') args++;
        if (*args) {
            if (strcmp(args, "-u") == 0 || strcmp(args, "--utc") == 0) {
                use_utc = 1;
            } else if (strcmp(args, "-h") == 0 || strcmp(args, "--help") == 0) {
                console_write("Usage: date [-u]   (-u = UTC)\n");
                return;
            } else {
                console_error_with_hint("date", "Usage: date [-u]   (-u = UTC)");
                return;
            }
        }
    }

    uint64_t sec = 0, usec = 0;
    rtc_get_timeval(&sec, &usec);

    char buf[96];
    if (tz_format_epoch(sec, use_utc, buf, sizeof(buf)) == 0) {
        console_write_ansi(SHELL_CMD_OK);
        console_write(buf);
        console_write_ansi(SGR_RESET);
        console_putc('\n');
    } else {
        console_write_ansi(SHELL_CMD_WARN);
        console_write("date: cannot format the clock\n");
        console_write_ansi(SGR_RESET);
    }
}

static void do_touch_cmd(const char *args) {
    if (!args) args = "";
    while (*args == ' ') args++;
    if (!*args) {
        console_error_with_hint("touch", "Usage: touch <filename>");
        return;
    }
    /* FIXED (v4.6.0): RPT-S14.4 - ramfs_add_file() only attaches the
     * basename at the root and fails on an existing name.  Resolve the path
     * and create it through the VFS (touch must not truncate). */
    char abs[256];
    if (sh_abs_path(args, abs, sizeof(abs)) != 0 ||
        sh_touch_path(abs) != 0) {
        if (sh_perm_denied())
            console_error_with_hint("touch: permission denied", abs);
        else
            console_error_with_hint("touch: cannot create", args);
        return;
    }
    console_write_ansi(SHELL_CMD_OK);
    console_write("Created: ");
    console_write(abs);
    console_write_ansi(SGR_RESET);
    console_putc('\n');
}

static void do_rm_cmd(const char *args) {
    if (!args) args = "";
    while (*args == ' ') args++;
    if (!*args) {
        console_error_with_hint("rm", "Usage: rm <filename>");
        return;
    }
    char abs[256];
    if (sh_abs_path(args, abs, sizeof(abs)) != 0 ||
        vfs_unlink(abs) != 0) {
        if (sh_perm_denied())
            console_error_with_hint("rm: permission denied", abs);
        else
            console_error_with_hint("rm: cannot remove", args);
        return;
    }
    console_write_ansi(SHELL_CMD_OK);
    console_write("Removed: ");
    console_write(abs);
    console_write_ansi(SGR_RESET);
    console_putc('\n');
}

/* Fetch one whitespace-delimited token from *pp into out[]. */
static int sh_next_token(const char **pp, char *out, size_t cap) {
    const char *p = *pp;
    while (*p == ' ') p++;
    if (!*p) return -1;
    size_t n = 0;
    while (*p && *p != ' ' && n < cap - 1) out[n++] = *p++;
    out[n] = '\0';
    if (*p && *p != ' ') return -1;   /* token would be truncated */
    while (*p && *p != ' ') p++;
    *pp = p;
    return 0;
}

static void do_cp_cmd(const char *args) {
    char src[256], dst[256];
    const char *p = args;
    if (sh_next_token(&p, src, sizeof(src)) != 0 ||
        sh_next_token(&p, dst, sizeof(dst)) != 0) {
        console_error_with_hint("cp", "Usage: cp <source> <dest>");
        return;
    }

    char asrc[256], adst[256];
    if (sh_abs_path(src, asrc, sizeof(asrc)) != 0 ||
        sh_abs_path(dst, adst, sizeof(adst)) != 0) {
        console_error_with_hint("cp: path too long", src);
        return;
    }

    struct file *fsrc = vfs_open(asrc, 0);
    if (!fsrc) {
        if (sh_perm_denied())
            console_error_with_hint("cp: permission denied", asrc);
        else
            console_error_with_hint("cp: source not found", asrc);
        return;
    }
    /* FIXED (v4.6.0): RPT-S14.4 - the old code opened the destination
     * read-only and never truncated an existing file, and created missing
     * files with ramfs_add_file() (basename-only). */
    struct file *fdst = sh_open_output(adst, 0);
    if (!fdst) {
        vfs_close(fsrc);
        if (sh_perm_denied())
            console_error_with_hint("cp: permission denied", adst);
        else
            console_error_with_hint("cp: cannot create destination", adst);
        return;
    }

    char buf[1024];
    ssize_t total_copied = 0;
    ssize_t r;
    while ((r = vfs_read(fsrc, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < r) {
            ssize_t w = vfs_write(fdst, buf + off, (size_t)(r - off));
            if (w <= 0) {
                console_error_with_hint("cp: write failed", adst);
                vfs_close(fsrc);
                vfs_close(fdst);
                return;
            }
            off += w;
            total_copied += w;
        }
    }
    int read_err = (r < 0);
    vfs_close(fsrc);
    vfs_close(fdst);

    if (read_err) {
        console_error_with_hint("cp: read error", asrc);
        return;
    }

    console_write_ansi(SHELL_CMD_OK);
    console_write("Copied ");
    print_uint64((uint64_t)total_copied);
    console_write(" bytes to ");
    console_write(adst);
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
    /*
     * FIXED (v4.5.2): R-03 — this command printed the literal "AuroraOS "
     * and then, without the -a flag, another "AuroraOS": the malformed
     * "AuroraOS AuroraOS" with no version.  It now reports the same
     * fields as the SYS_UNAME syscall (kernel/syscall.c sys_uname()) from
     * the single version.h source of truth.
     *
     *   uname        -> AuroraOS 4.5.1 x86_64
     *   uname -a     -> AuroraOS aurora 4.5.1 #1 SMP <build date> x86_64
     *   uname -r/-m/-n/-s -> the single requested field
     */
    int show_all = 0, show_release = 0, show_machine = 0, show_nodename = 0;

    for (const char *p = args; p && *p; p++) {
        if (*p != '-') continue;
        for (p++; *p && *p != ' '; p++) {
            switch (*p) {
                case 'a': show_all      = 1; break;
                case 'r': show_release  = 1; break;
                case 'm': show_machine  = 1; break;
                case 'n': show_nodename = 1; break;
                case 's': break;              /* sysname — printed by default */
                default:  break;
            }
        }
        if (!*p) break;
    }

    char release[24];
    snprintf(release, sizeof(release), "%d.%d.%d",
             AURORAOS_MAJOR, AURORAOS_MINOR, AURORAOS_PATCH);

    console_write_ansi(CLR_INFO);
    if (show_all) {
        console_write("AuroraOS aurora ");
        console_write(release);
        console_write(" #1 SMP " BUILD_DATE " x86_64");
    } else if (show_release) {
        console_write(release);
    } else if (show_machine) {
        console_write("x86_64");
    } else if (show_nodename) {
        console_write("aurora");
    } else {
        /* Default: well-formed and versioned (POSIX prints the sysname
         * only, but the audit rightly flagged a version-less string). */
        console_write("AuroraOS ");
        console_write(release);
        console_write(" x86_64");
    }
    console_write_ansi(SGR_RESET);
    console_putc('\n');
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
        env_set("USER", sh_session_user);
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
    if (!args) args = "";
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

    /*
     * FIXED (v4.7.0): look for the program on disk.  The embedded binaries
     * live in the root directory, so searching only /bin and /usr/bin (or
     * not searching at all) reported every real program as "not found"
     * while `exec /syscall_test` happily ran it.  Search the PATH
     * directories *and* "/" — the layout this image actually uses.
     */
    {
        static const char *dirs[] = { "/bin/", "/usr/bin/", "/" };
        for (unsigned k = 0; k < sizeof(dirs) / sizeof(dirs[0]); k++) {
            char full[160];
            int p = 0;
            const char *d = dirs[k];
            while (*d && p < (int)sizeof(full) - 1) full[p++] = *d++;
            const char *a = args;
            while (*a && p < (int)sizeof(full) - 1) full[p++] = *a++;
            full[p] = '\0';

            struct inode *de = vfs_lookup_ref(full);
            int is_file = (de && !de->is_dir);
            if (de) vfs_iput(de);
            if (is_file) {
                console_write_ansi(CLR_SUCCESS);
                console_write(args);
                console_write(": ");
                console_write(full);
                console_write("\n");
                console_write_ansi(SGR_RESET);
                return;
            }
        }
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
    if (!args) args = "";
    while (*args == ' ') args++;
    if (!current) return;

    /* FIXED (v4.6.0): RPT-S14.4 - cd used to accept ANY string (nonexistent
     * directories, non-directories, ".", "./..", "a/../b") and merely
     * concatenated it onto the cwd.  Canonicalise the path (`.`/`..`
     * included), require a resolvable directory, and only then commit. */
    const char *target = (*args) ? args : "/";
    char abs[256];
    if (sh_abs_path(target, abs, sizeof(abs)) != 0) {
        console_error_with_hint("cd: path too long", target);
        return;
    }
    /* FIXED (v4.11.0): AUDIT-P1-42 — reference the inode for the check only;
     * nothing dereferences it afterwards. */
    struct inode *ino = vfs_lookup_ref(abs);
    int is_dir = (ino && ino->is_dir);
    if (ino) vfs_iput(ino);
    if (!is_dir) {
        console_error_with_hint("cd: no such directory", abs);
        return;
    }
    size_t n = 0;
    for (; abs[n] && n < sizeof(current->cwd) - 1; n++)
        current->cwd[n] = abs[n];
    current->cwd[n] = '\0';
}

/* ================================================================
 * mkdir: Create a directory
 * ================================================================ */
static void do_mkdir(const char *args) {
    if (!args) args = "";
    while (*args == ' ') args++;
    if (!args || !*args) {
        console_error_with_hint("mkdir: missing operand", "Usage: mkdir <directory>");
        return;
    }

    /* FIXED (v4.3.7): BUG-2F — Use vfs_mkdir() instead of manually creating
     * dentries and inodes.  The previous code bypassed the VFS layer entirely,
     * creating orphaned dentries that weren't registered in the inode cache
     * or LRU list, and weren't visible to the filesystem's lookup operations.
     * FIXED (v4.6.0): RPT-S14.4 - resolve relative paths against the cwd. */
    char abs[256];
    if (sh_abs_path(args, abs, sizeof(abs)) != 0 ||
        vfs_mkdir(abs) != 0) {
        if (sh_perm_denied())
            console_error_with_hint("mkdir: permission denied", abs);
        else
            console_error_with_hint("mkdir: cannot create", args);
        return;
    }
    console_write_ansi(SHELL_CMD_OK);
    console_write("Created directory: ");
    console_write(abs);
    console_write_ansi(SGR_RESET);
    console_putc('\n');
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
    while (args && *args == ' ') args++;

    char abs[256];
    const char *label = "<stdin>";
    struct file *f = NULL;
    if (args && *args) {
        if (sh_abs_path(args, abs, sizeof(abs)) != 0) {
            console_error_with_hint("wc: path too long", args);
            return;
        }
        f = vfs_open(abs, 0);
        if (!f) {
            console_error_with_hint("wc: cannot open", abs);
            return;
        }
        label = abs;
    }

    char buf[256];
    ssize_t r;
    int lines = 0, words = 0, chars = 0;
    int in_word = 0;

    while ((r = sh_input_read(f, buf, sizeof(buf))) > 0) {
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
    if (f) vfs_close(f);

    console_write_ansi(CLR_INFO);
    console_write("  ");
    print_int(lines);
    console_write("  ");
    print_int(words);
    console_write("  ");
    print_int(chars);
    console_write("  ");
    console_write(label);
    console_write_ansi(SGR_RESET);
    console_putc('\n');
}

/* ================================================================
 * head: Display first N lines of a file
 * ================================================================ */
/*
 * FIXED (v4.7.3): shared count-option parser for head/tail.
 *
 * Only "-n N" was accepted, so the traditional "head -5 file" shorthand (and
 * "ls / | head -20") treated "-5" as a file name: the shell prefixed it with
 * the cwd and printed "cannot open /-5" (audit B-05).  Accept -N, -nN and
 * -n N, and leave the pointer on the first non-option argument.
 */
static const char *sh_parse_count_opt(const char *args, int *nlines) {
    if (!args) return args;
    if (*args != '-') return args;

    const char *p = args + 1;
    if (*p == 'n' || *p == 'N') {
        p++;
        while (*p == ' ') p++;               /* "-n 5" as well as "-n5" */
    }
    if (*p < '0' || *p > '9') return args;    /* not a count option */

    int v = 0;
    while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; }
    while (*p == ' ') p++;
    *nlines = (v > 0) ? v : *nlines;
    return p;
}

static void do_head(const char *args) {
    while (*args == ' ') args++;

    int nlines = 10;  /* default: 10 lines */
    const char *filename = sh_parse_count_opt(args, &nlines);
    if (nlines <= 0) nlines = 10;

    char abs[256];
    struct file *f = NULL;
    if (filename && *filename) {
        if (sh_abs_path(filename, abs, sizeof(abs)) != 0) {
            console_error_with_hint("head: path too long", filename);
            return;
        }
        f = vfs_open(abs, 0);
        if (!f) {
            console_error_with_hint("head: cannot open", abs);
            return;
        }
    }

    char buf;
    ssize_t r;
    int lines = 0;
    console_write_ansi(CLR_INFO);
    while ((r = sh_input_read(f, &buf, 1)) > 0 && lines < nlines) {
        console_putc(buf);
        if (buf == '\n') lines++;
    }
    console_write_ansi(SGR_RESET);
    if (f) vfs_close(f);
}

/* ================================================================
 * tail: Display last N lines of a file
 * ================================================================ */
static void do_tail(const char *args) {
    while (*args == ' ') args++;

    int nlines = 10;  /* default: 10 lines */
    const char *filename = sh_parse_count_opt(args, &nlines);
    if (nlines <= 0) nlines = 10;

    char abs[256];
    struct file *f = NULL;
    if (filename && *filename) {
        if (sh_abs_path(filename, abs, sizeof(abs)) != 0) {
            console_error_with_hint("tail: path too long", filename);
            return;
        }
        f = vfs_open(abs, 0);
        if (!f) {
            console_error_with_hint("tail: cannot open", abs);
            return;
        }
    }

    /* Read the whole input (capped at 4 KiB) into memory. */
    char fbuf[4096];
    ssize_t total = 0;
    while (total < (ssize_t)sizeof(fbuf) - 1) {
        ssize_t r = sh_input_read(f, fbuf + total,
                                  (size_t)((ssize_t)sizeof(fbuf) - 1 - total));
        if (r <= 0) break;
        total += r;
    }
    if (f) vfs_close(f);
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
static void do_lock_cmd(const char *args)    { do_lock(args); }
static void do_ps_cmd(const char *args)      { (void)args; do_ps(); }
static void do_wait_cmd(const char *args)    { (void)args; do_wait(); }
static void do_mem_cmd(const char *args)     { (void)args; do_mem(); }
static void do_ls_cmd(const char *args)      { do_ls(args); }
static void do_history_cmd(const char *args) { (void)args; do_history(); }
static void do_perf_cmd(const char *args)    { do_perf(args); }
static void do_uname_cmd(const char *args)   { do_uname(args); }
static void do_free_cmd(const char *args)    { do_free(args); }
static void do_uptime_cmd(const char *args)  { do_uptime(args); }

/*
 * FIXED (v4.7.11): make the power path user-reachable.
 *
 * acpi_shutdown() and acpi_reboot() already prefer the firmware's
 * ResetSystem() when the EFI loader handed runtime services over and fall
 * back to ACPI S5 / the FADT reset register otherwise — but nothing in the
 * shipped image ever called them, so both were dead code (found while
 * verifying v4.7.9).  These two commands close that gap: "poweroff" and
 * "reboot" are what a user actually types.
 */
static void do_poweroff_cmd(const char *args) {
    (void)args;
    console_write("Powering off (firmware ResetSystem if available, else ACPI S5)...\n");
    if (acpi_shutdown() < 0) {
        console_write("poweroff: no usable shutdown method on this platform\n");
    }
}

static void do_reboot_cmd(const char *args) {
    (void)args;
    console_write("Rebooting (firmware ResetSystem if available, else FADT reset)...\n");
    acpi_reboot();
    console_write("reboot: no usable reset method on this platform\n");
}
static void do_env_cmd(const char *args)     { do_env(args); }
static void do_which_cmd(const char *args)   { do_which(args); }
static void do_pwd_cmd(const char *args)     { do_pwd(args); }
static void do_cd_cmd(const char *args)      { do_cd(args); }
static void do_mkdir_cmd(const char *args)   { do_mkdir(args); }

/* FIXED (v4.3.7): BUG-2H/3H — rmdir command using vfs_rmdir */
static void do_rmdir_cmd(const char *args) {
    if (!args) args = "";
    while (*args == ' ') args++;
    if (!args || !*args) {
        console_error_with_hint("rmdir", "Usage: rmdir <directory>");
        return;
    }
    char abs[256];
    if (sh_abs_path(args, abs, sizeof(abs)) != 0 ||
        vfs_rmdir(abs) != 0) {
        if (sh_perm_denied())
            console_error_with_hint("rmdir: permission denied", abs);
        else
            console_error_with_hint("rmdir: failed",
                                    "directory not empty, missing, or relative path escaped");
        return;
    }
    console_write_ansi(SHELL_CMD_OK);
    console_write("Removed directory: ");
    console_write(abs);
    console_write_ansi(SGR_RESET);
    console_putc('\n');
}

/* FIXED (v4.5.1): P2-PING — real ICMP echo request with reply detection.
 * Accepts a dotted-quad IPv4 address or a hostname (DNS).  Sends one
 * echo request, polls the network for up to ~2 s, and reports the
 * reply or a timeout. */
static int shell_parse_ipv4(const char *s, uint8_t ip[4]) {
    /* FIXED (v4.6.0): RPT-S14.4 - the old scanner accepted malformed
     * addresses ("1..2.3.4", "1.2.3.4." and empty octets) because it only
     * counted dots.  Require exactly four 1-3 digit octets in 0..255 with
     * no empty components and no trailing garbage. */
    if (!s || !ip) return -1;
    for (int i = 0; i < 4; i++) {
        int v = 0, nd = 0;
        while (*s >= '0' && *s <= '9') {
            v = v * 10 + (*s - '0');
            if (++nd > 3 || v > 255) return -1;
            s++;
        }
        if (nd == 0) return -1;
        ip[i] = (uint8_t)v;
        if (i < 3) {
            if (*s != '.') return -1;
            s++;
        }
    }
    return (*s == '\0') ? 0 : -1;
}

static void do_ping_cmd(const char *args) {
    if (!args) args = "";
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
        /*
         * FIXED (v4.7.6): use the byte-array DNS API.
         *
         * dns_resolve() packs the address big-endian (first octet in the most
         * significant byte) but this code unpacked it little-endian, so
         * `ping example.com` was sent to 243.147.66.172 instead of
         * 172.66.147.243 (audit v4.7.5 P1).  dns_query() returns the four
         * octets in wire order, which is what the ICMP path wants; http.c
         * already used it, so the two DNS APIs no longer disagree.
         */
        if (dns_query(host, ip) != 0 ||
            (ip[0] == 0 && ip[1] == 0 && ip[2] == 0 && ip[3] == 0)) {
            console_write_ansi(SHELL_CMD_ERROR);
            console_write("ping: cannot resolve host '");
            console_write(host);
            console_write("'\n");
            console_write_ansi(SGR_RESET);
            return;
        }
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

/* ================================================================
 * ping6 — ICMPv6 Echo over the IPv6 stack (1.0 backlog S3)
 *
 * The command is a thin front end over ipv6_ping(): the engine sends Echo
 * Requests through ipv6_send() and receives the replies through the real
 * local-delivery queue (ipv6_recv()).  For ::1 the reply is produced by the
 * same ipv6_input() path a wire packet would take.
 *
 * Output is deliberately stable and machine-readable (S8 doc-check greps
 * it): one "ping6: reply from <target> seq=<n> time=<n> ms" line per reply
 * and a final "ping6: <n> packets transmitted, <m> received" summary.
 * ================================================================ */
static void do_ping6_cmd(const char *args) {
    char target[64];
    int count = 4;

    target[0] = '\0';
    const char *p = args ? args : "";
    while (*p) {
        while (*p == ' ') p++;
        if (!*p) break;
        if (p[0] == '-' && p[1] == 'c') {
            p += 2;
            while (*p == ' ') p++;
            count = 0;
            while (*p >= '0' && *p <= '9') {
                count = count * 10 + (*p - '0');
                p++;
            }
            if (count < 1) count = 1;
            if (count > IPV6_PING_MAX) count = IPV6_PING_MAX;
            continue;
        }
        int i = 0;
        while (*p && *p != ' ' && i < (int)sizeof(target) - 1) {
            target[i++] = *p++;
        }
        target[i] = '\0';
    }
    if (target[0] == '\0') {
        target[0] = ':'; target[1] = ':'; target[2] = '1'; target[3] = '\0';
    }

    console_write_ansi(CLR_INFO);
    console_write("ping6: PING ");
    console_write(target);
    console_write(" count=");
    print_int(count);
    console_putc('\n');
    console_write_ansi(SGR_RESET);

    struct ipv6_ping_stats st;
    int replies = ipv6_ping(target, count, &st);
    if (replies < 0) {
        console_write_ansi(SHELL_CMD_ERROR);
        console_write("ping6: send failed (invalid IPv6 address or no IPv6 interface)\n");
        console_write_ansi(SGR_RESET);
        return;
    }

    for (int i = 0; i < st.transmitted && i < IPV6_PING_MAX; i++) {
        if (!st.got[i]) continue;
        console_write_ansi(SHELL_CMD_OK);
        console_write("ping6: reply from ");
        console_write(target);
        console_write(" seq=");
        console_write_itoa(i + 1);
        console_write(" time=");
        console_write_itoa((int)st.rtt_ms[i]);
        console_write(" ms\n");
        console_write_ansi(SGR_RESET);
    }

    console_write_ansi(replies > 0 ? CLR_INFO : SHELL_CMD_ERROR);
    console_write("ping6: ");
    console_write_itoa(st.transmitted);
    console_write(" packets transmitted, ");
    console_write_itoa(st.received);
    console_write(" received\n");
    console_write_ansi(SGR_RESET);
}

/* FIXED (v4.5.1): P1-GUI — launch the real DRM compositor.
 * S1 (1.0 backlog): the compositor now hosts TWO windows with distinct
 * titles and client colours.  That makes the click-to-raise/focus path
 * (drm_input_handle_mouse_button) directly observable: the second window
 * starts on top of the first, clicking either one focuses it and raises it. */
static struct drm_window *g_gui_window = NULL;
static struct drm_window *g_gui_window2 = NULL;

static void gui_demo_paint(struct drm_window *win, uint32_t bg) {
    void *fb = drm_window_get_fb(win);
    if (!fb) return;
    int pitch = win->width * 4;
    drm_fill_rect(fb, pitch, 0, 0, win->width, win->height, bg);
    /* One accent strip so the two windows are easy to tell apart on screen. */
    drm_fill_rect(fb, pitch, 0, 0, win->width, 6, bg ^ 0x00FFFFFF);
    drm_window_mark_dirty(win);
}

static void do_gui_cmd(const char *args) {
    (void)args;
    drm_compositor_init();
    if (!g_gui_window) {
        g_gui_window = drm_window_create(60, 60, 420, 300, "AuroraOS GUI");
        if (!g_gui_window) {
            console_write_ansi(SHELL_CMD_ERROR);
            console_write("gui: no GOP framebuffer available (headless boot)\n");
            console_write_ansi(SGR_RESET);
            return;
        }
        gui_demo_paint(g_gui_window, 0x002A4A6A);   /* blue client area */
        g_gui_window2 = drm_window_create(360, 200, 400, 260,
                                          "Second Window");
        if (g_gui_window2) {
            gui_demo_paint(g_gui_window2, 0x007A4A2A);  /* brown client area */
        }
    }
    drm_compositor_render();
    drm_compositor_swap();
    console_write_ansi(CLR_INFO);
    if (g_gui_window2) {
        console_write("gui: compositor active (2 windows) — move the PS/2 mouse, "
                      "click a window to raise/focus it\n");
    } else {
        console_write("gui: compositor active (1 window; second window "
                      "allocation failed)\n");
    }
    console_write_ansi(SGR_RESET);
}

/* FIXED (v4.3.7): BUG-3G — autotest: replay command history */
static int sh_first_word_eq(const char *cmd, const char *word) {
    while (*cmd == ' ') cmd++;
    size_t n = strlen(word);
    if (strncmp(cmd, word, n) != 0) return 0;
    return (cmd[n] == '\0' || cmd[n] == ' ');
}

static void do_autotest_cmd(const char *args) {
    (void)args;

    /* FIXED (v4.6.0): RPT-S14.4 - replaying the history that contains the
     * `autotest` command itself recursed without bound until the 16 KiB
     * kernel stack overflowed (kernel panic).  Three independent guards:
     * a re-entrancy flag, a snapshot of the history length, and skipping
     * every command that would recurse or terminate/wait for input. */
    static int in_autotest = 0;
    if (in_autotest) {
        console_error_with_hint("autotest: already running", NULL);
        return;
    }
    if (console_redirect_active()) {
        console_error_with_hint("autotest: output is redirected",
                                "Run autotest without > / >>");
        return;
    }
    if (history_count == 0) {
        console_error_with_hint("autotest: no commands in history", NULL);
        return;
    }

    int count = history_count;   /* snapshot: history must not grow during replay */

    console_write_ansi(CLR_INFO);
    console_write("autotest: replaying ");
    print_int(count);
    console_write(" history entries\n");
    console_write_ansi(SGR_RESET);

    in_autotest = 1;
    /* Replay from oldest to newest */
    for (int i = count - 1; i >= 0; i--) {
        const char *cmd = history_get(i);
        if (!cmd || !cmd[0]) continue;

        if (sh_first_word_eq(cmd, "autotest") ||
            sh_first_word_eq(cmd, "exit") ||
            sh_first_word_eq(cmd, "lock")) {
            console_write_ansi(CLR_MUTED);
            console_write("  [skip] ");
            console_write(cmd);
            console_write(" (would recurse/terminate)\n");
            console_write_ansi(SGR_RESET);
            continue;
        }

        console_write_ansi(CLR_MUTED);
        console_write("  [");
        print_int(count - i);
        console_write("/");
        print_int(count);
        console_write("] ");
        console_write(cmd);
        console_write_ansi(SGR_RESET);
        console_putc('\n');

        /* Execute through the real pipeline engine so redirection and
         * external programs are replayed faithfully. */
        run_pipeline(cmd);
    }
    in_autotest = 0;

    console_write_ansi(CLR_SUCCESS);
    console_write("autotest: complete\n");
    console_write_ansi(SGR_RESET);
}

/* ================================================================
 * M7: block-device write / read-back acceptance.
 *
 * `blktest [dev]` writes a deterministic 4 KiB pattern to two scratch
 * sectors (8..15 and the last 16 sectors), reads it back through the
 * driver and compares.  `blkverify [dev]` re-reads the same pattern after
 * a reboot, which is what proves the write actually reached the medium
 * (and not just a RAM buffer).  Default device: vdb.
 * ================================================================ */
/* shell output helper (the shell has no kprintf) */
#define BLK_MSG(...) do { \
    char _blk_buf[192]; \
    snprintf(_blk_buf, sizeof(_blk_buf), __VA_ARGS__); \
    console_write(_blk_buf); } while (0)

#define BLK_SCRATCH_SECTOR  8
#define BLK_SCRATCH_BYTES   4096

static void blk_fill_pattern(uint8_t *p, int n) {
    uint32_t s = 0x13572468u;
    for (int i = 0; i < n; i++) {
        s = s * 1664525u + 1013904223u;
        p[i] = (uint8_t)(s >> 24);
    }
}

static uint32_t blk_crc32(const uint8_t *p, int n) {
    uint32_t c = 0xFFFFFFFFu;
    for (int i = 0; i < n; i++) {
        c ^= p[i];
        for (int b = 0; b < 8; b++) {
            c = (c >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(c & 1)));
        }
    }
    return ~c;
}

static struct block_device *blk_pick(const char *args) {
    char name[32];
    int n = 0;
    while (args && *args == ' ') args++;
    /* FIXED (v4.15.1): P3-14 — the help text advertises `fsck /` for the
     * mounted root, but "/" was stripped to an empty name and fell through
     * to the default device.  Resolve it to the actual root bdev. */
    if (args && args[0] == '/' && (args[1] == '\0' || args[1] == ' ')) {
        extern struct block_device *fs_get_root_bdev(void);
        struct block_device *rb = fs_get_root_bdev();
        return rb;
    }
    /* Accept /dev/sd0 as well as sd0: the device node path is what a user
     * sees in `ls /dev`, and making them retype it bare is a paper cut. */
    if (args && args[0] == '/') {
        const char *p = args + 1;
        if (p[0] == 'd' && p[1] == 'e' && p[2] == 'v' && p[3] == '/') p += 4;
        args = p;
    }
    while (args && *args && *args != ' ' && n < (int)sizeof(name) - 1) {
        name[n++] = *args++;
    }
    name[n] = '\0';
    if (n == 0) {
        const char *def = "vdb";
        while (*def) name[n++] = *def++;
        name[n] = '\0';
    }
    return block_dev_find(name);
}

static void do_blktest_cmd(const char *args) {
    struct block_device *b = blk_pick(args);
    if (!b) {
        BLK_MSG("blktest: no such block device (try 'df')\n");
        return;
    }
    uint32_t bs = b->block_size ? b->block_size : 512;
    int cnt = (int)(BLK_SCRATCH_BYTES / bs);
    if (cnt < 1 || b->total_sectors < (uint64_t)(BLK_SCRATCH_SECTOR + cnt) * 2) {
        BLK_MSG("blktest: %s too small\n", b->name);
        return;
    }

    uint8_t *w = (uint8_t *)kmalloc(BLK_SCRATCH_BYTES);
    uint8_t *r = (uint8_t *)kmalloc(BLK_SCRATCH_BYTES);
    if (!w || !r) { if (w) kfree(w); if (r) kfree(r); BLK_MSG("blktest: ENOMEM\n"); return; }

    blk_fill_pattern(w, BLK_SCRATCH_BYTES);
    uint32_t want = blk_crc32(w, BLK_SCRATCH_BYTES);

    uint64_t tail = b->total_sectors > (uint64_t)cnt ? b->total_sectors - (uint64_t)cnt : 0;
    int ok = 1;
    const uint64_t spots[2] = { BLK_SCRATCH_SECTOR, tail };
    for (int k = 0; k < 2; k++) {
        if (block_dev_write(b, w, spots[k], cnt, BLK_SCRATCH_BYTES) != 0) {
            BLK_MSG("blktest: write failed at sector %llu\n", (unsigned long long)spots[k]);
            ok = 0; continue;
        }
        memset(r, 0, BLK_SCRATCH_BYTES);
        if (block_dev_read(b, r, spots[k], cnt, BLK_SCRATCH_BYTES) != 0) {
            BLK_MSG("blktest: read failed at sector %llu\n", (unsigned long long)spots[k]);
            ok = 0; continue;
        }
        uint32_t got = blk_crc32(r, BLK_SCRATCH_BYTES);
        if (got != want || memcmp(w, r, BLK_SCRATCH_BYTES) != 0) {
            BLK_MSG("blktest: MISMATCH at sector %llu (want %08x got %08x)\n",
                    (unsigned long long)spots[k], want, got);
            ok = 0;
        }
    }
    BLK_MSG("blktest: %s write+readback %s (%u bytes @ sector %d and %llu, crc=%08x)\n",
            b->name, ok ? "OK" : "FAILED", BLK_SCRATCH_BYTES,
            BLK_SCRATCH_SECTOR, (unsigned long long)tail, want);
    kfree(w); kfree(r);
}


/*
 * L7: `fsck [dev|mountpoint]` - run the checker that matches the volume.
 *
 * ext2 has had a checker for a while; FAT32 did not, so a power cut on a USB
 * stick left damage nothing in the system could describe.  Both are dispatched
 * from here so the recovery procedure is one command in either case:
 *
 *   fsck /dev/sd0        check the stick
 *   fsck /                check the ext2 root
 *
 * The one-line summary is stable ("fsck: RESULT=... fs=...") so the power-loss
 * harness can assert on it.
 */
static void do_fsck_cmd(const char *args) {
    struct block_device *b = blk_pick(args);
    if (!b) {
        console_write("fsck: no such block device (try /dev/sd0 or /)\n");
        return;
    }

    /* Probe: an ext2 superblock lives at byte offset 1024 and starts with the
     * 0xEF53 magic at +56. */
    uint8_t probe[1024];
    int is_ext2 = 0;
    if (block_dev_read(b, probe, 2, 2, sizeof(probe)) == 0) {
        uint16_t magic = (uint16_t)(probe[56] | (probe[57] << 8));
        is_ext2 = (magic == 0xEF53);
    }

    if (is_ext2) {
        /*
         * FIXED (v4.15.1): P2-1 — fsck -FIX on a MOUNTED ext2 volume used to
         * bypass ext2_lock and the driver's superblock/GD caches: the repair
         * wrote directly to the device while a later ext2_write_sb() /
         * write_inode_raw() from the stale cache could overwrite it.  When
         * the device backs a mounted ext2 filesystem, take the maintenance
         * window: caches flushed, ext2_lock held for the whole run, metadata
         * reloaded from disk afterwards.
         */
        int mounted_maint = ext2_maintenance_begin(b);
        struct fsck_stats st;
        memset(&st, 0, sizeof(st));
        int rc = fsck_run(b, FSCK_FLAG_FIX | FSCK_FLAG_VERBOSE, &st);
        if (mounted_maint) ext2_maintenance_end(b);
        (void)mounted_maint;
        console_write("fsck: RESULT=");
        console_write(rc == FSCK_OK ? "ok" : (rc == FSCK_FATAL ? "fatal" : "fixed"));
        console_write(" fs=ext2 fixed=");
        print_int((int)(st.superblock_fixed + st.groups_fixed +
                        st.inodes_fixed + st.blocks_fixed + st.dirs_fixed));
        console_write(" errors=");
        print_int((int)(st.superblock_errors + st.groups_errors +
                        st.inodes_errors + st.blocks_errors + st.dirs_errors));
        console_write("\n");
        return;
    }

    struct fat32_fsck_stats fs;
    int rc = fat32_fsck(b, FSCK_FLAG_FIX | FSCK_FLAG_VERBOSE, &fs);
    if (rc == FSCK_FATAL) {
        console_write("fsck: RESULT=fatal fs=unknown (neither ext2 nor FAT32)\n");
        return;
    }
    console_write("fsck: RESULT=");
    console_write(rc == FSCK_OK ? "ok" : "fixed");
    console_write(" fs=fat32 files=");
    print_int((int)fs.files);
    console_write(" dirs=");
    print_int((int)fs.dirs);
    console_write(" orphans=");
    print_int((int)fs.orphans);
    console_write(" cross=");
    print_int((int)fs.cross_links);
    console_write(" bad_entries=");
    print_int((int)fs.bad_entries);
    console_write("\n");
}

static void do_blkverify_cmd(const char *args) {
    struct block_device *b = blk_pick(args);
    if (!b) { BLK_MSG("blkverify: no such block device\n"); return; }
    uint32_t bs = b->block_size ? b->block_size : 512;
    int cnt = (int)(BLK_SCRATCH_BYTES / bs);
    if (cnt < 1) { BLK_MSG("blkverify: bad block size\n"); return; }

    uint8_t *w = (uint8_t *)kmalloc(BLK_SCRATCH_BYTES);
    uint8_t *r = (uint8_t *)kmalloc(BLK_SCRATCH_BYTES);
    if (!w || !r) { if (w) kfree(w); if (r) kfree(r); BLK_MSG("blkverify: ENOMEM\n"); return; }
    blk_fill_pattern(w, BLK_SCRATCH_BYTES);
    uint32_t want = blk_crc32(w, BLK_SCRATCH_BYTES);

    uint64_t tail = b->total_sectors > (uint64_t)cnt ? b->total_sectors - (uint64_t)cnt : 0;
    int ok = 1;
    const uint64_t spots[2] = { BLK_SCRATCH_SECTOR, tail };
    for (int k = 0; k < 2; k++) {
        memset(r, 0, BLK_SCRATCH_BYTES);
        if (block_dev_read(b, r, spots[k], cnt, BLK_SCRATCH_BYTES) != 0) { ok = 0; continue; }
        if (blk_crc32(r, BLK_SCRATCH_BYTES) != want) ok = 0;
    }
    BLK_MSG("blkverify: %s persisted pattern %s (crc=%08x)\n",
            b->name, ok ? "OK" : "MISSING", want);
    kfree(w); kfree(r);
}


/* ================================================================
 * M6: FAT32 large-file write / verify from the kernel shell.
 *
 * The user-space route is unusable here on purpose: with root=fat32 the
 * embedded demo programs live in the (unmounted) ramfs, so there is no
 * /fatx to exec.  These two commands drive the same VFS + FAT32 write
 * path through vfs_open()/vfs_write(), with a 64 KiB kernel buffer and a
 * deterministic per-block pattern, and report byte counts so the harness
 * can assert the full 200 MiB went through.
 * ================================================================ */
#define BIG_BLOCK 65536

/* p[i] = (i + index * 257) & 0xFF.
 *
 * The additive pattern is deliberately rotation-friendly: the 64 KiB block
 * of ((i) & 0xFF) rotated by (index * 257) & 0xFF is byte-identical to the
 * block the writer produced.  The host-side checker (tools/fat32_check.py)
 * can therefore re-derive all 200 MiB with O(1) work per block instead of
 * emulating the generator byte by byte. */
static void big_fill(uint8_t *p, uint32_t index) {
    uint32_t off = (index * 257u) & 0xFFu;
    for (uint32_t i = 0; i < BIG_BLOCK; i++) {
        p[i] = (uint8_t)((i + off) & 0xFFu);
    }
}

static void big_cmd(const char *args, int writing) {
    char path[256], mib_s[32];
    const char *p = args;
    if (sh_next_token(&p, path, sizeof(path)) != 0 ||
        sh_next_token(&p, mib_s, sizeof(mib_s)) != 0) {
        console_write(writing ? "usage: bigwrite <path> <MiB>\n"
                              : "usage: bigread <path> <MiB>\n");
        return;
    }
    int mib = 0;
    for (const char *q = mib_s; *q >= '0' && *q <= '9'; q++) mib = mib * 10 + (*q - '0');
    if (mib <= 0 || mib > 4096) { console_write("big: bad size\n"); return; }

    if (writing) {
        if (sh_touch_path(path) != 0 && sh_perm_denied()) {
            console_write("bigwrite: permission denied\n");
            return;
        }
    }

    struct file *f = vfs_open(path, writing ? 2 /* O_RDWR */ : 0);
    if (!f) {
        if (sh_perm_denied()) console_write("big: permission denied\n");
        else console_write("big: open failed\n");
        return;
    }
    f->offset = 0;

    uint8_t *buf = (uint8_t *)kmalloc(BIG_BLOCK);
    if (!buf) { vfs_close(f); console_write("big: ENOMEM\n"); return; }

    uint32_t blocks = (uint32_t)((uint64_t)mib * 1024 * 1024 / BIG_BLOCK);
    uint32_t bad = 0;
    ssize_t total = 0;
    for (uint32_t i = 0; i < blocks; i++) {
        big_fill(buf, i);
        if (writing) {
            ssize_t n = vfs_write(f, buf, BIG_BLOCK);
            if (n != BIG_BLOCK) {
                BLK_MSG("bigwrite: short write at block %u (n=%ld)\n", i, (long)n);
                break;
            }
            total += n;
        } else {
            uint8_t *expect = (uint8_t *)kmalloc(BIG_BLOCK);
            if (!expect) { bad++; break; }
            big_fill(expect, i);
            ssize_t n = vfs_read(f, buf, BIG_BLOCK);
            if (n != BIG_BLOCK) {
                BLK_MSG("bigread: short read at block %u (n=%ld)\n", i, (long)n);
                kfree(expect);
                bad++;
                break;
            }
            if (memcmp(buf, expect, BIG_BLOCK) != 0) bad++;
            kfree(expect);
            total += n;
        }
        if (writing && (i % 512) == 0) {
            BLK_MSG("bigwrite: %u/%u blocks\n", i, blocks);
        }
    }
    kfree(buf);
    vfs_close(f);
    BLK_MSG("big%s: %s bytes=%ld blocks=%u bad=%u\n",
            writing ? "write" : "read",
            (bad == 0 && total == (ssize_t)blocks * BIG_BLOCK) ? "OK" : "FAILED",
            (long)total, blocks, bad);
}

static void do_bigwrite_cmd(const char *args) { big_cmd(args, 1); }
static void do_bigread_cmd(const char *args)  { big_cmd(args, 0); }

static void do_df_cmd(const char *args)      { do_df(args); }
static void do_wc_cmd(const char *args)      { do_wc(args); }
static void do_head_cmd(const char *args)    { do_head(args); }
static void do_tail_cmd(const char *args)    { do_tail(args); }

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

/* ================================================================
 * Sequential pipeline engine
 *
 * FIXED (v4.6.0): RPT-S14.4 - the previous implementation forked a user
 * task for every pipeline segment.  The kernel shell is a kernel task
 * (current->current_tf == NULL), so sys_fork() skipped the trapframe copy:
 * the child resumed through sysretq with RCX=0, faulted in user mode and the
 * parent blocked in waitpid forever.  Redirection for built-ins was also
 * fake (console capture written back through ramfs_add_file, which refuses
 * duplicate names) and external `>` was ignored.
 *
 * The engine below uses the sequential design recommended by the audit:
 * each segment runs to completion with fd 0/1 redirected, and intermediate
 * bytes travel through a temporary ramfs file (the "pipe").  Built-ins are
 * captured through console_redirect and written to fd 1, so their output
 * really goes through the VFS descriptor; external programs get fd 0/1
 * installed in their task before it is scheduled.  No sys_fork is used.
 * ================================================================ */
struct sh_seg {
    char  cmd[192];                 /* command text without redirections */
    char *argv[SH_MAX_ARGS + 1];
    int   argc;
    char  args[192];                /* argv[1..] joined by single spaces */
    char  infile[128];              /* absolute input path or "" */
    char  outfile[128];             /* absolute output path or "" */
    int   append;
    int   background;
};

static const struct cmd_entry *sh_cmd_entry(const char *name) {
    if (!name) return NULL;
    for (size_t i = 0; i < CMD_COUNT; i++) {
        if (strcmp(cmd_table[i].name, name) == 0) return &cmd_table[i];
    }
    return NULL;
}

/* Parse a raw segment into command + argv + absolute redirection paths. */
static int sh_prepare_seg(const char *text, struct sh_seg *sg) {
    memset(sg, 0, sizeof(*sg));
    char raw_in[128], raw_out[128];
    int append = 0, background = 0;
    int n = parse_segment(text, sg->cmd, sizeof(sg->cmd),
                          raw_out, sizeof(raw_out),
                          raw_in, sizeof(raw_in),
                          &append, &background);
    if (n <= 0) return -1;
    /* parse_segment() caps its output; a returned length at the limit means
     * the segment may have been cut, which must be reported instead of
     * silently running a different command. */
    if ((size_t)n >= sizeof(sg->cmd) - 1) return -1;
    if (strlen(raw_in)  >= sizeof(raw_in)  - 1) return -1;
    if (strlen(raw_out) >= sizeof(raw_out) - 1) return -1;
    sg->append = append;
    sg->background = background;

    if (raw_in[0] && sh_abs_path(raw_in, sg->infile, sizeof(sg->infile)) != 0)
        return -1;
    if (raw_out[0] &&
        sh_abs_path(raw_out, sg->outfile, sizeof(sg->outfile)) != 0)
        return -1;

    char *p = sg->cmd;
    while (*p) {
        while (*p == ' ') p++;
        if (!*p) break;
        if (sg->argc >= SH_MAX_ARGS) return -1;
        sg->argv[sg->argc++] = p;
        while (*p && *p != ' ') p++;
        if (*p) *p++ = '\0';
    }
    if (sg->argc == 0) return -1;
    sg->argv[sg->argc] = NULL;

    size_t pos = 0;
    for (int i = 1; i < sg->argc; i++) {
        size_t l = strlen(sg->argv[i]);
        if (i > 1) {
            if (pos + 1 >= sizeof(sg->args)) return -1;
            sg->args[pos++] = ' ';
        }
        if (pos + l >= sizeof(sg->args)) return -1;
        memcpy(sg->args + pos, sg->argv[i], l);
        pos += l;
    }
    sg->args[pos] = '\0';
    return 0;
}

/*
 * Run a built-in with fd 0/1 redirection.  Built-ins print through
 * console_write()/console_putc(); when stdout is redirected the output is
 * captured (bounded by the console layer's 64 KiB capture buffer) and then
 * written to fd 1, which is the VFS file installed by the redirection.
 */
static int sh_run_builtin_seg(const struct cmd_entry *ce, struct sh_seg *sg,
                              const char *in_path, const char *out_path,
                              int append) {
    int saved_in = -1, saved_out = -1;
    int redirected_out = (out_path != NULL);

    if (in_path) saved_in = sh_save_fd(0);
    if (redirected_out) saved_out = sh_save_fd(1);
    if ((in_path && saved_in < 0) || (redirected_out && saved_out < 0)) {
        console_error_with_hint("fd table full for redirection", NULL);
        if (saved_in >= 0) sh_restore_fd(0, saved_in);
        if (saved_out >= 0) sh_restore_fd(1, saved_out);
        return -1;
    }

    if (in_path) {
        struct file *fi = vfs_open(in_path, 0);
        if (!fi || sh_redirect_current(0, fi) != 0) {
            if (sh_perm_denied())
                console_error_with_hint("cannot open input (permission denied)", in_path);
            else
                console_error_with_hint("cannot open input", in_path);
            if (saved_in >= 0) sh_restore_fd(0, saved_in);
            if (saved_out >= 0) sh_restore_fd(1, saved_out);
            return -1;
        }
    }

    if (redirected_out) {
        struct file *fo = sh_open_output(out_path, append);
        if (!fo || sh_redirect_current(1, fo) != 0) {
            if (sh_perm_denied())
                console_error_with_hint("cannot create output (permission denied)", out_path);
            else
                console_error_with_hint("cannot create output", out_path);
            if (saved_in >= 0) sh_restore_fd(0, saved_in);
            if (saved_out >= 0) sh_restore_fd(1, saved_out);
            return -1;
        }
        console_redirect_begin();
        if (!console_redirect_active()) {
            console_error_with_hint("out of memory for output capture", NULL);
            sh_restore_fd(1, saved_out);
            if (saved_in >= 0) sh_restore_fd(0, saved_in);
            return -1;
        }
    }

    ce->func(sg->args);

    if (redirected_out) {
        size_t len = 0;
        console_redirect_end(g_sh_capture, sizeof(g_sh_capture), &len);
        if (len >= sizeof(g_sh_capture)) {
            console_error_with_hint("built-in output truncated",
                                    "64 KiB capture limit");
            len = sizeof(g_sh_capture) - 1;
        }
        if (len > 0 && sh_fd_write(1, g_sh_capture, len) < 0)
            console_error_with_hint("write failed", out_path);
        sh_restore_fd(1, saved_out);
    }
    if (in_path) sh_restore_fd(0, saved_in);
    return 0;
}

/* Execute one prepared segment.  *pid_out is -1 for a built-in. */
static int sh_exec_segment(struct sh_seg *sg, const char *in_path,
                           const char *out_path, int append, int background,
                           int *pid_out) {
    if (pid_out) *pid_out = -1;
    const struct cmd_entry *ce = sh_cmd_entry(sg->argv[0]);
    if (ce) {
        /* FIXED (v4.13.0): AUDIT-P1-4 — capability boundary between the
         * password-less guest account and root. */
        if (ce->root_only && !sh_session_is_root()) {
            console_error_with_hint(sg->argv[0], "permission denied (root only)");
            return -1;
        }
        if (background) {
            console_write_ansi(CLR_MUTED);
            console_write("  (built-in: running in the foreground)\n");
            console_write_ansi(SGR_RESET);
        }
        /*
         * FIXED (v4.14.0): P0-3 — execute the built-in (including its
         * redirection vfs_open()/sh_open_output() calls inside
         * sh_run_builtin_seg()) with the logged-in session's credentials on
         * `current`.  This is what makes the VFS DAC checks actually bind
         * every built-in: rm/cp/touch/mkdir/rmdir/bigwrite, cat/head/tail/
         * wc reads, `>`/`>>`/`<` redirection, ls, etc.  Restored on the
         * single exit path below, success or failure.
         */
        struct sh_cred_saved saved;
        sh_cred_enter_session(&saved);
        int rc = sh_run_builtin_seg(ce, sg, in_path, out_path, append);
        sh_cred_restore_session(&saved);
        return rc;
    }

    char path[256];
    if (sh_abs_path(sg->argv[0], path, sizeof(path)) != 0) {
        console_error_with_hint("exec: path too long", sg->argv[0]);
        return -1;
    }
    {
        /* The existence probe opens the file, so it must be a guest DAC
         * check for a guest session too. */
        struct sh_cred_saved saved;
        sh_cred_enter_session(&saved);
        int exists = shell_program_exists(path);
        sh_cred_restore_session(&saved);
        if (!exists) {
            if (sh_perm_denied())
                console_error_with_hint("exec: permission denied", path);
            else
                console_error_with_hint("Command not found", sg->argv[0]);
            console_write("  Type 'help' for available commands\n");
            return -1;
        }
    }

    int pid = -1;
    if (sh_spawn(path, sg->argv, in_path, out_path, append, background,
                 &pid) != 0)
        return -1;
    if (pid_out) *pid_out = pid;
    return 0;
}

/* Execute one command line (pipeline + redirection + background). */
static int run_pipeline(const char *line) {
    if (!line || !line[0]) return 0;

    char work[256];
    size_t ll = strlen(line);
    if (ll >= sizeof(work)) {
        console_error_with_hint("command too long", "Maximum 255 characters");
        return -1;
    }
    memcpy(work, line, ll + 1);

    /* Split on '|' (at most 4 segments). */
    char *segtext[SH_MAX_SEGMENTS];
    int nseg = 0;
    char *p = work;
    for (;;) {
        if (nseg >= SH_MAX_SEGMENTS) {
            console_error_with_hint("Too many pipeline segments",
                                    "Maximum 4 supported");
            return -1;
        }
        segtext[nseg++] = p;
        while (*p && *p != '|') p++;
        if (*p != '|') break;
        *p++ = '\0';
    }

    struct sh_seg segs[SH_MAX_SEGMENTS];
    for (int i = 0; i < nseg; i++) {
        if (sh_prepare_seg(segtext[i], &segs[i]) != 0) {
            console_error_with_hint("Syntax error in pipeline segment",
                                    segtext[i]);
            return -1;
        }
    }

    char prev[128];
    prev[0] = '\0';

    for (int i = 0; i < nseg; i++) {
        struct sh_seg *sg = &segs[i];

        const char *inp = sg->infile[0]
                            ? sg->infile
                            : ((i > 0 && prev[0]) ? prev : NULL);

        char tmp[128];
        tmp[0] = '\0';
        const char *outp = NULL;
        int append = 0;
        if (sg->outfile[0]) {
            outp = sg->outfile;
            append = sg->append;
        } else if (i < nseg - 1) {
            /* FIXED (v4.14.0): P0-3 — a guest pipeline's scratch file goes
             * to /tmp (mode 01777, set at login by sh_prepare_tmp_dir()).
             * The old "/.shpipe..." path is in the root-owned 0755 root
             * directory, so with real guest credentials a guest pipeline
             * could never create its intermediate file.  The root session
             * keeps the historical "/.shpipe..." location (root's scratch
             * must not land in a guest-writable directory).  Creation,
             * reads and unlinks still go through the ordinary VFS DAC
             * checks as the session (sh_open_output/sh_session_unlink),
             * never as root. */
            const char *tmpdir = sh_session_is_root() ? "/" : "/tmp/";
            int n = snprintf(tmp, sizeof(tmp), "%s.shpipe%d_%d", tmpdir,
                             current ? current->pid : 0, i);
            if (n <= 0 || (size_t)n >= sizeof(tmp)) return -1;
            outp = tmp;
        }

        int bg = sg->background;
        int pid = -1;
        if (sh_exec_segment(sg, inp, outp, append, bg, &pid) != 0) {
            /* FIXED (v4.14.0): P0-3 — scratch-file cleanup is a VFS
             * mutation; run it with the session's authority, never with the
             * kernel shell's own root euid. */
            if (prev[0]) sh_session_unlink(prev);
            if (tmp[0]) sh_session_unlink(tmp);
            return -1;
        }
        if (pid >= 0 && !bg) {
            int status = 0;
            waitpid(pid, &status, 0);
        }

        /* The previous stage's temporary file is fully consumed. */
        if (prev[0]) {
            sh_session_unlink(prev);
            prev[0] = '\0';
        }
        if (tmp[0]) {
            size_t n = strlen(tmp);
            if (n >= sizeof(prev)) n = sizeof(prev) - 1;
            memcpy(prev, tmp, n + 1);
        }
    }
    if (prev[0]) sh_session_unlink(prev);
    return 0;
}

/* Set sh_session_user from a validated login name (kernel-internal test
 * hooks only; the interactive path writes the name in do_login()). */
static int sh_session_set_user(const char *user) {
    if (!user) return -1;
    if (strcmp(user, "root") != 0 && strcmp(user, "guest") != 0) return -1;
    size_t n = 0;
    while (user[n] && n < sizeof(sh_session_user) - 1) {
        sh_session_user[n] = user[n];
        n++;
    }
    sh_session_user[n] = '\0';
    return 0;
}

/*
 * FIXED (v4.14.0): P0-3 — kernel-internal selftest hooks.
 *
 * shell_exec_as(): run one kernel-shell command line under a chosen login
 * session ("root" or "guest") through the real pipeline engine: the same
 * root_only table, the same credential switch in sh_exec_segment()/
 * sh_spawn(), the same VFS DAC path.  Used by kernel_selftest() to prove
 * e.g. that a guest `rm /hello` is refused while the file survives and that
 * the root session can still remove a file.  Returns run_pipeline()'s
 * result (0 = command accepted, -1 = refused/failed).
 *
 * shell_spawn_as(): spawn @path as the named session WITHOUT waiting and
 * return the child's pid.  Lets the selftest inspect the child's
 * uid/euid/suid/fsuid/capability fields (they are inherited from current in
 * create_user_task_from_entry() before the child is published) and then
 * waitpid() it; `exec /hello` is a harmless child to use.
 *
 * Neither function is reachable from user space: they are not in any
 * syscall table.  The previous session name is restored on every return
 * path.
 */
int shell_exec_as(const char *user, const char *line) {
    if (!line) return -1;
    char saved[sizeof(sh_session_user)];
    memcpy(saved, sh_session_user, sizeof(saved));
    if (sh_session_set_user(user) != 0) return -1;

    int rc = run_pipeline(line);
    memcpy(sh_session_user, saved, sizeof(saved));
    return rc;
}

int shell_spawn_as(const char *user, const char *path, int *pid_out) {
    if (!path || !pid_out) return -1;
    char saved[sizeof(sh_session_user)];
    memcpy(saved, sh_session_user, sizeof(saved));
    if (sh_session_set_user(user) != 0) return -1;

    char *argv1[2] = { (char *)path, NULL };
    struct sh_cred_saved cred;
    sh_cred_enter_session(&cred);
    int pid = sh_spawn_load(path, argv1, NULL, NULL, 0);
    sh_cred_restore_session(&cred);

    memcpy(sh_session_user, saved, sizeof(saved));
    if (pid < 0) return -1;
    *pid_out = pid;
    return 0;
}


/* ================================================================
 * Main loop
 * ================================================================ */
void shell_main(void) {
    char line[256];

    /* FIXED (v4.5.2): R-03 — create_task() zero-fills task->name, so the
     * interactive shell task showed up as "-" in `ps` (and in
     * /proc/self/cmdline).  Name it here, only when unset so an explicit
     * name supplied by the boot path wins. */
    if (current && current->name[0] == '\0') {
        strncpy(current->name, "shell", sizeof(current->name) - 1);
        current->name[sizeof(current->name) - 1] = '\0';
    }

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
            /* Add non-empty commands to history.
             * FIXED (v4.13.0): P3 #44 (second half) — never store the lock
             * passphrase in the command history. */
            if (len > 0 && strcmp(line, "") != 0) {
                if (strncmp(line, "lock ", 5) == 0 || strcmp(line, "lock") == 0)
                    history_add("lock");
                else
                    history_add(line);
            }
            print_prompt();
        }
        yield();
    }
}
