#!/bin/bash
set -e

echo "Updating apt..."
sudo apt update

# FIXED (v4.6.0): RPT-§16.2 — the install list lacked mtools, which
# grub-mkrescue needs to build the ISO, so a fresh environment created by
# this script failed at `make iso`.  qemu-utils provides qemu-img for the
# NVMe/disk test images.
# FIXED (v4.9.3): SQFS-DEP — squashfs-tools (mksquashfs) is also required by
# `make iso`, which ships build/aurora.sqfs as a Multiboot2 module.
echo "Installing build tools and utilities..."
sudo apt install -y build-essential binutils make gcc g++ nasm grub-pc-bin \
    grub-efi-amd64-bin \
    xorriso mtools qemu-system-x86 qemu-utils python3 python3-pip python3-yaml \
    squashfs-tools

# FIXED (v4.5.1): P2-17 — derive the repository path from the script
# location instead of hardcoding /mnt/d/自制操作系统.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_DIR="$(dirname "$SCRIPT_DIR")"

cat <<EOF
Notes:
- This installs native build tools. For the cross-compiler (x86_64-elf-gcc) you may build a cross-toolchain or install appropriate packages.
  Example suggestions:
    sudo apt install gcc-multilib binutils-multiarch
    or build a cross-compiler following osdev wiki.

- To build the project from WSL:
    cd "$PROJECT_DIR"
    make
    make run    # runs QEMU inside WSL
EOF

echo "WSL setup complete."
