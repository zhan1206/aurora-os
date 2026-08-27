#!/bin/bash
# AuroraOS v4.5.1 forensic-completion: independent -fsyntax-only sweep
# over every kernel .c translation unit with the same warning flags as
# the real build.  Writes NOTHING to build/ (safe to run while `make`
# is active); exits nonzero if any file fails.
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

CC="${1:-gcc}"
FLAGS="-ffreestanding -Wall -Wextra -Werror=comment -Werror=enum-conversion \
-Werror=sign-compare -Werror=type-limits -fno-pic -fstack-protector-strong \
-mno-sse -mgeneral-regs-only -mno-red-zone -Ikernel/include \
-std=gnu17 -DMODULE_SIGN_CHECK -DBUILD_DATE=\"x\" -DGIT_HASH=\"x\" \
-DBUILD_TYPE=\"release\""

total=0
failed=0
while IFS= read -r f; do
    total=$((total+1))
    if ! "$CC" $FLAGS -fsyntax-only "$f" 2>/tmp/sweep_err.txt; then
        failed=$((failed+1))
        echo "FAIL: $f"
        head -5 /tmp/sweep_err.txt | sed 's/^/    /'
    fi
done < <(find kernel -type f -name '*.c' | sort)

echo "syntax sweep: $((total-failed))/$total passed"
[ "$failed" -eq 0 ]
