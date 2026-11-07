#!/bin/sh
# ================================================================
# mk_ext2_disk.sh - build the AuroraOS ext2 root disk image (S5).
#
# Usage:  scripts/mk_ext2_disk.sh [output.img] [size]
#         default: build/disk.img, 8M
#
# The image is *deterministic*: the same tree produces a byte-identical
# disk.img on every run (fixed filesystem UUID, fixed hash seed, fixed
# inode/superblock timestamps, normalised ownership).  That is what makes
# "make disk" reproducible for CI and for the S5 acceptance evidence.
#
# Contents (the acceptance self-test reads /etc/hostname):
#   /etc/hostname        "auroraos-ext2"
#   /hello.txt           hello marker
#   /docs/readme.txt     human-readable description
#
# Layout: classic ext2, 1 KiB blocks, 128-byte inodes, no incompatible
# features beyond FILETYPE, which is exactly what the kernel's ext2 driver
# supports (kernel/ext2.c refuses extents/64bit).
#
# Only build tools are used: mke2fs/debugfs/e2fsck (e2fsprogs) plus POSIX
# shell + python3 for the final superblock timestamp patch.  All file
# content is written by this script.
# ================================================================
set -eu

OUT=${1:-build/disk.img}
SIZE=${2:-8M}

# Fixed point in time for every timestamp (2026-01-01 01:01:01 UTC);
# expressed the way `touch -t` wants it (UTC) and as epoch seconds.
FIXED_DATE=202601010101
FIXED_EPOCH=1767229261
FIXED_UUID=11111111-2222-3333-4444-555555555555

for tool in mke2fs debugfs python3; do
    command -v "$tool" >/dev/null 2>&1 || {
        echo "mk_ext2_disk: required tool '$tool' not found" >&2
        exit 1
    }
done

OUTDIR=$(dirname "$OUT")
[ "$OUTDIR" = "." ] || mkdir -p "$OUTDIR"

STAGE=$(mktemp -d "${TMPDIR:-/tmp}/aurora_ext2_stage.XXXXXX")
CMDS="$STAGE/debugfs.cmds"
trap 'rm -rf "$STAGE"' EXIT INT TERM

# ---------------------------------------------------------------- content
mkdir -p "$STAGE/root/etc" "$STAGE/root/docs"
printf 'auroraos-ext2\n' > "$STAGE/root/etc/hostname"
printf 'Hello from the AuroraOS ext2 root disk.\n' > "$STAGE/root/hello.txt"
cat > "$STAGE/root/docs/readme.txt" <<'EOF'
AuroraOS 1.0 - ext2 root disk image
===================================

This disk is an ext2 filesystem produced by scripts/mk_ext2_disk.sh and
mounted as "/" when the kernel boots with the command line option

    root=ext2

Without that option the kernel keeps its historical in-memory ramfs root.

Evidence for this file is captured by scripts/verify_s5_ext2_root.sh,
which reads /etc/hostname and this file back over the serial shell.
EOF

# Deterministic ownership/mode/timestamps for every staged node.
# Directories must be traversable BEFORE files are touched (a broad
# chmod 644 would clear the directory execute bit and lock the staging
# tree out of the rest of this script).
find "$STAGE/root" -type d -exec chmod 755 {} +
find "$STAGE/root" -type f -exec chmod 644 {} +
find "$STAGE/root" -exec touch -h -t "$FIXED_DATE" {} +

# ---------------------------------------------------------------- mkfs
rm -f "$OUT"
SOURCE_DATE_EPOCH=$FIXED_EPOCH mke2fs -q -F -t ext2 -b 1024 -I 128 \
    -L AURORA_EXT2 \
    -U "$FIXED_UUID" \
    -E "hash_seed=$FIXED_UUID" \
    -d "$STAGE/root" "$OUT" "$SIZE"

# ------------------------------------------------- inode normalisation
# mke2fs stamps "now" into reserved inodes and the root directory; take it
# all back to the fixed point so two builds are byte-identical.  Ownership
# is forced to root:root so the image does not depend on the build user.
{
    for n in 1 2 3 4 5 6 7 8 9 10; do
        printf 'sif <%s> uid 0\n' "$n"
        printf 'sif <%s> gid 0\n' "$n"
        for f in atime ctime mtime; do
            printf 'sif <%s> %s @%s\n' "$n" "$f" "$FIXED_EPOCH"
        done
    done
    for p in / /lost+found /etc /etc/hostname /hello.txt /docs /docs/readme.txt; do
        printf 'sif %s uid 0\n' "$p"
        printf 'sif %s gid 0\n' "$p"
        for f in atime ctime mtime; do
            printf 'sif %s %s @%s\n' "$p" "$f" "$FIXED_EPOCH"
        done
    done
} > "$CMDS"
debugfs -w -f "$CMDS" "$OUT" > "$STAGE/debugfs.log" 2>&1 || {
    echo "mk_ext2_disk: debugfs failed:" >&2
    cat "$STAGE/debugfs.log" >&2
    exit 1
}

# ---------------------------------------- superblock timestamp patching
# debugfs' set_super_value date parsing is not reliable for the historical
# ext2 fields, so patch the four little-endian uint32 timestamps directly:
# s_mtime(+44), s_wtime(+48), s_lastcheck(+64), s_mkfs_time(+264) after the
# superblock at byte offset 1024.  (Self-written; no external editor.)
python3 - "$OUT" "$FIXED_EPOCH" <<'PY'
import struct
import sys

path, epoch = sys.argv[1], int(sys.argv[2])
with open(path, "r+b") as f:
    for off in (1024 + 44, 1024 + 48, 1024 + 64, 1024 + 264):
        f.seek(off)
        f.write(struct.pack("<I", epoch))
PY

# ---------------------------------------------------------------- check
if command -v e2fsck >/dev/null 2>&1; then
    e2fsck -fn "$OUT" > "$STAGE/e2fsck.log" 2>&1 || {
        echo "mk_ext2_disk: e2fsck -fn rejected the image:" >&2
        cat "$STAGE/e2fsck.log" >&2
        exit 1
    }
fi

# Prove the content is what the acceptance test expects.
GUEST_HOSTNAME=$(debugfs -R 'cat /etc/hostname' "$OUT" 2>/dev/null | head -1)
[ "$GUEST_HOSTNAME" = "auroraos-ext2" ] || {
    echo "mk_ext2_disk: /etc/hostname content mismatch ('$GUEST_HOSTNAME')" >&2
    exit 1
}

SUM=$(sha256sum "$OUT" | cut -d' ' -f1)
SIZE_BYTES=$(wc -c < "$OUT" | tr -d ' ')
echo "mk_ext2_disk: wrote $OUT (ext2, ${SIZE_BYTES} bytes, /etc/hostname=$GUEST_HOSTNAME)"
echo "mk_ext2_disk: sha256=$SUM"
