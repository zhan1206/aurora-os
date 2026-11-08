/*
 * linker.ld - AuroraOS kernel linker script (PIE / KASLR capable)
 *
 * L1 (2026-11): the kernel is now linked as a position-independent
 * executable (ET_DYN, `ld -pie`).  Every absolute address that the compiler
 * leaves in .data/.rodata (string tables, ops structures, function pointer
 * tables) is emitted as an R_X86_64_RELATIVE entry in .rela.dyn, which the
 * boot stub processes before the first C function runs (see kernel/entry.S).
 *
 * The link-time address stays at 16 MiB: GRUB/UEFI still load the image
 * there, and the 32-bit entry stub copies it to a randomized 2 MiB-aligned
 * physical base and applies .rela.dyn.  `kaslr_offset` records the actual
 * slide and is printed in the boot log.
 */
ENTRY(start)

SECTIONS
{
    /*
     * FIXED (v4.7.0): the kernel used to be linked at 1 MiB, which puts the
     * image (≈7.6 MiB) across 0x800000-0x900000 — the range OVMF reserves
     * as ACPI NVS.  GRUB happens to survive because it writes memory
     * directly, but a spec-compliant UEFI loader that reserves each PT_LOAD
     * range with AllocatePages(EfiLoaderData, AllocateAddress) can never
     * obtain that memory (EFI_NOT_FOUND), so `make uefi` could not boot on
     * real firmware.  16 MiB sits above the firmware's low NVS block and is
     * still inside the kernel's own 0-1 GiB identity map; the buddy
     * allocator derives its first free page from __kernel_end, so the extra
     * reserved window is handled automatically.
     */
    . = 0x2000000;
    __kernel_start = .;

    .text : {
        KEEP(*(.multiboot))
        *(.text .text.*)
    }

    . = ALIGN(4096);
    .rodata : {
        __rodata_start = .;
        *(.rodata .rodata.*)
        /*
         * FIXED (v4.6.0): RPT-§8.4 (Low) — .eh_frame used to be an orphan
         * section whose placement was left to the linker's heuristic (it
         * landed after .text, merged into whichever output section came
         * next).  The kernel does not unwind through it, but an orphan
         * section silently changes the image layout whenever the compiler
         * flags change, which makes boot-time sizing and W^X work
         * unpredictable.  Pin it into .rodata (read-only data, no
         * execution) and export bounds for future unwinder use.
         */
        . = ALIGN(8);
        __eh_frame_start = .;
        KEEP(*(.eh_frame))
        KEEP(*(.eh_frame.*))
        __eh_frame_end = .;
        __rodata_end = .;
    }

    /*
     * L1: dynamic relocation table.  ld -pie converts every absolute
     * pointer in the image into an R_X86_64_RELATIVE record here.  The
     * table is read (never written) by the boot stub, so it lives with
     * .rodata; it must stay inside a PT_LOAD segment (PROGBITS).
     */
    . = ALIGN(8);
    .rela.dyn : {
        __rela_start = .;
        KEEP(*(.rela.dyn))
        KEEP(*(.rela.data))
        KEEP(*(.rela.data.*))
        KEEP(*(.rela.rodata))
        KEEP(*(.rela.rodata.*))
        KEEP(*(.rela.text))
        /* __rela_end is defined after the layout with SIZEOF(): an
         * in-section assignment can be evaluated before ld appends an input
         * section it discovered later, which silently truncated the table. */
    }

    /*
     * .data must be page-aligned because entry.S places page tables
     * (pml4/pdpt/pd) in .data with .align 4096.
     * Without ALIGN here, the alignment directive in entry.S
     * cannot guarantee 4KiB alignment.
     */
    . = ALIGN(4096);
    .data : {
        /* L1: the 32-bit relocation stub and its bootstrap page tables live
         * in one input section so every address inside it is an
         * assembler-time constant.  It is placed here (writable) because the
         * page tables it builds stay writable for the lifetime of the
         * kernel (PD entries are split/patched later).  The section is
         * executed only once, before paging is enabled. */
        KEEP(*(.bootstub))
        *(.data .data.*)
        /* L1: PIE emits relocated read-only data (.data.rel.ro) and a GOT;
         * both must be writable while .rela.dyn is applied. */
        *(.data.rel.ro)
        *(.data.rel.ro.*)
        *(.got)
        *(.got.plt)
        *(.dynamic)
    }

    . = ALIGN(16);
    .bss : {
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        __bss_end = .;
    }

    /*
     * FIXED (v4.3.2): BSS-001 — Stack moved OUT of .bss to its own section.
     * Previously the 32KB kernel stack was in .bss, and stack overflow
     * during selftest (which has multiple 1024-byte local buffers) would
     * corrupt BSS globals (current, idle_task, kernel_cr3), causing:
     *   BUG-CURRENT-NULL: current/idle_task zeroed, scheduler dead
     *   BUG-CR3-CACHE:   kernel_cr3 corrupted, must re-read CR3
     * Now the stack is in its own .stack section AFTER .bss, with a
     * guard page (4KB unmapped) and stack canary at the bottom.
     * Stack size increased from 32KB to 64KB to handle selftest depth.
     */
    . = ALIGN(4096);
    __guard_page = .;
    . += 4096;   /* unmapped guard page (4KB) */
    .stack : {
        __stack_bottom = .;
        /* FIXED (v4.6.0): RPT-§6.1/§15 — the bootstrap stack was 64KB.  The
         * v4.6.0 exec path (VFS path walk + ELF loader + user-stack setup)
         * plus the in-kernel selftest body (many PAGE_SIZE scratch buffers,
         * now including the 8 new regression tests) reaches deeper than
         * that: a timer interrupt taken at maximum depth overflowed into the
         * guard page, double-faulted inside the exception logger and killed
         * the boot.  256KB gives a >3x margin and keeps the 4KB guard page
         * effective (a real overflow still faults cleanly at the guard). */
        . += 262144;  /* 256KB bootstrap kernel stack */
        __stack_top = .;
        PROVIDE(stack_top = __stack_top);  /* FIXED (v4.3.7): BUG-05 */
    }

    __kernel_end = .;

    /* L1: assembled by the 32-bit boot stub to size the image copy; two
     * symbols from different sections cannot be subtracted at assembly time. */
    __kernel_size = __kernel_end - __kernel_start;

    /DISCARD/ : {
        *(.note.GNU-stack)
        *(.note.gnu.property)
        *(.comment)
        *(.interp)
    }

    /* ================================================================
     * L1: absolute (ABS) aliases used by the 32-bit relocation stub.
     *
     * entry.S runs before paging with physical == link-time address, so it
     * needs the *link-time* value of these symbols as a plain 32-bit
     * immediate.  Referring to the section symbols directly would emit
     * R_X86_64_32 dynamic relocations, which a PIE link refuses.  Assigning
     * them to ABS symbols makes the linker resolve the value statically.
     * ================================================================ */
    __lma_start        = __kernel_start;
    __lma_end          = __kernel_end;
    __lma_size         = __kernel_size;
    __lma_stack_top    = __stack_top;
    __lma_stack_bottom = __stack_bottom;
    __lma_bss_start    = __bss_start;
    __lma_bss_end      = __bss_end;
    __rela_end         = __rela_start + SIZEOF(.rela.dyn);
    __lma_rela_start   = __rela_start;
    __lma_rela_end     = __rela_end;
}