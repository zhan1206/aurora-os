#!/usr/bin/env python3
"""
asn1_der.py - minimal ASN.1 DER encoder/decoder for the Secure Boot toolchain

Why a hand-written DER codec: the Secure Boot chain needs structures that
general-purpose crypto libraries do not expose (SpcIndirectDataContent,
SpcPeImageData, the exact SET-OF attributes of an Authenticode SignerInfo, and
EFI_VARIABLE_AUTHENTICATION_2 blobs).  Only encoding *and* a small amount of
decoding are needed, so a focused implementation is clearer - and auditable -
than pulling in a full ASN.1 framework.

Everything here is DER (definite length, minimal encoding), which is what both
Authenticode and UEFI signature databases require.
"""

# ---------------------------------------------------------------------------
# tags
# ---------------------------------------------------------------------------
TAG_BOOLEAN = 0x01
TAG_INTEGER = 0x02
TAG_BIT_STRING = 0x03
TAG_OCTET_STRING = 0x04
TAG_NULL = 0x05
TAG_OID = 0x06
TAG_UTF8_STRING = 0x0C
TAG_SEQUENCE = 0x30
TAG_SET = 0x31
TAG_UTCTIME = 0x17
TAG_GENERALIZEDTIME = 0x18

TAG_CTX_0 = 0xA0          # [0] constructed
TAG_CTX_1 = 0xA1          # [1] constructed
TAG_CTX_2 = 0xA2          # [2] constructed


# ---------------------------------------------------------------------------
# encoding
# ---------------------------------------------------------------------------

def _len(n):
    if n < 0x80:
        return bytes([n])
    body = n.to_bytes((n.bit_length() + 7) // 8, "big")
    return bytes([0x80 | len(body)]) + body


def tlv(tag, content):
    """Encode one tag-length-value triple."""
    return bytes([tag]) + _len(len(content)) + content


def integer(value):
    if value == 0:
        body = b"\x00"
    else:
        body = value.to_bytes((value.bit_length() + 8) // 8, "big")
    return tlv(TAG_INTEGER, body)


def octet_string(data):
    return tlv(TAG_OCTET_STRING, data)


def bit_string(data, unused_bits=0):
    return tlv(TAG_BIT_STRING, bytes([unused_bits]) + data)


def null():
    return tlv(TAG_NULL, b"")


def boolean(value):
    return tlv(TAG_BOOLEAN, b"\xff" if value else b"\x00")


def utf8_string(text):
    return tlv(TAG_UTF8_STRING, text.encode("utf-8"))


def utc_time(text):
    """text must be 'YYMMDDHHMMSSZ'."""
    return tlv(TAG_UTCTIME, text.encode("ascii"))


def sequence(*items):
    return tlv(TAG_SEQUENCE, b"".join(items))


def set_of(*items):
    """DER requires the members of a SET OF to be sorted by their encoding."""
    return tlv(TAG_SET, b"".join(sorted(items)))


def explicit(tag_number, inner):
    return tlv(0xA0 + tag_number, inner)


def implicit(tag_number, constructed, content, cls=0x80):
    """Context-specific primitive/constructed tag without the outer TLV body."""
    return tlv(cls | (0x20 if constructed else 0) | tag_number, content)


def oid(dotted):
    """Encode an OBJECT IDENTIFIER from its dotted form."""
    parts = [int(p) for p in dotted.split(".")]
    if len(parts) < 2:
        raise ValueError("OID needs at least two arcs")
    body = bytearray([parts[0] * 40 + parts[1]])
    for value in parts[2:]:
        chunk = [value & 0x7F]
        value >>= 7
        while value:
            chunk.append(0x80 | (value & 0x7F))
            value >>= 7
        body.extend(reversed(chunk))
    return tlv(TAG_OID, bytes(body))


# ---------------------------------------------------------------------------
# decoding (just enough to walk a structure)
# ---------------------------------------------------------------------------

class Node:
    __slots__ = ("tag", "content", "raw", "children")

    def __init__(self, tag, content, raw):
        self.tag = tag
        self.content = content
        self.raw = raw
        self.children = None

    def parse_children(self):
        self.children = parse_all(self.content)
        return self.children

    def as_int(self):
        return int.from_bytes(self.content, "big")

    def as_oid(self):
        if not self.content:
            return ""
        first = self.content[0]
        arcs = [first // 40, first % 40]
        value = 0
        for byte in self.content[1:]:
            value = (value << 7) | (byte & 0x7F)
            if not byte & 0x80:
                arcs.append(value)
                value = 0
        return ".".join(str(a) for a in arcs)

    def __repr__(self):
        return "<Node tag=0x%02x len=%d>" % (self.tag, len(self.content))


def parse_one(data, offset=0):
    if offset + 2 > len(data):
        raise ValueError("truncated DER")
    tag = data[offset]
    length = data[offset + 1]
    pos = offset + 2
    if length & 0x80:
        count = length & 0x7F
        if count == 0 or pos + count > len(data):
            raise ValueError("bad DER length")
        length = int.from_bytes(data[pos:pos + count], "big")
        pos += count
    end = pos + length
    if end > len(data):
        raise ValueError("DER value overruns the buffer")
    return Node(tag, data[pos:end], data[offset:end]), end


def parse_all(data):
    nodes = []
    offset = 0
    while offset < len(data):
        node, offset = parse_one(data, offset)
        nodes.append(node)
    return nodes


def parse(data):
    node, end = parse_one(data, 0)
    if end != len(data):
        raise ValueError("trailing bytes after the top-level DER object")
    return node
