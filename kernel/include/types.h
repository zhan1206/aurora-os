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
#define PAGE_SIZE_4K    4096
#define FS_BLOCK_SIZE   1024
#define MAX_PATH_LEN    256
#define MAX_CMD_LEN     128
#define MAX_ARGS        64

#endif /* KERNEL_TYPES_H */
