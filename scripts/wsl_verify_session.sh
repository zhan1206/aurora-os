#!/bin/bash
# One-shot WSL verification: full build (userspace embed + kernel) then the
# interactive userspace-shell test.  Logs live under build/ (persistent).
set -x
# FIXED (v4.5.1): P2-17 — derive the root from the script location.
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || exit 1

echo "=== PHASE A: build ==="
if bash scripts/build_all.sh; then
    echo "=== BUILD OK ==="
else
    echo "=== BUILD FAILED ==="
    exit 1
fi

echo "=== PHASE B: ushell test ==="
bash scripts/ushell_test.sh
echo "=== SESSION VERIFY DONE ==="
