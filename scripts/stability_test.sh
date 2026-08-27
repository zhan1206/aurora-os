#!/bin/bash
# QEMU stability test: 3 runs, count page faults
# FIXED (v4.5.1): P2-17 — derive the repo root from the script location.
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || exit 1
make iso > build/iso8.log 2>&1
echo "ISO_EXIT=$?"
for i in 1 2 3; do
  timeout 40 qemu-system-x86_64 -m 256M -cdrom os.iso -nographic -no-reboot > build/qemu_run${i}.log 2>&1
  PFS=$(grep -c "Page fault" build/qemu_run${i}.log || true)
  LINES=$(wc -l < build/qemu_run${i}.log)
  echo "RUN${i} faults=${PFS} lines=${LINES}"
done
echo "--- last run tail ---"
tail -8 build/qemu_run3.log
