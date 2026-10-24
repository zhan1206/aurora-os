/*
 * arch/loongarch64/arch_init.c - LoongArch 64-bit early initialization
 *
 * Sets up CRMD/ECFG and invalidates the TLB.  Paging is NOT enabled: there
 * is no page-table walker for this architecture yet, and enabling PG while
 * DA is set is architecturally meaningless.
 *
 * MULTIARCH (v4.2.6)
 *
 * Bootstrap-only port: memory management, scheduling, and filesystem
 * initialization are NOT implemented for this architecture.  Only x86_64 is
 * fully functional (see kernel/arch_entry.c for the honest status banner).
 *
 * FIXED (v4.6.0): RPT-§13.1 — three issues fixed here:
 *   1. The old code enabled CRMD.IE (interrupts) before any exception
 *      handler / EENTRY was installed.  On LoongArch an interrupt taken
 *      with EENTRY == 0 vectors through address 0 and the machine dies.
 *      Interrupts stay disabled until a handler table exists.
 *   2. CRMD was written as "read, OR bits, write", which is fine, but the
 *      DA/PG combination was contradictory (DA=1 means direct address
 *      translation, PG=1 means paged).  arch_setup_mmu() no longer flips
 *      PG without page tables; it documents that paging is unavailable.
 *   3. ECFG setup keeps the local interrupt enables clear (they cannot be
 *      serviced yet) instead of enabling IPI/timer lines into a void.
 *
 * FIXED (v4.5.2): N-03 - the header comment used to be terminated twice,
 * which is a hard syntax error.  Exactly one closing sequence is present.
 */
#include <stdint.h>
#include "csr.h"

/* FIXED (v4.3.7): BUG-07 — Guard with arch-specific ifdef */
#ifdef __loongarch__

void arch_early_init(void)
{
    uint64_t crmd;

    /* Read current CRMD and make sure we stay in direct-address mode
     * (DA=1, PG=0) with interrupts still disabled (IE=0). */
    crmd = csr_read(CSR_CRMD);
    crmd |= CRMD_DA;
    crmd &= ~CRMD_PG;
    crmd &= ~CRMD_IE;          /* no exception handler installed yet */
    csr_write(CSR_CRMD, crmd);

    /* Invalidate all TLB entries */
    tlb_inv_all();

    /* Set up basic exception configuration: keep every local interrupt
     * line disabled (there is no handler to service them). */
    {
        uint64_t ecfg = csr_read(CSR_ECFG);
        ecfg &= ~ECFG_LIE_MASK;
        csr_write(CSR_ECFG, ecfg);
    }
}

void arch_setup_mmu(void)
{
    /*
     * Paging is not implemented for this port: there is no page-table
     * builder, no TLB refill handler and no mapped address space.  Setting
     * CRMD.PG here without them would fault on the next instruction fetch,
     * so this function deliberately does nothing and the port keeps running
     * in direct-address mode.
     */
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

#endif /* __loongarch__ */
