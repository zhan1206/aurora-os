#!/bin/bash
# Force-rebuild every object (header changes are not tracked by the project
# Makefile: it declares no header prerequisites, so an edited .h never
# triggers recompilation of the .c files that include it).
set -u
# FIXED (v4.6.0): RPT-§16.2 — derive the root from the script location.
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
cd "$(dirname "$SCRIPT_DIR")" || exit 1
rm -rf build
make -j"$(nproc)" 2>&1 | grep -E 'error|Error|warning|undefined' | head -30
echo "FORCE_BUILD_EXIT=${PIPESTATUS[0]}"
ls -l build/kernel.elf
