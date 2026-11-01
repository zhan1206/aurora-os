/*
 * sb_rsa.c - self-written RSA-2048 PKCS#1 v1.5 signature verification.
 *
 * v4.7.9 signed-kernel support for the AuroraOS UEFI loader.
 *
 * 100% self-developed big-integer arithmetic:
 *   - numbers are 64 little-endian 32-bit limbs (2048 bits);
 *   - Montgomery multiplication uses the CIOS algorithm with 64-bit
 *     intermediates (all operands fit: (2^32-1)^2 + 2*(2^32-1) = 2^64-1);
 *   - the Montgomery factor R = 2^2048 mod n is built by 2048 modular
 *     doublings, R^2 = 2^4096 mod n by 4096 doublings (key-independent cost);
 *   - the public exponent is the fixed FIPS 186-4 value e = 65537 = 2^16 + 1,
 *     evaluated as 16 squarings plus one multiply in the Montgomery domain.
 *
 * The verifier only computes the public operation s^e mod n, then checks the
 * exact PKCS#1 v1.5 block:
 *   00 01 FF ... FF 00 30 31 30 0d 06 09 60 86 48 01 65 03 04 02 01 05 00 04 20 || digest
 * (PS is 202 bytes for a 2048-bit modulus, the DigestInfo prefix is 19 bytes).
 * Anything else - short padding, wrong block type, missing prefix, trailing
 * garbage in place of the digest, digest mismatch - returns 0.
 *
 * No floating point, no SSE, no libc calls; safe for the loader's
 * -mgeneral-regs-only freestanding build.  The comparison of the recovered
 * block is branch-free (byte-wise OR accumulation), so the padding/digest
 * check does not leak which byte differed.
 */

#include "sb_rsa.h"

#define SB_RSA_LIMBS 64u           /* 64 * 32 = 2048 bits */
#define SB_RSA_LIMB_BITS 32u

struct sb_bn {
    uint32_t v[SB_RSA_LIMBS];     /* little-endian limbs: v[0] = least significant */
};

struct sb_mont {
    struct sb_bn n;               /* modulus (odd) */
    uint32_t n0inv;               /* -n^-1 mod 2^32 */
};

/* PKCS#1 v1.5 DigestInfo prefix for SHA-256 (19 bytes). */
static const uint8_t sb_rsa_sha256_digestinfo[19] = {
    0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86,
    0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x01, 0x05,
    0x00, 0x04, 0x20
};

static void sb_bn_zero(struct sb_bn *a) {
    uint32_t i;
    for (i = 0; i < SB_RSA_LIMBS; i++) {
        a->v[i] = 0;
    }
}

static void sb_bn_copy(struct sb_bn *dst, const struct sb_bn *src) {
    uint32_t i;
    for (i = 0; i < SB_RSA_LIMBS; i++) {
        dst->v[i] = src->v[i];
    }
}

static int sb_bn_is_zero(const struct sb_bn *a) {
    uint32_t i;
    uint32_t acc = 0;
    for (i = 0; i < SB_RSA_LIMBS; i++) {
        acc |= a->v[i];
    }
    return acc == 0;
}

static int sb_bn_is_one(const struct sb_bn *a) {
    uint32_t i;
    if (a->v[0] != 1u) {
        return 0;
    }
    for (i = 1; i < SB_RSA_LIMBS; i++) {
        if (a->v[i] != 0u) {
            return 0;
        }
    }
    return 1;
}

/* Returns 1 if a > b, -1 if a < b, 0 if equal. */
static int sb_bn_cmp(const struct sb_bn *a, const struct sb_bn *b) {
    uint32_t i = SB_RSA_LIMBS;
    while (i-- > 0u) {
        if (a->v[i] > b->v[i]) {
            return 1;
        }
        if (a->v[i] < b->v[i]) {
            return -1;
        }
    }
    return 0;
}

/* r = a - b (mod 2^2048), returns the final borrow (0 or 1).  r may alias a. */
static uint32_t sb_bn_sub(struct sb_bn *r, const struct sb_bn *a, const struct sb_bn *b) {
    uint32_t i;
    uint64_t borrow = 0;
    for (i = 0; i < SB_RSA_LIMBS; i++) {
        uint64_t d = (uint64_t)a->v[i] - (uint64_t)b->v[i] - borrow;
        r->v[i] = (uint32_t)d;
        borrow = (d >> SB_RSA_LIMB_BITS) != 0 ? 1u : 0u;
    }
    return (uint32_t)borrow;
}

/* x = 2*x mod n.  Requires 0 <= x < n. */
static void sb_bn_dbl_mod(struct sb_bn *x, const struct sb_bn *n) {
    uint32_t i;
    uint32_t carry = x->v[SB_RSA_LIMBS - 1u] >> (SB_RSA_LIMB_BITS - 1u);
    for (i = SB_RSA_LIMBS - 1u; i > 0u; i--) {
        x->v[i] = (x->v[i] << 1) | (x->v[i - 1u] >> (SB_RSA_LIMB_BITS - 1u));
    }
    x->v[0] <<= 1;
    if (carry != 0u || sb_bn_cmp(x, n) >= 0) {
        (void)sb_bn_sub(x, x, n);
    }
}

static void sb_bn_from_be(struct sb_bn *r, const uint8_t in[SB_RSA2048_MODULUS_BYTES]) {
    uint32_t i;
    for (i = 0; i < SB_RSA_LIMBS; i++) {
        const uint8_t *p = in + (SB_RSA_LIMBS - 1u - i) * 4u;
        r->v[i] = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                  ((uint32_t)p[2] << 8) | (uint32_t)p[3];
    }
}

static void sb_bn_to_be(const struct sb_bn *a, uint8_t out[SB_RSA2048_MODULUS_BYTES]) {
    uint32_t i;
    for (i = 0; i < SB_RSA_LIMBS; i++) {
        uint32_t v = a->v[i];
        uint8_t *p = out + (SB_RSA_LIMBS - 1u - i) * 4u;
        p[0] = (uint8_t)(v >> 24);
        p[1] = (uint8_t)(v >> 16);
        p[2] = (uint8_t)(v >> 8);
        p[3] = (uint8_t)v;
    }
}

static void sb_mont_init(struct sb_mont *m, const struct sb_bn *n) {
    uint32_t inv = 1u;
    uint32_t i;

    sb_bn_copy(&m->n, n);

    /* Newton iteration for n^-1 mod 2^32 (n is odd): five steps double the
     * number of correct low bits from 1 to 32. */
    for (i = 0; i < 5u; i++) {
        inv *= 2u - n->v[0] * inv;
    }
    m->n0inv = 0u - inv;   /* -n^-1 mod 2^32 */
}

/*
 * Montgomery multiplication (CIOS): r = a * b * R^-1 mod n, with
 * R = 2^2048 and a, b < n.  Intermediates fit in 64 bits, see the file
 * comment.  r may alias a and/or b: the inputs are fully read before r is
 * written.
 */
static void sb_mont_mul(const struct sb_mont *m, struct sb_bn *r,
                        const struct sb_bn *a, const struct sb_bn *b) {
    uint32_t t[SB_RSA_LIMBS + 2u];
    uint32_t i, j;

    for (i = 0; i <= SB_RSA_LIMBS + 1u; i++) {
        t[i] = 0;
    }

    for (i = 0; i < SB_RSA_LIMBS; i++) {
        uint64_t c = 0;
        uint32_t bi = b->v[i];
        uint32_t mm;

        for (j = 0; j < SB_RSA_LIMBS; j++) {
            uint64_t uv = (uint64_t)t[j] + (uint64_t)a->v[j] * (uint64_t)bi + c;
            t[j] = (uint32_t)uv;
            c = uv >> SB_RSA_LIMB_BITS;
        }
        {
            uint64_t uv = (uint64_t)t[SB_RSA_LIMBS] + c;
            t[SB_RSA_LIMBS] = (uint32_t)uv;
            t[SB_RSA_LIMBS + 1u] = (uint32_t)(uv >> SB_RSA_LIMB_BITS);
        }

        mm = t[0] * m->n0inv;

        /* The first reduction step makes t[0] zero (mod 2^32). */
        c = ((uint64_t)t[0] + (uint64_t)mm * (uint64_t)m->n.v[0]) >> SB_RSA_LIMB_BITS;
        for (j = 1; j < SB_RSA_LIMBS; j++) {
            uint64_t uv = (uint64_t)t[j] + (uint64_t)mm * (uint64_t)m->n.v[j] + c;
            t[j - 1u] = (uint32_t)uv;
            c = uv >> SB_RSA_LIMB_BITS;
        }
        {
            uint64_t uv = (uint64_t)t[SB_RSA_LIMBS] + c;
            t[SB_RSA_LIMBS - 1u] = (uint32_t)uv;
            t[SB_RSA_LIMBS] = (uint32_t)(uv >> SB_RSA_LIMB_BITS) +
                              t[SB_RSA_LIMBS + 1u];
        }
    }

    for (i = 0; i < SB_RSA_LIMBS; i++) {
        r->v[i] = t[i];
    }
    /* CIOS output is < 2n, so at most one subtraction is needed. */
    if (t[SB_RSA_LIMBS] != 0u || sb_bn_cmp(r, &m->n) >= 0) {
        (void)sb_bn_sub(r, r, &m->n);
    }
}

/* r2 = R^2 mod n = 2^4096 mod n, by 4096 modular doublings from 1. */
static void sb_mont_r2(const struct sb_mont *m, struct sb_bn *r2) {
    struct sb_bn x;
    uint32_t i;

    sb_bn_zero(&x);
    x.v[0] = 1u;
    for (i = 0; i < 4096u; i++) {
        sb_bn_dbl_mod(&x, &m->n);
    }
    sb_bn_copy(r2, &x);
}

/*
 * PKCS#1 v1.5 / EMSA-PKCS1-v1_5 digest check, branch-free over the block.
 * Returns 1 only for the exact 256-byte block for SHA-256.
 */
static int sb_pkcs1_v15_sha256_check(const uint8_t em[SB_RSA2048_MODULUS_BYTES],
                                     const uint8_t digest[SB_SHA256_DIGEST_BYTES]) {
    uint8_t bad = 0;
    uint32_t i;

    bad |= em[0];
    bad |= (uint8_t)(em[1] ^ 0x01u);
    /* PS: 202 bytes of 0xFF (byte count: 256 - 3 - 19 - 32 = 202). */
    for (i = 2u; i < 204u; i++) {
        bad |= (uint8_t)(em[i] ^ 0xffu);
    }
    bad |= em[204];
    for (i = 0; i < 19u; i++) {
        bad |= (uint8_t)(em[205u + i] ^ sb_rsa_sha256_digestinfo[i]);
    }
    for (i = 0; i < 32u; i++) {
        bad |= (uint8_t)(em[224u + i] ^ digest[i]);
    }
    return bad == 0u ? 1 : 0;
}

int sb_rsa2048_verify_sha256(const uint8_t modulus_be[SB_RSA2048_MODULUS_BYTES],
                             const uint8_t sig_be[SB_RSA2048_SIG_BYTES],
                             const uint8_t digest[SB_SHA256_DIGEST_BYTES]) {
    struct sb_mont m;
    struct sb_bn n, s, r2, base, acc, one;
    uint8_t em[SB_RSA2048_MODULUS_BYTES];
    uint32_t i;

    sb_bn_from_be(&n, modulus_be);

    /* A valid RSA-2048 modulus is odd and exactly 2048 bits.  Reject
     * degenerate moduli instead of running the exponentiation on them. */
    if ((n.v[SB_RSA_LIMBS - 1u] >> (SB_RSA_LIMB_BITS - 1u)) == 0u) {
        return 0;
    }
    if ((n.v[0] & 1u) == 0u) {
        return 0;
    }

    sb_bn_from_be(&s, sig_be);
    if (sb_bn_is_zero(&s) || sb_bn_is_one(&s)) {
        return 0;
    }
    if (sb_bn_cmp(&s, &n) >= 0) {
        return 0;
    }

    sb_mont_init(&m, &n);
    sb_mont_r2(&m, &r2);

    /* Convert the signature into the Montgomery domain: base = s * R mod n. */
    sb_mont_mul(&m, &base, &s, &r2);

    /* acc = base^(e) in the Montgomery domain, e = 65537 = 2^16 + 1:
     * 16 squarings followed by one multiply by base. */
    sb_bn_copy(&acc, &base);
    for (i = 0; i < 16u; i++) {
        sb_mont_mul(&m, &acc, &acc, &acc);
    }
    sb_mont_mul(&m, &acc, &acc, &base);

    /* Convert out of the Montgomery domain: em = acc * 1 * R^-1 mod n. */
    sb_bn_zero(&one);
    one.v[0] = 1u;
    sb_mont_mul(&m, &acc, &acc, &one);
    sb_bn_to_be(&acc, em);

    return sb_pkcs1_v15_sha256_check(em, digest);
}
