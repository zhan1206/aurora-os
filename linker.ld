/*
 * linker.ld - AuroraOS kernel linker script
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
     * .data must be page-aligned because entry.S places page tables
     * (pml4/pdpt/pd) in .data with .align 4096.
     * Without ALIGN here, the alignment directive in entry.S
     * cannot guarantee 4KiB alignment.
     */
    . = ALIGN(4096);
    .data : {
        *(.data .data.*)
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

    /DISCARD/ : {
        *(.note.GNU-stack)
        *(.note.gnu.property)
        *(.comment)
    }
}
