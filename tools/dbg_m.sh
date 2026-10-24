#!/bin/bash
# 复现 M 刷屏并打印调用者地址（临时诊断脚本）
# FIXED (v4.6.0): RPT-§16.3 — derive the repository root from this script
# instead of hardcoding the author's /mnt/d path; the log stays repo-local
# (dbg_run.log is gitignored) and can be overridden with AURORA_DBG_LOG.
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")/.." && pwd)" || exit 1
cd "$ROOT" || exit 1
LOG="${AURORA_DBG_LOG:-$ROOT/dbg_run.log}"
for i in 1 2 3; do
  rm -f "$LOG"
  timeout 200 qemu-system-x86_64 -m 256M -smp 1 -cpu max \
    -device virtio-net-pci,netdev=n0 -netdev user,id=n0 \
    -cdrom os.iso -display none \
    -serial "file:$LOG" -no-reboot > /dev/null 2>&1
  size=$(stat -c %s "$LOG" 2>/dev/null || echo 0)
  mruns=$(grep -o 'M\{20,\}' "$LOG" 2>/dev/null | wc -l)
  caller=$(grep -c 'M-CALLER' "$LOG" 2>/dev/null || echo 0)
  ready=$(grep -c 'System Ready' "$LOG" 2>/dev/null || echo 0)
  echo "--- run $i: ${size}B  M-runs=${mruns}  caller_marks=${caller}  ready=${ready}"
  grep -o 'M-CALLER ra0=[0-9a-f]* ra1=[0-9a-f]*' "$LOG" | head -3
done