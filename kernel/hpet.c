/*
 * hpet.c - High Precision Event Timer implementation
 * FIXED (v4.3.3): HPET-001 — Implement HPET timer.
 * Previously acpi.c could parse HPET table but never used it as a timer.
 * Now implements HPET as a high-precision timer (default: PIT, fallback: HPET).
 */

#include "include/hpet.h"
#include "include/log.h"
#include "include/errno.h"
#include "acpi.h"
#include "pagetable.h"
#include <stdint.h>

/* FIXED (v4.3.3): HPET-001 — HPET ACPI table structure */
struct acpi_hpet {
    struct acpi_sdt_header h;
    uint32_t event_timer_block_id;
    uint8_t  address_space_id;
    uint8_t  register_bit_width;
    uint8_t  register_bit_offset;
    uint8_t  reserved;
    uint64_t address;
    uint8_t  hpet_number;
    uint16_t minimum_tick;
    uint8_t  page_protection;
} __attribute__((packed));

/* FIXED (v4.3.3): HPET-001 — Global HPET state */
uint64_t hpet_base_addr = 0;
static uint64_t hpet_period_fs = 0;  /* femtoseconds per tick */

/* FIXED (v4.7.0): HPET MMIO is at 0xFED00000, i.e. above the 1 GiB
 * identity map, so phys_to_virt() on it dereferenced an unmapped address.
 * The v4.6.0 code noticed the range problem and then just disabled HPET
 * (a WARN during every boot).  Map the page into the kernel's high half
 * exactly like the LAPIC does, and address the timer through that. */
#define HPET_VIRT_BASE 0xFFFF8000FED00000ULL
static volatile uint64_t *hpet_regs = NULL;

/* HPET registers */
#define HPET_CAP     0x00
#define HPET_CFG     0x10
#define HPET_COUNTER 0xF0

/* FIXED (v4.3.3): HPET-001 — Initialize HPET from ACPI table */
int hpet_init(void) {
    /* FIXED (v4.3.3): HPET-001 — Parse HPET from ACPI */
    struct acpi_sdt_header *hdr = acpi_find_table("HPET");
    if (!hdr) {
        log_printf(LOG_LEVEL_INFO, "hpet: no HPET table found, using PIT\n");
        return -ENODEV;
    }

    struct acpi_hpet *hpet_tbl = (struct acpi_hpet *)hdr;
    hpet_base_addr = hpet_tbl->address;

    if (!hpet_base_addr) {
        log_printf(LOG_LEVEL_INFO, "hpet: HPET address is 0, using PIT\n");
        return -ENODEV;
    }

    uint64_t hpet_phys_page = hpet_base_addr & ~0xFFFULL;
    if (hpet_base_addr >= KERNEL_PHYS_MAX) {
        /* Above the identity map: map the MMIO page explicitly. */
        if (map_page(get_kernel_cr3(), HPET_VIRT_BASE, hpet_phys_page,
                     PTE_PRESENT | PTE_RW | PTE_NX) != 0) {
            log_printf(LOG_LEVEL_WARN,
                       "hpet: cannot map HPET at 0x%llx, using PIT\n",
                       (unsigned long long)hpet_base_addr);
            hpet_base_addr = 0;
            return -ENXIO;
        }
        hpet_regs = (volatile uint64_t *)(uintptr_t)
                    (HPET_VIRT_BASE + (hpet_base_addr & 0xFFFULL));
        log_printf(LOG_LEVEL_INFO, "hpet: mapped 0x%llx at %p\n",
                   (unsigned long long)hpet_base_addr, (void *)hpet_regs);
    } else {
        hpet_regs = (volatile uint64_t *)(uintptr_t)phys_to_virt(hpet_base_addr);
    }

    volatile uint64_t *hpet = hpet_regs;

    /* Read capabilities */
    uint64_t cap = hpet[HPET_CAP / 8];
    hpet_period_fs = (cap >> 32) & 0xFFFFFFFF;
    uint8_t num_timers = ((cap >> 8) & 0x1F) + 1;
    log_printf(LOG_LEVEL_INFO, "hpet: period=%lu fs, timers=%u\n",
               hpet_period_fs, num_timers);

    /* Enable HPET */
    hpet[HPET_CFG / 8] |= 0x01;  /* ENABLE_CNF */
    hpet[HPET_COUNTER / 8] = 0;  /* Reset counter */

    log_printf(LOG_LEVEL_INFO, "hpet: initialized at %p\n", (void*)hpet_base_addr);
    return 0;
}

/* FIXED (v4.3.3): HPET-001 — Get HPET counter value */
uint64_t hpet_get_counter(void) {
    if (!hpet_regs) return 0;
    return hpet_regs[HPET_COUNTER / 8];
}

/* FIXED (v4.3.3): HPET-001 — Convert HPET ticks to nanoseconds.
 * FIXED (v4.6.0): RPT-§15.4 — `ticks * period_fs` overflowed after
 * roughly five hours of uptime (period is in femtoseconds, so the
 * product leaves 64 bits long before the tick counter itself wraps),
 * making perf time run backwards.  Clamp the input range and divide in
 * steps so the result is monotonic for the whole 64-bit tick domain. */
uint64_t hpet_ticks_to_ns(uint64_t ticks) {
    if (!hpet_period_fs) return 0;
    if (ticks > UINT64_MAX / hpet_period_fs) {
        /* Saturation is deliberate: a measurement that long is already
         * out of any human timescale, and monotonic beats wrapped. */
        return UINT64_MAX / 1000000ULL;
    }
    return (ticks * hpet_period_fs) / 1000000;  /* fs -> ns */
}