#!/bin/bash
set -u
cd /mnt/d/自制操作系统/.wt/kgdb || exit 1
echo "=== status before ==="
git status --short | head -30
git add -A
git -c user.name=AuroraOS -c user.email=aurora@localhost commit -m "wip(kgdb): S2 GDB RSP stub wired; real gdb attach/break/step/continue verified under KVM+TCG; verify script + 9 selftest checks" || true
echo "=== log ==="
git log --oneline -3
echo "=== status after ==="
git status --short | head -10
