#!/bin/bash
# ================================================================
# verify_s4_modules.sh - acceptance test for S4 "module delivery with a
# production signing key" (docs/ROADMAP.md（1.0 差距清单） S4).
#
# Acceptance criteria checked:
#   1. the ISO/kernel image carries the SIGNED sample module as
#      /mod_hello.ko (embedded-file registry + "Embedded file" boot log);
#   2. the kernel embeds the generated production module public key (not
#      the legacy 0xDEADBEEF development key) and the module signature
#      verifies with it;
#   3. `mod load /mod_hello.ko` over the real serial shell SUCCEEDS and the
#      module's init really runs ("[mod_hello] init: Hello from ...");
#   4. `mod list` shows the loaded module as LIVE;
#   5. unsigned/tampered modules stay rejected (fail-closed, self-test).
#
# Usage:  scripts/verify_s4_modules.sh
# Env:    AURORA_ACCEL=kvm|tcg   (default: tcg, portable CI)
#         AURORA_VERIFY_TIMEOUT   boot/session budget in seconds
# Exit:   0 only when every criterion passed; prints RESULT: PASS/FAIL.
# ================================================================
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
ROOT="$(dirname "$SCRIPT_DIR")"
cd "$ROOT" || { echo "RESULT: FAIL (cannot cd to $ROOT)"; exit 2; }

ISO="${AURORA_ISO:-os.iso}"
WORK="$(mktemp -d /tmp/verify_s4.XXXXXX)" || { echo "RESULT: FAIL (mktemp)"; exit 2; }
BOOT_LOG="$WORK/boot.log"
SHELL_LOG="$WORK/shell.log"
SHELL_RAW="$WORK/shell_raw.log"
QEMU="${QEMU:-qemu-system-x86_64}"

ACCEL="${AURORA_ACCEL:-tcg}"
case "$ACCEL" in
    kvm) QEMU_ACCEL=(-accel kvm -cpu max);      SHELL_ACCEL="kvm" ;;
    tcg) QEMU_ACCEL=(-accel tcg,thread=multi -cpu max); SHELL_ACCEL="tcg,thread=multi" ;;
    *)   QEMU_ACCEL=(-accel "$ACCEL" -cpu max); SHELL_ACCEL="$ACCEL" ;;
esac
TIMEOUT="${AURORA_VERIFY_TIMEOUT:-420}"

FAILS=0
fail()  { echo "  [FAIL] $*"; FAILS=$((FAILS + 1)); }
pass()  { echo "  [PASS] $*"; }
info()  { echo "  ....  $*"; }

cleanup() {
    if [ -n "${QEMU_PID:-}" ] && kill -0 "$QEMU_PID" 2>/dev/null; then
        kill -9 "$QEMU_PID" 2>/dev/null || true
        wait "$QEMU_PID" 2>/dev/null || true
    fi
    rm -rf "$WORK"
}
trap cleanup EXIT

echo "=== S4 module delivery acceptance (accel=$ACCEL, timeout=${TIMEOUT}s) ==="

# ---------------------------------------------------------------- build
if [ ! -f build/kernel.elf ] || [ ! -f "$ISO" ]; then
    info "building kernel + ISO (make -j8 WERROR=1, make iso)"
    make -j8 WERROR=1 >"$WORK/build.log" 2>&1 || {
        echo "  build output:"; tail -20 "$WORK/build.log"
        echo "RESULT: FAIL (clean build failed)"; exit 1
    }
    make iso >"$WORK/iso.log" 2>&1 || {
        tail -20 "$WORK/iso.log"; echo "RESULT: FAIL (make iso failed)"; exit 1
    }
fi
[ -f build/modules/signed/mod_hello.ko ] || {
    info "building + signing the sample module (make modules)"
    make modules >"$WORK/modules.log" 2>&1 || {
        tail -20 "$WORK/modules.log"
        echo "RESULT: FAIL (make modules failed)"; exit 1
    }
}
[ -f kernel/embedded_files.c ] || {
    echo "RESULT: FAIL (kernel/embedded_files.c missing; build first)"; exit 1
}
if grep -q 'mod_hello_ko_data' kernel/embedded_files.c; then
    pass "signed mod_hello.ko is compiled into the kernel image (embedded_files.c)"
else
    fail "signed mod_hello.ko is NOT embedded in kernel/embedded_files.c"
fi

# -------------------------------------------- boot 1: self-test / embed
info "booting $ISO (BIOS/GRUB) and polling for the self-test verdict"
rm -f "$BOOT_LOG"
"$QEMU" -m 256M -no-reboot -display none "${QEMU_ACCEL[@]}" \
    -smp 1 -cdrom "$ISO" -serial "file:$BOOT_LOG" >"$WORK/qemu.err" 2>&1 &
QEMU_PID=$!

deadline=$(( $(date +%s) + TIMEOUT ))
verdict=""
while [ "$(date +%s)" -lt "$deadline" ]; do
    if grep -aqE 'All Tests Passed|Selftest FAILED|KERNEL PANIC|MCS LOCK PANIC' "$BOOT_LOG" 2>/dev/null; then
        sleep 0.3
        verdict="$(grep -aE 'All Tests Passed|Selftest FAILED|KERNEL PANIC|MCS LOCK PANIC' "$BOOT_LOG" | tail -1)"
        break
    fi
    kill -0 "$QEMU_PID" 2>/dev/null || break
    sleep 0.2
done
kill -9 "$QEMU_PID" 2>/dev/null || true
wait "$QEMU_PID" 2>/dev/null || true
QEMU_PID=""

if [ -z "$verdict" ]; then
    fail "no self-test verdict within ${TIMEOUT}s"
    tail -20 "$BOOT_LOG" 2>/dev/null
else
    info "verdict: $verdict"
    case "$verdict" in
        *"All Tests Passed"*) pass "kernel self-test suite passed on the S4 image" ;;
        *) fail "kernel self-test did not pass" ;;
    esac
fi

check_boot_grep() {
    local pattern="$1" what="$2"
    if grep -aqE "$pattern" "$BOOT_LOG" 2>/dev/null; then
        pass "$what"
    else
        fail "$what (missing /$pattern/ in boot log)"
    fi
}
check_boot_grep 'Embedded file /mod_hello\.ko into ramfs' \
    "boot log confirms the signed module is embedded as /mod_hello.ko"
check_boot_grep '\[PASS\] module_embed: signed /mod_hello\.ko is embedded in the kernel image' \
    "self-test: embedded artifact present"
check_boot_grep '\[PASS\] module_embed: /mod_hello\.ko carries a valid ECDSASIG v2 header' \
    "self-test: ECDSASIG v2 header valid"
check_boot_grep '\[PASS\] module_embed: production module-signing public key active' \
    "self-test: production public key active (not the 0xDEADBEEF dev key)"
check_boot_grep '\[PASS\] module_embed: ECDSA P-256 signature of /mod_hello\.ko verifies' \
    "self-test: ECDSA signature verifies with the production key"
check_boot_grep '\[PASS\] module_embed: tampered /mod_hello\.ko is rejected' \
    "self-test: tampered module rejected (fail-closed)"
check_boot_grep '\[PASS\] module_embed: unsigned module .* is rejected' \
    "self-test: unsigned module rejected (fail-closed)"
check_boot_grep 'module_sign: release ECDSA P-256 public key active' \
    "boot log: release module-signing key announced at init"

if grep -aq '\[FAIL\]' "$BOOT_LOG" 2>/dev/null; then
    fail "boot log contains [FAIL] lines"
    grep -a '\[FAIL\]' "$BOOT_LOG" | head -5
fi

# -------------------------------------------- boot 2: real `mod load`
info "booting again and driving the serial shell: mod load /mod_hello.ko; mod list"
python3 scripts/interactive_shell_test.py --user root \
    --accel "$SHELL_ACCEL" \
    --boot-timeout "$TIMEOUT" --total-timeout "$TIMEOUT" \
    --cmd "mod load /mod_hello.ko" --cmd "mod list" \
    --log "$SHELL_LOG" --raw-log "$SHELL_RAW" \
    >"$WORK/shell.out" 2>&1
shell_rc=$?
info "interactive_shell_test.py rc=$shell_rc"
if [ "$shell_rc" -eq 0 ]; then
    pass "serial shell session completed (login + 2 commands)"
else
    fail "serial shell session failed (rc=$shell_rc); see $WORK/shell.out"
    tail -25 "$WORK/shell.out"
fi

check_shell_grep() {
    local pattern="$1" what="$2"
    if grep -aqE "$pattern" "$SHELL_LOG" 2>/dev/null; then
        pass "$what"
    else
        fail "$what (missing /$pattern/ in shell transcript)"
    fi
}
check_shell_grep 'module_load: /mod_hello\.ko signature verified' \
    "mod load: ECDSA signature verified at load time"
check_shell_grep '\[mod_hello\] init: Hello from the \.km kernel module!' \
    "mod load: the module's init() really executed (hello printed)"
check_shell_grep 'module_load: mod_hello loaded, size [0-9]+' \
    "mod load: loader reports mod_hello loaded"
check_shell_grep 'Module loaded successfully\.' \
    "kernel shell: 'mod load /mod_hello.ko' reports success"
check_shell_grep 'mod_hello +LIVE' \
    "mod list: mod_hello is listed in LIVE state"

echo
if [ "$FAILS" -eq 0 ]; then
    echo "RESULT: PASS (signed /mod_hello.ko embedded; mod load /mod_hello.ko succeeds; mod list LIVE; production key active; tamper/unsigned fail-closed)"
    exit 0
fi
echo "RESULT: FAIL ($FAILS acceptance check(s) failed)"
exit 1
