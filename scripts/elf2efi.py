#!/usr/bin/env python3
"""elf2efi.py - convert the AuroraOS EFI loader ELF image to PE32+/EFI.

Why this script exists (audit F-07)
-----------------------------------
boot/efi_main.c is a standalone UEFI application, but a UEFI application has
to be a PE32+ image, not an ELF file, so a plain `gcc`/`ld` build is not
enough.  The obvious binutils route, `objcopy -O efi-app-x86_64`, is not a
reliable build dependency:

  * several binutils builds do not include the EFI BFD targets at all
    (`objcopy --info` then has no efi-app entry), and a recent binutils
    release regressed the ELF -> PEI conversion;
  * even when the conversion succeeds it does not translate the ELF
    relocations into PE *base relocations* (the `.reloc` section).  A PE32+
    image without a valid `.reloc` cannot be relocated by the UEFI firmware:
    OVMF either refuses to load it or loads it at the preferred base and the
    first absolute address (e.g. a GOT slot) points into nothing.

This script builds the PE32+ headers itself and synthesises `.reloc` from the
ELF relocation sections produced by `ld -shared -Bsymbolic --emit-relocs` /
`.rela.dyn`.  The result is a position-independent EFI application that UEFI
firmware can load at any physical address.

What it expects from the linker
-------------------------------
  * an ELF64 little-endian x86-64 image (ET_EXEC or ET_DYN), linked with
    boot/uefi.lds: allocatable sections start at RVA 0x1000 and every section
    RVA is 4 KiB aligned (PE section alignment);
  * the ELF entry point (ENTRY(efi_main) in the linker script) must fall
    inside an executable section - that becomes the PE AddressOfEntryPoint;
  * absolute relocations must be present (R_X86_64_64, R_X86_64_RELATIVE,
    R_X86_64_GLOB_DAT, R_X86_64_32/32S); they become PE DIR64/HIGHLOW base
    relocation entries.  PC-relative relocations are ignored (they stay
    valid because the converter preserves every section's relative layout).

The script validates its own output (MZ/PE magic, PE32+ optional-header size
and magic, machine, subsystem 10, entry point inside an executable section,
section bounds/alignment, non-empty and structurally valid `.reloc`, base
relocation data directory) and exits non-zero with a diagnostic when anything
is off, so `make uefi` fails loudly instead of producing a PE image that the
firmware cannot load.

Usage:
    python3 scripts/elf2efi.py build/efi_app.elf build/BOOTX64.EFI
"""

import argparse
import struct
import sys

# ===========================================================================
# ELF constants (System V ABI / x86-64 psABI)
# ===========================================================================
ELF_MAGIC = b"\x7fELF"
ELFCLASS64 = 2
ELFDATA2LSB = 1
ET_EXEC = 2
ET_DYN = 3
EM_X86_64 = 62

SHT_PROGBITS = 1
SHT_RELA = 4
SHT_NOBITS = 8

SHF_WRITE = 0x1
SHF_ALLOC = 0x2
SHF_EXECINSTR = 0x4

R_X86_64_64 = 1
R_X86_64_GLOB_DAT = 6
R_X86_64_RELATIVE = 8
R_X86_64_32 = 10
R_X86_64_32S = 11

ELF64_HEADER = struct.Struct("<16sHHIQQQIHHHHHH")
ELF64_SECTION_HEADER = struct.Struct("<IIQQQQIIQQ")
ELF64_RELA = struct.Struct("<QQq")

# ===========================================================================
# PE/COFF constants (Microsoft PE format specification)
# ===========================================================================
PE_MACHINE_AMD64 = 0x8664
PE32PLUS_MAGIC = 0x20B
PE_SUBSYSTEM_EFI_APPLICATION = 10
PE_FILE_EXECUTABLE_IMAGE = 0x0002
PE_FILE_LARGE_ADDRESS_AWARE = 0x0020
PE_FILE_RELOCS_STRIPPED = 0x0001

PE_FILE_ALIGNMENT = 0x200
PE_SECTION_ALIGNMENT = 0x1000
PE_SIZE_OF_OPTIONAL_HEADER = 0xF0
PE_NUMBER_OF_RVA_AND_SIZES = 16
PE_DIR_BASERELOC = 5

PE_REL_BASED_HIGHLOW = 3
PE_REL_BASED_DIR64 = 10

PE_SCN_CNT_CODE = 0x00000020
PE_SCN_CNT_INITIALIZED_DATA = 0x00000040
PE_SCN_CNT_UNINITIALIZED_DATA = 0x00000080
PE_SCN_MEM_DISCARDABLE = 0x02000000
PE_SCN_MEM_EXECUTE = 0x20000000
PE_SCN_MEM_READ = 0x40000000
PE_SCN_MEM_WRITE = 0x80000000

# Image characteristics used for every produced EFI application.
PE_IMAGE_CHARACTERISTICS = PE_FILE_EXECUTABLE_IMAGE | PE_FILE_LARGE_ADDRESS_AWARE

IMAGE_SECTION_TYPES = (SHT_PROGBITS, SHT_NOBITS)


def align_up(value, alignment):
    """Round value up to the next multiple of alignment (power of two)."""
    return (value + alignment - 1) & ~(alignment - 1)


def fail(message):
    """Abort with a diagnostic on stderr; non-zero exit code for make."""
    raise SystemExit("elf2efi: error: " + message)


# ===========================================================================
# ELF input
# ===========================================================================
def read_elf(path):
    """Parse the ELF64 headers/section table.  Returns a dict."""
    try:
        with open(path, "rb") as handle:
            data = handle.read()
    except OSError as exc:
        fail("cannot read %s: %s" % (path, exc))

    if len(data) < ELF64_HEADER.size or data[:4] != ELF_MAGIC:
        fail("%s is not an ELF file" % path)
    if data[4] != ELFCLASS64:
        fail("%s is not an ELF64 image" % path)
    if data[5] != ELFDATA2LSB:
        fail("%s is not a little-endian ELF image" % path)

    (_, e_type, e_machine, _, e_entry, _, e_shoff, _,
     _, _, _, e_shentsize, e_shnum, e_shstrndx) = ELF64_HEADER.unpack_from(data, 0)

    if e_machine != EM_X86_64:
        fail("%s is not an x86-64 ELF image (e_machine=%d)" % (path, e_machine))
    if e_type not in (ET_EXEC, ET_DYN):
        fail("%s is not a linked ELF image (e_type=%d)" % (path, e_type))
    if e_shoff == 0 or e_shnum == 0:
        fail("%s has no section table" % path)
    if e_shentsize != ELF64_SECTION_HEADER.size:
        fail("%s has an unexpected section-header size (%d)" % (path, e_shentsize))
    if e_shoff + e_shnum * e_shentsize > len(data):
        fail("%s has a truncated section table" % path)
    if e_shstrndx >= e_shnum:
        fail("%s has an invalid shstrndx (%d)" % (path, e_shstrndx))

    sections = []
    for index in range(e_shnum):
        (name_off, sec_type, sec_flags, sec_addr, sec_offset, sec_size,
         sec_link, sec_info, sec_align, sec_entsize) = ELF64_SECTION_HEADER.unpack_from(
            data, e_shoff + index * e_shentsize)
        sections.append({
            "index": index,
            "name_off": name_off,
            "type": sec_type,
            "flags": sec_flags,
            "addr": sec_addr,
            "offset": sec_offset,
            "size": sec_size,
            "link": sec_link,
            "info": sec_info,
            "align": sec_align,
            "entsize": sec_entsize,
            "name": "",
        })

    shstr = sections[e_shstrndx]
    if shstr["offset"] + shstr["size"] > len(data):
        fail("%s has a truncated section-name string table" % path)
    names = data[shstr["offset"]:shstr["offset"] + shstr["size"]]
    for sec in sections:
        end = names.find(b"\0", sec["name_off"])
        if sec["name_off"] == 0 or end < 0:
            sec["name"] = ""
        else:
            sec["name"] = names[sec["name_off"]:end].decode("ascii", "replace")

    return {"data": data, "entry": e_entry, "type": e_type, "sections": sections}


def image_sections(elf):
    """Return the allocatable PROGBITS/NOBITS sections, sorted by address.

    Dynamic-linker bookkeeping (.dynamic/.dynsym/.dynstr/.hash/.rela.dyn/...)
    is deliberately not emitted into the PE image: there is no dynamic loader
    inside UEFI, and the converter has already consumed the relocations.
    """
    included = []
    for sec in elf["sections"]:
        if sec["type"] not in IMAGE_SECTION_TYPES:
            continue
        if not (sec["flags"] & SHF_ALLOC):
            continue
        if sec["size"] == 0:
            continue
        if sec["type"] == SHT_PROGBITS:
            end = sec["offset"] + sec["size"]
            if end > len(elf["data"]):
                fail("section %s has a truncated contents range" % sec["name"])
        included.append(sec)

    if not included:
        fail("the ELF image has no loadable sections")

    included.sort(key=lambda sec: sec["addr"])

    previous = None
    for sec in included:
        if sec["addr"] % PE_SECTION_ALIGNMENT != 0:
            fail("section %s starts at RVA 0x%x, which is not %d-byte aligned; "
                 "fix the alignment in boot/uefi.lds"
                 % (sec["name"], sec["addr"], PE_SECTION_ALIGNMENT))
        if previous is not None:
            previous_end = previous["addr"] + previous["size"]
            if sec["addr"] < previous_end:
                fail("sections %s and %s overlap in the ELF image"
                     % (previous["name"], sec["name"]))
        previous = sec

    return included


# ===========================================================================
# Base relocations
# ===========================================================================
def _rva_inside(sections, rva, size):
    for sec in sections:
        if sec["addr"] <= rva and rva + size <= sec["addr"] + sec["size"]:
            return True
    return False


def collect_relocations(elf, sections):
    """Translate ELF absolute relocations into (RVA, PE reloc type) entries.

    Both relocation forms `ld` can emit are handled:

      * `.rela.dyn` (sh_info == 0) stores absolute virtual addresses in
        r_offset — for a *linked* image.
      * `.rela.<section>` (sh_info points at the relocated section) also
        stores r_offset as a virtual address once the image is linked
        (ET_EXEC/ET_DYN).  Only in a relocatable object (ET_REL) is
        r_offset section-relative.

    This target links with `ld -shared`, i.e. ET_DYN, so r_offset is
    already the VA and must NOT have the target section's base added on
    top.  Doing so produced RVA = .data.addr + r_offset = 0x4000 + 0x4000
    and made the converter reject its own input ("absolute relocation at
    RVA 0x8000 does not fall inside an emitted section").
    """
    relocations = set()
    linked_image = elf["type"] in (ET_EXEC, ET_DYN)

    for sec in elf["sections"]:
        if sec["type"] != SHT_RELA:
            continue
        if sec["entsize"] not in (0, ELF64_RELA.size):
            fail("relocation section %s has an unexpected entry size (%d)"
                 % (sec["name"], sec["entsize"]))
        if sec["offset"] + sec["size"] > len(elf["data"]):
            fail("relocation section %s is truncated" % sec["name"])

        target = None
        if sec["info"] != 0:
            if sec["info"] >= len(elf["sections"]):
                fail("relocation section %s has an invalid sh_info (%d)"
                     % (sec["name"], sec["info"]))
            target = elf["sections"][sec["info"]]

        count = sec["size"] // ELF64_RELA.size
        for index in range(count):
            r_offset, r_info, _ = ELF64_RELA.unpack_from(
                elf["data"], sec["offset"] + index * ELF64_RELA.size)
            r_type = r_info & 0xFFFFFFFF
            # See docstring: section-relative only for unlinked objects.
            if target is not None and not linked_image:
                rva = target["addr"] + r_offset
            else:
                rva = r_offset

            if r_type in (R_X86_64_64, R_X86_64_RELATIVE, R_X86_64_GLOB_DAT):
                pe_type, width = PE_REL_BASED_DIR64, 8
            elif r_type in (R_X86_64_32, R_X86_64_32S):
                pe_type, width = PE_REL_BASED_HIGHLOW, 4
            else:
                # PC-relative: resolved at link time, stays valid because the
                # converter does not change the relative layout of sections.
                continue

            if not _rva_inside(sections, rva, width):
                fail("absolute relocation (ELF type %d) at RVA 0x%x does not "
                     "fall inside an emitted section; check boot/uefi.lds and "
                     "the link flags" % (r_type, rva))
            relocations.add((rva, pe_type))

    if not relocations:
        fail("no absolute relocations found: the resulting PE would have an "
             "empty .reloc section and the firmware could not relocate it")

    return sorted(relocations)


def build_reloc_section(relocations):
    """Serialise base relocations as PE IMAGE_BASE_RELOCATION blocks."""
    pages = {}
    for rva, pe_type in relocations:
        page = rva & ~(PE_SECTION_ALIGNMENT - 1)
        pages.setdefault(page, []).append((pe_type, rva & (PE_SECTION_ALIGNMENT - 1)))

    blob = bytearray()
    for page in sorted(pages):
        entries = sorted(set(pages[page]))
        if len(entries) * 2 + 8 > PE_SECTION_ALIGNMENT:
            fail("too many base relocations on page 0x%x" % page)
        block = bytearray()
        for pe_type, offset in entries:
            block += struct.pack("<H", (pe_type << 12) | offset)
        blob += struct.pack("<II", page, 8 + len(block)) + block
    return bytes(blob)


# ===========================================================================
# PE image construction
# ===========================================================================
def _pe_section_name(elf_section, used_names):
    """Pick a <= 8 character PE section name and keep names unique.

    Well-known short ELF section names already fit the PE 8-byte name field
    and make the output easier to inspect; longer/unknown names fall back to
    a name derived from the section characteristics.
    """
    candidate = elf_section["name"]
    if (not candidate.startswith(".") or len(candidate) > 8 or
            not candidate[1:].replace(".", "").replace("_", "").isalnum()):
        if elf_section["flags"] & SHF_EXECINSTR:
            candidate = ".text"
        elif elf_section["type"] == SHT_NOBITS:
            candidate = ".bss"
        elif elf_section["flags"] & SHF_WRITE:
            candidate = ".data"
        else:
            candidate = ".rdata"

    name = candidate
    suffix = 0
    while name in used_names:
        suffix += 1
        name = "%s%d" % (candidate[:6], suffix)
    used_names.add(name)
    return name


def _section_characteristics(elf_section):
    if elf_section["flags"] & SHF_EXECINSTR:
        return PE_SCN_CNT_CODE | PE_SCN_MEM_EXECUTE | PE_SCN_MEM_READ
    if elf_section["type"] == SHT_NOBITS:
        return (PE_SCN_CNT_UNINITIALIZED_DATA | PE_SCN_MEM_READ |
                PE_SCN_MEM_WRITE)
    if elf_section["flags"] & SHF_WRITE:
        return (PE_SCN_CNT_INITIALIZED_DATA | PE_SCN_MEM_READ |
                PE_SCN_MEM_WRITE)
    return PE_SCN_CNT_INITIALIZED_DATA | PE_SCN_MEM_READ


def build_pe(elf):
    """Build the complete PE32+ image from a parsed ELF image."""
    sections = image_sections(elf)
    relocations = collect_relocations(elf, sections)
    reloc_data = build_reloc_section(relocations)

    # --- entry point must be inside an executable section -------------------
    entry = elf["entry"]
    code_sections = [sec for sec in sections if sec["flags"] & SHF_EXECINSTR]
    entry_section = None
    for sec in code_sections:
        if sec["addr"] <= entry < sec["addr"] + sec["size"]:
            entry_section = sec
            break
    if entry_section is None:
        fail("ELF entry point 0x%x is not inside any executable section; is "
             "ENTRY(efi_main) set in boot/uefi.lds?" % entry)
    if not (entry_section["flags"] & SHF_ALLOC):
        fail("entry section is not loadable")

    last_section_end = max(sec["addr"] + sec["size"] for sec in sections)
    reloc_rva = align_up(last_section_end, PE_SECTION_ALIGNMENT)

    # --- section table ------------------------------------------------------
    used_names = set()
    pe_sections = []
    for sec in sections:
        if sec["type"] == SHT_PROGBITS:
            raw_size = align_up(sec["size"], PE_FILE_ALIGNMENT)
            contents = elf["data"][sec["offset"]:sec["offset"] + sec["size"]]
        else:
            raw_size = 0
            contents = b""
        pe_sections.append({
            "name": _pe_section_name(sec, used_names),
            "rva": sec["addr"],
            "virtual_size": sec["size"],
            "raw_size": raw_size,
            "raw_offset": sec["addr"] if raw_size else 0,
            "characteristics": _section_characteristics(sec),
            "contents": contents,
        })

    pe_sections.append({
        "name": ".reloc",
        "rva": reloc_rva,
        "virtual_size": len(reloc_data),
        "raw_size": align_up(len(reloc_data), PE_FILE_ALIGNMENT),
        "raw_offset": reloc_rva,
        "characteristics": (PE_SCN_CNT_INITIALIZED_DATA |
                            PE_SCN_MEM_DISCARDABLE | PE_SCN_MEM_READ),
        "contents": reloc_data,
    })

    # --- headers ------------------------------------------------------------
    headers_end = 0x80 + 4 + 20 + PE_SIZE_OF_OPTIONAL_HEADER + 40 * len(pe_sections)
    size_of_headers = align_up(headers_end, PE_SECTION_ALIGNMENT)
    if size_of_headers > PE_SECTION_ALIGNMENT:
        fail("PE headers need 0x%x bytes, more than the first section RVA "
             "(0x%x)" % (size_of_headers, PE_SECTION_ALIGNMENT))
    if pe_sections[0]["rva"] < size_of_headers:
        fail("first section RVA 0x%x overlaps the PE headers (0x%x bytes)"
             % (pe_sections[0]["rva"], size_of_headers))

    size_of_image = align_up(reloc_rva + pe_sections[-1]["raw_size"],
                             PE_SECTION_ALIGNMENT)

    size_of_code = sum(align_up(sec["raw_size"], PE_FILE_ALIGNMENT)
                       for sec in pe_sections if sec["characteristics"] & PE_SCN_CNT_CODE)
    size_of_init = sum(align_up(sec["raw_size"], PE_FILE_ALIGNMENT)
                       for sec in pe_sections
                       if sec["characteristics"] & PE_SCN_CNT_INITIALIZED_DATA)
    size_of_uninit = sum(align_up(sec["virtual_size"], PE_FILE_ALIGNMENT)
                         for sec in pe_sections
                         if sec["characteristics"] & PE_SCN_CNT_UNINITIALIZED_DATA)

    image = bytearray(size_of_image)

    # DOS header + PE signature.
    struct.pack_into("<H", image, 0x00, 0x5A4D)              # "MZ"
    struct.pack_into("<I", image, 0x3C, 0x80)                # e_lfanew
    image[0x80:0x84] = b"PE\0\0"

    # COFF file header.
    struct.pack_into("<HHIIIHH", image, 0x84,
                     PE_MACHINE_AMD64,
                     len(pe_sections),
                     0,                                   # TimeDateStamp (reproducible)
                     0,                                   # PointerToSymbolTable
                     0,                                   # NumberOfSymbols
                     PE_SIZE_OF_OPTIONAL_HEADER,
                     PE_IMAGE_CHARACTERISTICS)

    # PE32+ optional header.
    optional_off = 0x84 + 20
    struct.pack_into(
        "<HBBIIIIIQIIHHHHHHIIIIHHQQQQII", image, optional_off,
        PE32PLUS_MAGIC,
        0, 0,                                             # linker version
        size_of_code, size_of_init, size_of_uninit,
        entry,                                            # AddressOfEntryPoint
        pe_sections[0]["rva"],                            # BaseOfCode
        0,                                                # ImageBase (relocatable)
        PE_SECTION_ALIGNMENT,
        PE_FILE_ALIGNMENT,
        0, 0, 0, 0, 0, 0,                                 # OS/image/subsystem versions
        0,                                                # Win32VersionValue
        size_of_image,
        size_of_headers,
        0,                                                # CheckSum
        PE_SUBSYSTEM_EFI_APPLICATION,
        0,                                                # DllCharacteristics
        0x100000, 0x1000,                                 # stack reserve/commit
        0x100000, 0x1000,                                 # heap reserve/commit
        0,                                                # LoaderFlags
        PE_NUMBER_OF_RVA_AND_SIZES)

    # Data directories: only the base-relocation directory is meaningful.  The
    # UEFI image loader uses it to decide whether the image is relocatable.
    data_dirs_off = optional_off + 112
    struct.pack_into("<II", image, data_dirs_off + PE_DIR_BASERELOC * 8,
                     reloc_rva, len(reloc_data))

    # Section table.
    section_table_off = optional_off + PE_SIZE_OF_OPTIONAL_HEADER
    for index, sec in enumerate(pe_sections):
        struct.pack_into("<8sIIIIIIHHI", image, section_table_off + index * 40,
                         sec["name"].encode("ascii").ljust(8, b"\0")[:8],
                         sec["virtual_size"],
                         sec["rva"],
                         sec["raw_size"],
                         sec["raw_offset"],
                         0,                                # PointerToRelocations
                         0,                                # PointerToLinenumbers
                         0,                                # NumberOfRelocations
                         0,                                # NumberOfLinenumbers
                         sec["characteristics"])

    # Section contents (file offset == RVA because SizeOfHeaders == 0x1000).
    for sec in pe_sections:
        if not sec["raw_size"]:
            continue
        end = sec["raw_offset"] + len(sec["contents"])
        if end > len(image):
            fail("section %s does not fit into SizeOfImage" % sec["name"])
        image[sec["raw_offset"]:end] = sec["contents"]

    validate_pe(image)
    return bytes(image), relocations


# ===========================================================================
# Output validation
# ===========================================================================
def validate_pe(blob):
    """Re-parse and sanity-check the produced PE32+ image.

    This is the "fail loudly" gate requested by the F-07 task: `make uefi`
    must not claim success for an image that firmware cannot load.
    """
    if len(blob) < 0x200 or blob[:2] != b"MZ":
        fail("produced image has no MZ header")
    pe_off = struct.unpack_from("<I", blob, 0x3C)[0]
    if pe_off + 4 + 20 + PE_SIZE_OF_OPTIONAL_HEADER > len(blob):
        fail("produced image has a truncated PE header")
    if blob[pe_off:pe_off + 4] != b"PE\0\0":
        fail("produced image has no PE signature")

    coff_off = pe_off + 4
    (machine, number_of_sections, _, _, _, optional_size,
     characteristics) = struct.unpack_from("<HHIIIHH", blob, coff_off)
    if machine != PE_MACHINE_AMD64:
        fail("produced image has machine 0x%x, expected x86-64 (0x8664)" % machine)
    if optional_size != PE_SIZE_OF_OPTIONAL_HEADER:
        fail("produced image has optional-header size 0x%x, expected 0x%x"
             % (optional_size, PE_SIZE_OF_OPTIONAL_HEADER))
    if characteristics & PE_FILE_RELOCS_STRIPPED:
        fail("produced image is marked as relocations-stripped")

    optional_off = coff_off + 20
    magic = struct.unpack_from("<H", blob, optional_off)[0]
    if magic != PE32PLUS_MAGIC:
        fail("produced image is not PE32+ (optional magic 0x%x)" % magic)

    entry = struct.unpack_from("<I", blob, optional_off + 16)[0]
    section_alignment = struct.unpack_from("<I", blob, optional_off + 32)[0]
    file_alignment = struct.unpack_from("<I", blob, optional_off + 36)[0]
    size_of_image = struct.unpack_from("<I", blob, optional_off + 56)[0]
    size_of_headers = struct.unpack_from("<I", blob, optional_off + 60)[0]
    subsystem = struct.unpack_from("<H", blob, optional_off + 68)[0]
    number_of_dirs = struct.unpack_from("<I", blob, optional_off + 108)[0]

    if section_alignment != PE_SECTION_ALIGNMENT:
        fail("produced image has SectionAlignment 0x%x" % section_alignment)
    if file_alignment != PE_FILE_ALIGNMENT:
        fail("produced image has FileAlignment 0x%x" % file_alignment)
    if size_of_headers != PE_SECTION_ALIGNMENT:
        fail("produced image has SizeOfHeaders 0x%x" % size_of_headers)
    if subsystem != PE_SUBSYSTEM_EFI_APPLICATION:
        fail("produced image has subsystem %d, expected EFI application (10)"
             % subsystem)
    if number_of_dirs != PE_NUMBER_OF_RVA_AND_SIZES:
        fail("produced image has an unexpected data-directory count (%d)"
             % number_of_dirs)

    # Sections.
    section_table_off = optional_off + PE_SIZE_OF_OPTIONAL_HEADER
    if section_table_off + number_of_sections * 40 > len(blob):
        fail("produced image has a truncated section table")
    parsed = []
    for index in range(number_of_sections):
        (name, virtual_size, rva, raw_size, raw_offset, _, _, _, _,
         sec_characteristics) = struct.unpack_from(
            "<8sIIIIIIHHI", blob, section_table_off + index * 40)
        name_text = name.rstrip(b"\0").decode("ascii", "replace")
        if rva % PE_SECTION_ALIGNMENT != 0:
            fail("section %s is not SectionAlignment-aligned" % name_text)
        if raw_size and raw_offset % PE_FILE_ALIGNMENT != 0:
            fail("section %s raw offset is not FileAlignment-aligned" % name_text)
        if rva + max(virtual_size, raw_size) > size_of_image:
            fail("section %s extends past SizeOfImage" % name_text)
        if raw_size and raw_offset + raw_size > len(blob):
            fail("section %s raw data extends past the file end" % name_text)
        parsed.append({
            "name": name_text,
            "rva": rva,
            "virtual_size": virtual_size,
            "raw_size": raw_size,
            "raw_offset": raw_offset,
            "characteristics": sec_characteristics,
        })

    for previous, current in zip(parsed, parsed[1:]):
        if current["rva"] < previous["rva"]:
            fail("produced image sections are not sorted by RVA")

    # Entry point must live in an executable section.
    for sec in parsed:
        if if_executable(sec) and sec["rva"] <= entry < sec["rva"] + max(
                sec["virtual_size"], sec["raw_size"]):
            break
    else:
        fail("produced image entry point 0x%x is not inside an executable "
             "section" % entry)

    # Base relocation directory must exist and point at a non-empty .reloc.
    reloc_dir_rva, reloc_dir_size = struct.unpack_from(
        "<II", blob, optional_off + 112 + PE_DIR_BASERELOC * 8)
    if reloc_dir_rva == 0 or reloc_dir_size == 0:
        fail("produced image has no base-relocation directory; firmware "
             "would treat it as non-relocatable")
    reloc_section = None
    for sec in parsed:
        if sec["rva"] == reloc_dir_rva:
            reloc_section = sec
            break
    if reloc_section is None:
        fail("base-relocation directory RVA 0x%x does not match any section"
             % reloc_dir_rva)
    if reloc_section["raw_size"] != align_up(reloc_dir_size, PE_FILE_ALIGNMENT):
        fail("base-relocation directory size 0x%x does not match .reloc "
             "section size 0x%x" % (reloc_dir_size, reloc_section["raw_size"]))

    # Parse the relocation blocks and count entries.
    reloc_raw_offset = reloc_section["raw_offset"]
    if not reloc_raw_offset:
        fail("cannot locate the .reloc raw data")

    position = reloc_raw_offset
    reloc_end = position + reloc_dir_size
    entry_count = 0
    while position < reloc_end:
        if position + 8 > reloc_end:
            fail("truncated base-relocation block header")
        page_rva, block_size = struct.unpack_from("<II", blob, position)
        if block_size < 8 or position + block_size > reloc_end:
            fail("malformed base-relocation block (page 0x%x, size %d)"
                 % (page_rva, block_size))
        if (block_size - 8) % 2 != 0:
            fail("malformed base-relocation block entry count")
        if page_rva % PE_SECTION_ALIGNMENT != 0:
            fail("base-relocation page RVA 0x%x is not page-aligned" % page_rva)
        for offset_index in range((block_size - 8) // 2):
            (entry_value,) = struct.unpack_from(
                "<H", blob, position + 8 + offset_index * 2)
            reloc_type = entry_value >> 12
            if reloc_type not in (PE_REL_BASED_HIGHLOW, PE_REL_BASED_DIR64):
                fail("unsupported base-relocation type %d" % reloc_type)
        entry_count += (block_size - 8) // 2
        position += block_size
    if entry_count == 0:
        fail("the .reloc section contains no relocation entries")

    return {
        "entry": entry,
        "size_of_image": size_of_image,
        "sections": number_of_sections,
        "relocations": entry_count,
    }


def if_executable(pe_section):
    """True if a produced PE section is executable."""
    return bool(pe_section["characteristics"] & PE_SCN_MEM_EXECUTE)


# ===========================================================================
# main
# ===========================================================================
def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Convert an AuroraOS EFI-loader ELF image into a "
                    "relocatable PE32+ EFI application.")
    parser.add_argument("input", help="ELF64 x86-64 image linked with boot/uefi.lds")
    parser.add_argument("output", help="PE32+ EFI application to write")
    args = parser.parse_args(argv)

    elf = read_elf(args.input)
    blob, relocations = build_pe(elf)
    info = validate_pe(blob)

    try:
        with open(args.output, "wb") as handle:
            handle.write(blob)
    except OSError as exc:
        fail("cannot write %s: %s" % (args.output, exc))

    print("elf2efi: wrote %s (%d bytes)" % (args.output, len(blob)))
    print("  format      : PE32+ / EFI application (machine=AMD64, subsystem=10)")
    print("  entry RVA   : 0x%x" % info["entry"])
    print("  size of image: 0x%x" % info["size_of_image"])
    print("  sections    : %d" % info["sections"])
    print("  base relocs : %d" % info["relocations"])
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except struct.error as exc:
        fail("truncated or malformed input: %s" % exc)
