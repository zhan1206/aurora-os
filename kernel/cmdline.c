/*
 * cmdline.c - Kernel command line implementation
 *
 * Stores and provides access to the kernel command line
 * parsed from the bootloader.
 */
#include "cmdline.h"
#include <string.h>

static char g_cmdline[CMDLINE_MAX_LEN] = "auroraos console=tty0 root=/dev/ram0 quiet";

const char *cmdline_get(void) {
    return g_cmdline;
}

void cmdline_set(const char *cmdline) {
    if (!cmdline) return;
    size_t len = strlen(cmdline);
    if (len >= CMDLINE_MAX_LEN) len = CMDLINE_MAX_LEN - 1;
    memcpy(g_cmdline, cmdline, len);
    g_cmdline[len] = '\0';
}

void cmdline_init(const char *default_cmdline) {
    if (default_cmdline) {
        cmdline_set(default_cmdline);
    }
}

/* ================================================================
 * FIXED (v4.6.0): RPT-§15.5 — real bootloader command line.
 *
 * Both Multiboot variants hand kernel_main a physical pointer into the
 * identity-mapped low-memory window; the old code ignored it completely
 * and always used the built-in literal string, so GRUB/UEFI options
 * (console=, loglevel=, demo, panic=reboot, ...) never reached the
 * kernel.  The parsers below are defensive: every length is checked
 * against the structure's own bounds and the command line is copied into
 * the module buffer before use.
 * ================================================================ */
#define MB1_BOOT_MAGIC      0x2BADB002U
#define MB2_BOOT_MAGIC      0x36D76289U
#define IDENTITY_MAP_LIMIT  0x40000000ULL   /* KERNEL_PHYS_MAX */
#define MB2_MAX_TOTAL       0x10000U        /* 64 KiB of tags is plenty */

static void cmdline_copy_bounded(const char *src, size_t maxlen) {
    char tmp[CMDLINE_MAX_LEN];
    size_t n = 0;
    while (n < maxlen && n < CMDLINE_MAX_LEN - 1 && src[n] != '\0') {
        tmp[n] = src[n];
        n++;
    }
    tmp[n] = '\0';
    if (n > 0) cmdline_set(tmp);
}

static void cmdline_from_multiboot1(void *mb_info) {
    const volatile uint32_t *mb = (const volatile uint32_t *)(uintptr_t)mb_info;
    uint32_t flags = mb[0];
    if (!(flags & 0x4U)) return;             /* bit 2: cmdline valid */
    uint32_t cmd_phys = mb[4];               /* offset 16: cmdline */
    if (cmd_phys == 0 || (uint64_t)cmd_phys >= IDENTITY_MAP_LIMIT) return;
    cmdline_copy_bounded((const char *)(uintptr_t)cmd_phys, CMDLINE_MAX_LEN - 1);
}

static void cmdline_from_multiboot2(void *mb_info) {
    const volatile uint32_t *mb = (const volatile uint32_t *)(uintptr_t)mb_info;
    uint32_t total = mb[0];
    if (total < 16U || total > MB2_MAX_TOTAL) return;

    uintptr_t base = (uintptr_t)mb_info;
    uint32_t off = 8;                        /* first tag */
    for (int guard = 0; guard < 64; guard++) {
        if (off + 8U > total) return;
        const volatile uint32_t *tag =
            (const volatile uint32_t *)(uintptr_t)(base + off);
        uint32_t type = tag[0];
        uint32_t size = tag[1];
        if (type == 0) return;               /* end tag */
        if (size < 8U || off + size > total) return;
        if (type == 1) {                     /* cmdline tag */
            cmdline_copy_bounded((const char *)(uintptr_t)(base + off + 8),
                                 (size_t)size - 8U);
            return;
        }
        uint32_t advance = (size + 7U) & ~7U;
        if (advance == 0) return;
        off += advance;
    }
}

void cmdline_parse_multiboot(uint32_t magic, const void *mb_info) {
    uintptr_t info = (uintptr_t)mb_info;
    if (info == 0 || info < 0x1000ULL || info >= IDENTITY_MAP_LIMIT) return;
    if (info & 3U) return;                   /* structures are 4/8-byte aligned */

    if (magic == MB1_BOOT_MAGIC) {
        cmdline_from_multiboot1((void *)mb_info);
    } else if (magic == MB2_BOOT_MAGIC) {
        cmdline_from_multiboot2((void *)mb_info);
    }
}

/*
 * Copy just the value word of `key=` into `out`.
 *
 * cmdline_get_option() deliberately returns a pointer to the rest of the
 * command line (callers that parse digits stop at the space by themselves),
 * so comparing its result with strcmp() only works when the option is the
 * LAST one on the line.  That is exactly how `root=ext2 stress=500` silently
 * failed to select the ext2 root: the value was "ext2 stress=500".  This
 * helper returns the word, NUL-terminated.
 *
 * Returns 0 on success, -1 when the option is absent or the buffer is small.
 */
int cmdline_get_value(const char *key, char *out, size_t cap) {
    const char *p = cmdline_get_option(key);
    if (!p || !out || cap == 0) return -1;
    size_t n = 0;
    while (p[n] && p[n] != ' ' && n + 1 < cap) {
        out[n] = p[n];
        n++;
    }
    out[n] = '\0';
    return n > 0 ? 0 : -1;
}

int cmdline_has_flag(const char *flag) {
    if (!flag) return 0;
    const char *p = g_cmdline;
    size_t flen = strlen(flag);

    while (*p) {
        /* Skip leading spaces */
        while (*p == ' ') p++;
        if (*p == '\0') break;

        /* Check if this word matches the flag */
        const char *end = p;
        while (*end && *end != ' ') end++;
        size_t wlen = (size_t)(end - p);

        if (wlen == flen && strncmp(p, flag, flen) == 0) {
            return 1;
        }

        p = end;
        if (*p == ' ') p++;
    }
    return 0;
}

const char *cmdline_get_option(const char *key) {
    if (!key) return NULL;
    const char *p = g_cmdline;
    size_t klen = strlen(key);

    while (*p) {
        /* Skip leading spaces */
        while (*p == ' ') p++;
        if (*p == '\0') break;

        /* Find end of this word */
        const char *end = p;
        while (*end && *end != ' ') end++;

        /* Check if this word starts with key= */
        if ((size_t)(end - p) > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            return p + klen + 1; /* Return the value part */
        }

        p = end;
        if (*p == ' ') p++;
    }
    return NULL;
}