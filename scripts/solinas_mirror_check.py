#!/usr/bin/env python3
# P-256 fast-reduction regression: a Python mirror of the word table and
# fold logic in kernel/module_sign.c solinas_reduce_p256(), checked
# against Python bigint truth.  The table was derived from the true
# residues 2^(32k) mod p (the previous s1..s9 decomposition in the
# kernel did NOT satisfy the reduction identity — caught by the RFC 6979
# A.2.5 d*G == Q selftest vector and fixed in v4.5.1, P0-ECDSA-REDUCE).
# Keep the table here in sync with module_sign.c.
# Usage: python3 scripts/solinas_mirror_check.py
import random

P = 0xFFFFFFFF00000001000000000000000000000000FFFFFFFFFFFFFFFFFFFFFFFF
M32 = 0xFFFFFFFF
R = (1 << 256) - P   # = 2^224 - 2^192 - 2^96 + 1

contrib = {
 0: [(8,1),(10,-1),(11,-2),(12,-2),(13,-2),(14,-1)],
 1: [(9,1),(10,1),(12,-1),(13,-1),(14,-1),(15,-1)],
 2: [(10,1),(11,1),(13,-1),(14,-1),(15,-1)],
 3: [(8,-1),(10,1),(11,3),(12,3),(13,2),(15,-1)],
 4: [(9,-1),(10,-1),(12,2),(13,2),(14,1)],
 5: [(10,-1),(11,-1),(13,2),(14,2),(15,1)],
 6: [(8,-1),(10,1),(11,1),(12,1),(13,2),(14,3),(15,2)],
 7: [(8,1),(9,-1),(10,-2),(11,-2),(12,-2),(13,-2),(15,3)],
 8: [(9,1),(10,1),(11,1),(12,1),(13,1)],
}

def add_words(acc, wlist):   # unsigned add of a 8-word value
    carry = 0
    for i in range(8):
        v = acc[i] + wlist[i] + carry
        acc[i] = v & M32
        carry = v >> 32
    return carry

def sub_words(acc, wlist):
    borrow = 0
    for i in range(8):
        pi = acc[i]
        v = pi - wlist[i] - borrow
        acc[i] = v & M32
        borrow = 1 if pi < wlist[i] + borrow else 0
    return borrow

def reduce(c):
    acc = [0] * 9
    for i in range(8):
        v = acc[i] + c[i]
        for (k, co) in contrib.get(i, []):
            v += co * c[k]
        acc[i] = v & M32
        acc[i + 1] += v >> 32
    v = acc[8]
    for (k, co) in contrib.get(8, []):
        v += co * c[k]
    acc[8] = v

    # fold: val = acc[0..7] + acc[8] * R   (signed)
    for _ in range(3):
        c8 = acc[8]
        if -1 <= c8 <= 1:
            break
        acc[8] = 0
        acc[0] += c8
        acc[3] -= c8
        acc[6] -= c8
        acc[7] += c8
        for i in range(8):
            v = acc[i]
            acc[i] = v & M32
            acc[i + 1] += v >> 32

    c8 = acc[8]
    acc[8] = 0
    rw = [(R >> (32 * i)) & M32 for i in range(8)]
    pw = [(P >> (32 * i)) & M32 for i in range(8)]
    if c8 == 1:
        add_words(acc, rw)
    elif c8 == -1:
        sub_words(acc, rw)
    # final canonical: while >= p subtract
    for _ in range(4):
        ge = 0
        for i in range(7, -1, -1):
            if acc[i] > pw[i]:
                ge = 1
                break
            if acc[i] < pw[i]:
                break
        if not ge:
            break
        sub_words(acc, pw)
    val = 0
    for i in range(7, -1, -1):
        val = (val << 32) | acc[i]
    return val

def to_words(x, n):
    w = []
    for _ in range(n):
        w.append(x & M32)
        x >>= 32
    return w

random.seed(20260817)
for t in range(400000):
    a = random.randrange(1, P)
    b = random.randrange(1, P)
    prod = a * b
    c = to_words(prod, 16)
    if reduce(c) != prod % P:
        print("MISMATCH", hex(a), hex(b))
        raise SystemExit(1)
print("sign-tracked reduction: 400000 random cases OK")

edges = [0, 1, 2, P - 2, P - 1, (1 << 255), (1 << 256) - 1]
for a in edges:
    for b in edges:
        if a >= P or b >= P:
            continue  # u256_mod_mul only sees products of field elements
        prod = a * b
        c = to_words(prod, 16)
        if reduce(c) != prod % P:
            print("EDGE MISMATCH", hex(a), hex(b))
            raise SystemExit(1)
print("edge cases OK")
