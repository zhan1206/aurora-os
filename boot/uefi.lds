/*
 * uefi.lds - Linker script for the AuroraOS UEFI application (F-07)
 *
 * The UEFI firmware loads a PE32+ image, so build/efi_main.o is first linked
 * as a position-independent ELF image with this script and then converted to
 * PE32+ by scripts/elf2efi.py.
 *
 * Layout contract with scripts/elf2efi.py:
 *   - allocatable sections are placed starting at RVA 0x1000 and every
 *     section starts on a 4 KiB boundary (PE SectionAlignment);
 *   - the first 0x1000 bytes are reserved for the PE headers the converter
 *     emits (SizeOfHeaders == 0x1000);
 *   - entries are position-independent (-fpic), so the loader may place the
 *     image anywhere; every absolute relocation the linker records is turned
 *     into a PE base relocation by the converter;
 *   - ENTRY(efi_main) becomes the PE AddressOfEntryPoint.
 *
 * If a section that scripts/elf2efi.py does not know about is emitted at a
 * non-page-aligned address, `make uefi` fails loudly instead of shipping a
 * PE image the firmware could not load.
 */
OUTPUT_FORMAT("elf64-x86-64")
OUTPUT_ARCH(i386:x86-64)
ENTRY(efi_main)

SECTIONS
{
    /* PE headers (converter-generated) live below this address. */
    . = 0x1000;

    .text : {
        *(.text)
        *(.text.*)
    }

    . = ALIGN(0x1000);
    .rodata : {
        *(.rodata)
        *(.rodata.*)
        *(.srodata)
        *(.srodata.*)
    }

    . = ALIGN(0x1000);
    .data : {
        *(.data)
        *(.data.*)
        *(.data.rel.ro)
        *(.data.rel.ro.*)
        *(.sdata)
        *(.sdata.*)
    }

    . = ALIGN(0x1000);
    .got : {
        *(.got)
        *(.got.plt)
        *(.igot)
        *(.igot.plt)
    }

    . = ALIGN(0x1000);
    .bss : {
        *(.bss)
        *(.bss.*)
        *(COMMON)
    }

    /*
     * Not part of the PE image.  .dynamic/.dynsym/.dynstr/.hash/.rela.dyn
     * stay in the ELF file because scripts/elf2efi.py reads the relocations
     * from them; they are simply not copied into the PE image.  Debugging
     * notes and unwind tables are not needed in firmware.
     */
    /DISCARD/ : {
        *(.comment)
        *(.note)
        *(.note.*)
        *(.eh_frame)
        *(.eh_frame_hdr)
    }
}
