#!/bin/bash
set -euo pipefail

# Install prerequisites (requires sudo)
# FIXED (v4.6.0): RPT-§16.2 — mtools (grub-mkrescue) and python3-yaml were
# missing, so the ISO build could fail on a freshly provisioned machine.
# FIXED (v4.9.3): SQFS-DEP — squashfs-tools (mksquashfs) is required by the
# ISO target as well.
sudo apt update
sudo apt install -y build-essential binutils make gcc g++ nasm grub-pc-bin \
    grub-efi-amd64-bin \
    xorriso mtools qemu-system-x86 qemu-utils python3 python3-yaml \
    squashfs-tools

# FIXED (v4.5.1): P2-17 — derive the repository path from the script
# location instead of hardcoding /mnt/d/自制操作系统.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_DIR="$(dirname "$SCRIPT_DIR")"
if [ ! -d "$PROJECT_DIR" ]; then
  echo "Project directory not found: $PROJECT_DIR"
  exit 1
fi

cd "$PROJECT_DIR"

# Build userspace, embed and build kernel
./scripts/build_all.sh

# Run QEMU with serial attached
if [ -f os.iso ]; then
  echo "Starting QEMU (serial -> this terminal). Press Ctrl-A X to quit qemu-nox or use Ctrl-C."
  # FIXED (v4.6.0): RPT-§16.2 — match the Makefile `run` target (-cpu max,
  # -no-reboot, 256M) so the debug run exercises the same CPU features.
  qemu-system-x86_64 -m 256M -cpu max -cdrom os.iso -serial stdio \
    -display none -no-reboot
else
  echo "os.iso not found after build"
  exit 1
fi
