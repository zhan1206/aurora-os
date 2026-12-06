#!/bin/bash
set -euo pipefail

# Paste into Ubuntu WSL shell and run.  The project directory is derived
# from the script location; set PROJECT_DIR explicitly only if you moved
# the script out of the repository.
# FIXED (v4.5.1): P2-17 — no hardcoded /mnt/d/自制操作系统 path.
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_DIR="${PROJECT_DIR:-$(dirname "$SCRIPT_DIR")}"

if [ ! -d "$PROJECT_DIR" ]; then
  echo -e "Project directory '$PROJECT_DIR' not found.\nSet PROJECT_DIR to the repository root and rerun."
  exit 1
fi

echo "Updating apt and installing build dependencies (requires sudo)..."
sudo apt update
# FIXED (v4.6.0): RPT-§16.2 — mtools and python3 are required by the
# iso/embed targets; they were missing, so `make iso` failed on a clean
# machine set up by this script.  qemu-utils provides qemu-img.
# FIXED (v4.9.3): SQFS-DEP — squashfs-tools (mksquashfs) is required by
# `make iso`/`make sqfs` as well.
sudo apt install -y build-essential binutils make gcc g++ nasm grub-pc-bin \
    grub-efi-amd64-bin \
    xorriso mtools qemu-system-x86 qemu-utils python3 python3-yaml \
    squashfs-tools

# Create simple wrappers for x86_64-elf-* if cross tools are not installed
for tool in gcc ld objcopy; do
  name="x86_64-elf-$tool"
  if ! command -v "$name" >/dev/null 2>&1; then
    echo "Creating wrapper for $name -> $tool"
    sudo tee /usr/local/bin/$name > /dev/null <<EOFWRAP
#!/bin/sh
exec $tool "\$@"
EOFWRAP
    sudo chmod +x /usr/local/bin/$name
  fi
done

cd "$PROJECT_DIR"
# FIXED (v4.6.0): the previous `make ...; if [ $? -ne 0 ]` could never run
# its failure branch under `set -e`; `if ! make` is the real check.
if ! make -j"$(nproc 2>/dev/null || echo 1)"; then
  echo "Build failed."
  exit 2
fi

echo "Build succeeded. Creating ISO and running QEMU (may open window)."
make run
