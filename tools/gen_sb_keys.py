#!/usr/bin/env python3
"""gen_sb_keys.py - self-written RSA-2048 key generator for AuroraOS signed boot.

v4.7.9 signed-kernel support.  Everything in this tool is implemented from
scratch with plain Python integers: Miller-Rabin primality testing,
extended-Euclid modular inverse, PKCS#1 v1.5 encoding and the SHA-256 used for
the generated selftest vectors.  No external cryptography library (OpenSSL,
cryptography, PyCryptodome, ...) is imported - Python's built-in `int`
arithmetic and `os.urandom` are all that is needed.

!!! THE GENERATED KEY IS A DEVELOPMENT TEST KEY - IT PROVIDES NO SECURITY !!!
------------------------------------------------------------------------------
The private key is committed to the repository on purpose: it makes
`make sign-kernel` work on a clean checkout and lets the loader's compiled-in
public modulus match the tool (reproducible verification builds).  Anybody with
the repository can sign a kernel with this key, so it MUST be replaced for a
production / real-hardware deployment: rotate tools/keys/
aurora_test_signing_key.json, re-run this generator (it rewrites
boot/sb_pubkey.h and tools/keys/sb_selftest_vector.h), and rebuild.  See
docs/FIX_REPORT-v4.7.9.md.

Usage:
    python3 tools/gen_sb_keys.py

Writes:
    tools/keys/aurora_test_signing_key.json   private key (TEST ONLY, committed)
    boot/sb_pubkey.h                          public modulus compiled into the loader
    tools/keys/sb_selftest_vector.h           known-answer vectors for tools/sb_selftest.c
"""

import argparse
import json
import os
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
KEY_DIR = ROOT / "tools" / "keys"
KEY_JSON = KEY_DIR / "aurora_test_signing_key.json"
PUBKEY_HEADER = ROOT / "boot" / "sb_pubkey.h"
VECTOR_HEADER = KEY_DIR / "sb_selftest_vector.h"

E = 65537
DEFAULT_KEY_ID = 1
DEFAULT_BITS = 2048

# PKCS#1 v1.5 DigestInfo prefix for SHA-256 (RFC 8017 §9.2, note 1).
DIGESTINFO_SHA256 = bytes.fromhex("3031300d060960864801650304020105000420")

# Messages whose signatures are baked into tools/keys/sb_selftest_vector.h.
TEST_MESSAGE = b"AuroraOS v4.7.9 sb_selftest RSA vector v1"

M32 = 0xFFFFFFFF

# ---------------------------------------------------------------------------
# SHA-256 (FIPS 180-4), self-written - used only for the generated test
# vectors, so the committed vectors do not depend on hashlib either.
# ---------------------------------------------------------------------------
_SHA256_K = [
    0x428A2F98, 0x71374491, 0xB5C0FBCF, 0xE9B5DBA5,
    0x3956C25B, 0x59F111F1, 0x923F82A4, 0xAB1C5ED5,
    0xD807AA98, 0x12835B01, 0x243185BE, 0x550C7DC3,
    0x72BE5D74, 0x80DEB1FE, 0x9BDC06A7, 0xC19BF174,
    0xE49B69C1, 0xEFBE4786, 0x0FC19DC6, 0x240CA1CC,
    0x2DE92C6F, 0x4A7484AA, 0x5CB0A9DC, 0x76F988DA,
    0x983E5152, 0xA831C66D, 0xB00327C8, 0xBF597FC7,
    0xC6E00BF3, 0xD5A79147, 0x06CA6351, 0x14292967,
    0x27B70A85, 0x2E1B2138, 0x4D2C6DFC, 0x53380D13,
    0x650A7354, 0x766A0ABB, 0x81C2C92E, 0x92722C85,
    0xA2BFE8A1, 0xA81A664B, 0xC24B8B70, 0xC76C51A3,
    0xD192E819, 0xD6990624, 0xF40E3585, 0x106AA070,
    0x19A4C116, 0x1E376C08, 0x2748774C, 0x34B0BCB5,
    0x391C0CB3, 0x4ED8AA4A, 0x5B9CCA4F, 0x682E6FF3,
    0x748F82EE, 0x78A5636F, 0x84C87814, 0x8CC70208,
    0x90BEFFFA, 0xA4506CEB, 0xBEF9A3F7, 0xC67178F2,
]


def _rotr32(x, n):
    return ((x >> n) | (x << (32 - n))) & M32


def sha256(data):
    """Return the SHA-256 digest of *data* (bytes) as 32 bytes."""
    h = [0x6A09E667, 0xBB67AE85, 0x3C6EF372, 0xA54FF53A,
         0x510E527F, 0x9B05688C, 0x1F83D9AB, 0x5BE0CD19]
    total = len(data)
    padded = bytearray(data)
    padded.append(0x80)
    while len(padded) % 64 != 56:
        padded.append(0x00)
    padded += (total * 8).to_bytes(8, "big")

    for off in range(0, len(padded), 64):
        w = [int.from_bytes(padded[off + 4 * i:off + 4 * i + 4], "big")
             for i in range(16)]
        for i in range(16, 64):
            s0 = _rotr32(w[i - 15], 7) ^ _rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3)
            s1 = _rotr32(w[i - 2], 17) ^ _rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10)
            w.append((w[i - 16] + s0 + w[i - 7] + s1) & M32)
        a, b, c, d, e, f, g, hh = h
        for i in range(64):
            big_s1 = _rotr32(e, 6) ^ _rotr32(e, 11) ^ _rotr32(e, 25)
            ch = (e & f) ^ ((e ^ M32) & g)
            t1 = (hh + big_s1 + ch + _SHA256_K[i] + w[i]) & M32
            big_s0 = _rotr32(a, 2) ^ _rotr32(a, 13) ^ _rotr32(a, 22)
            maj = (a & b) ^ (a & c) ^ (b & c)
            t2 = (big_s0 + maj) & M32
            hh = g
            g = f
            f = e
            e = (d + t1) & M32
            d = c
            c = b
            b = a
            a = (t1 + t2) & M32
        h = [(x + y) & M32 for x, y in zip(h, (a, b, c, d, e, f, g, hh))]
    return b"".join(x.to_bytes(4, "big") for x in h)


# ---------------------------------------------------------------------------
# Primality / number theory (self-written)
# ---------------------------------------------------------------------------
_SMALL_PRIMES = [2, 3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37, 41, 43, 47,
                 53, 59, 61, 67, 71, 73, 79, 83, 89, 97]


def _is_probable_prime(n, rounds=40):
    """Miller-Rabin test with random bases (FIPS 186-4 style)."""
    if n < 2:
        return False
    for p in _SMALL_PRIMES:
        if n % p == 0:
            return n == p
    d = n - 1
    s = 0
    while d % 2 == 0:
        d //= 2
        s += 1
    for _ in range(rounds):
        width = (n.bit_length() + 7) // 8
        a = 2 + int.from_bytes(os.urandom(width), "big") % (n - 3)
        x = pow(a, d, n)
        if x == 1 or x == n - 1:
            continue
        for _ in range(s - 1):
            x = (x * x) % n
            if x == n - 1:
                break
        else:
            return False
    return True


def _gen_prime(bits):
    """Generate a random odd *bits*-bit prime p with gcd(p-1, e) == 1."""
    while True:
        cand = int.from_bytes(os.urandom(bits // 8), "big")
        # Top two bits set: p and q in [2^(b-1), 2^b) guarantee that the
        # product has exactly 2b bits (a 2048-bit modulus for b = 1024).
        cand |= (1 << (bits - 1)) | (1 << (bits - 2)) | 1
        if (cand - 1) % E == 0:
            continue
        if _is_probable_prime(cand):
            return cand


def _egcd(a, b):
    old_r, r = a, b
    old_s, s = 1, 0
    old_t, t = 0, 1
    while r:
        q = old_r // r
        old_r, r = r, old_r - q * r
        old_s, s = s, old_s - q * s
        old_t, t = t, old_t - q * t
    return old_r, old_s, old_t


def _modinv(a, m):
    g, x, _ = _egcd(a % m, m)
    if g != 1:
        raise ValueError("modular inverse does not exist")
    return x % m


def generate_key(bits=2048, key_id=DEFAULT_KEY_ID, rounds=40):
    """Generate a fresh RSA key.  Returns a dict with ints n, e, d, p, q."""
    if bits != 2048:
        raise ValueError("v4.7.9 signature format v1 is fixed to RSA-2048")
    half = bits // 2
    while True:
        p = _gen_prime(half)
        q = _gen_prime(half)
        if p == q:
            continue
        n = p * q
        if n.bit_length() != bits:
            continue
        phi = (p - 1) * (q - 1)
        if phi % E == 0:
            continue
        d = _modinv(E, phi)
        if (d * E) % phi != 1:
            continue
        return {"n": n, "e": E, "d": d, "p": p, "q": q, "key_id": key_id}


# ---------------------------------------------------------------------------
# PKCS#1 v1.5 (EMSA-PKCS1-v1_5) encoding + raw RSA private operation
# ---------------------------------------------------------------------------
def pkcs1_v15_sha256_encode(digest, k):
    """EMSA-PKCS1-v1_5 encode a SHA-256 digest for a k-byte modulus."""
    t = DIGESTINFO_SHA256 + digest
    ps_len = k - 3 - len(t)
    if ps_len < 8:
        raise ValueError("modulus too short for PKCS#1 v1.5 SHA-256")
    return b"\x00\x01" + b"\xff" * ps_len + b"\x00" + t


def rsa_private_from_em(key, em):
    """Raw RSA private operation (m^d mod n), returned big-endian k bytes."""
    n = key["n"]
    d = key["d"]
    k = (n.bit_length() + 7) // 8
    m = int.from_bytes(em, "big")
    if m >= n:
        raise ValueError("encoded message does not fit the modulus")
    return pow(m, d, n).to_bytes(k, "big")


def sign_digest(key, digest):
    k = (key["n"].bit_length() + 7) // 8
    return rsa_private_from_em(key, pkcs1_v15_sha256_encode(digest, k))


# ---------------------------------------------------------------------------
# File rendering
# ---------------------------------------------------------------------------
def _c_bytes(data, indent="    ", per_line=12):
    lines = []
    for i in range(0, len(data), per_line):
        chunk = data[i:i + per_line]
        lines.append(indent + "".join("0x%02x, " % b for b in chunk).rstrip())
    return "\n".join(lines)


def render_pubkey_header(n, key_id):
    n_bytes = n.to_bytes(256, "big")
    return """\
/*
 * sb_pubkey.h - AuroraOS loader secure-boot public-key registry (GENERATED).
 *
 * !!! DEVELOPMENT TEST KEY - NOT FOR PRODUCTION !!!
 * ------------------------------------------------------------------
 * This modulus belongs to the private key committed at
 * tools/keys/aurora_test_signing_key.json.  It is compiled into the loader so
 * that a clean checkout can verify `make sign-kernel` output, but the private
 * key is public: it provides NO security.  Replace it before any production
 * deployment (rotate the key + re-run tools/gen_sb_keys.py).
 * See docs/FIX_REPORT-v4.7.9.md.
 *
 * Generated by: python3 tools/gen_sb_keys.py   (do not edit by hand)
 * Key id: %d, RSA-2048 PKCS#1 v1.5 SHA-256, public exponent 65537.
 */
#ifndef SB_PUBKEY_H
#define SB_PUBKEY_H

#include <stdint.h>

#define SB_TEST_PUBKEY_KEY_ID %du

/* Big-endian 2048-bit RSA modulus of the committed development test key. */
static const uint8_t SB_TEST_PUBKEY_MODULUS[256] = {
%s
};

#endif /* SB_PUBKEY_H */
""" % (key_id, key_id, _c_bytes(n_bytes))


def render_vector_header(digest, sig, wrongpad_sig):
    return """\
/*
 * sb_selftest_vector.h - known-answer vectors for tools/sb_selftest.c (GENERATED).
 *
 * Signed with the AuroraOS development TEST key
 * (tools/keys/aurora_test_signing_key.json) by tools/gen_sb_keys.py using its
 * own PKCS#1 v1.5 encoder, so the C verifier is tested against a separately
 * implemented signing path.  Regenerate with: python3 tools/gen_sb_keys.py
 */
#ifndef SB_SELFTEST_VECTOR_H
#define SB_SELFTEST_VECTOR_H

#include <stdint.h>

/* SHA-256("AuroraOS v4.7.9 sb_selftest RSA vector v1") */
static const uint8_t SB_SELFTEST_DIGEST[32] = {
%s
};

/* Valid PKCS#1 v1.5 signature over SB_SELFTEST_DIGEST. */
static const uint8_t SB_SELFTEST_SIG[256] = {
%s
};

/* Valid RSA block but PKCS#1 block type 02 (encryption padding) instead of
 * type 01: the verifier must reject it. */
static const uint8_t SB_SELFTEST_WRONGPAD_SIG[256] = {
%s
};

#endif /* SB_SELFTEST_VECTOR_H */
""" % (_c_bytes(digest), _c_bytes(sig), _c_bytes(wrongpad_sig))


def main(argv=None):
    ap = argparse.ArgumentParser(
        description="Generate the AuroraOS RSA-2048 signed-boot TEST key and headers.",
        epilog="TEST ONLY: the generated private key is not a secret.")
    ap.add_argument("--bits", type=int, default=DEFAULT_BITS,
                    help="modulus bits (the v4.7.9 format supports only 2048)")
    ap.add_argument("--key-id", type=int, default=DEFAULT_KEY_ID,
                    help="key id stored in signature files (default 1)")
    ap.add_argument("--print", action="store_true",
                    help="print generated files to stdout instead of writing them")
    args = ap.parse_args(argv)

    try:
        key = generate_key(args.bits, args.key_id)
    except ValueError as exc:
        ap.error(str(exc))

    n, e, d, p, q = key["n"], key["e"], key["d"], key["p"], key["q"]
    key_id = key["key_id"]
    k = (n.bit_length() + 7) // 8

    # ---- consistency checks of the generated key ----
    if p * q != n or n.bit_length() != args.bits:
        raise SystemExit("key generation self-check failed: p*q/n")
    phi = (p - 1) * (q - 1)
    if (d * e) % phi != 1:
        raise SystemExit("key generation self-check failed: d*e != 1 mod phi")
    probe = 0x1234567890ABCDEF
    if pow(pow(probe, e, n), d, n) != probe:
        raise SystemExit("key generation self-check failed: RSA round trip")

    # ---- deterministic selftest vectors ----
    digest = sha256(TEST_MESSAGE)
    sig = sign_digest(key, digest)
    if pow(int.from_bytes(sig, "big"), e, n) != int.from_bytes(
            pkcs1_v15_sha256_encode(digest, k), "big"):
        raise SystemExit("selftest vector self-check failed: candidate signature")

    wrongpad_t = DIGESTINFO_SHA256 + digest
    wrongpad_ps = k - 3 - len(wrongpad_t)
    wrongpad_em = b"\x00\x02" + b"\xff" * wrongpad_ps + b"\x00" + wrongpad_t
    wrongpad_sig = rsa_private_from_em(key, wrongpad_em)
    if pow(int.from_bytes(wrongpad_sig, "big"), e, n) != int.from_bytes(wrongpad_em, "big"):
        raise SystemExit("selftest vector self-check failed: wrong-padding signature")

    # ---- outputs ----
    n_hex = "%x" % n
    key_doc = {
        "_WARNING": ("DEVELOPMENT TEST KEY ONLY - NOT A SECRET. Committed on purpose so "
                     "`make sign-kernel` works on a clean checkout; provides NO security. "
                     "Replace before any production deployment, see docs/FIX_REPORT-v4.7.9.md."),
        "algorithm": "RSA-2048 PKCS#1 v1.5 SHA-256 (AuroraOS self-written)",
        "key_id": key_id,
        "bits": args.bits,
        "e": "%x" % e,
        "n": n_hex,
        "d": "%x" % d,
        "p": "%x" % p,
        "q": "%x" % q,
    }

    outputs = [
        (KEY_JSON, json.dumps(key_doc, indent=2) + "\n"),
        (PUBKEY_HEADER, render_pubkey_header(n, key_id)),
        (VECTOR_HEADER, render_vector_header(digest, sig, wrongpad_sig)),
    ]

    if args.print:
        for path, text in outputs:
            print("===== %s =====" % path.relative_to(ROOT))
            print(text)
    else:
        KEY_DIR.mkdir(parents=True, exist_ok=True)
        for path, text in outputs:
            path.write_text(text, encoding="utf-8", newline="\n")
            # FIXED (v4.11.0): AUDIT-P0-12 — the generated private key is a
            # committed TEST key, but a freshly generated file should still not
            # be world-readable.  secboot.py's _write_key() applies 0600 when
            # one is produced; keep the two generators consistent.
            if path == KEY_JSON and os.name != "nt":
                os.chmod(path, 0o600)
            print("[gen_sb_keys] wrote %s" % path.relative_to(ROOT))

    print("[gen_sb_keys] %d-bit RSA TEST key, key_id=%d, e=%d" % (args.bits, key_id, e))
    print("[gen_sb_keys] modulus (hex prefix): %s..." % n_hex[:32])
    print("[gen_sb_keys] selftest message sha256 = %s" % digest.hex())
    print("[gen_sb_keys] WARNING: development test key - not for production use")
    return 0


if __name__ == "__main__":
    sys.exit(main())
