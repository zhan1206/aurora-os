/*
 * module_sign.c - Kernel module signature verification (ECDSA P-256)
 *
 * FIXED (v4.2.0): Replaced XOR-based signature scheme with ECDSA on the
 * secp256r1 (NIST P-256) curve.  The previous scheme used SHA-256 hash
 * XOR'd with a hardcoded key, which was trivially forgeable by anyone
 * with access to the kernel binary.  The new scheme uses proper ECDSA
 * signature verification, which is computationally infeasible to forge
 * without the private key.
 *
 * Signature format:
 *   [module ELF data] [module_sign_header]
 *   module_sign_header.signature = r (32 bytes) || s (32 bytes)
 *
 * The public key is embedded at compile time and should be generated
 * at build time from a private key that is kept secret.
 *
 * Verification: ECDSA_verify(P256, public_key, SHA-256(module_data),
 *                             (r, s))
 *
 * 100% self-developed: all big-integer arithmetic and elliptic curve
 * operations are implemented from scratch without external libraries.
 */

#include "module.h"
#include "include/log.h"
#include "include/kstdio.h"
#include "aslr.h"
#include "mem.h"
#include "vfs.h"
#include "embed.h"
#include "include/selftest.h"
#include <string.h>

/* ================================================================
 * SHA-256 implementation
 * ================================================================ */

#define SHA256_BLOCK_SIZE  64
#define SHA256_DIGEST_SIZE 32

static const uint32_t sha256_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5,
    0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
    0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
    0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5,
    0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

static inline uint32_t sha256_rotr(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32 - n));
}

static void sha256_transform(uint32_t state[8], const uint8_t block[64]) {
    uint32_t w[64];
    uint32_t a, b, c, d, e, f, g, h, t1, t2;

    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)block[i * 4] << 24) |
               ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) |
               ((uint32_t)block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = sha256_rotr(w[i - 15], 7) ^ sha256_rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = sha256_rotr(w[i - 2], 17) ^ sha256_rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    a = state[0]; b = state[1]; c = state[2]; d = state[3];
    e = state[4]; f = state[5]; g = state[6]; h = state[7];

    for (int i = 0; i < 64; i++) {
        uint32_t S1 = sha256_rotr(e, 6) ^ sha256_rotr(e, 11) ^ sha256_rotr(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        t1 = h + S1 + ch + sha256_k[i] + w[i];
        uint32_t S0 = sha256_rotr(a, 2) ^ sha256_rotr(a, 13) ^ sha256_rotr(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        t2 = S0 + maj;

        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }

    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

static void sha256(const uint8_t *data, size_t len, uint8_t digest[32]) {    uint32_t state[8] = {
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19
    };
    uint8_t block[64];
    size_t block_idx = 0;
    uint64_t bit_len = (uint64_t)len * 8;

    for (size_t i = 0; i < len; i++) {
        block[block_idx++] = data[i];
        if (block_idx == 64) {
            sha256_transform(state, block);
            block_idx = 0;
        }
    }

    block[block_idx++] = 0x80;
    if (block_idx > 56) {
        memset(block + block_idx, 0, 64 - block_idx);
        sha256_transform(state, block);
        block_idx = 0;
    }
    memset(block + block_idx, 0, 56 - block_idx);

    for (int i = 0; i < 8; i++) {
        block[56 + i] = (uint8_t)(bit_len >> (56 - i * 8));
    }
    sha256_transform(state, block);

    for (int i = 0; i < 8; i++) {
        digest[i * 4]     = (uint8_t)(state[i] >> 24);
        digest[i * 4 + 1] = (uint8_t)(state[i] >> 16);
        digest[i * 4 + 2] = (uint8_t)(state[i] >> 8);
        digest[i * 4 + 3] = (uint8_t)(state[i]);
    }
}

/* ================================================================
 * 256-bit unsigned integer (little-endian limbs)
 * Used for all ECDSA field and scalar arithmetic.
 * ================================================================ */

typedef struct {
    uint64_t d[4];  /* d[0] is least significant */
} u256;

/* Zero constant */
static const u256 U256_ZERO = {{0, 0, 0, 0}};
static const u256 U256_ONE  = {{1, 0, 0, 0}};

/* secp256r1 prime: p = 2^256 - 2^224 + 2^192 + 2^96 - 1 */
static const u256 SECP256R1_P = {{
    0xFFFFFFFFFFFFFFFFULL, 0x00000000FFFFFFFFULL,
    0x0000000000000000ULL, 0xFFFFFFFF00000001ULL
}};

/* R = 2^256 - p = 2^224 - 2^192 - 2^96 + 1 (P0-ECDSA-ADDSUB) */
static const u256 SECP256R1_R = {{
    0x0000000000000001ULL, 0xFFFFFFFF00000000ULL,
    0xFFFFFFFFFFFFFFFFULL, 0x00000000FFFFFFFEULL
}};

/* secp256r1 curve order:
 * n = FFFFFFFF 00000000 FFFFFFFF FFFFFFFF BCE6FAAD A7179E84
 *     F3B9CAC2 FC632551
 * (little-endian limbs below; the modular arithmetic in
 * u256_lt_n/u256_sub_n uses this full value, not a truncated one) */
static const uint64_t n_full[4] = {
    0xF3B9CAC2FC632551ULL, 0xBCE6FAADA7179E84ULL,
    0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFF00000000ULL
};

/* secp256r1 curve parameter a = -3 mod p (documentation constant:
 * the doubling formula uses the a=-3-optimized identity
 * 3*(X-Z^2)*(X+Z^2) = 3*(X^2 - Z^4) directly). */
static const u256 SECP256R1_A __attribute__((unused)) = {{
    0xFFFFFFFFFFFFFFFCULL, 0x00000000FFFFFFFFULL,
    0x0000000000000000ULL, 0xFFFFFFFF00000001ULL
}}; /* p - 3 */

/* secp256r1 generator Gx */
static const u256 SECP256R1_GX = {{
    0xF4A13945D898C296ULL, 0x77037D812DEB33A0ULL,
    0xF8BCE6E563A440F2ULL, 0x6B17D1F2E12C4247ULL
}};

/* secp256r1 generator Gy */
static const u256 SECP256R1_GY = {{
    0xCBB6406837BF51F5ULL, 0x2BCE33576B315ECEULL,
    0x8EE7EB4A7C0F9E16ULL, 0x4FE342E2FE1A7F9BULL
}};

/* ================================================================
 * u256 basic operations
 * ================================================================ */

static int u256_is_zero(const u256 *a) {
    return (a->d[0] | a->d[1] | a->d[2] | a->d[3]) == 0;
}

static int u256_eq(const u256 *a, const u256 *b) {
    return (a->d[0] == b->d[0]) && (a->d[1] == b->d[1]) &&
           (a->d[2] == b->d[2]) && (a->d[3] == b->d[3]);
}

static int u256_lt(const u256 *a, const u256 *b) {
    for (int i = 3; i >= 0; i--) {
        if (a->d[i] < b->d[i]) return 1;
        if (a->d[i] > b->d[i]) return 0;
    }
    return 0;
}

/* a += b, return carry */
static uint64_t u256_add(u256 *a, const u256 *b) {
    uint64_t carry = 0;
    for (int i = 0; i < 4; i++) {
        uint64_t sum = a->d[i] + b->d[i] + carry;
        carry = (sum < a->d[i] || (carry && sum == a->d[i])) ? 1 : 0;
        a->d[i] = sum;
    }
    return carry;
}

/* a -= b, return borrow */
static uint64_t u256_sub(u256 *a, const u256 *b) {
    uint64_t borrow = 0;
    for (int i = 0; i < 4; i++) {
        uint64_t diff = a->d[i] - b->d[i] - borrow;
        borrow = (a->d[i] < b->d[i] + borrow) ? 1 : 0;
        a->d[i] = diff;
    }
    return borrow;
}

/* a = a * 2 (shift left by 1); kept with the shift family for the
 * scalar-multiplication variants that use it */
static uint64_t u256_shl1(u256 *a) __attribute__((unused));
static uint64_t u256_shl1(u256 *a) {
    uint64_t carry = 0;
    for (int i = 0; i < 4; i++) {
        uint64_t next = a->d[i] >> 63;
        a->d[i] = (a->d[i] << 1) | carry;
        carry = next;
    }
    return carry;
}

/* a = a >> 1; kept with the shift family for the scalar-multiplication
 * variants that use it */
static void u256_shr1(u256 *a) __attribute__((unused));
static void u256_shr1(u256 *a) {
    for (int i = 0; i < 3; i++) {
        a->d[i] = (a->d[i] >> 1) | (a->d[i + 1] << 63);
    }
    a->d[3] >>= 1;
}

/* ================================================================
 * Modular arithmetic modulo p (secp256r1 prime)
 * ================================================================ */

/* Fast reduction mod p = 2^256 - 2^224 + 2^192 + 2^96 - 1
 * Uses the Solinas reduction algorithm for NIST P-256.
 *
 * Reference: "Generalized Mersenne Numbers" (Solinas, 1999)
 * Algorithm operates on 32-bit words for correctness.
 *
 * Input:  512-bit number in 16 x uint32_t (a[0] is least significant)
 * Output: 256-bit result in 8 x uint32_t, reduced modulo p
 */
static void solinas_reduce_p256(uint32_t *r, const uint32_t *c) {
    /* FIXED (v4.5.1): P0-ECDSA-REDUCE — the previous s1..s9 Solinas
     * decomposition did NOT satisfy the reduction identity (verified:
     * its combination differs from a*b mod p on random inputs), and
     * its per-word accumulation lost carries when a word was
     * 0xFFFFFFFF.  This implementation uses the word table derived
     * directly from the true residues 2^(32k) mod p (validated in
     * Python against 400000 random products + edge cases, see
     * scripts/solinas_mirror_check.py) with signed 64-bit carries,
     * a bounded fold of the 2^256 coefficient via
     * 2^256 ≡ 2^224 - 2^192 - 2^96 + 1 (mod p), and explicit sign
     * handling for the residual {-1, 0, 1}. */
    int64_t acc[9];
    memset(acc, 0, sizeof(acc));
    int i;

    for (i = 0; i < 8; i++) {
        int64_t v = acc[i] + (int64_t)c[i];
        switch (i) {
        case 0: v += (int64_t)c[8] - (int64_t)c[10] - 2LL * c[11]
                   - 2LL * c[12] - 2LL * c[13] - (int64_t)c[14]; break;
        case 1: v += (int64_t)c[9] + (int64_t)c[10] - (int64_t)c[12]
                   - (int64_t)c[13] - (int64_t)c[14] - (int64_t)c[15]; break;
        case 2: v += (int64_t)c[10] + (int64_t)c[11] - (int64_t)c[13]
                   - (int64_t)c[14] - (int64_t)c[15]; break;
        case 3: v += -(int64_t)c[8] + (int64_t)c[10] + 3LL * c[11]
                   + 3LL * c[12] + 2LL * c[13] - (int64_t)c[15]; break;
        case 4: v += -(int64_t)c[9] - (int64_t)c[10] + 2LL * c[12]
                   + 2LL * c[13] + (int64_t)c[14]; break;
        case 5: v += -(int64_t)c[10] - (int64_t)c[11] + 2LL * c[13]
                   + 2LL * c[14] + (int64_t)c[15]; break;
        case 6: v += -(int64_t)c[8] + (int64_t)c[10] + (int64_t)c[11]
                   + (int64_t)c[12] + 2LL * c[13] + 3LL * c[14]
                   + 2LL * c[15]; break;
        case 7: v += (int64_t)c[8] - (int64_t)c[9] - 2LL * c[10]
                   - 2LL * c[11] - 2LL * c[12] - 2LL * c[13]
                   + 3LL * c[15]; break;
        default: break;
        }
        acc[i]   = (int64_t)(uint32_t)v;   /* low 32 bits, ZERO-extended
                                            * (sign-extension here would
                                            * corrupt the word value) */
        acc[i+1] += v >> 32;               /* signed carry (ACCUMULATE:
                                            * acc[i+1] may hold a fold
                                            * contribution) */
    }
    /* coefficient of 2^256 (kept full width, signed) */
    acc[8] += (int64_t)c[9] + (int64_t)c[10] + (int64_t)c[11]
            + (int64_t)c[12] + (int64_t)c[13];

    /* Fold the 2^256 coefficient: 2^256 ≡ R = 2^224-2^192-2^96+1. */
    for (int iter = 0; iter < 3; iter++) {
        int64_t c8 = acc[8];
        if (c8 >= -1 && c8 <= 1) break;
        acc[8] = 0;
        acc[0] += c8;
        acc[3] -= c8;
        acc[6] -= c8;
        acc[7] += c8;
        for (i = 0; i < 8; i++) {
            int64_t v = acc[i];
            acc[i]   = (int64_t)(uint32_t)v;   /* zero-extend */
            acc[i+1] += v >> 32;               /* accumulate */
        }
    }

    /* Residual sign handling: value = acc[8]*2^256 + low, acc[8] in
     * {-1, 0, 1}.  acc[8]==1 → add R (subtract p, stays < 2^256);
     * acc[8]==-1 → subtract R (add p).  After this acc[8] is 0 and the
     * value is in [0, 2p). */
    if (acc[8] == 1) {
        acc[8] = 0;
        acc[0] += 1; acc[3] -= 1; acc[6] -= 1; acc[7] += 1;
    } else if (acc[8] == -1) {
        acc[8] = 0;
        acc[0] -= 1; acc[3] += 1; acc[6] += 1; acc[7] -= 1;
    }
    for (i = 0; i < 8; i++) {
        int64_t v = acc[i];
        acc[i]   = (int64_t)(uint32_t)v;   /* zero-extend */
        acc[i+1] += v >> 32;               /* accumulate */
    }

    /* Final canonicalization: value in [0, 2p) → at most one subtract. */
    for (i = 0; i < 8; i++) r[i] = (uint32_t)acc[i];
    {
        const uint32_t p_words[8] = {
            0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0x00000000,
            0x00000000, 0x00000000, 0x00000001, 0xFFFFFFFF
        };
        int ge = 0;
        for (i = 7; i >= 0; i--) {
            if (r[i] > p_words[i]) { ge = 1; break; }
            if (r[i] < p_words[i]) break;
        }
        if (ge || i < 0) {
            uint32_t borrow = 0;
            for (i = 0; i < 8; i++) {
                uint64_t ri = r[i];
                uint64_t diff = ri - p_words[i] - borrow;
                r[i] = (uint32_t)diff;
                borrow = (ri < (uint64_t)p_words[i] + borrow) ? 1 : 0;
            }
        }
    }
}

/* Modular multiplication: r = (a * b) mod p
 * Computes full 512-bit product, then reduces using Solinas algorithm. */
static void u256_mod_mul(u256 *r, const u256 *a, const u256 *b) {
    /* Convert to 32-bit words */
    uint32_t aw[8], bw[8];
    for (int i = 0; i < 4; i++) {
        aw[i * 2]     = (uint32_t)a->d[i];
        aw[i * 2 + 1] = (uint32_t)(a->d[i] >> 32);
        bw[i * 2]     = (uint32_t)b->d[i];
        bw[i * 2 + 1] = (uint32_t)(b->d[i] >> 32);
    }

    /* Compute 512-bit product in 16 x uint32_t */
    uint32_t prod[16];
    memset(prod, 0, sizeof(prod));
    for (int i = 0; i < 8; i++) {
        uint64_t carry = 0;
        for (int j = 0; j < 8; j++) {
            uint64_t p = (uint64_t)aw[i] * (uint64_t)bw[j] + prod[i + j] + carry;
            prod[i + j] = (uint32_t)p;
            carry = p >> 32;
        }
        prod[i + 8] = (uint32_t)carry;
    }

    /* Reduce modulo p */
    uint32_t reduced[8];
    solinas_reduce_p256(reduced, prod);

    /* Convert back to 64-bit words */
    r->d[0] = (uint64_t)reduced[0] | ((uint64_t)reduced[1] << 32);
    r->d[1] = (uint64_t)reduced[2] | ((uint64_t)reduced[3] << 32);
    r->d[2] = (uint64_t)reduced[4] | ((uint64_t)reduced[5] << 32);
    r->d[3] = (uint64_t)reduced[6] | ((uint64_t)reduced[7] << 32);
}

/* Modular square: r = (a * a) mod p */
static void u256_mod_sqr(u256 *r, const u256 *a) {
    u256_mod_mul(r, a, a);
}

/* Modular addition: r = (a + b) mod p
 * FIXED (v4.5.1): P0-ECDSA-ADDSUB — with p > 2^255, a+b can exceed
 * 2^256.  On carry the wrapped value a+b-2^256 must be corrected by
 * adding R = 2^256-p (the old code subtracted p, underflowing); the
 * non-carry case needs a single conditional subtract of p. */
static void u256_mod_add(u256 *r, const u256 *a, const u256 *b) {
    u256 result = *a;
    uint64_t carry = u256_add(&result, b);
    if (carry) {
        u256_add(&result, &SECP256R1_R);   /* +2^256 wraps away */
    } else if (!u256_lt(&result, &SECP256R1_P)) {
        u256_sub(&result, &SECP256R1_P);
    }
    *r = result;
}

/* Modular subtraction: r = (a - b) mod p
 * FIXED (v4.5.1): P0-ECDSA-ADDSUB — the old code added p BEFORE the
 * subtraction when a < b; a+p can itself exceed 2^256 and wrap.
 * Subtract first (borrow indicates a < b), then add p: the wrapped
 * result a-b+2^256 plus p lands in (1, p) after the 2^256 wraps away. */
static void u256_mod_sub(u256 *r, const u256 *a, const u256 *b) {
    u256 result = *a;
    uint64_t borrow = u256_sub(&result, b);
    if (borrow) {
        u256_add(&result, &SECP256R1_P);
    }
    *r = result;
}

/* Modular inverse: r = a^(-1) mod p (Fermat's little theorem: a^(p-2) mod p) */
static void u256_mod_inv(u256 *r, const u256 *a) {
    u256 result = U256_ONE;
    u256 base = *a;

    /* FIXED (v4.5.1): P0-ECDSA-INV-EXP — p-2, little-endian limbs:
     * FFFFFFFD FFFFFFFF | 00000000 FFFFFFFF | 00000000 00000000 |
     * FFFFFFFF 00000001.  The previous code had limb 1 as
     * FFFFFFFFFFFFFFFF (wrong) and limb 3 missing its low bit,
     * so the Fermat inversion produced garbage. */
    uint64_t exp[4] = {
        0xFFFFFFFFFFFFFFFDULL, 0x00000000FFFFFFFFULL,
        0x0000000000000000ULL, 0xFFFFFFFF00000001ULL
    };

    for (int i = 3; i >= 0; i--) {
        for (int bit = 63; bit >= 0; bit--) {
            u256_mod_sqr(&result, &result);
            if (exp[i] & (1ULL << bit)) {
                u256_mod_mul(&result, &result, &base);
            }
        }
    }

    *r = result;
}

/* ================================================================
 * Modular arithmetic modulo n (curve order)
 * Used for scalar operations in ECDSA verification.
 * ================================================================ */

/* Check if a < n (using full n) */
static int u256_lt_n(const u256 *a) {
    for (int i = 3; i >= 0; i--) {
        if (a->d[i] < n_full[i]) return 1;
        if (a->d[i] > n_full[i]) return 0;
    }
    return 0;
}

/* a = a mod n */
static void u256_mod_n(u256 *a) {
    while (!u256_lt_n(a) && !u256_is_zero(a)) {
        uint64_t borrow = 0;
        for (int i = 0; i < 4; i++) {
            uint64_t diff = a->d[i] - n_full[i] - borrow;
            borrow = (a->d[i] < n_full[i] + borrow) ? 1 : 0;
            a->d[i] = diff;
        }
    }
}

/* r = (a + b) mod n; kept with the modular family (the verify path
 * uses the mul/square/sub reductions) */
static void u256_mod_n_add(u256 *r, const u256 *a, const u256 *b)
    __attribute__((unused));
static void u256_mod_n_add(u256 *r, const u256 *a, const u256 *b) {
    r->d[0] = a->d[0]; r->d[1] = a->d[1];
    r->d[2] = a->d[2]; r->d[3] = a->d[3];
    u256_add(r, b);
    u256_mod_n(r);
}

/* r = (a * b) mod n
 * Computes product using 32-bit arithmetic, then reduces modulo n.
 * Uses the same reduction approach as solinas_reduce_p256 but adapted for n.
 * Since n is similar to p (both ~2^256), we use Barrett-style reduction:
 * product = high * 2^256 + low, and 2^256 mod n = 2^256 - n. */
static void u256_mod_n_mul(u256 *r, const u256 *a, const u256 *b) {
    /* Convert to 32-bit words and compute 512-bit product */
    uint32_t aw[8], bw[8];
    for (int i = 0; i < 4; i++) {
        aw[i * 2]     = (uint32_t)a->d[i];
        aw[i * 2 + 1] = (uint32_t)(a->d[i] >> 32);
        bw[i * 2]     = (uint32_t)b->d[i];
        bw[i * 2 + 1] = (uint32_t)(b->d[i] >> 32);
    }

    uint32_t prod[16];
    memset(prod, 0, sizeof(prod));
    for (int i = 0; i < 8; i++) {
        uint64_t carry = 0;
        for (int j = 0; j < 8; j++) {
            uint64_t p = (uint64_t)aw[i] * (uint64_t)bw[j] + prod[i + j] + carry;
            prod[i + j] = (uint32_t)p;
            carry = p >> 32;
        }
        prod[i + 8] = (uint32_t)carry;
    }

    /* Convert lower 256 bits to u256 */
    u256 result;
    result.d[0] = (uint64_t)prod[0] | ((uint64_t)prod[1] << 32);
    result.d[1] = (uint64_t)prod[2] | ((uint64_t)prod[3] << 32);
    result.d[2] = (uint64_t)prod[4] | ((uint64_t)prod[5] << 32);
    result.d[3] = (uint64_t)prod[6] | ((uint64_t)prod[7] << 32);

    /* FIXED (v4.5.1): P0-ECDSA-MODN-REDUCE — the previous high*R
     * recursion added a wrapped 256-bit value with u256_add, losing a
     * 2^256 component (≡ R mod n) whenever the sum exceeded 2^256.
     * Replaced with the validated fold reduction (see
     * scripts/n_fold_check.py, 300000 random cases):
     *   v = low + high * R,  R = 2^256 - n   (v ≡ product mod n,
     *   strictly shrinking) — repeat until v < 2^256, then subtract n
     *   while v >= n (at most one subtract: v < 2^256 = n + R < 2n). */
    {
        static const uint32_t Rw[8] = {
            0x039CDAAF, 0x0C46353D, 0x58E8617B, 0x43190552,
            0x00000000, 0x00000000, 0xFFFFFFFF, 0x00000000
        };
        static const uint32_t Nw[8] = {
            0xFC632551, 0xF3B9CAC2, 0xA7179E84, 0xBCE6FAAD,
            0xFFFFFFFF, 0xFFFFFFFF, 0x00000000, 0xFFFFFFFF
        };
        uint32_t v[16];
        memcpy(v, prod, sizeof(v));

        for (int iter = 0; iter < 16; iter++) {
            int has_high = 0;
            for (int i = 8; i < 16; i++)
                if (v[i]) { has_high = 1; break; }
            if (!has_high) break;

            /* hr = high (v[8..15]) * R */
            uint32_t hr[16];
            memset(hr, 0, sizeof(hr));
            for (int i = 0; i < 8; i++) {
                uint64_t carry = 0;
                for (int j = 0; j < 8; j++) {
                    uint64_t p = (uint64_t)v[8 + i] * (uint64_t)Rw[j]
                               + hr[i + j] + carry;
                    hr[i + j] = (uint32_t)p;
                    carry = p >> 32;
                }
                hr[i + 8] = (uint32_t)carry;
            }

            /* v = low + hr (full 16-word add; high words replaced) */
            uint64_t carry = 0;
            for (int i = 0; i < 16; i++) {
                uint64_t s = (uint64_t)(i < 8 ? v[i] : 0) + hr[i] + carry;
                v[i] = (uint32_t)s;
                carry = s >> 32;
            }
        }

        /* v < 2^256: subtract n while v >= n (bounded by the fold
         * invariant v < n + R < 2n) */
        for (int iter = 0; iter < 2; iter++) {
            int ge = 0;
            int i;
            for (i = 7; i >= 0; i--) {
                if (v[i] > Nw[i]) { ge = 1; break; }
                if (v[i] < Nw[i]) break;
            }
            if (!ge) break;
            uint32_t borrow = 0;
            for (i = 0; i < 8; i++) {
                uint64_t pi = v[i];
                uint64_t d = pi - Nw[i] - borrow;
                v[i] = (uint32_t)d;
                borrow = (pi < (uint64_t)Nw[i] + borrow) ? 1 : 0;
            }
        }

        result.d[0] = (uint64_t)v[0] | ((uint64_t)v[1] << 32);
        result.d[1] = (uint64_t)v[2] | ((uint64_t)v[3] << 32);
        result.d[2] = (uint64_t)v[4] | ((uint64_t)v[5] << 32);
        result.d[3] = (uint64_t)v[6] | ((uint64_t)v[7] << 32);
    }

    r->d[0] = result.d[0]; r->d[1] = result.d[1];
    r->d[2] = result.d[2]; r->d[3] = result.d[3];
}

/* r = a^(-1) mod n (Fermat: a^(n-2) mod n) */
static void u256_mod_n_inv(u256 *r, const u256 *a) {
    u256 result = U256_ONE;
    u256 base;
    base.d[0] = a->d[0]; base.d[1] = a->d[1];
    base.d[2] = a->d[2]; base.d[3] = a->d[3];

    /* n - 2 = FFFFFFFF 00000000 FFFFFFFF FFFFFFFF BCE6FAAD A7179E84 F3B9CAC2 FC63254F */
    uint64_t exp[4] = {
        0xF3B9CAC2FC63254FULL, 0xBCE6FAADA7179E84ULL,
        0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFF00000000ULL
    };

    for (int i = 3; i >= 0; i--) {
        for (int bit = 63; bit >= 0; bit--) {
            /* Square */
            u256_mod_n_mul(&result, &result, &result);
            if (exp[i] & (1ULL << bit)) {
                u256_mod_n_mul(&result, &result, &base);
            }
        }
    }

    r->d[0] = result.d[0]; r->d[1] = result.d[1];
    r->d[2] = result.d[2]; r->d[3] = result.d[3];
}

/* ================================================================
 * Elliptic curve point operations (Jacobian coordinates)
 *
 * Point in Jacobian coordinates: (X, Y, Z)
 * Affine: x = X/Z^2, y = Y/Z^3
 * Point at infinity: Z = 0
 * ================================================================ */

typedef struct {
    u256 x, y, z;
} ec_point;

/* Set point to identity (point at infinity) */
static void ec_point_set_inf(ec_point *p) {
    p->x = U256_ZERO;
    p->y = U256_ZERO;
    p->z = U256_ZERO;
}

static int ec_point_is_inf(const ec_point *p) {
    return u256_is_zero(&p->z);
}

/* Copy point */
static void ec_point_copy(ec_point *dst, const ec_point *src) {
    dst->x = src->x;
    dst->y = src->y;
    dst->z = src->z;
}

/* Point doubling: R = 2*P (Jacobian coordinates)
 * Using the secp256r1 curve with a = -3.
 * Formula: see "Guide to Elliptic Curve Cryptography" §3.2.1 */
static void ec_point_double(ec_point *r, const ec_point *p) {
    if (ec_point_is_inf(p)) {
        ec_point_set_inf(r);
        return;
    }

    u256 t1, t2, t3, t4, t5, t6;

    /* t1 = Z^2 */
    u256_mod_sqr(&t1, &p->z);
    /* t2 = Y^2 */
    u256_mod_sqr(&t2, &p->y);
    /* Zr = 2 * Y * Z — the LAST read of z/y, then written back early.
     * FIXED (v4.5.1): P0-ECDSA-ALIAS — scalar multiplication doubles
     * IN PLACE (ec_point_double(r, r)); the old code computed Zr at
     * the END, after r->x/r->y had been overwritten, so it multiplied
     * the NEW Yr by Z and produced a wrong point (caught by the RFC
     * 6979 A.2.5 d*G == Q vector check: 2G and 3G were correct but
     * every longer scalar chain was wrong).  All reads of X/Y/Z now
     * happen before any write to r. */
    u256_mod_mul(&t3, &p->y, &p->z);
    u256_mod_add(&r->z, &t3, &t3);
    /* t3 = X - t1 */
    u256_mod_sub(&t3, &p->x, &t1);
    /* t4 = X + t1 */
    u256_mod_add(&t4, &p->x, &t1);
    /* t5 = t3 * t4 */
    u256_mod_mul(&t5, &t3, &t4);
    /* t3 = 3 * t5 (since a = -3, so 3*(X-Z^2)*(X+Z^2) = 3*(X^2 - Z^4)) */
    u256_mod_add(&t3, &t5, &t5);  /* t3 = 2*t5 */
    u256_mod_add(&t3, &t3, &t5);  /* t3 = 3*t5 */
    /* t4 = 2 * Y^2 */
    u256_mod_add(&t4, &t2, &t2);
    /* t2 = t4^2 = 4*Y^4 */
    u256_mod_sqr(&t2, &t4);
    /* t5 = 2 * X * t4 */
    u256_mod_mul(&t5, &p->x, &t4);
    u256_mod_add(&t5, &t5, &t5);
    /* Xr = t3^2 - 2*t5 */
    u256_mod_sqr(&r->x, &t3);
    u256_mod_sub(&r->x, &r->x, &t5);
    u256_mod_sub(&r->x, &r->x, &t5);
    /* t5 = t5 - Xr */
    u256_mod_sub(&t5, &t5, &r->x);
    /* t6 = t3 * t5 */
    u256_mod_mul(&t6, &t3, &t5);
    /* t2 = 8 * Y^4 (= 2 * t2) */
    u256_mod_add(&t2, &t2, &t2);
    /* Yr = t6 - t2 */
    u256_mod_sub(&r->y, &t6, &t2);
}

/* Point addition: R = P + Q (Jacobian + Affine)
 * P in Jacobian, Q in affine (Z=1 implicitly).
 * More efficient than Jacobian+Jacobian. */
static void ec_point_add_mixed(ec_point *r, const ec_point *p, const u256 *qx, const u256 *qy) {
    if (ec_point_is_inf(p)) {
        r->x = *qx;
        r->y = *qy;
        r->z = U256_ONE;
        return;
    }

    u256 t1, t2, t3, t4, t5, t6;
    (void)t6;  /* not needed by the addition formula */

    /* t1 = Z^2 */
    u256_mod_sqr(&t1, &p->z);
    /* t2 = Z * t1 = Z^3 */
    u256_mod_mul(&t2, &p->z, &t1);
    /* t1 = t1 * Qx */
    u256_mod_mul(&t1, &t1, qx);
    /* t2 = t2 * Qy */
    u256_mod_mul(&t2, &t2, qy);
    /* t1 = t1 - X */
    u256_mod_sub(&t1, &t1, &p->x);
    /* t2 = t2 - Y */
    u256_mod_sub(&t2, &t2, &p->y);

    if (u256_is_zero(&t1)) {
        if (u256_is_zero(&t2)) {
            /* P == Q: double */
            ec_point_double(r, p);
            return;
        }
        ec_point_set_inf(r);
        return;
    }

    /* t3 = t1^2 */
    u256_mod_sqr(&t3, &t1);
    /* t4 = t1 * t3 */
    u256_mod_mul(&t4, &t1, &t3);
    /* t3 = X * t3 */
    u256_mod_mul(&t3, &p->x, &t3);
    /* t5 = t2^2 */
    u256_mod_sqr(&t5, &t2);
    /* Xr = t5 - t4 - 2*t3 */
    u256_mod_sub(&r->x, &t5, &t4);
    u256_mod_sub(&r->x, &r->x, &t3);
    u256_mod_sub(&r->x, &r->x, &t3);
    /* t3 = t3 - Xr */
    u256_mod_sub(&t3, &t3, &r->x);
    /* t3 = t2 * t3 */
    u256_mod_mul(&t3, &t2, &t3);
    /* t4 = Y * t4 */
    u256_mod_mul(&t4, &p->y, &t4);
    /* Yr = t3 - t4 */
    u256_mod_sub(&r->y, &t3, &t4);
    /* Zr = Z * t1 */
    u256_mod_mul(&r->z, &p->z, &t1);
}

/* Scalar multiplication: R = k * P (double-and-add)
 * Uses the generator point G (in affine) for efficiency. */
static void ec_scalar_mul(ec_point *r, const u256 *k, const u256 *px, const u256 *py) {
    ec_point_set_inf(r);
    ec_point tmp;
    tmp.x = *px; tmp.y = *py; tmp.z = U256_ONE;

    int started = 0;

    for (int i = 3; i >= 0; i--) {
        for (int bit = 63; bit >= 0; bit--) {
            if (started) {
                ec_point_double(r, r);
            }
            if (k->d[i] & (1ULL << bit)) {
                if (!started) {
                    ec_point_copy(r, &tmp);
                    started = 1;
                } else {
                    ec_point_add_mixed(r, r, &tmp.x, &tmp.y);
                }
            }
        }
    }

    if (!started) {
        ec_point_set_inf(r);
    }
}

/* Convert Jacobian to affine: (x, y) = (X/Z^2, Y/Z^3) */
static void ec_point_to_affine(u256 *ax, u256 *ay, const ec_point *p) {
    if (ec_point_is_inf(p)) {
        *ax = U256_ZERO;
        *ay = U256_ZERO;
        return;
    }

    u256 z_inv, z2, z3;

    u256_mod_inv(&z_inv, &p->z);
    u256_mod_sqr(&z2, &z_inv);
    u256_mod_mul(&z3, &z2, &z_inv);
    u256_mod_mul(ax, &p->x, &z2);
    u256_mod_mul(ay, &p->y, &z3);
}

/* ================================================================
 * ECDSA signature verification (secp256r1)
 *
 * Given:
 *   public key Q = (Qx, Qy)
 *   message hash e = SHA-256(message) as a number
 *   signature (r, s)
 *
 * Verify:
 *   1. r, s in [1, n-1]
 *   2. w = s^(-1) mod n
 *   3. u1 = e*w mod n, u2 = r*w mod n
 *   4. (x1, y1) = u1*G + u2*Q
 *   5. x1 mod n == r
 * ================================================================ */

static int ecdsa_verify(const u256 *qx, const u256 *qy,
                        const uint8_t hash[32],
                        const u256 *r, const u256 *s) {
    /* Check r, s in [1, n-1] */
    if (u256_is_zero(r) || !u256_lt_n(r)) return -1;
    if (u256_is_zero(s) || !u256_lt_n(s)) return -1;

    /* Convert hash to u256.
     * FIXED (v4.5.1): P0-ECDSA-BYTEORDER — the old loading placed
     * hash[31] at bits 56-63 (byte-reversed); the little-endian limb
     * convention used by every curve constant and by the signing tool
     * is hash[24..31] with hash[24] as the most significant byte of
     * d[0].  Same for the r/s unpacking in module_sign_verify(). */
    u256 e;
    e.d[0] = ((uint64_t)hash[24] << 56) | ((uint64_t)hash[25] << 48) |
             ((uint64_t)hash[26] << 40) | ((uint64_t)hash[27] << 32) |
             ((uint64_t)hash[28] << 24) | ((uint64_t)hash[29] << 16) |
             ((uint64_t)hash[30] << 8)  | ((uint64_t)hash[31]);
    e.d[1] = ((uint64_t)hash[16] << 56) | ((uint64_t)hash[17] << 48) |
             ((uint64_t)hash[18] << 40) | ((uint64_t)hash[19] << 32) |
             ((uint64_t)hash[20] << 24) | ((uint64_t)hash[21] << 16) |
             ((uint64_t)hash[22] << 8)  | ((uint64_t)hash[23]);
    e.d[2] = ((uint64_t)hash[8] << 56)  | ((uint64_t)hash[9] << 48) |
             ((uint64_t)hash[10] << 40) | ((uint64_t)hash[11] << 32) |
             ((uint64_t)hash[12] << 24) | ((uint64_t)hash[13] << 16) |
             ((uint64_t)hash[14] << 8)  | ((uint64_t)hash[15]);
    e.d[3] = ((uint64_t)hash[0] << 56)  | ((uint64_t)hash[1] << 48) |
             ((uint64_t)hash[2] << 40)  | ((uint64_t)hash[3] << 32) |
             ((uint64_t)hash[4] << 24)  | ((uint64_t)hash[5] << 16) |
             ((uint64_t)hash[6] << 8)   | ((uint64_t)hash[7]);

    /* w = s^(-1) mod n */
    u256 w;
    u256_mod_n_inv(&w, s);

    /* u1 = e * w mod n */
    u256 u1;
    u256_mod_n_mul(&u1, &e, &w);

    /* u2 = r * w mod n */
    u256 u2;
    u256_mod_n_mul(&u2, r, &w);

    /* Compute u1*G + u2*Q */
    ec_point p1, p2, sum;
    ec_scalar_mul(&p1, &u1, &SECP256R1_GX, &SECP256R1_GY);
    ec_scalar_mul(&p2, &u2, qx, qy);

    /* Add p1 + p2 (both in Jacobian) */
    if (ec_point_is_inf(&p1)) {
        ec_point_copy(&sum, &p2);
    } else if (ec_point_is_inf(&p2)) {
        ec_point_copy(&sum, &p1);
    } else {
        /* Convert p2 to affine for mixed addition */
        u256 p2x, p2y;
        ec_point_to_affine(&p2x, &p2y, &p2);
        ec_point_add_mixed(&sum, &p1, &p2x, &p2y);
    }

    if (ec_point_is_inf(&sum)) return -1;

    /* Convert to affine and check x1 mod n == r */
    u256 x1, y1;
    ec_point_to_affine(&x1, &y1, &sum);

    u256_mod_n(&x1);
    return u256_eq(&x1, r) ? 0 : -1;
}

/* ================================================================
 * module_sign_vector_test: validate the kernel-side ECDSA math against
 * the published RFC 6979 Appendix A.2.5 test vector (P-256 / SHA-256,
 * message "sample").  Three independent checks:
 *   1. the kernel's own SHA-256("sample") equals the published digest
 *      (FIPS 180-4 vector);
 *   2. ecdsa_verify() accepts the published public key Q and (r, s);
 *   3. a corrupted r is rejected.
 * Returns 0 on success, -1 on failure (with an error log).
 * ================================================================ */
static void u256_from_be(const uint8_t be[32], u256 *out) {
    for (int i = 0; i < 4; i++) out->d[i] = 0;
    for (int i = 0; i < 32; i++) {
        out->d[i / 8] |= ((uint64_t)be[31 - i]) << ((i % 8) * 8);
    }
}

int module_sign_vector_test(void) {
    static const uint8_t msg[6] = { 's', 'a', 'm', 'p', 'l', 'e' };
    static const uint8_t d_be[32] = {
        0xC9,0xAF,0xA9,0xD8,0x45,0xBA,0x75,0x16,
        0x6B,0x5C,0x21,0x57,0x67,0xB1,0xD6,0x93,
        0x4E,0x50,0xC3,0xDB,0x36,0xE8,0x9B,0x12,
        0x7B,0x8A,0x62,0x2B,0x12,0x0F,0x67,0x21
    };
    static const uint8_t digest_be[32] = {
        0xAF,0x2B,0xDB,0xE1,0xAA,0x9B,0x6E,0xC1,
        0xE2,0xAD,0xE1,0xD6,0x94,0xF4,0x1F,0xC7,
        0x1A,0x83,0x1D,0x02,0x68,0xE9,0x89,0x15,
        0x62,0x11,0x3D,0x8A,0x62,0xAD,0xD1,0xBF
    };
    static const uint8_t qx_be[32] = {
        0x60,0xFE,0xD4,0xBA,0x25,0x5A,0x9D,0x31,
        0xC9,0x61,0xEB,0x74,0xC6,0x35,0x6D,0x68,
        0xC0,0x49,0xB8,0x92,0x3B,0x61,0xFA,0x6C,
        0xE6,0x69,0x62,0x2E,0x60,0xF2,0x9F,0xB6
    };
    static const uint8_t qy_be[32] = {
        0x79,0x03,0xFE,0x10,0x08,0xB8,0xBC,0x99,
        0xA4,0x1A,0xE9,0xE9,0x56,0x28,0xBC,0x64,
        0xF2,0xF1,0xB2,0x0C,0x2D,0x7E,0x9F,0x51,
        0x77,0xA3,0xC2,0x94,0xD4,0x46,0x22,0x99
    };
    static const uint8_t r_be[32] = {
        0xEF,0xD4,0x8B,0x2A,0xAC,0xB6,0xA8,0xFD,
        0x11,0x40,0xDD,0x9C,0xD4,0x5E,0x81,0xD6,
        0x9D,0x2C,0x87,0x7B,0x56,0xAA,0xF9,0x91,
        0xC3,0x4D,0x0E,0xA8,0x4E,0xAF,0x37,0x16
    };
    static const uint8_t s_be[32] = {
        0xF7,0xCB,0x1C,0x94,0x2D,0x65,0x7C,0x41,
        0xD4,0x36,0xC7,0xA1,0xB6,0xE2,0x9F,0x65,
        0xF3,0xE9,0x00,0xDB,0xB9,0xAF,0xF4,0x06,
        0x4D,0xC4,0xAB,0x2F,0x84,0x3A,0xCD,0xA8
    };

    /* Stage 1: kernel SHA-256 == published digest (FIPS 180-4) */
    uint8_t computed[32];
    sha256(msg, sizeof(msg), computed);
    if (memcmp(computed, digest_be, 32) != 0) {
        log_printf(LOG_LEVEL_ERR,
                   "module_sign_vector_test: SHA-256 mismatch\n");
        return -1;
    }

    u256 qx, qy, r, s, d;
    u256_from_be(qx_be, &qx);
    u256_from_be(qy_be, &qy);
    u256_from_be(r_be, &r);
    u256_from_be(s_be, &s);
    u256_from_be(d_be, &d);

    /* Stage 2a: field arithmetic sanity */
    {
        u256 pm1 = SECP256R1_P;
        u256 sub1;
        u256_from_be((const uint8_t[32]){
            0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
            0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1 }, &sub1);
        u256_sub(&pm1, &sub1);
        u256 sq;
        u256_mod_mul(&sq, &pm1, &pm1);
        if (!u256_eq(&sq, &U256_ONE)) {
            log_printf(LOG_LEVEL_ERR,
                       "module_sign_vector_test: (p-1)^2 mod p != 1 (mul/reduce bug)\n");
            return -1;
        }
        u256 two = U256_ONE;
        u256_add(&two, &U256_ONE);
        u256 inv2, back;
        u256_mod_inv(&inv2, &two);
        u256_mod_mul(&back, &inv2, &two);
        if (!u256_eq(&back, &U256_ONE)) {
            log_printf(LOG_LEVEL_ERR,
                       "module_sign_vector_test: inv(2)*2 mod p != 1 (inv bug)\n");
            return -1;
        }
    }

    /* Stage 2b: point doubling — 2G must equal the published value */
    {
        ec_point g = { SECP256R1_GX, SECP256R1_GY, U256_ONE };
        ec_point two_g;
        ec_point_double(&two_g, &g);
        if (ec_point_is_inf(&two_g)) {
            log_printf(LOG_LEVEL_ERR,
                       "module_sign_vector_test: 2G is point at infinity\n");
            return -1;
        }
        u256 ax, ay;
        ec_point_to_affine(&ax, &ay, &two_g);
        static const uint8_t g2x_be[32] = {
            0x7C,0xF2,0x7B,0x18,0x8D,0x03,0x4F,0x7E,
            0x8A,0x52,0x38,0x03,0x04,0xB5,0x1A,0xC3,
            0xC0,0x89,0x69,0xE2,0x77,0xF2,0x1B,0x35,
            0xA6,0x0B,0x48,0xFC,0x47,0x66,0x99,0x78
        };
        static const uint8_t g2y_be[32] = {
            0x07,0x77,0x55,0x10,0xDB,0x8E,0xD0,0x40,
            0x29,0x3D,0x9A,0xC6,0x9F,0x74,0x30,0xDB,
            0xBA,0x7D,0xAD,0xE6,0x3C,0xE9,0x82,0x29,
            0x9E,0x04,0xB7,0x9D,0x22,0x78,0x73,0xD1
        };
        u256 g2x, g2y;
        u256_from_be(g2x_be, &g2x);
        u256_from_be(g2y_be, &g2y);
        if (!u256_eq(&ax, &g2x) || !u256_eq(&ay, &g2y)) {
            log_printf(LOG_LEVEL_ERR,
                       "module_sign_vector_test: 2G mismatch (double bug)\n");
            return -1;
        }
    }

    /* Stage 2c: scalar multiplication — Q must equal d*G */
    {
        ec_point qp;
        ec_scalar_mul(&qp, &d, &SECP256R1_GX, &SECP256R1_GY);
        if (ec_point_is_inf(&qp)) {
            log_printf(LOG_LEVEL_ERR,
                       "module_sign_vector_test: d*G is point at infinity\n");
            return -1;
        }
        u256 ax, ay;
        ec_point_to_affine(&ax, &ay, &qp);
        if (!u256_eq(&ax, &qx) || !u256_eq(&ay, &qy)) {
            log_printf(LOG_LEVEL_ERR,
                       "module_sign_vector_test: d*G != Q (point mult bug)\n");
            return -1;
        }
    }

    /* Stage 3: ECDSA verify accepts the published signature */
    if (ecdsa_verify(&qx, &qy, computed, &r, &s) != 0) {
        log_printf(LOG_LEVEL_ERR,
                   "module_sign_vector_test: valid RFC6979 signature rejected\n");
        return -1;
    }

    /* Stage 4: a corrupted r must be rejected */
    u256 r_bad = r;
    r_bad.d[0] ^= 1;
    if (ecdsa_verify(&qx, &qy, computed, &r_bad, &s) == 0) {
        log_printf(LOG_LEVEL_ERR,
                   "module_sign_vector_test: corrupted signature accepted\n");
        return -1;
    }

    return 0;
}

/* ================================================================
 * FIXED (v4.6.0): RPT-§9.5 — constant_time_memcmp() lived here only to
 * compare the output of the removed, unverifiable keystream MAC.  The
 * ECDSA verifier compares scalars arithmetically and needs no byte-wise
 * constant-time compare, so the helper is gone with its only caller.
 * ================================================================ */

/* ================================================================
 * Module signature header (appended to .ko file)
 * ================================================================ */

#define MODULE_SIGN_MAGIC   0x4543445341534947ULL  /* "ECDSASIG" */
#define MODULE_SIGN_VERSION 2  /* v2: ECDSA P-256 */
#define MODULE_SIGN_SIZE    64  /* ECDSA signature: r (32 bytes) || s (32 bytes) */

struct module_sign_header {
    uint64_t magic;          /* MODULE_SIGN_MAGIC */
    uint32_t version;        /* 2 */
    uint32_t sig_size;       /* MODULE_SIGN_SIZE */
    uint8_t  signature[MODULE_SIGN_SIZE];  /* r || s */
    uint8_t  reserved[32];
} __attribute__((packed));

/* ================================================================
 * Embedded ECDSA public key (secp256r1, 64 bytes: Qx || Qy)
 *
 * S4 (1.0 backlog): the historical 0xDEADBEEF... development defaults are
 * GONE from the production path.  The release test-deployment key pair is
 * generated once with the self-written tools/module_sign.py and committed
 * under tools/keys/ (the same precedent as the test Secure Boot key):
 *
 *   tools/keys/module_signing_key.hex   ECDSA P-256 private scalar
 *   tools/keys/module_signing_pub.hex   matching public point "Qx:Qy"
 *   tools/keys/module_pubkey.h          Qx/Qy as 8 uint64_t words
 *
 * module_pubkey.h is generated from module_signing_pub.hex with
 *   python3 tools/module_sign.py emit-header \
 *       tools/keys/module_signing_pub.hex --output tools/keys/module_pubkey.h
 * and `make check-module-key` fails when the two drift apart.  An
 * unprovisioned tree no longer compiles, so verification can never fall
 * back to a predictable development key.  -DMODULE_PUBKEY_QX0..QY3 still
 * overrides the header for external build systems / key rotation.
 * ================================================================ */

/* The release public key is generated by the build (see the comment above);
 * an explicit -DMODULE_PUBKEY_QX0..QY3 still takes precedence. */
#ifdef MODULE_PUBKEY_QX0
static const u256 dev_pubkey_qx = {{MODULE_PUBKEY_QX0, MODULE_PUBKEY_QX1, MODULE_PUBKEY_QX2, MODULE_PUBKEY_QX3}};
static const u256 dev_pubkey_qy = {{MODULE_PUBKEY_QY0, MODULE_PUBKEY_QY1, MODULE_PUBKEY_QY2, MODULE_PUBKEY_QY3}};
#else
#include "../tools/keys/module_pubkey.h"
static const u256 dev_pubkey_qx = {{MODULE_PUBKEY_QX0, MODULE_PUBKEY_QX1, MODULE_PUBKEY_QX2, MODULE_PUBKEY_QX3}};
static const u256 dev_pubkey_qy = {{MODULE_PUBKEY_QY0, MODULE_PUBKEY_QY1, MODULE_PUBKEY_QY2, MODULE_PUBKEY_QY3}};
#endif

/* S4: report whether the compile-time key is still the legacy development
 * fill pattern.  The production build embeds the generated release key, so
 * this is FALSE there (asserted by module_embed_selftest). */
int module_sign_pubkey_is_dev(void) {
    return (dev_pubkey_qx.d[0] == 0xDEADBEEFCAFEBABEULL &&
            dev_pubkey_qx.d[1] == 0x1234567890ABCDEFULL &&
            dev_pubkey_qy.d[0] == 0x9876543210FEDCBAULL);
}

/*
 * FIXED (v4.5.0): SEC-MODULE-KEY — Runtime CSPRNG key pair REMOVED.
 * The previous module_sign_init() generated a fresh ECDSA key pair at
 * every boot and preferred it over the compile-time key.  Since the
 * private key was discarded immediately, no externally-signed module
 * could ever pass verification (audit finding: the signing scheme was
 * operationally broken).  Verification always uses the compile-time
 * release public key above (or the -DMODULE_PUBKEY_QX0..QY3 override);
 * it fails closed: modules without a valid signature are rejected.
 */

/* ================================================================
 * module_sign_init: report which compile-time signing key is active.
 *
 * The release build embeds the generated tools/keys/module_pubkey.h, so
 * the legacy development warning is only a defensive check against a
 * hand-built kernel that injects the old fill pattern on purpose.
 * ================================================================ */
void module_sign_init(void) {
    if (module_sign_pubkey_is_dev()) {
        log_printf(LOG_LEVEL_WARN, "module_sign: using unprovisioned "
                   "development key (0xDEADBEEF...). Module loading will "
                   "fail closed; provision a real key via -DMODULE_PUBKEY_"
                   "QX0..QY3.\n");
    } else {
        log_printf(LOG_LEVEL_INFO, "module_sign: release ECDSA P-256 public key "
                   "active (Qx[3]=0x%016lx Qy[3]=0x%016lx)\n",
                   (unsigned long)dev_pubkey_qx.d[3],
                   (unsigned long)dev_pubkey_qy.d[3]);
    }
}

/* ================================================================
 * module_sign_verify: Verify a module's ECDSA signature.
 *
 * @module_data:  pointer to the module binary in memory
 * @module_size:  size of the module binary (including signature)
 *
 * Returns 0 on success, -1 on failure.
 *
 * The module binary layout:
 *   [module ELF data] [module_sign_header]
 *
 * The signature covers only the module ELF data, not the header.
 * Verification: ECDSA_verify(P256, pubkey, SHA-256(data), (r, s))
 * ================================================================ */
int module_sign_verify(const uint8_t *module_data, size_t module_size) {
    if (!module_data || module_size < sizeof(struct module_sign_header)) {
        log_printf(LOG_LEVEL_ERR, "module_sign: module too small for signature\n");
        return -1;
    }

    /* Locate the signature header at the end of the module */
    const struct module_sign_header *hdr =
        (const struct module_sign_header *)(module_data + module_size - sizeof(*hdr));

    /* Verify magic */
    if (hdr->magic != MODULE_SIGN_MAGIC) {
        log_printf(LOG_LEVEL_ERR, "module_sign: bad magic 0x%lx\n",
                   (unsigned long)hdr->magic);
        return -1;
    }

    /* Verify version */
    if (hdr->version != MODULE_SIGN_VERSION) {
        log_printf(LOG_LEVEL_ERR, "module_sign: unsupported version %d\n",
                   (int)hdr->version);
        return -1;
    }

    /* Verify signature size */
    if (hdr->sig_size != MODULE_SIGN_SIZE) {
        log_printf(LOG_LEVEL_ERR, "module_sign: bad signature size %d\n",
                   (int)hdr->sig_size);
        return -1;
    }

    /* Compute SHA-256 of the module data (excluding the signature header) */
    size_t data_size = module_size - sizeof(*hdr);
    uint8_t computed_hash[32];
    sha256(module_data, data_size, computed_hash);

    /* Parse the signature: r (32 bytes) || s (32 bytes).
     * P0-ECDSA-BYTEORDER: little-endian limb convention — signature[0]
     * (the most significant byte of r) lands at the top of d[3];
     * signature[24] is the most significant byte of d[0]. */
    u256 sig_r, sig_s;
    sig_r.d[0] = ((uint64_t)hdr->signature[24] << 56) | ((uint64_t)hdr->signature[25] << 48) |
                 ((uint64_t)hdr->signature[26] << 40) | ((uint64_t)hdr->signature[27] << 32) |
                 ((uint64_t)hdr->signature[28] << 24) | ((uint64_t)hdr->signature[29] << 16) |
                 ((uint64_t)hdr->signature[30] << 8)  | ((uint64_t)hdr->signature[31]);
    sig_r.d[1] = ((uint64_t)hdr->signature[16] << 56) | ((uint64_t)hdr->signature[17] << 48) |
                 ((uint64_t)hdr->signature[18] << 40) | ((uint64_t)hdr->signature[19] << 32) |
                 ((uint64_t)hdr->signature[20] << 24) | ((uint64_t)hdr->signature[21] << 16) |
                 ((uint64_t)hdr->signature[22] << 8)  | ((uint64_t)hdr->signature[23]);
    sig_r.d[2] = ((uint64_t)hdr->signature[8] << 56)  | ((uint64_t)hdr->signature[9] << 48) |
                 ((uint64_t)hdr->signature[10] << 40) | ((uint64_t)hdr->signature[11] << 32) |
                 ((uint64_t)hdr->signature[12] << 24) | ((uint64_t)hdr->signature[13] << 16) |
                 ((uint64_t)hdr->signature[14] << 8)  | ((uint64_t)hdr->signature[15]);
    sig_r.d[3] = ((uint64_t)hdr->signature[0] << 56)  | ((uint64_t)hdr->signature[1] << 48) |
                 ((uint64_t)hdr->signature[2] << 40)  | ((uint64_t)hdr->signature[3] << 32) |
                 ((uint64_t)hdr->signature[4] << 24)  | ((uint64_t)hdr->signature[5] << 16) |
                 ((uint64_t)hdr->signature[6] << 8)   | ((uint64_t)hdr->signature[7]);

    sig_s.d[0] = ((uint64_t)hdr->signature[56] << 56) | ((uint64_t)hdr->signature[57] << 48) |
                 ((uint64_t)hdr->signature[58] << 40) | ((uint64_t)hdr->signature[59] << 32) |
                 ((uint64_t)hdr->signature[60] << 24) | ((uint64_t)hdr->signature[61] << 16) |
                 ((uint64_t)hdr->signature[62] << 8)  | ((uint64_t)hdr->signature[63]);
    sig_s.d[1] = ((uint64_t)hdr->signature[48] << 56) | ((uint64_t)hdr->signature[49] << 48) |
                 ((uint64_t)hdr->signature[50] << 40) | ((uint64_t)hdr->signature[51] << 32) |
                 ((uint64_t)hdr->signature[52] << 24) | ((uint64_t)hdr->signature[53] << 16) |
                 ((uint64_t)hdr->signature[54] << 8)  | ((uint64_t)hdr->signature[55]);
    sig_s.d[2] = ((uint64_t)hdr->signature[40] << 56) | ((uint64_t)hdr->signature[41] << 48) |
                 ((uint64_t)hdr->signature[42] << 40) | ((uint64_t)hdr->signature[43] << 32) |
                 ((uint64_t)hdr->signature[44] << 24) | ((uint64_t)hdr->signature[45] << 16) |
                 ((uint64_t)hdr->signature[46] << 8)  | ((uint64_t)hdr->signature[47]);
    sig_s.d[3] = ((uint64_t)hdr->signature[32] << 56) | ((uint64_t)hdr->signature[33] << 48) |
                 ((uint64_t)hdr->signature[34] << 40) | ((uint64_t)hdr->signature[35] << 32) |
                 ((uint64_t)hdr->signature[36] << 24) | ((uint64_t)hdr->signature[37] << 16) |
                 ((uint64_t)hdr->signature[38] << 8)  | ((uint64_t)hdr->signature[39]);

    /* Verify the ECDSA signature.
     * FIXED (v4.5.0): SEC-MODULE-KEY — always verify against the
     * compile-time public key (no more per-boot runtime key). */
    {
        const u256 *qx = &dev_pubkey_qx;
        const u256 *qy = &dev_pubkey_qy;
        if (ecdsa_verify(qx, qy, computed_hash, &sig_r, &sig_s) != 0) {
            log_printf(LOG_LEVEL_ERR, "module_sign: ECDSA signature verification failed\n");
            return -1;
        }
    }

    log_printf(LOG_LEVEL_INFO, "module_sign: ECDSA P-256 signature verified\n");
    return 0;
}

/* ================================================================
 * FIXED (v4.6.0): RPT-§9.5 — the legacy "symmetric module MAC" was
 * removed.  It was broken by construction: module_sign_compute() derived
 * its keystream from a FRESH ChaCha20 CSPRNG draw on every call, so a tag
 * produced at signing time could never be reproduced at verification
 * time (verify always failed), and the "key" was a hardcoded constant in
 * the kernel image.  The function pair had no caller; keeping it would
 * mislead a future integrator into wiring up an unverifiable MAC.
 *
 * Module authentication is done exclusively by the ECDSA P-256 path
 * above (module_sign_verify + module_sign_init), which fails closed and
 * is checked on every module_load().  There is deliberately no symmetric
 * MAC API here: a real one would need a provisioned secret key, which
 * this kernel does not have.
 * ================================================================ */

/*
 * module_sign_is_enabled: Check if module signature verification is enabled.
 *
 * FIXED (v4.9.3): E-MOD-FAILOPEN — this used to be opt-in: verification only
 * ran when the build defined -DMODULE_SIGN_CHECK, so any build without that
 * flag silently loaded unsigned modules while the documentation promised
 * "fails closed".  A security property must not depend on remembering a
 * compiler flag, so verification is now ON by default and only an explicit,
 * deliberately scary opt-out switches it off.
 */
int module_sign_is_enabled(void) {
#ifdef MODULE_SIGN_SKIP
    return 0;   /* explicit development opt-out; logs a warning in module.c */
#else
    return 1;   /* default: every module must carry a valid ECDSA signature */
#endif
}
/* ================================================================
 * FIXED (v4.7.0): public SHA-256 entry point.
 *
 * The login prompt must not compare plaintext passwords, and the module
 * verifier already owns a self-written SHA-256.  Expose it instead of
 * duplicating the compression function in shell.c.
 * ================================================================ */
void aurora_sha256(const void *data, size_t len, uint8_t out[32]) {
    sha256((const uint8_t *)data, len, out);
}

/* ================================================================
 * S4 (1.0 backlog) — module delivery self-test.
 *
 * The acceptance criterion for S4 is "the image carries mod_hello.ko and
 * mod load /mod_hello.ko succeeds with a production key".  The signing /
 * embedding half is checked here, next to the verifier it exercises:
 *
 *   1. the signed module image is embedded in the kernel image;
 *   2. it is a real x86-64 relocatable ELF;
 *   3. it ends with a valid ECDSASIG v2 signature header;
 *   4. the embedded public key is the generated release key, not the
 *      legacy 0xDEADBEEF development fill pattern;
 *   5. module_sign_verify() accepts it with that production key;
 *   6. a tampered copy is rejected (fail-closed);
 *   7. a copy without the signature header is rejected (fail-closed);
 *   8. on a ramfs-root boot, "/mod_hello.ko" is also visible through the
 *      VFS -- that is the path `mod load` reads.  On a disk-root boot the
 *      embedded files are not published at "/", so this last check is
 *      skipped with an explicit line instead of pretending to pass.
 *
 * The image bytes come from the generated embed_lookup() registry (see
 * scripts/embed_binary.py), not from the VFS, so the checks above run on
 * every boot path.  The real `mod load` acceptance is driven over the
 * serial shell by scripts/verify_s4_modules.sh.
 * ================================================================ */
int module_embed_selftest(void) {
    const void *raw = NULL;
    size_t image_size = 0;
    int failed = 0;

    /* 1. Embedded artifact present. */
    int found = (embed_lookup("/mod_hello.ko", &raw, &image_size) == 0 &&
                 raw != NULL &&
                 image_size > sizeof(struct module_sign_header) + 64);
    failed += !selftest_check(
        "module_embed: signed /mod_hello.ko is embedded in the kernel image",
        found);
    if (!found) {
        return failed;
    }
    const uint8_t *image = (const uint8_t *)raw;

    /* 2. Real x86-64 relocatable ELF (what the loader accepts). */
    int elf_ok = (image[0] == 0x7f && image[1] == 'E' &&
                  image[2] == 'L' && image[3] == 'F' &&
                  (image[16] | (image[17] << 8)) == 1 &&          /* ET_REL */
                  (image[18] | (image[19] << 8)) == 0x3E);        /* x86-64 */
    failed += !selftest_check(
        "module_embed: embedded /mod_hello.ko is an x86-64 relocatable ELF",
        elf_ok);

    /* 3. ECDSASIG v2 header appended by tools/module_sign.py. */
    const struct module_sign_header *hdr =
        (const struct module_sign_header *)
            (image + image_size - sizeof(struct module_sign_header));
    int hdr_ok = (hdr->magic == MODULE_SIGN_MAGIC &&
                  hdr->version == MODULE_SIGN_VERSION &&
                  hdr->sig_size == MODULE_SIGN_SIZE);
    failed += !selftest_check(
        "module_embed: /mod_hello.ko carries a valid ECDSASIG v2 header",
        hdr_ok);

    /* 4. Production public key (not the legacy dev fill pattern). */
    failed += !selftest_check(
        "module_embed: production module-signing public key active "
        "(not the 0xDEADBEEF dev key)",
        module_sign_pubkey_is_dev() == 0);

    /* 5. ECDSA P-256 verification against the production key. */
    int verified = (hdr_ok && module_sign_verify(image, image_size) == 0);
    failed += !selftest_check(
        "module_embed: ECDSA P-256 signature of /mod_hello.ko verifies",
        verified);

    /* 6/7. Fail-closed on tampered and unsigned copies. */
    uint8_t *copy = (uint8_t *)kmalloc(image_size);
    if (!copy) {
        failed += !selftest_check(
            "module_embed: fail-closed copy checks (out of memory)", 0);
        return failed;
    }
    memcpy(copy, image, image_size);
    copy[image_size / 2] ^= 0x01;      /* still inside the signed ELF data */
    int tamper_rejected = (module_sign_verify(copy, image_size) != 0);
    kfree(copy);
    failed += !selftest_check(
        "module_embed: tampered /mod_hello.ko is rejected (fail-closed)",
        tamper_rejected);

    copy = (uint8_t *)kmalloc(image_size - sizeof(struct module_sign_header));
    if (!copy) {
        failed += !selftest_check(
            "module_embed: unsigned-module check (out of memory)", 0);
        return failed;
    }
    size_t unsigned_size = image_size - sizeof(struct module_sign_header);
    memcpy(copy, image, unsigned_size);
    int unsigned_rejected = (module_sign_verify(copy, unsigned_size) != 0);
    kfree(copy);
    failed += !selftest_check(
        "module_embed: unsigned module (no ECDSASIG header) is rejected "
        "(fail-closed)",
        unsigned_rejected);

    /* 8. VFS path used by `mod load` exists on the ramfs-root boot. */
    {
        struct super_block *root_sb = vfs_get_root_sb();
        const char *root_fs =
            (root_sb && root_sb->fs_name) ? root_sb->fs_name : "unknown";
        if (strcmp(root_fs, "ramfs") == 0) {
            struct file *f = vfs_open("/mod_hello.ko", 0);
            int reachable = (f != NULL);
            size_t vfs_size = 0;
            if (f) {
                if (f->inode) vfs_size = f->inode->size;
                vfs_close(f);
            }
            failed += !selftest_check(
                "module_embed: /mod_hello.ko is visible in the VFS root "
                "for `mod load`",
                reachable && vfs_size == image_size);
        } else {
            selftest_check(
                "module_embed: SKIP VFS-root check (boot root is not ramfs; "
                "`mod load` is verified on the default boot)",
                1);
        }
    }

    return failed;
}
