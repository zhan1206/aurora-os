#!/bin/bash
# 解析 ra0=0x14ccb9 所属函数
# FIXED (v4.6.0): RPT-§16.3 — derive the root from the script location.
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")/.." && pwd)" || exit 1
cd "$ROOT" || exit 1
A2L=$(command -v x86_64-elf-addr2line || command -v addr2line)
NM=$(command -v x86_64-elf-nm || command -v nm)
OBJ=$(command -v x86_64-elf-objdump || command -v objdump)
echo "=== addr2line ==="
$A2L -f -C -e build/kernel.elf 0x14ccb9 0x104be5
echo "=== symbol containing 0x14ccb9 ==="
$NM -n build/kernel.elf | awk '{print $1, $3}' | sort | awk 'strtonum("0x"$1) <= strtonum("0x14ccb9") {last=$0} END {print "last:", last}'
echo "=== disasm 0x14cc90-0x14cce0 ==="
$OBJ -d --start-address=0x14cc90 --stop-address=0x14cce0 build/kernel.elf