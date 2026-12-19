#!/bin/bash
# AuroraOS v4.5.1 forensic-completion: independent -fsyntax-only sweep
# over every kernel .c translation unit with the same warning flags as
# the real build.  Writes NOTHING to build/ (safe to run while `make`
# is active); exits nonzero if any file fails.
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

CC="${1:-gcc}"
# FIXED (v4.14.0): kernel/tz.c includes the generated localtime_tzif.h, which
# only exists in $(BUILDDIR) after a build (Makefile passes -I$(BUILDDIR) for
# tz.o).  The sweep ran from a clean tree used to fail on that generated
# header alone (89/90) although the real build was fine.  Generate a private
# copy in a temp directory (still writing nothing to build/) and add it to the
# include path, matching the real compilation flags for every translation unit.
TZINC="$(mktemp -d "${TMPDIR:-/tmp}/aurora_syntax.XXXXXX")" || exit 2
trap 'rm -rf "$TZINC"' EXIT
python3 scripts/gen_localtime.py --binary "$TZINC/localtime.tzif" \
    --header "$TZINC/localtime_tzif.h" >/dev/null || {
    echo "syntax sweep: could not generate localtime_tzif.h" >&2
    exit 2
}
FLAGS="-ffreestanding -Wall -Wextra -Werror=comment -Werror=enum-conversion \
-Werror=sign-compare -Werror=type-limits -fno-pic -fstack-protector-strong \
-mno-sse -mgeneral-regs-only -mno-red-zone -Ikernel/include -I$TZINC \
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
