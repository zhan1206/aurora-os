#!/bin/bash
set -euo pipefail

# Build userspace, embed into kernel, and build kernel ISO.
# Run this inside WSL/Ubuntu or MSYS2 (with python3 available).
# FIXED (v4.5.0): P3-ROOT-PATH — the hardcoded /mnt/d/自制操作系统 path
# broke on any other machine/location; derive the root from the script.
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

# Build userspace
echo "Building userspace..."
cd userspace
make -f Makefile.user all
# FIXED (v4.5.1): P0-6-LDSO — build the dynamic linker as well.
make -C ld-so -f Makefile all
cd ..

# Embed hello, shell, the dynamic-link test chain (dynhello + libdyn.so
# + ld.so) into the kernel.
# FIXED (v4.5.1): P1-EMBED — one single multi-input call: the second
# invocation previously REGENERATED embedded_files.c from scratch and
# dropped /hello from the embedded set.
echo "Embedding userspace binaries into kernel..."
python3 scripts/embed_binary.py userspace/hello userspace/shell \
    userspace/syscall_test userspace/dynhello userspace/libdyn.so \
    userspace/ld-so/ld.so \
    kernel/embedded_files.c

# Build kernel + ISO.
# FIXED (v4.5.1): P0-ISO-STALE — this ran plain `make` (default goal
# = kernel.elf only, and before the .DEFAULT_GOAL fix it could even be
# a silent no-op).  os.iso was NEVER regenerated here, so every QEMU
# test silently booted the previous ISO.  Build the iso target so the
# bootable image always reflects the current sources.
echo "Building kernel..."
make -j1 iso

# Done
echo "Build complete. Generated os.iso"
