#!/bin/sh
# build_squashfs_image.sh — build the demo squashfs image for AuroraOS (S6).
#
# Creates a tiny staging tree with two known files and packs it with
# mksquashfs (gzip/zlib compression, no fragments so the archive has no
# fragment table and the read path stays simple):
#
#   /readme.txt        "AuroraOS squashfs test image.\nMounted read-only from
#                       the Multiboot2 module at /squashfs.\n"
#   /data/hello.txt    "Hello from squashfs data/hello.txt\n"
#
# The archive is delivered to the kernel as a Multiboot2 module by the ISO /
# grub.cfg generated in the Makefile, captured by kernel/mb2_modules.c and
# exposed as block device "squashfs0"; kernel/fs.c then mounts it at
# /squashfs with the self-written squashfs driver.
#
# The exact file contents are mirrored by the S6 self-test in
# kernel/squashfs.c (SQFS_TEST_README / SQFS_TEST_HELLO) and by
# scripts/verify_s6_squashfs.sh.  mksquashfs is build infrastructure (like
# mke2fs/mtools), not shipped OS code.
#
# Usage: sh scripts/build_squashfs_image.sh <output.sqfs>
set -eu

OUT=${1:-build/aurora.sqfs}
STAGE="$(dirname "$OUT")/sqfs-stage"

if ! command -v mksquashfs >/dev/null 2>&1; then
    echo "build_squashfs_image: mksquashfs not found (needed to build $OUT)" >&2
    exit 1
fi

rm -rf "$STAGE"
mkdir -p "$STAGE/data"
printf 'AuroraOS squashfs test image.\nMounted read-only from the Multiboot2 module at /squashfs.\n' \
    > "$STAGE/readme.txt"
printf 'Hello from squashfs data/hello.txt\n' > "$STAGE/data/hello.txt"

# -comp gzip         zlib compression, the only compressor the kernel driver
#                    implements (SQUASHFS_COMP_ZLIB = 1)
# -no-fragments      small files land in normal data blocks (no fragment table)
# -no-xattrs         no extended attributes (the driver does not parse them)
# -all-root          deterministic ownership
# -noappend/-no-progress/-quiet   quiet build
# -mkfs-time/-all-time P2-21: every timestamp in the archive is fixed, so two
#                    runs over the same inputs produce byte-identical images.
#                    These options need squashfs-tools >= 4.4; -all-time is
#                    passed only when the local mksquashfs advertises it.
#                    Do NOT also export SOURCE_DATE_EPOCH to mksquashfs:
#                    squashfs-tools 4.6+ treats "env var AND command-line
#                    timestamp options" as a fatal conflict.
#
# FIXED (v4.9.3): SQFS-DIAG — mksquashfs used to be run with its stdout *and*
# stderr redirected to /dev/null, so a failure printed only "mksquashfs
# failed" with no reason (the usual one being a missing or too-old
# squashfs-tools, which is exactly what a fresh build environment hits).  The
# build stays quiet on success (-quiet already asks for that) but replays the
# real mksquashfs diagnostics on failure.
SQFS_LOG="$(dirname "$OUT")/mksquashfs.log"

# P2-21 (v4.14.0): the staging files used to get mtime=now and mksquashfs was
# never told a filesystem creation time, so every `make iso` produced a
# different build/aurora.sqfs.  Pin everything to the same fixed point as
# scripts/mk_ext2_disk.sh (2026-01-01 01:01:01 UTC, overridable through
# SOURCE_DATE_EPOCH) and ask mksquashfs to use it for the superblock and all
# inode timestamps.  The epoch is passed ONLY through -mkfs-time/-all-time:
# squashfs-tools 4.6.1 aborts with "SOURCE_DATE_EPOCH and command line options
# can't be used at the same time to set timestamp(s)" when both are given, so
# SOURCE_DATE_EPOCH is read here but deliberately NOT exported to mksquashfs.
FIXED_EPOCH=${SOURCE_DATE_EPOCH:-1767229261}
# The Makefile (and `SOURCE_DATE_EPOCH=... make iso`) exports the variable to
# this script; mksquashfs must not see it together with -mkfs-time/-all-time.
unset SOURCE_DATE_EPOCH
umask 022
find "$STAGE" -exec touch -h -d "@$FIXED_EPOCH" {} +

# Probe the local mksquashfs instead of assuming a version: Ubuntu 22.04,
# Debian 12 and newer ship squashfs-tools 4.5+.  -mkfs-time is required for
# byte reproducibility (a build without it would silently embed "now" in the
# superblock), so fail loudly rather than produce a drifting image.
SQUASHFS_HELP=$(mksquashfs -help 2>&1 || true)
case "$SQUASHFS_HELP" in
    *-mkfs-time*) ;;
    *)
        echo "build_squashfs_image: this mksquashfs lacks -mkfs-time (need squashfs-tools >= 4.4; 4.5+ recommended)." >&2
        echo "build_squashfs_image: refusing to build a non-reproducible squashfs image." >&2
        exit 1
        ;;
esac
SQFS_REPRO_ARGS="-mkfs-time $FIXED_EPOCH"
case "$SQUASHFS_HELP" in
    *-all-time*) SQFS_REPRO_ARGS="$SQFS_REPRO_ARGS -all-time $FIXED_EPOCH" ;;
esac
case "$SQUASHFS_HELP" in
    *-processors*) SQFS_REPRO_ARGS="$SQFS_REPRO_ARGS -processors 1" ;;
esac

# shellcheck disable=SC2086  # SQFS_REPRO_ARGS is a deliberate word list
# SOURCE_DATE_EPOCH was unset above, so only the explicit command-line
# timestamps reach mksquashfs (avoids the 4.6.1 env+option conflict).
if ! mksquashfs "$STAGE" "$OUT" \
        -noappend -no-progress -comp gzip \
        -no-fragments -no-xattrs -all-root -quiet $SQFS_REPRO_ARGS \
        >"$SQFS_LOG" 2>&1; then
    echo "build_squashfs_image: mksquashfs failed for $OUT" >&2
    echo "--- mksquashfs output ($SQFS_LOG) ---" >&2
    cat "$SQFS_LOG" >&2
    echo "--- end mksquashfs output ---" >&2
    rm -f "$OUT"
    exit 1
fi
rm -f "$SQFS_LOG"

# Self-written sanity checks: the archive must exist, start with the squashfs
# magic "hsqs" and be a plausible size.  Fail the build otherwise.
if [ ! -s "$OUT" ]; then
    echo "build_squashfs_image: mksquashfs produced no file" >&2
    exit 1
fi
SIZE=$(wc -c < "$OUT")
MAGIC=$(dd if="$OUT" bs=1 count=4 2>/dev/null | od -An -tx1 | tr -d ' \n')
if [ "$MAGIC" != "68737173" ]; then
    echo "build_squashfs_image: $OUT has bad squashfs magic '$MAGIC'" >&2
    exit 1
fi
if [ "$SIZE" -lt 100 ]; then
    echo "build_squashfs_image: $OUT is implausibly small ($SIZE bytes)" >&2
    exit 1
fi

echo "  SQFS  $OUT ($SIZE bytes, gzip/zlib, readme.txt + data/hello.txt)"
