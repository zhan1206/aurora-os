/*
 * arch/aarch64/arch_init.c - AArch64 early initialization
 *
 * Sets up TTBR0/TTBR1, enables the MMU, and initializes the GICv2 CPU
 * interface.
 *
 * MULTIARCH (v4.2.6)
 *
 * Bootstrap-only port: memory management, scheduling, and filesystem
 * initialization are NOT implemented for this architecture.  Only x86_64
 * is fully functional; kmain() in kernel/arch_entry.c halts with an honest
 * "bootstrap skeleton" banner.  Do not describe this port as runnable
 * (see .review/FIX-boot-arch.md and LIMITATIONS.md).
 *
 * FIXED (v4.6.0): RPT-§13.1 — three independent defects in the previous
 * version, all of which made the port die the instant the MMU came on:
 *   1. The L0 entry was indexed with (VA >> 30) & 0x1FF, i.e. a LEVEL-1
 *      index into the LEVEL-0 table, and 2MiB block descriptors were then
 *      written into what the CPU walks as a level-1 table.  For
 *      0x40000000 that index is 512 & 0x1FF == 0, so the kernel's own code
 *      was mapped at 0x0..0x3FFFFFFF instead of 0x40000000: the very next
 *      instruction fetch after SCTLR.M=1 faulted.
 *      The table is now built the way the architecture defines it:
 *        L0[0]  -> L1 table
 *        L1[0]  = 1GiB block, device memory   (0x00000000..0x3FFFFFFF)
 *        L1[1]  = 1GiB block, normal WB memory (0x40000000..0x7FFFFFFF)
 *   2. The GIC (0x08000000) was accessed after the MMU was enabled but was
 *      not inside any mapped block.  It is inside the low 1GiB device
 *      block now (as is the PL011 UART at 0x09000000), so the GIC setup
 *      below is reachable with the MMU on.
 *   3. Descriptor attributes were encoded wrongly: the MAIR index field
 *      [4:2] was fed the raw 0xFF byte (`MAIR_NORMAL_WB << 2` set bits
 *      [9:2], corrupting SH/AP and selecting AttrIndx 0x3F), and
 *      DESC_ATTR_AP_RW (bit 7 = AP[2]) actually means read-only.
 *      Normal memory now uses DESC_ATTR_IDX(4) (MAIR byte 4 = 0xFF, WB)
 *      with AP[2:1]=00 (EL1 RW), AF, inner-shareable and UXN; device
 *      memory uses DESC_ATTR_IDX(0) (MAIR byte 0 = 0x00, Device-nGnRnE)
 *      with PXN|UXN.
 *
 * TCR_EL1 uses 48-bit VA, 4KiB granules, WB cacheable walks; TTBR1 walks
 * are disabled (EPD1) because this skeleton has no high-half mapping and
 * a stale TTBR1 table would silently alias low memory into the top half.
 */
#include <stdint.h>
#include "pagetable.h"
#include "gic.h"

/* FIXED (v4.3.7): BUG-07 — Guard with arch-specific ifdef */
#ifdef __aarch64__

/* Identity-map 1 GiB starting at 0x40000000 plus the low 1 GiB of MMIO */
#define IDMAP_START   0x40000000ULL
#define IDMAP_SIZE    0x40000000ULL  /* 1 GiB */
#define BLOCK_SIZE    0x200000ULL    /* 2 MiB (unused; kept for reference) */
#define BLOCK_1G      0x40000000ULL  /* level-1 block size */

/* Page table root (Level 0: 512 entries, 4 KiB each) + level 1 table */
static uint64_t __attribute__((aligned(4096))) tt_l0[512];
static uint64_t __attribute__((aligned(4096))) tt_l1[512];

void arch_early_init(void)
{
    uint64_t tcr;

    /* Clear page tables */
    for (int i = 0; i < 512; i++) {
        tt_l0[i] = 0;
        tt_l1[i] = 0;
    }

    /*
     * Level 0 entry 0 covers VA 0..512GiB -> level 1 table.
     * Level 1 entry n covers VA n*1GiB .. (n+1)*1GiB (1GiB block).
     */
    uint64_t l0_idx = (IDMAP_START >> 39) & 0x1FF;   /* = 0 */
    uint64_t l1_idx = (IDMAP_START >> 30) & 0x1FF;   /* = 1 */

    tt_l0[l0_idx] = (uint64_t)(uintptr_t)tt_l1 | DESC_TABLE;

    /* Low 1GiB: Device-nGnRnE, read/write at EL1, never executable.
     * Covers the GIC (0x08000000) and the UART (0x09000000). */
    tt_l1[0] = 0x00000000ULL
             | DESC_BLOCK
             | DESC_ATTR_AF
             | DESC_ATTR_SH_INNER
             | DESC_ATTR_IDX(0)          /* MAIR byte 0 = Device-nGnRnE */
             | DESC_ATTR_AP_EL1_RW
             | DESC_ATTR_PXN
             | DESC_ATTR_UXN;

    /* 0x40000000..0x7FFFFFFF: Normal WB memory, EL1 read/write/execute,
     * user never executes it.  The kernel image itself lives here. */
    tt_l1[l1_idx] = (IDMAP_START & ~(BLOCK_1G - 1))
                  | DESC_BLOCK
                  | DESC_ATTR_AF
                  | DESC_ATTR_SH_INNER
                  | DESC_ATTR_IDX(4)     /* MAIR byte 4 = 0xFF, Normal WB */
                  | DESC_ATTR_AP_EL1_RW
                  | DESC_ATTR_UXN;

    /* Level 1 entry [2] (0x80000000..0xBFFFFFFF) intentionally invalid:
     * unmapped so a wild access faults instead of aliasing something. */

    /* Set up MAIR_EL1 */
    write_mair_el1(MAIR_DEFAULT);

    /* Set up TCR_EL1: 48-bit VA, 4KiB granules, WB walks, TTBR1 disabled */
    tcr = TCR_DEFAULT | TCR_EPD1;
    write_tcr_el1(tcr);

    /* Set TTBR0_EL1 to the root page table.  TTBR1 stays 0 and its walks
     * are disabled by TCR_EL1.EPD1. */
    write_ttbr0_el1((uint64_t)(uintptr_t)tt_l0);

    /* Flush TLB */
    tlbi_vmalle1();

    /* Enable MMU, caches */
    {
        uint64_t sctlr;
        asm volatile ("mrs %0, sctlr_el1" : "=r"(sctlr));
        sctlr |= SCTLR_M | SCTLR_C | SCTLR_I;
        asm volatile ("msr sctlr_el1, %0" : : "r"(sctlr) : "memory");
        asm volatile ("isb" ::: "memory");
    }

    /* Initialize the GICv2 CPU interface.  Both ranges are inside the low
     * 1GiB device block installed above (QEMU virt defaults). */
    {
        uintptr_t gicd_base = 0x08000000ULL;
        uintptr_t gicc_base = 0x08010000ULL;

        /* Disable and enable GIC distributor */
        gicd_write(gicd_base, GICD_CTLR, 0);
        gicd_write(gicd_base, GICD_CTLR, GICD_CTLR_ENABLE);

        /* Enable GIC CPU interface */
        gicc_write(gicc_base, GICC_PMR, 0xFF);  /* Allow all priorities */
        gicc_write(gicc_base, GICC_CTLR, GICC_CTLR_ENABLE);
    }
}

void arch_setup_mmu(void)
{
    /* Already done in arch_early_init() */
}

uint64_t arch_page_table_create(void)
{
    return 0; /* Bootstrap-only port: no page-table allocator yet. */
}

int arch_page_table_map(uint64_t root_phys, uint64_t vaddr, uint64_t paddr,
                         uint64_t size, uint64_t flags)
{
    (void)root_phys; (void)vaddr; (void)paddr; (void)size; (void)flags;
    return -1; /* Bootstrap-only port: runtime mapping API not implemented. */
}

void arch_page_table_unmap(uint64_t root_phys, uint64_t vaddr, uint64_t size)
{
    (void)root_phys; (void)vaddr; (void)size;
}

#endif /* __aarch64__ */
