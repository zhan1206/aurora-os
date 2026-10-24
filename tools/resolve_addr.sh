#!/bin/bash
# 解析 M 刷屏调用者地址
# FIXED (v4.6.0): RPT-§16.3 — derive the root from the script location.
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")/.." && pwd)" || exit 1
cd "$ROOT" || exit 1
echo "=== toolchain ==="
ls /usr/local/bin | grep -i 'addr2line\|nm' || true
which addr2line nm objdump 2>/dev/null
echo "=== addr2line (elf) ==="
if command -v x86_64-elf-addr2line >/dev/null 2>&1; then
  A2L=x86_64-elf-addr2line
else
  A2L=addr2line
fi
$A2L -f -C -e build/kernel.elf 0x104be5 0x104be4 0x104be6
echo "=== nearest symbol ==="
if command -v x86_64-elf-nm >/dev/null 2>&1; then
  NM=x86_64-elf-nm
else
  NM=nm
fi
$NM -n build/kernel.elf | grep -i ' t \| T ' | awk '{print $1, $3}' | sort | awk 'strtonum("0x"$1) <= strtonum("0x104be5") {last=$0} END {print "last symbol <= 104be5:", last}'
echo "=== disassemble around ==="
if command -v x86_64-elf-objdump >/dev/null 2>&1; then
  x86_64-elf-objdump -d --start-address=0x104bc0 --stop-address=0x104c10 build/kernel.elf
fi