#!/bin/bash
# module_sign.py end-to-end regression: gen-key -> sign -> verify ->
# tamper-rejection, using the standard RFC 6979 signer.  Artifacts live
# under build/sigtest (WSL /tmp does not persist between invocations).
set -e
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
D="$ROOT/build/sigtest"
rm -rf "$D"
mkdir -p "$D"

python3 tools/module_sign.py gen-key "$D/priv.hex" "$D/pub.hex"
head -c 2000 tools/module_sign.py > "$D/mod.ko"
python3 tools/module_sign.py sign "$D/mod.ko" --key "$D/priv.hex"
python3 tools/module_sign.py verify "$D/mod.ko.signed" --key "$D/pub.hex"
echo "--- sign+verify roundtrip OK ---"

cp "$D/mod.ko.signed" "$D/tampered.ko"
python3 - <<'EOF'
d = bytearray(open('build/sigtest/tampered.ko','rb').read())
d[100] ^= 0xFF
open('build/sigtest/tampered.ko','wb').write(d)
EOF
if python3 tools/module_sign.py verify "$D/tampered.ko" --key "$D/pub.hex"; then
    echo "TAMPER NOT DETECTED (BAD)"
    exit 1
else
    echo "--- tamper detection OK (verify rejected) ---"
fi
