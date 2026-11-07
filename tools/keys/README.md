# Module signing keys (S4 — release test deployment)

**WARNING — TEST DEPLOYMENT KEY, NOT A SECRET.** These keys are committed on
purpose so that a clean checkout can build, sign and verify the sample kernel
module with no external setup. They provide **no security against an
attacker**: anyone with this repository has the private key. They exist to
make the module-signing chain (key -> sign -> embed -> verify at `mod load`)
real and reproducible, exactly like the committed test Secure Boot key
(`aurora_test_signing_key.json`) does for the kernel-image signature.

Before a real production deployment the key pair must be replaced with a
secret one and `tools/keys/module_pubkey.h` regenerated, so the kernel only
trusts modules signed by the new private key.

## Files

| File | Purpose |
|---|---|
| `module_signing_key.hex` | ECDSA P-256 private scalar (64 hex digits, `d`) |
| `module_signing_pub.hex` | matching public point, `Qx:Qy` (64+64 hex digits) |
| `module_pubkey.h` | generated public key as 8 `uint64_t` words (`MODULE_PUBKEY_QX0..QY3`); included by `kernel/module_sign.c` |

## How the chain works

* `make` / `make iso` build `modules/mod_hello.c` into a relocatable `.ko`,
  sign it with `tools/module_sign.py sign` (self-written ECDSA P-256 /
  RFC 6979, no third-party libraries), and embed the **signed** image as
  `/mod_hello.ko` in the kernel image (`scripts/embed_binary.py`).
* At boot, `mod load /mod_hello.ko` runs `module_sign_verify()` against the
  public key compiled into the kernel; an unsigned or tampered module is
  rejected (fail-closed).
* `make check-module-key` regenerates `module_pubkey.h` from
  `module_signing_pub.hex` and fails when the committed pair disagrees.

## Regenerate the key pair (key rotation)

```sh
python3 tools/module_sign.py gen-key \
    tools/keys/module_signing_key.hex tools/keys/module_signing_pub.hex
python3 tools/module_sign.py emit-header \
    tools/keys/module_signing_pub.hex --output tools/keys/module_pubkey.h
make -j8 WERROR=1
make check-module-key
```

Existing signed modules become invalid after a rotation (by design); rebuild
the image to re-sign the embedded module.
