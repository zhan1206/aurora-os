#!/bin/bash
# Resolve kernel addresses to symbols:  sym.sh <hexaddr> [<hexaddr> ...]
set -u
# FIXED (v4.6.0): RPT-§16.2 — no hardcoded author path; run from anywhere.
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
cd "$(dirname "$SCRIPT_DIR")" || exit 1
for a in "$@"; do
  echo "--- 0x$a ---"
  nm -n build/kernel.elf | awk -v t="$a" '
    BEGIN { tg = strtonum("0x" t) }
    { addr = strtonum("0x" $1)
      if (addr <= tg) { last = $0; lasta = addr } else { exit } }
    END { if (last != "") printf "nearest: %s   (+0x%x)\n", last, tg - lasta }
  '
done
