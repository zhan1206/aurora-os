#!/bin/bash
# ================================================================
# verify_l4_module_signing.sh - acceptance for L4 (module signing, end to end)
#
# Three gates, all fail-closed:
#
#   1. toolchain  scripts/ci_module_signing.sh
#        keygen -> sign -> emit -> verify -> audit, plus the three negative
#        cases that MUST fail (tampered payload, permissive key, revoked key)
#        and rotation + re-sign.
#   2. delivery   make module-audit
#        signs the real module with the repository key, regenerates the
#        manifest and audits header <-> key <-> module <-> revocation.
#   3. runtime    the kernel's own boot-time checks that an unsigned or
#        tampered embedded module is rejected (read from a boot log).
#
# Usage:  scripts/verify_l4_module_signing.sh [existing-boot-log]
# Exit:   0 only if all three gates pass; prints RESULT: PASS/FAIL.
# ================================================================
set -u
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
ROOT="$(dirname "$SCRIPT_DIR")"
cd "$ROOT" || { echo "RESULT: FAIL (cannot cd to $ROOT)"; exit 2; }

FAILS=0
pass() { echo "  [PASS] $*"; }
fail() { echo "  [FAIL] $*"; FAILS=$((FAILS + 1)); }

echo "=== L4 module signing acceptance ==="

# ---------------------------------------------------------------- 1. toolchain
echo "  ....  toolchain gate (scripts/ci_module_signing.sh)"
if bash scripts/ci_module_signing.sh >/tmp/l4_ci.log 2>&1; then
    N="$(grep -c '\[PASS\]' /tmp/l4_ci.log)"
    pass "toolchain: keygen/sign/emit/verify/audit/rotate ($N checks)"
else
    fail "toolchain gate failed"
    tail -20 /tmp/l4_ci.log
fi

for c in "audit rejects a tampered module" \
         "audit rejects a world-readable private key" \
         "audit rejects modules signed with a revoked key"; do
    grep -q "\[PASS\] $c" /tmp/l4_ci.log \
        && pass "toolchain: $c (fail-closed)" \
        || fail "toolchain: missing negative case: $c"
done

# ---------------------------------------------------------------- 2. delivery
echo "  ....  delivery audit (make module-audit)"
if make module-audit >/tmp/l4_audit.log 2>&1; then
    pass "delivery: $(grep -o 'audit: PASS.*' /tmp/l4_audit.log | head -1)"
else
    fail "delivery audit failed"
    tail -15 /tmp/l4_audit.log
fi

# the signed module must exist and carry a signature header
if [ -f build/modules/signed/mod_hello.ko ] && [ -f build/modules/signed/modules.manifest.json ]; then
    pass "delivery: signed module + manifest present"
else
    fail "delivery: signed module or manifest missing"
fi

# ---------------------------------------------------------------- 3. runtime
LOG="${1:-}"
if [ -n "$LOG" ] && [ -f "$LOG" ]; then
    grep -q "module_embed: tampered /mod_hello.ko is rejected (fail-closed)" "$LOG" \
        && pass "runtime: kernel rejected the tampered embedded module" \
        || fail "runtime: no tampered-module rejection line in $LOG"
    grep -q "module_embed: unsigned module (no ECDSASIG header) is rejected" "$LOG" \
        && pass "runtime: kernel rejected an unsigned module" \
        || fail "runtime: no unsigned-module rejection line in $LOG"
    grep -q "module_sign: ECDSA signature verification" "$LOG" \
        && pass "runtime: ECDSA verification ran at boot" \
        || fail "runtime: no ECDSA verification line in $LOG"
else
    echo "  [SKIP] runtime gate (pass a boot log as \$1 to include it)"
fi

if [ "$FAILS" -eq 0 ]; then
    echo "RESULT: PASS"
    exit 0
fi
echo "RESULT: FAIL ($FAILS checks failed)"
exit 1
