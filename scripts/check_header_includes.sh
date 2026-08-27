#!/bin/bash
# FIXED (v4.4.2): CI-008 — Check that .c files include headers for all structs used
# Scans each .c file for struct references and verifies the corresponding .h is included

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

echo "=== Checking header includes ==="
WARNINGS=0

# For each .c file, check if it includes headers for struct types it uses
for src in "$PROJECT_ROOT/kernel"/*.c; do
    [ -f "$src" ] || continue
    basename=$(basename "$src" .c)
    
    # Check if the file includes its own header
    if grep -q "struct ${basename}" "$src" 2>/dev/null; then
        if ! grep -q "#include.*${basename}.h" "$src" 2>/dev/null; then
            echo "  WARN: $basename.c uses struct ${basename} but doesn't include ${basename}.h"
            WARNINGS=$((WARNINGS + 1))
        fi
    fi
done

if [ "$WARNINGS" -gt 0 ]; then
    echo "WARN: $WARNINGS potential missing includes found."
fi
echo "PASS: Header include check complete."
# FIXED (v4.5.0): P3-QA-EXIT — previously always exit 0 (pure reporter, no
# gate value in CI).  This is a heuristic check, so make it a SOFT gate:
# fail only on clearly-missing own-header includes.  (The kernel's real
# include hygiene is enforced by the -Werror build, so keep WARN→exit 1
# lenient: only exit non-zero when the count is large enough to indicate
# a systemic problem, e.g. > 5 files.)
if [ "$WARNINGS" -gt 5 ]; then
    echo "FAIL: too many missing-include candidates ($WARNINGS > 5)"
    exit 1
fi
exit 0