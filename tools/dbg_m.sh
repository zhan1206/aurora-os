#!/bin/bash
# 复现 M 刷屏并打印调用者地址（临时诊断脚本）
cd /mnt/d/自制操作系统 || exit 1
for i in 1 2 3; do
  rm -f dbg_run.log
  timeout 200 qemu-system-x86_64 -m 256M -smp 1 -cpu max \
    -device virtio-net-pci,netdev=n0 -netdev user,id=n0 \
    -cdrom os.iso -display none \
    -serial file:/mnt/d/自制操作系统/dbg_run.log -no-reboot > /dev/null 2>&1
  size=$(stat -c %s dbg_run.log 2>/dev/null || echo 0)
  mruns=$(grep -o 'M\{20,\}' dbg_run.log 2>/dev/null | wc -l)
  caller=$(grep -c 'M-CALLER' dbg_run.log 2>/dev/null || echo 0)
  ready=$(grep -c 'System Ready' dbg_run.log 2>/dev/null || echo 0)
  echo "--- run $i: ${size}B  M-runs=${mruns}  caller_marks=${caller}  ready=${ready}"
  grep -o 'M-CALLER ra0=[0-9a-f]* ra1=[0-9a-f]*' dbg_run.log | head -3
done