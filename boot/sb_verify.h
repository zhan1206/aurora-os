/*
 * sb_verify.h - detached kernel-image signature file parsing / verification.
 *
 * Part of the AuroraOS v4.7.9 signed-kernel support: the UEFI loader hashes
 * the kernel image (sb_sha256.h), reads the sibling "<kernel>.sig" file,
 * parses it with sb_parse_signature() and then authenticates the digest with
 * sb_verify_digest() against the compiled-in public key registry
 * (boot/sb_pubkey.h).  See boot/efi_main.c for the loader integration.
 *
 * Signature file format v1 (little-endian fields, 312 bytes):
 *   offset  size  field
 *   0       8     magic "AURSIG1\0"
 *   8       4     version = 1
 *   12      4     algo    = 1  (RSA-2048 PKCS#1 v1.5 SHA-256)
 *   16      4     key_id  = 1  (development test key)
 *   20      4     reserved = 0
 *   24      32    sha256  = SHA-256 digest of the whole kernel ELF file
 *   56      256   sig     = RSA-2048 signature (big-endian) of the
 *                           PKCS#1 v1.5 DigestInfo(SHA-256) block
 *
 * 100% self-developed crypto: no external library is used or linked; the
 * SHA-256 and RSA-2048 implementations live in sb_sha256.c / sb_rsa.c.
 * This header is portable plain C (no EFI headers, no libc), so the same code
 * runs in the loader and in the host self-test.
 */
#ifndef SB_VERIFY_H
#define SB_VERIFY_H

#include <stdint.h>

#define SB_SIGNATURE_FILE_SIZE 312u

/* Signature format constants (v1). */
#define SB_SIG_VERSION                       1u
#define SB_SIG_ALGO_RSA2048_PKCS1_SHA256     1u
#define SB_SIG_KEY_ID_TEST                   1u   /* committed development test key */

struct sb_signature_header {
    uint8_t  magic[8];      /* "AURSIG1\0" */
    uint32_t version;       /* SB_SIG_VERSION */
    uint32_t algo;          /* SB_SIG_ALGO_RSA2048_PKCS1_SHA256 */
    uint32_t key_id;        /* registry id, see sb_pubkey.h */
    uint32_t reserved;      /* must be 0 */
    uint8_t  sha256[32];    /* digest of the whole kernel image file */
    uint8_t  sig[256];      /* raw RSA-2048 signature, big-endian */
};

/*
 * sb_parse_signature - validate and unpack a detached signature file.
 *
 * buf:  pointer to the file contents (must be readable for len bytes)
 * len:  number of available bytes; must be EXACTLY SB_SIGNATURE_FILE_SIZE.
 *       A longer buffer means trailing data after the fixed-size record and
 *       is rejected (FIXED (v4.11.0): AUDIT-6D-SIGTRAIL - the old
 *       "len >= size" prefix match silently ignored appended bytes).
 * out:  destination header (may be unaligned; fields are copied byte-wise)
 *
 * Returns 0 on success, -1 if the buffer is NULL, not exactly
 * SB_SIGNATURE_FILE_SIZE bytes, or the magic / version / algo / reserved
 * fields are not the v1 values.  An unknown key_id is structurally valid and
 * is rejected later by sb_verify_digest().
 */
int sb_parse_signature(const void *buf, uint64_t len,
                       struct sb_signature_header *out);

/*
 * sb_verify_digest - authenticate a digest with the signature file header.
 *
 * The header's embedded sha256 must equal @digest (the digest the caller
 * computed over the kernel image), and the RSA signature must verify against
 * the compiled-in public key registered for sig->key_id.
 *
 * Returns 1 if the digest is authentic, 0 on any mismatch / unknown key /
 * malformed signature.  Never returns a value other than 0 or 1.
 */
int sb_verify_digest(const struct sb_signature_header *sig,
                     const uint8_t digest[32]);

#endif /* SB_VERIFY_H */
