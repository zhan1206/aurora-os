#!/bin/sh
# check_eol.sh — fail if any tracked source file contains a CR (CRLF endings).
#
# FIXED (v4.7.3): the 2026-10-30 audit found 88 text files with CRLF in a
# snapshot that declared "LF everywhere" in .gitattributes.  On Linux a CRLF
# shell script dies with `set -u\r: invalid option` and CRLF Makefiles leak
# "\r" into command lines.
#
# FIXED (v4.7.6): the original detector used `grep "$(printf '\r')"`, which
# reported OK while files were in fact CRLF — the gate was blind.  awk's
# "\r" escape is not portable either (mawk treats it as a literal).  This
# version compares byte counts before/after `tr -d '\r'`, which uses only
# POSIX primitives that behave identically everywhere.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$ROOT" || exit 1

bad=0
for f in $(git ls-files 2>/dev/null || find . -type f -not -path './.git/*' -not -path './build/*'); do
    case "$f" in
        *.c|*.h|*.S|*.s|*.ld|*.lds|*.md|*.sh|*.py|*.cfg|*.json|*.yml|*.yaml|*.txt|Makefile|Dockerfile|.gitattributes|.gitignore) ;;
        *) continue ;;
    esac
    [ -f "$f" ] || continue
    total=$(wc -c < "$f" | tr -d ' ')
    stripped=$(LC_ALL=C tr -d '\r' < "$f" | wc -c | tr -d ' ')
    if [ "$total" != "$stripped" ]; then
        echo "CRLF: $f" >&2
        bad=$((bad + 1))
    fi
done

if [ "$bad" -ne 0 ]; then
    echo "check_eol: $bad file(s) contain CR; run 'make normalize-eol' (or dos2unix)" >&2
    exit 1
fi
echo "check_eol: OK (no CR in tracked sources)"
