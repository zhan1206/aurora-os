/*
 * entry.S - Multiboot entry point + self-relocating KASLR stub
 *
 * L1 (2026-11): the kernel is linked as a PIE (`ld -pie`, see linker.ld) and
 * this 32-bit stub performs a real kernel address-space randomization before
 * the first C function runs:
 *
 *   1. pick a 2 MiB-aligned destination above everything the bootloader has
 *      loaded (kernel image + Multiboot modules) and below the RAM ceiling,
 *      seeded from TSC / PIT entropy;
 *   2. copy the whole image there (backwards, overlap-safe);
 *   3. walk .rela.dyn and apply every R_X86_64_RELATIVE entry
 *      (target = load_base + addend);
 *   4. rebuild the identity page tables at the new base;
 *   5. enter long mode at the relocated entry and pass the actual slide to
 *      kernel_main(), which stores it in `kaslr_offset` and prints it.
 *
 * Addressing rules (the delicate part of a PIE boot stub):
 *   - everything the 32-bit code touches lives in ONE input section
 *     (.bootstub), so every address is an assembler-time difference from a
 *     local label.  Absolute 32-bit relocations (R_X86_64_32/32S) are
 *     rejected by the PIE linker and a 32-bit stub cannot use RIP-relative
 *     addressing;
 *   - `call 1f / 1: pop %ebx` recovers the link-time section base (the stub
 *     runs unpaged, so physical == link-time address at that moment);
 *   - addresses of symbols outside this section (kernel bounds, bss, stack,
 *     .rela.dyn) come from a .quad table inside .bootstub.  The linker
 *     resolves those against the ABS aliases (__lma_*) in linker.ld, so they
 *     are link-time constants with no dynamic relocation.
 *
 * Boot protocol: Multiboot1 (0x1BADB002) and Multiboot2 (0xE85250D6) headers.
 * Only the ELF program headers / e_entry are used for loading: the MB2
 * address and entry tags are omitted on purpose, because their 32-bit
 * absolute fields would require a forbidden relocation.
 */
.set MB_MAGIC,    0x1BADB002
.set MB_FLAGS,    0x00000003   /* ALIGN + MEMINFO */
.set MB_CHECKSUM, -(MB_MAGIC + MB_FLAGS)

.set MB1_BOOT_MAGIC, 0x2BADB002
.set MB2_BOOT_MAGIC, 0x36d76289

/* ------------------------------------------------------------------
 * Multiboot headers (must be inside the first 8 KiB of the file).
 * ------------------------------------------------------------------ */
.section .multiboot
.align 8
    .long MB_MAGIC
    .long MB_FLAGS
    .long MB_CHECKSUM

    /* A.OUT kludge fields (unused for ELF) */
    .long 0  /* header_addr */
    .long 0  /* load_addr */
    .long 0  /* load_end_addr */
    .long 0  /* bss_end_addr */
    .long 0  /* entry_addr */

/* FIXED (v4.3.3): MB2-001 — Add Multiboot2 header alongside Multiboot1. */
.align 8
mb2_header_start:
    .long 0xE85250D6          # magic
    .long 0                    # architecture: i386
    .long mb2_header_end - mb2_header_start  # header_length
    .long -(0xE85250D6 + 0 + (mb2_header_end - mb2_header_start))  # checksum

    # M8: framebuffer request tag (type 5 in the header).
    # FIXED (v4.11.0): P3 — mark the request OPTIONAL (flags bit 0).  It used
    # to be a required tag, so a Multiboot2 bootloader that cannot provide a
    # linear framebuffer refused to load the kernel at all — contradicting
    # the kernel's own "no framebuffer, fall back to the VGA text console"
    # path (kernel/main.c have_fb == 0, console_init_fb()).  Optional means
    # the bootloader simply omits the tag and the text console is used.
    .align 8
    .word 5                    # type: framebuffer request
    .word 1                    # flags: bit0 = optional (was 0 = required)
    .long 20                   # size
    .long 0                    # preferred width  (0 = any)
    .long 0                    # preferred height (0 = any)
    .long 0                    # preferred depth  (0 = any)

    # End tag
    .align 8
    .word 0                    # type: end
    .word 0                    # flags
    .long 8                    # size
mb2_header_end:

/* ------------------------------------------------------------------
 * The stub: code, page tables, boot variables, GDT and trace strings in a
 * single input section (see the addressing note above).
 * ------------------------------------------------------------------ */
.section .bootstub,"ax"
.code32
.global start
.type start,@function
stub_base:
start:
    cli
    cld

    /* Save the Multiboot info pointer before %ebx becomes the section base. */
    mov %ebx, %edx

    /* Recover the link-time address of this section. */
    call 1f
1:  pop %ebx
    sub $(1b - stub_base), %ebx

    /* Save the boot arguments: they survive the image copy because they are
     * part of the image.  (The CPUID check below clobbers %ebx/%edx.) */
    mov %eax, OFF_MAGIC(%ebx)
    mov %edx, OFF_MBI(%ebx)

    /* Temporary 32-bit stack (link-time address; still valid pre-move). */
    mov PTR_STACK_TOP(%ebx), %esp

    /* Check if CPU supports CPUID */
    pushf
    pop %eax
    mov %eax, %ecx
    xor $0x200000, %eax
    push %eax
    popf
    pushf
    pop %eax
    xor %ecx, %eax
    jz no_long_mode

    /* Check extended features for long mode */
    mov $0x80000000, %eax
    cpuid
    cmp $0x80000001, %eax
    jb no_long_mode

    mov $0x80000001, %eax
    cpuid
    test $0x20000000, %edx       /* LM bit */
    jz no_long_mode

    /* cpuid clobbers %ebx, so the section base has to be re-derived.
     * (The boot arguments were saved to .bootstub already.) */
    call 2f
2:  pop %ebx
    sub $(2b - stub_base), %ebx

    /* ============================================================
     * KASLR phase 1: choose the destination base.
     *
     * lower  = max(__kernel_end, every Multiboot module end), rounded up
     *          to 2 MiB.  Modules are loaded right after the image by
     *          GRUB, so this keeps the moved kernel clear of them.
     * upper  = min(RAM ceiling, 1 GiB) - image_size - 2 MiB, because the
     *          boot page tables only identity-map the first GiB.
     * slots  = (upper - lower) / 2 MiB, capped at 64 (128 MiB of entropy).
     * ============================================================ */
    xor %ebp, %ebp                    /* %ebp = slide (0 = no KASLR) */
    movl $0, OFF_MEMKB(%ebx)
    mov PTR_KERNEL_END(%ebx), %esi    /* %esi = lowest usable address */
    mov OFF_MBI(%ebx), %edi
    test %edi, %edi
    jz .Lkaslr_no_info

    cmpl $MB2_BOOT_MAGIC, OFF_MAGIC(%ebx)
    jne .Lkaslr_mb1

    /* ---- Multiboot2: walk the tag list (type 4 meminfo, type 3 module) */
    /*
     * FIXED (v4.11.0): P2-2 — the Multiboot2 information block is one
     * contiguous bootloader allocation that contains the basic meminfo, the
     * mmap entries and the module descriptors (and the command line).  Its
     * whole extent must be part of the KASLR lower bound: the copy below
     * runs before phys_mem_init() re-reads the block, so a relocation that
     * lands on top of it would destroy the firmware memory map that the
     * kernel's whole notion of RAM comes from.
     */
    mov (%edi), %ecx                  /* total_size (u32) */
    cmp $8, %ecx
    jb .Lmb2_no_extent                /* corrupt/unsupported: keep old walk */
    cmp $0x100000, %ecx               /* sanity: 1 MiB */
    ja .Lmb2_no_extent
    lea (%edi,%ecx), %eax
    cmp %eax, %esi
    jae .Lmb2_no_extent
    mov %eax, %esi
.Lmb2_no_extent:
    xor %ebp, %ebp                    /* tag-walk step counter (slide is 0 here) */
    lea 8(%edi), %edi
.Lmb2_tag_loop:
    /* FIXED (v4.14.0): P3 — a corrupt tag list with a tiny step could make
     * this loop scan far past the Multiboot info block (or forever).  Bound
     * it to 128K iterations (~1 MiB at the minimum 8-byte step, the same
     * size as the total_size sanity limit above).  %ebp is free here: the
     * KASLR slide is only computed after this walk. */
    inc %ebp
    cmp $0x20000, %ebp
    ja .Lkaslr_no_info
    mov (%edi), %eax
    test %eax, %eax
    jz .Lkaslr_no_info
    mov 4(%edi), %edx
    test %edx, %edx
    jz .Lkaslr_no_info
    cmp $4, %eax
    jne .Lmb2_not_mem
    mov 12(%edi), %ecx                /* basic meminfo: mem_upper (KiB) */
    mov %ecx, OFF_MEMKB(%ebx)
.Lmb2_not_mem:
    cmp $3, %eax
    jne .Lmb2_next
    mov 12(%edi), %ecx                /* module end */
    cmp %ecx, %esi
    jae .Lmb2_next
    mov %ecx, %esi
.Lmb2_next:
    add $7, %edx
    and $-8, %edx
    add %edx, %edi
    jmp .Lmb2_tag_loop

    /* ---- Multiboot1: flags at 0, mem_upper at 8, mods at 20/24 */
.Lkaslr_mb1:
    /*
     * FIXED (v4.11.0): P2-2 — include every bootloader-owned buffer that the
     * kernel parses AFTER the move, not just the module payloads:
     *   - the Multiboot1 info structure itself (88 bytes by spec; 256 is a
     *     conservative upper bound for GRUB's extended struct),
     *   - the command line string (flags bit 2, pointer at offset 16),
     *   - the E820/mmap buffer (flags bit 6, addr/length at offsets 48/44),
     *   - the module descriptor array (flags bit 3, addr/count at 24/20).
     * A relocation onto any of these silently corrupts the memory map or the
     * module list that phys_mem_init() uses right afterwards.
     */
    lea 256(%edi), %eax
    cmp %eax, %esi
    jae .Lmb1_info_end
    mov %eax, %esi
.Lmb1_info_end:
    testl $1, (%edi)
    jz .Lmb1_no_mem
    mov 8(%edi), %edx
    mov %edx, OFF_MEMKB(%ebx)
.Lmb1_no_mem:
    testl $4, (%edi)                  /* command line string present? */
    jz .Lmb1_no_cmd
    mov 16(%edi), %eax
    test %eax, %eax
    jz .Lmb1_no_cmd
    mov %eax, %edx                    /* scan for the NUL, bounded to 4 KiB */
    mov $4096, %ecx
.Lmb1_cmd_scan:
    cmpb $0, (%edx)
    je .Lmb1_cmd_end
    inc %edx
    loop .Lmb1_cmd_scan
.Lmb1_cmd_end:
    inc %edx
    cmp %edx, %esi
    jae .Lmb1_no_cmd
    mov %edx, %esi
.Lmb1_no_cmd:
    testl $0x40, (%edi)               /* E820 memory-map buffer present? */
    jz .Lmb1_no_mmap
    mov 48(%edi), %eax                /* mmap_addr */
    add 44(%edi), %eax                /* + mmap_length */
    jc .Lmb1_no_mmap                  /* overflow: ignore, boot RAM < 4 GiB */
    cmp %eax, %esi
    jae .Lmb1_no_mmap
    mov %eax, %esi
.Lmb1_no_mmap:
    testl $8, (%edi)
    jz .Lkaslr_no_info
    mov 20(%edi), %ecx                /* mods_count */
    test %ecx, %ecx
    jz .Lkaslr_no_info
    mov 24(%edi), %edi                /* mods_addr */
    /* The descriptor array itself is bootloader memory too: 16 bytes/entry.
     * A bogus mods_count simply skips the extent update; the module-end walk
     * below still runs (never trade "covers modules" for a sanity failure). */
    mov %ecx, %edx
    shl $4, %edx
    jc .Lmb1_mod_loop
    add %edi, %edx
    jc .Lmb1_mod_loop
    cmp %edx, %esi
    jae .Lmb1_mod_loop
    mov %edx, %esi
.Lmb1_mod_loop:
    mov 4(%edi), %edx                 /* mod_end */
    cmp %edx, %esi
    jae 1f
    mov %edx, %esi
1:  add $16, %edi
    loop .Lmb1_mod_loop

.Lkaslr_no_info:
    xor %ebp, %ebp                    /* restore slide=0 after the MB2 counter */
    /* ---- RAM ceiling in MiB; default to 128 MiB when unreported. */
    mov OFF_MEMKB(%ebx), %eax
    test %eax, %eax
    jnz 1f
    mov $128, %ecx
    jmp 2f
1:  shr $10, %eax                     /* KiB above 1 MiB -> MiB */
    lea 1(%eax), %ecx                 /* total MiB */
2:  cmp $1024, %ecx                   /* the boot page tables map 0..1 GiB */
    jbe 3f
    mov $1024, %ecx
3:  mov %ecx, OFF_RAM(%ebx)

    /* ---- lower bound (%edi), rounded up to an even MiB */
    lea 0xFFFFF(%esi), %eax
    shr $20, %eax
    inc %eax
    and $-2, %eax
    mov %eax, %edi

    /* ---- image size in MiB (rounded up) */
    mov PTR_KERNEL_SIZE(%ebx), %edx
    add $0xFFFFF, %edx
    shr $20, %edx

    /* ---- upper bound in MiB, leaving a 2 MiB safety margin */
    mov OFF_RAM(%ebx), %ecx
    sub %edx, %ecx
    sub $2, %ecx
    jbe .Lkaslr_off
    cmp %edi, %ecx
    jbe .Lkaslr_off

    /* ---- slots = (upper - lower) / 2 MiB, capped at 64, rounded down to
     *      the nearest power of two so the index needs only an AND. */
    sub %edi, %ecx
    shr $1, %ecx
    jz .Lkaslr_off
    cmp $64, %ecx
    jbe 4f
    mov $64, %ecx
4:  bsr %ecx, %ecx
    mov $1, %eax
    shl %cl, %eax
    dec %eax
    mov %eax, %ecx                    /* %ecx = index mask */

    /*
     * ---- entropy: TSC ^ latched PIT counter ^ mbi pointer (%edx)
     *
     * FIXED (v4.11.0): P3 — latch PIT channel 0 before reading it.  Reading
     * the counter directly returns an LSB/MSB pair sampled at two different
     * instants, and the value can be torn by the timer's own reload; the
     * latch command is the documented way to obtain one stable 16-bit
     * sample, and it only snapshots the counter (it does not disturb the
     * running timer mode).  Also mix in both bytes instead of shifting the
     * LSB by 5.
     */
    rdtsc
    xor %edx, %eax
    mov %eax, %edx                    /* TSC entropy */
    movb $0x00, %al                   /* channel 0 latch command */
    outb %al, $0x43
    inb $0x40, %al                    /* latched LSB */
    movzbl %al, %eax
    shl $8, %eax
    inb $0x40, %al                    /* latched MSB */
    xor %eax, %edx
    xor OFF_MBI(%ebx), %edx
    and %ecx, %edx                    /* index = entropy & mask */

    /* Compute: dest_mib = lower + index * 2 ; slide = dest - link base */
    lea (%edx,%edx), %esi             /* index * 2 MiB */
    add %edi, %esi                    /* dest MiB */
    shl $20, %esi                     /* dest address */
    mov %esi, OFF_DEST(%ebx)
    mov PTR_KERNEL_START(%ebx), %eax
    sub %eax, %esi
    mov %esi, %ebp                    /* slide */

    test %ebp, %ebp
    jz .Lkaslr_off

    /* ---- Early serial trace (COM1, polled) so a failed move is visible. */
    lea OFF_MSG_SLIDE(%ebx), %esi
    call early_puts
    mov %ebp, %eax
    call early_put_hex
    mov OFF_DEST(%ebx), %eax
    call early_put_hex

    /* ============================================================
     * KASLR phase 2: copy the image (backwards; destination > source).
     * No stack use here: the destination may overlap the live stack.
     * ============================================================ */
    mov PTR_KERNEL_END(%ebx), %esi
    dec %esi
    mov PTR_KERNEL_END(%ebx), %edi
    add %ebp, %edi
    dec %edi
    mov PTR_KERNEL_SIZE(%ebx), %ecx
    std
    rep movsb
    cld

    /* ============================================================
     * KASLR phase 3: apply .rela.dyn (Elf64_Rela: offset, info, addend).
     * Only R_X86_64_RELATIVE (8) is expected in a static PIE; anything
     * else is skipped and counted.  All target values are < 4 GiB.
     * ============================================================ */
    movl $0, OFF_RELOC(%ebx)
    movl $0, OFF_SKIP(%ebx)
    mov PTR_RELA_START(%ebx), %esi
    add %ebp, %esi
    mov PTR_RELA_END(%ebx), %edi
    add %ebp, %edi
.Lreloc_loop:
    cmp %edi, %esi
    jae .Lreloc_done
    mov 8(%esi), %eax                 /* r_info */
    test %eax, %eax                   /* R_X86_64_NONE: table padding */
    jz .Lreloc_next
    cmp $8, %eax                      /* R_X86_64_RELATIVE */
    jne .Lreloc_skip

    /* r_offset is section-relative in an ET_DYN image and absolute in an
     * ET_EXEC image.  ld currently emits ET_EXEC here (the linker script
     * pins the load address), so the value is normally already absolute;
     * the comparison keeps the stub correct for both encodings. */
    mov (%esi), %eax                  /* r_offset */
    mov PTR_KERNEL_START(%ebx), %edx
    cmp %edx, %eax
    jb 1f                             /* below the link base: relative */
    add %ebp, %eax                    /* absolute: target += slide */
    jmp 2f
1:  lea (%eax,%edx), %eax             /* relative: target = base + offset */
    add %ebp, %eax                    /* then slide it */
2:
    mov 16(%esi), %edx                /* r_addend (image is < 4 GiB) */
    add %ebp, %edx
    mov %edx, (%eax)
    movl $0, 4(%eax)                  /* upper half stays zero */
    incl OFF_RELOC(%ebx)
    jmp .Lreloc_next
.Lreloc_skip:
    incl OFF_SKIP(%ebx)
.Lreloc_next:
    add $24, %esi
    jmp .Lreloc_loop
.Lreloc_done:
    /* The counters were incremented at the *link-time* copy of .bootstub
     * (the image was copied before this phase).  Publish the final values
     * into the relocated copy, which is what the C code reads. */
    lea OFF_RELOC(%ebx), %edi
    add %ebp, %edi
    mov OFF_RELOC(%ebx), %eax
    mov %eax, (%edi)
    lea OFF_SKIP(%ebx), %edi
    add %ebp, %edi
    mov OFF_SKIP(%ebx), %eax
    mov %eax, (%edi)

    lea OFF_MSG_RELOCS(%ebx), %esi
    call early_puts
    mov OFF_RELOC(%ebx), %eax
    call early_put_hex
    lea OFF_MSG_NL(%ebx), %esi
    call early_puts

    /* ============================================================
     * KASLR phase 4: rebuild the boot page tables at the new base.
     * The identity map itself always covers physical 0..1 GiB; only the
     * table pages moved, so every entry that points at a table needs the
     * slide added.  %esi = runtime address of pml4 from here on.
     * ============================================================ */
    lea OFF_PML4(%ebx), %esi
    add %ebp, %esi
    mov %esi, %edi
    xor %eax, %eax
    mov $((4096*8)/4), %ecx           /* 8 pages: pml4 pdpt pd wpdpt wpd0..3 */
    rep stosl

    lea PT_PDPT(%esi), %eax
    or $0x003, %eax
    mov %eax, (%esi)

    lea PT_PD(%esi), %eax
    or $0x003, %eax
    mov %eax, PT_PDPT(%esi)

    /* PD: 512 entries x 2MB pages = 1 GiB identity mapping */
    lea PT_PD(%esi), %edi
    mov $0x00000083, %eax
    mov $512, %ecx
1:  stosl
    movl $0, (%edi)
    add $4, %edi
    add $0x200000, %eax
    loop 1b

    /* M9/M8: high kernel window 0xFFFF800000000000 -> physical 0..4 GiB */
    lea PT_WPDPT(%esi), %eax
    or $0x003, %eax
    mov %eax, 257*8(%esi)

    lea PT_WPD0(%esi), %eax
    or $0x003, %eax
    mov %eax, PT_WPDPT+0(%esi)
    lea PT_WPD1(%esi), %eax
    or $0x003, %eax
    mov %eax, PT_WPDPT+8(%esi)
    lea PT_WPD2(%esi), %eax
    or $0x003, %eax
    mov %eax, PT_WPDPT+16(%esi)
    lea PT_WPD3(%esi), %eax
    or $0x003, %eax
    mov %eax, PT_WPDPT+24(%esi)

    lea PT_WPD0(%esi), %edi
    mov $0x00000083, %eax
    mov $2048, %ecx                   /* 4 GiB / 2 MiB */
2:  stosl
    movl $0, (%edi)
    add $4, %edi
    add $0x200000, %eax
    loop 2b

    /* Switch to the relocated stack before the far jump. */
    mov PTR_STACK_TOP(%ebx), %esp
    add %ebp, %esp

    mov %cr4, %eax
    or $0x20, %eax                    /* PAE */
    mov %eax, %cr4

    mov %esi, %cr3

    mov $0xC0000080, %ecx             /* EFER.LME|NXE */
    rdmsr
    or $0x900, %eax
    wrmsr

    mov %cr0, %eax                    /* CR0.PG */
    or $0x80000000, %eax
    mov %eax, %cr0

    /* FIXED (v4.14.0): P2-19 (DT_TEXTREL) — fill the GDTR pseudo-descriptor's
     * base at runtime instead of storing an absolute `.quad gdt64` in the
     * (now read-only) .bootstub section.  %ebx is the link-time stub base
     * (the original copy, which is still identity-mapped); its gdt64 is the
     * same table the old static descriptor pointed at. */
    lea OFF_GDT64(%ebx), %eax
    mov %eax, OFF_GDTDESC+2(%ebx)
    lgdt OFF_GDTDESC(%ebx)

    lea OFF_LONG(%ebx), %eax
    add %ebp, %eax
    pushl $0x08
    pushl %eax
    lretl

.Lkaslr_off:
    /* No room for a randomized base (tiny RAM / unusual layout): keep the
     * link-time base.  The kernel log reports slide=0 honestly. */
    xor %ebp, %ebp
    movl $0, OFF_RELOC(%ebx)
    movl $0, OFF_SKIP(%ebx)
    lea OFF_MSG_OFF(%ebx), %esi
    call early_puts

    lea OFF_PML4(%ebx), %esi
    mov %esi, %edi
    xor %eax, %eax
    mov $((4096*8)/4), %ecx
    rep stosl

    lea PT_PDPT(%esi), %eax
    or $0x003, %eax
    mov %eax, (%esi)
    lea PT_PD(%esi), %eax
    or $0x003, %eax
    mov %eax, PT_PDPT(%esi)

    lea PT_PD(%esi), %edi
    mov $0x00000083, %eax
    mov $512, %ecx
3:  stosl
    movl $0, (%edi)
    add $4, %edi
    add $0x200000, %eax
    loop 3b

    lea PT_WPDPT(%esi), %eax
    or $0x003, %eax
    mov %eax, 257*8(%esi)
    lea PT_WPD0(%esi), %eax
    or $0x003, %eax
    mov %eax, PT_WPDPT+0(%esi)
    lea PT_WPD1(%esi), %eax
    or $0x003, %eax
    mov %eax, PT_WPDPT+8(%esi)
    lea PT_WPD2(%esi), %eax
    or $0x003, %eax
    mov %eax, PT_WPDPT+16(%esi)
    lea PT_WPD3(%esi), %eax
    or $0x003, %eax
    mov %eax, PT_WPDPT+24(%esi)

    lea PT_WPD0(%esi), %edi
    mov $0x00000083, %eax
    mov $2048, %ecx
4:  stosl
    movl $0, (%edi)
    add $4, %edi
    add $0x200000, %eax
    loop 4b

    mov %cr4, %eax
    or $0x20, %eax
    mov %eax, %cr4

    mov %esi, %cr3

    mov $0xC0000080, %ecx
    rdmsr
    or $0x900, %eax                   /* LME | NXE */
    wrmsr

    mov %cr0, %eax
    or $0x80000000, %eax
    mov %eax, %cr0

    lea OFF_GDT64(%ebx), %eax
    mov %eax, OFF_GDTDESC+2(%ebx)     /* slide == 0 here: runtime == link-time */
    lgdt OFF_GDTDESC(%ebx)

    lea OFF_LONG(%ebx), %eax
    pushl $0x08
    pushl %eax
    lretl

/* ================================================================
 * Early polled serial helpers (COM1 = 0x3F8).  Used only by the KASLR
 * stub, before the kernel's own serial driver exists.
 * ================================================================ */
early_putc:
    push %eax
    push %ecx
    push %edx
    mov %al, %cl
.lputc_wait:
    mov $0x3FD, %dx
    inb %dx, %al
    test $0x20, %al
    jz .lputc_wait
    mov %cl, %al
    mov $0x3F8, %dx
    outb %al, %dx
    pop %edx
    pop %ecx
    pop %eax
    ret

early_puts:
    push %eax
1:  movzbl (%esi), %eax
    test %al, %al
    jz 2f
    call early_putc
    inc %esi
    jmp 1b
2:  pop %eax
    ret

/* Print %eax as 0x + 8 hex digits. */
early_put_hex:
    push %eax
    push %ecx
    push %edx
    mov %eax, %edx
    mov $'0', %al
    call early_putc
    mov $'x', %al
    call early_putc
    mov $8, %ecx
1:  rol $4, %edx
    mov %dl, %al
    and $0x0F, %al
    cmp $10, %al
    jb 2f
    add $('a' - 10), %al
    jmp 3f
2:  add $'0', %al
3:  call early_putc
    loop 1b
    pop %edx
    pop %ecx
    pop %eax
    ret

no_long_mode:
    /* Write 'ERR' to VGA */
    movl $0x0E45, 0xB8000       /* 'E' */
    movl $0x0E52, 0xB8002       /* 'R' */
    movl $0x0E52, 0xB8004       /* 'R' */
    cli
1:  hlt
    jmp 1b

.code64
long_mode_start:
    /* Set up segment registers for 64-bit mode */
    mov $0x10, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %fs
    mov %ax, %gs
    mov %ax, %ss

    /* Enable SSE/FPU (required for -O2 compiled code which uses SSE) */
    mov %cr0, %rax
    and $~0x4, %rax              /* Clear CR0.EM (Emulation) */
    or  $0x2, %rax               /* Set CR0.MP (Monitor Coprocessor) */
    mov %rax, %cr0
    mov %cr4, %rax
    or  $0x600, %rax             /* Set CR4.OSFXSR | CR4.OSXMMEXCPT */
    mov %rax, %cr4
    fninit                        /* Initialize x87 FPU */

    /* L1: the slide lives in %ebp; zero-extend it into %rdx so it can be
     * passed to kernel_main() as the third argument. */
    mov %ebp, %edx

    /* Zero BSS at its relocated address (RIP-relative => already slided). */
    lea __bss_start(%rip), %rdi
    lea __bss_end(%rip), %rcx
    sub %rdi, %rcx                /* rcx = BSS size in bytes */
    jz 2f
    xor %eax, %eax
    mov %rcx, %rsi                /* rsi = byte count for tail */
    shr $3, %rcx                  /* convert to qwords */
    jz 3f
1:  mov %rax, (%rdi)
    add $8, %rdi
    loop 1b
3:  mov %rsi, %rcx
    and $7, %rcx                  /* tail bytes */
    jz 2f
4:  mov %al, (%rdi)
    inc %rdi
    loop 4b
2:

    /* Set up 64-bit stack (relocated). */
    lea __stack_top(%rip), %rsp

    /* BSS-001: stack canary at the bottom of the test stack. */
    lea __stack_bottom(%rip), %rdi
    movabs $0xDEAD0000BEEFCAFE, %rax
    mov %rax, (%rdi)

    /* Pass arguments to kernel_main(magic, mb_info, slide) */
    lea boot_magic_save(%rip), %rax
    mov (%rax), %edi
    lea boot_mbi_save(%rip), %rax
    mov (%rax), %esi
    /* %rdx already holds the slide.  4th argument: the relocation count the
     * stub published into the relocated copy of .bootstub. */
    lea reloc_applied(%rip), %rax
    mov (%rax), %ecx

    /* FIXED (v4.14.0): P2-19 — the stub page is about to be made NX.  Finish
     * in the kernel's .text (boot_enter_kernel): it seals the stub's 2 MiB
     * page, flushes the TLB and only then calls kernel_main with the
     * arguments prepared above.  Nothing may execute from .bootstub after
     * that point. */
    jmp boot_enter_kernel

/* ================================================================
 * Stub data block (same input section as the code, see the note at the top)
 * ================================================================ */
.align 8
boot_magic_save:  .long 0
boot_mbi_save:    .long 0
mem_upper_kb:     .long 0
ram_mib_save:     .long 0
kaslr_dest_save:  .long 0
.global reloc_applied, reloc_skipped
reloc_applied:    .long 0
reloc_skipped:    .long 0

/* Absolute link-time addresses of symbols outside this section.  The linker
 * resolves these against the ABS aliases from linker.ld, so they are plain
 * constants in the image (no dynamic relocation). */
.align 8
ptr_table:
    .quad __lma_start          /* 0  */
    .quad __lma_end            /* 8  */
    .quad __lma_size           /* 16 */
    .quad __lma_stack_top      /* 24 */
    .quad __lma_stack_bottom   /* 32 */
    .quad __lma_bss_start      /* 40 */
    .quad __lma_bss_end        /* 48 */
    .quad __lma_rela_start     /* 56 */
    .quad __lma_rela_end       /* 64 */

.align 4096
pml4:
    .space 4096
pdpt:
    .space 4096
pd:
    .space 4096
/* M9: 0..4GiB window tables (PDPT + four PDs, 2MiB pages). */
wpdpt:
    .space 4096
wpd0:
    .space 4096
wpd1:
    .space 4096
wpd2:
    .space 4096
wpd3:
    .space 4096

.align 16
gdt64:
    .quad 0                      /* null */
    .quad 0x00AF9A000000FFFF     /* kernel code, 64-bit */
    .quad 0x00AF92000000FFFF     /* kernel data */
gdt64_end:

gdt64_desc:
    .word gdt64_end - gdt64 - 1
    /* Base is written by the 32-bit stub just before each `lgdt` (see the
     * FIXED P2-19 DT_TEXTREL note there).  Keeping it zero removes the last
     * absolute relocation from .bootstub. */
    .quad 0

/* Early KASLR trace strings */
msg_kaslr:      .asciz "\nKASLR: relocate slide="
msg_kaslr_dest: .asciz " dest="
msg_kaslr_off:  .asciz "\nKASLR: no suitable window, running at link address\n"
msg_kaslr_rel:  .asciz " relocs="
msg_nl:         .asciz "\n"

/* Assembler-time offsets inside this section (all labels above are in the
 * same section, so these are absolute constants; no relocation needed). */
.set OFF_MAGIC,   boot_magic_save - stub_base
.set OFF_MBI,     boot_mbi_save - stub_base
.set OFF_MEMKB,   mem_upper_kb - stub_base
.set OFF_RAM,     ram_mib_save - stub_base
.set OFF_DEST,    kaslr_dest_save - stub_base
.set OFF_RELOC,   reloc_applied - stub_base
.set OFF_SKIP,    reloc_skipped - stub_base
.set OFF_PML4,    pml4 - stub_base
.set OFF_GDTDESC, gdt64_desc - stub_base
.set OFF_GDT64,   gdt64 - stub_base
.set OFF_LONG,    long_mode_start - stub_base
.set OFF_MSG_SLIDE, msg_kaslr - stub_base
.set OFF_MSG_DEST,  msg_kaslr_dest - stub_base
.set OFF_MSG_RELOCS, msg_kaslr_rel - stub_base
.set OFF_MSG_OFF,   msg_kaslr_off - stub_base
.set OFF_MSG_NL,    msg_nl - stub_base
.set PT_PDPT,     pdpt - pml4
.set PT_PD,       pd - pml4
.set PT_WPDPT,    wpdpt - pml4
.set PT_WPD0,     wpd0 - pml4
.set PT_WPD1,     wpd1 - pml4
.set PT_WPD2,     wpd2 - pml4
.set PT_WPD3,     wpd3 - pml4
.set PTR_KERNEL_START, ptr_table + 0  - stub_base
.set PTR_KERNEL_END,   ptr_table + 8  - stub_base
.set PTR_KERNEL_SIZE,  ptr_table + 16 - stub_base
.set PTR_STACK_TOP,    ptr_table + 24 - stub_base
.set PTR_STACK_BOTTOM, ptr_table + 32 - stub_base
.set PTR_BSS_START,    ptr_table + 40 - stub_base
.set PTR_BSS_END,      ptr_table + 48 - stub_base
.set PTR_RELA_START,   ptr_table + 56 - stub_base
.set PTR_RELA_END,     ptr_table + 64 - stub_base

/* ================================================================
 * FIXED (v4.14.0): P2-19 — seal the boot stub page after relocation.
 *
 * .bootstub is 2 MiB aligned and has its own PT_LOAD (see linker.ld), so
 * the 2 MiB identity-map PDE covering it covers nothing else.  This routine
 * runs from the kernel's .text, after the last instruction of the 32-bit
 * stub has executed.  It sets the NX bit on that PDE (and on the link-time
 * copy's PDE when KASLR moved the image), then reloads CR3 so stale
 * executable translations are dropped before kernel_main runs.
 *
 * The stub page also holds the bootstrap page tables, which must stay
 * writable for the lifetime of the kernel, so the result is RW+NX (W^X)
 * rather than RO+NX.  The Multiboot page tables are built with 2 MiB pages,
 * hence the PDE is huge and can be NX'd in place without allocating a PT.
 * ================================================================ */
.section .text
.code64
.global boot_enter_kernel
.type boot_enter_kernel,@function
.p2align 4
boot_enter_kernel:
    push %rdi
    push %rsi
    push %rdx
    push %rcx

    /* FIXED (v4.14.0): P2-19 follow-up — EFER.NXE must be enabled BEFORE a
     * page-table entry with bit 63 (NX) is activated.  The 32-bit EFER setup
     * above only sets LME; with NXE clear the NX bit is reserved and the
     * CR3 reload below raised a #PF/#GP (observed as a triple fault right
     * after the KASLR trace).  Both the KASLR and link-base paths converge
     * here, so enable LME|NXE (bits 8 and 11) once before touching the PDE. */
    mov $0xC0000080, %ecx
    rdmsr
    or $0x900, %eax                   /* LME | NXE */
    wrmsr

    mov %cr3, %r11
    and $-4096, %r11                  /* PML4 (identity mapped, low half) */
    testb $1, (%r11)
    jz .Lwx_done
    mov (%r11), %rdx
    and $-4096, %rdx                  /* PDPT for the low half */
    testb $1, (%rdx)
    jz .Lwx_done
    mov (%rdx), %rdx
    and $-4096, %rdx                  /* PD for 0..1 GiB */

    lea __bootstub_start(%rip), %r10  /* relocated copy of the stub */
    mov %r10, %rcx
    shr $21, %rcx
    and $511, %ecx
    mov (%rdx,%rcx,8), %r11
    testb $0x80, %r11b                /* only a huge PDE is handled in place */
    jz .Lwx_link
    movabs $0x8000000000000000, %r11
    or %r11, (%rdx,%rcx,8)
.Lwx_link:
    /* The link-time (unrelocated) copy of the stub is the relocated address
     * minus the KASLR slide, which %rbp still carries from long_mode_start
     * (zero on the no-KASLR path).  Computing it here avoids keeping
     * absolute bootstub addresses in the read-only ptr_table: those .quad
     * entries were the last R_X86_64_RELATIVE relocations inside .bootstub
     * and therefore the last DT_TEXTREL source. */
    lea __bootstub_start(%rip), %r10
    sub %rbp, %r10
    mov %r10, %rcx
    shr $21, %rcx
    and $511, %ecx
    mov (%rdx,%rcx,8), %r11
    testb $0x80, %r11b
    jz .Lwx_flush
    movabs $0x8000000000000000, %r11
    or %r11, (%rdx,%rcx,8)
.Lwx_flush:
    mov %cr3, %rax
    mov %rax, %cr3

.Lwx_done:
    pop %rcx
    pop %rdx
    pop %rsi
    pop %rdi
    call kernel_main
    cli
1:  hlt
    jmp 1b
.size boot_enter_kernel, .-boot_enter_kernel

.section .bss
.global bss_start, bss_end
bss_start:
bss_end:

    /* Mark stack as non-executable */
    .section .note.GNU-stack,"",@progbits
