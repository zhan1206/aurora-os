/*
 * sb_selftest.c - host-side known-answer and negative tests for the AuroraOS
 * self-written signed-kernel crypto (SHA-256, RSA-2048 PKCS#1 v1.5, the
 * 312-byte detached signature file parser).
 *
 * Build and run in WSL from the repository root:
 *
 *   gcc -O2 -Wall -Wextra -o /tmp/sb_selftest tools/sb_selftest.c \
 *       boot/sb_sha256.c boot/sb_rsa.c boot/sb_verify.c
 *   /tmp/sb_selftest
 *   /tmp/sb_selftest build/kernel.elf.sig build/kernel.elf   # end-to-end test
 *
 * The RSA known-answer vectors in tools/keys/sb_selftest_vector.h are generated
 * by tools/gen_sb_keys.py from the committed development TEST key.  They are
 * produced by the Python signing path, so the C verifier is checked against an
 * independently implemented encoder/RSA operation (not against itself).
 *
 * The public modulus used by the RSA tests is the one compiled into the loader
 * (boot/sb_pubkey.h), i.e. exactly the key the real boot path trusts.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "keys/sb_selftest_vector.h"
#include "../boot/sb_sha256.h"
#include "../boot/sb_rsa.h"
#include "../boot/sb_verify.h"
#include "../boot/sb_pubkey.h"

static int g_checks;
static int g_fails;

static void record(int ok, const char *name) {
    g_checks++;
    if (ok) {
        printf("PASS %s\n", name);
    } else {
        g_fails++;
        printf("FAIL %s\n", name);
    }
}

static void bytes_to_hex(const uint8_t *p, size_t n, char *out) {
    static const char digits[] = "0123456789abcdef";
    size_t i;
    for (i = 0; i < n; i++) {
        out[2 * i] = digits[(p[i] >> 4) & 0x0f];
        out[2 * i + 1] = digits[p[i] & 0x0f];
    }
    out[2 * n] = '\0';
}

static void print_digest(const char *label, const uint8_t digest[32]) {
    char hex[65];
    bytes_to_hex(digest, 32, hex);
    printf("  %-34s %s\n", label, hex);
}

static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/* Build a valid 312-byte v1 signature file in *buf. */
static void build_sig_file(uint8_t *buf, const uint8_t digest[32],
                           const uint8_t sig[256]) {
    static const uint8_t magic[8] = {'A', 'U', 'R', 'S', 'I', 'G', '1', 0};
    uint32_t i;

    memset(buf, 0, SB_SIGNATURE_FILE_SIZE);
    memcpy(buf, magic, 8);
    put_le32(buf + 8, SB_SIG_VERSION);
    put_le32(buf + 12, SB_SIG_ALGO_RSA2048_PKCS1_SHA256);
    put_le32(buf + 16, SB_SIG_KEY_ID_TEST);
    put_le32(buf + 20, 0);
    for (i = 0; i < 32u; i++) {
        buf[24u + i] = digest[i];
    }
    for (i = 0; i < 256u; i++) {
        buf[56u + i] = sig[i];
    }
}

/* ------------------------------------------------------------------ */
/* [1] SHA-256                                                         */
/* ------------------------------------------------------------------ */
static void sha256_tests(void) {
    static const struct {
        const char *name;
        const char *msg;
        const char *hex;
    } kats[] = {
        {"sha256(\"\")", "",
         "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},
        {"sha256(\"abc\")", "abc",
         "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"},
        {"sha256(448-bit FIPS vector)",
         "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
         "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"},
        {"sha256(896-bit FIPS vector)",
         "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmno"
         "ijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu",
         "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1"},
    };
    size_t i;

    for (i = 0; i < sizeof(kats) / sizeof(kats[0]); i++) {
        uint8_t out[SB_SHA256_DIGEST_SIZE];
        char hex[2 * SB_SHA256_DIGEST_SIZE + 1];

        sb_sha256(kats[i].msg, (uint64_t)strlen(kats[i].msg), out);
        bytes_to_hex(out, SB_SHA256_DIGEST_SIZE, hex);
        printf("  %-34s %s\n", kats[i].name, hex);
        record(strcmp(hex, kats[i].hex) == 0, kats[i].name);
    }

    /* init + final with no update: SHA-256 of the empty stream. */
    {
        struct sb_sha256_ctx ctx;
        uint8_t out[SB_SHA256_DIGEST_SIZE];
        sb_sha256_init(&ctx);
        sb_sha256_final(&ctx, out);
        record(out[0] == 0xe3u && out[31] == 0x55u,
               "sha256: init+final with no data (empty stream)");
    }

    /* FIPS 180-4 long-message vector: 1,000,000 * 'a', fed in odd chunks. */
    {
        const size_t n = 1000000u;
        uint8_t *buf = (uint8_t *)malloc(n);
        if (buf == NULL) {
            record(0, "sha256(1,000,000 x 'a') [malloc failed]");
        } else {
            static const size_t chunks[] = {1, 7, 64, 65, 127, 1000, 4096, 63};
            const size_t nchunks = sizeof(chunks) / sizeof(chunks[0]);
            uint8_t one[SB_SHA256_DIGEST_SIZE];
            uint8_t streamed[SB_SHA256_DIGEST_SIZE];
            struct sb_sha256_ctx ctx;
            size_t off = 0;
            size_t ci = 0;
            char hex[2 * SB_SHA256_DIGEST_SIZE + 1];

            memset(buf, 'a', n);
            sb_sha256(buf, (uint64_t)n, one);
            sb_sha256_init(&ctx);
            while (off < n) {
                size_t take = chunks[ci % nchunks];
                ci++;
                if (take > n - off) {
                    take = n - off;
                }
                sb_sha256_update(&ctx, buf + off, (uint64_t)take);
                off += take;
            }
            sb_sha256_final(&ctx, streamed);
            bytes_to_hex(one, SB_SHA256_DIGEST_SIZE, hex);
            printf("  %-34s %s\n", "sha256(1,000,000 x 'a')", hex);
            record(strcmp(hex,
                          "cdc76e5c9914fb9281a1c7e284d73e67"
                          "f1809a48a497200e046d39ccc7112cd0") == 0,
                   "sha256(1,000,000 x 'a') known-answer (streamed)");
            record(memcmp(one, streamed, SB_SHA256_DIGEST_SIZE) == 0,
                   "sha256: streamed == one-shot (1,000,000 B, odd chunks)");
            free(buf);
        }
    }

    /* > 1 MiB streamed input: 2 MiB deterministic pattern, streamed vs one-shot. */
    {
        const size_t n = 2u * 1024u * 1024u;
        uint8_t *buf = (uint8_t *)malloc(n);
        if (buf == NULL) {
            record(0, "sha256(2 MiB streamed) [malloc failed]");
        } else {
            static const size_t chunks[] = {1, 3, 65536, 7, 4095, 129};
            const size_t nchunks = sizeof(chunks) / sizeof(chunks[0]);
            uint8_t one[SB_SHA256_DIGEST_SIZE];
            uint8_t streamed[SB_SHA256_DIGEST_SIZE];
            struct sb_sha256_ctx ctx;
            size_t i;
            size_t off = 0;
            size_t ci = 0;

            for (i = 0; i < n; i++) {
                buf[i] = (uint8_t)(i * 31u + 7u);
            }
            sb_sha256(buf, (uint64_t)n, one);
            sb_sha256_init(&ctx);
            while (off < n) {
                size_t take = chunks[ci % nchunks];
                ci++;
                if (take > n - off) {
                    take = n - off;
                }
                sb_sha256_update(&ctx, buf + off, (uint64_t)take);
                off += take;
            }
            sb_sha256_final(&ctx, streamed);
            print_digest("sha256(2 MiB pattern, streamed)", streamed);
            record(memcmp(one, streamed, SB_SHA256_DIGEST_SIZE) == 0,
                   "sha256: streamed == one-shot (>1 MiB input)");
            free(buf);
        }
    }

    /* Every length 0..600, byte-at-a-time streaming vs one-shot: exercises
     * every padding/block-boundary case. */
    {
        uint8_t data[600];
        uint8_t a[SB_SHA256_DIGEST_SIZE];
        uint8_t b[SB_SHA256_DIGEST_SIZE];
        int ok = 1;
        size_t len, i;

        for (i = 0; i < sizeof(data); i++) {
            data[i] = (uint8_t)(i * 7u + 3u);
        }
        for (len = 0; len <= sizeof(data); len++) {
            struct sb_sha256_ctx ctx;
            sb_sha256(data, (uint64_t)len, a);
            sb_sha256_init(&ctx);
            for (i = 0; i < len; i++) {
                sb_sha256_update(&ctx, data + i, 1);
            }
            sb_sha256_final(&ctx, b);
            if (memcmp(a, b, SB_SHA256_DIGEST_SIZE) != 0) {
                ok = 0;
            }
        }
        record(ok, "sha256: byte-at-a-time streamed == one-shot, lengths 0..600");
    }
}

/* ------------------------------------------------------------------ */
/* [2] RSA-2048 PKCS#1 v1.5 verification                              */
/* ------------------------------------------------------------------ */
static void rsa_tests(void) {
    uint8_t modulus[256];
    uint8_t sig[256];
    uint8_t digest[32];
    int i;

    memcpy(modulus, SB_TEST_PUBKEY_MODULUS, sizeof(modulus));

    /* Positive: signature generated by the Python signing path. */
    record(sb_rsa2048_verify_sha256(modulus, SB_SELFTEST_SIG,
                                    SB_SELFTEST_DIGEST) == 1,
           "rsa: accepts known-good signature (dev test key)");

    /* Python-generated signature over a digest that differs (digest bit flip). */
    memcpy(digest, SB_SELFTEST_DIGEST, sizeof(digest));
    digest[0] ^= 0x01u;
    record(sb_rsa2048_verify_sha256(modulus, SB_SELFTEST_SIG, digest) == 0,
           "rsa: rejects valid signature with altered digest");

    /* Signature bit flip. */
    memcpy(sig, SB_SELFTEST_SIG, sizeof(sig));
    sig[255] ^= 0x01u;
    record(sb_rsa2048_verify_sha256(modulus, sig, SB_SELFTEST_DIGEST) == 0,
           "rsa: rejects signature with one bit flipped");

    /* All-zero signature. */
    memset(sig, 0, sizeof(sig));
    record(sb_rsa2048_verify_sha256(modulus, sig, SB_SELFTEST_DIGEST) == 0,
           "rsa: rejects all-zero signature");

    /* Signature == 1 (s^e = 1, bad padding). */
    memset(sig, 0, sizeof(sig));
    sig[255] = 1;
    record(sb_rsa2048_verify_sha256(modulus, sig, SB_SELFTEST_DIGEST) == 0,
           "rsa: rejects signature 1");

    /* Signature == n: must be rejected before exponentiation. */
    memcpy(sig, modulus, sizeof(sig));
    record(sb_rsa2048_verify_sha256(modulus, sig, SB_SELFTEST_DIGEST) == 0,
           "rsa: rejects signature == modulus");

    /* Signature == n + 1 (> n). */
    memcpy(sig, modulus, sizeof(sig));
    for (i = 255; i >= 0; i--) {
        sig[i]++;
        if (sig[i] != 0) {
            break;
        }
    }
    record(sb_rsa2048_verify_sha256(modulus, sig, SB_SELFTEST_DIGEST) == 0,
           "rsa: rejects signature > modulus (n + 1)");

    /* Signature == n - 1: valid range, but s^e = n - 1 is invalid padding. */
    memcpy(sig, modulus, sizeof(sig));
    sig[255] ^= 0x01u;
    record(sb_rsa2048_verify_sha256(modulus, sig, SB_SELFTEST_DIGEST) == 0,
           "rsa: rejects signature n - 1 (wrong padding)");

    /* Valid RSA block with PKCS#1 block type 02 (encryption padding). */
    record(sb_rsa2048_verify_sha256(modulus, SB_SELFTEST_WRONGPAD_SIG,
                                    SB_SELFTEST_DIGEST) == 0,
           "rsa: rejects PKCS#1 block type 02 (wrong padding)");

    /* All-0xFF signature (> n on a 2048-bit modulus) is rejected as well. */
    memset(sig, 0xff, sizeof(sig));
    record(sb_rsa2048_verify_sha256(modulus, sig, SB_SELFTEST_DIGEST) == 0,
           "rsa: rejects all-0xFF signature");

    /* Degenerate moduli: top bit clear (not 2048-bit) and even modulus. */
    memcpy(modulus, SB_TEST_PUBKEY_MODULUS, sizeof(modulus));
    modulus[0] &= 0x7fu;
    record(sb_rsa2048_verify_sha256(modulus, SB_SELFTEST_SIG,
                                    SB_SELFTEST_DIGEST) == 0,
           "rsa: rejects non-2048-bit modulus");
    memcpy(modulus, SB_TEST_PUBKEY_MODULUS, sizeof(modulus));
    modulus[255] &= 0xfeu;
    record(sb_rsa2048_verify_sha256(modulus, SB_SELFTEST_SIG,
                                    SB_SELFTEST_DIGEST) == 0,
           "rsa: rejects even modulus");
}

/* ------------------------------------------------------------------ */
/* [3] 312-byte signature file parser                                  */
/* ------------------------------------------------------------------ */
static void parser_tests(void) {
    uint8_t raw[SB_SIGNATURE_FILE_SIZE + 1u];
    uint8_t *buf = raw + 1;   /* deliberately unaligned buffer start */
    struct sb_signature_header hdr;
    struct sb_signature_header rejected;
    uint8_t other_digest[32];

    build_sig_file(buf, SB_SELFTEST_DIGEST, SB_SELFTEST_SIG);

    record(sb_parse_signature(buf, (uint64_t)SB_SIGNATURE_FILE_SIZE, &hdr) == 0,
           "parse: accepts a valid 312-byte signature file (unaligned buffer)");
    record(hdr.version == SB_SIG_VERSION &&
           hdr.algo == SB_SIG_ALGO_RSA2048_PKCS1_SHA256 &&
           hdr.reserved == 0u,
           "parse: unpacks version/algo/reserved");
    record(hdr.key_id == SB_SIG_KEY_ID_TEST, "parse: unpacks key id 1");
    record(memcmp(hdr.sha256, SB_SELFTEST_DIGEST, 32) == 0,
           "parse: unpacks the signed digest");
    record(memcmp(hdr.sig, SB_SELFTEST_SIG, 256) == 0,
           "parse: unpacks the RSA signature");
    record(sb_verify_digest(&hdr, SB_SELFTEST_DIGEST) == 1,
           "verify: accepts parsed header + matching digest");

    memcpy(other_digest, SB_SELFTEST_DIGEST, sizeof(other_digest));
    other_digest[31] ^= 0x80u;
    record(sb_verify_digest(&hdr, other_digest) == 0,
           "verify: rejects a digest that differs from the signed one");

    /* Unknown key id: structurally valid, cannot be authenticated. */
    build_sig_file(buf, SB_SELFTEST_DIGEST, SB_SELFTEST_SIG);
    put_le32(buf + 16, 2);
    record(sb_parse_signature(buf, (uint64_t)SB_SIGNATURE_FILE_SIZE, &rejected) == 0 &&
           sb_verify_digest(&rejected, SB_SELFTEST_DIGEST) == 0,
           "parse/verify: unknown key id is rejected (format ok, no registry key)");

    /* Bad magic. */
    build_sig_file(buf, SB_SELFTEST_DIGEST, SB_SELFTEST_SIG);
    buf[0] = 'X';
    record(sb_parse_signature(buf, (uint64_t)SB_SIGNATURE_FILE_SIZE,
                              &rejected) == -1,
           "parse: rejects bad magic");

    /* Bad version. */
    build_sig_file(buf, SB_SELFTEST_DIGEST, SB_SELFTEST_SIG);
    put_le32(buf + 8, 2);
    record(sb_parse_signature(buf, (uint64_t)SB_SIGNATURE_FILE_SIZE,
                              &rejected) == -1,
           "parse: rejects bad version");

    /* Bad algorithm. */
    build_sig_file(buf, SB_SELFTEST_DIGEST, SB_SELFTEST_SIG);
    put_le32(buf + 12, 2);
    record(sb_parse_signature(buf, (uint64_t)SB_SIGNATURE_FILE_SIZE,
                              &rejected) == -1,
           "parse: rejects bad algorithm id");

    /* Non-zero reserved field. */
    build_sig_file(buf, SB_SELFTEST_DIGEST, SB_SELFTEST_SIG);
    put_le32(buf + 20, 1);
    record(sb_parse_signature(buf, (uint64_t)SB_SIGNATURE_FILE_SIZE,
                              &rejected) == -1,
           "parse: rejects non-zero reserved field");

    /* Short buffers. */
    build_sig_file(buf, SB_SELFTEST_DIGEST, SB_SELFTEST_SIG);
    record(sb_parse_signature(buf, (uint64_t)SB_SIGNATURE_FILE_SIZE - 1u,
                              &rejected) == -1,
           "parse: rejects 311-byte buffer");
    record(sb_parse_signature(buf, 0, &rejected) == -1,
           "parse: rejects empty buffer");
    record(sb_parse_signature(NULL, (uint64_t)SB_SIGNATURE_FILE_SIZE,
                              &rejected) == -1,
           "parse: rejects NULL buffer");
}

/* ------------------------------------------------------------------ */
/* [4] End-to-end: real kernel image + .sig file                       */
/* ------------------------------------------------------------------ */
static int read_file(const char *path, uint8_t **out, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    long sz;
    uint8_t *buf;
    size_t got;

    if (f == NULL) {
        return 0;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return 0;
    }
    sz = ftell(f);
    if (sz < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return 0;
    }
    buf = (uint8_t *)malloc((size_t)sz + 1u);
    if (buf == NULL) {
        fclose(f);
        return 0;
    }
    got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz) {
        free(buf);
        return 0;
    }
    *out = buf;
    *out_len = got;
    return 1;
}

static void e2e_test(const char *sig_path, const char *image_path) {
    uint8_t *sig_buf = NULL;
    size_t sig_len = 0;
    struct sb_signature_header hdr;
    uint8_t digest[32];
    struct sb_sha256_ctx ctx;
    uint8_t chunk[65536];
    FILE *f;
    size_t n;
    int parsed;

    if (!read_file(sig_path, &sig_buf, &sig_len)) {
        printf("  e2e: cannot read %s\n", sig_path);
        record(0, "e2e: read .sig file");
        return;
    }
    printf("  e2e .sig file : %s (%lu bytes)\n", sig_path,
           (unsigned long)sig_len);
    record(sig_len == SB_SIGNATURE_FILE_SIZE,
           "e2e: .sig file is exactly 312 bytes");
    parsed = sb_parse_signature(sig_buf, (uint64_t)sig_len, &hdr) == 0;
    record(parsed, "e2e: signature file parses");
    free(sig_buf);
    if (!parsed) {
        return;
    }

    f = fopen(image_path, "rb");
    if (f == NULL) {
        printf("  e2e: cannot open %s\n", image_path);
        record(0, "e2e: open kernel image");
        return;
    }
    sb_sha256_init(&ctx);
    while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        sb_sha256_update(&ctx, chunk, (uint64_t)n);
    }
    fclose(f);
    sb_sha256_final(&ctx, digest);
    print_digest("e2e image sha256", digest);
    record(memcmp(digest, hdr.sha256, 32) == 0,
           "e2e: image SHA-256 equals the signed digest");
    record(sb_verify_digest(&hdr, digest) == 1,
           "e2e: RSA signature verifies for the real kernel image");
}

int main(int argc, char **argv) {
    printf("AuroraOS v4.7.9 self-written SHA-256 / RSA-2048 signed-kernel self-test\n");
    printf("compiled-in dev TEST public key id: %u (boot/sb_pubkey.h)\n\n",
           (unsigned)SB_TEST_PUBKEY_KEY_ID);

    printf("[1] SHA-256 FIPS 180-4 known-answer / streaming tests\n");
    sha256_tests();

    printf("\n[2] RSA-2048 PKCS#1 v1.5 verification tests\n");
    rsa_tests();

    printf("\n[3] 312-byte detached signature file parser tests\n");
    parser_tests();

    printf("\n[4] end-to-end kernel image + signature test\n");
    if (argc >= 3) {
        e2e_test(argv[1], argv[2]);
    } else {
        printf("  (skipped: pass '<kernel>.sig <kernel>' to verify a real image)\n");
    }

    printf("\nRESULT: %d checks, %d failed\n", g_checks, g_fails);
    printf("%s\n", g_fails == 0 ? "ALL TESTS PASSED" : "SELFTEST FAILED");
    return g_fails == 0 ? 0 : 1;
}
