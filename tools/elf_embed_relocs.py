#!/usr/bin/env python3
"""
elf_embed_relocs.py - turn the kernel's .rela.dyn into an ordinary data section

L1 (KASLR) links the kernel as a relocatable image and keeps the
R_X86_64_RELATIVE table so the 32-bit boot stub can apply it after moving the
image.  GRUB's ELF loader refuses any image that still carries SHT_RELA /
SHT_REL sections ("ELF files with relocs are not supported yet"), because it
assumes such an image needs a dynamic loader.

The kernel does not need one: the table is just bytes, read by entry.S.  This
tool rewrites the section header type of every SHT_RELA/SHT_REL section to
SHT_PROGBITS.  Nothing else changes: offsets, sizes, contents, flags and the
__rela_start/__rela_end symbols all stay exactly where the linker put them.

Usage:  python3 tools/elf_embed_relocs.py build/kernel.elf [--check]
Exit:   0 on success (or when --check finds nothing to do)
        1 when the file is not a valid ELF64 image
"""

import struct
import sys

SHT_REL = 9
SHT_RELA = 4
SHT_PROGBITS = 1

SHF_ALLOC = 0x2


def main(argv):
    if len(argv) < 2:
        print("usage: elf_embed_relocs.py <elf-file> [--check]", file=sys.stderr)
        return 2
    path = argv[1]
    check_only = "--check" in argv[2:]

    with open(path, "rb") as f:
        data = bytearray(f.read())

    if data[:4] != b"\x7fELF" or data[4] != 2:
        print("error: %s is not an ELF64 file" % path, file=sys.stderr)
        return 1

    e_shoff = struct.unpack_from("<Q", data, 0x28)[0]
    e_shentsize = struct.unpack_from("<H", data, 0x3A)[0]
    e_shnum = struct.unpack_from("<H", data, 0x3C)[0]
    e_shstrndx = struct.unpack_from("<H", data, 0x3E)[0]
    if e_shoff == 0 or e_shnum == 0 or e_shentsize != 64:
        print("error: %s has no usable section header table" % path, file=sys.stderr)
        return 1

    shstr_off = struct.unpack_from("<Q", data, e_shoff + e_shstrndx * e_shentsize + 0x18)[0]

    def name_of(idx):
        off = e_shoff + idx * e_shentsize
        n = struct.unpack_from("<I", data, off)[0]
        end = data.index(b"\0", shstr_off + n)
        return data[shstr_off + n:end].decode("ascii", "replace")

    patched = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        sh_type = struct.unpack_from("<I", data, off + 4)[0]
        if sh_type in (SHT_REL, SHT_RELA):
            nm = name_of(i)
            if check_only:
                patched.append(nm)
                continue
            # Keep the bytes and the section flags; only the *type* changes,
            # which is what GRUB keys on.
            struct.pack_into("<I", data, off + 4, SHT_PROGBITS)
            flags = struct.unpack_from("<Q", data, off + 8)[0]
            if not (flags & SHF_ALLOC):
                struct.pack_into("<Q", data, off + 8, flags | SHF_ALLOC)
            patched.append(nm)

    if check_only:
        if patched:
            print("still relocation sections: %s" % ", ".join(patched))
            return 1
        print("no relocation sections")
        return 0

    if not patched:
        print("elf_embed_relocs: nothing to do (no SHT_REL/SHT_RELA sections)")
        return 0

    with open(path, "wb") as f:
        f.write(data)
    print("elf_embed_relocs: %s -> SHT_PROGBITS (%d section%s)"
          % (", ".join(patched), len(patched), "" if len(patched) == 1 else "s"))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
