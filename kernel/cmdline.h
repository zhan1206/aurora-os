/*
 * cmdline.h - Kernel command line interface
 *
 * Provides a global buffer for the kernel command line,
 * parsed from the bootloader (Multiboot or UEFI).
 */
#ifndef CMDLINE_H
#define CMDLINE_H

#include <stddef.h>
#include <stdint.h>

/* Maximum length of the kernel command line */
#define CMDLINE_MAX_LEN  256

/* Get the kernel command line string */
const char *cmdline_get(void);

/* Set the kernel command line (called during boot) */
void cmdline_set(const char *cmdline);

/* Initialize the command line from bootloader info */
void cmdline_init(const char *default_cmdline);

/*
 * FIXED (v4.6.0): RPT-§15.5 — install the REAL bootloader command line.
 * Parses the Multiboot1 (magic 0x2BADB002) or Multiboot2 (magic
 * 0x36D76289) information structure handed to kernel_main over the
 * identity-mapped physical range and copies its cmdline tag into this
 * module.  Leaves the current value untouched when the structure is
 * absent, malformed or the bootloader supplied no command line.
 */
void cmdline_parse_multiboot(uint32_t magic, const void *mb_info);

/* Check if a command line option is present */
int cmdline_has_flag(const char *flag);

/* Get the value of a command line option (key=value format).
 * Returns a pointer into the internal command line buffer.
 * IMPORTANT: The returned value is NOT guaranteed to be null-terminated
 * within the value portion. It extends until the next space or end of
 * the command line. Callers should use strncmp/strncpy with appropriate
 * length checks, or compute the value length by scanning for ' ' or '\0'. */
const char *cmdline_get_option(const char *key);

/* Value of `key=` copied as a NUL-terminated word (see cmdline.c).
 * FIXED (v4.11.0): P2-37 — the declaration said `unsigned long` while the
 * definition in cmdline.c used `size_t`.  Both happen to be 64 bits on
 * x86-64, so nothing broke yet, but the types are not compatible (a 32-bit
 * or LLP64 target would silently truncate).  Use size_t in both places. */
int cmdline_get_value(const char *key, char *out, size_t cap);

#endif /* CMDLINE_H */