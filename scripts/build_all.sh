#!/bin/bash
set -euo pipefail

# Build userspace, embed into kernel, and build kernel ISO.
# Run this inside WSL/Ubuntu or MSYS2 (with python3 available).
# FIXED (v4.5.0): P3-ROOT-PATH — the hardcoded /mnt/d/自制操作系统 path
# broke on any other machine/location; derive the root from the script.
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

# FIXED (v4.6.0): RPT-§16.2 — this script used to drive the legacy
# userspace/Makefile.user + ld-so/Makefile pair, a third divergent copy of
# the user-space rules.  The root Makefile is the single authoritative
# entry point (same targets CI/release use), so delegate to it.
echo "Building userspace..."
make userspace

echo "Embedding userspace binaries into kernel..."
make embed

# Build kernel + ISO.
# FIXED (v4.5.1): P0-ISO-STALE — this ran plain `make` (default goal =
# kernel.elf only), so os.iso was NEVER regenerated here and every QEMU
# test silently booted the previous ISO.  Build the iso target so the
# bootable image always reflects the current sources.
echo "Building kernel and ISO..."
make iso

# Done
echo "Build complete. Generated os.iso"
