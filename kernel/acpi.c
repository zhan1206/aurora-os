/*
 * acpi.c - ACPI power management implementation
 * ACPI (v4.2.6)
 *
 * Implements:
 *   - RSDP discovery by scanning EBDA and BIOS ROM areas
 *   - RSDT/XSDT parsing with checksum validation
 *   - MADT parsing for CPU topology (LAPIC, IOAPIC)
 *   - FADT parsing for PM1a_CNT and RESET_REG
 *   - ACPI shutdown (S5) via PM1a_CNT.SLP_EN
 *   - ACPI reboot via RESET_REG with keyboard controller fallback
 *
 * All ACPI tables are identity-mapped (physical = virtual).
 * The kernel identity-maps 0..KERNEL_PHYS_MAX (0x40000000 = 1GB).
 */

#include "acpi.h"
#include "efi_runtime.h"   /* FIXED (v4.7.9): firmware ResetSystem() */
#include "include/log.h"
#include "include/portio.h"
#include "include/hpet.h"
#include "pagetable.h"
#include <stdint.h>

/* ================================================================
 * Globals — cached ACPI tables
 * ================================================================ */
static struct rsdp_descriptor *g_rsdp = NULL;
static struct acpi_sdt_header  *g_rsdt = NULL;  /* raw SDT header (RSDT or XSDT) */
static struct acpi_madt        *g_madt = NULL;
static struct acpi_fadt        *g_fadt = NULL;
static int g_use_xsdt = 0;    /* 1 = using XSDT (64-bit), 0 = RSDT (32-bit) */
/* Which FADT fields are actually present in the table (its length varies
 * between ACPI revisions). */
static int g_fadt_has_pm1_cnt = 0;
static int g_fadt_has_pm1b   = 0;
static int g_fadt_has_reset   = 0;

/* ================================================================
 * Table bounds validation
 *
 * FIXED (v4.6.0): RPT-§11.3 — firmware tables are untrusted input.  Every
 * table length is now checked for a sane minimum/maximum and for the whole
 * [address, address+length) range being inside the identity-mapped region
 * before any byte of it is touched; before this, a corrupt length made
 * acpi_checksum()/the entry walk read arbitrary physical memory.
 * ================================================================ */
#define ACPI_MAX_TABLE_LEN  (1024U * 1024U)   /* sanity cap: 1 MiB */

static int acpi_table_range_ok(uint64_t addr, uint32_t len) {
    if (len < sizeof(struct acpi_sdt_header) || len > ACPI_MAX_TABLE_LEN) return 0;
    if (addr == 0 || addr >= KERNEL_PHYS_MAX) return 0;
    if (addr + (uint64_t)len < addr) return 0;              /* overflow */
    if (addr + (uint64_t)len > KERNEL_PHYS_MAX) return 0;   /* not mapped */
    return 1;
}

/* Read an SDT header only after proving its first bytes are mapped. */
static struct acpi_sdt_header *acpi_table_header(uint64_t addr) {
    if (addr == 0 || addr + sizeof(struct acpi_sdt_header) > KERNEL_PHYS_MAX) {
        return NULL;
    }
    return (struct acpi_sdt_header *)(uintptr_t)addr;
}

/* ================================================================
 * acpi_checksum: Validate ACPI checksum (sum of all bytes == 0)
 * ACPI (v4.2.6)
 * ================================================================ */
int acpi_checksum(void *table, uint32_t length) {
    uint8_t sum = 0;
    uint8_t *ptr = (uint8_t *)table;
    for (uint32_t i = 0; i < length; i++) {
        sum += ptr[i];
    }
    return (sum == 0);
}

/* ================================================================
 * RSDP search: scan memory for "RSD PTR " signature
 * ACPI (v4.2.6)
 *
 * Search order:
 *   1. EBDA (Extended BIOS Data Area): 0x80000 - 0x9FFFF
 *   2. BIOS ROM area: 0xE0000 - 0xFFFFF
 *
 * RSDP is always on a 16-byte boundary.
 *
 * FIXED (v4.2.7): BUG-ACPI-RSDP-SCAN — The RSDP itself is always in
 * the first 1 MB of physical memory.  However, the table pointers
 * inside the RSDP (RsdtAddress / XsdtAddress) may point above 1 GB
 * on some server platforms.  When using XSDT (revision >= 2), the
 * 64-bit XsdtAddress is used, which supports physical addresses
 * beyond 4 GB.  The identity-mapped region (KERNEL_PHYS_MAX = 1 GB)
 * is checked in acpi_find_table() when dereferencing table entries.
 * ================================================================ */
static struct rsdp_descriptor *acpi_scan_rsdp(void) {
    uint32_t scan_start, scan_end;

    /* Region 1: EBDA (0x80000 - 0x9FFFF) */
    scan_start = 0x00080000;
    scan_end   = 0x000A0000;
    for (uint32_t addr = scan_start; addr < scan_end; addr += 16) {
        if (addr >= KERNEL_PHYS_MAX) break;
        const char *sig = (const char *)(uintptr_t)addr;
        if (sig[0] == 'R' && sig[1] == 'S' && sig[2] == 'D' &&
            sig[3] == ' ' && sig[4] == 'P' && sig[5] == 'T' &&
            sig[6] == 'R' && sig[7] == ' ') {
            struct rsdp_descriptor *rsdp = (struct rsdp_descriptor *)(uintptr_t)addr;
            /* Validate RSDP checksum */
            /*
             * FIXED (v4.6.0): RPT-§11.3 — validate the RSDP length before
             * checksumming that many bytes.  For ACPI 1.0 the checksum
             * covers the fixed 20-byte structure; for 2.0+ the length
             * field must be at least 36 and at most one page.
             */
            uint32_t csum_len = 20;
            if (rsdp->revision >= 2) {
                csum_len = rsdp->length;
                if (csum_len < 36 || csum_len > 4096) continue;
            }
            if ((uint64_t)addr + csum_len > KERNEL_PHYS_MAX) continue;
            if (acpi_checksum(rsdp, csum_len)) {
                log_printf(LOG_LEVEL_INFO, "acpi: RSDP found in EBDA at 0x%x\n", addr);
                return rsdp;
            }
        }
    }

    /* Region 2: BIOS ROM area (0xE0000 - 0xFFFFF) */
    scan_start = 0x000E0000;
    scan_end   = 0x00100000;
    for (uint32_t addr = scan_start; addr < scan_end; addr += 16) {
        if (addr >= KERNEL_PHYS_MAX) break;
        const char *sig = (const char *)(uintptr_t)addr;
        if (sig[0] == 'R' && sig[1] == 'S' && sig[2] == 'D' &&
            sig[3] == ' ' && sig[4] == 'P' && sig[5] == 'T' &&
            sig[6] == 'R' && sig[7] == ' ') {
            struct rsdp_descriptor *rsdp = (struct rsdp_descriptor *)(uintptr_t)addr;
            /*
             * FIXED (v4.6.0): RPT-§11.3 — validate the RSDP length before
             * checksumming that many bytes.  For ACPI 1.0 the checksum
             * covers the fixed 20-byte structure; for 2.0+ the length
             * field must be at least 36 and at most one page.
             */
            uint32_t csum_len = 20;
            if (rsdp->revision >= 2) {
                csum_len = rsdp->length;
                if (csum_len < 36 || csum_len > 4096) continue;
            }
            if ((uint64_t)addr + csum_len > KERNEL_PHYS_MAX) continue;
            if (acpi_checksum(rsdp, csum_len)) {
                log_printf(LOG_LEVEL_INFO, "acpi: RSDP found in BIOS at 0x%x\n", addr);
                return rsdp;
            }
        }
    }

    return NULL;
}

/* ================================================================
 * acpi_find_table: Locate an ACPI table by 4-char signature
 * ACPI (v4.2.6)
 *
 * Iterates RSDT or XSDT entries, matches signature, validates checksum.
 * ================================================================ */
/* FIXED (v4.2.7): BUG-ACPI-LENGTH — Validate hdr->length before using it
 * for checksum verification.  A length of 0 or a value larger than 1MB
 * (0x100000) indicates a corrupted or malicious table and would cause
 * acpi_checksum() to scan invalid memory. */
struct acpi_sdt_header *acpi_find_table(const char *sig) {
    if (!g_rsdt || !sig) return NULL;

    /*
     * FIXED (v4.6.0): RPT-§11.3 — validate the RSDT/XSDT itself before
     * computing a entry count from its length; a corrupt length made the
     * walk read arbitrary physical memory.  The count is also clamped.
     */
    uint64_t table_addr = (uint64_t)(uintptr_t)g_rsdt;
    uint32_t table_len  = g_rsdt->length;
    if (!acpi_table_range_ok(table_addr, table_len)) {
        log_printf(LOG_LEVEL_ERR, "acpi: RSDT/XSDT length %u is invalid\n",
                   (unsigned)table_len);
        return NULL;
    }

    int num_entries;
    if (g_use_xsdt) {
        struct acpi_xsdt *xsdt = (struct acpi_xsdt *)g_rsdt;
        num_entries = ((int)table_len - (int)sizeof(struct acpi_sdt_header)) / 8;
        if (num_entries < 0) num_entries = 0;
        if (num_entries > 256) num_entries = 256;
        for (int i = 0; i < num_entries; i++) {
            uint64_t entry = xsdt->entries[i];
            struct acpi_sdt_header *hdr = acpi_table_header(entry);
            if (!hdr) continue;
            if (!acpi_table_range_ok(entry, hdr->length)) continue;
            if (hdr->signature[0] == sig[0] && hdr->signature[1] == sig[1] &&
                hdr->signature[2] == sig[2] && hdr->signature[3] == sig[3]) {
                if (acpi_checksum(hdr, hdr->length)) {
                    return hdr;
                }
            }
        }
    } else {
        struct acpi_rsdt *rsdt = (struct acpi_rsdt *)g_rsdt;
        num_entries = ((int)table_len - (int)sizeof(struct acpi_sdt_header)) / 4;
        if (num_entries < 0) num_entries = 0;
        if (num_entries > 256) num_entries = 256;
        for (int i = 0; i < num_entries; i++) {
            uint32_t entry = rsdt->entries[i];
            struct acpi_sdt_header *hdr = acpi_table_header(entry);
            if (!hdr) continue;
            if (!acpi_table_range_ok(entry, hdr->length)) continue;
            if (hdr->signature[0] == sig[0] && hdr->signature[1] == sig[1] &&
                hdr->signature[2] == sig[2] && hdr->signature[3] == sig[3]) {
                if (acpi_checksum(hdr, hdr->length)) {
                    return hdr;
                }
            }
        }
    }

    return NULL;
}

/* ================================================================
 * acpi_get_rsdp / acpi_get_madt: Accessors for SMP subsystem
 * ACPI (v4.2.6)
 * ================================================================ */
struct rsdp_descriptor *acpi_get_rsdp(void) {
    return g_rsdp;
}

struct acpi_madt *acpi_get_madt(void) {
    return g_madt;
}

/* ================================================================
 * acpi_adopt_rsdp: parse tables from an externally supplied RSDP
 *
 * FIXED (v4.7.6): acpi_init() only scans the legacy EBDA/BIOS areas, which
 * do not exist under UEFI.  GRUB-EFI hands the RSDP over in a Multiboot2
 * ACPI tag, and smp_init() already found it there — but acpi_get_madt()
 * still returned NULL because the ACPI subsystem had never parsed it, so a
 * UEFI boot silently fell back to "1 CPU" even with -smp 4.
 *
 * This entry point adopts that RSDP, loads the root table (XSDT preferred)
 * and caches the MADT.  It is idempotent and leaves acpi_init()'s own
 * discovery path untouched.
 * ================================================================ */
struct acpi_madt *acpi_adopt_rsdp(struct rsdp_descriptor *rsdp) {
    if (!rsdp) return g_madt;
    if (!g_rsdp) g_rsdp = rsdp;
    if (g_madt) return g_madt;

    if (g_rsdp->revision >= 2 && g_rsdp->xsdt_address) {
        uint64_t xsdt_addr = g_rsdp->xsdt_address;
        struct acpi_sdt_header *xsdt_hdr = acpi_table_header(xsdt_addr);
        if (xsdt_hdr && acpi_table_range_ok(xsdt_addr, xsdt_hdr->length) &&
            acpi_checksum(xsdt_hdr, xsdt_hdr->length)) {
            g_rsdt = (struct acpi_sdt_header *)xsdt_hdr;
            g_use_xsdt = 1;
        }
    }
    if (!g_rsdt && g_rsdp->rsdt_address) {
        uint64_t rsdt_addr = g_rsdp->rsdt_address;
        struct acpi_sdt_header *rsdt_hdr = acpi_table_header(rsdt_addr);
        if (rsdt_hdr && acpi_table_range_ok(rsdt_addr, rsdt_hdr->length) &&
            acpi_checksum(rsdt_hdr, rsdt_hdr->length)) {
            g_rsdt = rsdt_hdr;
            g_use_xsdt = 0;
        }
    }
    if (!g_rsdt) {
        log_printf(LOG_LEVEL_WARN, "acpi: adopted RSDP has no usable XSDT/RSDT\n");
        return g_madt;
    }

    struct acpi_sdt_header *madt_hdr = acpi_find_table("APIC");
    if (madt_hdr && madt_hdr->length >= sizeof(struct acpi_madt)) {
        g_madt = (struct acpi_madt *)madt_hdr;
        log_printf(LOG_LEVEL_INFO,
                   "acpi: adopted RSDP, MADT at %p, LAPIC base=0x%x\n",
                   (void *)g_madt, g_madt->lapic_address);
    }

    /*
     * FIXED (v4.7.8): also cache the FADT when the adopted root table exposes
     * one.  Without it the boot banner claimed "MADT + FADT parsed" while
     * g_fadt was still NULL, and S5 shutdown / FADT reset stayed unavailable
     * on a UEFI boot even though the table was right there.
     */
    if (!g_fadt) {
        struct acpi_sdt_header *fadt_hdr = acpi_find_table("FACP");
        if (fadt_hdr && fadt_hdr->length >= sizeof(struct acpi_fadt)) {
            g_fadt = (struct acpi_fadt *)fadt_hdr;
        }
    }
    return g_madt;
}

/* ================================================================
 * acpi_init: Initialize ACPI subsystem
 * ACPI (v4.2.6)
 *
 * 1. Scan for RSDP in EBDA and BIOS areas
 * 2. Parse RSDT or XSDT (prefer XSDT for ACPI 2.0+)
 * 3. Locate and cache MADT (APIC) and FADT (FACP)
 * 4. Parse MADT for CPU topology discovery
 * ================================================================ */
void acpi_init(void) {
    if (g_rsdp) {
        log_printf(LOG_LEVEL_INFO, "acpi: already initialized\n");
        return;
    }

    log_printf(LOG_LEVEL_INFO, "acpi: initializing ACPI subsystem...\n");

    /* Step 1: Find RSDP */
    g_rsdp = acpi_scan_rsdp();
    if (!g_rsdp) {
        log_printf(LOG_LEVEL_INFO,
                   "acpi: no RSDP in the legacy BIOS areas "
                   "(another boot channel may supply one)\n");
        return;
    }

    /*
     * FIXED (v4.5.2): R-02 — log_vprintf() has NO "%.Ns" precision support:
     * "%.6s" was printed literally and, because that specifier consumes no
     * argument, the following %d read the OEM pointer instead of the
     * revision byte.  Observed runtime output was
     *   "acpi: RSDP at 0xf5290, OEM=%.6s, revision=1004185"
     * — a garbled line that also asserted a false hardware fact.  Copy the
     * fixed-width OEM ID into a NUL-terminated buffer instead.
     */
    char oem_id[7];
    for (int i = 0; i < 6; i++) oem_id[i] = g_rsdp->oem_id[i];
    oem_id[6] = '\0';
    log_printf(LOG_LEVEL_INFO, "acpi: RSDP at %p, OEM=%s, revision=%d\n",
               (void *)g_rsdp, oem_id, (int)g_rsdp->revision);

    /* Step 2: Parse RSDT / XSDT */
    if (g_rsdp->revision >= 2 && g_rsdp->xsdt_address) {
        /* Validate extended checksum for ACPI 2.0+ (bounded length). */
        if (g_rsdp->length < 36 || g_rsdp->length > 4096) {
            log_printf(LOG_LEVEL_WARN, "acpi: RSDP length %u is invalid\n",
                       (unsigned)g_rsdp->length);
        } else if (!acpi_checksum(g_rsdp, g_rsdp->length)) {
            log_printf(LOG_LEVEL_WARN, "acpi: RSDP extended checksum failed\n");
        }

        /*
         * FIXED (v4.6.0): RPT-§11.3 — validate the XSDT address range and
         * length before dereferencing/checksumming it.
         */
        uint64_t xsdt_addr = g_rsdp->xsdt_address;
        struct acpi_sdt_header *xsdt_hdr = acpi_table_header(xsdt_addr);
        if (xsdt_hdr && acpi_table_range_ok(xsdt_addr, xsdt_hdr->length) &&
            acpi_checksum(xsdt_hdr, xsdt_hdr->length)) {
            struct acpi_xsdt *xsdt = (struct acpi_xsdt *)(uintptr_t)xsdt_addr;
            g_rsdt = (struct acpi_sdt_header *)xsdt;
            g_use_xsdt = 1;
            int num = ((int)xsdt_hdr->length - (int)sizeof(struct acpi_sdt_header)) / 8;
            if (num < 0) num = 0;
            log_printf(LOG_LEVEL_INFO, "acpi: XSDT at %p, %d entries\n",
                       (void *)xsdt, num);
        } else {
            log_printf(LOG_LEVEL_WARN, "acpi: XSDT checksum failed, falling back to RSDT\n");
        }
    }

    if (!g_rsdt && g_rsdp->rsdt_address) {
        uint64_t rsdt_addr = g_rsdp->rsdt_address;
        struct acpi_sdt_header *rsdt_hdr = acpi_table_header(rsdt_addr);
        if (rsdt_hdr && acpi_table_range_ok(rsdt_addr, rsdt_hdr->length) &&
            acpi_checksum(rsdt_hdr, rsdt_hdr->length)) {
            struct acpi_rsdt *rsdt = (struct acpi_rsdt *)(uintptr_t)rsdt_addr;
            g_rsdt = (struct acpi_sdt_header *)rsdt;
            g_use_xsdt = 0;
            int num = ((int)rsdt_hdr->length - (int)sizeof(struct acpi_sdt_header)) / 4;
            if (num < 0) num = 0;
            log_printf(LOG_LEVEL_INFO, "acpi: RSDT at %p, %d entries\n",
                       (void *)rsdt, num);
        } else {
            log_printf(LOG_LEVEL_ERR, "acpi: RSDT checksum failed\n");
            g_rsdp = NULL;
            return;
        }
    }

    if (!g_rsdt) {
        log_printf(LOG_LEVEL_ERR, "acpi: no valid RSDT or XSDT found\n");
        g_rsdp = NULL;
        return;
    }

    /* Step 3: Locate MADT (APIC) */
    struct acpi_sdt_header *madt_hdr = acpi_find_table("APIC");
    if (madt_hdr) {
        /* FIXED (v4.6.0): RPT-§11.3 — only trust the MADT fields when the
         * declared length actually covers them. */
        if (madt_hdr->length >= sizeof(struct acpi_madt)) {
            g_madt = (struct acpi_madt *)madt_hdr;
            log_printf(LOG_LEVEL_INFO, "acpi: MADT at %p, LAPIC base=0x%x, flags=0x%x\n",
                       (void *)g_madt, g_madt->lapic_address, g_madt->flags);
        } else {
            g_madt = NULL;
            log_printf(LOG_LEVEL_WARN, "acpi: MADT too short (%u bytes)\n",
                       (unsigned)madt_hdr->length);
        }
    } else {
        log_printf(LOG_LEVEL_WARN, "acpi: MADT not found\n");
    }

    /* Step 4: Locate FADT (FACP) */
    struct acpi_sdt_header *fadt_hdr = acpi_find_table("FACP");
    if (fadt_hdr) {
        /*
         * FIXED (v4.6.0): RPT-§11.3 — the FADT length depends on the ACPI
         * revision, so the offset of every field used below must be inside
         * the table before dereferencing it.  pm1a_cnt_blk lives at offset
         * 64 (needs >= 68 bytes), reset_reg/reset_value at 112/124 (need
         * >= 125 bytes).  ACPI 1.0 tables are 116 bytes and have no reset
         * register at all.
         */
        uint32_t fadt_len = fadt_hdr->length;
        g_fadt = (struct acpi_fadt *)fadt_hdr;
        g_fadt_has_pm1_cnt = (fadt_len >= 68) ? 1 : 0;
        g_fadt_has_pm1b   = (fadt_len >= 72) ? 1 : 0;
        g_fadt_has_reset   = (fadt_len >= 125) ? 1 : 0;
        if (g_fadt_has_pm1_cnt) {
            log_printf(LOG_LEVEL_INFO, "acpi: FADT at %p, PM1a_CNT=0x%x, "
                       "PM1b_CNT=0x%x, SCI_INT=%d\n",
                       (void *)g_fadt, g_fadt->pm1a_cnt_blk,
                       (fadt_len >= 72) ? g_fadt->pm1b_cnt_blk : 0,
                       (fadt_len >= 48) ? g_fadt->sci_int : 0);
        } else {
            log_printf(LOG_LEVEL_WARN,
                       "acpi: FADT too short (%u bytes); power management unavailable\n",
                       (unsigned)fadt_len);
        }
    } else {
        log_printf(LOG_LEVEL_WARN, "acpi: FADT not found\n");
    }

    /* Step 5: Parse MADT entries for CPU/IOAPIC discovery */
    if (g_madt) {
        int lapic_count = 0;
        int ioapic_count = 0;
        uint8_t *entry = (uint8_t *)g_madt->entries;
        uint8_t *madt_end = (uint8_t *)g_madt + g_madt->h.length;

        /*
         * FIXED (v4.6.0): RPT-§11.3 — every MADT entry is bounds-checked
         * against the end of the table before its type-specific payload is
         * dereferenced.  A malformed entry length previously let the walk
         * (and the typed casts) read past the table.
         */
        while (entry + sizeof(struct madt_entry_hdr) <= madt_end) {
            struct madt_entry_hdr *hdr = (struct madt_entry_hdr *)entry;
            if (hdr->length < sizeof(struct madt_entry_hdr)) break;
            if (entry + hdr->length > madt_end) {
                log_printf(LOG_LEVEL_WARN,
                           "acpi: MADT entry (type %d, len %d) overruns table\n",
                           (int)hdr->type, (int)hdr->length);
                break;
            }

            switch (hdr->type) {
            case ACPI_MADT_TYPE_LAPIC: {
                if (hdr->length < sizeof(struct madt_lapic_entry)) break;
                struct madt_lapic_entry *lapic = (struct madt_lapic_entry *)entry;
                log_printf(LOG_LEVEL_DEBUG, "acpi: LAPIC proc_id=%d apic_id=%d "
                           "flags=0x%x\n", lapic->acpi_processor_id,
                           lapic->apic_id, lapic->flags);
                if (lapic->flags & 1) lapic_count++;
                break;
            }
            case ACPI_MADT_TYPE_IOAPIC: {
                if (hdr->length < sizeof(struct madt_ioapic_entry)) break;
                struct madt_ioapic_entry *ioapic = (struct madt_ioapic_entry *)entry;
                log_printf(LOG_LEVEL_DEBUG, "acpi: IOAPIC id=%d addr=0x%x "
                           "GSI_base=%d\n", ioapic->ioapic_id,
                           ioapic->ioapic_address,
                           ioapic->global_system_interrupt_base);
                ioapic_count++;
                break;
            }
            case ACPI_MADT_TYPE_ISO: {
                if (hdr->length < sizeof(struct madt_iso_entry)) break;
                struct madt_iso_entry *iso = (struct madt_iso_entry *)entry;
                log_printf(LOG_LEVEL_DEBUG, "acpi: ISO bus=%d src=%d "
                           "GSI=%d flags=0x%x\n", iso->bus, iso->source,
                           iso->global_system_interrupt, iso->flags);
                break;
            }
            case ACPI_MADT_TYPE_NMI:
                log_printf(LOG_LEVEL_DEBUG, "acpi: NMI entry\n");
                break;
            case ACPI_MADT_TYPE_LAPIC_ADDR_OVERRIDE:
                log_printf(LOG_LEVEL_DEBUG, "acpi: LAPIC address override\n");
                break;
            default:
                log_printf(LOG_LEVEL_DEBUG, "acpi: unknown MADT entry type %d\n",
                           hdr->type);
                break;
            }

            entry += hdr->length;
        }

        log_printf(LOG_LEVEL_INFO, "acpi: MADT parsed: %d LAPIC(s), %d IOAPIC(s)\n",
                   lapic_count, ioapic_count);
    }

    log_printf(LOG_LEVEL_INFO, "acpi: ACPI subsystem initialized\n");

    /* FIXED (v4.3.3): HPET-001 — Initialize HPET timer */
    hpet_init();
}

/* ================================================================
 * ACPI_DSDT (v4.2.7) - Simple DSDT/SSDT scan for \_S5 SLP_TYP values
 *
 * The _S5 object is defined in the DSDT (or an SSDT) as an AML
 * NameObj containing a Package with 4 elements.  We do a simple
 * bytecode scan rather than implementing a full AML interpreter.
 *
 * AML bytecode for Name(_S5, Package(0x04){0x00, 0x00, 0x00, 0x00}):
 *   08 5F 53 35 5F  12  07 04  0A ??  0A ??  0A ??  0A ??
 *      "_S5_"        Pkg  len=7  Byte0   Byte1   Byte2   Byte3
 *                      (PkgLen)
 *
 * We look for the NameOp (0x08) followed by the 4-byte name "_S5_"
 * (0x5F,0x53,0x35,0x5F), then parse the PackageOp to extract the
 * first two BytePrefix values (SLP_TYPa and SLP_TYPb).
 * ================================================================ */
int acpi_parse_s5(uint8_t *aml, size_t len, int *slp_typa_out, int *slp_typb_out) {
    if (!aml || len < 12 || !slp_typa_out || !slp_typb_out) return -1;

    *slp_typa_out = 0;
    *slp_typb_out = 0;

    /* Scan for the NameOp (0x08) followed by "_S5_" */
    for (size_t i = 0; i + 7 < len; i++) {
        /* Look for NameOp (0x08) followed by "_S5_" (0x5F,0x53,0x35,0x5F) */
        if (aml[i] == 0x08 &&
            aml[i + 1] == 0x5F && aml[i + 2] == 0x53 &&
            aml[i + 3] == 0x35 && aml[i + 4] == 0x5F) {

            /* Skip past the NameOp and name to the PackageOp */
            size_t pkg_idx = i + 5;
            if (pkg_idx >= len) continue;

            /* Expect PackageOp (0x12) */
            if (aml[pkg_idx] != 0x12) continue;

            pkg_idx++;
            if (pkg_idx >= len) continue;

            /* Parse PkgLength (variable-length encoding) */
            uint32_t pkg_len = 0;
            uint8_t  pkg_len_bytes = 0;
            size_t   pkg_len_start = pkg_idx;  /* FIXED (v4.5.1): WARN-ACPI-PKGLEN — lead-byte index for the body skip below */

            uint8_t lead = aml[pkg_idx];
            if ((lead & 0xC0) == 0x00) {
                /* 1-byte PkgLength: bits 0-5 */
                pkg_len = (lead & 0x3F);
                pkg_len_bytes = 1;
            } else if ((lead & 0xC0) == 0x40) {
                /* 2-byte PkgLength */
                if (pkg_idx + 1 >= len) continue;
                pkg_len = (lead & 0x0F) | ((uint32_t)aml[pkg_idx + 1] << 4);
                pkg_len_bytes = 2;
            } else if ((lead & 0xC0) == 0x80) {
                /* 3-byte PkgLength */
                if (pkg_idx + 2 >= len) continue;
                pkg_len = (lead & 0x0F) | ((uint32_t)aml[pkg_idx + 1] << 4)
                        | ((uint32_t)aml[pkg_idx + 2] << 12);
                pkg_len_bytes = 3;
            } else {
                /* 4-byte PkgLength */
                if (pkg_idx + 3 >= len) continue;
                pkg_len = (lead & 0x0F) | ((uint32_t)aml[pkg_idx + 1] << 4)
                        | ((uint32_t)aml[pkg_idx + 2] << 12)
                        | ((uint32_t)aml[pkg_idx + 3] << 20);
                pkg_len_bytes = 4;
            }

            pkg_idx += pkg_len_bytes;
            if (pkg_idx >= len) continue;

            /* Expect NumElements (Package element count) */
            uint8_t num_elements = aml[pkg_idx];
            pkg_idx++;
            if (pkg_idx >= len) continue;

            /* Extract the first two BytePrefix values */
            int values[4] = {0, 0, 0, 0};
            int val_count = 0;

            for (int e = 0; e < (int)num_elements && pkg_idx < len && val_count < 4; e++) {
                uint8_t op = aml[pkg_idx];
                if (op == 0x0A) {
                    /* BytePrefix */
                    pkg_idx++;
                    if (pkg_idx >= len) break;
                    values[val_count++] = (int)aml[pkg_idx];
                    pkg_idx++;
                } else if (op == 0x00) {
                    /* ZeroOp — value is 0 */
                    values[val_count++] = 0;
                    pkg_idx++;
                } else if (op == 0x01) {
                    /* OneOp — value is 1 */
                    values[val_count++] = 1;
                    pkg_idx++;
                } else if (op == 0x0B) {
                    /* WordPrefix */
                    pkg_idx++;
                    if (pkg_idx + 1 >= len) break;
                    values[val_count++] = (int)aml[pkg_idx] | ((int)aml[pkg_idx + 1] << 8);
                    pkg_idx += 2;
                } else if (op == 0x0C) {
                    /* DWordPrefix */
                    pkg_idx++;
                    if (pkg_idx + 3 >= len) break;
                    values[val_count++] = (int)aml[pkg_idx]
                                       | ((int)aml[pkg_idx + 1] << 8)
                                       | ((int)aml[pkg_idx + 2] << 16)
                                       | ((int)aml[pkg_idx + 3] << 24);
                    pkg_idx += 4;
                } else {
                    /* Unknown opcode, skip this element (best effort) */
                    pkg_idx++;
                }
            }

            if (val_count >= 2) {
                *slp_typa_out = values[0];
                *slp_typb_out = values[1];
                log_printf(LOG_LEVEL_INFO, "acpi: _S5 found in AML — SLP_TYPa=%d, SLP_TYPb=%d\n",
                           values[0], values[1]);
                return 0;
            }

            /* FIXED (v4.5.1): WARN-ACPI-PKGLEN — pkg_len was parsed but
             * never used (set-but-not-used warning).  Use it for its
             * actual purpose: skip the whole package body so its
             * contents are not re-scanned as AML opcodes.  Per the ACPI
             * spec the PkgLength counts from the lead byte, so
             * pkg_len_start + pkg_len lands just past the package. */
            if (pkg_len > 0) {
                size_t after_pkg = pkg_len_start + pkg_len;
                if (after_pkg >= len) break;
                i = after_pkg - 1;  /* outer loop increments i */
            }
        }
    }

    return -1;
}

/* ================================================================
 * ACPI_SLP_TYP_CONFIG: Default SLP_TYP value for S5 shutdown.
 * FIXED (v4.2.7): BUG-ACPI-SLP-TYP — previously hardcoded to 7.
 * The correct value should be parsed from the \_S5 object in the
 * DSDT, but implementing full AML parsing is complex.  Instead,
 * we provide a configurable default and fallback mechanism that
 * tries common SLP_TYP values (5, 7) sequentially.
 *
 * Change this value if your hardware requires a different SLP_TYP.
 * Common values: 5 (some Intel chipsets), 7 (most common).
 * ================================================================ */
#ifndef ACPI_SLP_TYP_CONFIG
#define ACPI_SLP_TYP_CONFIG  7
#endif

/* ================================================================
 * acpi_shutdown: Perform ACPI system shutdown (S5 state)
 * ACPI (v4.2.6)
 *
 * Writes SLP_TYPa | SLP_EN to the PM1a_CNT register.
 * SLP_TYPa should be read from the \_S5 object in the DSDT, but
 * since full DSDT AML parsing is complex, we try a set of common
 * SLP_TYP values (5, 7) starting with the configured default.
 *
 * The PM1a_CNT register is an I/O port. Bits:
 *   [12:10] SLP_TYP (3 bits) — sleep type
 *   [13]    SLP_EN        — sleep enable (must be set)
 *
 * Returns: -1 if FADT not available; does not return on success.
 * ================================================================ */
/*
 * acpi_enable_mode — hand the chipset over to ACPI mode.
 *
 * On legacy BIOS boots the firmware does not always leave ACPI enabled
 * (PM1_CNT.SCI_EN == 0).  The ACPI spec's enable sequence is: write
 * FADT.ACPI_ENABLE to FADT.SMI_CMD, then poll SCI_EN until it reads 1.
 * Without this step SLP_EN is ignored by the hardware (and by QEMU).
 *
 * Returns 1 when SCI_EN is observed, 0 otherwise.  Harmless when the
 * platform is already in ACPI mode.
 */
static int acpi_enable_mode(void) {
    if (!g_fadt) return 0;
    uint16_t pm1a_cnt = (uint16_t)g_fadt->pm1a_cnt_blk;
    if (pm1a_cnt == 0) return 0;
    if (inw(pm1a_cnt) & ACPI_PM1_SCI_EN) return 1;
    if (g_fadt->smi_cmd == 0 || g_fadt->acpi_enable == 0) return 0;

    outb((uint16_t)g_fadt->smi_cmd, g_fadt->acpi_enable);
    for (uint32_t i = 0; i < 1000000u; i++) {
        if (inw(pm1a_cnt) & ACPI_PM1_SCI_EN) {
            return 1;
        }
        asm volatile ("" ::: "memory");
    }
    return 0;
}

int acpi_shutdown(void) {
    /*
     * FIXED (v4.7.9): when the EFI loader handed UEFI Runtime Services over,
     * the firmware's own ResetSystem(EFI_RESET_SHUTDOWN) is the authoritative
     * way to power the machine off.  It knows the platform's power/sleep
     * registers, works even when nothing in this file could parse a usable
     * FADT/PM1a_CNT, and covers boards whose S5 path is not the PC-compatible
     * one.  The call only returns when the firmware rejects the request, so
     * reaching the ACPI S5 code below means the fallback is still needed.
     */
    if (efi_runtime_available()) {
        efi_runtime_reset_system(EFI_RESET_SHUTDOWN);
        log_printf(LOG_LEVEL_WARN,
                   "acpi: firmware shutdown did not take effect; "
                   "falling back to ACPI S5\n");
    }

    if (!g_fadt) {
        log_printf(LOG_LEVEL_ERR, "acpi: shutdown failed - no FADT\n");
        return -1;
    }
    /* FIXED (v4.6.0): RPT-§11.3 — PM1a_CNT is only valid when the FADT is
     * long enough to contain it. */
    if (!g_fadt_has_pm1_cnt) {
        log_printf(LOG_LEVEL_ERR,
                   "acpi: shutdown failed - FADT does not provide PM1a_CNT\n");
        return -1;
    }

    uint16_t pm1a_cnt = (uint16_t)g_fadt->pm1a_cnt_blk;
    if (pm1a_cnt == 0) {
        log_printf(LOG_LEVEL_ERR, "acpi: shutdown failed - PM1a_CNT is 0\n");
        return -1;
    }

    uint16_t pm1b_cnt = g_fadt_has_pm1b ? (uint16_t)g_fadt->pm1b_cnt_blk : 0;

    log_printf(LOG_LEVEL_INFO, "acpi: shutting down via PM1a_CNT (port 0x%x)\n",
               pm1a_cnt);

    /*
     * FIXED (v4.7.11): enter ACPI mode once before touching PM1_CNT.
     *
     * A legacy BIOS boot can leave the chipset in "legacy" mode
     * (PM1_CNT.SCI_EN == 0).  The ACPI spec's enable sequence is: write
     * FADT.ACPI_ENABLE to FADT.SMI_CMD, then poll SCI_EN.  This is a
     * no-op on a platform that is already in ACPI mode.
     */
    if ((inw(pm1a_cnt) & ACPI_PM1_SCI_EN) == 0) {
        log_printf(LOG_LEVEL_INFO,
                   "acpi: legacy mode (SCI_EN=0); requesting ACPI mode via SMI_CMD 0x%x\n",
                   (unsigned)g_fadt->smi_cmd);
        (void)acpi_enable_mode();
    }

    /*
     * FIXED (v4.7.11): probe SLP_TYP 5, 7 and 0.
     *
     * 5 is the usual S5 value on real chipsets and 7 appears on some
     * Intel/VIA parts, but QEMU's PIIX4 uses **0** for \_S5 — the previous
     * list (only 5 and 7) meant "poweroff" never worked on the BIOS/QEMU
     * path, which stayed invisible until v4.7.11 gave the shutdown path a
     * reachable shell command.  Measured: writing 0x3400 (SLP_TYP=5) leaves
     * the machine running, 0x2000 (SLP_TYP=0) powers it off.
     *
     * Reading \_S5 out of the DSDT would be the spec-pure way, but that
     * needs an AML interpreter; probing the three known values is what
     * firmware-agnostic boot loaders do instead.
     */
    static const int slp_typa_values[] = { 5, 7, 0 };
    for (unsigned i = 0; i < sizeof(slp_typa_values) / sizeof(slp_typa_values[0]); i++) {
        int slp_typa = slp_typa_values[i];
        uint16_t slp_val = ACPI_PM1_SLP_EN |
                           (uint16_t)(slp_typa << ACPI_PM1_SLP_TYP_SHIFT);

        log_printf(LOG_LEVEL_INFO,
                   "acpi: trying SLP_TYP=%d (SLP_EN=0x%04x, PM1a_CNT=0x%x)\n",
                   slp_typa, slp_val, pm1a_cnt);

        outw(pm1a_cnt, slp_val);
        if (pm1b_cnt != 0) {
            outw(pm1b_cnt, slp_val);
        }

        /* Give the platform time to drop power; a successful write never
         * returns to this loop. */
        for (volatile int d = 0; d < 2000000; d++) {
            asm volatile ("" ::: "memory");
        }
    }

    /* Should never reach here */
    log_printf(LOG_LEVEL_ERR, "acpi: shutdown failed — hardware did not respond\n");
    return -1;
}

/* ================================================================
 * write_io_addr: Write a value to an address described by GAS
 * ACPI (v4.2.6)
 *
 * Supports System I/O and System Memory address spaces.
 * ================================================================ */
static void acpi_write_gas(const uint8_t *gas, uint8_t value) {
    struct acpi_gas *g = (struct acpi_gas *)gas;

    if (g->address_space_id == 1) {
        /* System I/O */
        uint16_t port = (uint16_t)(g->address & 0xFFFF);
        if (port) {
            outb(port, value);
        }
    } else if (g->address_space_id == 0) {
        /* System Memory */
        uint64_t addr = g->address;
        if (addr && addr < KERNEL_PHYS_MAX) {
            volatile uint8_t *ptr = (volatile uint8_t *)(uintptr_t)addr;
            *ptr = value;
        }
    }
}

/* ================================================================
 * acpi_reboot: Perform ACPI system reset
 * ACPI (v4.2.6)
 *
 * 1. Try ACPI RESET_REG (from FADT) — write reset_value to reset_reg
 * 2. Fallback: keyboard controller reset (write 0xFE to port 0x64)
 * 3. Last resort: triple fault (load null IDT and trigger interrupt)
 * ================================================================ */
void acpi_reboot(void) {
    log_printf(LOG_LEVEL_INFO, "acpi: rebooting...\n");

    /*
     * FIXED (v4.7.9): use the firmware's ResetSystem(EFI_RESET_COLD) when
     * UEFI Runtime Services were handed over; it resets through the platform
     * reset descriptor the firmware itself owns.  Only if the firmware
     * rejects it (the call returns) do the ACPI RESET_REG / keyboard
     * controller / triple-fault fallbacks below run.
     */
    if (efi_runtime_available()) {
        efi_runtime_reset_system(EFI_RESET_COLD);
        log_printf(LOG_LEVEL_WARN,
                   "acpi: firmware reset returned; using ACPI/legacy reset "
                   "methods\n");
    }

    /* Method 1: ACPI reset via RESET_REG.
     * FIXED (v4.6.0): RPT-§11.3 — RESET_REG/reset_value only exist in
     * FADTs of ACPI 2.0+ length; reading them from a short table reads
     * past its end. */
    if (g_fadt && g_fadt_has_reset) {
        uint8_t reset_val = g_fadt->reset_value;
        struct acpi_gas *reset_gas = (struct acpi_gas *)g_fadt->reset_reg;

        if (reset_gas->address_space_id != 0 || reset_gas->address != 0) {
            log_printf(LOG_LEVEL_INFO, "acpi: reset via RESET_REG (addr=0x%llx, "
                       "val=0x%x, space=%d)\n",
                       (unsigned long long)reset_gas->address,
                       reset_val, reset_gas->address_space_id);

            acpi_write_gas(g_fadt->reset_reg, reset_val);

            /* Short delay for reset to take effect */
            for (volatile int i = 0; i < 100000; i++) {
                asm volatile ("" ::: "memory");
            }
        }
    }

    /* Method 2: Keyboard controller reset (write 0xFE to port 0x64) */
    log_printf(LOG_LEVEL_INFO, "acpi: keyboard controller reset fallback\n");

    /*
     * Wait for keyboard controller input buffer to be empty.
     * Read port 0x64, test bit 1 (input buffer full).
     * Timeout after ~1 second to avoid infinite loop.
     */
    int timeout = 100000;
    while (timeout > 0) {
        uint8_t status = inb(0x64);
        if ((status & 0x02) == 0) break;
        timeout--;
        asm volatile ("pause" ::: "memory");
    }

    if (timeout > 0) {
        outb(0x64, 0xFE);  /* system reset pulse */
    }

    /* Short delay for reset */
    for (volatile int i = 0; i < 100000; i++) {
        asm volatile ("" ::: "memory");
    }

    /* Method 3: Triple fault (last resort) */
    /* FIXED (v4.2.7): BUG-ACPI-TRIPLE-FAULT — disable interrupts before
     * loading a null IDT to ensure a triple fault instead of a double
     * fault.  Without cli, an interrupt could fire between lidt and int3,
     * causing a double fault instead of the intended triple fault. */
    log_printf(LOG_LEVEL_ERR, "acpi: reset failed, triggering triple fault\n");

    asm volatile("cli");

    /* Load a null IDT descriptor and trigger an interrupt */
    struct {
        uint16_t limit;
        uint64_t base;
    } __attribute__((packed)) null_idtr = { 0, 0 };

    asm volatile (
        "lidt %0\n"
        "int3\n"
        :
        : "m"(null_idtr)
        : "memory"
    );
}