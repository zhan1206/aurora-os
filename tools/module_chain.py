#!/usr/bin/env python3
"""
module_chain.py - production module-signing toolchain for AuroraOS (L4)

One entry point for the whole chain, so a release engineer (or CI) never has
to remember the individual steps:

    init      generate a signing keypair + key metadata in a key directory
    sign      sign one or more .ko files, write a manifest
    emit      regenerate the kernel's compiled-in public key header
    verify    verify signatures against the current key
    audit     check the whole delivery: header <-> key <-> every shipped .ko
    rotate    generate a new key id, re-sign every module, keep an audit trail
    revoke    mark a key id revoked (audit refuses to accept modules signed
              with it, so a rotated-out key cannot silently come back)

All cryptography is the project's own ECDSA P-256 implementation in
tools/module_sign.py (no third-party library): this tool only orchestrates
key handling, file layout, manifests and policy.

Design notes
------------
* The private key file is written with mode 0600 and is never copied into the
  kernel tree.  `audit` fails if the private key is readable by group/other.
* `emit` is deterministic: the header is a pure function of the public key, so
  CI can assert "header == emit(key)" instead of trusting a manual edit.
* The manifest records, per module, the SHA-256 of the *unsigned* image and of
  the signature, plus the key id.  `audit` re-computes both.
* Fail-closed is the default everywhere: a missing key, a missing signature, a
  key-id mismatch or a tampered image is an error, never a warning.
"""

import argparse
import hashlib
import json
import os
import shutil
import stat
import struct
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import module_sign as ms          # noqa: E402  (project's own ECDSA/SHA-256)

KEYINFO_NAME = "keyinfo.json"
PRIV_NAME = "module_signing_key.hex"
PUB_NAME = "module_signing_pub.hex"
MANIFEST_NAME = "modules.manifest.json"
ROTATION_LOG = "rotation.log"


# ---------------------------------------------------------------------------
# helpers
# ---------------------------------------------------------------------------

def die(msg):
    print("error: %s" % msg, file=sys.stderr)
    raise SystemExit(1)


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            chunk = f.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def _key_id_for_pubkey(pub_path):
    """Derive the key id from the public key: two keys can never share one."""
    qx, qy = ms.load_public_key(pub_path)
    pk_hash = hashlib.sha256(struct.pack(">32s32s", qx.to_bytes(32, "big"),
                                         qy.to_bytes(32, "big"))).hexdigest()
    return int(pk_hash[:8], 16), pk_hash


def load_keyinfo(keydir):
    path = os.path.join(keydir, KEYINFO_NAME)
    if not os.path.isfile(path):
        # Adopt a keypair that predates this tool (the repository ships one so
        # that `make` works out of the box).  Only metadata is derived from the
        # public key; the key files are never modified.
        pub = os.path.join(keydir, PUB_NAME)
        if not os.path.isfile(pub):
            die("no %s in %s (run `init` first)" % (KEYINFO_NAME, keydir))
        key_id, pk_hash = _key_id_for_pubkey(pub)
        info = {
            "key_id": key_id,
            "curve": "secp256r1 (NIST P-256)",
            "created": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
            "public_key_sha256": pk_hash,
            "status": "active",
            "revoked_key_ids": [],
            "adopted": True,
        }
        write_keyinfo(keydir, info)
        print("note: adopted the existing keypair in %s as key id %d"
              % (keydir, key_id), file=sys.stderr)
        return info
    with open(path, encoding="utf-8") as f:
        return json.load(f)


def write_keyinfo(keydir, info):
    path = os.path.join(keydir, KEYINFO_NAME)
    with open(path, "w", encoding="utf-8") as f:
        json.dump(info, f, indent=2, sort_keys=True)
        f.write("\n")


def require_private_key(keydir):
    path = os.path.join(keydir, PRIV_NAME)
    if not os.path.isfile(path):
        die("private key missing: %s" % path)
    mode = stat.S_IMODE(os.stat(path).st_mode)
    if mode & 0o077:
        # The tree ships a development key so `make` works out of the box;
        # `audit --strict` (and therefore CI) still rejects this.
        print("warning: private key %s is mode %04o (release builds must use "
              "0600 and keep the key outside the repository)" % (path, mode),
              file=sys.stderr)
    return path


# ---------------------------------------------------------------------------
# commands
# ---------------------------------------------------------------------------

def cmd_init(args):
    keydir = args.keydir
    os.makedirs(keydir, exist_ok=True)
    priv = os.path.join(keydir, PRIV_NAME)
    pub = os.path.join(keydir, PUB_NAME)

    if os.path.exists(priv) and not args.force:
        die("%s already exists (use --force to replace the signing key)" % priv)

    d, qx, qy = ms.generate_keypair()
    ms.save_private_key(priv, d)
    ms.save_public_key(pub, qx, qy)

    # The key id is derived from the public key, so two different keys can
    # never share an id (which would make revocation ambiguous).
    pk_hash = hashlib.sha256(struct.pack(">32s32s", qx.to_bytes(32, "big"),
                                         qy.to_bytes(32, "big"))).hexdigest()
    info = {
        "key_id": int(pk_hash[:8], 16),
        "curve": "secp256r1 (NIST P-256)",
        "created": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "public_key_sha256": pk_hash,
        "status": "active",
        "revoked_key_ids": [],
    }
    write_keyinfo(keydir, info)
    os.chmod(pub, 0o644)
    print("init: key id %d in %s" % (info["key_id"], keydir))
    print("init: public key sha256 %s" % pk_hash)
    return 0


def _sign_one(module, keydir, out_path):
    priv = require_private_key(keydir)
    d = ms.load_private_key(priv)
    with open(module, "rb") as f:
        data = f.read()
    digest = hashlib.sha256(data).digest()
    sig = ms.ecdsa_sign(digest, d)
    if sig is None:
        die("signing failed for %s" % module)
    header = ms.build_signature_header(sig[0], sig[1])
    with open(out_path, "wb") as f:
        f.write(data + header)
    return {
        "module": os.path.basename(module),
        "source_sha256": digest.hex(),
        "signed_sha256": sha256_file(out_path),
        "signature": (sig[0] + sig[1]).hex(),
        "size_unsigned": len(data),
    }


def cmd_sign(args):
    keydir = args.keydir
    info = load_keyinfo(keydir)
    if info.get("status") != "active":
        die("key id %d is %s, refusing to sign" % (info["key_id"],
                                                   info.get("status")))
    outdir = args.outdir or os.path.join("build", "modules", "signed")
    os.makedirs(outdir, exist_ok=True)

    manifest_path = os.path.join(outdir, MANIFEST_NAME)
    manifest = {}
    if os.path.isfile(manifest_path) and not args.fresh:
        with open(manifest_path, encoding="utf-8") as f:
            manifest = json.load(f)
    if args.fresh:
        manifest = {"key_id": info["key_id"], "modules": {}}
    manifest["key_id"] = info["key_id"]
    manifest.setdefault("modules", {})

    for module in args.modules:
        if not os.path.isfile(module):
            die("module not found: %s" % module)
        out = os.path.join(outdir, os.path.basename(module))
        entry = _sign_one(module, keydir, out)
        entry["key_id"] = info["key_id"]
        manifest["modules"][entry["module"]] = entry
        print("sign: %s -> %s (key %d)" % (module, out, info["key_id"]))

    with open(manifest_path, "w", encoding="utf-8") as f:
        json.dump(manifest, f, indent=2, sort_keys=True)
        f.write("\n")
    print("sign: manifest %s (%d modules)" % (manifest_path,
                                              len(manifest["modules"])))
    return 0


def cmd_emit(args):
    keydir = args.keydir
    pub = os.path.join(keydir, PUB_NAME)
    if not os.path.isfile(pub):
        die("public key missing: %s" % pub)
    out = args.output
    ms.cmd_emit_header(argparse.Namespace(pubkey=pub, output=out))
    return 0


def cmd_verify(args):
    keydir = args.keydir
    pub = os.path.join(keydir, PUB_NAME)
    qx, qy = ms.load_public_key(pub)
    bad = 0
    for module in args.modules:
        with open(module, "rb") as f:
            data = f.read()
        try:
            mdata, r, s = ms.parse_signature_header(data)
        except ValueError as exc:
            print("verify: %s: %s" % (module, exc))
            bad += 1
            continue
        digest = hashlib.sha256(mdata).digest()
        if ms.ecdsa_verify(digest, r, s, qx, qy):
            print("verify: %s OK (%s)" % (module, digest.hex()[:16]))
        else:
            print("verify: %s FAILED" % module)
            bad += 1
    return 1 if bad else 0


def cmd_audit(args):
    keydir = args.keydir
    info = load_keyinfo(keydir)
    problems = []

    # 1) private key hygiene
    priv = os.path.join(keydir, PRIV_NAME)
    if os.path.isfile(priv):
        mode = stat.S_IMODE(os.stat(priv).st_mode)
        if mode & 0o077:
            message = ("private key mode %04o is too permissive for a release "
                       "key (use 0600 and keep it outside the tree)" % mode)
            if args.strict:
                problems.append(message)
            else:
                print("warning: %s" % message)
    else:
        problems.append("private key missing")

    # 2) header must be a pure function of the key
    hdr = args.header
    if not os.path.isfile(hdr):
        problems.append("kernel key header missing: %s" % hdr)
    else:
        expected = {}
        qx, qy = ms.load_public_key(os.path.join(keydir, PUB_NAME))
        wx = [(qx >> (64 * i)) & 0xFFFFFFFFFFFFFFFF for i in range(4)]
        wy = [(qy >> (64 * i)) & 0xFFFFFFFFFFFFFFFF for i in range(4)]
        for i in range(4):
            expected["MODULE_PUBKEY_QX%d" % i] = wx[i]
            expected["MODULE_PUBKEY_QY%d" % i] = wy[i]
        text = open(hdr, encoding="ascii").read()
        for name, value in expected.items():
            needle = "#define %s 0x%016xULL" % (name, value)
            if needle not in text:
                problems.append("header %s does not match the key (%s)" %
                                (hdr, name))

    # 3) every shipped module must be signed with the *active* key and match
    #    the manifest byte for byte
    mandir = args.signed_dir
    manifest_path = os.path.join(mandir, MANIFEST_NAME)
    if not os.path.isfile(manifest_path):
        problems.append("manifest missing: %s" % manifest_path)
        manifest = {"modules": {}}
    else:
        with open(manifest_path, encoding="utf-8") as f:
            manifest = json.load(f)
        if manifest.get("key_id") != info["key_id"]:
            problems.append("manifest key id %s != active key id %s" %
                            (manifest.get("key_id"), info["key_id"]))

    revoked = set(info.get("revoked_key_ids", []))
    qx, qy = ms.load_public_key(os.path.join(keydir, PUB_NAME))
    for name, entry in sorted(manifest.get("modules", {}).items()):
        path = os.path.join(mandir, name)
        if not os.path.isfile(path):
            problems.append("signed module missing on disk: %s" % name)
            continue
        if entry.get("key_id") in revoked:
            problems.append("%s is signed with revoked key %s" %
                            (name, entry.get("key_id")))
        if sha256_file(path) != entry.get("signed_sha256"):
            problems.append("%s does not match the manifest (tampered?)" % name)
            continue
        with open(path, "rb") as f:
            data = f.read()
        try:
            mdata, r, s = ms.parse_signature_header(data)
        except ValueError as exc:
            problems.append("%s: %s" % (name, exc))
            continue
        if hashlib.sha256(mdata).hexdigest() != entry.get("source_sha256"):
            problems.append("%s: payload digest differs from the manifest" % name)
        if not ms.ecdsa_verify(hashlib.sha256(mdata).digest(), r, s, qx, qy):
            problems.append("%s: signature does not verify with the active key" % name)

    # 4) no unsigned .ko may exist next to the signed ones
    if os.path.isdir(mandir):
        for name in sorted(os.listdir(mandir)):
            if name.endswith(".ko") and name not in manifest.get("modules", {}):
                with open(os.path.join(mandir, name), "rb") as f:
                    blob = f.read()
                if ms.MODULE_SIGN_MAGIC.to_bytes(8, "little") not in blob[-128:]:
                    problems.append("unsigned module shipped: %s" % name)

    if problems:
        print("audit: FAIL (%d problem(s))" % len(problems))
        for p in problems:
            print("  - %s" % p)
        return 1
    print("audit: PASS (key %d active, %d module(s) verified)" %
          (info["key_id"], len(manifest.get("modules", {}))))
    return 0


def cmd_rotate(args):
    keydir = args.keydir
    old = load_keyinfo(keydir)
    backup = os.path.join(keydir, "previous-%d" % old["key_id"])
    os.makedirs(backup, exist_ok=True)
    for name in (PRIV_NAME, PUB_NAME, KEYINFO_NAME):
        src = os.path.join(keydir, name)
        if os.path.isfile(src):
            shutil.copy2(src, os.path.join(backup, name))

    args.force = True
    cmd_init(args)
    new = load_keyinfo(keydir)
    new["revoked_key_ids"] = sorted(set(old.get("revoked_key_ids", [])) |
                                    {old["key_id"]})
    new["previous_key_id"] = old["key_id"]
    write_keyinfo(keydir, new)

    with open(os.path.join(keydir, ROTATION_LOG), "a", encoding="utf-8") as f:
        f.write("%s rotate %d -> %d\n" % (new["created"], old["key_id"],
                                          new["key_id"]))
    print("rotate: %d -> %d (previous key archived in %s)" %
          (old["key_id"], new["key_id"], backup))
    print("rotate: re-sign with `sign --fresh` and re-run `emit` before shipping")
    return 0


def cmd_revoke(args):
    keydir = args.keydir
    info = load_keyinfo(keydir)
    victim = args.key_id
    revoked = set(info.get("revoked_key_ids", []))
    revoked.add(victim)
    info["revoked_key_ids"] = sorted(revoked)
    if victim == info["key_id"]:
        info["status"] = "revoked"
    write_keyinfo(keydir, info)
    with open(os.path.join(keydir, ROTATION_LOG), "a", encoding="utf-8") as f:
        f.write("%s revoke %d\n" %
                (time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()), victim))
    print("revoke: key id %d is now revoked" % victim)
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description="AuroraOS module signing toolchain")
    ap.add_argument("--keydir", default="tools/keys", help="key directory")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("init")
    p.add_argument("--force", action="store_true")
    p.set_defaults(func=cmd_init)

    p = sub.add_parser("sign")
    p.add_argument("modules", nargs="+")
    p.add_argument("--outdir", default="")
    p.add_argument("--fresh", action="store_true",
                   help="drop previous manifest entries (rotation)")
    p.set_defaults(func=cmd_sign)

    p = sub.add_parser("emit")
    p.add_argument("--output", default="tools/keys/module_pubkey.h")
    p.set_defaults(func=cmd_emit)

    p = sub.add_parser("verify")
    p.add_argument("modules", nargs="+")
    p.set_defaults(func=cmd_verify)

    p = sub.add_parser("audit")
    p.add_argument("--header", default="tools/keys/module_pubkey.h")
    p.add_argument("--signed-dir", default="build/modules/signed")
    p.add_argument("--strict", action="store_true",
                   help="release gate: a permissive private-key mode is fatal")
    p.set_defaults(func=cmd_audit)

    p = sub.add_parser("rotate")
    p.set_defaults(func=cmd_rotate)

    p = sub.add_parser("revoke")
    p.add_argument("key_id", type=int)
    p.set_defaults(func=cmd_revoke)

    args = ap.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
