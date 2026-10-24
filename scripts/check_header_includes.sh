#!/bin/bash
# check_header_includes.sh - Own-header include hygiene (CI-008 / N-01)
#
# WIRED INTO CI (v4.5.2): scripts/ci_regression.sh runs this as a hard gate.
#
# This check is deliberately about ONE provable rule: if kernel/<base>.h
# exists and defines `struct <base>`, then kernel/<base>.c must include that
# header.  That is a real omission, so ANY occurrence fails.
#
# The previous heuristic ("the .c mentions `struct <base>` but does not
# include <base>.h") produced a dozen false positives on untouched kernel/*
# -- e.g. file.c legitimately uses `struct file` (defined in fs.h), not
# file.h.  Those are now reported as non-gating heuristic warnings only, and
# are printed only when CHECK_VERBOSE=1 (the summary count is always printed).
#
# Environment: CHECK_VERBOSE=1 prints the per-file heuristic WARN lines.
#
# Exit codes: 0 = clean, 1 = proven own-header omission(s), 2 = env error.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
KERNEL_DIR="$PROJECT_ROOT/kernel"
VERBOSE="${CHECK_VERBOSE:-0}"

if [ ! -d "$KERNEL_DIR" ]; then
    echo "ERROR: kernel/ directory not found under $PROJECT_ROOT" >&2
    exit 2
fi

echo "=== Checking header includes ==="
WARNINGS=0
FAILURES=0

for src in "$KERNEL_DIR"/*.c; do
    [ -f "$src" ] || continue
    base="$(basename "$src" .c)"

    # Only files that actually talk about `struct <base>` are candidates.
    grep -q "struct ${base}" "$src" 2>/dev/null || continue

    # Is there a same-named header that *defines* the struct?
    own_hdr=""
    while IFS= read -r hdr; do
        [ -n "$hdr" ] || continue
        if grep -qE "struct[[:space:]]+${base}[[:space:]]*\{" "$hdr" 2>/dev/null; then
            own_hdr="$hdr"
            break
        fi
    done < <(find "$KERNEL_DIR" -type f -name "${base}.h" 2>/dev/null | sort)

    if [ -z "$own_hdr" ]; then
        if [ "$VERBOSE" = "1" ]; then
            echo "  WARN: $base.c mentions struct $base; no ${base}.h defines it (heuristic, not gated)"
        fi
        WARNINGS=$((WARNINGS + 1))
        continue
    fi

    # The include may use a path prefix (e.g. "include/hid_event.h").
    if ! grep -qE "#include[[:space:]]*[<\"][^>\"]*${base}\.h[>\"]" "$src" 2>/dev/null; then
        echo "  FAIL: $base.c uses struct $base but does not include ${base}.h"
        FAILURES=$((FAILURES + 1))
    fi
done

if [ "$FAILURES" -gt 0 ]; then
    echo "FAIL: $FAILURES proven own-header omission(s) found."
    exit 1
fi
echo "PASS: Header include check complete (0 own-header omissions, ${WARNINGS} non-gating heuristic warning(s))."
exit 0
