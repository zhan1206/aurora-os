/*
 * arch/riscv64/linker.ld - RISC-V 64-bit kernel linker script
 *
 * Entry point: _start (in boot.S)
 * Load address: 0x80200000 (typical OpenSBI/bbl load address)
 * Memory layout: supports QEMU virt machine with 128MB+ RAM
 */
ENTRY(_start)

SECTIONS
{
    . = 0x80200000;

    .text : {
        KEEP(*(.text.boot))
        *(.text .text.*)
    }

    . = ALIGN(4096);
    .rodata : {
        __rodata_start = .;
        *(.rodata .rodata.*)
        __rodata_end = .;
    }

    . = ALIGN(4096);
    .data : {
        /*
         * FIXED (v4.6.0): RPT-§13.1 — the RISC-V psABI reserves gp as the
         * anchor of the "small data" area; boot.S now loads it from
         * __global_pointer$.  .sdata is placed first and the anchor is
         * defined 0x800 bytes into the data region so the ±2 KiB
         * gp-relative window covers it.
         */
        *(.sdata .sdata.*)
        . = ALIGN(16);
        __global_pointer$ = . + 0x800;
        *(.data .data.*)
    }

    . = ALIGN(16);
    .bss : {
        _bss_start = .;
        *(.bss .bss.*)
        *(.sbss .sbss.*)
        *(COMMON)
        _bss_end = .;
    }

    . = ALIGN(16);
    . = . + 0x8000;  /* 32KB stack */
    _stack_top = .;

    /DISCARD/ : {
        *(.note.GNU-stack)
        *(.note.gnu.property)
        *(.comment)
    }
}