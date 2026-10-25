/*
 * efi_main.c - UEFI bootloader for AuroraOS
 *
 * This is a PE32+ EFI application loaded by UEFI firmware.
 *
 * Hand-off sequence (FIXED v4.6.0 for RPT-§13.2):
 *   1. Load the kernel ELF image from the same volume at its LINK-TIME
 *      physical addresses (the kernel is non-relocatable).
 *   2. Resolve the kernel's ms_abi entry point "uefi_kernel_entry" from the
 *      ELF symbol table.
 *   3. Collect GOP framebuffer info and the UEFI memory map.
 *   4. Publish everything the kernel needs in a `struct uefi_boot_info`
 *      that lives below 1 GiB (the kernel's permanent identity window).
 *   5. Reserve and build the bootstrap page tables (identity map).
 *   6. Close every open handle, then ExitBootServices() with a map-key
 *      retry loop that only calls GetMemoryMap() (no allocation, no free).
 *   7. After EBS: mask interrupts, install the page tables and jump to the
 *      kernel with only `boot_info` physical data in hand.
 *
 * STRUCTURAL RULE after ExitBootServices(): not a single Boot Services
 * call, no handle use, no pool/pages allocation or release, no ConOut
 * output.  Only plain memory writes to memory this loader already owns.
 *
 * The supported/verified boot path of this project is still GRUB
 * (multiboot2) -> kernel.  This EFI loader is built by `make uefi` and must
 * be copied to a FAT ESP under OVMF to be exercised; it has not been
 * verified on real firmware (see LIMITATIONS.md).
 */

#include "uefi.h"
#include "boot_info.h"

/* ================================================================
 * Minimal ELF64 definitions (for loading the kernel ELF)
 * ================================================================ */
#define ELF_MAGIC    0x464C457F  /* "\x7FELF" little-endian */
#define ELFCLASS64   2
#define ET_EXEC      2
#define EM_X86_64    0x3E
#define PT_LOAD      1
#define SHT_SYMTAB   2
#define SHT_STRTAB   3
#define STT_NOTYPE   0
#define STT_FUNC     2

typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} __attribute__((packed)) Elf64_Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} __attribute__((packed)) Elf64_Phdr;

typedef struct {
    uint32_t sh_name;
    uint32_t sh_type;
    uint64_t sh_flags;
    uint64_t sh_addr;
    uint64_t sh_offset;
    uint64_t sh_size;
    uint32_t sh_link;
    uint32_t sh_info;
    uint64_t sh_addralign;
    uint64_t sh_entsize;
} __attribute__((packed)) Elf64_Shdr;

typedef struct {
    uint32_t st_name;
    uint8_t  st_info;
    uint8_t  st_other;
    uint16_t st_shndx;
    uint64_t st_value;
    uint64_t st_size;
} __attribute__((packed)) Elf64_Sym;

/* ================================================================
 * Page table constants (matching the kernel's expectations)
 * ================================================================ */
#define PAGE_SIZE_4K    0x1000ULL
#define PAGE_SIZE_2M    0x200000ULL
#define PTE_PRESENT     0x001ULL
#define PTE_RW          0x002ULL
#define PTE_PS          0x080ULL  /* 2MB page size */

/*
 * The kernel's address-space model keeps exactly ONE shared identity
 * window: PML4[0].PDPT[0] = 0..1GiB (kernel/pagetable.c
 * clone_kernel_pml4 copies only that entry into new address spaces, and
 * phys_to_virt refuses physical addresses >= KERNEL_PHYS_MAX == 1GiB).
 * Everything the kernel may touch after user processes exist must
 * therefore live below 1GiB.  The loader enforces this for boot_info, the
 * page tables and the framebuffer.
 */
#define KERNEL_IDENTITY_LIMIT  0x40000000ULL   /* 1 GiB */

/*
 * Bootstrap identity map built here: 0..4GiB with 2MiB pages.
 * PDPT[0] (0..1GiB) has exactly the shape the kernel expects
 * (PDPT[0] -> PD -> 2MiB pages).  PDPT[1..3] exist only so that the loader
 * can keep executing (and reach boot_info / its own stack) from firmware
 * memory until the kernel has built its own tables; the kernel never
 * copies them into a process address space.
 */
#define BOOT_IDENTITY_SIZE     0x100000000ULL  /* 4 GiB */
#define PAGE_TABLE_PAGES       6ULL            /* PML4 + PDPT + 4 PD */

/* ================================================================
 * Known GUID instances
 * ================================================================ */
static const EFI_GUID gLoadedImageGuid =
    {0x5B1B31A1, 0x9562, 0x11D2, {0x8E, 0x3F, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}};

static const EFI_GUID gGopGuid =
    {0x9042A9DE, 0x23DC, 0x4A38, {0x96, 0xFB, 0x7A, 0xDE, 0xD0, 0x80, 0x51, 0x6A}};

/* FIXED (v4.7.0): EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID is
 * 964e5b22-6459-11d2-8e39-00a0c969723b.  The first dword was mistyped as
 * 0x0964E5B2, so HandleProtocol()/LocateProtocol() could never find any
 * filesystem: the OVMF boot died at "Cannot open filesystem" while the
 * very same firmware had just loaded this loader from that FAT volume. */
static const EFI_GUID gSfsGuid =
    {0x964E5B22, 0x6459, 0x11D2, {0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}};

/* ================================================================
 * Helpers
 * ================================================================ */

/* Convert ASCII string to wide CHAR16 (in-place) */
static void ascii_to_wide(CHAR16 *dst, const char *src) {
    while (*src) {
        *dst++ = (CHAR16)(unsigned char)*src++;
    }
    *dst = 0;
}

/* Zero a byte range */
static void zero_mem(void *buf, uint64_t size) {
    uint8_t *p = (uint8_t *)buf;
    for (uint64_t i = 0; i < size; i++) p[i] = 0;
}

/* ================================================================
 * FIXED (v4.5.2): F-07 — freestanding C-library helpers.
 *
 * The EFI application is linked with `-ffreestanding -nostdlib` (there is no
 * C library inside UEFI boot services), but GCC can still lower block
 * operations (including the loops in zero_mem()/copy_mem() above and any
 * struct assignment) into calls to the standard names.  Defining them here
 * keeps `make uefi` linkable with plain binutils; -fno-tree-loop-distribute-
 * patterns stops GCC from turning these loops back into self-calls.
 * They are hidden so the linker binds these calls locally: no PLT and no
 * dynamic symbol-table entries are needed in the final PE image.
 * ================================================================ */
__attribute__((visibility("hidden")))
void *memset(void *dst, int value, __SIZE_TYPE__ count) {
    uint8_t *d = (uint8_t *)dst;
    while (count--) *d++ = (uint8_t)value;
    return dst;
}

__attribute__((visibility("hidden")))
void *memcpy(void *dst, const void *src, __SIZE_TYPE__ count) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (count--) *d++ = *s++;
    return dst;
}

__attribute__((visibility("hidden")))
void *memmove(void *dst, const void *src, __SIZE_TYPE__ count) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d < s) {
        while (count--) *d++ = *s++;
    } else {
        d += count;
        s += count;
        while (count--) *--d = *--s;
    }
    return dst;
}

/*
 * Bounded string equality: @name points into a @limit-byte string table and
 * the comparison stops at the table end (no read past the buffer even if
 * the symbol name is unterminated).
 */
static int str_eq_limited(const char *name, uint64_t limit, const char *want) {
    for (uint64_t i = 0; i < limit; i++) {
        char a = name[i];
        char b = want[i];
        if (a != b) return 0;
        if (a == '\0') return 1;
    }
    return 0;   /* ran out of table without a terminator */
}

/* Print a message through ConOut (Boot Services must still be active). */
static void conout(EFI_SYSTEM_TABLE *st, const CHAR16 *msg) {
    if (st && st->ConOut && st->ConOut->OutputString) {
        st->ConOut->OutputString(st->ConOut, (CHAR16 *)msg);
    }
}

/* FIXED (v4.7.0): hex dump for boot-time diagnostics (memory-map conflicts
 * used to be reported without the offending address). */
static void print_map_entry(EFI_BOOT_SERVICES *bs, EFI_SYSTEM_TABLE *st,
                            uint64_t addr);

static void conout_hex(EFI_SYSTEM_TABLE *st, uint64_t v) {
    CHAR16 buf[19];
    static const CHAR16 hexd[] = L"0123456789abcdef";
    buf[0] = L'0'; buf[1] = L'x';
    for (int i = 0; i < 16; i++) {
        buf[2 + i] = hexd[(v >> (60 - 4 * i)) & 0xF];
    }
    buf[18] = 0;
    conout(st, buf);
}

/* FIXED (v4.7.0): name the firmware memory type that blocks a kernel
 * segment.  A bare EFI_NOT_FOUND left "why can't 16 MiB be allocated?"
 * unanswerable from the serial log. */
static void print_map_entry(EFI_BOOT_SERVICES *bs, EFI_SYSTEM_TABLE *st,
                            uint64_t addr) {
    static EFI_MEMORY_DESCRIPTOR map[512];
    uint64_t size = sizeof(map);
    uint64_t key = 0, dsz = 0;
    uint32_t ver = 0;
    EFI_STATUS s = bs->GetMemoryMap(&size, map, &key, &dsz, &ver);
    if (EFI_ERROR(s)) {
        conout(st, (CHAR16 *)L"       (memory map unavailable)\r\n");
        return;
    }
    uint8_t *p = (uint8_t *)map;
    for (uint64_t off = 0; off + dsz <= size; off += dsz) {
        EFI_MEMORY_DESCRIPTOR *d = (EFI_MEMORY_DESCRIPTOR *)(p + off);
        uint64_t start = d->PhysicalStart;
        uint64_t end = start + (d->NumberOfPages * 4096ULL);
        if (addr >= start && addr < end) {
            conout(st, (CHAR16 *)L"       blocked by memory type ");
            conout_hex(st, d->Type);
            conout(st, (CHAR16 *)L" at ");
            conout_hex(st, start);
            conout(st, (CHAR16 *)L" pages ");
            conout_hex(st, d->NumberOfPages);
            conout(st, (CHAR16 *)L"\r\n");
            return;
        }
    }
    conout(st, (CHAR16 *)L"       (address is in no descriptor)\r\n");
}


/*
 * Copy EFI memory map descriptors into the boot_info array.
 * Pure memory operation: valid before and after ExitBootServices().
 */
static void fill_boot_info_mmap(struct uefi_boot_info *bi,
                                EFI_MEMORY_DESCRIPTOR *map,
                                uint64_t map_size, uint64_t desc_size) {
    uint64_t n = desc_size ? (map_size / desc_size) : 0;
    if (n > UEFI_MMAP_MAX_ENTRIES) n = UEFI_MMAP_MAX_ENTRIES;

    bi->mmap_desc_size = (uint32_t)desc_size;
    bi->mmap_num_entries = (uint32_t)n;

    for (uint64_t i = 0; i < n; i++) {
        EFI_MEMORY_DESCRIPTOR *d =
            (EFI_MEMORY_DESCRIPTOR *)((uint8_t *)map + i * desc_size);
        bi->mmap[i].phys_start = d->PhysicalStart;
        bi->mmap[i].num_pages  = d->NumberOfPages;
        bi->mmap[i].attributes = d->Attribute;
        bi->mmap[i].type       = d->Type;
        bi->mmap[i].pad        = 0;
    }
}

/*
 * Build the bootstrap identity map in the 6 pages @pt_base (physical ==
 * virtual: the firmware runs identity-mapped and the pages are reserved
 * below 1GiB).
 */
static void build_identity_paging(uint64_t pt_base) {
    uint64_t *pml4 = (uint64_t *)(uintptr_t)pt_base;
    uint64_t *pdpt = pml4 + 512;
    uint64_t *pds  = pdpt + 512;   /* four PDs, 4 * 512 entries */

    zero_mem(pml4, PAGE_TABLE_PAGES * PAGE_SIZE_4K);

    for (uint64_t i = 0; i < 4; i++) {
        uint64_t *pd = pds + i * 512;
        pdpt[i] = (uint64_t)(uintptr_t)pd | PTE_PRESENT | PTE_RW;

        for (uint64_t j = 0; j < 512; j++) {
            uint64_t pa = (i << 30) | (j << 21);
            pd[j] = pa | PTE_PRESENT | PTE_RW | PTE_PS;
        }
    }

    pml4[0] = (uint64_t)(uintptr_t)pdpt | PTE_PRESENT | PTE_RW;
}

/* ================================================================
 * UEFI entry point
 * ================================================================ */
EFI_STATUS EFIAPI efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
    EFI_STATUS status;
    EFI_BOOT_SERVICES *BS = SystemTable->BootServices;

    EFI_LOADED_IMAGE_PROTOCOL *LoadedImage = (void *)0;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *SFS = (void *)0;
    EFI_FILE_PROTOCOL *Root = (void *)0;
    EFI_FILE_PROTOCOL *KernelFile = (void *)0;

    Elf64_Ehdr ehdr;
    Elf64_Phdr *phdrs = (void *)0;
    Elf64_Shdr *shdrs = (void *)0;
    Elf64_Sym  *syms  = (void *)0;
    char       *strs  = (void *)0;

    /* FIXED (v4.7.0): uefi_kernel_entry() is declared __attribute__((ms_abi))
     * (arguments in RCX/RDX).  A plain C function pointer generates SysV
     * code (RDI/RSI), so the kernel read a garbage boot magic from RCX and
     * halted with "bad boot magic" even after every loader bug was fixed.
     * The pointer type must carry the same calling convention. */
    void (__attribute__((ms_abi)) *kernel_entry)(uint32_t, void *) = (void *)0;

    struct uefi_boot_info *boot_info = (void *)0;
    EFI_PHYSICAL_ADDRESS boot_info_pa = 0;

    EFI_MEMORY_DESCRIPTOR *mmap = (void *)0;
    uint64_t mmap_size = 0;
    uint64_t mmap_capacity = 0;
    uint64_t mmap_key = 0;
    uint64_t desc_size = 0;
    uint32_t desc_version = 0;

    uint64_t pt_base = 0;
    uint64_t pml4_pa = 0;

    /* Frame buffer description (filled before EBS, consumed by the kernel) */
    int fb_valid = 0;
    uint64_t fb_addr = 0;
    uint32_t fb_width = 0, fb_height = 0, fb_pitch = 0, fb_bpp = 0;
    uint8_t fb_red_ms = 0, fb_red_mp = 0;
    uint8_t fb_green_ms = 0, fb_green_mp = 0;
    uint8_t fb_blue_ms = 0, fb_blue_mp = 0;
    uint8_t fb_pixel_fmt = 0;

    /* ============================================================
     * Step 0: disable the firmware watchdog (long kernel boot)
     * ============================================================ */
    if (BS->SetWatchdogTimer) {
        BS->SetWatchdogTimer(0, 0, 0, (void *)0);
    }

    /* ============================================================
     * Step 1: Get the Loaded Image Protocol
     * ============================================================ */
    status = BS->HandleProtocol(ImageHandle, (EFI_GUID *)&gLoadedImageGuid,
                                (void **)&LoadedImage);
    if (EFI_ERROR(status) || !LoadedImage) {
        conout(SystemTable, (CHAR16 *)L"\r\nERROR: Cannot get LoadedImageProtocol\r\n");
        return status;
    }

    /* ============================================================
     * Step 2: Open the filesystem volume and the kernel file
     * ============================================================ */
    status = BS->HandleProtocol(LoadedImage->DeviceHandle, (EFI_GUID *)&gSfsGuid,
                                (void **)&SFS);
    if (EFI_ERROR(status) || !SFS) {
        conout(SystemTable, (CHAR16 *)L"\r\nERROR: Cannot open filesystem\r\n");
        return status;
    }

    status = SFS->OpenVolume(SFS, &Root);
    if (EFI_ERROR(status) || !Root) {
        conout(SystemTable, (CHAR16 *)L"\r\nERROR: Cannot open root volume\r\n");
        Root = (void *)0;
        return status;
    }

    /* grub-mkrescue places the kernel at \boot\kernel.elf on the ESP. */
    {
        CHAR16 fname[64];
        ascii_to_wide(fname, "\\boot\\kernel.elf");
        status = Root->Open(Root, &KernelFile, fname, EFI_FILE_MODE_READ, 0);
        if (EFI_ERROR(status) || !KernelFile) {
            CHAR16 legacy[64];
            ascii_to_wide(legacy, "\\kernel.elf");
            status = Root->Open(Root, &KernelFile, legacy, EFI_FILE_MODE_READ, 0);
        }
    }
    if (EFI_ERROR(status) || !KernelFile) {
        conout(SystemTable, (CHAR16 *)L"\r\nERROR: Cannot open \\boot\\kernel.elf\r\n");
        KernelFile = (void *)0;
        status = EFI_LOAD_ERROR;
        goto fail;
    }

    /* ============================================================
     * Step 3: Read and validate the ELF header
     * ============================================================ */
    {
        uint64_t fsize = sizeof(Elf64_Ehdr);
        zero_mem(&ehdr, sizeof(ehdr));
        status = KernelFile->Read(KernelFile, &fsize, &ehdr);
        if (EFI_ERROR(status) || fsize != sizeof(Elf64_Ehdr)) {
            conout(SystemTable, (CHAR16 *)L"\r\nERROR: Cannot read kernel ELF header\r\n");
            status = EFI_LOAD_ERROR;
            goto fail;
        }
    }

    if (*(uint32_t *)ehdr.e_ident != ELF_MAGIC ||
        ehdr.e_ident[4] != ELFCLASS64 ||
        ehdr.e_machine != EM_X86_64) {
        conout(SystemTable, (CHAR16 *)L"\r\nERROR: kernel is not a 64-bit x86-64 ELF image\r\n");
        status = EFI_LOAD_ERROR;
        goto fail;
    }
    if (ehdr.e_type != ET_EXEC) {
        /* A PIE/ET_DYN image would need relocation support that this loader
         * deliberately does not implement (the kernel is linked absolute). */
        conout(SystemTable, (CHAR16 *)L"\r\nERROR: kernel ELF is not ET_EXEC (not relocatable)\r\n");
        status = EFI_LOAD_ERROR;
        goto fail;
    }
    if (ehdr.e_phentsize != sizeof(Elf64_Phdr) || ehdr.e_phnum == 0 ||
        ehdr.e_phnum > 64) {
        conout(SystemTable, (CHAR16 *)L"\r\nERROR: kernel ELF has an invalid program header table\r\n");
        status = EFI_LOAD_ERROR;
        goto fail;
    }

    /* ============================================================
     * Step 4: Load every PT_LOAD segment at its link-time address.
     *
     * FIXED (v4.6.0): RPT-§13.2 — the old code fell back to
     * AllocateMaxAddress when AllocateAddress failed and then still jumped
     * to the symbol's link-time address, i.e. into whatever the firmware
     * had put there (wild pointer).  The kernel is linked -fno-pie at
     * 0x100000+ and carries no relocation records, so a different load
     * address is simply not runnable: fail loudly instead.
     * ============================================================ */
    {
        uint64_t phdr_size = (uint64_t)ehdr.e_phentsize * (uint64_t)ehdr.e_phnum;
        if (phdr_size > 0x10000) {
            conout(SystemTable, (CHAR16 *)L"\r\nERROR: kernel ELF program headers too large\r\n");
            status = EFI_LOAD_ERROR;
            goto fail;
        }

        status = BS->AllocatePool(EfiLoaderData, phdr_size, (void **)&phdrs);
        if (EFI_ERROR(status) || !phdrs) {
            conout(SystemTable, (CHAR16 *)L"\r\nERROR: Cannot allocate memory for program headers\r\n");
            phdrs = (void *)0;
            status = EFI_OUT_OF_RESOURCES;
            goto fail;
        }

        status = KernelFile->SetPosition(KernelFile, ehdr.e_phoff);
        if (EFI_ERROR(status)) {
            conout(SystemTable, (CHAR16 *)L"\r\nERROR: Cannot seek to kernel program headers\r\n");
            status = EFI_LOAD_ERROR;
            goto fail;
        }
        {
            uint64_t to_read = phdr_size;
            zero_mem(phdrs, phdr_size);
            status = KernelFile->Read(KernelFile, &to_read, phdrs);
            if (EFI_ERROR(status) || to_read != phdr_size) {
                conout(SystemTable, (CHAR16 *)L"\r\nERROR: Cannot read kernel program headers\r\n");
                status = EFI_LOAD_ERROR;
                goto fail;
            }
        }

        for (uint16_t i = 0; i < ehdr.e_phnum; i++) {
            Elf64_Phdr *ph = &phdrs[i];
            if (ph->p_type != PT_LOAD) continue;
            if (ph->p_memsz == 0) continue;
            if (ph->p_filesz > ph->p_memsz) {
                conout(SystemTable, (CHAR16 *)L"\r\nERROR: kernel segment has filesz > memsz\r\n");
                status = EFI_LOAD_ERROR;
                goto fail;
            }

            if (ph->p_vaddr != ph->p_paddr || ph->p_paddr < PAGE_SIZE_4K ||
                ph->p_paddr + ph->p_memsz > BOOT_IDENTITY_SIZE) {
                conout(SystemTable, (CHAR16 *)L"\r\nERROR: kernel segment is not identity-loadable\r\n");
                status = EFI_LOAD_ERROR;
                goto fail;
            }

            uint64_t pages = (ph->p_memsz + PAGE_SIZE_4K - 1) / PAGE_SIZE_4K;
            EFI_PHYSICAL_ADDRESS alloc_addr = ph->p_paddr;
            status = BS->AllocatePages(AllocateAddress, EfiLoaderData, pages,
                                       &alloc_addr);
            if (EFI_ERROR(status) || alloc_addr != ph->p_paddr) {
                /* FIXED (v4.7.0): name the conflict instead of a bare
                 * "cannot reserve".  OVMF reserves 0x800000-0x900000 as
                 * ACPI NVS; a kernel linked at 1 MiB overlapped it and
                 * this allocation could never succeed.  The kernel is now
                 * linked at 16 MiB (linker.ld). */
                conout(SystemTable, (CHAR16 *)L"\r\nERROR: Cannot reserve kernel segment at its link address (firmware memory map conflict)\r\n");
                conout(SystemTable, (CHAR16 *)L"       segment physical range begins at ");
                conout_hex(SystemTable, ph->p_paddr);
                conout(SystemTable, (CHAR16 *)L", size ");
                conout_hex(SystemTable, ph->p_memsz);
                print_map_entry(BS, SystemTable, ph->p_paddr);
                conout(SystemTable, (CHAR16 *)L"\r\n       rebuild the kernel at a free physical base if this repeats\r\n");
                status = EFI_LOAD_ERROR;
                goto fail;
            }

            /* Zero the whole segment (covers .bss past p_filesz). */
            zero_mem((void *)(uintptr_t)alloc_addr, ph->p_memsz);

            if (ph->p_filesz > 0) {
                status = KernelFile->SetPosition(KernelFile, ph->p_offset);
                if (EFI_ERROR(status)) {
                    conout(SystemTable, (CHAR16 *)L"\r\nERROR: Cannot seek to kernel segment\r\n");
                    status = EFI_LOAD_ERROR;
                    goto fail;
                }
                uint64_t to_read = ph->p_filesz;
                status = KernelFile->Read(KernelFile, &to_read,
                                          (void *)(uintptr_t)alloc_addr);
                if (EFI_ERROR(status) || to_read != ph->p_filesz) {
                    conout(SystemTable, (CHAR16 *)L"\r\nERROR: Cannot read kernel segment data\r\n");
                    status = EFI_LOAD_ERROR;
                    goto fail;
                }
            }
        }
    }

    /* ============================================================
     * Step 5: Resolve "uefi_kernel_entry" from the ELF symbol table.
     *
     * FIXED (v4.6.0): RPT-§13.2 — this used to run AFTER
     * ExitBootServices(), where it called AllocatePool/Read/FreePool on a
     * file handle that had already been closed and NULLed.  It now runs
     * while boot services (and the file) are still usable; only the
     * resolved function pointer survives into the post-EBS world.
     * ============================================================ */
    if (ehdr.e_shoff == 0 || ehdr.e_shnum == 0 ||
        ehdr.e_shentsize != sizeof(Elf64_Shdr) || ehdr.e_shnum > 512) {
        conout(SystemTable, (CHAR16 *)L"\r\nERROR: kernel has no usable section headers\r\n");
        status = EFI_LOAD_ERROR;
        goto fail;
    }
    {
        uint64_t shdr_size = (uint64_t)ehdr.e_shentsize * (uint64_t)ehdr.e_shnum;
        status = BS->AllocatePool(EfiLoaderData, shdr_size, (void **)&shdrs);
        if (EFI_ERROR(status) || !shdrs) {
            conout(SystemTable, (CHAR16 *)L"\r\nERROR: Cannot allocate section header buffer\r\n");
            shdrs = (void *)0;
            status = EFI_OUT_OF_RESOURCES;
            goto fail;
        }
        status = KernelFile->SetPosition(KernelFile, ehdr.e_shoff);
        if (!EFI_ERROR(status)) {
            uint64_t to_read = shdr_size;
            zero_mem(shdrs, shdr_size);
            status = KernelFile->Read(KernelFile, &to_read, shdrs);
        }
        if (EFI_ERROR(status)) {
            conout(SystemTable, (CHAR16 *)L"\r\nERROR: cannot read kernel section headers\r\n");
            status = EFI_LOAD_ERROR;
            goto fail;
        }

        /* Find the symbol table; its string table is identified by sh_link
         * (the old code picked the last SHT_STRTAB in the file, which is
         * .shstrtab and resolved garbage names). */
        Elf64_Shdr *symtab = (void *)0;
        Elf64_Shdr *strtab = (void *)0;
        for (uint16_t i = 0; i < ehdr.e_shnum; i++) {
            if (shdrs[i].sh_type == SHT_SYMTAB && shdrs[i].sh_size != 0) {
                symtab = &shdrs[i];
                if (symtab->sh_link < ehdr.e_shnum &&
                    shdrs[symtab->sh_link].sh_type == SHT_STRTAB) {
                    strtab = &shdrs[symtab->sh_link];
                }
                break;
            }
        }
        if (!symtab || !strtab || symtab->sh_size > 0x100000 ||
            strtab->sh_size > 0x100000) {
            conout(SystemTable, (CHAR16 *)L"\r\nERROR: kernel has no symbol table\r\n");
            status = EFI_LOAD_ERROR;
            goto fail;
        }

        status = BS->AllocatePool(EfiLoaderData, symtab->sh_size, (void **)&syms);
        if (EFI_ERROR(status) || !syms) {
            conout(SystemTable, (CHAR16 *)L"\r\nERROR: Cannot allocate symbol table buffer\r\n");
            syms = (void *)0;
            status = EFI_OUT_OF_RESOURCES;
            goto fail;
        }
        status = BS->AllocatePool(EfiLoaderData, strtab->sh_size, (void **)&strs);
        if (EFI_ERROR(status) || !strs) {
            conout(SystemTable, (CHAR16 *)L"\r\nERROR: Cannot allocate string table buffer\r\n");
            strs = (void *)0;
            status = EFI_OUT_OF_RESOURCES;
            goto fail;
        }

        status = KernelFile->SetPosition(KernelFile, symtab->sh_offset);
        if (!EFI_ERROR(status)) {
            uint64_t to_read = symtab->sh_size;
            status = KernelFile->Read(KernelFile, &to_read, syms);
        }
        if (!EFI_ERROR(status)) {
            status = KernelFile->SetPosition(KernelFile, strtab->sh_offset);
            if (!EFI_ERROR(status)) {
                uint64_t to_read = strtab->sh_size;
                status = KernelFile->Read(KernelFile, &to_read, strs);
            }
        }
        if (EFI_ERROR(status)) {
            conout(SystemTable, (CHAR16 *)L"\r\nERROR: cannot read kernel symbol table\r\n");
            status = EFI_LOAD_ERROR;
            goto fail;
        }

        {
            uint64_t sym_count = symtab->sh_size / sizeof(Elf64_Sym);
            for (uint64_t i = 0; i < sym_count; i++) {
                if (syms[i].st_shndx == 0) continue;            /* undefined */
                if (syms[i].st_value == 0) continue;
                uint8_t type = syms[i].st_info & 0x0F;
                if (type != STT_FUNC && type != STT_NOTYPE) continue;
                if (syms[i].st_name >= strtab->sh_size) continue;
                if (str_eq_limited(strs + syms[i].st_name,
                                   strtab->sh_size - syms[i].st_name,
                                   "uefi_kernel_entry")) {
                    kernel_entry =
                        (void (__attribute__((ms_abi)) *)(uint32_t, void *))
                        (uintptr_t)syms[i].st_value;
                    break;
                }
            }
        }
    }

    if (!kernel_entry) {
        conout(SystemTable, (CHAR16 *)L"\r\nERROR: uefi_kernel_entry symbol not found\r\n");
        status = EFI_LOAD_ERROR;
        goto fail;
    }

    /* The kernel file is no longer needed.  Close it now (before EBS) and
     * make sure no error path can close it a second time.
     *
     * FIXED (v4.6.0): RPT-§13.2 — the root volume handle is closed here as
     * well, i.e. *before* the memory map is sampled, because closing a file
     * handle frees pool memory and therefore changes the map key that
     * ExitBootServices() validates.  Closing after GetMemoryMap() would
     * guarantee a first EBS failure. */
    KernelFile->Close(KernelFile);
    KernelFile = (void *)0;
    if (Root) {
        Root->Close(Root);
        Root = (void *)0;
    }

    /* ============================================================
     * Step 6: Get GOP framebuffer info (Boot Services active)
     * ============================================================ */
    {
        EFI_GRAPHICS_OUTPUT_PROTOCOL *GOP = (void *)0;
        status = BS->HandleProtocol(ImageHandle, (EFI_GUID *)&gGopGuid,
                                    (void **)&GOP);
        if (EFI_ERROR(status) || !GOP) {
            status = BS->LocateProtocol((EFI_GUID *)&gGopGuid, (void *)0,
                                        (void **)&GOP);
        }

        if (!EFI_ERROR(status) && GOP && GOP->Mode && GOP->Mode->Info) {
            EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info = GOP->Mode->Info;
            fb_addr = GOP->Mode->FrameBufferBase;
            fb_width = info->HorizontalResolution;
            fb_height = info->VerticalResolution;
            fb_pixel_fmt = (uint8_t)info->PixelFormat;

            uint32_t mask_or = 0;

            if (info->PixelFormat == PixelRedGreenBlueReserved8BitPerColor) {
                fb_bpp = 32;
                fb_red_ms = 8; fb_red_mp = 0;
                fb_green_ms = 8; fb_green_mp = 8;
                fb_blue_ms = 8; fb_blue_mp = 16;
                mask_or = 0x00FFFFFF;
            } else if (info->PixelFormat == PixelBlueGreenRedReserved8BitPerColor) {
                fb_bpp = 32;
                fb_blue_ms = 8; fb_blue_mp = 0;
                fb_green_ms = 8; fb_green_mp = 8;
                fb_red_ms = 8; fb_red_mp = 16;
                mask_or = 0x00FFFFFF;
            } else if (info->PixelFormat == PixelBitMask) {
                EFI_PIXEL_BITMASK *bm = &info->PixelInformation;
                uint32_t mask;

                mask = bm->RedMask;
                fb_red_mp = 0; while (mask && !(mask & 1)) { fb_red_mp++; mask >>= 1; }
                fb_red_ms = 0; while (mask & 1) { fb_red_ms++; mask >>= 1; }
                mask = bm->GreenMask;
                fb_green_mp = 0; while (mask && !(mask & 1)) { fb_green_mp++; mask >>= 1; }
                fb_green_ms = 0; while (mask & 1) { fb_green_ms++; mask >>= 1; }
                mask = bm->BlueMask;
                fb_blue_mp = 0; while (mask && !(mask & 1)) { fb_blue_mp++; mask >>= 1; }
                fb_blue_ms = 0; while (mask & 1) { fb_blue_ms++; mask >>= 1; }

                /*
                 * FIXED (v4.6.0): RPT-§13.2 — BitsPerPixel is not a field
                 * of EFI_GRAPHICS_OUTPUT_MODE_INFORMATION; the old code
                 * hard-coded 32 and therefore computed a 4-byte pitch for
                 * a 24bpp PixelBitMask mode (rows shifted by 25%).  Derive
                 * the pixel size from the highest used mask bit instead.
                 */
                mask_or = bm->RedMask | bm->GreenMask | bm->BlueMask;
                if (mask_or == 0) {
                    fb_bpp = 32;
                } else {
                    uint32_t hi = 0;
                    while (mask_or) { hi++; mask_or >>= 1; }
                    fb_bpp = (hi + 7) & ~7u;
                    if (fb_bpp < 8 || fb_bpp > 32) fb_bpp = 32;
                }
            } else {
                /* PixelBltOnly: no linear frame buffer. */
                fb_valid = 0;
            }

            if (fb_width && fb_height && fb_bpp) {
                fb_pitch = info->PixelsPerScanLine * (fb_bpp / 8);
                fb_valid = 1;
            }

            /* Pitch sanity: at least one full row of pixels. */
            if (fb_pitch < fb_width * (fb_bpp / 8)) {
                fb_bpp = 32;
                fb_pitch = info->PixelsPerScanLine * 4;
            }

            /*
             * The kernel can only draw through the shared 0..1GiB window
             * (see KERNEL_IDENTITY_LIMIT).  GOP frame buffers usually sit
             * above 1GiB (e.g. 0xFD000000 under OVMF); passing such an
             * address would make the console page-fault the moment the
             * first user address space is active.  Degrade honestly.
             */
            if (fb_addr < PAGE_SIZE_4K ||
                fb_addr + (uint64_t)fb_pitch * fb_height > KERNEL_IDENTITY_LIMIT) {
                conout(SystemTable, (CHAR16 *)L"\r\nWARNING: GOP framebuffer is outside the kernel identity window; using serial console\r\n");
                fb_valid = 0;
            }
        }
    }

    /* ============================================================
     * Step 7: Reserve boot_info, the page tables and the memory-map
     *         buffer.  All of it must live below 1GiB.
     *
     * FIXED (v4.6.0): RPT-§13.2 — the page tables used to be written to
     * hard-coded physical 0x7000/0x8000/0x9000, which the firmware may
     * hand out to anything; they are now allocated through Boot Services
     * (AllocateMaxAddress, capped below 1GiB) so they are guaranteed to be
     * free, 4KiB-aligned, page-table-sized and reserved from the kernel's
     * point of view (EfiLoaderData is never handed to the buddy allocator).
     * ============================================================ */
    {
        uint64_t bi_pages =
            (sizeof(struct uefi_boot_info) + PAGE_SIZE_4K - 1) / PAGE_SIZE_4K;
        boot_info_pa = KERNEL_IDENTITY_LIMIT - PAGE_SIZE_4K;
        status = BS->AllocatePages(AllocateMaxAddress, EfiLoaderData, bi_pages,
                                   &boot_info_pa);
        if (EFI_ERROR(status) || boot_info_pa + bi_pages * PAGE_SIZE_4K >
                                KERNEL_IDENTITY_LIMIT) {
            conout(SystemTable, (CHAR16 *)L"\r\nERROR: Cannot allocate boot_info below 1GiB\r\n");
            status = EFI_OUT_OF_RESOURCES;
            goto fail;
        }
        boot_info = (struct uefi_boot_info *)(uintptr_t)boot_info_pa;
        zero_mem(boot_info, sizeof(struct uefi_boot_info));
        boot_info->magic = UEFI_BOOT_MAGIC;
        boot_info->version = 1;

        pt_base = KERNEL_IDENTITY_LIMIT - PAGE_SIZE_4K;
        status = BS->AllocatePages(AllocateMaxAddress, EfiLoaderData,
                                   PAGE_TABLE_PAGES, &pt_base);
        if (EFI_ERROR(status) ||
            (pt_base & (PAGE_SIZE_4K - 1)) != 0 ||
            pt_base + PAGE_TABLE_PAGES * PAGE_SIZE_4K > KERNEL_IDENTITY_LIMIT) {
            conout(SystemTable, (CHAR16 *)L"\r\nERROR: Cannot allocate page tables below 1GiB\r\n");
            status = EFI_OUT_OF_RESOURCES;
            goto fail;
        }
        pml4_pa = pt_base;
    }

    /* Memory map: size query, allocate the buffer once, then take the
     * authoritative map.  The buffer is kept for the EBS retry loop (which
     * must not allocate) and freed by the OS afterwards (it is loader
     * data). */
    status = BS->GetMemoryMap(&mmap_size, (void *)0, &mmap_key, &desc_size,
                              &desc_version);
    /* FIXED (v4.7.0): EFI status codes carry bit 63 on error, and the
     * BUFFER_TOO_SMALL returned by real firmware is 0x8000000000000005.
     * Comparing against the bare 5 made every size query "fail".  The
     * check now accepts the encoded value (and, defensively, a firmware
     * that returns the unencoded one). */
    if (status != EFI_BUFFER_TOO_SMALL && status != 5ULL) {
        conout(SystemTable, (CHAR16 *)L"\r\nERROR: GetMemoryMap (size query) failed\r\n");
        status = EFI_LOAD_ERROR;
        goto fail;
    }
    if (desc_size < sizeof(EFI_MEMORY_DESCRIPTOR) || desc_size > 4096) {
        conout(SystemTable, (CHAR16 *)L"\r\nERROR: GetMemoryMap reported an invalid descriptor size\r\n");
        status = EFI_LOAD_ERROR;
        goto fail;
    }

    /* Slack for the descriptor for the buffer itself plus firmware growth:
     * the retry loop must never need another allocation. */
    mmap_capacity = mmap_size + 16384;
    status = BS->AllocatePool(EfiLoaderData, mmap_capacity, (void **)&mmap);
    if (EFI_ERROR(status) || !mmap) {
        conout(SystemTable, (CHAR16 *)L"\r\nERROR: Cannot allocate memory map buffer\r\n");
        mmap = (void *)0;
        status = EFI_OUT_OF_RESOURCES;
        goto fail;
    }

    {
        uint64_t sz = mmap_capacity;
        status = BS->GetMemoryMap(&sz, mmap, &mmap_key, &desc_size,
                                  &desc_version);
        if (EFI_ERROR(status)) {
            conout(SystemTable, (CHAR16 *)L"\r\nERROR: GetMemoryMap failed\r\n");
            status = EFI_LOAD_ERROR;
            goto fail;
        }
        mmap_size = sz;
    }

    /* ============================================================
     * Step 8: Fill boot_info (memory copy only; no boot services)
     * ============================================================ */
    fill_boot_info_mmap(boot_info, mmap, mmap_size, desc_size);
    boot_info->mmap_key = mmap_key;

    boot_info->fb_valid           = (uint8_t)fb_valid;
    boot_info->fb_addr            = fb_addr;
    boot_info->fb_width           = fb_width;
    boot_info->fb_height          = fb_height;
    boot_info->fb_pitch           = fb_pitch;
    boot_info->fb_bpp             = fb_bpp;
    boot_info->fb_red_mask_size   = fb_red_ms;
    boot_info->fb_red_mask_pos    = fb_red_mp;
    boot_info->fb_green_mask_size = fb_green_ms;
    boot_info->fb_green_mask_pos  = fb_green_mp;
    boot_info->fb_blue_mask_size  = fb_blue_ms;
    boot_info->fb_blue_mask_pos   = fb_blue_mp;
    boot_info->fb_pixel_format    = fb_pixel_fmt;

    /* ============================================================
     * Step 9: Build the bootstrap page tables (they are already reserved).
     * ============================================================ */
    build_identity_paging(pt_base);

    /* The loader's own code, stack and data must be reachable through the
     * new CR3.  Everything below 4GiB is; refuse to switch otherwise. */
    if ((uint64_t)(uintptr_t)&status >= BOOT_IDENTITY_SIZE ||
        (uint64_t)(uintptr_t)&efi_main >= BOOT_IDENTITY_SIZE) {
        conout(SystemTable, (CHAR16 *)L"\r\nERROR: loader code/stack is above 4GiB; cannot install identity map\r\n");
        status = EFI_LOAD_ERROR;
        goto fail;
    }

    /* ============================================================
     * Step 10: ExitBootServices() with a map-key retry loop.
     *
     * FIXED (v4.6.0): RPT-§13.2 — the retry loop used to call
     * AllocatePool/FreePool (which invalidates the very map key it is
     * trying to obtain) and the old error paths closed NULL handles.  The
     * loop below only re-reads the map into the existing buffer, refreshes
     * boot_info from it (plain memory copy) and retries.  No allocation,
     * no free, no handle use.
     * ============================================================ */
    status = BS->ExitBootServices(ImageHandle, mmap_key);
    for (int attempt = 0; EFI_ERROR(status) && attempt < 4; attempt++) {
        uint64_t sz = mmap_capacity;
        EFI_STATUS mstatus = BS->GetMemoryMap(&sz, mmap, &mmap_key,
                                              &desc_size, &desc_version);
        if (EFI_ERROR(mstatus) || desc_size < sizeof(EFI_MEMORY_DESCRIPTOR)) {
            conout(SystemTable, (CHAR16 *)L"\r\nERROR: ExitBootServices failed and the memory map cannot be refreshed\r\n");
            return mstatus;
        }
        mmap_size = sz;
        /* Keep the kernel's copy of the map in sync with the key we are
         * about to present (pure memory write). */
        fill_boot_info_mmap(boot_info, mmap, mmap_size, desc_size);
        boot_info->mmap_key = mmap_key;
        status = BS->ExitBootServices(ImageHandle, mmap_key);
    }
    if (EFI_ERROR(status)) {
        /* Still pre-EBS: ConOut is legal here. */
        conout(SystemTable, (CHAR16 *)L"\r\nERROR: ExitBootServices failed after retries\r\n");
        return status;
    }

    /* ============================================================
     * Step 11: Post-EBS hand-off.
     *
     * Boot Services are gone: no allocation, no handle use, no output.
     * Mask maskable interrupts (the firmware may have left its timer
     * running; our IDT is not installed yet) and install the identity map
     * that was built above.  Everything after this point runs from memory
     * that the new page table maps.
     * ============================================================ */
    asm volatile ("cli" ::: "memory");
    asm volatile ("mov %0, %%cr3" : : "r"(pml4_pa) : "memory");

    kernel_entry(UEFI_BOOT_MAGIC, boot_info);

    /* Should never return. */
    for (;;) {
        asm volatile ("hlt");
    }

fail:
    /* Every error path above runs with Boot Services still active. */
    if (KernelFile) KernelFile->Close(KernelFile);
    if (Root) Root->Close(Root);
    if (syms) BS->FreePool(syms);
    if (strs) BS->FreePool(strs);
    if (shdrs) BS->FreePool(shdrs);
    if (phdrs) BS->FreePool(phdrs);
    return status;
}

/* ================================================================
 * PE/COFF base-relocation anchor.
 *
 * A UEFI application must be a relocatable PE32+ image: the firmware loads
 * it at an arbitrary physical address and then applies every entry of the
 * PE .reloc section.  This loader only reaches its static data through
 * PC-relative code (-fpic), so without a deliberate absolute pointer the
 * linker would record no base relocations at all, and scripts/elf2efi.py
 * would (correctly) refuse to emit an image whose .reloc section is empty.
 * This pointer is exactly that relocation: it lands in .data.rel.ro and
 * always yields one R_X86_64_RELATIVE entry, which the converter turns into
 * a DIR64 PE base relocation.  The loader never dereferences it.
 * ================================================================ */
static const uint64_t g_uefi_reloc_anchor_value = 0x4155524F52412D57ULL;
__attribute__((used, visibility("hidden")))
const void *const g_uefi_reloc_anchor =
    (const void *)&g_uefi_reloc_anchor_value;
