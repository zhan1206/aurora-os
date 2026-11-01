#!/usr/bin/env python3
"""sign_kernel.py - detached kernel-image signing tool for AuroraOS.

v4.7.9 signed-kernel support.  Computes the SHA-256 digest of the kernel ELF
image, builds the PKCS#1 v1.5 DigestInfo(SHA-256) block and applies the RSA
private-key operation, then writes the 312-byte detached signature file
consumed by the UEFI loader (boot/sb_verify.c).

100% self-developed: SHA-256 (FIPS 180-4) and the PKCS#1 v1.5 encoder are
implemented in this file from the standards; the RSA private operation uses
plain Python integer arithmetic (pow(m, d, n)).  No external crypto library is
imported.  RSA PKCS#1 v1.5 signing is deterministic, so signing the same
kernel image twice produces byte-identical .sig files.

The key file is a development TEST key (tools/keys/aurora_test_signing_key.json)
- see tools/gen_sb_keys.py and docs/FIX_REPORT-v4.7.9.md.

Usage (exactly the command the Makefile `sign-kernel` target runs):
    python3 tools/sign_kernel.py --key tools/keys/aurora_test_signing_key.json \
        --kernel build/kernel.elf --out build/kernel.elf.sig

Signature file v1 (312 bytes, little-endian fields):
    0    8   magic "AURSIG1\\0"
    8    4   version = 1
    12   4   algo    = 1 (RSA-2048 PKCS#1 v1.5 SHA-256)
    16   4   key_id  (1 = development test key)
    20   4   reserved = 0
    24  32   sha256 digest of the whole kernel file
    56 256   RSA signature, big-endian
"""

import argparse
import json
import struct
import sys
from pathlib import Path

SB_MAGIC = b"AURSIG1\x00"
SB_VERSION = 1
SB_ALGO_RSA2048_PKCS1_SHA256 = 1
SB_SIGNATURE_FILE_SIZE = 312

DIGESTINFO_SHA256 = bytes.fromhex("3031300d060960864801650304020105000420")
M32 = 0xFFFFFFFF

# ---------------------------------------------------------------------------
# SHA-256 (FIPS 180-4), self-written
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


class Sha256:
    """Streaming SHA-256 (FIPS 180-4)."""

    _INIT = [0x6A09E667, 0xBB67AE85, 0x3C6EF372, 0xA54FF53A,
             0x510E527F, 0x9B05688C, 0x1F83D9AB, 0x5BE0CD19]

    def __init__(self):
        self._h = list(self._INIT)
        self._buf = bytearray()
        self._total = 0

    def _compress(self, block):
        w = [int.from_bytes(block[4 * i:4 * i + 4], "big") for i in range(16)]
        for i in range(16, 64):
            s0 = _rotr32(w[i - 15], 7) ^ _rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3)
            s1 = _rotr32(w[i - 2], 17) ^ _rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10)
            w.append((w[i - 16] + s0 + w[i - 7] + s1) & M32)
        a, b, c, d, e, f, g, hh = self._h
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
        self._h = [(x + y) & M32 for x, y in zip(self._h, (a, b, c, d, e, f, g, hh))]

    def update(self, data):
        self._total += len(data)
        self._buf += data
        whole = (len(self._buf) // 64) * 64
        for off in range(0, whole, 64):
            self._compress(self._buf[off:off + 64])
        del self._buf[:whole]

    def digest(self):
        total = self._total
        padded = bytearray(self._buf)
        padded.append(0x80)
        while len(padded) % 64 != 56:
            padded.append(0x00)
        padded += (total * 8).to_bytes(8, "big")
        for off in range(0, len(padded), 64):
            self._compress(padded[off:off + 64])
        return b"".join(x.to_bytes(4, "big") for x in self._h)


def sha256_file(path, chunk_size=1 << 20):
    """SHA-256 digest of a file, streamed in chunks."""
    h = Sha256()
    with open(path, "rb") as f:
        while True:
            chunk = f.read(chunk_size)
            if not chunk:
                break
            h.update(chunk)
    return h.digest()


# ---------------------------------------------------------------------------
# PKCS#1 v1.5 signing (self-written, deterministic)
# ---------------------------------------------------------------------------
def pkcs1_v15_sha256_encode(digest, k):
    """EMSA-PKCS1-v1_5 encode a 32-byte SHA-256 digest for a k-byte modulus."""
    if len(digest) != 32:
        raise ValueError("SHA-256 digest must be 32 bytes")
    t = DIGESTINFO_SHA256 + digest
    ps_len = k - 3 - len(t)
    if ps_len < 8:
        raise ValueError("modulus too short for PKCS#1 v1.5 SHA-256")
    return b"\x00\x01" + b"\xff" * ps_len + b"\x00" + t


def load_key(path):
    doc = json.loads(Path(path).read_text(encoding="utf-8"))
    for field in ("n", "e", "d"):
        if field not in doc:
            raise ValueError("key file %s is missing field %r" % (path, field))
    n = int(doc["n"], 16)
    e = int(doc["e"], 16)
    d = int(doc["d"], 16)
    key_id = int(doc.get("key_id", 1))
    k = (n.bit_length() + 7) // 8
    if k != 256:
        raise ValueError("key is %d-bit; the v4.7.9 signature format requires RSA-2048" % n.bit_length())
    if e != 65537:
        raise ValueError("public exponent is %d; the loader verifier requires e = 65537" % e)
    return {"n": n, "e": e, "d": d, "key_id": key_id, "k": k}


def main(argv=None):
    ap = argparse.ArgumentParser(
        description="Sign an AuroraOS kernel ELF with the self-written RSA-2048/SHA-256 scheme.")
    ap.add_argument("--key", required=True, help="signing key JSON (RSA-2048 private key)")
    ap.add_argument("--kernel", required=True, help="kernel ELF image to hash and sign")
    ap.add_argument("--out", required=True, help="output .sig file (312 bytes)")
    ap.add_argument("--key-id", type=int, default=None,
                    help="override the key id recorded in the signature file")
    ap.add_argument("--verify", action="store_true",
                    help="additionally re-verify the written file with pow(sig, e, n)")
    args = ap.parse_args(argv)

    try:
        key = load_key(args.key)
        kernel = Path(args.kernel)
        if not kernel.is_file():
            raise ValueError("kernel image not found: %s" % args.kernel)
        digest = sha256_file(kernel)
        em = pkcs1_v15_sha256_encode(digest, key["k"])
        m = int.from_bytes(em, "big")
        if m >= key["n"]:
            raise ValueError("encoded message >= modulus")
        sig = pow(m, key["d"], key["n"]).to_bytes(key["k"], "big")

        # Mandatory self-check: the public operation must recover the block.
        if pow(int.from_bytes(sig, "big"), key["e"], key["n"]) != m:
            raise ValueError("signing self-check failed: pow(sig, e, n) != EM")

        key_id = args.key_id if args.key_id is not None else key["key_id"]
        blob = (SB_MAGIC +
                struct.pack("<IIII", SB_VERSION, SB_ALGO_RSA2048_PKCS1_SHA256,
                            key_id, 0) +
                digest + sig)
        if len(blob) != SB_SIGNATURE_FILE_SIZE:
            raise ValueError("internal error: signature file is %d bytes" % len(blob))

        out = Path(args.out)
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_bytes(blob)
    except (OSError, ValueError, KeyError) as exc:
        print("sign_kernel.py: error: %s" % exc, file=sys.stderr)
        return 1

    print("signed %s sha256=%s key=%d" % (args.kernel, digest.hex(), key_id))

    if args.verify:
        raw = out.read_bytes()
        got_digest = raw[24:56]
        got_sig = int.from_bytes(raw[56:312], "big")
        recovered = pow(got_sig, key["e"], key["n"]).to_bytes(key["k"], "big")
        expected = pkcs1_v15_sha256_encode(got_digest, key["k"])
        ok = recovered == expected
        print("verify: pow(sig,e,n) recovers PKCS#1 v1.5 block: %s" % ("OK" if ok else "FAILED"))
        if not ok:
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
