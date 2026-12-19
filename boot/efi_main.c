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
#include "sb_sha256.h"
#include "sb_verify.h"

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

/* L1: one entry of .rela.dyn (R_X86_64_RELATIVE in a PIE kernel). */
typedef struct {
    uint64_t r_offset;
    uint64_t r_info;
    int64_t  r_addend;
} __attribute__((packed)) Elf64_Rela;

#define KERNEL_LINK_BASE   0x2000000ULL   /* must match linker.ld */
#define R_X86_64_RELATIVE  8

/* ================================================================
 * Page table constants (matching the kernel's expectations)
 * ================================================================ */
#define PAGE_SIZE_4K    0x1000ULL
#define PAGE_SIZE_2M    0x200000ULL
#define PTE_PRESENT     0x001ULL
#define PTE_RW          0x002ULL
#define PTE_PWT         0x008ULL  /* write-through (MMIO framebuffer) */
#define PTE_PS          0x080ULL  /* 2MB page size */
#define PTE_NX          (1ULL << 63)  /* no-execute (EFER.NXE enabled before the CR3 switch) */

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

/* M9: the kernel maps physical 0..4 GiB a second time at this virtual base
 * (kernel/pagetable.h KERNEL_WINDOW_BASE).  Runtime code/data above the
 * 1 GiB identity map is reached through this window, so the handoff works
 * with 4 GiB of RAM instead of degrading to "runtime services disabled". */
#define KERNEL_RT_WINDOW_BASE  0xFFFF808000000000ULL
#define KERNEL_RT_WINDOW_SIZE  0x100000000ULL          /* 4 GiB */

/*
 * Bootstrap identity map built here: 0..4GiB with 2MiB pages.
 * PDPT[0] (0..1GiB) has exactly the shape the kernel expects
 * (PDPT[0] -> PD -> 2MiB pages).  PDPT[1..3] exist only so that the loader
 * can keep executing (and reach boot_info / its own stack) from firmware
 * memory until the kernel has built its own tables; the kernel never
 * copies them into a process address space.
 */
#define BOOT_IDENTITY_SIZE     0x100000000ULL  /* 4 GiB */
/*
 * FIXED (v4.7.9): the page tables now also map the GOP linear framebuffer
 * into the kernel half (PML4[256]) so the kernel console survives exec().
 * Layout below: PML4 + identity PDPT + 4 identity PDs + framebuffer PDPT +
 * framebuffer PD (+ slack).
 */
#define PAGE_TABLE_PAGES       10ULL
/*
 * FIXED (v4.7.9): PML4[256]'s base is 256 << 39 = 0xFFFF800000000000.
 * (The first draft of this constant was 0xFFFFFF8000000000, which is
 * PML4[511]; the page tables were populated at index 256 but the kernel was
 * handed a PML4[511] address, so its first framebuffer write page-faulted.)
 */
#define FB_VA_BASE             0xFFFF800000000000ULL  /* PML4[256] */
#define FB_MAX_SIZE            0x40000000ULL          /* one 1 GiB PD covers it */

/* UEFI error code: EFI_SECURITY_VIOLATION = ENCODE_ERROR(26).  boot/uefi.h
 * defines the bare value 26; this is the bit-63-encoded status the loader
 * returns, so name it differently and do not shadow the header's macro. */
#define EFI_STATUS_SECURITY_VIOLATION 0x800000000000001AULL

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
static const EFI_GUID gFileInfoGuid = EFI_FILE_INFO_GUID;

static const EFI_GUID gSfsGuid =
    {0x964E5B22, 0x6459, 0x11D2, {0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}};

/* The UEFI global variable namespace: SecureBoot, SetupMode, PK, KEK and the
 * AuroraDbxRev marker all live here (db/dbx use their own image-security
 * GUID, see gImageSecurityDbGuid below). */
static const EFI_GUID gGlobalVariableGuid =
    {0x8BE4DF61, 0x93CA, 0x11D2, {0xAA, 0x0D, 0x00, 0xE0, 0x98, 0x03, 0x2B, 0x8C}};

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


/* ================================================================
 * ACPI handoff (FIXED v4.7.8)
 *
 * The kernel keeps exactly one identity window (0..1 GiB) and parses ACPI
 * only through physical addresses inside it.  Under GRUB the RSDP arrives in
 * a Multiboot2 tag; this loader had no such channel at all, so a UEFI boot
 * through BOOTX64.EFI ran with no ACPI: no MADT (one CPU even with -smp 4)
 * and no S5 shutdown.
 *
 * The RSDP is published in the EFI configuration table.  Two cases:
 *   - RSDP, root table and MADT all live below 1 GiB  -> pass the RSDP as is;
 *   - otherwise                                       -> copy the RSDP, a
 *     one-entry root table (XSDT) and the MADT into loader memory below
 *     1 GiB, fix up the addresses and recompute the checksums.
 * The kernel then just calls acpi_adopt_rsdp() on whatever we publish.
 * ================================================================ */
static const EFI_GUID gAcpi20TableGuid =
    {0x8868E871, 0xE4F1, 0x11D3, {0xBC, 0x22, 0x00, 0x80, 0xC7, 0x3C, 0x88, 0x81}};
static const EFI_GUID gAcpi10TableGuid =
    {0xEB9A9E24, 0xE4F1, 0x11D3, {0xBC, 0x22, 0x00, 0x80, 0xC7, 0x3C, 0x88, 0x81}};

struct acpi_hdr_l {
    char     sig[4];
    uint32_t length;
    uint8_t  revision;
    uint8_t  checksum;
    char     oem[6];
    char     oem_table[8];
    uint32_t oem_rev;
    char     creator[4];
    uint32_t creator_rev;
} __attribute__((packed));

struct rsdp_v1_l {
    char     sig[8];
    uint8_t  checksum;
    char     oem[6];
    uint8_t  revision;
    uint32_t rsdt;
} __attribute__((packed));

struct rsdp_v2_l {
    struct rsdp_v1_l v1;
    uint32_t length;
    uint64_t xsdt;
    uint8_t  xchecksum;
    uint8_t  reserved[3];
} __attribute__((packed));

static int guid_is(const EFI_GUID *a, const EFI_GUID *b) {
    const uint8_t *x = (const uint8_t *)a;
    const uint8_t *y = (const uint8_t *)b;
    for (int i = 0; i < 16; i++) if (x[i] != y[i]) return 0;
    return 1;
}

static uint8_t sum8(const void *p, uint32_t len) {
    const uint8_t *b = (const uint8_t *)p;
    uint8_t s = 0;
    for (uint32_t i = 0; i < len; i++) s = (uint8_t)(s + b[i]);
    return s;
}

/* Locate the RSDP through the EFI configuration table. */
static void *find_rsdp(EFI_SYSTEM_TABLE *st) {
    if (!st || !st->ConfigurationTable) return (void *)0;
    for (uint64_t i = 0; i < st->NumberOfTableEntries; i++) {
        EFI_CONFIGURATION_TABLE *e = &st->ConfigurationTable[i];
        if (guid_is(&e->VendorGuid, &gAcpi20TableGuid) ||
            guid_is(&e->VendorGuid, &gAcpi10TableGuid)) {
            return e->VendorTable;
        }
    }
    return (void *)0;
}

/* Is [pa, pa+len) usable by the kernel (below 1 GiB, sane length)? */
static int table_below_limit(uint64_t pa, uint32_t len) {
    if (pa == 0 || len < sizeof(struct acpi_hdr_l) || len > 0x100000u) return 0;
    return pa + (uint64_t)len <= KERNEL_IDENTITY_LIMIT;
}

/* Validate an SDT: length sane, inside the window, checksum zero. */
static int sdt_ok(uint64_t pa, uint32_t *len_out) {
    if (pa == 0 || pa + sizeof(struct acpi_hdr_l) > KERNEL_IDENTITY_LIMIT) return 0;
    struct acpi_hdr_l *h = (struct acpi_hdr_l *)(uintptr_t)pa;
    if (h->length < sizeof(struct acpi_hdr_l) || h->length > 0x100000u) return 0;
    if (!table_below_limit(pa, h->length)) return 0;
    if (sum8(h, h->length) != 0) return 0;
    if (len_out) *len_out = h->length;
    return 1;
}

/*
 * Debug switch: force the relocation path even when the firmware keeps the
 * tables below 1 GiB.  OVMF does keep them low, so this is the only way to
 * exercise (and prove) the copy/checksum path on a normal test box.  Build
 * with -DLOADER_FORCE_ACPI_RELOC=1 to enable.
 */
#ifndef LOADER_FORCE_ACPI_RELOC
#define LOADER_FORCE_ACPI_RELOC 0
#endif

struct acpi_handoff {
    uint64_t rsdp;      /* physical address published to the kernel */
    uint32_t copied;    /* 1 = loader-built copy */
    uint32_t madt_ok;   /* 1 = MADT is reachable by the kernel */
};

/*
 * Find the MADT entry inside the root table.  Returns its physical address
 * (or 0).  *root_len receives the root table length.
 */
static uint64_t find_table(uint64_t root_pa, int use_xsdt, uint32_t root_len,
                           const char sig[4]) {
    const uint8_t *base = (const uint8_t *)(uintptr_t)root_pa;
    if (root_len < sizeof(struct acpi_hdr_l) + (use_xsdt ? 8 : 4)) return 0;
    int n = (int)((root_len - sizeof(struct acpi_hdr_l)) / (use_xsdt ? 8 : 4));
    if (n > 256) n = 256;
    for (int i = 0; i < n; i++) {
        uint64_t e = use_xsdt
            ? ((const uint64_t *)(base + sizeof(struct acpi_hdr_l)))[i]
            : (uint64_t)((const uint32_t *)(base + sizeof(struct acpi_hdr_l)))[i];
        uint32_t len = 0;
        /* FIXED (v4.14.0): P3 — validate the entry BEFORE dereferencing it.
         * The old high-address branch went straight to h->length for an
         * arbitrary 64-bit e, and e + sizeof() could wrap back into the low
         * window (where sdt_ok() then read the wild address).  The loader
         * only has a validated identity map for the first 4 GiB
         * (BOOT_IDENTITY_SIZE); anything outside that window is skipped. */
        if (e < PAGE_SIZE_4K || e >= BOOT_IDENTITY_SIZE) continue;
        if (e + sizeof(struct acpi_hdr_l) > KERNEL_IDENTITY_LIMIT) {
            /* Out of the kernel window but inside the loader's 4 GiB map:
             * still inspectable from the loader. */
            struct acpi_hdr_l *h = (struct acpi_hdr_l *)(uintptr_t)e;
            if (h->length < sizeof(struct acpi_hdr_l) || h->length > 0x100000u) continue;
            if (e + h->length > BOOT_IDENTITY_SIZE) continue;
            if (sum8(h, h->length) != 0) continue;
            if (h->sig[0] == sig[0] && h->sig[1] == sig[1] &&
                h->sig[2] == sig[2] && h->sig[3] == sig[3])
                return e;
            continue;
        }
        if (!sdt_ok(e, &len)) continue;
        struct acpi_hdr_l *h = (struct acpi_hdr_l *)(uintptr_t)e;
        if (h->sig[0] == sig[0] && h->sig[1] == sig[1] &&
            h->sig[2] == sig[2] && h->sig[3] == sig[3])
            return e;
    }
    return 0;
}

/* Copy @len bytes from @src into freshly allocated pages below 1 GiB. */
static void *alloc_low(EFI_BOOT_SERVICES *bs, uint64_t bytes) {
    uint64_t pages = (bytes + PAGE_SIZE_4K - 1) / PAGE_SIZE_4K;
    uint64_t addr = KERNEL_IDENTITY_LIMIT - PAGE_SIZE_4K;
    EFI_STATUS st = bs->AllocatePages(AllocateMaxAddress, EfiLoaderData,
                                      pages, &addr);
    if (EFI_ERROR(st) || addr + pages * PAGE_SIZE_4K > KERNEL_IDENTITY_LIMIT)
        return (void *)0;
    zero_mem((void *)(uintptr_t)addr, pages * PAGE_SIZE_4K);
    return (void *)(uintptr_t)addr;
}

static struct acpi_handoff acpi_prepare(EFI_BOOT_SERVICES *bs,
                                        uint64_t rsdp_pa) {
    struct acpi_handoff r = {0, 0, 0};
    if (!rsdp_pa) return r;

    /* The loader can read any physical address (firmware page tables). */
    struct rsdp_v1_l *r1 = (struct rsdp_v1_l *)(uintptr_t)rsdp_pa;
    if (r1->sig[0] != 'R' || r1->sig[1] != 'S' || r1->sig[2] != 'D' ||
        r1->sig[3] != ' ' || r1->sig[4] != 'P' || r1->sig[5] != 'T' ||
        r1->sig[6] != 'R' || r1->sig[7] != ' ') {
        return r;
    }
    if (sum8(r1, 20) != 0) return r;

    uint32_t rsdp_len = 20;
    uint64_t xsdt = 0, rsdt = r1->rsdt;
    if (r1->revision >= 2) {
        struct rsdp_v2_l *r2 = (struct rsdp_v2_l *)(uintptr_t)rsdp_pa;
        if (r2->length >= 36 && r2->length <= 4096) {
            rsdp_len = 36;
            xsdt = r2->xsdt;
            if (sum8(r2, rsdp_len) != 0) return r;
        }
    }

    /* Pick the root table (XSDT preferred) and find the MADT in it. */
    uint32_t root_len = 0;
    int use_xsdt = 0;
    uint64_t root = 0;
    if (xsdt && sdt_ok(xsdt, &root_len)) { root = xsdt; use_xsdt = 1; }
    else if (rsdt && sdt_ok(rsdt, &root_len)) { root = rsdt; use_xsdt = 0; }
    else {
        uint32_t tmp = 0;
        /* FIXED (v4.14.0): P3 — this fallback used to dereference xsdt/rsdt
         * before any range check (same high-address class as find_table).
         * Require the root table to be inside the loader's 4 GiB window. */
        if (xsdt && xsdt >= PAGE_SIZE_4K && xsdt < BOOT_IDENTITY_SIZE) {
            struct acpi_hdr_l *h = (struct acpi_hdr_l *)(uintptr_t)xsdt;
            if (h->length >= 36 && h->length <= 0x100000u &&
                xsdt + h->length <= BOOT_IDENTITY_SIZE) {
                root = xsdt; use_xsdt = 1; root_len = h->length;
            }
        }
        if (!root && rsdt && rsdt >= PAGE_SIZE_4K && rsdt < BOOT_IDENTITY_SIZE) {
            struct acpi_hdr_l *h = (struct acpi_hdr_l *)(uintptr_t)rsdt;
            if (h->length >= 36 && h->length <= 0x100000u &&
                rsdt + h->length <= BOOT_IDENTITY_SIZE) {
                root = rsdt; use_xsdt = 0; root_len = h->length;
            }
        }
        (void)tmp;
    }
    if (!root) return r;

    uint64_t madt = find_table(root, use_xsdt, root_len, "APIC");
    uint64_t fadt = find_table(root, use_xsdt, root_len, "FACP");
    if (!madt) return r;

    /* Case 1: everything is already inside the kernel window. */
    int rsdp_low = table_below_limit(rsdp_pa, rsdp_len);
    int root_low = table_below_limit(root, root_len);
    struct acpi_hdr_l *mh = (struct acpi_hdr_l *)(uintptr_t)madt;
    int madt_low = table_below_limit(madt, mh->length);
    if (rsdp_low && root_low && madt_low && !LOADER_FORCE_ACPI_RELOC) {
        r.rsdp = rsdp_pa;
        r.copied = 0;
        r.madt_ok = 1;
        return r;
    }

    /* Case 2: relocate RSDP + a small XSDT + MADT (+FADT when present). */
    uint32_t madt_len = mh->length;
    void *madt_copy = alloc_low(bs, madt_len);
    uint32_t xsdt_entries = 1;
    uint32_t fadt_len = 0;
    void *fadt_copy = (void *)0;
    if (fadt) {
        struct acpi_hdr_l *fh = (struct acpi_hdr_l *)(uintptr_t)fadt;
        if (fh->length >= sizeof(struct acpi_hdr_l) && fh->length <= 0x100000u) {
            fadt_copy = alloc_low(bs, fh->length);
            if (fadt_copy) { fadt_len = fh->length; xsdt_entries = 2; }
        }
    }
    void *xsdt_copy = alloc_low(bs, sizeof(struct acpi_hdr_l) + xsdt_entries * 8);
    void *rsdp_copy = alloc_low(bs, 36);
    if (!madt_copy || !xsdt_copy || !rsdp_copy) return r;

    for (uint32_t i = 0; i < madt_len; i++)
        ((uint8_t *)madt_copy)[i] = ((const uint8_t *)(uintptr_t)madt)[i];
    if (fadt_copy) {
        for (uint32_t i = 0; i < fadt_len; i++)
            ((uint8_t *)fadt_copy)[i] = ((const uint8_t *)(uintptr_t)fadt)[i];
    }

    struct acpi_hdr_l *xh = (struct acpi_hdr_l *)xsdt_copy;
    xh->sig[0] = 'X'; xh->sig[1] = 'S'; xh->sig[2] = 'D'; xh->sig[3] = 'T';
    xh->length = sizeof(struct acpi_hdr_l) + xsdt_entries * 8;
    xh->revision = 1;
    xh->checksum = 0;
    for (int i = 0; i < 6; i++) xh->oem[i] = 'A';
    for (int i = 0; i < 8; i++) xh->oem_table[i] = 'A';
    for (int i = 0; i < 4; i++) xh->creator[i] = 'A';
    xh->oem_rev = 0;
    xh->creator_rev = 0;
    {
        uint64_t *ent = (uint64_t *)((uint8_t *)xsdt_copy + sizeof(struct acpi_hdr_l));
        ent[0] = (uint64_t)(uintptr_t)madt_copy;
        if (xsdt_entries > 1) ent[1] = (uint64_t)(uintptr_t)fadt_copy;
    }
    xh->checksum = (uint8_t)(0 - sum8(xh, xh->length));

    struct rsdp_v2_l *rc = (struct rsdp_v2_l *)rsdp_copy;
    for (int i = 0; i < 8; i++) rc->v1.sig[i] = r1->sig[i];
    for (int i = 0; i < 6; i++) rc->v1.oem[i] = r1->oem[i];
    rc->v1.revision = 2;
    rc->v1.rsdt = 0;
    rc->v1.checksum = 0;
    rc->length = 36;
    rc->xsdt = (uint64_t)(uintptr_t)xsdt_copy;
    rc->xchecksum = 0;
    rc->reserved[0] = rc->reserved[1] = rc->reserved[2] = 0;
    rc->v1.checksum = (uint8_t)(0 - sum8(&rc->v1, 20));
    rc->xchecksum = (uint8_t)(0 - sum8(rc, 36));

    r.rsdp = (uint64_t)(uintptr_t)rsdp_copy;
    r.copied = 1;
    r.madt_ok = 1;
    return r;
}

/* ================================================================
 * Kernel image location (FIXED v4.7.9): multi-ESP / multi-path fallback
 *
 * The loader used to open only the volume that loaded it (LoadedImage->
 * DeviceHandle) and try exactly two paths.  On real machines the kernel may
 * legitimately live on a second ESP, in the loader's own directory, or under
 * one of the common layout names, so every SimpleFileSystem volume is
 * enumerated and an ordered candidate list is tried on each.
 * ================================================================ */
#define KERNEL_CANDIDATE_MAX 10
#define KERNEL_PATH_MAX      96

/* Copy the directory part of the loader's own device-path file node:
 * "\EFI\BOOT\BOOTX64.EFI" -> "\EFI\BOOT\".  Returns 1 on success. */
static int loader_dir_from_device_path(void *file_path, char *out, uint64_t cap) {
    const uint8_t *node = (const uint8_t *)file_path;
    if (!node || !out || cap < 2) return 0;

    for (int guard = 0; guard < 64; guard++) {
        uint8_t type = node[0];
        uint8_t subtype = node[1];
        uint16_t len = (uint16_t)((uint16_t)node[2] | ((uint16_t)node[3] << 8));
        if (len < 4) break;
        if (type == 0x7F) break;                     /* end of device path */

        if (type == 4 && subtype == 4) {             /* MEDIA_FILEPATH_DP */
            const CHAR16 *name = (const CHAR16 *)(const void *)(node + 4);
            uint64_t nchars = (len - 4u) / 2u;
            uint64_t last_sep = 0;
            for (uint64_t i = 0; i < nchars && name[i]; i++) {
                if (name[i] == (CHAR16)'\\') last_sep = i;
            }
            if (last_sep == 0 || last_sep + 1 >= cap) return 0;
            for (uint64_t i = 0; i <= last_sep; i++) {
                if (name[i] < 0x20 || name[i] > 0x7E) return 0;
                out[i] = (char)name[i];
            }
            out[last_sep + 1] = '\0';
            return 1;
        }
        node += len;
    }
    return 0;
}

/* dst = a + b, bounded; returns the resulting length. */
static uint64_t str_copy_cat(char *dst, const char *a, const char *b, uint64_t cap) {
    uint64_t n = 0;
    if (cap == 0) return 0;
    while (a && *a && n + 1 < cap) dst[n++] = *a++;
    while (b && *b && n + 1 < cap) dst[n++] = *b++;
    dst[n] = '\0';
    return n;
}

/*
 * Try to open the kernel image on one SimpleFileSystem volume: open the
 * volume root, then try every candidate path in order.  On success the
 * caller owns *out_file and *out_root (both must be closed).
 */
static EFI_STATUS open_kernel_on_volume(EFI_BOOT_SERVICES *bs, EFI_HANDLE volume,
                                        char (*candidates)[KERNEL_PATH_MAX],
                                        int candidate_count,
                                        EFI_FILE_PROTOCOL **out_file,
                                        EFI_FILE_PROTOCOL **out_root,
                                        int *out_path_index) {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs = (void *)0;
    EFI_FILE_PROTOCOL *root = (void *)0;

    *out_file = (void *)0;
    *out_root = (void *)0;
    *out_path_index = -1;

    EFI_STATUS st = bs->HandleProtocol(volume, (EFI_GUID *)&gSfsGuid,
                                       (void **)&sfs);
    if (EFI_ERROR(st) || !sfs) return st;

    st = sfs->OpenVolume(sfs, &root);
    if (EFI_ERROR(st) || !root) return st;

    for (int ci = 0; ci < candidate_count; ci++) {
        CHAR16 wpath[KERNEL_PATH_MAX];
        EFI_FILE_PROTOCOL *f = (void *)0;

        ascii_to_wide(wpath, candidates[ci]);
        st = root->Open(root, &f, wpath, EFI_FILE_MODE_READ, 0);
        if (!EFI_ERROR(st) && f) {
            *out_file = f;
            *out_root = root;
            *out_path_index = ci;
            return EFI_SUCCESS;
        }
    }

    root->Close(root);
    return EFI_NOT_FOUND;
}

/*
 * Compare two byte ranges (the loader is freestanding: no libc memcmp).
 */
static int bytes_equal(const void *a, const void *b, uint64_t n) {
    const uint8_t *x = (const uint8_t *)a;
    const uint8_t *y = (const uint8_t *)b;
    for (uint64_t i = 0; i < n; i++) {
        if (x[i] != y[i]) return 0;
    }
    return 1;
}

/*
 * Kernel image authentication (FIXED v4.7.9) — signed loading / Secure Boot.
 *
 * When the firmware reports SecureBoot=1 (or the loader was built with
 * -DLOADER_FORCE_SB=1 for testing) a kernel image without a valid detached
 * signature is refused instead of being handed off.  The signature file is
 * "<kernel path>.sig" on the same volume, format v1 (see sb_verify.h):
 *   - the file's SHA-256 must equal the SHA-256 of the whole kernel ELF;
 *   - the embedded RSA-2048 PKCS#1 v1.5 SHA-256 signature must verify against
 *     the compiled-in public key registry (boot/sb_pubkey.h).
 * Both the hash and the RSA verification are self-written (sb_sha256.c /
 * sb_rsa.c); no external crypto library is involved.
 */
/*
 * L1: pick a randomized kernel load base.
 *
 * The kernel is a PIE: this loader copies it to a 2 MiB-aligned base above
 * the firmware's low allocations and applies .rela.dyn before jumping to
 * uefi_kernel_entry().  Entropy comes from RDRAND when the CPU has it and
 * from the TSC otherwise; the range is deliberately inside the 0..1 GiB
 * identity window that the kernel's own page tables cover.
 *
 * A collision with firmware-owned memory is detected by the per-segment
 * AllocateAddress() call and handled by retrying at the link-time base, so
 * this function only has to produce a *candidate*.
 */
static uint64_t pick_kernel_slide(uint64_t image_span) {
    uint32_t eax, ebx, ecx, edx;
    uint64_t rnd = 0;
    int have_rdrand = 0;

    eax = 1; ebx = ecx = edx = 0;
    asm volatile ("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                  : "0"(eax), "2"(ecx) : "memory");
    have_rdrand = (ecx & (1u << 30)) != 0;

    if (have_rdrand) {
        uint8_t carry = 0;
        asm volatile ("rdrand %0\n\tsetc %1" : "=r"(rnd), "=qm"(carry) : : "cc");
        if (!carry) have_rdrand = 0;
    }
    if (!have_rdrand) {
        uint32_t lo, hi;
        asm volatile ("rdtsc" : "=a"(lo), "=d"(hi));
        rnd = ((uint64_t)hi << 32) | lo;
        rnd ^= rnd >> 29;
        rnd *= 0x9E3779B97F4A7C15ULL;
        rnd ^= rnd >> 32;
    }

    /* 16 MiB floor keeps clear of the firmware's own low allocations;
     * 240 MiB ceiling keeps base + image inside the 0..1 GiB identity map
     * for every kernel image this project can produce. */
    const uint64_t floor = 16ULL * 1024 * 1024;
    const uint64_t ceiling = 240ULL * 1024 * 1024;
    if (image_span == 0 || floor + image_span >= ceiling) return 0;

    uint64_t slots = (ceiling - floor - image_span) / 0x200000ULL;
    if (slots == 0) return 0;
    if (slots > 64) slots = 64;
    uint64_t pick = (rnd % slots) * 0x200000ULL;
    return floor + pick;
}

/*
 * Firmware security state (Secure Boot / Setup Mode).
 *
 * FIXED (v4.11.0): AUDIT-6D-SB-FAILOPEN — the Secure Boot state used to be a
 * plain boolean: any GetVariable() failure meant "Secure Boot is off", so a
 * firmware that could not answer silently disabled the kernel-image signature
 * policy.  The state is now classified explicitly, and only an explicit 0
 * turns enforcement off:
 *
 *   SB_VAR_ON      variable present, value 1 -> the firmware is enforcing
 *   SB_VAR_OFF     variable present, value 0 -> the firmware is not
 *   SB_VAR_ABSENT  EFI_NOT_FOUND -> the platform does not implement Secure
 *                  Boot at all (the UEFI spec only defines the variable when
 *                  the feature exists).  That is a defined state, reported as
 *                  "not supported", not a read failure.
 *   SB_VAR_UNKNOWN any other error -> state cannot be determined; the caller
 *                  fails closed (enforces the signature policy) unless
 *                  SetupMode=1 proves that enforcement is impossible.
 */
#define SB_VAR_ON       1
#define SB_VAR_OFF      0
#define SB_VAR_ABSENT (-1)
#define SB_VAR_UNKNOWN (-2)

/* Compare an EFI_STATUS with a bare status code.  Real firmware returns the
 * bit-63-encoded form (0x8000...000E for EFI_NOT_FOUND); some parts of this
 * tree compare the bare value, so accept both. */
static int efi_status_is(uint64_t status, uint64_t code) {
    return status == code || status == (EFI_ERROR_BIT | code);
}

/*
 * Read a UINT8-valued firmware variable and classify it (see the SB_VAR_*
 * states above).  @raw_status receives the exact EFI_STATUS for diagnostics;
 * it is 0 on success.
 */
static int read_firmware_bool(EFI_RUNTIME_SERVICES *rt, const CHAR16 *name,
                              const EFI_GUID *guid, uint64_t *raw_status) {
    uint8_t value = 0;
    uint64_t size = sizeof(value);
    EFI_STATUS st;

    if (raw_status) *raw_status = 0;
    if (!rt || !rt->GetVariable) {
        if (raw_status) *raw_status = ~0ULL;   /* no runtime services at all */
        return SB_VAR_UNKNOWN;
    }
    st = rt->GetVariable((CHAR16 *)name, (EFI_GUID *)guid, (void *)0, &size,
                         &value);
    if (!EFI_ERROR(st)) {
        if (size != sizeof(value)) return SB_VAR_UNKNOWN;   /* malformed */
        return value ? SB_VAR_ON : SB_VAR_OFF;
    }
    if (raw_status) *raw_status = (uint64_t)st;
    if (efi_status_is((uint64_t)st, EFI_NOT_FOUND)) return SB_VAR_ABSENT;
    return SB_VAR_UNKNOWN;
}

static int read_secure_boot_variable(EFI_RUNTIME_SERVICES *rt,
                                     uint64_t *raw_status) {
    static CHAR16 var_name[] = {
        'S','e','c','u','r','e','B','o','o','t', 0
    };
    return read_firmware_bool(rt, var_name, &gGlobalVariableGuid, raw_status);
}

static int read_setup_mode_variable(EFI_RUNTIME_SERVICES *rt,
                                    uint64_t *raw_status) {
    static CHAR16 var_name[] = {'S','e','t','u','p','M','o','d','e', 0};
    return read_firmware_bool(rt, var_name, &gGlobalVariableGuid, raw_status);
}

/* Presence query for a variable whose payload size is unknown (PK holds a
 * signature list, not a UINT8).  EFI_BUFFER_TOO_SMALL is a positive answer:
 * the variable exists and its data simply does not fit the one-byte probe. */
#define VAR_PRESENT   1
#define VAR_ABSENT    0
#define VAR_UNKNOWN (-1)

static int read_variable_presence(EFI_RUNTIME_SERVICES *rt, const CHAR16 *name,
                                  const EFI_GUID *guid, uint64_t *raw_status) {
    uint8_t probe = 0;
    uint64_t size = sizeof(probe);
    EFI_STATUS st;

    if (raw_status) *raw_status = 0;
    if (!rt || !rt->GetVariable) {
        if (raw_status) *raw_status = ~0ULL;
        return VAR_UNKNOWN;
    }
    st = rt->GetVariable((CHAR16 *)name, (EFI_GUID *)guid, (void *)0, &size,
                         &probe);
    if (!EFI_ERROR(st)) return VAR_PRESENT;          /* fits in one byte */
    if (raw_status) *raw_status = (uint64_t)st;
    if (efi_status_is((uint64_t)st, EFI_BUFFER_TOO_SMALL)) return VAR_PRESENT;
    if (efi_status_is((uint64_t)st, EFI_NOT_FOUND)) return VAR_ABSENT;
    return VAR_UNKNOWN;
}

/* Size of an open file, through the same two-call GetInfo() idiom (a NULL
 * buffer returns EFI_BUFFER_TOO_SMALL plus the required size) that
 * aurora_read_file() already uses for the enrollment blobs on OVMF.  The
 * EFI_FILE_INFO layout in boot/uefi.h models the two leading UINT64 fields
 * (Size, FileSize) correctly, which is all this loader reads. */
static int efi_file_size(EFI_BOOT_SERVICES *bs, EFI_FILE_PROTOCOL *file,
                         uint64_t *out) {
    uint64_t info_size = 0;
    EFI_FILE_INFO *info = (void *)0;
    EFI_STATUS st;

    if (out) *out = 0;
    if (!bs || !bs->AllocatePool || !bs->FreePool || !file || !file->GetInfo ||
        !out)
        return 0;

    st = file->GetInfo(file, (EFI_GUID *)&gFileInfoGuid, &info_size,
                       (void *)0);
    if (EFI_ERROR(st) && !efi_status_is((uint64_t)st, EFI_BUFFER_TOO_SMALL))
        return 0;
    if (info_size < 2u * sizeof(uint64_t) || info_size > 4096u) return 0;

    if (EFI_ERROR(bs->AllocatePool(EfiLoaderData, info_size,
                                   (void **)&info)) || !info)
        return 0;
    st = file->GetInfo(file, (EFI_GUID *)&gFileInfoGuid, &info_size, info);
    if (!EFI_ERROR(st) && info_size >= 2u * sizeof(uint64_t))
        *out = info->FileSize;
    bs->FreePool(info);
    return *out != 0 ? 1 : 0;
}

/* ================================================================
 * The kernel image is read exactly ONCE into loader-owned memory.
 *
 * FIXED (v4.11.0): AUDIT-6D-TOCTOU — the loader used to hash the kernel file
 * in Step 3b and then read the very same file again in Steps 4/5 to copy the
 * PT_LOAD segments and the symbol table.  Anything able to write the volume
 * between those two reads (a DMA-capable device, a second OS, firmware) could
 * change the image after its signature had been checked: verification and use
 * were not coupled.  Everything below - the digest, the signature check, the
 * segment copy and the symbol/relocation tables - now comes from this single
 * buffer, so whatever was hashed is exactly what gets executed.
 * ================================================================ */
#define KERNEL_IMAGE_MAX_SIZE (64ULL * 1024 * 1024)

struct kernel_image {
    uint8_t *data;   /* AllocatePool(EfiLoaderData), owned by this struct */
    uint64_t size;
};

static void kernel_image_release(EFI_BOOT_SERVICES *bs,
                                 struct kernel_image *img) {
    if (!img) return;
    if (img->data && bs && bs->FreePool) bs->FreePool(img->data);
    img->data = (uint8_t *)0;
    img->size = 0;
}

static int kernel_image_load(EFI_BOOT_SERVICES *bs, EFI_FILE_PROTOCOL *file,
                             struct kernel_image *img) {
    uint8_t *buf = (void *)0;
    uint64_t size = 0;
    EFI_STATUS st;

    zero_mem(img, sizeof(*img));
    if (!bs || !file || !file->SetPosition || !file->Read) return 0;
    if (!efi_file_size(bs, file, &size)) return 0;
    if (size < sizeof(Elf64_Ehdr) || size > KERNEL_IMAGE_MAX_SIZE) return 0;

    st = file->SetPosition(file, 0);
    if (EFI_ERROR(st)) return 0;
    st = bs->AllocatePool(EfiLoaderData, size, (void **)&buf);
    if (EFI_ERROR(st) || !buf) return 0;

    uint64_t got = size;
    st = file->Read(file, &got, buf);
    if (EFI_ERROR(st) || got != size) {
        bs->FreePool(buf);
        return 0;
    }
    img->data = buf;
    img->size = size;
    return 1;
}

/* Copy [off, off+len) out of the buffered image.  The bounds check is what
 * keeps a corrupt/truncated ELF from making the loader read past the pool
 * block (a firmware Read() used to fail with a short count instead). */
static int kernel_image_read(const struct kernel_image *img, uint64_t off,
                             uint64_t len, void *dst) {
    if (!img || !img->data || !dst) return 0;
    if (off > img->size || len > img->size - off) return 0;
    memcpy(dst, img->data + off, len);
    return 1;
}

/* SHA-256 over the buffered image: the same bytes that are loaded below. */
static void hash_kernel_image(const struct kernel_image *img,
                              uint8_t out[SB_SHA256_DIGEST_SIZE]) {
    struct sb_sha256_ctx ctx;
    sb_sha256_init(&ctx);
    sb_sha256_update(&ctx, img->data, img->size);
    sb_sha256_final(&ctx, out);
}

/*
 * Read and parse "<kernel_path>.sig" from the same volume.
 * Returns 1 = valid signature file, 0 = file missing, -1 = present but invalid.
 */
static int load_kernel_signature(EFI_BOOT_SERVICES *bs,
                                 EFI_FILE_PROTOCOL *root, const char *kernel_path,
                                 struct sb_signature_header *out) {
    uint8_t raw[SB_SIGNATURE_FILE_SIZE];
    char sig_path[KERNEL_PATH_MAX + 8];
    CHAR16 wpath[KERNEL_PATH_MAX + 8];
    EFI_FILE_PROTOCOL *file = (void *)0;
    uint64_t file_size = 0;

    if (!bs || !root || !kernel_path) return 0;
    str_copy_cat(sig_path, kernel_path, ".sig", sizeof(sig_path));
    ascii_to_wide(wpath, sig_path);

    EFI_STATUS st = root->Open(root, &file, wpath, EFI_FILE_MODE_READ, 0);
    if (EFI_ERROR(st) || !file) return 0;          /* no signature file */

    /*
     * FIXED (v4.11.0): AUDIT-6D-SIGTRAIL — the .sig file is a fixed 312-byte
     * record.  Reading exactly 312 bytes cannot tell a 312-byte file from a
     * longer one whose prefix is valid, so the appended bytes used to be
     * ignored.  Ask the filesystem for the real size and require it to be
     * exact: shorter and longer signature files are both rejected.
     */
    if (!efi_file_size(bs, file, &file_size)) {
        file->Close(file);
        return -1;
    }
    if (file_size != SB_SIGNATURE_FILE_SIZE) {
        file->Close(file);
        return -1;
    }

    zero_mem(raw, sizeof(raw));
    uint64_t size = sizeof(raw);
    st = file->Read(file, &size, raw);
    file->Close(file);
    if (EFI_ERROR(st) || size != SB_SIGNATURE_FILE_SIZE) return -1;
    return (sb_parse_signature(raw, size, out) == 0) ? 1 : -1;
}

/*
 * Runtime Services handoff (FIXED v4.7.9)
 *
 * Collect the EfiRuntimeServicesCode/Data ranges from the firmware memory
 * map into boot_info (the kernel reserves them, they are never Conventional
 * memory) and check that every range is inside the 0..1 GiB kernel identity
 * subtree that every address space carries.  The 1..4 GiB part of the
 * loader's identity map is NOT present in exec()-created address spaces
 * (clone_kernel_pml4 keeps only the 0..1 GiB subtree), and runtime calls can
 * be issued from user task context (e.g. ResetSystem during shutdown), so a
 * runtime range above 1 GiB would be a latent page fault.  Return 0 if any
 * runtime range is outside that window: in that case the table is published
 * as "unavailable" instead of letting the kernel fault later.
 */
static int collect_runtime_regions(EFI_MEMORY_DESCRIPTOR *map, uint64_t map_size,
                                   uint64_t desc_size, struct uefi_boot_info *bi) {
    int all_mapped = 1;
    uint32_t n = 0;
    if (!map || desc_size < sizeof(EFI_MEMORY_DESCRIPTOR)) return 0;

    uint64_t count = map_size / desc_size;
    for (uint64_t i = 0; i < count; i++) {
        EFI_MEMORY_DESCRIPTOR *d =
            (EFI_MEMORY_DESCRIPTOR *)(void *)((uint8_t *)map + i * desc_size);
        if (d->Type != EfiRuntimeServicesCode &&
            d->Type != EfiRuntimeServicesData) continue;

        uint64_t start = (uint64_t)d->PhysicalStart;
        uint64_t end = start + (uint64_t)d->NumberOfPages * PAGE_SIZE_4K;
        /* M9: reachable through the high window now, so 1..4 GiB is fine. */
        if (end > KERNEL_RT_WINDOW_SIZE) all_mapped = 0;

        if (n < UEFI_RT_MAX_REGIONS) {
            bi->rt_regions[n].start = start;
            bi->rt_regions[n].pages = d->NumberOfPages;
            bi->rt_regions[n].type = d->Type;
            bi->rt_regions[n].attributes = (uint32_t)d->Attribute;
            n++;
        } else {
            /*
             * FIXED (v4.7.10): more runtime ranges than the handoff array
             * holds.  Silently truncating used to publish a partial list that
             * the kernel still accepted, so the missing ranges were neither
             * validated nor reported.  Refuse the handoff instead: the
             * kernel then says "runtime calls disabled" and no one calls into
             * unverified firmware memory.
             */
            all_mapped = 0;
        }
    }
    bi->rt_region_count = n;
    return all_mapped && n > 0;
}

/*
 * Tell the firmware that Runtime Services are now called through virtual
 * addresses.  Must run after ExitBootServices() (EDK2 rejects it before
 * that).  The loader's page tables map 0..4 GiB with virtual == physical, so
 * the identity map below is a legal virtual address map and the published
 * EFI_RUNTIME_SERVICES pointer keeps working unchanged in the kernel.
 *
 * If the firmware rejects the map the handoff degrades to physical mode
 * (rt_mode == 1), where runtime calls at physical addresses are still legal
 * because they are identical to the virtual addresses here.
 */
static void install_runtime_virtual_map(EFI_RUNTIME_SERVICES *rt,
                                        EFI_MEMORY_DESCRIPTOR *map,
                                        uint64_t map_size, uint64_t desc_size,
                                        uint32_t desc_version,
                                        struct uefi_boot_info *bi) {
    if (!rt || !rt->SetVirtualAddressMap || !map ||
        desc_size < sizeof(EFI_MEMORY_DESCRIPTOR)) {
        bi->rt_mode = 0;
        bi->rt_set_virtual_status = 0x8000000000000003ULL;  /* EFI_UNSUPPORTED */
        return;
    }

    /*
     * M9: give the firmware a virtual map that lives in the kernel's high
     * window.  Physical 0..4 GiB is mirrored at KERNEL_RT_WINDOW_BASE with
     * 2 MiB pages, so VirtualStart = window + physical is valid for every
     * runtime range, including the ones above the 1 GiB identity map.
     */
    uint64_t count = map_size / desc_size;
    for (uint64_t i = 0; i < count; i++) {
        EFI_MEMORY_DESCRIPTOR *d =
            (EFI_MEMORY_DESCRIPTOR *)(void *)((uint8_t *)map + i * desc_size);
        d->VirtualStart = (EFI_PHYSICAL_ADDRESS)(KERNEL_RT_WINDOW_BASE +
                                                 (uint64_t)d->PhysicalStart);
    }

    uint64_t rt_phys = (uint64_t)(uintptr_t)rt;

    EFI_STATUS st = rt->SetVirtualAddressMap(map_size, desc_size,
                                             desc_version, map);
    bi->rt_set_virtual_status = (uint64_t)st;
    if (!EFI_ERROR(st)) {
        bi->rt_mode = 2u;
        /* The table itself must now be named through the window as well:
         * after SetVirtualAddressMap the old physical pointer is no longer
         * a legal way to reach it. */
        bi->rt_table = KERNEL_RT_WINDOW_BASE + rt_phys;
    } else if (rt_phys + sizeof(EFI_RUNTIME_SERVICES) <= KERNEL_IDENTITY_LIMIT) {
        bi->rt_mode = 1u;   /* still identity-reachable: physical is fine */
    } else {
        /* Physical high memory is NOT identity-mapped by the kernel; calling
         * it would fault, so report the handoff as unavailable instead. */
        bi->rt_mode = 0u;
    }
}

/*
 * Build the bootstrap identity map in the first pages @pt_base (physical ==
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

/*
 * Map the GOP linear framebuffer into the kernel half of the page tables
 * (FIXED v4.7.9).
 *
 * Why this is necessary: the kernel identity map is only 0..1 GiB in every
 * address-space created for a user process (clone_kernel_pml4() installs a
 * private PDPT0 whose entry [0] is the 0..1 GiB kernel subtree and leaves
 * entries [1..511] empty, because user virtual addresses start at 1 GiB).
 * GOP framebuffers, however, normally sit far above 1 GiB (OVMF: 0xFD000000).
 * Drawing to the identity address from user task context therefore page
 * faulted as soon as the first user task printed anything, and the panic
 * handler's attempt to print recurred through the same fault.
 *
 * PML4[256] (0xFFFF800000000000) is copied verbatim into every process
 * address space by clone_current_pml4() and clone_kernel_pml4(), so a mapping
 * installed here is visible in kernel context on every address space.  The
 * kernel receives the virtual address in boot_info->fb_addr and needs no
 * further changes.
 *
 * Returns the virtual address to draw through, or 0 on failure.
 */
static uint64_t build_fb_mapping(uint64_t pt_base, uint64_t fb_pa,
                                 uint64_t fb_size) {
    uint64_t *pml4 = (uint64_t *)(uintptr_t)pt_base;
    uint64_t *pdpt = pml4 + 512;
    uint64_t *pds  = pdpt + 512;            /* 4 identity PD pages */
    uint64_t *fb_pdpt = pds + 4 * 512;      /* framebuffer PDPT page */
    uint64_t *fb_pd   = fb_pdpt + 512;      /* framebuffer PD page */

    if (fb_pa == 0 || fb_size == 0) return 0;
    if (fb_size > FB_MAX_SIZE) return 0;
    if (fb_pa + fb_size < fb_pa) return 0;          /* overflow */

    uint64_t page_off = fb_pa & (PAGE_SIZE_2M - 1);
    uint64_t first_pa = fb_pa & ~(PAGE_SIZE_2M - 1);
    uint64_t pages = (page_off + fb_size + PAGE_SIZE_2M - 1) / PAGE_SIZE_2M;
    if (pages == 0 || pages > 512) return 0;

    pml4[256] = (uint64_t)(uintptr_t)fb_pdpt | PTE_PRESENT | PTE_RW;
    fb_pdpt[0] = (uint64_t)(uintptr_t)fb_pd | PTE_PRESENT | PTE_RW;

    for (uint64_t i = 0; i < pages; i++) {
        /* PTE_PWT: the framebuffer is MMIO; write-through avoids leaving
         * pixel writes sitting in a write-back cache line. */
        fb_pd[i] = (first_pa + i * PAGE_SIZE_2M) |
                   PTE_PRESENT | PTE_RW | PTE_PWT | PTE_PS;
    }

    return FB_VA_BASE + page_off;
}

/*
 * FIXED (v4.14.0): P2-19 — seal the kernel's .bootstub 2 MiB page.
 *
 * linker.ld places .bootstub on its own 2 MiB-aligned page in its own
 * PT_LOAD.  The UEFI path never executes the 32-bit stub, but the identity
 * map built above maps every page RWX by default.  Once the loader has
 * finished with the image (segments copied, relocations applied), set NX on
 * the huge PDE covering that page.  The bootstrap page tables inside it must
 * stay writable, so the result is RW+NX (W^X) — the same end state the
 * Multiboot path reaches in kernel/entry.S's boot_enter_kernel.
 *
 * Returns 1 when NX was set; 0 (fail open, with a warning) if the PDE is
 * not the huge page linker.ld promised.
 */
static int protect_bootstub_huge(uint64_t pt_base, uint64_t start,
                                 uint64_t end) {
    uint64_t *pml4 = (uint64_t *)(uintptr_t)pt_base;
    uint64_t *pdpt = pml4 + 512;
    uint64_t *pd;
    uint64_t idx, pde;

    if (!start || end <= start) return 0;
    if ((start & (PAGE_SIZE_2M - 1)) != 0) return 0;      /* linker.ld ALIGN */
    if (((end - 1) & ~(PAGE_SIZE_2M - 1)) != (start & ~(PAGE_SIZE_2M - 1)))
        return 0;                                         /* must be one huge page */
    if (start >= KERNEL_IDENTITY_LIMIT) return 0;

    if (!(pml4[0] & PTE_PRESENT) || !(pdpt[0] & PTE_PRESENT)) return 0;
    pd = (uint64_t *)(uintptr_t)(pdpt[0] & ~(PAGE_SIZE_4K - 1));
    idx = (start >> 21) & 511;
    pde = pd[idx];
    if (!(pde & PTE_PRESENT) || !(pde & PTE_PS)) return 0;
    pd[idx] = pde | PTE_NX;
    return 1;
}

/*
 * FIXED (v4.14.0): P2-19 — make sure EFER.NXE is set before the loader
 * activates a CR3 whose bootstub PDE carries bit 63 (matches the two 32-bit
 * EFER sites in kernel/entry.S).  Firmware normally enables NXE already;
 * this is defensive for the UEFI handoff path, which does not execute the
 * Multiboot stub.
 */
static void loader_enable_efer_nxe(void) {
    uint32_t lo, hi;
    asm volatile ("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0xC0000080u));
    if (!(lo & (1u << 11))) {
        lo |= (1u << 11);
        asm volatile ("wrmsr" :: "a"(lo), "d"(hi), "c"(0xC0000080u) : "memory");
    }
}

/* ================================================================
 * UEFI entry point
 * ================================================================ */

/* ================================================================
 * COM1 trace
 *
 * OVMF release builds print nothing on the serial port, and the loader's
 * ConOut goes to the framebuffer, so a boot that dies before the kernel is
 * handed off is invisible in CI.  These two lines of port I/O give the loader
 * the same always-works channel the kernel's panic banner uses.
 * ================================================================ */
static inline void ldr_outb(uint16_t port, uint8_t value) {
    __asm__ volatile("outb %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint8_t ldr_inb(uint16_t port) {
    uint8_t value;
    __asm__ volatile("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

/* The firmware leaves COM1 in an unknown state (and OVMF's own console may
 * not own it at all), so bring the UART up before the first byte. */
static void ldr_serial_init(void) {
    ldr_outb(0x3F9, 0x00);   /* no interrupts */
    ldr_outb(0x3FB, 0x80);   /* DLAB on */
    ldr_outb(0x3F8, 0x01);   /* divisor 1 = 115200 */
    ldr_outb(0x3F9, 0x00);
    ldr_outb(0x3FB, 0x03);   /* 8N1, DLAB off */
    ldr_outb(0x3FA, 0xC7);   /* FIFO enable + clear */
    ldr_outb(0x3FC, 0x03);   /* DTR + RTS */
}

static void ldr_trace(const char *msg) {
    static int ready;
    if (!ready) { ldr_serial_init(); ready = 1; }
    for (const char *p = msg; p && *p; p++) {
        while ((ldr_inb(0x3FD) & 0x20) == 0) { }
        ldr_outb(0x3F8, (uint8_t)*p);
    }
}

static void ldr_trace_hex(uint64_t value) {
    static const char digits[] = "0123456789abcdef";
    char buf[20];
    buf[0] = ' ';
    buf[1] = '0';
    buf[2] = 'x';
    for (int i = 0; i < 16; i++) {
        buf[3 + i] = digits[(value >> (60 - 4 * i)) & 0xF];
    }
    buf[19] = '\0';
    ldr_trace(buf);
}

/* ================================================================
 * L5: first-boot platform-key provisioning
 *
 * Secure Boot can only be switched on by enrolling a Platform Key, and the
 * firmware accepts that only while it is in Setup Mode (no PK yet) - which is
 * also the single state in which it runs an image that is not yet trusted.
 * That makes the first boot the one window in which the chain can be built,
 * so the loader does it:
 *
 *   \EFI\AURORA\enroll\PK.auth   EFI_VARIABLE_AUTHENTICATION_2, self-signed
 *   \EFI\AURORA\enroll\KEK.auth  signed by the PK
 *   \EFI\AURORA\enroll\db.auth   signed by the KEK
 *   \EFI\AURORA\enroll\dbx.auth  optional, signed by the KEK (revocation)
 *
 * The blobs come from tools/secboot.py `enroll`; this code only hands them to
 * SetVariable, exactly like KeyTool or efi-updatevar would.  Missing files
 * mean "nothing to provision" and are not an error.
 * ================================================================ */
#define AURORA_EFI_VAR_NV        0x00000001u
#define AURORA_EFI_VAR_BS        0x00000002u
#define AURORA_EFI_VAR_RT        0x00000004u
#define AURORA_EFI_VAR_AT       0x00000020u   /* time-based authenticated */
#define AURORA_EFI_VAR_APPEND   0x00000040u

/* (gGlobalVariableGuid is defined with the other GUIDs near the top of the
 * file; PK/KEK and the SecureBoot/SetupMode state variables all use it.) */

/* db / dbx are NOT global variables: UEFI keeps the image security database
 * under its own vendor GUID.  Writing "db" with the global GUID is an unknown
 * variable to the firmware (EFI_INVALID_PARAMETER), which is what made the
 * enrollment look like a signature problem. */
static const EFI_GUID gImageSecurityDbGuid =
    {0xD719B2CB, 0x3D3A, 0x4596, {0xA3, 0xBC, 0xDA, 0xD0, 0x0E, 0x67, 0x65, 0x6F}};

/* Read a whole file from the volume that loaded this loader.
 *
 * FIXED (v4.14.0): P2-22 — this used to walk EVERY SimpleFileSystem volume
 * and return the first file matching the path.  While the firmware is in
 * Setup Mode, a second, attacker-controlled volume (e.g. a USB stick) could
 * therefore supply \EFI\AURORA\enroll\PK.auth / KEK.auth / db.auth and get
 * its own platform keys enrolled.  Enrollment (and the dbx update, which
 * reads the same directory) is now pinned to the loader's own DeviceHandle
 * from EFI_LOADED_IMAGE_PROTOCOL: only that single handle is asked for the
 * SimpleFileSystem protocol and no enumerated volume is ever visited.  A
 * missing or NULL own handle fails closed: nothing is read or enrolled.
 *
 * The caller owns the buffer (AllocatePool'd) and must FreePool it. */
static uint8_t *aurora_read_file(EFI_BOOT_SERVICES *bs, EFI_HANDLE own_volume,
                                 const char *path, uint64_t *out_len) {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs = (void *)0;
    EFI_FILE_PROTOCOL *root = (void *)0;
    uint8_t *result = (void *)0;

    if (out_len) *out_len = 0;
    if (!bs || !bs->HandleProtocol || !bs->AllocatePool || !bs->FreePool)
        return (void *)0;
    if (!own_volume) return (void *)0;

    if (EFI_ERROR(bs->HandleProtocol(own_volume, (EFI_GUID *)&gSfsGuid,
                                     (void **)&sfs)) || !sfs)
        return (void *)0;
    if (EFI_ERROR(sfs->OpenVolume(sfs, &root)) || !root) return (void *)0;

    CHAR16 wpath[160];
    EFI_FILE_PROTOCOL *f = (void *)0;
    ascii_to_wide(wpath, path);
    if (!EFI_ERROR(root->Open(root, &f, wpath, EFI_FILE_MODE_READ, 0)) && f) {
        uint64_t info_size = 0;
        EFI_FILE_INFO *info = (void *)0;
        /* A NULL buffer makes GetInfo return EFI_BUFFER_TOO_SMALL and
         * fill in the required size - that is the documented idiom, not
         * an error. */
        EFI_STATUS gs = f->GetInfo(f, (EFI_GUID *)&gFileInfoGuid,
                                   &info_size, (void *)0);
        if ((!EFI_ERROR(gs) || gs == EFI_BUFFER_TOO_SMALL) && info_size) {
            if (!EFI_ERROR(bs->AllocatePool(4 /* EfiLoaderData */, info_size,
                                            (void **)&info)) && info) {
                if (!EFI_ERROR(f->GetInfo(f, (EFI_GUID *)&gFileInfoGuid,
                                          &info_size, info)) &&
                    info->FileSize > 0 && info->FileSize < (1u << 20)) {
                    uint64_t size = info->FileSize;
                    uint8_t *buf = (void *)0;
                    if (!EFI_ERROR(bs->AllocatePool(4, size + 8,
                                                    (void **)&buf)) && buf) {
                        uint64_t got = size;
                        if (!EFI_ERROR(f->Read(f, &got, buf))) {
                            result = buf;
                            if (out_len) *out_len = got;
                        } else {
                            bs->FreePool(buf);
                        }
                    }
                }
                bs->FreePool(info);
            }
        }
        f->Close(f);
    }
    root->Close(root);
    return result;
}

/* OVMF keeps Secure Boot switched off until this platform-config variable is
 * 1.  While it is 0 the variable driver runs in USER mode, NOT Setup Mode, so
 * an authenticated PK write is refused (EFI_LOAD_ERROR) - which is exactly the
 * wall the first provisioning attempt hit.  Setting it needs no signature: it
 * is a platform knob, not part of the key database.  It takes effect on the
 * next boot, when the driver re-evaluates the platform mode. */
static const EFI_GUID gOvmfConfigGuid =
    {0xF0A30BC7, 0xAF08, 0x4556, {0x99, 0xC4, 0x00, 0x10, 0x09, 0xC9, 0x3A, 0x44}};

static void aurora_enable_secureboot(EFI_RUNTIME_SERVICES *rt,
                                     EFI_SYSTEM_TABLE *st) {
    uint64_t raw_status = 0;
    int state;

    if (!rt || !rt->GetVariable || !rt->SetVariable) return;

    state = read_firmware_bool(rt, L"SecureBootEnable", &gOvmfConfigGuid,
                               &raw_status);
    if (state == SB_VAR_ON) return;               /* already enabled */

    if (state == SB_VAR_OFF) {
        /*
         * FIXED (v4.11.0): AUDIT-6D-SB-OVERRIDE — a present-and-zero knob is
         * an explicit operator decision (e.g. run.sh / firmware configuration
         * with secureboot=0); the loader used to overwrite it with 1 on every
         * boot.  Zero is not "unset": OVMF's control variable is only absent
         * when it was never configured.  Respect the decision and say so.
         */
        ldr_trace("LDR:enableSB skip: explicitly disabled (0)\r\n");
        conout(st, (CHAR16 *)L"Secure Boot: SecureBootEnable is explicitly 0; not overriding it\r\n");
        return;
    }

    if (state == SB_VAR_UNKNOWN) {
        /*
         * The knob exists but cannot be read: do not poke a variable whose
         * state is unknown (and the later Secure Boot state read will fail
         * closed on its own).  Report it.
         */
        ldr_trace("LDR:enableSB skip: read status=");
        ldr_trace_hex(raw_status);
        ldr_trace("\r\n");
        conout(st, (CHAR16 *)L"Secure Boot: cannot read SecureBootEnable; not modifying it\r\n");
        return;
    }

    /* SB_VAR_ABSENT: first boot / knob not created yet.  Provision it so the
     * next boot can enter Setup Mode and accept the authenticated PK write. */
    uint8_t one = 1;
    EFI_STATUS status = rt->SetVariable(
        (CHAR16 *)L"SecureBootEnable", (EFI_GUID *)&gOvmfConfigGuid,
        AURORA_EFI_VAR_NV | AURORA_EFI_VAR_BS | AURORA_EFI_VAR_RT,
        sizeof(one), &one);
    ldr_trace("LDR:enableSB status=");
    ldr_trace_hex((uint64_t)status);
    ldr_trace("\r\n");
    if (!EFI_ERROR(status)) {
        conout(st, (CHAR16 *)L"Secure Boot: enable flag written, reboot to enter Setup Mode\r\n");
    }
}

/*
 * Setup Mode: 1 = setup mode (provisionable), 0 = user mode (a PK exists or
 * enforcement is on), -1 = state cannot be determined.
 *
 * FIXED (v4.11.0): AUDIT-6D-SB-FAILOPEN — the old fallback treated every
 * failed SetupMode read as "provisionable" and attempted authenticated writes.
 * Enrollment is now only attempted on a positive determination: SetupMode=1,
 * or SetupMode unavailable *and* the PK variable is positively absent.  If
 * neither state variable can be read, the loader reports that and does not
 * provision anything (fail-closed).
 */
static int aurora_setup_mode(EFI_RUNTIME_SERVICES *rt) {
    uint64_t raw_status = 0;
    uint64_t pk_status = 0;
    int setup;

    if (!rt || !rt->GetVariable) return -1;
    setup = read_setup_mode_variable(rt, &raw_status);
    if (setup == SB_VAR_ON || setup == SB_VAR_OFF) {
        ldr_trace("LDR:setupvar=");
        ldr_trace_hex((uint64_t)(setup == SB_VAR_ON));
        ldr_trace("\r\n");
        return setup == SB_VAR_ON ? 1 : 0;
    }

    /* A virgin variable store may not expose SetupMode yet (it is derived
     * state).  "No Platform Key enrolled" means provisionable either way. */
    ldr_trace("LDR:setupvar status=");
    ldr_trace_hex(raw_status);
    ldr_trace("\r\n");

    int pk_state = read_variable_presence(rt, L"PK", &gGlobalVariableGuid,
                                          &pk_status);
    ldr_trace("LDR:pk status=");
    ldr_trace_hex(pk_status);
    ldr_trace("\r\n");

    if (pk_state == VAR_ABSENT) return 1;      /* positively no PK: setup mode */
    if (pk_state == VAR_PRESENT) return 0;     /* a PK exists: not setup mode */
    return -1;                                 /* unreadable: do not claim it */
}

static void aurora_enroll_one(EFI_BOOT_SERVICES *bs, EFI_RUNTIME_SERVICES *rt,
                              EFI_SYSTEM_TABLE *st, EFI_HANDLE own_volume,
                              const CHAR16 *name, const char *path) {
    uint64_t len = 0;
    uint8_t *blob = aurora_read_file(bs, own_volume, path, &len);
    if (!blob) {
        conout(st, (CHAR16 *)L"    (no ");
        conout(st, (CHAR16 *)(name));
        conout(st, (CHAR16 *)L".auth on the ESP)\r\n");
        return;
    }
    const EFI_GUID *guid = &gGlobalVariableGuid;
    /* name is "PK"/"KEK" or "db"/"dbx" - compare the first char and length */
    if (name[0] == 'd' && name[1] == 'b')
        guid = &gImageSecurityDbGuid;
    EFI_STATUS status = rt->SetVariable((CHAR16 *)name, (EFI_GUID *)guid,
                                        AURORA_EFI_VAR_NV | AURORA_EFI_VAR_BS |
                                        AURORA_EFI_VAR_RT | AURORA_EFI_VAR_AT,
                                        len, blob);
    bs->FreePool(blob);
    ldr_trace("LDR:setvar status=");
    ldr_trace_hex((uint64_t)status);
    ldr_trace("\r\n");
    if (EFI_ERROR(status)) {
        conout(st, (CHAR16 *)L"    set ");
        conout(st, (CHAR16 *)(name));
        conout(st, (CHAR16 *)L" FAILED, status=");
        conout_hex(st, (uint64_t)status);
        conout(st, (CHAR16 *)L"\r\n");
    } else {
        conout(st, (CHAR16 *)L"    enrolled ");
        conout(st, (CHAR16 *)(name));
        conout(st, (CHAR16 *)L"\r\n");
    }
}

/*
 * Revocation update.  A dbx append is authorised by the KEK, so it is legal
 * with Secure Boot ON (unlike PK/KEK/db, which need Setup Mode).  The marker
 * variable keeps the append from repeating on every boot.
 */
static void aurora_apply_dbx(EFI_BOOT_SERVICES *bs, EFI_RUNTIME_SERVICES *rt,
                             EFI_SYSTEM_TABLE *st, EFI_HANDLE own_volume) {
    uint8_t marker = 0;
    uint64_t marker_size = sizeof(marker);
    uint64_t len = 0;
    uint8_t *blob;

    if (!rt || !rt->SetVariable || !rt->GetVariable) return;
    if (!EFI_ERROR(rt->GetVariable((CHAR16 *)L"AuroraDbxRev",
                                   (EFI_GUID *)&gGlobalVariableGuid,
                                   (void *)0, &marker_size, &marker)))
        return;                                  /* already applied once */

    blob = aurora_read_file(bs, own_volume,
                            "\\EFI\\AURORA\\enroll\\dbx.auth", &len);
    if (!blob) return;

    EFI_STATUS status = rt->SetVariable(
        (CHAR16 *)L"dbx", (EFI_GUID *)&gImageSecurityDbGuid,
        AURORA_EFI_VAR_NV | AURORA_EFI_VAR_BS | AURORA_EFI_VAR_RT |
        AURORA_EFI_VAR_AT | AURORA_EFI_VAR_APPEND, len, blob);
    bs->FreePool(blob);
    ldr_trace("LDR:dbx status=");
    ldr_trace_hex((uint64_t)status);
    ldr_trace("\r\n");
    if (EFI_ERROR(status)) {
        conout(st, (CHAR16 *)L"Secure Boot: dbx update FAILED, status=");
        conout_hex(st, (uint64_t)status);
        conout(st, (CHAR16 *)L"\r\n");
        return;
    }
    uint8_t one = 1;
    rt->SetVariable((CHAR16 *)L"AuroraDbxRev", (EFI_GUID *)&gGlobalVariableGuid,
                    AURORA_EFI_VAR_NV | AURORA_EFI_VAR_BS | AURORA_EFI_VAR_RT,
                    sizeof(one), &one);
    conout(st, (CHAR16 *)L"Secure Boot: dbx revocation applied\r\n");
}

/* Provision PK/KEK/db(+dbx) from the ESP when the firmware is in Setup Mode.
 * Returns 1 when keys were enrolled (the next boot is enforced). */
static int aurora_try_enroll(EFI_BOOT_SERVICES *bs, EFI_RUNTIME_SERVICES *rt,
                             EFI_SYSTEM_TABLE *st, EFI_HANDLE own_volume) {
    int setup = aurora_setup_mode(rt);

    ldr_trace("LDR:rt=");
    ldr_trace_hex((uint64_t)(uintptr_t)rt);
    ldr_trace(" setvar=");
    ldr_trace_hex(rt ? (uint64_t)(uintptr_t)rt->SetVariable : 0);
    ldr_trace(" setup=");
    ldr_trace_hex((uint64_t)(setup > 0 ? 1u : 0u));
    ldr_trace("\r\n");

    if (!rt || !rt->SetVariable) return 0;
    if (setup != 1) {
        /* FIXED (v4.11.0): AUDIT-6D-SB-FAILOPEN — only a positive Setup Mode
         * determination may trigger authenticated writes; "unknown" is not
         * Setup Mode. */
        if (setup < 0) {
            conout(st, (CHAR16 *)L"Secure Boot: cannot determine Setup Mode; not provisioning platform keys\r\n");
        }
        return 0;
    }

    conout(st, (CHAR16 *)L"Secure Boot: Setup Mode - provisioning platform keys\r\n");
    aurora_enroll_one(bs, rt, st, own_volume, L"PK",  "\\EFI\\AURORA\\enroll\\PK.auth");
    aurora_enroll_one(bs, rt, st, own_volume, L"KEK", "\\EFI\\AURORA\\enroll\\KEK.auth");
    aurora_enroll_one(bs, rt, st, own_volume, L"db",  "\\EFI\\AURORA\\enroll\\db.auth");
    conout(st, (CHAR16 *)L"Secure Boot: enrollment done (dbx applied on next boot if present)\r\n");
    return 1;
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
    EFI_STATUS status;
    EFI_BOOT_SERVICES *BS = SystemTable->BootServices;

    EFI_LOADED_IMAGE_PROTOCOL *LoadedImage = (void *)0;
    EFI_FILE_PROTOCOL *Root = (void *)0;
    EFI_FILE_PROTOCOL *KernelFile = (void *)0;

    Elf64_Ehdr ehdr;
    Elf64_Phdr *phdrs = (void *)0;
    Elf64_Shdr *shdrs = (void *)0;
    Elf64_Sym  *syms  = (void *)0;
    char       *strs  = (void *)0;

    /* FIXED (v4.11.0): AUDIT-6D-TOCTOU — the single in-memory copy of the
     * kernel image used for authentication and for loading (see
     * kernel_image_load()). */
    struct kernel_image kernel_image = { (uint8_t *)0, 0 };

    /* FIXED (v4.7.0): uefi_kernel_entry() is declared __attribute__((ms_abi))
     * (arguments in RCX/RDX).  A plain C function pointer generates SysV
     * code (RDI/RSI), so the kernel read a garbage boot magic from RCX and
     * halted with "bad boot magic" even after every loader bug was fixed.
     * The pointer type must carry the same calling convention. */
    void (__attribute__((ms_abi)) *kernel_entry)(uint32_t, void *, uint64_t, uint64_t) = (void *)0;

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
    uint64_t kaslr_slide = 0;      /* L1: applied to every segment */
    uint64_t rela_start = 0;       /* L1: .rela.dyn bounds (link-time) */
    uint64_t rela_end = 0;
    uint64_t bootstub_start = 0;   /* P2-19: .bootstub bounds (link-time) */
    uint64_t bootstub_end = 0;

    /* Frame buffer description (filled before EBS, consumed by the kernel) */
    int fb_valid = 0;

    /*
     * FIXED (v4.7.9): kernel discovery across every SimpleFileSystem
     * volume, plus the runtime-services handoff state.
     */
    EFI_HANDLE *volumes = (void *)0;
    uint64_t volume_count = 0;
    int volumes_allocated = 0;
    int chosen_volume = -1;
    int chosen_path_index = -1;
    char chosen_path_str[KERNEL_PATH_MAX];
    char loader_dir[KERNEL_PATH_MAX];
    int loader_dir_ok = 0;
    char candidates[KERNEL_CANDIDATE_MAX][KERNEL_PATH_MAX];
    int candidate_count = 0;
    EFI_RUNTIME_SERVICES *RT = SystemTable->RuntimeServices;
    int rt_ready = 0;

    ldr_trace("\r\nLDR:start\r\n");

    /*
     * FIXED (v4.14.0): P2-22 — resolve our own load device BEFORE the
     * first-boot enrollment step.  Enrollment may only read *.auth from the
     * volume that loaded this loader; a second SimpleFileSystem volume must
     * never be able to inject PK/KEK/db while the firmware is in Setup Mode.
     * (This used to be Step 1 below, i.e. AFTER enrollment had already
     * scanned every SFS volume.)
     */
    status = BS->HandleProtocol(ImageHandle, (EFI_GUID *)&gLoadedImageGuid,
                                (void **)&LoadedImage);
    if (EFI_ERROR(status) || !LoadedImage) {
        conout(SystemTable, (CHAR16 *)L"\r\nERROR: Cannot get LoadedImageProtocol\r\n");
        return status;
    }

    /* L5: first boot after provisioning media is built - enroll the platform
     * keys before anything else looks at Secure Boot state.  The firmware has
     * to be switched on first: with the enable flag clear it refuses the
     * authenticated writes outright. */
    aurora_enable_secureboot(SystemTable->RuntimeServices, SystemTable);
    if (aurora_try_enroll(BS, SystemTable->RuntimeServices, SystemTable,
                          LoadedImage->DeviceHandle)) {
        conout(SystemTable,
               (CHAR16 *)L"Secure Boot: reboot to boot with enforcement active\r\n");
    }

    /* L5: revocation.  A dbx append is authorised by the KEK, so it is legal
     * with Secure Boot already on - unlike PK/KEK/db, which need Setup Mode.
     * This call was lost once when the enrollment block above was rewritten;
     * the acceptance script only notices because the *next* boot must refuse
     * the revoked signer, so keep the two together. */
    aurora_apply_dbx(BS, SystemTable->RuntimeServices, SystemTable,
                     LoadedImage->DeviceHandle);

    /* FIXED (v4.7.9): signed-kernel authentication result (published in
     * boot_info v3; the kernel logs it instead of assuming a policy). */
    int sb_secure_boot = 0;
    int sb_policy = 0;
    int sb_verified = 0;
    uint32_t sb_fail_reason = 0;

    /* FIXED (v4.7.8): ACPI results, gathered while Boot Services are alive. */
    uint64_t acpi_rsdp_pa = 0;
    uint32_t acpi_copied  = 0;
    uint32_t acpi_madt_ok = 0;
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
     * Step 1: the Loaded Image Protocol was resolved before enrollment
     * (FIXED (v4.14.0): P2-22 — see the start of efi_main).
     * ============================================================ */

    /* ============================================================
     * Step 2: Find the kernel image on any SimpleFileSystem volume.
     *
     * FIXED (v4.7.9): the old code opened only LoadedImage->DeviceHandle
     * and tried exactly \boot\kernel.elf then \kernel.elf.  On a real
     * machine the kernel may live on a second ESP, in the loader's own
     * directory, or under another common layout name, so every
     * SimpleFileSystem volume is enumerated (own volume first) and an
     * ordered candidate list is tried on each.
     * ============================================================ */
    {
        loader_dir_ok = loader_dir_from_device_path(LoadedImage->FilePath,
                                                    loader_dir,
                                                    sizeof(loader_dir));
        if (loader_dir_ok && candidate_count < KERNEL_CANDIDATE_MAX) {
            str_copy_cat(candidates[candidate_count], loader_dir, "kernel.elf",
                         KERNEL_PATH_MAX);
            candidate_count++;
        }
        {
            static const char *const default_paths[] = {
                "\\boot\\kernel.elf",
                "\\kernel.elf",
                "\\EFI\\AURORA\\kernel.elf",
                "\\EFI\\BOOT\\kernel.elf",
                "\\aurora\\kernel.elf",
                "\\boot\\KERNEL.ELF",
                "\\EFI\\BOOT\\KERNEL.ELF",
            };
            for (uint64_t i = 0;
                 i < sizeof(default_paths) / sizeof(default_paths[0]) &&
                 candidate_count < KERNEL_CANDIDATE_MAX;
                 i++) {
                str_copy_cat(candidates[candidate_count], default_paths[i], "",
                             KERNEL_PATH_MAX);
                candidate_count++;
            }
        }

        status = BS->LocateHandleBuffer(2 /* ByProtocol */,
                                        (EFI_GUID *)&gSfsGuid, (void *)0,
                                        &volume_count, &volumes);
        if (!EFI_ERROR(status) && volumes && volume_count > 0) {
            volumes_allocated = 1;
        } else {
            /* Firmware without LocateHandleBuffer (or no matching handles):
             * fall back to the pre-v4.7.9 behaviour — the volume that loaded
             * this image.  The rest of the loop then works on one entry. */
            static EFI_HANDLE fallback_volume[1];
            volumes = fallback_volume;
            fallback_volume[0] = LoadedImage->DeviceHandle;
            volume_count = 1;
            volumes_allocated = 0;
        }

        /* Put the loader's own volume first, then try all of them. */
        for (uint64_t vi = 0; vi < volume_count; vi++) {
            if (volumes[vi] == LoadedImage->DeviceHandle) {
                EFI_HANDLE tmp = volumes[0];
                volumes[0] = volumes[vi];
                volumes[vi] = tmp;
                break;
            }
        }

        for (uint64_t vi = 0; vi < volume_count && !KernelFile; vi++) {
            EFI_STATUS ost = open_kernel_on_volume(BS, volumes[vi], candidates,
                                                   candidate_count, &KernelFile,
                                                   &Root, &chosen_path_index);
            if (!EFI_ERROR(ost) && KernelFile) {
                chosen_volume = (int)vi;
                str_copy_cat(chosen_path_str,
                             candidates[chosen_path_index >= 0 ? chosen_path_index : 0],
                             "", sizeof(chosen_path_str));
                break;
            }
        }

        if (volumes_allocated && volumes) {
            BS->FreePool(volumes);
            volumes = (void *)0;
            volumes_allocated = 0;
        }

        if (!KernelFile) {
            conout(SystemTable, (CHAR16 *)L"\r\nERROR: kernel image not found on any SimpleFileSystem volume\r\n");
            conout(SystemTable, (CHAR16 *)L"       tried the loader's own ESP and every other volume\r\n");
            status = EFI_LOAD_ERROR;
            goto fail;
        }

        conout(SystemTable, (CHAR16 *)L"\r\nKernel: loaded from ");
        conout(SystemTable, (CHAR16 *)(chosen_volume == 0
                                           ? L"own ESP: "
                                           : L"alternate ESP: "));
        {
            CHAR16 wpath[KERNEL_PATH_MAX];
            ascii_to_wide(wpath, chosen_path_str);
            conout(SystemTable, wpath);
        }
        conout(SystemTable, (CHAR16 *)L"\r\n");
    }

    /* ============================================================
     * Step 3: Read the whole kernel image once and validate its ELF header.
     *
     * FIXED (v4.11.0): AUDIT-6D-TOCTOU — the digest used for authentication
     * (Step 3b) and the bytes copied into memory (Steps 4/5) used to come
     * from two independent reads of the same volume file, so anything able
     * to write that volume in between could swap the image after it had been
     * verified.  The file is now read exactly once into loader-owned memory
     * and every later step uses that single buffer (see
     * kernel_image_load()): verification and use are the same bytes.
     * ============================================================ */
    {
        if (!kernel_image_load(BS, KernelFile, &kernel_image)) {
            conout(SystemTable, (CHAR16 *)L"\r\nERROR: Cannot read the kernel image into memory\r\n");
            status = EFI_LOAD_ERROR;
            goto fail;
        }
        /* The image is fully buffered; the volume file handle is closed now
         * and never trusted again.  Root stays open until the detached
         * signature has been read in Step 3b. */
        KernelFile->Close(KernelFile);
        KernelFile = (void *)0;

        zero_mem(&ehdr, sizeof(ehdr));
        if (!kernel_image_read(&kernel_image, 0, sizeof(ehdr), &ehdr)) {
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
     * Step 3b: authenticate the kernel image BEFORE it is loaded.
     *
     * FIXED (v4.7.11): this used to run after Step 4 had already written the
     * kernel's PT_LOAD segments into memory.  Refusing the handoff still
     * prevented execution, but an untrusted image had already been copied
     * over the kernel's link-time addresses — and the ordering made "verify
     * then load" impossible to reason about.  The check now sits between the
     * ELF header validation and the segment copy.
     *
     * Secure Boot / signed loading.  The policy is: if the firmware reports
     * SecureBoot=1 (or this loader was built with -DLOADER_FORCE_SB=1 for
     * testing), the kernel must carry a valid detached signature; otherwise
     * refuse to hand off.  When Secure Boot is positively off the signature
     * is still checked (and reported) when present, but absence is not fatal.
     *
     * FIXED (v4.11.0): AUDIT-6D-SB-FAILOPEN — the firmware state is no longer
     * "off unless proven on".  Only a successfully read SecureBoot=0 (or a
     * platform that does not implement Secure Boot at all) turns enforcement
     * off; an unreadable state fails closed and enforces the signature
     * policy, unless SetupMode=1 proves enforcement is impossible.
     *
     * Self-written crypto: SHA-256 over the whole ELF + RSA-2048 PKCS#1 v1.5
     * verification (boot/sb_sha256.c, boot/sb_rsa.c, boot/sb_verify.c).
     * The loader itself must still be signed by the platform key for real
     * Secure Boot; this closes the kernel-image link of the chain.
     * ============================================================ */
    {
        uint64_t sb_state_status = 0;
        int sb_state = read_secure_boot_variable(RT, &sb_state_status);
        int forced = 0;
#ifdef LOADER_FORCE_SB
        forced = 1;
#endif
        int have_sig = 0;
        int verified = 0;

        if (sb_state == SB_VAR_ON) {
            sb_secure_boot = 1;
        } else if (sb_state == SB_VAR_OFF) {
            sb_secure_boot = 0;
        } else if (sb_state == SB_VAR_ABSENT) {
            /* EFI_NOT_FOUND: this platform does not implement UEFI Secure
             * Boot at all (the variable only exists when the feature does).
             * A defined "not supported" state, reported honestly - not a
             * read failure silently treated as off. */
            sb_secure_boot = 0;
            ldr_trace("LDR:sbstate=absent\r\n");
            conout(SystemTable, (CHAR16 *)L"SECBOOT: firmware exposes no SecureBoot variable (platform does not implement UEFI Secure Boot)\r\n");
        } else {
            /* FAIL-CLOSED: the Secure Boot state could not be read.  A
             * firmware that cannot answer must never downgrade the policy.
             * The only way back out is a positive proof that enforcement is
             * impossible: SetupMode=1 means no Platform Key is enrolled. */
            uint64_t setup_status = 0;
            int setup = read_setup_mode_variable(RT, &setup_status);

            ldr_trace("LDR:sbstate=readerror status=");
            ldr_trace_hex(sb_state_status);
            ldr_trace(" setup=");
            ldr_trace_hex(setup_status);
            ldr_trace("\r\n");

            if (setup == SB_VAR_ON) {
                sb_secure_boot = 0;
                conout(SystemTable, (CHAR16 *)L"SECBOOT: WARNING: SecureBoot variable is unreadable but SetupMode=1 (no PK enrolled), so Secure Boot cannot be enforcing; continuing unenforced\r\n");
            } else {
                /* Publish the conservative assumption this boot enforces,
                 * not a fabricated "off". */
                sb_secure_boot = 1;
                conout(SystemTable, (CHAR16 *)L"SECBOOT: WARNING: cannot determine Secure Boot state (firmware read failed); treating it as ENABLED (fail-closed)\r\n");
            }
        }
        sb_policy = (sb_secure_boot || forced) ? 1 : 0;

        {
            uint8_t digest[SB_SHA256_DIGEST_SIZE];
            struct sb_signature_header sig;
            int ls;

            /* Hash the SAME buffered bytes that Steps 4/5 load (TOCTOU fix). */
            hash_kernel_image(&kernel_image, digest);
            ls = Root ? load_kernel_signature(BS, Root, chosen_path_str, &sig) : 0;
            if (ls == 1) {
                have_sig = 1;
                if (!bytes_equal(sig.sha256, digest, SB_SHA256_DIGEST_SIZE)) {
                    sb_fail_reason = 3u;   /* file digest mismatch */
                } else if (!sb_verify_digest(&sig, digest)) {
                    sb_fail_reason = 4u;   /* RSA verification failed */
                } else {
                    verified = 1;
                    sb_fail_reason = 0;
                }
            } else {
                sb_fail_reason = (ls == 0) ? 1u : 2u;
            }
        }
        sb_verified = verified;

        conout(SystemTable, (CHAR16 *)L"\r\nSECBOOT: firmware secure boot=");
        conout(SystemTable, sb_secure_boot ? (CHAR16 *)L"1" : (CHAR16 *)L"0");
        conout(SystemTable, (CHAR16 *)L", enforcement=");
        conout(SystemTable, sb_policy ? (CHAR16 *)L"on" : (CHAR16 *)L"off");
        conout(SystemTable, (CHAR16 *)L", signature=");
        conout(SystemTable, have_sig ? (CHAR16 *)L"present" : (CHAR16 *)L"absent");
        conout(SystemTable, (CHAR16 *)L", verified=");
        conout(SystemTable, verified ? (CHAR16 *)L"yes" : (CHAR16 *)L"no");
        conout(SystemTable, (CHAR16 *)L"\r\n");

        if (sb_policy && !verified) {
            conout(SystemTable, (CHAR16 *)L"SECURITY VIOLATION: kernel image is not signed by a trusted key\r\n");
            conout(SystemTable, (CHAR16 *)L"       reason code=");
            conout_hex(SystemTable, sb_fail_reason);
            conout(SystemTable, (CHAR16 *)L" (1 missing .sig, 2 bad .sig, 3 file digest mismatch, 4 RSA verify failed)\r\n");
            conout(SystemTable, (CHAR16 *)L"       refusing to hand off to the kernel\r\n");
            status = EFI_STATUS_SECURITY_VIOLATION;
            goto fail;
        }
    }

    /* The detached signature has been consumed and the kernel image is in
     * loader memory: the volume handle is no longer needed (and closing it
     * here, before the memory map is sampled, keeps the EBS map key stable). */
    if (Root) {
        Root->Close(Root);
        Root = (void *)0;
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

        /* The program header table comes from the authenticated in-memory
         * image; kernel_image_read() rejects a table that lies outside it. */
        zero_mem(phdrs, phdr_size);
        if (!kernel_image_read(&kernel_image, ehdr.e_phoff, phdr_size, phdrs)) {
            conout(SystemTable, (CHAR16 *)L"\r\nERROR: kernel program headers lie outside the image\r\n");
            status = EFI_LOAD_ERROR;
            goto fail;
        }

        /* ------------------------------------------------------------
         * L1: load every PT_LOAD segment at a randomized base.
         *
         * The kernel is a PIE; the slide chosen here is applied to every
         * segment, to the .rela.dyn table and to the entry symbol.  A
         * collision with firmware memory shows up as a failed
         * AllocateAddress(); the loader then frees what it took and retries
         * at the link-time base (slide = 0), reporting that honestly.
         * ------------------------------------------------------------ */
        uint64_t image_span = 0;
        for (uint16_t i = 0; i < ehdr.e_phnum; i++) {
            Elf64_Phdr *ph = &phdrs[i];
            if (ph->p_type != PT_LOAD || ph->p_memsz == 0) continue;
            uint64_t end = ph->p_paddr + ph->p_memsz;
            if (end > image_span) image_span = end;
        }
        if (image_span > KERNEL_LINK_BASE)
            image_span -= KERNEL_LINK_BASE;
        else
            image_span = 0;

        /* FIXED (v4.9.3): E-KASLR-FAIL — neither load attempt may be assumed
         * to have succeeded.  The old code fell through the retry loop and
         * carried on with kaslr_slide = 0 even when BOTH attempts had failed,
         * so it then resolved the kernel entry symbol, applied .rela.dyn
         * relocations (i.e. WROTE to addresses that were never allocated) and
         * jumped into unloaded memory.  Fail closed instead. */
        int kernel_loaded = 0;
        for (int attempt = 0; attempt < 2; attempt++) {
            uint64_t slide = (attempt == 0) ? pick_kernel_slide(image_span) : 0;
            int loaded = 1;
            uint16_t loaded_last = 0;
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
                    ph->p_paddr + slide + ph->p_memsz > BOOT_IDENTITY_SIZE) {
                    conout(SystemTable, (CHAR16 *)L"\r\nERROR: kernel segment is not identity-loadable\r\n");
                    status = EFI_LOAD_ERROR;
                    goto fail;
                }

                uint64_t pages = (ph->p_memsz + PAGE_SIZE_4K - 1) / PAGE_SIZE_4K;
                EFI_PHYSICAL_ADDRESS alloc_addr = ph->p_paddr + slide;
                status = BS->AllocatePages(AllocateAddress, EfiLoaderData, pages,
                                           &alloc_addr);
                if (EFI_ERROR(status) || alloc_addr != ph->p_paddr + slide) {
                    /* FIXED (v4.9.3): E-KASLR-DIAG — name the firmware memory
                     * type that blocks the segment (print_map_entry() existed
                     * but was never called, which also made it dead code). */
                    print_map_entry(BS, SystemTable, ph->p_paddr + slide);
                    loaded = 0;
                    loaded_last = i;
                    break;
                }

                /* Zero the whole segment (covers .bss past p_filesz). */
                zero_mem((void *)(uintptr_t)alloc_addr, ph->p_memsz);

                if (ph->p_filesz > 0) {
                    /* Copy out of the authenticated in-memory image (the
                     * bytes that were hashed), not from the volume. */
                    if (!kernel_image_read(&kernel_image, ph->p_offset,
                                           ph->p_filesz,
                                           (void *)(uintptr_t)alloc_addr)) {
                        conout(SystemTable, (CHAR16 *)L"\r\nERROR: kernel segment data lies outside the image\r\n");
                        status = EFI_LOAD_ERROR;
                        goto fail;
                    }
                }
            }

            if (loaded) {
                kaslr_slide = slide;
                kernel_loaded = 1;
                break;
            }

            /* Release every segment this attempt reserved, then retry.
             * FIXED (v4.13.0): AUDIT-P1-14 — loaded_last is the index of the
             * segment whose AllocatePages FAILED (nothing was reserved for
             * it).  `j <= loaded_last` handed that never-allocated range to
             * FreePages, which corrupts the firmware memory map (OVMF DEBUG
             * asserts; RELEASE can merge it into the free list).  Only
             * segments strictly before the failure were allocated. */
            for (uint16_t j = 0; j < loaded_last && j < ehdr.e_phnum; j++) {
                Elf64_Phdr *ph = &phdrs[j];
                if (ph->p_type != PT_LOAD || ph->p_memsz == 0) continue;
                uint64_t pages = (ph->p_memsz + PAGE_SIZE_4K - 1) / PAGE_SIZE_4K;
                BS->FreePages(ph->p_paddr + slide, pages);
            }
            conout(SystemTable, (CHAR16 *)L"KASLR: candidate base occupied, retrying at the link address\r\n");
        }

        /* FIXED (v4.9.3): E-KASLR-FAIL — see the flag declaration above. */
        if (!kernel_loaded) {
            conout(SystemTable,
                   (CHAR16 *)L"\r\nERROR: cannot load the kernel at any base "
                             L"(KASLR candidate and link address both refused)\r\n");
            status = EFI_LOAD_ERROR;
            goto fail;
        }

        conout(SystemTable, (CHAR16 *)L"KASLR: loader slide=");
        conout_hex(SystemTable, kaslr_slide);
        conout(SystemTable, (CHAR16 *)L"\r\n");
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
        /* Section headers come from the same authenticated buffer. */
        zero_mem(shdrs, shdr_size);
        if (!kernel_image_read(&kernel_image, ehdr.e_shoff, shdr_size, shdrs)) {
            conout(SystemTable, (CHAR16 *)L"\r\nERROR: kernel section headers lie outside the image\r\n");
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

        if (!kernel_image_read(&kernel_image, symtab->sh_offset,
                               symtab->sh_size, syms) ||
            !kernel_image_read(&kernel_image, strtab->sh_offset,
                               strtab->sh_size, strs)) {
            conout(SystemTable, (CHAR16 *)L"\r\nERROR: kernel symbol table lies outside the image\r\n");
            status = EFI_LOAD_ERROR;
            goto fail;
        }

        {
            uint64_t sym_count = symtab->sh_size / sizeof(Elf64_Sym);
            for (uint64_t i = 0; i < sym_count; i++) {
                if (syms[i].st_name < strtab->sh_size) {
                    const char *nm = strs + syms[i].st_name;
                    uint64_t avail = strtab->sh_size - syms[i].st_name;
                    if (str_eq_limited(nm, avail, "__rela_start"))
                        rela_start = syms[i].st_value;
                    else if (str_eq_limited(nm, avail, "__rela_end"))
                        rela_end = syms[i].st_value;
                    else if (str_eq_limited(nm, avail, "__bootstub_start"))
                        bootstub_start = syms[i].st_value;
                    else if (str_eq_limited(nm, avail, "__bootstub_end"))
                        bootstub_end = syms[i].st_value;
                }
                if (syms[i].st_shndx == 0) continue;            /* undefined */
                if (syms[i].st_value == 0) continue;
                uint8_t type = syms[i].st_info & 0x0F;
                if (type != STT_FUNC && type != STT_NOTYPE) continue;
                if (syms[i].st_name >= strtab->sh_size) continue;
                if (!kernel_entry &&
                    str_eq_limited(strs + syms[i].st_name,
                                   strtab->sh_size - syms[i].st_name,
                                   "uefi_kernel_entry")) {
                    kernel_entry =
                        (void (__attribute__((ms_abi)) *)(uint32_t, void *, uint64_t, uint64_t))
                        (uintptr_t)(syms[i].st_value + kaslr_slide);
                    /* No early break: the same pass also collects the
                     * .rela.dyn bounds, and symbol order is not guaranteed. */
                }
            }
        }
    }

    if (!kernel_entry) {
        conout(SystemTable, (CHAR16 *)L"\r\nERROR: uefi_kernel_entry symbol not found\r\n");
        status = EFI_LOAD_ERROR;
        goto fail;
    }

    /* ============================================================
     * L1: apply .rela.dyn to the relocated image.
     *
     * The kernel is loaded as a PIE; every absolute pointer in its
     * .data/.rodata is recorded as an R_X86_64_RELATIVE entry.  The table is
     * located through the __rela_start/__rela_end symbols (the section
     * itself is an ordinary PROGBITS section, see tools/elf_embed_relocs.py).
     * ============================================================ */
    uint64_t reloc_applied = 0;    /* L1: reported to the kernel */
    if (kaslr_slide) {
        uint64_t applied = 0, skipped = 0;
        if (rela_start == 0 || rela_end <= rela_start ||
            (rela_end - rela_start) % sizeof(Elf64_Rela) != 0) {
            conout(SystemTable, (CHAR16 *)L"ERROR: .rela.dyn bounds are unusable\r\n");
            status = EFI_LOAD_ERROR;
            goto fail;
        }
        Elf64_Rela *rel = (Elf64_Rela *)(uintptr_t)(rela_start + kaslr_slide);
        uint64_t count = (rela_end - rela_start) / sizeof(Elf64_Rela);
        for (uint64_t i = 0; i < count; i++) {
            uint64_t rtype = rel[i].r_info & 0xFFFFFFFFULL;
            if (rtype == 0) continue;          /* R_X86_64_NONE: padding */
            if (rtype != R_X86_64_RELATIVE) {
                skipped++;
                continue;
            }
            uint64_t target = rel[i].r_offset;
            if (target < KERNEL_LINK_BASE) target += KERNEL_LINK_BASE;
            target += kaslr_slide;
            *(uint64_t *)(uintptr_t)target = (uint64_t)rel[i].r_addend + kaslr_slide;
            applied++;
        }
        reloc_applied = applied;
        conout(SystemTable, (CHAR16 *)L"KASLR: relocations applied=");
        conout_hex(SystemTable, applied);
        conout(SystemTable, (CHAR16 *)L", skipped=");
        conout_hex(SystemTable, skipped);
        conout(SystemTable, (CHAR16 *)L"\r\n");
        if (skipped != 0) {
            conout(SystemTable, (CHAR16 *)L"ERROR: unexpected relocation types in the kernel image\r\n");
            status = EFI_LOAD_ERROR;
            goto fail;
        }
    }

    /* FIXED (v4.11.0): AUDIT-6D-TOCTOU — every consumer of the kernel image
     * (digest, PT_LOAD segments, section and symbol tables) has run from the
     * single in-memory copy; release it now, before the boot-services memory
     * map is sampled.  The volume handles were already closed in Steps 3/3b,
     * so no handle is open past this point either.
     *
     * FIXED (v4.6.0): RPT-§13.2 — closing handles frees pool memory and
     * therefore changes the map key that ExitBootServices() validates, so all
     * of it happens before GetMemoryMap(). */
    kernel_image_release(BS, &kernel_image);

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
             * FIXED (v4.7.9): the framebuffer is mapped into the kernel half
             * of the bootstrap page tables (PML4[256], see
             * build_fb_mapping) instead of being reached through the 0..1 GiB
             * identity map.  exec()-created address spaces only keep the
             * 0..1 GiB identity subtree, so drawing through a physical
             * framebuffer address (OVMF: 0xFD000000) from user task context
             * used to page fault.  Any physical framebuffer that fits the
             * mapping window is now supported.
             */
            if (fb_addr < PAGE_SIZE_4K) {
                fb_valid = 0;
            } else {
                uint64_t fb_size = (uint64_t)fb_pitch * fb_height;
                if (fb_size == 0 || fb_size > FB_MAX_SIZE) {
                    conout(SystemTable, (CHAR16 *)L"\r\nWARNING: GOP framebuffer is too large to map; using serial console\r\n");
                    fb_valid = 0;
                } else {
                    conout(SystemTable, (CHAR16 *)L"\r\nKernel: GOP framebuffer will be mapped into the kernel half (PML4[256])\r\n");
                }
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
    /*
     * ACPI: look the RSDP up in the EFI configuration table and make sure the
     * kernel can actually read it (see acpi_prepare).  Must happen while Boot
     * Services are still available (pool/page allocation).
     */
    {
        void *rsdp = find_rsdp(SystemTable);
        if (rsdp) {
            struct acpi_handoff h = acpi_prepare(BS, (uint64_t)(uintptr_t)rsdp);
            acpi_rsdp_pa = h.rsdp;
            acpi_copied  = h.copied;
            acpi_madt_ok = h.madt_ok;
            conout(SystemTable, (CHAR16 *)L"\r\nACPI: RSDP at ");
            conout_hex(SystemTable, (uint64_t)(uintptr_t)rsdp);
            conout(SystemTable, h.madt_ok
                    ? (h.copied ? (CHAR16 *)L" (relocated below 1GiB, MADT copied)"
                                : (CHAR16 *)L" (used in place, MADT found)")
                    : (CHAR16 *)L" (MADT not found - ACPI will be unusable)");
            conout(SystemTable, (CHAR16 *)L"\r\n");
        } else {
            conout(SystemTable, (CHAR16 *)L"\r\nACPI: no RSDP in the EFI configuration table\r\n");
        }
    }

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
        boot_info->version = UEFI_BOOT_INFO_VERSION;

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
    /*
     * FIXED (v4.7.8): say so when the map did not fit instead of silently
     * dropping descriptors (the kernel would treat occupied memory as free).
     */
    if (desc_size && (mmap_size / desc_size) > UEFI_MMAP_MAX_ENTRIES) {
        boot_info->mmap_truncated = 1;
        conout(SystemTable, (CHAR16 *)L"WARNING: UEFI memory map truncated to 512 entries\r\n");
    }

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

    /* FIXED (v4.7.8): publish the ACPI handoff (see acpi_prepare). */
    boot_info->acpi_rsdp        = acpi_rsdp_pa;
    boot_info->acpi_rsdp_copied = acpi_copied;
    boot_info->acpi_madt_ok     = acpi_madt_ok;

    /* FIXED (v4.7.9): publish the image-authentication verdict. */
    boot_info->secure_boot    = (uint32_t)sb_secure_boot;
    boot_info->sb_policy      = (uint32_t)sb_policy;
    boot_info->sb_verified    = (uint32_t)sb_verified;
    boot_info->sb_fail_reason = sb_fail_reason;

    /*
     * FIXED (v4.7.9): publish the runtime-services handoff.
     *
     * The table pointer and the EfiRuntimeServicesCode/Data ranges are
     * recorded here (plain memory writes; no boot services).  The actual
     * SetVirtualAddressMap() call must happen after ExitBootServices() —
     * EDK2 rejects it before — and runs in Step 11 before the kernel jump.
     * When a runtime range lies outside the loader's 0..4 GiB identity map
     * the kernel would fault the first time it executed firmware code, so
     * degrade to "runtime unavailable" instead of handing over a trap.
     */
    boot_info->rt_table = (uint64_t)(uintptr_t)RT;
    boot_info->rt_mode = 0;
    boot_info->rt_set_virtual_status = 0;
    if (RT && RT->GetTime && RT->GetVariable && RT->ResetSystem) {
        if (collect_runtime_regions(mmap, mmap_size, desc_size, boot_info)) {
            boot_info->rt_mode = 1;   /* physical until Step 11 upgrades it */
            rt_ready = 1;
            conout(SystemTable, (CHAR16 *)L"RT: runtime services at ");
            conout_hex(SystemTable, (uint64_t)(uintptr_t)RT);
            conout(SystemTable, (CHAR16 *)L", regions=");
            conout_hex(SystemTable, (uint64_t)boot_info->rt_region_count);
            conout(SystemTable, (CHAR16 *)L" (all inside the 0-1GiB kernel identity window)\r\n");
        } else {
            conout(SystemTable, (CHAR16 *)L"RT: runtime code/data lies above 1GiB (not reachable from exec address spaces); runtime calls disabled\r\n");
        }
    } else {
        conout(SystemTable, (CHAR16 *)L"RT: firmware exposes no usable runtime table\r\n");
    }

    /* ============================================================
     * Step 9: Build the bootstrap page tables (they are already reserved).
     * ============================================================ */
    build_identity_paging(pt_base);

    /*
     * FIXED (v4.7.9): map the linear GOP framebuffer into the kernel half
     * (PML4[256]) and hand the kernel the virtual address.  See
     * build_fb_mapping() for why the identity address is not usable from
     * user task context.
     */
    if (fb_valid) {
        uint64_t fb_pa = fb_addr;
        uint64_t fb_size = (uint64_t)fb_pitch * fb_height;
        uint64_t fb_va = build_fb_mapping(pt_base, fb_pa, fb_size);
        if (fb_va) {
            fb_addr = fb_va;
            boot_info->fb_addr = fb_va;
            conout(SystemTable, (CHAR16 *)L"FB: mapped physical ");
            conout_hex(SystemTable, fb_pa);
            conout(SystemTable, (CHAR16 *)L" -> kernel VA ");
            conout_hex(SystemTable, fb_va);
            conout(SystemTable, (CHAR16 *)L"\r\n");
        } else {
            conout(SystemTable, (CHAR16 *)L"WARNING: cannot map the GOP framebuffer; using serial console\r\n");
            fb_valid = 0;
            boot_info->fb_valid = 0;
            boot_info->fb_addr = 0;
        }
    }

    /*
     * FIXED (v4.14.0): P2-19 — the Multiboot stub (and the bootstrap page
     * tables beside it) occupies its own 2 MiB-aligned page.  This UEFI path
     * never runs that stub, so its huge page can be made non-executable now:
     * the page tables inside stay writable, which gives W^X (RW+NX).
     */
    if (bootstub_start && bootstub_end > bootstub_start) {
        if (protect_bootstub_huge(pt_base, bootstub_start + kaslr_slide,
                                  bootstub_end + kaslr_slide)) {
            conout(SystemTable, (CHAR16 *)L"W^X: boot stub page marked NX\r\n");
        } else {
            conout(SystemTable, (CHAR16 *)L"WARNING: boot stub page is not NX (unexpected layout)\r\n");
        }
    } else {
        conout(SystemTable, (CHAR16 *)L"WARNING: no __bootstub_* symbols; boot stub page not sealed\r\n");
    }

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
     * First tell the firmware that runtime services will be called through
     * virtual addresses (FIXED v4.7.9): the loader's own page tables map
     * 0..4 GiB identity, so "virtual == physical" is a legal virtual map and
     * the published EFI_RUNTIME_SERVICES table keeps working unchanged in
     * the kernel.  Then mask maskable interrupts (the firmware may have left
     * its timer running; our IDT is not installed yet) and install the
     * identity map that was built above.  Everything after this point runs
     * from memory that the new page table maps.
     * ============================================================ */
    if (rt_ready) {
        install_runtime_virtual_map(RT, mmap, mmap_size, desc_size,
                                    desc_version, boot_info);
    }

    /* FIXED (v4.14.0): P2-19 — activate NXE before a CR3 with an NX PDE. */
    loader_enable_efer_nxe();
    asm volatile ("cli" ::: "memory");
    asm volatile ("mov %0, %%cr3" : : "r"(pml4_pa) : "memory");

    /* L1: hand the slide to the kernel so kaslr_offset matches reality. */
    kernel_entry(UEFI_BOOT_MAGIC, boot_info, kaslr_slide, reloc_applied);

    /* Should never return. */
    for (;;) {
        asm volatile ("hlt");
    }

fail:
    /* Every error path above runs with Boot Services still active. */
    if (volumes_allocated && volumes) BS->FreePool(volumes);
    kernel_image_release(BS, &kernel_image);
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
