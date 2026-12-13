/*
 * sb_verify.c - detached kernel-image signature: parser + verifier.
 *
 * v4.7.9 signed-kernel support for the AuroraOS UEFI loader.
 *
 * Portable plain C: no EFI headers, no libc beyond what the compiler may emit
 * for block operations (the loader defines memset/memcpy/memmove in
 * boot/efi_main.c), no floating point and no SSE.  The same translation unit
 * is compiled into build/BOOTX64.EFI by `make uefi` and into the host
 * self-test tools/sb_selftest.c.
 */

#include "sb_verify.h"
#include "sb_rsa.h"
#include "sb_pubkey.h"

#define SB_SIG_MAGIC_BYTES 8u
#define SB_SIG_OFF_VERSION 8u
#define SB_SIG_OFF_ALGO    12u
#define SB_SIG_OFF_KEY_ID  16u
#define SB_SIG_OFF_RESERVED 20u
#define SB_SIG_OFF_SHA256  24u
#define SB_SIG_OFF_SIG     56u

static const uint8_t sb_sig_magic[SB_SIG_MAGIC_BYTES] = {
    'A', 'U', 'R', 'S', 'I', 'G', '1', 0
};

/* The on-disk format is fixed-size with natural 4-byte alignment: the struct
 * must stay exactly 312 bytes.  Fails the build if the layout ever changes. */
#if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L)
_Static_assert(sizeof(struct sb_signature_header) == SB_SIGNATURE_FILE_SIZE,
               "struct sb_signature_header must be exactly 312 bytes");
#endif

static uint32_t sb_rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int sb_parse_signature(const void *buf, uint64_t len,
                       struct sb_signature_header *out) {
    const uint8_t *p = (const uint8_t *)buf;
    uint32_t version, algo, key_id, reserved;
    uint32_t i;

    if (p == 0 || out == 0) {
        return -1;
    }
    /*
     * FIXED (v4.11.0): AUDIT-6D-SIGTRAIL — the on-disk format is a fixed
     * 312-byte record.  A shorter buffer was already rejected, but a longer
     * one used to be accepted once the 312-byte prefix matched, so data
     * appended to the ".sig" file was silently ignored.  Require the exact
     * length: every byte in the file is part of the authenticated record.
     */
    if (len != (uint64_t)SB_SIGNATURE_FILE_SIZE) {
        return -1;
    }
    for (i = 0; i < SB_SIG_MAGIC_BYTES; i++) {
        if (p[i] != sb_sig_magic[i]) {
            return -1;
        }
    }

    version = sb_rd_le32(p + SB_SIG_OFF_VERSION);
    algo = sb_rd_le32(p + SB_SIG_OFF_ALGO);
    key_id = sb_rd_le32(p + SB_SIG_OFF_KEY_ID);
    reserved = sb_rd_le32(p + SB_SIG_OFF_RESERVED);

    if (version != SB_SIG_VERSION ||
        algo != SB_SIG_ALGO_RSA2048_PKCS1_SHA256 ||
        reserved != 0u) {
        return -1;
    }

    for (i = 0; i < SB_SIG_MAGIC_BYTES; i++) {
        out->magic[i] = p[i];
    }
    out->version = version;
    out->algo = algo;
    out->key_id = key_id;
    out->reserved = reserved;
    for (i = 0; i < SB_SHA256_DIGEST_BYTES; i++) {
        out->sha256[i] = p[SB_SIG_OFF_SHA256 + i];
    }
    for (i = 0; i < SB_RSA2048_SIG_BYTES; i++) {
        out->sig[i] = p[SB_SIG_OFF_SIG + i];
    }
    return 0;
}

int sb_verify_digest(const struct sb_signature_header *sig,
                     const uint8_t digest[SB_SHA256_DIGEST_BYTES]) {
    const uint8_t *modulus = 0;
    uint8_t diff = 0;
    uint32_t i;

    if (sig == 0 || digest == 0) {
        return 0;
    }
    if (sig->version != SB_SIG_VERSION ||
        sig->algo != SB_SIG_ALGO_RSA2048_PKCS1_SHA256 ||
        sig->reserved != 0u) {
        return 0;
    }
    for (i = 0; i < SB_SIG_MAGIC_BYTES; i++) {
        if (sig->magic[i] != sb_sig_magic[i]) {
            return 0;
        }
    }

    /* Public key registry: only the committed development test key (id 1) is
     * compiled in for v4.7.9; an unknown key id cannot be authenticated. */
    switch (sig->key_id) {
    case SB_TEST_PUBKEY_KEY_ID:
        modulus = SB_TEST_PUBKEY_MODULUS;
        break;
    default:
        return 0;
    }

    /* The signature file must cover exactly the digest we computed. */
    for (i = 0; i < SB_SHA256_DIGEST_BYTES; i++) {
        diff |= (uint8_t)(sig->sha256[i] ^ digest[i]);
    }
    if (diff != 0u) {
        return 0;
    }

    return sb_rsa2048_verify_sha256(modulus, sig->sig, digest);
}
