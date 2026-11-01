/*
 * sb_sha256.h - self-written streaming SHA-256 (FIPS 180-4) for AuroraOS.
 *
 * Part of the v4.7.9 signed-kernel support (Secure Boot image
 * authentication).  100% self-developed: the implementation in sb_sha256.c is
 * written directly from FIPS 180-4; no external crypto library is used or
 * linked.  This header is portable plain C and is included by both the
 * freestanding UEFI loader (make uefi) and the host self-test
 * (tools/sb_selftest.c).
 *
 * API:
 *   struct sb_sha256_ctx ctx;
 *   sb_sha256_init(&ctx);
 *   sb_sha256_update(&ctx, data, len);   // any number of calls, any len
 *   sb_sha256_final(&ctx, digest32);
 * or, for a single buffer:
 *   sb_sha256(data, len, digest32);
 */
#ifndef SB_SHA256_H
#define SB_SHA256_H

#include <stdint.h>

#define SB_SHA256_DIGEST_SIZE 32
#define SB_SHA256_BLOCK_SIZE  64

struct sb_sha256_ctx {
    uint32_t state[8];      /* running hash state H0..H7 */
    uint64_t bitlen;        /* total number of message bits processed */
    uint32_t buflen;        /* bytes currently pending in block[] (0..63) */
    uint8_t  block[SB_SHA256_BLOCK_SIZE];
};

void sb_sha256_init(struct sb_sha256_ctx *ctx);

void sb_sha256_update(struct sb_sha256_ctx *ctx, const void *data, uint64_t len);

/* Writes SB_SHA256_DIGEST_SIZE bytes.  Resets the context, so the same
 * context can be re-initialised and reused. */
void sb_sha256_final(struct sb_sha256_ctx *ctx, uint8_t out[SB_SHA256_DIGEST_SIZE]);

void sb_sha256(const void *data, uint64_t len, uint8_t out[SB_SHA256_DIGEST_SIZE]);

#endif /* SB_SHA256_H */
