/*
 * sb_rsa.h - self-written RSA-2048 signature verification for AuroraOS.
 *
 * Part of the v4.7.9 signed-kernel support (Secure Boot image
 * authentication).  100% self-developed: sb_rsa.c implements the big-integer
 * Montgomery multiplication and modular exponentiation itself (64 x 32-bit
 * limbs); no OpenSSL / GMP / mbedTLS or any other crypto library is used or
 * linked.
 *
 * Verification scheme (fixed by the v4.7.9 signature file format):
 *   - RSA-2048, public exponent e = 65537
 *   - PKCS#1 v1.5 signature padding with the SHA-256 DigestInfo prefix
 *     30 31 30 0d 06 09 60 86 48 01 65 03 04 02 01 05 00 04 20
 *   - The caller supplies the 256-byte big-endian modulus (registry key,
 *     see sb_verify.h / sb_pubkey.h), the raw 256-byte big-endian signature
 *     and the 32-byte SHA-256 digest of the image.
 *
 * All inputs are untrusted except the modulus, so every malformed signature
 * (zero, one, >= n, wrong padding, wrong DigestInfo, digest mismatch) must be
 * rejected with return value 0.
 */
#ifndef SB_RSA_H
#define SB_RSA_H

#include <stdint.h>

#define SB_RSA2048_MODULUS_BYTES 256
#define SB_RSA2048_SIG_BYTES     256
#define SB_SHA256_DIGEST_BYTES   32

/*
 * sb_rsa2048_verify_sha256 - verify one RSA-2048 PKCS#1 v1.5 SHA-256
 * signature over a caller-computed image digest.
 *
 * modulus_be: 256-byte big-endian RSA modulus (public key)
 * sig_be:     256-byte big-endian RSA signature to verify
 * digest:     32-byte SHA-256 digest the signature must cover
 *
 * Returns 1 if the signature is valid for this modulus and digest, 0
 * otherwise (including any malformed/out-of-range signature).
 */
int sb_rsa2048_verify_sha256(const uint8_t modulus_be[SB_RSA2048_MODULUS_BYTES],
                             const uint8_t sig_be[SB_RSA2048_SIG_BYTES],
                             const uint8_t digest[SB_SHA256_DIGEST_BYTES]);

#endif /* SB_RSA_H */
