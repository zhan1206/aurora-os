/*
 * boot_info.h - Shared boot information structure
 *
 * Used by both the UEFI bootloader (boot/efi_main.c) and the kernel
 * (kernel/main.c) to pass boot-time data (memory map, framebuffer).
 *
 * For Multiboot boot, the kernel uses the Multiboot info structure.
 * For UEFI boot, the kernel uses struct uefi_boot_info.
 */
#ifndef BOOT_INFO_H
#define BOOT_INFO_H

#include <stdint.h>

/* Magic value indicating UEFI boot (passed as first argument to kernel_main) */
#define UEFI_BOOT_MAGIC   0xC0DEB007

/* v2 adds the ACPI handoff fields (v4.7.8).  The kernel accepts 1 and 2. */
#define UEFI_BOOT_INFO_VERSION 3

/*
 * v3 (v4.7.9) adds the UEFI Runtime Services handoff and the loader's
 * image-authentication policy.  The v1/v2 prefix of struct uefi_boot_info is
 * byte-for-byte unchanged, so a v2 loader can still boot a v3 kernel (the
 * kernel must not touch the v3 tail unless version >= 3).
 */
#define UEFI_RT_MAX_REGIONS 32

/* One EfiRuntimeServicesCode/Data range from the UEFI memory map. */
struct uefi_runtime_region {
    uint64_t start;        /* region base address (identity: physical == virtual) */
    uint64_t pages;        /* size in 4 KiB pages */
    uint32_t type;         /* UEFI_MMAP_RUNTIME_CODE / UEFI_MMAP_RUNTIME_DATA */
    uint32_t attributes;   /* EFI_MEMORY_* bits from the firmware descriptor */
};

/*
 * Maximum number of UEFI memory map entries we can store.
 * FIXED (v4.7.8): 256 entries (~8 KiB) was silently truncating on firmware
 * with many PCI holes; a real desktop board can exceed it.  The buffer is now
 * 512 entries (~16 KiB, five 4 KiB pages) and the loader records whether the
 * map still did not fit, so the kernel can say so instead of treating
 * occupied memory as free.
 */
#define UEFI_MMAP_MAX_ENTRIES  512

/* UEFI memory map entry (simplified from EFI_MEMORY_DESCRIPTOR) */
struct uefi_mmap_entry {
    uint64_t phys_start;       /* Physical start address */
    uint64_t num_pages;        /* Number of 4K pages */
    uint64_t attributes;       /* EFI_MEMORY_* flags */
    uint32_t type;             /* EfiConventionalMemory, etc. */
    uint32_t pad;
};

/* UEFI memory types (same as EFI memory types) */
#define UEFI_MMAP_RESERVED        0
#define UEFI_MMAP_LOADER_CODE     1
#define UEFI_MMAP_LOADER_DATA     2
#define UEFI_MMAP_BOOT_CODE       3
#define UEFI_MMAP_BOOT_DATA       4
#define UEFI_MMAP_RUNTIME_CODE    5
#define UEFI_MMAP_RUNTIME_DATA    6
#define UEFI_MMAP_CONVENTIONAL    7
#define UEFI_MMAP_UNUSABLE        8
#define UEFI_MMAP_ACPI_RECLAIM    9
#define UEFI_MMAP_ACPI_NVS       10
#define UEFI_MMAP_MMIO           11
#define UEFI_MMAP_MMIO_PORT      12
#define UEFI_MMAP_PAL_CODE       13
#define UEFI_MMAP_PERSISTENT     14

/* UEFI boot information structure */
struct uefi_boot_info {
    uint32_t magic;                             /* UEFI_BOOT_MAGIC */
    uint32_t version;                           /* 1 */

    /* Memory map */
    uint32_t mmap_num_entries;                  /* Number of entries in mmap[] */
    uint32_t mmap_desc_size;                    /* Size of each EFI_MEMORY_DESCRIPTOR */
    uint64_t mmap_key;                          /* Memory map key (for reference) */
    struct uefi_mmap_entry mmap[UEFI_MMAP_MAX_ENTRIES];

    /* Framebuffer (from GOP)
     *
     * FIXED (v4.7.9): fb_addr is the KERNEL VIRTUAL address the loader mapped
     * the linear framebuffer at (PML4[256], 0xFFFF800000000000-based).  The
     * physical address is not usable from exec()-created address spaces:
     * those only keep the 0..1 GiB kernel identity subtree, while real GOP
     * framebuffers sit far above 1 GiB (OVMF: 0xFD000000).  Use fb_addr
     * directly for drawing. */
    uint64_t fb_addr;                           /* kernel VA of framebuffer */
    uint32_t fb_width;                          /* Horizontal resolution */
    uint32_t fb_height;                         /* Vertical resolution */
    uint32_t fb_pitch;                          /* Bytes per scanline */
    uint32_t fb_bpp;                            /* Bits per pixel (typically 32) */
    uint8_t  fb_red_mask_size;                  /* Red mask size (bits) */
    uint8_t  fb_red_mask_pos;                   /* Red mask position */
    uint8_t  fb_green_mask_size;                /* Green mask size (bits) */
    uint8_t  fb_green_mask_pos;                 /* Green mask position */
    uint8_t  fb_blue_mask_size;                 /* Blue mask size (bits) */
    uint8_t  fb_blue_mask_pos;                  /* Blue mask position */
    uint8_t  fb_pixel_format;                   /* EFI_GRAPHICS_PIXEL_FORMAT */
    uint8_t  fb_valid;                          /* 1 if framebuffer is valid */

    /* FIXED (v4.7.8): ACPI handoff.  The loader looks the RSDP up in the EFI
     * configuration table and, when it is not already inside the kernel's
     * 1 GiB identity window, relocates the RSDP plus the root table and the
     * MADT below 1 GiB so the kernel can parse them.  Without this a UEFI
     * boot had no ACPI at all: no MADT (so one CPU even with -smp 4), no S5.
     */
    uint64_t acpi_rsdp;                         /* physical RSDP address, 0 = none */
    uint32_t acpi_rsdp_copied;                  /* 1 = loader-built copy below 1 GiB */
    uint32_t acpi_madt_ok;                      /* 1 = MADT copied and checksum-valid */
    uint32_t mmap_truncated;                    /* 1 = map did not fit in mmap[] */
    uint32_t reserved0;

    /* ============================================================
     * v3 (v4.7.9): UEFI Runtime Services handoff.
     *
     * The loader calls SetVirtualAddressMap() after ExitBootServices() with
     * an identity virtual map (virtual address == physical address) and
     * publishes the runtime table plus every EfiRuntimeServicesCode/Data
     * range.  Runtime ranges are required to live below 1 GiB: every exec()
     * address space carries only the 0..1 GiB kernel identity subtree, and
     * runtime calls can be issued from user task context (shutdown/reset),
     * so a range above 1 GiB would be a latent page fault.  If a range is
     * outside that window the loader publishes mode 0 ("unavailable")
     * instead of a table that would crash later.  When the firmware rejects
     * the identity map the loader falls back to physical mode (rt_mode == 1),
     * which is still a legal state for runtime calls: at that point the
     * physical and virtual addresses are identical.
     * ============================================================ */
    uint64_t rt_table;                          /* EFI_RUNTIME_SERVICES pointer */
    uint32_t rt_mode;                           /* 0 = none, 1 = physical, 2 = virtual */
    uint32_t rt_region_count;                   /* entries valid in rt_regions[] */
    uint64_t rt_set_virtual_status;             /* raw EFI_STATUS of SetVirtualAddressMap() */

    /* Image authentication policy (Secure Boot / signed kernel image). */
    uint32_t secure_boot;                       /* firmware SecureBoot variable (1 = on) */
    uint32_t sb_policy;                         /* 1 = kernel signature enforcement active */
    uint32_t sb_verified;                       /* 1 = kernel image signature verified */
    uint32_t sb_fail_reason;                    /* 0 none, 1 missing sig, 2 bad magic,
                                                 * 3 file hash mismatch, 4 RSA verify failed */
    uint32_t rt_reserved0;
    uint32_t rt_reserved1;

    struct uefi_runtime_region rt_regions[UEFI_RT_MAX_REGIONS];
};

#endif /* BOOT_INFO_H */