#!/usr/bin/env python3
"""
module_sign.py - AuroraOS Module Signing Tool (v4.5.1 rewrite, 100% self-developed)

FIXED (v4.5.1): P2-MODSIG-TOOL — the previous version required the
third-party `ecdsa` pip library.  This rewrite implements everything
with the Python standard library only: SHA-256, secp256r1 (NIST P-256)
field arithmetic, point operations and ECDSA sign/verify — the same
algorithm the kernel implements in kernel/module_sign.c, so signatures
are byte-compatible with module_sign_verify().

Signature format (appended to the .ko file):
  [module ELF data] [module_sign_header]
    uint64_t magic      = 0x4543445341534947 ("ECDSASIG")
    uint32_t version    = 2
    uint32_t sig_size   = 64
    uint8_t  signature[64]  = r (32 bytes) || s (32 bytes, big-endian)
    uint8_t  reserved[32]   = zero

The SHA-256 hash covers the module ELF data (excluding the header).

Usage:
  python tools/module_sign.py gen-key privkey.hex pubkey.hex
  python tools/module_sign.py sign module.ko --key privkey.hex
  python tools/module_sign.py sign module.ko --key privkey.hex --output signed.ko
  python tools/module_sign.py verify module.ko --key pubkey.hex
  python tools/module_sign.py emit-header pubkey.hex --output tools/keys/module_pubkey.h
  python tools/module_sign.py self-test

Key files are plain hex ("x:y" for the public key, "d" for the private
key).  No external dependencies.
"""

import argparse
import hashlib
import hmac
import os
import struct
import sys

# ================================================================
# Signature header constants (must match kernel/module_sign.c)
# ================================================================
MODULE_SIGN_MAGIC    = 0x4543445341534947  # "ECDSASIG"
MODULE_SIGN_VERSION  = 2
MODULE_SIGN_SIZE     = 64                   # r (32) + s (32)
MODULE_SIGN_RESERVED = 32
HEADER_TOTAL_SIZE    = 8 + 4 + 4 + MODULE_SIGN_SIZE + MODULE_SIGN_RESERVED  # 112

# ================================================================
# secp256r1 (NIST P-256) domain parameters
# ================================================================
P = 0xFFFFFFFF00000001000000000000000000000000FFFFFFFFFFFFFFFFFFFFFFFF
N = 0xFFFFFFFF00000000FFFFFFFFFFFFFFFFBCE6FAADA7179E84F3B9CAC2FC632551
GX = 0x6B17D1F2E12C4247F8BCE6E563A440F277037D812DEB33A0F4A13945D898C296
GY = 0x4FE342E2FE1A7F9B8EE7EB4A7C0F9E162BCE33576B315ECECBB6406837BF51F5

# ================================================================
# Point arithmetic on secp256r1 (affine coordinates)
# ================================================================

def point_add(x1, y1, x2, y2):
    """Add two affine curve points.  Returns (x3, y3) or None for O."""
    if x1 is None:
        return x2, y2
    if x2 is None:
        return x1, y1
    if x1 == x2 and (y1 + y2) % P == 0:
        return None, None  # P + (-P) = O
    if x1 == x2 and y1 == y2:
        # P-256: y^2 = x^3 - 3x + b, so the doubling slope is
        # (3*x^2 + a) / (2*y) = (3*x^2 - 3) / (2*y).
        lam = (3 * x1 * x1 - 3) * pow(2 * y1, P - 2, P) % P
    else:
        lam = (y2 - y1) * pow((x2 - x1) % P, P - 2, P) % P
    x3 = (lam * lam - x1 - x2) % P
    y3 = (lam * (x1 - x3) - y1) % P
    return x3, y3


def point_mul(k, x, y):
    """Scalar multiplication k * (x, y) via double-and-add."""
    if k == 0 or k % N == 0:
        return None, None
    rx, ry = None, None
    px, py = x % P, y % P
    while k:
        if k & 1:
            rx, ry = point_add(rx, ry, px, py)
        px, py = point_add(px, py, px, py)
        k >>= 1
    return rx, ry


# ================================================================
# ECDSA signing with RFC 6979 deterministic nonces
# ================================================================
#
# FIXED (v4.5.1): P2-RFC6979 — the previous signer derived the nonce
# with a self-made "RFC 6979-lite" (k = SHA256(d || digest) mod n).
# That scheme is deterministic but NOT the standard: it does not use
# the HMAC-DRBG construction and does not perform the bits2octets
# modular reduction, so it deviates from the published algorithm.
# This is the full RFC 6979 §3.2 generation: bits2int / bits2octets /
# int2octets over SHA-256 (hlen=32, qlen=256), matching the
# specification (x9.62-2005 FIPS 186-4 reference).  Verification is
# unaffected (ECDSA verify never generates nonces); existing
# signatures remain valid.

def _int2octets(x):
    return x.to_bytes(32, 'big')


def _bits2int(b):
    return int.from_bytes(b, 'big')


def _bits2octets(h1):
    """bits2octets(h1) = int2octets(bits2int(h1) mod q), RFC 6979 §2.3.4."""
    z1 = _bits2int(h1)
    z2 = z1 - N
    return _int2octets(z1 if z2 < 0 else z2)


def _rfc6979_nonce(digest, d):
    """RFC 6979 §3.2 HMAC-DRBG nonce generation for SHA-256/q=256-bit."""
    hlen = 32
    x = _int2octets(d)
    h1 = _bits2octets(digest)
    V = b'\x01' * hlen
    K = b'\x00' * hlen
    K = hmac.new(K, V + b'\x00' + x + h1, hashlib.sha256).digest()
    V = hmac.new(K, V, hashlib.sha256).digest()
    K = hmac.new(K, V + b'\x01' + x + h1, hashlib.sha256).digest()
    V = hmac.new(K, V, hashlib.sha256).digest()
    while True:
        T = b''
        while len(T) < hlen:
            V = hmac.new(K, V, hashlib.sha256).digest()
            T += V
        k = _bits2int(T)
        if 1 <= k < N:
            return k
        K = hmac.new(K, V + b'\x00', hashlib.sha256).digest()
        V = hmac.new(K, V, hashlib.sha256).digest()


def ecdsa_sign(digest, d):
    """Sign a 32-byte digest with private scalar d.
    Returns (r, s) as 32-byte big-endian integers, or None on failure."""
    z = _bits2int(digest)
    k = _rfc6979_nonce(digest, d)
    for _ in range(32):  # retry with the DRBG if r or s is 0
        rx, _ry = point_mul(k, GX, GY)
        r = rx % N
        if r == 0:
            k = _rfc6979_nonce(digest, d + 1)
            continue
        s = (pow(k, N - 2, N) * (z + r * d)) % N
        if s == 0:
            k = _rfc6979_nonce(digest, d + 1)
            continue
        return r.to_bytes(32, 'big'), s.to_bytes(32, 'big')
    return None


def ecdsa_verify(digest, r_bytes, s_bytes, qx, qy):
    """Verify an ECDSA signature over a 32-byte digest."""
    r = _bits2int(r_bytes)
    s = _bits2int(s_bytes)
    if not (1 <= r < N and 1 <= s < N):
        return False
    z = _bits2int(digest)
    w = pow(s, N - 2, N)
    u1 = (z * w) % N
    u2 = (r * w) % N
    p1 = point_mul(u1, GX, GY)
    p2 = point_mul(u2, qx, qy)
    x, _y = point_add(p1[0], p1[1], p2[0], p2[1])
    if x is None:
        return False
    return (x % N) == r


# ================================================================
# Key file I/O (plain hex, no external formats)
# ================================================================

def generate_keypair():
    d = int.from_bytes(os.urandom(32), 'big') % N
    if d == 0:
        d = 1
    qx, qy = point_mul(d, GX, GY)
    return d, qx, qy


def save_private_key(path, d):
    with open(path, 'w', encoding='ascii') as f:
        f.write('%064x\n' % d)
    if os.name != 'nt':
        os.chmod(path, 0o600)
    print('Private key saved to: %s (mode 0600)' % path)


def load_private_key(path):
    with open(path, 'r', encoding='ascii') as f:
        d = int(f.read().strip(), 16)
    if not (1 <= d < N):
        print('ERROR: private key out of range', file=sys.stderr)
        sys.exit(1)
    return d


def save_public_key(path, qx, qy):
    with open(path, 'w', encoding='ascii') as f:
        f.write('%064x:%064x\n' % (qx, qy))
    print('Public key saved to: %s' % path)


def load_public_key(path):
    with open(path, 'r', encoding='ascii') as f:
        parts = f.read().strip().split(':')
    if len(parts) != 2:
        print('ERROR: public key must be "x:y" hex', file=sys.stderr)
        sys.exit(1)
    return int(parts[0], 16), int(parts[1], 16)


# ================================================================
# Signature header I/O
# ================================================================

def build_signature_header(r_bytes, s_bytes):
    header = struct.pack('<Q', MODULE_SIGN_MAGIC)
    header += struct.pack('<I', MODULE_SIGN_VERSION)
    header += struct.pack('<I', MODULE_SIGN_SIZE)
    header += r_bytes + s_bytes
    header += b'\x00' * MODULE_SIGN_RESERVED
    assert len(header) == HEADER_TOTAL_SIZE
    return header


def parse_signature_header(data):
    if len(data) < HEADER_TOTAL_SIZE:
        raise ValueError('file too small for a signature header')
    hdr_start = len(data) - HEADER_TOTAL_SIZE
    module_data = data[:hdr_start]
    magic, version, sig_size = struct.unpack_from('<QII', data, hdr_start)
    if magic != MODULE_SIGN_MAGIC:
        raise ValueError('bad signature magic (not signed by this tool)')
    if version != MODULE_SIGN_VERSION:
        raise ValueError('unsupported signature version %d' % version)
    if sig_size != MODULE_SIGN_SIZE:
        raise ValueError('bad signature size %d' % sig_size)
    sig = data[hdr_start + 16:hdr_start + 16 + MODULE_SIGN_SIZE]
    return module_data, sig[:32], sig[32:64]


# ================================================================
# Commands
# ================================================================

def cmd_gen_key(args):
    d, qx, qy = generate_keypair()
    save_private_key(args.privkey, d)
    save_public_key(args.pubkey, qx, qy)


def cmd_sign(args):
    d = load_private_key(args.key)
    with open(args.module, 'rb') as f:
        module_data = f.read()
    digest = hashlib.sha256(module_data).digest()
    sig = ecdsa_sign(digest, d)
    if sig is None:
        print('ERROR: signing failed', file=sys.stderr)
        sys.exit(1)
    r_bytes, s_bytes = sig
    header = build_signature_header(r_bytes, s_bytes)
    out = args.output or (args.module + '.signed')
    with open(out, 'wb') as f:
        f.write(module_data + header)
    print('Signed %s -> %s (%d bytes + %d-byte header)'
          % (args.module, out, len(module_data), HEADER_TOTAL_SIZE))


def cmd_verify(args):
    qx, qy = load_public_key(args.key)
    with open(args.module, 'rb') as f:
        data = f.read()
    try:
        module_data, r_bytes, s_bytes = parse_signature_header(data)
    except ValueError as e:
        print('VERIFY FAIL: %s' % e)
        sys.exit(1)
    digest = hashlib.sha256(module_data).digest()
    if ecdsa_verify(digest, r_bytes, s_bytes, qx, qy):
        print('VERIFY OK: ECDSA P-256 signature valid')
    else:
        print('VERIFY FAIL: signature does not match')
        sys.exit(1)


def cmd_emit_header(args):
    qx, qy = load_public_key(args.pubkey)
    out = args.output or 'build/pubkey.h'
    # The kernel represents a 256-bit value as u256 { uint64_t d[4] } with
    # d[0] the LEAST significant limb (see kernel/module_sign.c u256_from_be:
    # the last big-endian byte lands in d[0]).  MODULE_PUBKEY_QX0 must
    # therefore be the low 64 bits of Qx, QX3 the high 64 bits.  Emitting
    # the words in big-endian order here made every verify fail.
    words_x = [(qx >> (64 * i)) & 0xFFFFFFFFFFFFFFFF for i in range(4)]
    words_y = [(qy >> (64 * i)) & 0xFFFFFFFFFFFFFFFF for i in range(4)]
    lines = [
        '/* Auto-generated by tools/module_sign.py emit-header. DO NOT EDIT. */',
        '#ifndef AURORA_MODULE_PUBKEY_H',
        '#define AURORA_MODULE_PUBKEY_H',
        '/* secp256r1 public key Q = (Qx, Qy) as 8 x uint64_t little-endian',
        ' * limbs: QX0/QY0 are the least significant 64 bits (the kernel\'s',
        ' * u256 { uint64_t d[4] } convention, d[0] = LSB).  Source of truth:',
        ' * tools/keys/module_signing_pub.hex; `make check-module-key`. */',
        '#define MODULE_PUBKEY_QX0 0x%016xULL' % words_x[0],
        '#define MODULE_PUBKEY_QX1 0x%016xULL' % words_x[1],
        '#define MODULE_PUBKEY_QX2 0x%016xULL' % words_x[2],
        '#define MODULE_PUBKEY_QX3 0x%016xULL' % words_x[3],
        '#define MODULE_PUBKEY_QY0 0x%016xULL' % words_y[0],
        '#define MODULE_PUBKEY_QY1 0x%016xULL' % words_y[1],
        '#define MODULE_PUBKEY_QY2 0x%016xULL' % words_y[2],
        '#define MODULE_PUBKEY_QY3 0x%016xULL' % words_y[3],
        '#endif /* AURORA_MODULE_PUBKEY_H */',
        '',
    ]
    os.makedirs(os.path.dirname(out) or '.', exist_ok=True)
    with open(out, 'w', encoding='ascii') as f:
        f.write('\n'.join(lines))
    print('Wrote %s (kernel public key header: little-endian u256 limbs)' % out)


def cmd_self_test():
    """End-to-end selftest of the signing math (sign + verify + tamper)."""
    d, qx, qy = generate_keypair()
    data = b'AuroraOS module signing self-test payload'
    digest = hashlib.sha256(data).digest()
    r_bytes, s_bytes = ecdsa_sign(digest, d)
    assert ecdsa_verify(digest, r_bytes, s_bytes, qx, qy), 'verify(valid) failed'
    tampered = bytearray(digest)
    tampered[0] ^= 0xFF
    assert not ecdsa_verify(bytes(tampered), r_bytes, s_bytes, qx, qy), \
        'verify(tampered) must fail'
    print('SELFTEST OK: sign, verify and tamper-detection all behave correctly')


def main():
    parser = argparse.ArgumentParser(description='AuroraOS module signing tool (pure stdlib ECDSA P-256)')
    sub = parser.add_subparsers(dest='command', required=True)

    p = sub.add_parser('gen-key', help='generate a keypair')
    p.add_argument('privkey', help='private key output (.hex)')
    p.add_argument('pubkey', help='public key output (.hex)')
    p.set_defaults(func=cmd_gen_key)

    p = sub.add_parser('sign', help='sign a module')
    p.add_argument('module', help='module file (.ko)')
    p.add_argument('--key', required=True, help='private key file')
    p.add_argument('--output', help='output path (default: <module>.signed)')
    p.set_defaults(func=cmd_sign)

    p = sub.add_parser('verify', help='verify a signed module')
    p.add_argument('module', help='signed module file')
    p.add_argument('--key', required=True, help='public key file')
    p.set_defaults(func=cmd_verify)

    p = sub.add_parser('emit-header', help='emit build/pubkey.h from a public key')
    p.add_argument('pubkey', help='public key file')
    p.add_argument('--output', help='output path (default: build/pubkey.h)')
    p.set_defaults(func=cmd_emit_header)

    p = sub.add_parser('self-test', help='run the built-in crypto selftest')
    p.set_defaults(func=lambda a: cmd_self_test())

    args = parser.parse_args()
    args.func(args)


if __name__ == '__main__':
    main()
