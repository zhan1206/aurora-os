#!/bin/bash
# ================================================================
# ci_module_signing.sh - CI gate for the module-signing toolchain (L4)
#
# Exercises the whole chain in a throw-away key directory, so a regression in
# the tooling fails CI without ever touching the release key:
#
#   1. init       -> keypair + key metadata, private key mode 0600
#   2. sign       -> module gets an ECDSA P-256 header, manifest recorded
#   3. emit       -> kernel public-key header is a pure function of the key
#   4. verify     -> the produced signature verifies
#   5. audit      -> green on a consistent delivery
#   6. tamper     -> flipping one payload byte must make audit FAIL
#   7. permissive -> chmod 0644 on the private key must make audit FAIL
#   8. revoke     -> a revoked key id must make audit FAIL
#   9. rotate     -> new key id, re-sign, audit green again, old id archived
#
# Usage:  scripts/ci_module_signing.sh
# Exit:   0 only when every step behaved as required; prints RESULT: PASS/FAIL.
# ================================================================
set -u
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
ROOT="$(dirname "$SCRIPT_DIR")"
cd "$ROOT" || { echo "RESULT: FAIL (cannot cd to $ROOT)"; exit 2; }

WORK="$(mktemp -d /tmp/ci_modsign.XXXXXX)" || exit 2
trap 'rm -rf "$WORK"' EXIT

KEYDIR="$WORK/keys"
SIGNED="$WORK/signed"
HDR="$WORK/module_pubkey.h"
TOOL="python3 tools/module_chain.py --keydir $KEYDIR"
FAILS=0

pass() { echo "  [PASS] $*"; }
fail() { echo "  [FAIL] $*"; FAILS=$((FAILS + 1)); }

# A deterministic "module": the signing tool does not care what is inside.
MOD="$WORK/mod_ci.ko"
printf 'AURORA-CI-MODULE-PAYLOAD-v1\n' > "$MOD"

echo "=== module signing toolchain CI ==="

# ---------------------------------------------------------------- 1. init
if $TOOL init >"$WORK/init.log" 2>&1; then
    pass "init generated a keypair"
else
    fail "init failed"; cat "$WORK/init.log"
fi
KEYID="$(python3 - <<PY
import json
print(json.load(open("$KEYDIR/keyinfo.json"))["key_id"])
PY
)"
[ -n "$KEYID" ] && pass "key metadata present (key id $KEYID)" \
                || fail "key metadata missing"

MODE="$(stat -c '%a' "$KEYDIR/module_signing_key.hex" 2>/dev/null || echo '?')"
[ "$MODE" = "600" ] && pass "private key written 0600" \
                    || fail "private key mode is $MODE (expected 600)"

# ---------------------------------------------------------------- 2. sign
if $TOOL sign "$MOD" --outdir "$SIGNED" >"$WORK/sign.log" 2>&1 &&
   [ -f "$SIGNED/mod_ci.ko" ] && [ -f "$SIGNED/modules.manifest.json" ]; then
    pass "sign produced a signed module and a manifest"
else
    fail "sign failed"; cat "$WORK/sign.log"
fi

# ---------------------------------------------------------------- 3. emit
if $TOOL emit --output "$HDR" >"$WORK/emit.log" 2>&1 && [ -f "$HDR" ]; then
    pass "emit regenerated the kernel public-key header"
else
    fail "emit failed"; cat "$WORK/emit.log"
fi

# ---------------------------------------------------------------- 4. verify
if $TOOL verify "$SIGNED/mod_ci.ko" >"$WORK/verify.log" 2>&1; then
    pass "verify accepts the produced signature"
else
    fail "verify rejected a valid signature"; cat "$WORK/verify.log"
fi

# ---------------------------------------------------------------- 5. audit
if $TOOL audit --header "$HDR" --signed-dir "$SIGNED" --strict >"$WORK/audit1.log" 2>&1; then
    pass "audit is green on a consistent delivery"
else
    fail "audit rejected a consistent delivery"; cat "$WORK/audit1.log"
fi

# ------------------------------------------------- 6. tampered payload fails
cp "$SIGNED/mod_ci.ko" "$WORK/mod_ci.ko.good"
python3 - "$SIGNED/mod_ci.ko" <<'PY'
import sys
p = sys.argv[1]
b = bytearray(open(p, "rb").read())
b[0] ^= 0xFF          # flip one payload byte; the signature must not match
open(p, "wb").write(b)
PY
if $TOOL audit --header "$HDR" --signed-dir "$SIGNED" --strict >"$WORK/audit2.log" 2>&1; then
    fail "audit accepted a tampered module (fail-open!)"
else
    pass "audit rejects a tampered module (fail-closed)"
fi
cp "$WORK/mod_ci.ko.good" "$SIGNED/mod_ci.ko"

# --------------------------------------------- 7. permissive key mode fails
chmod 0644 "$KEYDIR/module_signing_key.hex"
if $TOOL audit --header "$HDR" --signed-dir "$SIGNED" --strict >"$WORK/audit3.log" 2>&1; then
    fail "audit accepted a world-readable private key"
else
    pass "audit rejects a world-readable private key"
fi
chmod 0600 "$KEYDIR/module_signing_key.hex"

# --------------------------------------------------- 8. revoked key fails
if $TOOL revoke "$KEYID" >"$WORK/revoke.log" 2>&1; then
    if $TOOL audit --header "$HDR" --signed-dir "$SIGNED" --strict >"$WORK/audit4.log" 2>&1; then
        fail "audit accepted modules signed with a revoked key"
    else
        pass "audit rejects modules signed with a revoked key"
    fi
else
    fail "revoke failed"; cat "$WORK/revoke.log"
fi

# ---------------------------------------------------------------- 9. rotate
OLD_ID="$KEYID"
if $TOOL rotate >"$WORK/rotate.log" 2>&1; then
    NEW_ID="$(python3 - <<PY
import json
print(json.load(open("$KEYDIR/keyinfo.json"))["key_id"])
PY
)"
    if [ "$NEW_ID" != "$OLD_ID" ] && [ -n "$NEW_ID" ]; then
        pass "rotate produced a new key id ($OLD_ID -> $NEW_ID)"
    else
        fail "rotate did not change the key id"
    fi
    # re-sign with the new key and audit again
    if $TOOL sign "$MOD" --outdir "$SIGNED" --fresh >"$WORK/sign2.log" 2>&1 &&
       $TOOL emit --output "$HDR" >"$WORK/emit2.log" 2>&1 &&
       $TOOL audit --header "$HDR" --signed-dir "$SIGNED" --strict >"$WORK/audit5.log" 2>&1; then
        pass "re-sign + emit + audit green after rotation"
    else
        fail "post-rotation chain is not consistent"; cat "$WORK/audit5.log"
    fi
    # the old key must still be recorded as revoked
    if python3 - "$KEYDIR/keyinfo.json" "$OLD_ID" <<'PY'
import json, sys
info = json.load(open(sys.argv[1]))
sys.exit(0 if int(sys.argv[2]) in info.get("revoked_key_ids", []) else 1)
PY
    then
        pass "rotation records the previous key as revoked"
    else
        fail "rotation lost the revocation record"
    fi
else
    fail "rotate failed"; cat "$WORK/rotate.log"
fi

if [ "$FAILS" -eq 0 ]; then
    echo "RESULT: PASS"
    exit 0
fi
echo "RESULT: FAIL ($FAILS checks failed)"
exit 1
