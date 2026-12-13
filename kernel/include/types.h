/*
 * types.h - Kernel-specific POSIX-compatible type definitions
 * Required for -ffreestanding builds where libc headers are unavailable.
 */
#ifndef KERNEL_TYPES_H
#define KERNEL_TYPES_H

/* Signed size type (typically long on 64-bit).
 * FIXED (v4.5.0): BUILD-MINW-01 — Guarded with _SSIZE_T_DEFINED so the
 * typedef does not conflict with host toolchains that already define
 * ssize_t (MinGW-w64 defines it as long long via crtdefs.h; the
 * x86_64-elf/Linux freestanding headers do not define it at all). */
#ifndef _SSIZE_T_DEFINED
typedef long ssize_t;
#define _SSIZE_T_DEFINED  /* FIXED (v4.5.0): BUILD-MINW-02 — also set the
                           * guard so a later MinGW corecrt.h inclusion does
                           * not re-typedef ssize_t (hid_event.c hit this). */
#endif

/* File offset type (64-bit) */
typedef long long off_t;

/* FIXED (v4.3.8): MAGIC-001 — Named constants to replace magic numbers. */
/* FIXED (v4.12.0): §6.E E4 — one definition of the page size for the whole
 * kernel.  mem.h and pagetable.h each spelled out their own `#define
 * PAGE_SIZE 4096ULL` (and a third magic 4096 lived here under a different
 * name), so "what is a page?" had three answers that could drift apart in a
 * tree that supports 2 MiB pages as well.  This is the low-level header both
 * of them already include; each keeps a guarded alias for source
 * compatibility. */
#define PAGE_SIZE       4096ULL
#define PAGE_SIZE_4K    4096
#define FS_BLOCK_SIZE   1024
#define MAX_PATH_LEN    256
#define MAX_CMD_LEN     128
#define MAX_ARGS        64

#endif /* KERNEL_TYPES_H */
