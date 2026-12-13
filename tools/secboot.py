#!/usr/bin/env python3
"""
secboot.py - AuroraOS Secure Boot chain toolchain (L5)

What this covers, end to end and without external signing utilities:

    gen-platform   PK / KEK / db RSA-2048 certificates with the exact X.509
                   extensions UEFI requires (KeyUsage, BasicConstraints, EKU
                   codeSigning), PK self-signed, KEK signed by PK, db by KEK.
    sign-pe        Authenticode-sign a PE32+ image (the UEFI loader): computes
                   the image hash exactly as the PE/COFF specification appends
                   it (skipping CheckSum and the certificate-table directory
                   entry), builds SpcIndirectDataContent and a PKCS#7
                   SignedData with the SPC indirect-data content type, appends
                   the WIN_CERTIFICATE entry and fixes the data directory and
                   the PE checksum.
    verify-pe      Independent verifier: re-hashes the image, compares the
                   digest in SpcIndirectDataContent, verifies the SignerInfo
                   over its authenticated attributes and checks that the
                   messageDigest attribute covers the indirect data.  With
                   --openssl it also cross-checks the PKCS#7 signature with
                   OpenSSL, so the evidence does not depend on this file.
    auth-var       Build an EFI_VARIABLE_AUTHENTICATION_2 blob (EFI_TIME +
                   WIN_CERTIFICATE/PKCS#7 over name+guid+attrs+time+data) for
                   enrolling PK/KEK/db or appending to dbx.
    rotate / revoke  New db certificate, signed by the same KEK; the retired
                   certificate is recorded in a revocation list that auth-var
                   converts into a dbx update.

Only the RSA/X.509 primitives come from the `cryptography` package; the
Authenticode structures, the PE hashing rules, the UEFI authentication
descriptor and the verifier are implemented here (tools/asn1_der.py provides
the DER codec).
"""

import argparse
import base64
import datetime
import hashlib
import json
import os
import struct
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import asn1_der as der                                        # noqa: E402

from cryptography import x509                                  # noqa: E402
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import padding, rsa
from cryptography.x509.oid import ExtendedKeyUsageOID, NameOID  # noqa: E402

# ---------------------------------------------------------------------------
# OIDs
# ---------------------------------------------------------------------------
OID_SIGNED_DATA = "1.2.840.113549.1.7.2"
OID_SPC_INDIRECT_DATA = "1.3.6.1.4.1.311.2.1.4"
OID_SPC_PE_IMAGE_DATA = "1.3.6.1.4.1.311.2.1.15"
OID_SPC_SP_OPUS_INFO = "1.3.6.1.4.1.311.2.1.12"
OID_CONTENT_TYPE = "1.2.840.113549.1.9.3"
OID_MESSAGE_DIGEST = "1.2.840.113549.1.9.4"
OID_SHA256 = "2.16.840.1.101.3.4.2.1"
OID_RSA = "1.2.840.113549.1.1.1"
OID_SHA256_RSA = "1.2.840.113549.1.1.11"

# EFI variable attributes
EFI_VAR_NON_VOLATILE = 0x00000001
EFI_VAR_BOOTSERVICE_ACCESS = 0x00000002
EFI_VAR_RUNTIME_ACCESS = 0x00000004
EFI_VAR_TIME_BASED_AUTHENTICATED_WRITE = 0x00000020
EFI_VAR_APPEND_WRITE = 0x00000040

EFI_GLOBAL_VARIABLE = bytes.fromhex("61dfe48bca93d211aa0d00e098032b8c")

# PK and KEK live under the global variable GUID, but db/dbx/dbt live under the
# image-security database GUID.  Writing "db" with the global GUID is an
# unknown variable to the firmware - which is exactly why it answered
# EFI_INVALID_PARAMETER.
EFI_IMAGE_SECURITY_DATABASE_GUID = bytes.fromhex(
    "cbb219d73a3d9645a3bcdad00e67656f")


def variable_guid_for(name):
    return (EFI_IMAGE_SECURITY_DATABASE_GUID
            if name in ("db", "dbx", "dbt") else EFI_GLOBAL_VARIABLE)


def sha256(data):
    return hashlib.sha256(data).digest()


def guid_bytes(text):
    """EFI GUID text form -> the 16 bytes the firmware stores."""
    raw = bytes.fromhex(text.replace("-", ""))
    return raw[3::-1] + raw[5:3:-1] + raw[7:5:-1] + raw[8:]


EFI_CERT_X509_GUID = "a5c059a1-94e4-4aa7-87b5-ab155c2bf072"
EFI_CERT_SHA256_GUID = "c1c41626-504c-4092-aca9-41f936934328"


def esl_from_sha256(digests, owner=None):
    """EFI_SIGNATURE_LIST of type EFI_CERT_SHA256_GUID (hash-based trust).
    A db entry like this authorises an image by its digest, bypassing the
    signature check entirely - useful to tell "db not consulted" apart from
    "signature rejected"."""
    out = b""
    owner_guid = guid_bytes(owner or "00000000-0000-0000-0000-000000000000")
    for digest in digests:
        entry = owner_guid + digest
        header = guid_bytes(EFI_CERT_SHA256_GUID) + struct.pack("<III", 0, 0, len(entry))
        header = header[:16] + struct.pack("<I", 16 + 12 + len(entry)) + header[20:]
        out += header + entry
    return out


def esl_from_certs(certs, owner=None):
    """
    EFI_SIGNATURE_LIST(s) for X.509 certificates.

    Layout per UEFI 32.4.1:
        EFI_GUID SignatureType; UINT32 SignatureListSize;
        UINT32 SignatureHeaderSize; UINT32 SignatureSize; entries...
    All entries inside one list share SignatureSize, so one list per
    certificate is the safe encoding.
    """
    out = b""
    owner_guid = guid_bytes(owner or "00000000-0000-0000-0000-000000000000")
    for cert in certs:
        body = cert.public_bytes(serialization.Encoding.DER)
        entry = owner_guid + body
        header = guid_bytes(EFI_CERT_X509_GUID) + struct.pack("<III", 0, 0, len(entry))
        header = header[:16] + struct.pack("<I", 16 + 12 + len(entry)) + header[20:]
        out += header + entry
    return out


def algo_sha256():
    return der.sequence(der.oid(OID_SHA256), der.null())


def algo_rsa():
    return der.sequence(der.oid(OID_RSA), der.null())


def algo_sha256_rsa():
    return der.sequence(der.oid(OID_SHA256_RSA), der.null())


# ===========================================================================
# PE / Authenticode
# ===========================================================================

def _u16(data, off):
    return struct.unpack_from("<H", data, off)[0]


def _u32(data, off):
    return struct.unpack_from("<I", data, off)[0]


class PeInfo:
    """The handful of PE header fields the Authenticode hash needs."""

    def __init__(self, data):
        if data[:2] != b"MZ":
            raise ValueError("not a PE image (no MZ header)")
        e_lfanew = _u32(data, 0x3C)
        if data[e_lfanew:e_lfanew + 4] != b"PE\0\0":
            raise ValueError("not a PE image (no PE signature)")
        self.e_lfanew = e_lfanew
        coff = e_lfanew + 4
        self.num_sections = _u16(data, coff + 2)
        self.size_optional = _u16(data, coff + 16)
        self.optional = coff + 20
        magic = _u16(data, self.optional)
        if magic == 0x20B:
            self.pe32_plus = True
        elif magic == 0x10B:
            self.pe32_plus = False
        else:
            raise ValueError("unknown optional-header magic 0x%x" % magic)
        self.checksum_offset = self.optional + 64
        # DataDirectory starts after the fixed optional header fields
        self.data_dir = self.optional + (112 if self.pe32_plus else 96)
        self.cert_dir = self.data_dir + 4 * 8
        self.size_of_headers = _u32(data, self.optional + 60)
        self.section_table = self.optional + self.size_optional

    def sections(self, data):
        out = []
        for i in range(self.num_sections):
            off = self.section_table + i * 40
            size_raw = _u32(data, off + 16)
            ptr_raw = _u32(data, off + 20)
            if size_raw and ptr_raw:
                out.append((ptr_raw, size_raw))
        out.sort()
        return out


def pe_hash(data, pe=None):
    """Authenticode digest of a PE image (the certificate table excluded)."""
    pe = pe or PeInfo(data)
    cert_off = _u32(data, pe.cert_dir)
    cert_size = _u32(data, pe.cert_dir + 4)
    end = len(data)
    extra_end = end
    if cert_off and cert_size and cert_off + cert_size <= end:
        extra_end = cert_off

    h = hashlib.sha256()
    h.update(data[0:pe.checksum_offset])
    h.update(data[pe.checksum_offset + 4:pe.cert_dir])
    h.update(data[pe.cert_dir + 8:pe.size_of_headers])

    # Byte-for-byte port of sbsigntools' image.c::image_find_regions(), which is
    # what OVMF's DxeImageVerificationLib also implements.  The subtle part is
    # the trailing region: its start is the *accumulated size of everything
    # hashed so far*, not the end of the last section.  When the image has gaps
    # between sections those two differ, and every "clean" recipe (headers +
    # sections [+ trailing data]) produces a digest the firmware rejects.
    #
    #   bytes = |begin->cksum| + 4 + |cksum->certdir| + 8 + |certdir->headers|
    #         = SizeOfHeaders
    #   bytes += each section's SizeOfRawData
    #   tail   = [bytes, file_size - cert_table_size)
    pos = pe.size_of_headers
    for ptr, size in pe.sections(data):
        h.update(data[ptr:ptr + size])
        pos += size
    if pos < extra_end:
        h.update(data[pos:extra_end])
    return h.digest()


def spc_pe_image_data():
    """SpcPeImageData with the classic "<<<Obsolete>>>" file link."""
    bmp = "<<<Obsolete>>>".encode("utf-16-be")
    spc_string = der.tlv(0x80, bmp)              # [0] IMPLICIT BMPString
    spc_link = der.tlv(0xA2, spc_string)         # [2] EXPLICIT SpcString
    return der.sequence(der.bit_string(b"\x00", 0), spc_link)


def spc_indirect_data(image_digest):
    """SpcIndirectDataContent { SpcAttributeTypeAndOptionalValue, DigestInfo }."""
    attr = der.sequence(der.oid(OID_SPC_PE_IMAGE_DATA),
                        der.explicit(0, spc_pe_image_data()))
    digest_info = der.sequence(algo_sha256(), der.octet_string(image_digest))
    return der.sequence(attr, digest_info)


def _issuer_and_serial(cert):
    return der.sequence(cert.issuer.public_bytes(), der.integer(cert.serial_number))


def build_pkcs7(spc_der, certs, key, signer_cert):
    """Detached PKCS#7 SignedData over SpcIndirectDataContent (Authenticode)."""
    # The signed attributes' messageDigest covers the *value* of the
    # SpcIndirectDataContent, not its outer SEQUENCE header: sbsigntools'
    # IDC_get() strips the TLV header before handing the bytes to
    # PKCS7_verify().  Digesting the full TLV makes the signature fail silently
    # (the image-hash check has already passed by then, so no "hash mismatch"
    # is printed).
    content_digest = sha256(der.parse(spc_der).content)

    attr_content_type = der.sequence(der.oid(OID_CONTENT_TYPE),
                                     der.set_of(der.oid(OID_SPC_INDIRECT_DATA)))
    attr_message_digest = der.sequence(der.oid(OID_MESSAGE_DIGEST),
                                       der.set_of(der.octet_string(content_digest)))
    attrs_body = b"".join(sorted([attr_content_type, attr_message_digest]))
    # The signature covers the DER SET OF encoding of the attributes, while
    # SignerInfo carries them as [0] IMPLICIT.
    attrs_for_signing = der.tlv(der.TAG_SET, attrs_body)

    signature = key.sign(attrs_for_signing, padding.PKCS1v15(), hashes.SHA256())

    signer_info = der.sequence(
        der.integer(1),
        _issuer_and_serial(signer_cert),
        algo_sha256(),
        der.tlv(0xA0, attrs_body),               # [0] IMPLICIT authenticatedAttributes
        algo_rsa(),
        der.octet_string(signature),
    )

    cert_ders = b"".join(sorted(c.public_bytes(serialization.Encoding.DER)
                                for c in certs))
    # Authenticode is Microsoft's variation on PKCS#7: the [0] EXPLICIT
    # carries the SpcIndirectDataContent *sequence* directly, without the
    # OCTET STRING that CMS mandates.  With the OCTET STRING, OpenSSL is happy
    # but sbverify/OVMF reject the image; with the bare sequence it is the
    # other way round.  The firmware is the target, so follow Microsoft.
    content_info = der.sequence(
        der.oid(OID_SPC_INDIRECT_DATA),
        der.explicit(0, spc_der),
    )

    signed_data = der.sequence(
        der.integer(1),
        der.set_of(algo_sha256()),
        content_info,
        der.tlv(0xA0, cert_ders),                # [0] IMPLICIT certificates
        der.set_of(signer_info),
    )

    return der.sequence(der.oid(OID_SIGNED_DATA), der.explicit(0, signed_data))


def pe_checksum(data):
    """The PE/COFF checksum: 16-bit ones-complement sum with the field zeroed."""
    if len(data) % 2:
        data = data + b"\x00"
    total = 0
    for i in range(0, len(data), 2):
        total += _u16(data, i)
        total = (total & 0xFFFF) + (total >> 16)
    total = (total & 0xFFFF) + (total >> 16)
    return (total + len(data)) & 0xFFFFFFFF


def attach_signature(pe_bytes, pkcs7_der):
    """Append a WIN_CERTIFICATE entry and update the directory + checksum."""
    data = bytearray(pe_bytes)
    pe = PeInfo(data)

    # Drop a previous certificate table if the input was already signed.
    old_off = _u32(data, pe.cert_dir)
    old_size = _u32(data, pe.cert_dir + 4)
    if old_off and old_size and old_off + old_size <= len(data):
        del data[old_off:old_off + old_size]

    while len(data) % 8:
        data.append(0)

    padded = pkcs7_der + b"\x00" * ((8 - len(pkcs7_der) % 8) % 8)
    entry = struct.pack("<IHH", 8 + len(padded), 0x0200, 0x0002) + padded
    cert_off = len(data)
    data += entry

    struct.pack_into("<II", data, pe.cert_dir, cert_off, len(entry))
    # checksum must be computed with the field zeroed
    struct.pack_into("<I", data, pe.checksum_offset, 0)
    struct.pack_into("<I", data, pe.checksum_offset, pe_checksum(bytes(data)))
    return bytes(data)


def extract_signature(data):
    pe = PeInfo(data)
    cert_off = _u32(data, pe.cert_dir)
    cert_size = _u32(data, pe.cert_dir + 4)
    if not cert_off or not cert_size or cert_off + cert_size > len(data):
        raise ValueError("image is not signed (no certificate table)")
    length, revision, cert_type = struct.unpack_from("<IHH", data, cert_off)
    if cert_type != 0x0002:
        raise ValueError("certificate type is not PKCS_SIGNED_DATA")
    if revision != 0x0200:
        raise ValueError("unsupported WIN_CERTIFICATE revision 0x%04x" % revision)
    # dwLength covers the PKCS#7 blob plus 8-byte alignment padding.
    blob = data[cert_off + 8:cert_off + length].rstrip(b"\x00")
    return blob


# ---------------------------------------------------------------------------
# verification (independent of the signing code path)
# ---------------------------------------------------------------------------

def verify_pe(data, expected_cert=None):
    """Return (ok, reason, details)."""
    blob = extract_signature(data)
    ci = der.parse(blob)
    kids = ci.parse_children()
    if len(kids) != 2 or kids[0].tag != der.TAG_OID or kids[0].as_oid() != OID_SIGNED_DATA:
        return False, "not a PKCS#7 SignedData", {}
    sd = kids[1].parse_children()[0]
    fields = sd.parse_children()
    # version, digestAlgorithms, contentInfo, [0] certificates, signerInfos
    if len(fields) < 5:
        return False, "malformed SignedData", {}
    content_info = fields[2].parse_children()
    if content_info[0].as_oid() != OID_SPC_INDIRECT_DATA:
        return False, "content type is not SPC_INDIRECT_DATA", {}
    inner = content_info[1].parse_children()[0]
    spc_der = inner.content if inner.tag == der.TAG_OCTET_STRING else inner.raw

    # PE digest
    pe_digest = pe_hash(data)
    spc_fields = der.parse(spc_der).parse_children()
    digest_info = spc_fields[1].parse_children()
    declared = digest_info[1].content
    if declared != pe_digest:
        return False, ("image digest mismatch: SpcIndirectData says %s, image "
                       "hashes to %s" % (declared.hex()[:16], pe_digest.hex()[:16])), {}

    # certificates
    certs = []
    for field in fields:
        if field.tag == 0xA0:
            for node in field.parse_children():
                certs.append(x509.load_der_x509_certificate(node.raw))
    if not certs:
        return False, "no certificate embedded", {}

    # signer info
    signer_infos = fields[-1].parse_children()
    if not signer_infos:
        return False, "no SignerInfo", {}
    si = signer_infos[0].parse_children()
    issuer_serial = si[1].parse_children()
    issuer_der = issuer_serial[0].raw
    serial = issuer_serial[1].as_int()

    cert = None
    for c in certs:
        if c.serial_number == serial and c.issuer.public_bytes() == issuer_der:
            cert = c
            break
    if cert is None:
        return False, "signer certificate not found in the blob", {}
    if expected_cert is not None and cert.public_bytes(
            serialization.Encoding.DER) != expected_cert.public_bytes(
            serialization.Encoding.DER):
        return False, "signed by an unexpected certificate", {}

    attrs_field = si[3]
    if attrs_field.tag != 0xA0:
        return False, "authenticated attributes missing", {}
    attrs_for_signing = der.tlv(der.TAG_SET, attrs_field.content)
    signature = si[5].content
    try:
        cert.public_key().verify(signature, attrs_for_signing,
                                 padding.PKCS1v15(), hashes.SHA256())
    except Exception as exc:                       # noqa: BLE001
        return False, "signature does not verify: %s" % exc, {}

    # messageDigest attribute must equal sha256(spc)
    want = sha256(der.parse(spc_der).content)
    found = None
    for attr in attrs_field.parse_children():
        parts = attr.parse_children()
        if parts[0].as_oid() == OID_MESSAGE_DIGEST:
            found = parts[1].parse_children()[0].content
    if found != want:
        return False, "messageDigest attribute does not cover the indirect data", {}

    return True, "OK", {
        "signer": cert.subject.rfc4514_string(),
        "serial": "%x" % cert.serial_number,
        "image_sha256": pe_digest.hex(),
        "certs": len(certs),
    }


# ===========================================================================
# key material
# ===========================================================================

def _name(cn):
    return x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, cn)])


def _new_cert(subject_cn, issuer_cn, pubkey, issuer_key, ca, eku):
    now = datetime.datetime.now(datetime.timezone.utc)
    builder = (x509.CertificateBuilder()
               .subject_name(_name(subject_cn))
               .issuer_name(_name(issuer_cn))
               .public_key(pubkey)
               .serial_number(x509.random_serial_number())
               .not_valid_before(now - datetime.timedelta(hours=1))
               .not_valid_after(now + datetime.timedelta(days=365 * 20))
               .add_extension(x509.BasicConstraints(ca=ca, path_length=None),
                              critical=True)
               .add_extension(x509.KeyUsage(
                   digital_signature=True, content_commitment=False,
                   key_encipherment=False, data_encipherment=False,
                   key_agreement=False, key_cert_sign=ca, crl_sign=ca,
                   encipher_only=False, decipher_only=False), critical=True))
    if eku:
        builder = builder.add_extension(
            x509.ExtendedKeyUsage([ExtendedKeyUsageOID.CODE_SIGNING]),
            critical=False)
    return builder.sign(issuer_key, hashes.SHA256())


def _write_key(path, key):
    pem = key.private_bytes(serialization.Encoding.PEM,
                            serialization.PrivateFormat.PKCS8,
                            serialization.NoEncryption())
    with open(path, "wb") as f:
        f.write(pem)
    if os.name != "nt":
        os.chmod(path, 0o600)


def _read_key(path):
    with open(path, "rb") as f:
        return serialization.load_pem_private_key(f.read(), password=None)


def _write_cert(path, cert):
    with open(path, "wb") as f:
        f.write(cert.public_bytes(serialization.Encoding.PEM))


def _read_cert(path):
    with open(path, "rb") as f:
        return x509.load_pem_x509_certificate(f.read())


# ===========================================================================
# Revocation-list bookkeeping
#
# FIXED (v4.11.0): AUDIT-P1-40 / AUDIT-P0-12 — the tracked platform.json had
# been left in a self-destructing state: six identical copies of the *current*
# db certificate sat in "revoked", so a subsequent `enroll` would emit both a
# db.auth enrolling that certificate and a dbx.auth revoking it.  cmd_revoke
# deduplicated its entries (v4.9.1) but cmd_rotate did not, and nothing
# refused to enrol a self-revoked platform.
# ===========================================================================
def _cert_entry(cert):
    """Platform.json revocation record for *cert*.

    FIXED (v4.12.0): \u00a78 #4 \u2014 the record now carries the DER payload itself
    (base64) instead of only identifying the certificate by serial + SHA-256.
    `enroll` used to rebuild dbx from side files named dbx-<serial>.der, but
    only `revoke` ever wrote one: a fresh `gen-platform` directory followed by
    `rotate` recorded a revocation entry with no payload, so `enroll` produced
    no dbx.auth at all (the tracked repository masked this with dbx-*.der files
    left over from earlier runs).  Embedding the certificate makes the
    revocation state self-contained and idempotent; the side file is still
    written for the acceptance scripts and is preferred when it exists.
    """
    der = cert.public_bytes(serialization.Encoding.DER)
    return {"serial": "%x" % cert.serial_number,
            "sha256": hashlib.sha256(der).hexdigest(),
            "der_b64": base64.b64encode(der).decode("ascii")}


def _revocation_add(info, entry):
    """Record *entry* in info["revoked"] exactly once (idempotent).

    Existing identical copies are folded away too, not just skipped: the
    tracked platform.json of v4.10.1 carried six copies of the same
    certificate, and "do not add a seventh" would have preserved the mess.

    FIXED (v4.12.0): \u00a78 #4 \u2014 an entry recorded before v4.12.0 has no der_b64,
    and a plain `!=` comparison would keep BOTH the old payload-less record and
    the new one for the same certificate (they differ by the new key), which is
    the very duplication this helper exists to prevent.  Entries are therefore
    keyed by (serial, sha256), and a match refreshes the record in place so the
    revocation list converges on the payload-bearing form.
    """
    key = (entry.get("serial"), entry.get("sha256"))
    revoked = [e for e in info.get("revoked", [])
               if (e.get("serial"), e.get("sha256")) != key]
    revoked.append(entry)
    info["revoked"] = revoked


def _revocation_payload(d, entry):
    """Return the DER bytes a revocation entry stands for, or None.

    Order of preference: the dbx-<serial>.der side file (what the acceptance
    scripts inspect), then the der_b64 field embedded in platform.json.  A
    certificate whose DER matches the recorded SHA-256 is required \u2014 a
    mismatch means the two sources disagree and we must not guess.
    """
    want = entry.get("sha256")
    cands = []
    side = os.path.join(d, "dbx-%s.der" % entry.get("serial", "?"))
    if os.path.isfile(side):
        with open(side, "rb") as f:
            cands.append(("dbx-%s.der" % entry.get("serial"), f.read()))
    if entry.get("der_b64"):
        try:
            cands.append(("platform.json:der_b64",
                          base64.b64decode(entry["der_b64"], validate=True)))
        except Exception:
            print("enroll: WARNING - unreadable der_b64 for serial %s"
                  % entry.get("serial"), file=sys.stderr)
    for source, der in cands:
        if not want or hashlib.sha256(der).hexdigest() == want:
            return der
        print("enroll: WARNING - %s does not match the recorded SHA-256 for "
              "serial %s (ignored)" % (source, entry.get("serial")),
              file=sys.stderr)
    return None


def _platform_self_revoked(info):
    """True when platform.json revokes the db certificate it also enrols."""
    db = info.get("db") or {}
    if not db:
        return False
    return any(entry.get("serial") == db.get("serial") and
               entry.get("sha256") == db.get("sha256")
               for entry in info.get("revoked", []))


def cmd_gen_platform(args):
    d = args.dir
    os.makedirs(d, exist_ok=True)
    pk_key = rsa.generate_private_key(public_exponent=65537, key_size=args.bits)
    pk_cert = _new_cert("AuroraOS Platform Key", "AuroraOS Platform Key",
                        pk_key.public_key(), pk_key, ca=True, eku=False)

    kek_key = rsa.generate_private_key(public_exponent=65537, key_size=args.bits)
    kek_cert = _new_cert("AuroraOS KEK", "AuroraOS Platform Key",
                         kek_key.public_key(), pk_key, ca=True, eku=False)

    db_key = rsa.generate_private_key(public_exponent=65537, key_size=args.bits)
    db_cert = _new_cert("AuroraOS db", "AuroraOS KEK",
                        db_key.public_key(), kek_key, ca=False, eku=True)

    _write_key(os.path.join(d, "PK.key"), pk_key)
    _write_cert(os.path.join(d, "PK.crt"), pk_cert)
    _write_key(os.path.join(d, "KEK.key"), kek_key)
    _write_cert(os.path.join(d, "KEK.crt"), kek_cert)
    _write_key(os.path.join(d, "db.key"), db_key)
    _write_cert(os.path.join(d, "db.crt"), db_cert)

    info = {
        "created": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "bits": args.bits,
        "PK": {"serial": "%x" % pk_cert.serial_number,
               "sha256": hashlib.sha256(pk_cert.public_bytes(
                   serialization.Encoding.DER)).hexdigest()},
        "KEK": {"serial": "%x" % kek_cert.serial_number,
                "sha256": hashlib.sha256(kek_cert.public_bytes(
                    serialization.Encoding.DER)).hexdigest()},
        "db": {"serial": "%x" % db_cert.serial_number,
               "sha256": hashlib.sha256(db_cert.public_bytes(
                   serialization.Encoding.DER)).hexdigest()},
        "revoked": [],
    }
    with open(os.path.join(d, "platform.json"), "w", encoding="utf-8") as f:
        json.dump(info, f, indent=2, sort_keys=True)
        f.write("\n")
    print("gen-platform: %s (PK/KEK/db, %d-bit RSA)" % (d, args.bits))
    print("  PK  serial %s sha256 %s" % (info["PK"]["serial"], info["PK"]["sha256"][:16]))
    print("  KEK serial %s sha256 %s" % (info["KEK"]["serial"], info["KEK"]["sha256"][:16]))
    print("  db  serial %s sha256 %s" % (info["db"]["serial"], info["db"]["sha256"][:16]))
    return 0


# ===========================================================================
# UEFI authenticated variables
# ===========================================================================

def _efi_time(when=None):
    """EFI_TIME is 16 bytes: year/mon/day/hour/min/sec, pad, nanosecond,
    timezone, daylight, pad.  Writing only the first 12 shifts every following
    field - the firmware then rejects the whole descriptor as a security
    violation, which is exactly how this bug showed up."""
    t = time.gmtime(when)
    return struct.pack("<HBBBBBBIhBB",
                       t.tm_year, t.tm_mon, t.tm_mday,
                       t.tm_hour, t.tm_min, t.tm_sec,
                       0,          # Pad1
                       0,          # Nanosecond
                       0,          # TimeZone (0 = unknown, UTC for our purpose)
                       0,          # Daylight
                       0)          # Pad2


def _efi_time_ascii(when=None):
    t = time.gmtime(when)
    return "%04d%02d%02d%02d%02d%02dZ" % (t.tm_year, t.tm_mon, t.tm_mday,
                                          t.tm_hour, t.tm_min, t.tm_sec)


def build_auth_var(name, guid, data, attrs, signer_key, signer_cert,
                   timestamp=None, chain=None, embed=False, name_nul=False,
                   signed_attrs=False):
    """
    EFI_VARIABLE_AUTHENTICATION_2:
        EFI_TIME TimeStamp;
        WIN_CERTIFICATE_UEFI_GUID AuthInfo;   // PKCS#7 over the descriptor
    where the signed payload (the "VariableUpdateData") is
        VariableName (UTF-16LE, no NUL) || VendorGuid || Attributes (u32 LE) ||
        TimeStamp || data
    """
    ts = _efi_time(timestamp)
    ts_ascii = _efi_time_ascii(timestamp)
    # edk2 builds the signed payload from StrSize(variable name), i.e. WITH the
    # terminating NUL, while the spec text reads "without".  Both forms exist in
    # the wild, so this is a switch rather than a guess.
    name_utf16 = name.encode("utf-16-le") + (b"\x00\x00" if name_nul else b"")
    payload = (name_utf16 + guid + struct.pack("<I", attrs) + ts + data)

    # PKCS#7 SignedData over `payload`.
    #
    # UEFI firmware comes in two flavours here: some implementations verify a
    # SignerInfo *with* authenticatedAttributes (Authenticode style), others
    # expect the signature to cover the payload directly.  This OVMF build is
    # the second kind - proven by comparing against efitools'
    # sign-efi-sig-list, which emits no signedAttrs and is accepted where the
    # authenticatedAttributes form is rejected with EFI_SECURITY_VIOLATION.
    # `signed_attrs=True` keeps the other variant available for firmware that
    # wants it.
    if signed_attrs:
        digest = sha256(payload)
        attr_ct = der.sequence(der.oid(OID_CONTENT_TYPE),
                               der.set_of(der.oid("1.2.840.113549.1.7.1")))
        attr_md = der.sequence(der.oid(OID_MESSAGE_DIGEST),
                               der.set_of(der.octet_string(digest)))
        attrs_body = b"".join(sorted([attr_ct, attr_md]))
        attrs_signed = der.tlv(der.TAG_SET, attrs_body)
        signature = signer_key.sign(attrs_signed, padding.PKCS1v15(),
                                    hashes.SHA256())
        signer_info = der.sequence(
            der.integer(1),
            _issuer_and_serial(signer_cert),
            algo_sha256(),
            der.tlv(0xA0, attrs_body),
            algo_rsa(),
            der.octet_string(signature),
        )
    else:
        signature = signer_key.sign(payload, padding.PKCS1v15(), hashes.SHA256())
        signer_info = der.sequence(
            der.integer(1),
            _issuer_and_serial(signer_cert),
            algo_sha256(),
            algo_rsa(),
            der.octet_string(signature),
        )

    all_certs = list(chain or [])
    if signer_cert not in all_certs:
        all_certs.insert(0, signer_cert)
    cert_ders = b"".join(sorted(c.public_bytes(serialization.Encoding.DER)
                                for c in all_certs))

    signed_data = der.sequence(
        der.integer(1),
        der.set_of(algo_sha256()),
        # Detached by default: the verifier reconstructs VariableUpdateData and
        # passes it to the PKCS#7 check, exactly like edk2's AuthVariableLib
        # expects.  embed=True is the RFC 5652 alternative kept for testing
        # firmware that wants the content inside the SignedData.
        (der.sequence(der.oid("1.2.840.113549.1.7.1"),
                      der.explicit(0, der.tlv(der.TAG_OCTET_STRING, payload)))
         if embed else der.sequence(der.oid("1.2.840.113549.1.7.1"))),
        der.tlv(0xA0, cert_ders),
        der.set_of(signer_info),
    )
    # UEFI's WinCertificate payload is the bare PKCS#7 SignedData, NOT a
    # ContentInfo wrapper.  efitools' sign-efi-sig-list emits the bare form and
    # this firmware accepts it; wrapping it in ContentInfo (as CMS usually
    # does) is rejected with EFI_SECURITY_VIOLATION.
    pkcs7 = signed_data

    # WIN_CERTIFICATE_UEFI_GUID: dwLength, wRevision=0x0200, wCertificateType=0x0EF1,
    # CertType = EFI_CERT_TYPE_PKCS7_GUID, CertData
    # EFI_CERT_TYPE_PKCS7_GUID = 4aafd29d-68df-49ee-8aa9-347d375665a7
    pkcs7_guid = bytes.fromhex("9dd2af4adf68ee498aa9347d375665a7")
    # WIN_CERTIFICATE header: dwLength covers the header fields + GUID + PKCS#7
    # only, NOT the payload.
    cert = struct.pack("<IHH", 0, 0x0200, 0x0EF1) + pkcs7_guid + pkcs7
    cert = struct.pack("<I", len(cert)) + cert[4:]

    # The .auth file is the descriptor FOLLOWED BY the payload.  The firmware
    # rebuilds the signed content as Name||Guid||Attrs||TimeStamp||<the data
    # that follows the descriptor>, so omitting `data` here makes it verify an
    # empty payload - which is exactly why the same signature that OpenSSL
    # accepts was rejected by the firmware with EFI_SECURITY_VIOLATION.
    return ts + cert + data, ts_ascii


def cmd_auth_var(args):
    info = {}
    if os.path.isfile(os.path.join(args.dir, "platform.json")):
        with open(os.path.join(args.dir, "platform.json"), encoding="utf-8") as f:
            info = json.load(f)

    data = open(args.data, "rb").read()
    guid = bytes.fromhex(args.guid.replace("-", ""))
    # EFI GUID textual order -> mixed-endian on disk
    guid = (guid[3::-1] + guid[5:3:-1] + guid[7:5:-1] + guid[8:])

    if args.signer == "PK":
        key, cert = _read_key(os.path.join(args.dir, "PK.key")), _read_cert(os.path.join(args.dir, "PK.crt"))
        chain = []
    elif args.signer == "KEK":
        key, cert = _read_key(os.path.join(args.dir, "KEK.key")), _read_cert(os.path.join(args.dir, "KEK.crt"))
        chain = [_read_cert(os.path.join(args.dir, "PK.crt"))]
    else:
        key, cert = _read_key(os.path.join(args.dir, "db.key")), _read_cert(os.path.join(args.dir, "db.crt"))
        chain = [_read_cert(os.path.join(args.dir, "KEK.crt")),
                 _read_cert(os.path.join(args.dir, "PK.crt"))]

    attrs = (EFI_VAR_NON_VOLATILE | EFI_VAR_BOOTSERVICE_ACCESS |
             EFI_VAR_RUNTIME_ACCESS | EFI_VAR_TIME_BASED_AUTHENTICATED_WRITE)
    if args.append:
        attrs |= EFI_VAR_APPEND_WRITE

    blob, ts = build_auth_var(args.name, guid, data, attrs, key, cert,
                              chain=chain)
    out = args.output or (args.data + ".auth")
    with open(out, "wb") as f:
        f.write(blob)
    print("auth-var: %s (%s, signer %s, %d bytes, timestamp %s)"
          % (out, args.name, args.signer, len(blob), ts))
    return 0


# ===========================================================================
# sign / verify commands
# ===========================================================================

def cmd_sign_pe(args):
    data = open(args.input, "rb").read()
    digest = pe_hash(data)
    spc = spc_indirect_data(digest)

    key = _read_key(os.path.join(args.dir, "db.key"))
    cert = _read_cert(os.path.join(args.dir, "db.crt"))
    # Signer certificate only, like sbsign: the firmware builds the trust chain
    # from its db entry, and an embedded chain makes the blob twice the size
    # (sbverify then fails to validate it).
    chain = [cert]

    pkcs7 = build_pkcs7(spc, chain, key, cert)
    signed = attach_signature(data, pkcs7)
    with open(args.output, "wb") as f:
        f.write(signed)

    ok, reason, _ = verify_pe(signed, expected_cert=None)
    print("sign-pe: %s -> %s" % (args.input, args.output))
    print("  image sha256 %s" % digest.hex())
    print("  pkcs7 %d bytes, %d certs, self-check %s (%s)"
          % (len(pkcs7), len(chain), "OK" if ok else "FAILED", reason))
    return 0 if ok else 1


def cmd_verify_pe(args):
    data = open(args.input, "rb").read()
    expected = _read_cert(args.cert) if args.cert else None
    ok, reason, details = verify_pe(data, expected)
    if ok:
        print("verify-pe: OK")
        for k, v in details.items():
            print("  %-12s %s" % (k, v))
    else:
        print("verify-pe: FAILED - %s" % reason)
    if args.openssl:
        # Cross-check the PKCS#7 signature with OpenSSL, so the result does not
        # depend on this file's verifier.
        import subprocess
        import tempfile
        blob = extract_signature(data)
        with tempfile.TemporaryDirectory() as td:
            p7 = os.path.join(td, "sig.p7b")
            open(p7, "wb").write(blob)
            ci = der.parse(blob).parse_children()
            sd_fields = ci[1].parse_children()[0].parse_children()
            content_info = sd_fields[2].parse_children()
            spc = content_info[1].parse_children()[0].raw
            content = os.path.join(td, "spc.der")
            open(content, "wb").write(spc)
            res = subprocess.run(
                ["openssl", "smime", "-verify", "-inform", "DER", "-in", p7,
                 "-content", content, "-noverify", "-binary", "-out", "/dev/null"],
                capture_output=True, text=True)
            if res.returncode == 0:
                print("  openssl     PKCS#7 signature verified independently")
            else:
                print("  openssl     FAILED: %s" % (res.stderr.strip().splitlines()[:1]))
                ok = False
    return 0 if ok else 1


def cmd_revoke(args):
    d = args.dir
    with open(os.path.join(d, "platform.json"), encoding="utf-8") as f:
        info = json.load(f)
    cert = _read_cert(args.cert)
    entry = _cert_entry(cert)
    # FIXED (v4.9.1): keep the revocation list idempotent.  Every run of
    # verify_l5_secureboot.sh used to append another copy of the same entry to
    # this tracked file, so the repo grew a duplicate dbx record per test run.
    # FIXED (v4.11.0): AUDIT-P1-40 — the helper is shared with cmd_rotate.
    _revocation_add(info, entry)
    with open(os.path.join(d, "platform.json"), "w", encoding="utf-8") as f:
        json.dump(info, f, indent=2, sort_keys=True)
        f.write("\n")
    der_path = os.path.join(d, "dbx-%s.der" % entry["serial"])
    with open(der_path, "wb") as f:
        f.write(cert.public_bytes(serialization.Encoding.DER))
    print("revoke: %s (serial %s) recorded; dbx entry payload: %s"
          % (args.cert, entry["serial"], der_path))
    return 0


def cmd_rotate(args):
    d = args.dir
    with open(os.path.join(d, "platform.json"), encoding="utf-8") as f:
        info = json.load(f)
    old_cert = _read_cert(os.path.join(d, "db.crt"))
    # FIXED (v4.11.0): AUDIT-P1-40 — reuse the idempotent helper; the raw
    # append here was how the tracked platform.json accumulated six identical
    # dbx records of the then-current db certificate.
    old_entry = _cert_entry(old_cert)
    _revocation_add(info, old_entry)
    # FIXED (v4.12.0): \u00a78 #4 — rotate must publish the dbx *payload*, not only
    # the bookkeeping record.  Without this, a fresh gen-platform + rotate +
    # enroll produced no dbx.auth (see _cert_entry).
    der_path = os.path.join(d, "dbx-%s.der" % old_entry["serial"])
    with open(der_path, "wb") as f:
        f.write(old_cert.public_bytes(serialization.Encoding.DER))

    kek_key = _read_key(os.path.join(d, "KEK.key"))
    new_key = rsa.generate_private_key(public_exponent=65537, key_size=args.bits)
    new_cert = _new_cert("AuroraOS db (rotated %d)" % int(time.time()),
                         "AuroraOS KEK", new_key.public_key(), kek_key,
                         ca=False, eku=True)
    _write_key(os.path.join(d, "db.key"), new_key)
    _write_cert(os.path.join(d, "db.crt"), new_cert)
    info["db"] = {"serial": "%x" % new_cert.serial_number,
                  "sha256": hashlib.sha256(new_cert.public_bytes(
                      serialization.Encoding.DER)).hexdigest()}
    info["rotated_at"] = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
    with open(os.path.join(d, "platform.json"), "w", encoding="utf-8") as f:
        json.dump(info, f, indent=2, sort_keys=True)
        f.write("\n")
    print("rotate: db certificate replaced")
    print("  old serial %x -> new serial %x" % (old_cert.serial_number,
                                                new_cert.serial_number))
    print("  old certificate recorded for dbx; revocation payload: %s"
          % der_path)
    return 0


def cmd_make_esl(args):
    certs = [_read_cert(p) for p in args.cert]
    blob = esl_from_certs(certs)
    out = args.output
    with open(out, "wb") as f:
        f.write(blob)
    print("make-esl: %s (%d certificate(s), %d bytes)" % (out, len(certs), len(blob)))
    return 0


def cmd_enroll(args):
    """Build PK/KEK/db .auth blobs that a Setup-Mode boot can enroll."""
    d = args.dir
    outdir = args.out
    os.makedirs(outdir, exist_ok=True)
    dbx_only = bool(getattr(args, "dbx_only", False))

    # FIXED (v4.11.0): AUDIT-P1-40 — refuse to build an enrolment set from a
    # platform state whose db certificate is also on its own revocation list:
    # the resulting db.auth + dbx.auth pair would install and revoke the same
    # certificate in one firmware update (trust chain self-destructs).
    # An explicit `--dbx-only` run is exempt: it only refreshes the revocation
    # payload (used by the L5 acceptance boot E to test dbx enforcement).
    info_path = os.path.join(d, "platform.json")
    if not dbx_only and os.path.isfile(info_path):
        with open(info_path, encoding="utf-8") as f:
            info_check = json.load(f)
        if _platform_self_revoked(info_check):
            print("enroll: REFUSED - platform.json both enrols and revokes the "
                  "current db certificate (serial %s)."
                  % (info_check.get("db") or {}).get("serial", "?"),
                  file=sys.stderr)
            print("enroll: run `tools/secboot.py rotate` or clean the `revoked` "
                  "list first; enrolling now would self-destruct the trust chain "
                  "(use --dbx-only to refresh just the revocation payload).",
                  file=sys.stderr)
            return 1

    if not dbx_only:
        pk_cert = _read_cert(os.path.join(d, "PK.crt"))
        kek_cert = _read_cert(os.path.join(d, "KEK.crt"))
        db_cert = _read_cert(os.path.join(d, "db.crt"))

        # PK is self-signed by the PK key, KEK is signed by PK, db by KEK — the
        # UEFI rule: a variable update is authorised by the *current* PK (or, for
        # the PK itself, by the new PK).
        plan = [
            ("PK", pk_cert, "PK", [pk_cert]),
            ("KEK", kek_cert, "PK", [kek_cert]),
            ("db", db_cert, "KEK", [db_cert]),
        ]
        for name, cert, signer, certs in plan:
            guid = variable_guid_for(name)
            payload = esl_from_certs(certs)
            if name == "db" and getattr(args, "trust_hash", ""):
                import hashlib
                digest = hashlib.sha256(open(args.trust_hash, "rb").read()).digest()
                payload += esl_from_sha256([digest])
                print("enroll: db also authorises %s by SHA-256 %s"
                      % (args.trust_hash, digest.hex()[:16]))
            if signer == "PK":
                key = _read_key(os.path.join(d, "PK.key"))
                signer_cert = pk_cert
                # One certificate only: the firmware builds the trust chain from
                # the PK/KEK variables it already has, and an over-sized blob is
                # rejected (EFI_INVALID_PARAMETER) rather than ignored.
                chain = [signer_cert]
            else:
                key = _read_key(os.path.join(d, "KEK.key"))
                signer_cert = kek_cert
                chain = [signer_cert]     # see above: one cert, firmware builds the chain
            attrs = (EFI_VAR_NON_VOLATILE | EFI_VAR_BOOTSERVICE_ACCESS |
                     EFI_VAR_RUNTIME_ACCESS | EFI_VAR_TIME_BASED_AUTHENTICATED_WRITE)
            blob, ts = build_auth_var(name, guid, payload, attrs, key, signer_cert,
                                      chain=chain)
            path = os.path.join(outdir, "%s.auth" % name)
            with open(path, "wb") as f:
                f.write(blob)
            print("enroll: %s (%d bytes, signed by %s, %s)" % (path, len(blob),
                                                               signer, ts))

    # dbx: revoke every certificate recorded by `revoke`/`rotate`
    if os.path.isfile(info_path):
        with open(info_path, encoding="utf-8") as f:
            info = json.load(f)
        revoked = info.get("revoked", [])
        if revoked:
            certs = []
            missing = []
            for entry in revoked:
                der = _revocation_payload(d, entry)
                if der is None:
                    missing.append(entry.get("serial", "?"))
                    continue
                certs.append(x509.load_der_x509_certificate(der))
            if missing:
                # FIXED (v4.12.0): \u00a78 #4 — this used to be a silent skip: a
                # revocation entry with no payload produced an *incomplete*
                # dbx.auth, i.e. firmware that still trusts a certificate this
                # platform believes it revoked.  Fail closed instead.
                print("enroll: FAILED - %d revocation record(s) have no usable "
                      "payload: serial %s.  Re-run `revoke --cert ...` for them "
                      "or delete the stale entries; refusing to emit a dbx.auth "
                      "that silently omits a revocation."
                      % (len(missing), ", ".join(missing)), file=sys.stderr)
                return 1
            if certs:
                payload = esl_from_certs(certs)
                kek_key = _read_key(os.path.join(d, "KEK.key"))
                kek_cert = _read_cert(os.path.join(d, "KEK.crt"))
                attrs = (EFI_VAR_NON_VOLATILE | EFI_VAR_BOOTSERVICE_ACCESS |
                         EFI_VAR_RUNTIME_ACCESS | EFI_VAR_TIME_BASED_AUTHENTICATED_WRITE |
                         EFI_VAR_APPEND_WRITE)
                blob, ts = build_auth_var("dbx", variable_guid_for("dbx"),
                                          payload, attrs, kek_key, kek_cert)
                path = os.path.join(outdir, "dbx.auth")
                with open(path, "wb") as f:
                    f.write(blob)
                print("enroll: %s (%d revoked cert(s), signed by KEK, %s)"
                      % (path, len(certs), ts))
    return 0


def cmd_self_test(args):
    """Sign a copy of a real PE image, verify it, then tamper and re-verify."""
    import random
    src = args.input
    data = open(src, "rb").read()
    digest = pe_hash(data)
    spc = spc_indirect_data(digest)
    key = _read_key(os.path.join(args.dir, "db.key"))
    cert = _read_cert(os.path.join(args.dir, "db.crt"))
    signed = attach_signature(data, build_pkcs7(spc, [cert], key, cert))

    ok1, why1, _ = verify_pe(signed, cert)
    print("  [%s] sign + verify original" % ("PASS" if ok1 else "FAIL"), why1)

    tampered = bytearray(signed)
    # flip a byte inside the first section (after the headers)
    pe = PeInfo(signed)
    off = pe.sections(signed)[0][0] + 16
    tampered[off] ^= 0xFF
    ok2, why2, _ = verify_pe(bytes(tampered), cert)
    print("  [%s] tampered image rejected (%s)"
          % ("PASS" if not ok2 else "FAIL", why2))

    ok3, why3, _ = verify_pe(signed, None)
    print("  [%s] verify without a pinned certificate (%s)"
          % ("PASS" if ok3 else "FAIL", why3))
    return 0 if (ok1 and not ok2 and ok3) else 1


def main(argv=None):
    ap = argparse.ArgumentParser(description="AuroraOS Secure Boot toolchain")
    ap.add_argument("--dir", default="tools/keys/sb", help="platform key dir")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("gen-platform")
    p.add_argument("--bits", type=int, default=2048)
    p.set_defaults(func=cmd_gen_platform)

    p = sub.add_parser("sign-pe")
    p.add_argument("input")
    p.add_argument("output")
    p.set_defaults(func=cmd_sign_pe)

    p = sub.add_parser("verify-pe")
    p.add_argument("input")
    p.add_argument("--cert", default="")
    p.add_argument("--openssl", action="store_true")
    p.set_defaults(func=cmd_verify_pe)

    p = sub.add_parser("auth-var")
    p.add_argument("data", help="DER payload (certificate or EFI_SIGNATURE_LIST)")
    p.add_argument("--name", required=True, help="variable name, e.g. db")
    p.add_argument("--guid", default="8be4df61-93ca-11d2-aa0d-00e098032b8c",
                   help="EFI_GLOBAL_VARIABLE by default")
    p.add_argument("--signer", default="PK", choices=["PK", "KEK", "db"])
    p.add_argument("--append", action="store_true")
    p.add_argument("--output", default="")
    p.set_defaults(func=cmd_auth_var)

    p = sub.add_parser("revoke")
    p.add_argument("cert")
    p.set_defaults(func=cmd_revoke)

    p = sub.add_parser("rotate")
    p.add_argument("--bits", type=int, default=2048)
    p.set_defaults(func=cmd_rotate)

    p = sub.add_parser("make-esl")
    p.add_argument("--cert", action="append", required=True)
    p.add_argument("--output", required=True)
    p.set_defaults(func=cmd_make_esl)

    p = sub.add_parser("enroll")
    p.add_argument("--out", required=True, help="directory for PK/KEK/db.auth")
    p.add_argument("--dbx-only", action="store_true",
                   help="only rebuild dbx.auth from the recorded revocation list "
                        "(no PK/KEK/db blob, no self-revocation guard)")
    p.add_argument("--trust-hash", default="",
                   help="also authorise this PE file by its SHA-256 digest "
                        "(adds a hash entry to db)")
    p.set_defaults(func=cmd_enroll)

    p = sub.add_parser("self-test")
    p.add_argument("input", help="a PE image to sign (e.g. build/BOOTX64.EFI)")
    p.set_defaults(func=cmd_self_test)

    args = ap.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
