#!/bin/bash
# ================================================================
# verify_s5_ext2_root.sh - acceptance test for S5 "ext2 root disk"
# (docs/ROADMAP.md（1.0 差距清单） S5).
#
# Acceptance criteria checked:
#   1. `make disk` produces a valid, deterministic ext2 disk.img carrying
#      /etc/hostname, /hello.txt and /docs/readme.txt;
#   2. `make iso KCMDLINE="root=ext2"` puts the parameter into the GRUB
#      menu entry;
#   3. booting with -drive file=disk.img,format=raw,if=virtio mounts the
#      ext2 image as "/" ("fs: ext2 mounted from vda") and the kernel
#      self-test confirms the root superblock and /etc/hostname content;
#   4. the files are readable from the running system over the serial
#      shell (real VFS reads, not just the kernel's own check);
#   5. regression: the default boot (no parameter) still uses the
#      in-memory ramfs root and never mounts the disk.
#
# Usage:  scripts/verify_s5_ext2_root.sh
# Env:    AURORA_ACCEL=kvm|tcg   (default: tcg, portable CI)
#         AURORA_VERIFY_TIMEOUT   per-boot budget in seconds (default 480)
# Exit:   0 only when every criterion passed; prints RESULT: PASS/FAIL.
# ================================================================
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
ROOT="$(dirname "$SCRIPT_DIR")"
cd "$ROOT" || { echo "RESULT: FAIL (cannot cd to $ROOT)"; exit 2; }

ISO="${AURORA_ISO:-os.iso}"
DISK="build/disk.img"
WORK="$(mktemp -d /tmp/verify_s5.XXXXXX)" || { echo "RESULT: FAIL (mktemp)"; exit 2; }
BOOT_LOG="$WORK/boot_ext2.log"
DEF_BOOT_LOG="$WORK/boot_default.log"
SHELL_LOG="$WORK/shell.log"
SHELL_RAW="$WORK/shell_raw.log"
QEMU="${QEMU:-qemu-system-x86_64}"

ACCEL="${AURORA_ACCEL:-tcg}"
case "$ACCEL" in
    kvm) QEMU_ACCEL=(-accel kvm -cpu max);              SHELL_ACCEL="kvm" ;;
    tcg) QEMU_ACCEL=(-accel tcg,thread=multi -cpu max); SHELL_ACCEL="tcg,thread=multi" ;;
    *)   QEMU_ACCEL=(-accel "$ACCEL" -cpu max);         SHELL_ACCEL="$ACCEL" ;;
esac
TIMEOUT="${AURORA_VERIFY_TIMEOUT:-480}"

FAILS=0
fail() { echo "  [FAIL] $*"; FAILS=$((FAILS + 1)); }
pass() { echo "  [PASS] $*"; }
info() { echo "  ....  $*"; }

QEMU_PID=""
cleanup() {
    if [ -n "$QEMU_PID" ] && kill -0 "$QEMU_PID" 2>/dev/null; then
        kill -9 "$QEMU_PID" 2>/dev/null || true
        wait "$QEMU_PID" 2>/dev/null || true
    fi
    rm -rf "$WORK"
}
trap cleanup EXIT

# boot_and_poll <log> <qemu args...>: boot, wait for a terminal self-test
# verdict, kill QEMU.  Returns 0 when a verdict line was found.
boot_and_poll() {
    local log="$1"; shift
    rm -f "$log"
    "$QEMU" -m 256M -no-reboot -display none "${QEMU_ACCEL[@]}" \
        -smp 1 "$@" -serial "file:$log" >"$WORK/qemu_stderr.log" 2>&1 &
    QEMU_PID=$!
    local deadline=$(( $(date +%s) + TIMEOUT ))
    while [ "$(date +%s)" -lt "$deadline" ]; do
        if grep -aqE 'All Tests Passed|Selftest FAILED|KERNEL PANIC|MCS LOCK PANIC' "$log" 2>/dev/null; then
            sleep 0.3
            kill -9 "$QEMU_PID" 2>/dev/null || true
            wait "$QEMU_PID" 2>/dev/null || true
            QEMU_PID=""
            return 0
        fi
        kill -0 "$QEMU_PID" 2>/dev/null || break
        sleep 0.2
    done
    kill -9 "$QEMU_PID" 2>/dev/null || true
    wait "$QEMU_PID" 2>/dev/null || true
    QEMU_PID=""
    return 1
}

grep_log() { grep -aqE "$2" "$1" 2>/dev/null; }

echo "=== S5 ext2 root acceptance (accel=$ACCEL, timeout=${TIMEOUT}s) ==="

# ------------------------------------------------------ build + disk.img
info "building kernel and ISO (make -j8 WERROR=1, make iso)"
if [ ! -f build/kernel.elf ]; then
    make -j8 WERROR=1 >"$WORK/build.log" 2>&1 || {
        tail -20 "$WORK/build.log"; echo "RESULT: FAIL (kernel build failed)"; exit 1
    }
fi
make disk >"$WORK/disk.log" 2>&1 || {
    tail -20 "$WORK/disk.log"; echo "RESULT: FAIL (make disk failed)"; exit 1
}
[ -f "$DISK" ] && pass "make disk produced $DISK" || fail "make disk did not produce $DISK"

# The disk must be a real ext2 filesystem with the expected content.
if command -v debugfs >/dev/null 2>&1; then
    HOSTNAME_CONTENT=$(debugfs -R 'cat /etc/hostname' "$DISK" 2>/dev/null | head -1)
    if [ "$HOSTNAME_CONTENT" = "auroraos-ext2" ]; then
        pass "disk.img is ext2 and /etc/hostname is 'auroraos-ext2'"
    else
        fail "disk.img /etc/hostname content unexpected ('$HOSTNAME_CONTENT')"
    fi
    if debugfs -R 'cat /docs/readme.txt' "$DISK" 2>/dev/null | grep -q 'AuroraOS 1.0 - ext2 root disk image'; then
        pass "disk.img carries /docs/readme.txt"
    else
        fail "disk.img is missing /docs/readme.txt"
    fi
else
    info "debugfs not available; skipping raw image content checks"
fi
if command -v e2fsck >/dev/null 2>&1; then
    if e2fsck -fn "$DISK" >"$WORK/e2fsck.log" 2>&1; then
        pass "e2fsck reports the disk image clean"
    else
        fail "e2fsck rejected the disk image"
        tail -10 "$WORK/e2fsck.log"
    fi
fi

# Determinism: two independent builds must be byte-identical.
sleep 1
sh scripts/mk_ext2_disk.sh "$WORK/disk_a.img" >"$WORK/mk_a.log" 2>&1
sleep 1
sh scripts/mk_ext2_disk.sh "$WORK/disk_b.img" >"$WORK/mk_b.log" 2>&1
if cmp -s "$WORK/disk_a.img" "$WORK/disk_b.img"; then
    pass "mk_ext2_disk.sh is deterministic (two builds byte-identical, sha256 $(sha256sum "$WORK/disk_a.img" | cut -d' ' -f1))"
else
    fail "mk_ext2_disk.sh is not deterministic (two builds differ)"
fi

# --------------------------------------- ISO with the root=ext2 parameter
info 'rebuilding ISO with KCMDLINE="root=ext2"'
make iso KCMDLINE="root=ext2" >"$WORK/iso.log" 2>&1 || {
    tail -20 "$WORK/iso.log"; echo "RESULT: FAIL (make iso KCMDLINE=root=ext2 failed)"; exit 1
}
if grep -aq 'multiboot2 /boot/kernel.elf root=ext2' iso/boot/grub/grub.cfg; then
    pass "GRUB menu entry carries the root=ext2 kernel command line"
else
    fail "GRUB menu entry does not carry root=ext2"
fi

# --------------------------------------------- boot 1: root=ext2 + disk
# FIXED (v4.15.1): P2-6 — booting root=ext2 mounts the image read-write and
# its timezone init writes /etc/localtime; attach a private copy so the
# deterministic build/disk.img artifact (sha256 37095a9d...) is never
# mutated by the acceptance run.
BOOT_DISK="$WORK/disk-boot.img"
cp "$DISK" "$BOOT_DISK" || { echo "RESULT: FAIL (cannot copy $DISK)"; exit 1; }
info "booting $ISO with -drive file=$BOOT_DISK,format=raw,if=virtio (root=ext2)"
if boot_and_poll "$BOOT_LOG" -cdrom "$ISO" -drive "file=$BOOT_DISK,format=raw,if=virtio"; then
    VERDICT=$(grep -aE 'All Tests Passed|Selftest FAILED|KERNEL PANIC' "$BOOT_LOG" | tail -1)
    info "verdict: $VERDICT"
    case "$VERDICT" in
        *"All Tests Passed"*) pass "kernel self-test suite passed on the ext2-root boot" ;;
        *) fail "ext2-root boot did not pass the self-test suite" ;;
    esac
else
    fail "no self-test verdict within ${TIMEOUT}s on the ext2-root boot"
fi

check_boot() {
    local pattern="$1" what="$2"
    if grep_log "$BOOT_LOG" "$pattern"; then pass "$what"; else fail "$what (missing /$pattern/)"; fi
}
check_boot 'root=ext2 requested; mounting ext2 from disk' \
    "boot log: root=ext2 request parsed and virtio-blk disk found"
check_boot 'journal/fsck skipped for disk root' \
    "boot log: journal/fsck deliberately skipped for the disk root (documented)"
check_boot "VFS: mounted root fs 'ext2'" \
    "boot log: VFS mounted an ext2 root filesystem"
check_boot 'fs: ext2 mounted from vda' \
    "boot log: 'fs: ext2 mounted from vda' (acceptance marker)"
check_boot '\[PASS\] ext2_root: root=ext2 requested and ext2 is the mounted root filesystem' \
    "self-test: ext2 is the mounted root"
check_boot '\[PASS\] ext2_root: root block device superblock magic is ext2' \
    "self-test: root device superblock magic is ext2"
check_boot '\[PASS\] ext2_root: /etc/hostname is readable from the ext2 root' \
    "self-test: /etc/hostname readable from the ext2 root"
check_boot '\[PASS\] ext2_root: /etc/hostname content matches the disk image' \
    "self-test: /etc/hostname content matches the image"
if grep -aq '\[FAIL\]' "$BOOT_LOG" 2>/dev/null; then
    fail "ext2-root boot log contains [FAIL] lines"
    grep -a '\[FAIL\]' "$BOOT_LOG" | head -5
fi

# ---------------------------------- real file reads over the serial shell
info "driving the serial shell on the ext2-root boot (cat from the disk)"
python3 scripts/interactive_shell_test.py \
    --accel "$SHELL_ACCEL" \
    --boot-timeout "$TIMEOUT" --total-timeout "$TIMEOUT" \
    --drive "file=$BOOT_DISK,format=raw,if=virtio" \
    --cmd "cat /etc/hostname" --cmd "cat /hello.txt" \
    --log "$SHELL_LOG" --raw-log "$SHELL_RAW" \
    >"$WORK/shell.out" 2>&1
shell_rc=$?
info "interactive_shell_test.py rc=$shell_rc"
[ "$shell_rc" -eq 0 ] && pass "serial shell session completed" || {
    fail "serial shell session failed (rc=$shell_rc)"
    tail -20 "$WORK/shell.out"
}
check_shell() {
    local pattern="$1" what="$2"
    if grep_log "$SHELL_LOG" "$pattern"; then pass "$what"; else fail "$what (missing /$pattern/ in shell transcript)"; fi
}
check_shell '^auroraos-ext2$' "serial shell: cat /etc/hostname printed 'auroraos-ext2' (read from ext2 disk)"
check_shell 'Hello from the AuroraOS ext2 root disk\.' \
    "serial shell: cat /hello.txt printed the disk image content"

# ------------------------------------- boot 2: default boot regresses to ramfs
info "regression: rebuilding the DEFAULT ISO (no kernel cmdline) and booting without a disk"
make iso >"$WORK/iso_default.log" 2>&1 || {
    tail -20 "$WORK/iso_default.log"; echo "RESULT: FAIL (default make iso failed)"; exit 1
}
if grep -aq 'multiboot2 /boot/kernel.elf[[:space:]]*$' iso/boot/grub/grub.cfg; then
    pass "default GRUB menu entry carries no kernel command line"
else
    info "default grub.cfg: $(grep -a 'multiboot2' iso/boot/grub/grub.cfg)"
fi
if boot_and_poll "$DEF_BOOT_LOG" -cdrom "$ISO"; then
    DVERDICT=$(grep -aE 'All Tests Passed|Selftest FAILED|KERNEL PANIC' "$DEF_BOOT_LOG" | tail -1)
    info "default-boot verdict: $DVERDICT"
    case "$DVERDICT" in
        *"All Tests Passed"*) pass "default (ramfs) boot still passes the self-test suite" ;;
        *) fail "default boot regressed" ;;
    esac
else
    fail "no self-test verdict on the default boot"
fi
if grep_log "$DEF_BOOT_LOG" 'fs: RamFS mounted'; then
    pass "default boot mounts the in-memory ramfs root"
else
    fail "default boot did not mount the ramfs root"
fi
if grep_log "$DEF_BOOT_LOG" 'fs: ext2 mounted from'; then
    fail "default boot unexpectedly mounted an ext2 root"
else
    pass "default boot does not take the ext2-root path"
fi
if grep_log "$DEF_BOOT_LOG" '\[PASS\] ext2_root: SKIP \(root=ext2 not requested'; then
    pass "ext2-self-test records an explicit SKIP on the default boot (honest not-applicable line)"
else
    fail "ext2-self-test did not record the expected SKIP line on the default boot"
fi

echo
if [ "$FAILS" -eq 0 ]; then
    echo "RESULT: PASS (deterministic ext2 disk.img; root=ext2 mounts / as ext2 with /etc/hostname readable over the serial shell; default boot unchanged on ramfs)"
    exit 0
fi
echo "RESULT: FAIL ($FAILS acceptance check(s) failed)"
exit 1
