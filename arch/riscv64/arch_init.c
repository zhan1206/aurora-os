/*
 * arch/riscv64/arch_init.c - RISC-V 64-bit early initialization
 *
 * Sets up an Sv39 identity map (1 GiB at 0x80000000) and enables the MMU.
 * The SBI console needs no setup (ecall).
 *
 * Bootstrap-only port: memory management, scheduling and filesystem
 * initialization are NOT implemented for this architecture.  Only x86_64 is
 * fully functional; see kernel/arch_entry.c for the honest status banner.
 *
 * FIXED (v4.6.0): RPT-§13.1 — this file used to contain an x86
 * instruction sequence (`cli; hlt` inline asm inside arch_init(), which is
 * not even declared anywhere and could never be reached) and referenced
 * ARCH_NAME without including the header that defines it.  The x86 asm is
 * gone (arch_halt() is the architecture-correct halt), ARCH_NAME now comes
 * from kernel/include/arch.h, and the halt loop is honest about the port
 * being a skeleton.
 */
#include <stdint.h>
#include "arch.h"
#include "log.h"
#include "sbi.h"
#include "pagetable.h"

/* FIXED (v4.3.7): BUG-07 — Guard with arch-specific ifdef */
#ifdef __riscv

/* Identity-map 1 GiB starting at 0x80000000 using 2 MiB megapages */
#define IDMAP_START   0x80000000ULL
#define IDMAP_SIZE    0x40000000ULL  /* 1 GiB */
#define MEGAPAGE_SIZE 0x200000ULL    /* 2 MiB */

/* Page table root (Sv39: 4 KiB, 512 entries per level) */
static uint64_t __attribute__((aligned(4096))) sv39_root[512];
static uint64_t __attribute__((aligned(4096))) sv39_l1[512];

void arch_early_init(void)
{
    uint64_t satp_val;

    /* Clear page tables */
    for (int i = 0; i < 512; i++) {
        sv39_root[i] = 0;
        sv39_l1[i] = 0;
    }

    /* Build identity mapping: 2 MiB megapages covering 0x80000000..0xC0000000 */
    uint64_t vpn2 = (IDMAP_START >> 30) & 0x1FF;
    uint64_t paddr = IDMAP_START;
    uint64_t l1_phys = (uint64_t)(uintptr_t)sv39_l1;

    sv39_root[vpn2] = ((l1_phys >> 12) << 10) | PTE_V;

    for (uint64_t off = 0; off < IDMAP_SIZE; off += MEGAPAGE_SIZE) {
        uint64_t vpn1 = ((IDMAP_START + off) >> 21) & 0x1FF;
        sv39_l1[vpn1] = ((paddr + off) >> 12 << 10) | PTE_V | PTE_R | PTE_W | PTE_X;
    }

    /* Set up SATP: Sv39 mode, ASID 0, root page table */
    satp_val = MAKE_SATP(((uint64_t)(uintptr_t)sv39_root) >> 12, 0, SATP_MODE_SV39);
    satp_write(satp_val);

    /* Flush TLB */
    sfence_vma();

    /* SBI console is available via ecall — no additional setup needed */
}

void arch_setup_mmu(void)
{
    /* Identity mapping was built in arch_early_init(); nothing further
     * for the bootstrap-only port. */
}

uint64_t arch_page_table_create(void)
{
    /* Bootstrap-only port: no physical allocator yet; the interface
     * conforms but returns 0 (documented honest degradation). */
    (void)sv39_root;
    return 0;
}

int arch_page_table_map(uint64_t root_phys, uint64_t vaddr, uint64_t paddr,
                         uint64_t size, uint64_t flags)
{
    /* Bootstrap-only port: runtime mapping API not implemented. */
    (void)root_phys; (void)vaddr; (void)paddr; (void)size; (void)flags;
    return -1;
}

void arch_page_table_unmap(uint64_t root_phys, uint64_t vaddr, uint64_t size)
{
    /* Bootstrap-only port: runtime unmapping API not implemented. */
    (void)root_phys; (void)vaddr; (void)size;
}

/* ARCH-001 (v4.3.4): bootstrap-only port.  For non-x86_64
 * architectures kmain halts immediately by design — the full port
 * (MMU/interrupt/driver stack) is not implemented.  This is an honest,
 * loud degradation, not a hidden one: the build reports per-file
 * failures (P3-24) and the runtime halts with this message.
 * See docs/self_development_audit.md §6.4 and LIMITATIONS.md.
 *
 * FIXED (v4.6.0): RPT-§13.1 — the previous body ended in x86 inline asm
 * (`cli; hlt`), which is not even valid RISC-V.  It now halts through
 * arch_halt() (wfi) and logs the real status. */
void arch_init(void) {
    log_printf(LOG_LEVEL_INFO, "arch: %s bootstrap-only port - halting\n", ARCH_NAME);
    log_printf(LOG_LEVEL_INFO, "arch: full port requires scheduler/timer/driver stack\n");
    for (;;) {
        arch_halt();
    }
}

#endif /* __riscv */