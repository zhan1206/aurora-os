#!/usr/bin/env python3
# P-256 field regression: extracts the real u256 field functions from
# kernel/module_sign.c, compiles a host test and checks full 256-bit
# multiplication, reduction and inversion against Python truth vectors.
import random, re, subprocess, sys, os

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
src = open(os.path.join(ROOT, 'kernel', 'module_sign.c')).read()

def extract(start_marker, end_marker):
    s = src.index(start_marker)
    e = src.index(end_marker, s) + len(end_marker)
    return src[s:e]

blocks = []
blocks.append(extract('typedef struct {', '} u256;\n'))
blocks.append(extract('static const u256 U256_ZERO', '};\n'))
blocks.append(extract('static const u256 U256_ONE', '};\n'))
blocks.append(extract('static const u256 SECP256R1_P', '};\n'))
blocks.append(extract('static const u256 SECP256R1_R', '};\n'))
for name in ['static int u256_is_zero', 'static int u256_eq',
             'static int u256_lt', 'static uint64_t u256_add',
             'static uint64_t u256_sub', 'static void solinas_reduce_p256',
             'static void u256_mod_mul', 'static void u256_mod_sqr',
             'static void u256_mod_add', 'static void u256_mod_sub',
             'static void u256_mod_inv']:
    blocks.append(extract(name, '\n}\n'))
blocks.append(extract('static const uint64_t n_full[4]', '};\n'))
for name in ['static int u256_lt_n', 'static void u256_mod_n',
             'static void u256_mod_n_mul', 'static void u256_mod_n_inv']:
    blocks.append(extract(name, '\n}\n'))
blocks.append(extract('typedef struct {\n    u256 x, y, z;\n} ec_point;',
                      '} ec_point;'))
blocks.append(extract('static const u256 SECP256R1_GX', '};\n'))
blocks.append(extract('static const u256 SECP256R1_GY', '};\n'))
for name, sig in [
    ('static void ec_point_set_inf', 'static void ec_point_set_inf(ec_point *p) {'),
    ('static int ec_point_is_inf', 'static int ec_point_is_inf(const ec_point *p) {'),
    ('static void ec_point_copy', 'static void ec_point_copy(ec_point *dst, const ec_point *src) {'),
    ('static void ec_point_double', 'static void ec_point_double(ec_point *r, const ec_point *p) {'),
    ('static void ec_point_add_mixed', 'static void ec_point_add_mixed(ec_point *r, const ec_point *p, const u256 *qx, const u256 *qy) {'),
    ('static void ec_scalar_mul', 'static void ec_scalar_mul(ec_point *r, const u256 *k, const u256 *px, const u256 *py) {'),
    ('static void ec_point_to_affine', 'static void ec_point_to_affine(u256 *ax, u256 *ay, const ec_point *p) {'),
]:
    blocks.append(extract(sig, '\n}\n'))
# ecdsa_verify LAST: it calls all the point functions above.
blocks.append(extract('static int ecdsa_verify(const u256 *qx, const u256 *qy,',
                      '\n}\n'))
body = '\n\n'.join(blocks)

P = 0xFFFFFFFF00000001000000000000000000000000FFFFFFFFFFFFFFFFFFFFFFFF
M32 = 0xFFFFFFFF
random.seed(20260817)
N = 20000
lines = []
for t in range(N):
    a = random.randrange(1, P)
    b = random.randrange(1, P)
    wm = (a * b) % P
    inv2 = pow(2, P - 2, P)
    wmi = (inv2 * 2) % P
    def wl(x, n):
        out = []
        for _ in range(n):
            out.append(x & M32)
            x >>= 32
        return out
    cw = wl(a * b, 16)
    wa = (a + b) % P
    ws = (a - b) % P
    vals = (wl(a, 8) + wl(b, 8) + wl(wm, 8) + wl(inv2, 8) + wl(wmi, 8)
            + cw + wl(wa, 8) + wl(ws, 8))
    lines.append(' '.join(str(v) for v in vals))
vectors = '\n'.join(lines)

harness = r'''
#include <stdio.h>
#include <stdlib.h>
static void ref_mul(const uint32_t aw[8], const uint32_t bw[8], uint32_t out[16]) {
    for (int i = 0; i < 16; i++) out[i] = 0;
    for (int i = 0; i < 8; i++) {
        uint64_t carry = 0;
        for (int j = 0; j < 8; j++) {
            uint64_t p = (uint64_t)aw[i] * (uint64_t)bw[j] + out[i + j] + carry;
            out[i + j] = (uint32_t)p;
            carry = p >> 32;
        }
        out[i + 8] += (uint32_t)carry;   /* +=, propagate if overflow */
    }
    /* normalize carries */
    for (int i = 0; i < 15; i++) {
        uint32_t t = out[i];
        out[i + 1] += 0; /* no-op */
        (void)t;
    }
}
int main(void) {
    char *line = NULL; size_t cap = 0; ssize_t n;
    int t = 0;
    while ((n = getline(&line, &cap, stdin)) > 0) {
        uint32_t va[8], vb[8], vw[8], vi[8], vx[8], vc[16], vadd[8], vsub[8];
        char *p = line, *q;
        for (int i = 0; i < 8; i++) { va[i] = (uint32_t)strtoul(p, &q, 10); p = q; }
        for (int i = 0; i < 8; i++) { vb[i] = (uint32_t)strtoul(p, &q, 10); p = q; }
        for (int i = 0; i < 8; i++) { vw[i] = (uint32_t)strtoul(p, &q, 10); p = q; }
        for (int i = 0; i < 8; i++) { vi[i] = (uint32_t)strtoul(p, &q, 10); p = q; }
        for (int i = 0; i < 8; i++) { vx[i] = (uint32_t)strtoul(p, &q, 10); p = q; }
        for (int i = 0; i < 16; i++) { vc[i] = (uint32_t)strtoul(p, &q, 10); p = q; }
        for (int i = 0; i < 8; i++) { vadd[i] = (uint32_t)strtoul(p, &q, 10); p = q; }
        for (int i = 0; i < 8; i++) { vsub[i] = (uint32_t)strtoul(p, &q, 10); p = q; }
        u256 ua, ub, r;
        for (int i = 0; i < 4; i++) {
            ua.d[i] = (uint64_t)va[2*i] | ((uint64_t)va[2*i+1] << 32);
            ub.d[i] = (uint64_t)vb[2*i] | ((uint64_t)vb[2*i+1] << 32);
        }
        /* raw grid comparison */
        {
            uint32_t aw[8], bw[8];
            for (int i = 0; i < 4; i++) {
                aw[i*2] = (uint32_t)ua.d[i];
                aw[i*2+1] = (uint32_t)(ua.d[i] >> 32);
                bw[i*2] = (uint32_t)ub.d[i];
                bw[i*2+1] = (uint32_t)(ub.d[i] >> 32);
            }
            uint32_t g[16], gr[16];
            for (int i = 0; i < 16; i++) { g[i] = 0; gr[i] = 0; }
            for (int i = 0; i < 8; i++) {
                uint64_t carry = 0;
                for (int j = 0; j < 8; j++) {
                    uint64_t p = (uint64_t)aw[i] * (uint64_t)bw[j] + g[i + j] + carry;
                    g[i + j] = (uint32_t)p;
                    carry = p >> 32;
                }
                g[i + 8] = (uint32_t)carry;
                /* reference grid with full propagation */
                uint64_t carry2 = 0;
                for (int j = 0; j < 8; j++) {
                    uint64_t p2 = (uint64_t)aw[i] * (uint64_t)bw[j] + gr[i + j] + carry2;
                    gr[i + j] = (uint32_t)p2;
                    carry2 = p2 >> 32;
                }
                int k = i + 8;
                uint64_t c2 = carry2;
                while (c2 && k < 16) {
                    uint64_t t2 = (uint64_t)gr[k] + c2;
                    gr[k] = (uint32_t)t2;
                    c2 = t2 >> 32;
                    k++;
                }
            }
            int bad = 0;
            for (int i = 0; i < 16; i++)
                if (g[i] != vc[i]) {
                    if (!bad) printf("GRID-vs-TRUTH MISMATCH t=%d word %d: got %08x want %08x\n",
                                     t, i, g[i], vc[i]);
                    bad = 1;
                }
            if (bad && t == 0) {
                for (int i = 0; i < 8; i++) printf("aw[%d]=%08x bw[%d]=%08x\n",
                                                   i, aw[i], i, bw[i]);
                for (int i = 0; i < 16; i++) printf("g[%d]=%08x vc[%d]=%08x\n",
                                                    i, g[i], i, vc[i]);
                return 1;
            }
            if (bad) return 1;
            /* reduce the verified grid with the extracted reducer */
            {
                uint32_t rr[8];
                solinas_reduce_p256(rr, g);
                for (int i = 0; i < 8; i++) {
                    if (rr[i] != vw[i]) {
                        printf("REDUCE-OF-GRID MISMATCH t=%d word %d\n", t, i);
                        return 1;
                    }
                }
            }
        }
        u256_mod_mul(&r, &ua, &ub);
        for (int i = 0; i < 4; i++) {
            uint64_t want = (uint64_t)vw[2*i] | ((uint64_t)vw[2*i+1] << 32);
            if (r.d[i] != want) {
                printf("MUL MISMATCH t=%d limb %d: got %016llx want %016llx\n",
                       t, i, (unsigned long long)r.d[i],
                       (unsigned long long)want);
                return 1;
            }
        }
        u256 two = U256_ONE;
        u256_add(&two, &U256_ONE);
        u256 inv, back;
        u256_mod_inv(&inv, &two);
        for (int i = 0; i < 4; i++) {
            uint64_t want = (uint64_t)vi[2*i] | ((uint64_t)vi[2*i+1] << 32);
            if (inv.d[i] != want) {
                printf("INV MISMATCH t=%d limb %d\n", t, i);
                return 1;
            }
        }
        u256_mod_mul(&back, &inv, &two);
        for (int i = 0; i < 4; i++) {
            uint64_t want = (uint64_t)vx[2*i] | ((uint64_t)vx[2*i+1] << 32);
            if (back.d[i] != want) {
                printf("INV*2 MISMATCH t=%d limb %d\n", t, i);
                return 1;
            }
        }
        /* mod_add / mod_sub */
        {
            u256 ra, rs;
            u256_mod_add(&ra, &ua, &ub);
            u256_mod_sub(&rs, &ua, &ub);
            for (int i = 0; i < 4; i++) {
                uint64_t wa = (uint64_t)vadd[2*i] | ((uint64_t)vadd[2*i+1] << 32);
                uint64_t ws = (uint64_t)vsub[2*i] | ((uint64_t)vsub[2*i+1] << 32);
                if (ra.d[i] != wa) {
                    printf("ADD MISMATCH t=%d limb %d: got %016llx want %016llx\n",
                           t, i, (unsigned long long)ra.d[i],
                           (unsigned long long)wa);
                    printf("  a=%016llx%016llx%016llx%016llx\n",
                           (unsigned long long)ua.d[3], (unsigned long long)ua.d[2],
                           (unsigned long long)ua.d[1], (unsigned long long)ua.d[0]);
                    printf("  b=%016llx%016llx%016llx%016llx\n",
                           (unsigned long long)ub.d[3], (unsigned long long)ub.d[2],
                           (unsigned long long)ub.d[1], (unsigned long long)ub.d[0]);
                    return 1;
                }
                if (rs.d[i] != ws) {
                    printf("SUB MISMATCH t=%d limb %d\n", t, i);
                    return 1;
                }
            }
        }
        /* point arithmetic: 2G == published 2G, d*G == published Q */
        {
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
            static const uint8_t d_be[32] = {
                0xC9,0xAF,0xA9,0xD8,0x45,0xBA,0x75,0x16,
                0x6B,0x5C,0x21,0x57,0x67,0xB1,0xD6,0x93,
                0x4E,0x50,0xC3,0xDB,0x36,0xE8,0x9B,0x12,
                0x7B,0x8A,0x62,0x2B,0x12,0x0F,0x67,0x21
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
            u256 g2x, g2y, dv, qxv, qyv;
            memset(&g2x, 0, sizeof(g2x));
            memset(&g2y, 0, sizeof(g2y));
            memset(&dv, 0, sizeof(dv));
            memset(&qxv, 0, sizeof(qxv));
            memset(&qyv, 0, sizeof(qyv));
            for (int i = 0; i < 32; i++) {
                g2x.d[i / 8] |= (uint64_t)g2x_be[31 - i] << ((i % 8) * 8);
                g2y.d[i / 8] |= (uint64_t)g2y_be[31 - i] << ((i % 8) * 8);
                dv.d[i / 8]  |= (uint64_t)d_be[31 - i]  << ((i % 8) * 8);
                qxv.d[i / 8] |= (uint64_t)qx_be[31 - i] << ((i % 8) * 8);
                qyv.d[i / 8] |= (uint64_t)qy_be[31 - i] << ((i % 8) * 8);
            }
            ec_point g = { SECP256R1_GX, SECP256R1_GY, U256_ONE };
            ec_point two_g;
            ec_point_double(&two_g, &g);
            u256 ax, ay;
            ec_point_to_affine(&ax, &ay, &two_g);
            if (!u256_eq(&ax, &g2x) || !u256_eq(&ay, &g2y)) {
                printf("POINT 2G MISMATCH\n");
                return 1;
            }
            /* 3G = 2G + G via mixed addition */
            {
                static const uint8_t g3x_be[32] = {
                    0x5E,0xCB,0xE4,0xD1,0xA6,0x33,0x0A,0x44,
                    0xC8,0xF7,0xEF,0x95,0x1D,0x4B,0xF1,0x65,
                    0xE6,0xC6,0xB7,0x21,0xEF,0xAD,0xA9,0x85,
                    0xFB,0x41,0x66,0x1B,0xC6,0xE7,0xFD,0x6C
                };
                static const uint8_t g3y_be[32] = {
                    0x87,0x34,0x64,0x0C,0x49,0x98,0xFF,0x7E,
                    0x37,0x4B,0x06,0xCE,0x1A,0x64,0xA2,0xEC,
                    0xD8,0x2A,0xB0,0x36,0x38,0x4F,0xB8,0x3D,
                    0x9A,0x79,0xB1,0x27,0xA2,0x7D,0x50,0x32
                };
                u256 g3x, g3y;
                memset(&g3x, 0, sizeof(g3x));
                memset(&g3y, 0, sizeof(g3y));
                for (int i = 0; i < 32; i++) {
                    g3x.d[i / 8] |= (uint64_t)g3x_be[31 - i] << ((i % 8) * 8);
                    g3y.d[i / 8] |= (uint64_t)g3y_be[31 - i] << ((i % 8) * 8);
                }
                ec_point three_g;
                ec_point_add_mixed(&three_g, &two_g,
                                   &SECP256R1_GX, &SECP256R1_GY);
                ec_point_to_affine(&ax, &ay, &three_g);
                if (!u256_eq(&ax, &g3x) || !u256_eq(&ay, &g3y)) {
                    printf("POINT 3G MISMATCH\n");
                    return 1;
                }
            }
            ec_point q;
            ec_scalar_mul(&q, &dv, &SECP256R1_GX, &SECP256R1_GY);
            ec_point_to_affine(&ax, &ay, &q);
            if (!u256_eq(&ax, &qxv) || !u256_eq(&ay, &qyv)) {
                printf("POINT dG MISMATCH\n");
                for (int i = 0; i < 4; i++)
                    printf("  ax.d[%d]=%016llx qx.d[%d]=%016llx\n", i,
                           (unsigned long long)ax.d[i], i,
                           (unsigned long long)qxv.d[i]);
                printf("  d.d = %016llx %016llx %016llx %016llx\n",
                       (unsigned long long)dv.d[3], (unsigned long long)dv.d[2],
                       (unsigned long long)dv.d[1], (unsigned long long)dv.d[0]);
                return 1;
            }
        }
        /* mod-n mul + inverse checks */
        {
            /* n = FFFFFFFF00000000FFFFFFFFFFFFFFFFBCE6FAADA7179E84F3B9CAC2FC632551 */
            uint64_t N[4] = {
                0xF3B9CAC2FC632551ULL, 0xBCE6FAADA7179E84ULL,
                0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFF00000000ULL
            };
            /* a = n-1, b = n-1 → (n-1)^2 mod n == 1 */
            u256 a_n = {{ N[0]-1, N[1], N[2], N[3] }};
            u256 rn;
            u256_mod_n_mul(&rn, &a_n, &a_n);
            if (!u256_eq(&rn, &U256_ONE)) {
                printf("MODN MUL MISMATCH: rn = %016llx %016llx %016llx %016llx\n",
                       (unsigned long long)rn.d[3], (unsigned long long)rn.d[2],
                       (unsigned long long)rn.d[1], (unsigned long long)rn.d[0]);
                printf("  a_n = %016llx %016llx %016llx %016llx\n",
                       (unsigned long long)a_n.d[3], (unsigned long long)a_n.d[2],
                       (unsigned long long)a_n.d[1], (unsigned long long)a_n.d[0]);
                return 1;
            }
            /* inv_n(2) * 2 mod n == 1 */
            u256 two = U256_ONE;
            u256_add(&two, &U256_ONE);
            u256 invn, backn;
            u256_mod_n_inv(&invn, &two);
            u256_mod_n_mul(&backn, &invn, &two);
            if (!u256_eq(&backn, &U256_ONE)) {
                printf("MODN INV MISMATCH\n");
                return 1;
            }
            /* full RFC 6979 A.2.5 verify */
            {
                static const uint8_t hash_be[32] = {
                    0xAF,0x2B,0xDB,0xE1,0xAA,0x9B,0x6E,0xC1,
                    0xE2,0xAD,0xE1,0xD6,0x94,0xF4,0x1F,0xC7,
                    0x1A,0x83,0x1D,0x02,0x68,0xE9,0x89,0x15,
                    0x62,0x11,0x3D,0x8A,0x62,0xAD,0xD1,0xBF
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
                u256 rv, sv;
                memset(&rv, 0, sizeof(rv));
                memset(&sv, 0, sizeof(sv));
                for (int i = 0; i < 32; i++) {
                    rv.d[i / 8] |= (uint64_t)r_be[31 - i] << ((i % 8) * 8);
                    sv.d[i / 8] |= (uint64_t)s_be[31 - i] << ((i % 8) * 8);
                }
                u256 qxv, qyv;
                memset(&qxv, 0, sizeof(qxv));
                memset(&qyv, 0, sizeof(qyv));
                for (int i = 0; i < 32; i++) {
                    qxv.d[i / 8] |= (uint64_t)qx_be[31 - i] << ((i % 8) * 8);
                    qyv.d[i / 8] |= (uint64_t)qy_be[31 - i] << ((i % 8) * 8);
                }
                if (ecdsa_verify(&qxv, &qyv, hash_be, &rv, &sv) != 0) {
                    printf("ECDSA VERIFY MISMATCH (valid signature rejected)\n");
                    return 1;
                }
                rv.d[0] ^= 1;
                if (ecdsa_verify(&qxv, &qyv, hash_be, &rv, &sv) == 0) {
                    printf("ECDSA VERIFY MISMATCH (corrupted accepted)\n");
                    return 1;
                }
            }
        }
        t++;
    }
    printf("%d vectors OK (mul + inv)\n", t);
    return 0;
}
'''

test = '#include <stdint.h>\n#include <string.h>\n' + body + harness
open('/tmp/field_test.c', 'w').write(test)
open(os.path.join(ROOT, 'build', 'field_test.c'), 'w').write(test)
r = subprocess.run(['gcc', '-O2', '-Wall', '-Wextra', '-o', '/tmp/field_test',
                    '/tmp/field_test.c'], capture_output=True, text=True)
if r.returncode:
    print(r.stderr)
    sys.exit(1)
proc = subprocess.run(['/tmp/field_test'], input=vectors, text=True,
                      capture_output=True)
print(proc.stdout, proc.stderr)
sys.exit(proc.returncode)
