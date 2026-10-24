#!/usr/bin/env bash
# =============================================================================
#  clean_generated.sh - remove generated/local artifacts from the work tree
# =============================================================================
#  Removes only untracked, regenerable files (logs, QEMU images, capture
#  dumps, compiler output, Python caches, built userspace binaries, ISO
#  staging).  It refuses to delete anything git tracks and anything that is
#  a source file, so it is safe to run on a dirty work tree.
#
#  Usage:
#      scripts/clean_generated.sh            # dry run: list what would go
#      scripts/clean_generated.sh --yes      # actually delete
#      scripts/clean_generated.sh --yes --iso  # also delete os.iso
#
#  Exit codes: 0 = success, 1 = refused/skipped something, 2 = bad usage.
#
#  NOTE (FIXED (v4.6.0): RPT-§16.3): the tracked junk that must be removed
#  with git (empty pf.c/kmalloc.c/gdt.c/gdt.h, Design-v0.2.md and the
#  generated kernel/ext2_image.c policy decision) is deliberately NOT
#  touched here: deleting tracked files is a reviewable `git rm` decision
#  for the maintainer, not a local cleanup side effect.
# =============================================================================

set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
ROOT="$(dirname "$SCRIPT_DIR")"
cd "$ROOT" || exit 1

APPLY=0
REMOVE_ISO=0
for arg in "$@"; do
    case "$arg" in
        --yes|-y) APPLY=1 ;;
        --iso)    REMOVE_ISO=1 ;;
        --help|-h)
            sed -n '2,32p' "$0" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *) echo "unknown argument: $arg" >&2; exit 2 ;;
    esac
done

# Candidate paths (files, directories or shell globs).  Everything here is
# generated or machine-local; nothing is a source file.
CANDIDATES=(
    # Root-level QEMU/compiler/test logs and command dumps
    "dbg_*.log"
    "build.log"
    "self_test_output.log"
    "smoke_output.log"
    "regression_output.log"
    "git_diff*.txt"
    "git_log.txt"
    "git_status.txt"
    "gcc_dbg.txt"
    "gcc_err.txt"
    "cc1_err.txt"
    "main_err.txt"
    "test_report.json"
    "net.pcap"
    "ovmf_vars.fd"
    # Test harness output directory (133 MB of ESP/OVMF images + logs)
    "scripts/logs"
    # AI assistant session logs
    ".workbuddy"
    # tools/ debug-script output and bytecode caches
    "tools/*.txt"
    "tools/__pycache__"
    "scripts/__pycache__"
    # Built userspace binaries (rebuilt by `make userspace`)
    "userspace/hello"
    "userspace/shell"
    "userspace/syscall_test"
    "userspace/dynhello"
    "userspace/libdyn.so"
    "userspace/ld-so/ld.so"
    "userspace/ld-so/ld-so.o"
    # ISO staging tree (recreated by `make iso`)
    "iso"
)

if [ "$REMOVE_ISO" -eq 1 ]; then
    CANDIDATES+=("os.iso")
fi

SKIPPED=0
DELETED=0

is_tracked() {
    git ls-files --error-unmatch -- "$1" >/dev/null 2>&1
}

remove_one() {
    local path="$1"
    if [ ! -e "$path" ]; then
        return 0
    fi
    case "$path" in
        *.c|*.h|*.S)
            echo "  REFUSE (source file): $path"
            return 1
            ;;
    esac
    if is_tracked "$path"; then
        echo "  REFUSE (git-tracked, handle with git rm): $path"
        return 1
    fi
    if [ "$APPLY" -eq 0 ]; then
        echo "  WOULD DELETE: $path"
        return 0
    fi
    rm -rf -- "$path" && echo "  deleted: $path"
}

echo "AuroraOS generated-artifact cleanup ($([ "$APPLY" -eq 1 ] && echo APPLY || echo DRY-RUN))"
echo "repository: $ROOT"
echo ""

# Expand globs safely (nullglob is not enabled: unmatched patterns are simply
# skipped by remove_one because they do not exist).
for pattern in "${CANDIDATES[@]}"; do
    for path in $pattern; do
        if remove_one "$path"; then
            DELETED=$((DELETED + 1))
        else
            SKIPPED=$((SKIPPED + 1))
        fi
    done
done

echo ""
if [ "$APPLY" -eq 0 ]; then
    echo "Dry run complete. Re-run with --yes to delete."
else
    echo "Done: $DELETED path(s) handled, $SKIPPED refused."
fi

# Tracked junk that requires a maintainer decision (git rm).  Printed for
# convenience; this script never deletes tracked files.
cat <<'EOF'

Tracked repository-hygiene items that need an explicit `git rm` (not done
by this script):
  kernel/pf.c kernel/kmalloc.c kernel/gdt.c kernel/gdt.h   (0-byte duplicates)
  Design-v0.2.md                                          (0-byte, unreferenced)
  kernel/ext2_image.c                                     (32k lines of generated
                                                           image data; decide
                                                           whether to keep it
                                                           tracked or generate)
EOF

if [ -n "${GITHUB_STEP_SUMMARY:-}" ]; then
    echo "Generated-artifact cleanup: $DELETED handled, $SKIPPED refused." >> "$GITHUB_STEP_SUMMARY"
fi

exit 0
