#!/usr/bin/env python3
# RFC 6979 Appendix A.2.5 test-vector regression check (P-256 / SHA-256).
# Verifies tools/module_sign.py's deterministic nonce generation produces
# the exact k/r/s published in the RFC.  Exits nonzero on mismatch.
# Usage: python3 scripts/rfc6979_check.py
import sys, hashlib
sys.path.insert(0, 'tools')
import module_sign as m

d = 0xC9AFA9D845BA75166B5C215767B1D6934E50C3DB36E89B127B8A622B120F6721
digest = hashlib.sha256(b'sample').digest()
k = m._rfc6979_nonce(digest, d)
r, s = m.ecdsa_sign(digest, d)

exp_k = 0xA6E3C57DD01ABE90086538398355DD4C3B17AA873382B0F24D6129493D8AAD60
exp_r = 'EFD48B2AACB6A8FD1140DD9CD45E81D69D2C877B56AAF991C34D0EA84EAF3716'
exp_s = 'F7CB1C942D657C41D436C7A1B6E29F65F3E900DBB9AFF4064DC4AB2F843ACDA8'

ok = (k == exp_k) and (r.hex().upper() == exp_r) and (s.hex().upper() == exp_s)
print('k =', hex(k).upper())
print('r =', r.hex().upper())
print('s =', s.hex().upper())
print('RFC6979 A.2.5 MATCH' if ok else 'RFC6979 A.2.5 MISMATCH')
sys.exit(0 if ok else 1)
