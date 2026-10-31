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
#define UEFI_BOOT_INFO_VERSION 2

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

    /* Framebuffer (from GOP) */
    uint64_t fb_addr;                           /* Physical address of framebuffer */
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
};

#endif /* BOOT_INFO_H */