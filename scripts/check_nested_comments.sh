#!/bin/bash
# check_nested_comments.sh - Detect malformed C comments (CI-007 / N-03)
#
# The original version only looked for one narrow single-line pattern
# (`* ... /* ... */`) inside kernel/ and therefore missed the real bug
# class: a block comment terminated twice.  arch/aarch64/arch_init.c and
# arch/loongarch64/arch_init.c:15 each had an accidental early `*/` in the
# header comment text plus the real terminator, leaving a stray `*/` token
# on the following line -- a hard syntax error in every C compiler.
#
# This version walks kernel/, arch/ and boot/ with a small comment state
# machine (strings and character literals are skipped, `//` is honoured)
# and reports:
#   * a nested `/*` while already inside a block comment
#   * a stray `*/` outside any comment (the N-03 bug above)
#   * a block comment still open at end of file
#
# Exit codes: 0 = clean, 1 = malformed comments found, 2 = environment error.
# python3 is already a build/CI dependency (scripts/embed_binary.py,
# scripts/regression_test.py); the scan itself stays cheap (< 0.2 s).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

if ! command -v python3 >/dev/null 2>&1; then
    echo "ERROR: python3 is required for the comment structure check" >&2
    exit 2
fi

echo "=== Checking C comment structure (nested / stray / unterminated) ==="
python3 - "$PROJECT_ROOT" <<'PY'
import os
import sys

ROOTS = ("kernel", "arch", "boot")
EXTENSIONS = (".c", ".h", ".S")


def scan_file(path):
    """Return [(lineno, message), ...] for malformed comments in path."""
    with open(path, "r", encoding="utf-8", errors="replace") as handle:
        text = handle.read()

    errors = []
    state = "code"          # code | block | line
    lineno = 1
    block_start = 0
    i = 0
    length = len(text)

    while i < length:
        ch = text[i]

        if ch == "\n":
            lineno += 1
            if state == "line":
                state = "code"
            i += 1
            continue

        if state == "block":
            if ch == "*" and i + 1 < length and text[i + 1] == "/":
                state = "code"
                i += 2
            elif ch == "/" and i + 1 < length and text[i + 1] == "*":
                errors.append((lineno, "nested '/*' inside a block comment"))
                i += 2
            else:
                i += 1
            continue

        if state == "line":
            i += 1
            continue

        # --- code state ---
        if ch == "/" and i + 1 < length and text[i + 1] == "/":
            state = "line"
            i += 2
        elif ch == "/" and i + 1 < length and text[i + 1] == "*":
            state = "block"
            block_start = lineno
            i += 2
        elif ch == "*" and i + 1 < length and text[i + 1] == "/":
            errors.append((lineno, "stray '*/' outside any comment"))
            i += 2
        elif ch in ('"', "'"):
            quote = ch
            i += 1
            while i < length:
                if text[i] == "\\":
                    i += 2
                    continue
                if text[i] == "\n":
                    break
                if text[i] == quote:
                    i += 1
                    break
                i += 1
        else:
            i += 1

    if state == "block":
        errors.append((block_start, "unterminated block comment (opened here)"))

    return errors


def main():
    project_root = sys.argv[1]
    total = 0
    scanned = 0

    for rel_root in ROOTS:
        root = os.path.join(project_root, rel_root)
        if not os.path.isdir(root):
            continue
        for dirpath, dirnames, filenames in os.walk(root):
            dirnames.sort()
            for name in sorted(filenames):
                if not name.endswith(EXTENSIONS):
                    continue
                path = os.path.join(dirpath, name)
                rel = os.path.relpath(path, project_root).replace(os.sep, "/")
                scanned += 1
                for lineno, message in scan_file(path):
                    print("  %s:%d: %s" % (rel, lineno, message))
                    total += 1

    if total:
        print("FAIL: %d malformed comment(s) in %d file(s) scanned."
              % (total, scanned))
        return 1
    print("PASS: %d files scanned, no malformed comments found." % scanned)
    return 0


if __name__ == "__main__":
    sys.exit(main())
PY
