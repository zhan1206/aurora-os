/*
 * fixed_time.c - build-time LD_PRELOAD shim for reproducible ISO images.
 *
 * Why this exists (P2-21, v4.14.0):
 *   Upstream grub-mkrescue (GRUB 2.12 and earlier) calls time(NULL) directly
 *   and derives both the ISO volume timestamp (--modification-date=...) and
 *   a time-based UUID from it.  That UUID is embedded in the GRUB core
 *   images and in the name of a .disk/<uuid>.uuid file inside the ISO, so
 *   two `make iso` runs a few seconds apart produce different os.iso even
 *   when SOURCE_DATE_EPOCH is exported.  The Debian/Ubuntu grub packages used
 *   by this project do not carry the reproducible-rescue-ISO patch.
 *
 *   This shim overrides time() for grub-mkrescue and the mtools/xorriso
 *   children it spawns, returning SOURCE_DATE_EPOCH (or the project's fixed
 *   default) instead of the wall clock.  Together with the SOURCE_DATE_EPOCH
 *   environment (honoured by xorriso and mtools themselves), the pinned
 *   staging tree and the ISO_EPOCH value in the Makefile, the resulting ISO
 *   contains no wall-clock input.
 *
 * Scope: build tooling only.  It is never linked into AuroraOS and is built
 * by the host compiler as build/fixed_time.so; it follows glibc's LD_PRELOAD
 * mechanism (GNU/Linux build hosts, which are the only supported ones).
 */
#define _GNU_SOURCE
#include <stdlib.h>
#include <time.h>

#ifndef FIXED_TIME_DEFAULT
#define FIXED_TIME_DEFAULT 1767229261LL /* 2026-01-01 01:01:01 UTC */
#endif

time_t time(time_t *out)
{
    const char *epoch = getenv("SOURCE_DATE_EPOCH");
    time_t value = (time_t)FIXED_TIME_DEFAULT;

    if (epoch && *epoch) {
        char *end = NULL;
        long long parsed = strtoll(epoch, &end, 10);
        if (end != epoch && *end == '\0' && parsed >= 0)
            value = (time_t)parsed;
    }
    if (out)
        *out = value;
    return value;
}
