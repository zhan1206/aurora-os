/*
 * sb_sha256.c - self-written SHA-256 (FIPS 180-4) for the AuroraOS UEFI loader.
 *
 * v4.7.9 signed-kernel support.  Written directly from FIPS 180-4
 * (Secure Hash Standard): no external crypto library, no lookup tables copied
 * from another implementation - only the algorithm constants mandated by the
 * standard.  Compiled both into the freestanding UEFI loader (make uefi) and
 * into the host self-test (tools/sb_selftest.c), therefore it uses no stdio,
 * no malloc, no EFI headers and no floating point / SSE instructions.
 *
 * The loader provides memset/memcpy/memmove symbols (boot/efi_main.c), but
 * this file deliberately needs none of them: all copies are byte loops.
 */

#include "sb_sha256.h"

/* FIPS 180-4 §4.2.2: first 32 bits of the fractional parts of the cube roots
 * of the first 64 primes (2..311). */
static const uint32_t sb_sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static uint32_t sb_sha256_rotr(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32u - n));
}

static uint32_t sb_sha256_load_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void sb_sha256_store_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/* FIPS 180-4 §6.2.2: process one 512-bit message block. */
static void sb_sha256_compress(uint32_t state[8],
                               const uint8_t block[SB_SHA256_BLOCK_SIZE]) {
    uint32_t w[64];
    uint32_t a, b, c, d, e, f, g, h;
    uint32_t i;

    for (i = 0; i < 16u; i++) {
        w[i] = sb_sha256_load_be32(block + 4u * i);
    }
    for (i = 16u; i < 64u; i++) {
        uint32_t s0 = sb_sha256_rotr(w[i - 15u], 7u) ^
                      sb_sha256_rotr(w[i - 15u], 18u) ^ (w[i - 15u] >> 3);
        uint32_t s1 = sb_sha256_rotr(w[i - 2u], 17u) ^
                      sb_sha256_rotr(w[i - 2u], 19u) ^ (w[i - 2u] >> 10);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }

    a = state[0];
    b = state[1];
    c = state[2];
    d = state[3];
    e = state[4];
    f = state[5];
    g = state[6];
    h = state[7];

    for (i = 0; i < 64u; i++) {
        uint32_t big_s1 = sb_sha256_rotr(e, 6u) ^
                          sb_sha256_rotr(e, 11u) ^ sb_sha256_rotr(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + big_s1 + ch + sb_sha256_k[i] + w[i];
        uint32_t big_s0 = sb_sha256_rotr(a, 2u) ^
                          sb_sha256_rotr(a, 13u) ^ sb_sha256_rotr(a, 22u);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = big_s0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

void sb_sha256_init(struct sb_sha256_ctx *ctx) {
    /* FIPS 180-4 §5.3.3: initial hash value H(0). */
    ctx->state[0] = 0x6a09e667u;
    ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u;
    ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu;
    ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu;
    ctx->state[7] = 0x5be0cd19u;
    ctx->bitlen = 0;
    ctx->buflen = 0;
    /* block[] is only read up to buflen, so it needs no initialisation. */
}

void sb_sha256_update(struct sb_sha256_ctx *ctx, const void *data, uint64_t len) {
    const uint8_t *p = (const uint8_t *)data;

    if (len == 0) {
        return;
    }
    ctx->bitlen += len * 8u;

    /* Top up a partially filled block first. */
    if (ctx->buflen != 0) {
        uint32_t used = ctx->buflen;
        uint32_t need = SB_SHA256_BLOCK_SIZE - used;
        uint32_t take = (len < (uint64_t)need) ? (uint32_t)len : need;
        uint32_t i;

        for (i = 0; i < take; i++) {
            ctx->block[used + i] = p[i];
        }
        ctx->buflen = used + take;
        p += take;
        len -= take;
        if (ctx->buflen < SB_SHA256_BLOCK_SIZE) {
            return;
        }
        sb_sha256_compress(ctx->state, ctx->block);
        ctx->buflen = 0;
    }

    /* Whole blocks straight from the input buffer. */
    while (len >= (uint64_t)SB_SHA256_BLOCK_SIZE) {
        sb_sha256_compress(ctx->state, p);
        p += SB_SHA256_BLOCK_SIZE;
        len -= SB_SHA256_BLOCK_SIZE;
    }

    /* Stash the tail. */
    if (len != 0) {
        uint32_t i;
        for (i = 0; i < (uint32_t)len; i++) {
            ctx->block[i] = p[i];
        }
        ctx->buflen = (uint32_t)len;
    }
}

void sb_sha256_final(struct sb_sha256_ctx *ctx, uint8_t out[SB_SHA256_DIGEST_SIZE]) {
    uint64_t bits = ctx->bitlen;
    uint32_t i;

    /* FIPS 180-4 §5.1.1: append 1 bit, then k zero bits so that the padded
     * length is 448 mod 512, then the 64-bit big-endian bit length. */
    ctx->block[ctx->buflen++] = 0x80u;
    if (ctx->buflen > 56u) {
        while (ctx->buflen < SB_SHA256_BLOCK_SIZE) {
            ctx->block[ctx->buflen++] = 0;
        }
        sb_sha256_compress(ctx->state, ctx->block);
        ctx->buflen = 0;
    }
    while (ctx->buflen < 56u) {
        ctx->block[ctx->buflen++] = 0;
    }
    sb_sha256_store_be32(ctx->block + 56, (uint32_t)(bits >> 32));
    sb_sha256_store_be32(ctx->block + 60, (uint32_t)bits);
    sb_sha256_compress(ctx->state, ctx->block);

    for (i = 0; i < 8u; i++) {
        sb_sha256_store_be32(out + 4u * i, ctx->state[i]);
    }

    /* Leave the context reusable (init() again) rather than half-padded. */
    ctx->buflen = 0;
    ctx->bitlen = 0;
}

void sb_sha256(const void *data, uint64_t len, uint8_t out[SB_SHA256_DIGEST_SIZE]) {
    struct sb_sha256_ctx ctx;
    sb_sha256_init(&ctx);
    sb_sha256_update(&ctx, data, len);
    sb_sha256_final(&ctx, out);
}
