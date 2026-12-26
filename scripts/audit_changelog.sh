#!/bin/bash
# audit_changelog.sh - consistency audit for version/changelog/README
#
# Real checks (the job fails when any of them fails):
#   1. kernel/include/version.h defines AURORAOS_VERSION as vX.Y.Z;
#   2. CHANGELOG.md has a matching "## vX.Y.Z" section (version, not just
#      the number somewhere in the file);
#   3. README.md's version badge points at the same vX.Y.Z;
#   4. no source annotation claims a version *newer* than version.h
#      ("FIXED (vX.Y.Z)" drift is how this tree ended up reporting four
#      different versions at once).
#
# Informational only (never fails the build): git tag count vs the number
# of released versions recorded in CHANGELOG.md -- tags are a hosting
# decision and their absence is not a code defect.
#
# FIXED (v4.6.0): RPT-§16.4 — the old script compared the number of
# `static void test_` *functions* with the README test *assertion* badge
# (two different units) and only did so when the badge was written as
# "N+", so it either failed wrongly or checked nothing at all.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
cd "$PROJECT_ROOT"

ISSUES=0
VERSION_H="kernel/include/version.h"
CHANGELOG="CHANGELOG.md"
README="README.md"

fail() { echo "  FAIL: $*"; ISSUES=$((ISSUES + 1)); }
ok()   { echo "  OK:   $*"; }

echo "=== Auditing version / CHANGELOG consistency ==="

for f in "$VERSION_H" "$CHANGELOG" "$README"; do
    if [ ! -f "$f" ]; then
        echo "FAIL: required file missing: $f"
        exit 1
    fi
done

# 1. Version from the single source of truth.
VERSION=$(sed -n 's/^#define[[:space:]]\{1,\}AURORAOS_VERSION[[:space:]]\{1,\}"AuroraOS \(v[0-9][0-9.]*\)".*/\1/p' \
    "$VERSION_H" | head -1)
if [ -z "$VERSION" ]; then
    fail "$VERSION_H has no parseable AURORAOS_VERSION \"AuroraOS vX.Y.Z\""
    echo "FAIL: cannot audit without a version string."
    exit 1
fi
ok "version.h version: $VERSION"

# 2. CHANGELOG must contain that exact section heading.
if grep -qE "^## ${VERSION//./\\.}([[:space:]]|$)" "$CHANGELOG"; then
    ok "CHANGELOG has a '## ${VERSION}' section"
else
    fail "CHANGELOG.md has no '## ${VERSION}' section (version drift)"
fi

# 3. README version badge (if present) must match.
if grep -qE "badge/version-" "$README"; then
    BADGE_VERSION=$(grep -oE 'badge/version-v[0-9]+\.[0-9]+\.[0-9]+' "$README" | head -1 \
        | sed 's|badge/version-||')
    if [ "$BADGE_VERSION" = "$VERSION" ]; then
        ok "README version badge: $BADGE_VERSION"
    else
        fail "README version badge is $BADGE_VERSION but version.h says $VERSION"
    fi
else
    echo "  NOTE: README has no version badge; skipping badge check"
fi

# 4. No source annotation may claim a version newer than version.h.
#
# v0.0.1 is the first public release and restarts the numbering: the
# development series ended at v4.15.1, and its "FIXED (v4.x)" annotations
# stay in the source as history.  So the rule is per series now:
#   - an annotation whose major equals the current major must be <= current;
#   - an annotation from the frozen development series (major 4) must be
#     <= the last development version (v4.15.1);
#   - any other major is an unknown series and fails.
CURRENT_NUM="${VERSION#v}"
CURRENT_MAJOR="${CURRENT_NUM%%.*}"
LEGACY_ANNOTATION_MAX="4.15.1"
ANNOTATION_VERSIONS=$(grep -rhoE 'FIXED \(v[0-9]+\.[0-9]+\.[0-9]+\)' \
    kernel arch boot userspace modules 2>/dev/null \
    | grep -oE 'v[0-9]+\.[0-9]+\.[0-9]+' | sort -uV || true)
if [ -z "$ANNOTATION_VERSIONS" ]; then
    echo "  NOTE: no FIXED (vX.Y.Z) annotations found"
else
    NEWEST=$(printf '%s\n' "$ANNOTATION_VERSIONS" | tail -1)
    ANNOTATION_PROBLEM=""
    while IFS= read -r ann; do
        [ -z "$ann" ] && continue
        num="${ann#v}"
        major="${num%%.*}"
        if [ "$major" = "$CURRENT_MAJOR" ]; then
            if [ "$(printf '%s\n%s\n' "$CURRENT_NUM" "$num" | sort -V | tail -1)" != "$CURRENT_NUM" ]; then
                ANNOTATION_PROBLEM="source annotation $ann is newer than version.h $VERSION"
                break
            fi
        elif [ "$major" = "4" ]; then
            if [ "$(printf '%s\n%s\n' "$LEGACY_ANNOTATION_MAX" "$num" | sort -V | tail -1)" != "$LEGACY_ANNOTATION_MAX" ]; then
                ANNOTATION_PROBLEM="development-series annotation $ann is newer than the frozen v$LEGACY_ANNOTATION_MAX"
                break
            fi
        else
            ANNOTATION_PROBLEM="source annotation $ann belongs to an unknown series (current major $CURRENT_MAJOR)"
            break
        fi
    done <<< "$ANNOTATION_VERSIONS"
    if [ -n "$ANNOTATION_PROBLEM" ]; then
        fail "$ANNOTATION_PROBLEM"
    else
        ok "source annotations within bounds: newest $NEWEST (current $VERSION, frozen dev series <= v$LEGACY_ANNOTATION_MAX)"
    fi
fi

# Informational: tags vs recorded releases.
if command -v git >/dev/null 2>&1 && git rev-parse --git-dir >/dev/null 2>&1; then
    GIT_TAGS=$(git tag -l 'v*' | wc -l | tr -d ' ')
    CHANGELOG_VERSIONS=$(grep -cE '^## v[0-9]+\.' "$CHANGELOG" || true)
    # v4.9.3: the main file keeps only the newest release; the rest lives in
    # the archive, so count both or the note reads as "1 release ever".
    ARCHIVE="$(dirname "$CHANGELOG")/docs/release-notes/CHANGELOG-archive.md"
    if [ -f "$ARCHIVE" ]; then
        ARCHIVE_VERSIONS=$(grep -cE '^## v[0-9]+\.' "$ARCHIVE" || true)
        echo "  NOTE: git tags: ${GIT_TAGS}, CHANGELOG sections: ${CHANGELOG_VERSIONS} current + ${ARCHIVE_VERSIONS} archived"
    else
        echo "  NOTE: git tags: ${GIT_TAGS}, CHANGELOG release sections: ${CHANGELOG_VERSIONS}"
    fi
fi

if [ "$ISSUES" -ne 0 ]; then
    echo "FAIL: $ISSUES version/changelog inconsistency(ies) found."
    exit 1
fi

echo "PASS: version and CHANGELOG are consistent."
exit 0
