#!/bin/sh
# check_eol.sh — fail if any source file contains a CR (CRLF line endings).
#
# FIXED (v4.7.3): the 2026-10-30 audit found 88 text files with CRLF in a
# snapshot that also declared "LF everywhere" in .gitattributes.  On Linux a
# CRLF shell script dies with `set -u\r: invalid option` and CRLF Makefiles
# silently leak "\r" into command lines, so this is a real (if boring) build
# hazard, not cosmetics.  Run it in CI and before packaging a release.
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
    if LC_ALL=C grep -q "$(printf '\r')" "$f" 2>/dev/null; then
        echo "CRLF: $f" >&2
        bad=$((bad + 1))
    fi
done

if [ "$bad" -ne 0 ]; then
    echo "check_eol: $bad file(s) contain CR; run 'make normalize-eol' (or dos2unix)" >&2
    exit 1
fi
echo "check_eol: OK (no CR in tracked sources)"
