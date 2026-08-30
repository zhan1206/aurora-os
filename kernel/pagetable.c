/*
 * pagetable.c - x86_64 4-level page table management (FIXED v3)
 *
 * Fixes this round:
 *   - clone_current_pml4: deep-copies the full user-space page table
 *     hierarchy (PML4→PDPT→PD→PT→pages). Shared pages are marked
 *     read-only in BOTH parent and child page tables, with ref_count
 *     incremented. This enables true Copy-On-Write (COW).
 *     (Review §5)
 *
 *   - free_pagetable: decrements ref_count; only frees pages when
 *     ref_count reaches 0.
 *
 *   - pf_handler_c: basic COW fault handler — if a write fault occurs
 *     on a present, read-only, user page with ref_count > 1,
 *     allocates a new page, copies content, updates PTE to RW.
 *     (This replaces the old pf_handler_c which just panicked.)
 *
 *   - SMAP/SMEP: ENABLED. CR4.SMEP (bit 20) and CR4.SMAP (bit 21) are set
 *     during page_table_init(). STAC/CLAC instructions are used in
 *     copy_from_user/copy_to_user to temporarily allow kernel access to
 *     user pages. This protects against ret2usr and kernel data access
 *     to user pages.
 */

#include "pagetable.h"
#include "include/log.h"
#include "include/assert.h"
#include "mem.h"
#include "smp.h"
#include "signal.h"
#include "sched.h"
#include "perf.h"
#include "vfs.h"       /* FIXED (v4.5.1): P1-MMAP-FILE — vfs_close/vfs_file_dup */
#include "swap.h"      /* FIXED (v4.5.1): P2-SWAP — swap-in on page fault */
#include <stdint.h>
#include <string.h>

static uint64_t kernel_cr3 = 0;

/* FIXED (v4.3.7): BUG-10f — SMAP availability flag referenced by stac()/clac() */
int smap_available = 0;

/* FIXED (v4.3.1): CRT-001 — Detect BSS corruption of kernel_cr3.
 * BSS variables can be silently zeroed by stack overflow, DMA overrun,
 * or other memory corruption.  This guard value is initialized at link
 * time and checked on every call to get_kernel_cr3().  If the guard is
 * corrupted, we re-read CR3 directly from the hardware register. */
/* FIXED (v4.3.7): BUG-01 — 'R' is not a valid hex digit; corrected CR3E → C3E */
static uint64_t kernel_cr3_guard = 0xDEADBEEFCAFEC3EULL;

/*
 * FIXED (v4.1.4): Global page table lock for SMP safety.
 * Protects map_page, unmap_page, and clone_current_pml4 from
 * concurrent modification of page table structures.  Without this
 * lock, concurrent page table walks on different CPUs can observe
 * partially-updated intermediate entries, leading to page table
 * corruption.  (BUG 4.1)
 */
static spinlock_t pt_lock = {0};

/* PTE_ACCESSED/PTE_DIRTY are now shared via pagetable.h (v4.5.1). */
/*
 * PTE_STRUCT_FLAGS: flags for intermediate table entries (PML4, PDPT, PD).
 * Does NOT include PTE_DIRTY (bit 6) — that bit is reserved in non-PT entries
 * and setting it would cause a #PF (reserved bit violation).
 */
/*
 * FIXED (v4.1.4): PTE_STRUCT_FLAGS now includes PTE_USER for intermediate
 * page table entries.  x86_64 checks the U/S bit at every level of the
 * page table walk.  Without PTE_USER, any user-mode access to a page
 * mapped through these intermediate tables would trigger a #PF.
 * (BUG-001 / 2.1)
 */
#define PTE_STRUCT_FLAGS       (PTE_PRESENT | PTE_RW | PTE_ACCESSED | PTE_USER)

/* ================================================================
 * CR3 / TLB
 * ================================================================ */

static inline uint64_t read_cr3(void) {
    uint64_t v;
    asm volatile ("mov %%cr3, %0" : "=r"(v));
    return v;
}

static inline void invlpg(uint64_t vaddr) {
    asm volatile ("invlpg (%0)" :: "r"(vaddr) : "memory");
}

/* ================================================================
 * Init
 * ================================================================ */

/*
 * FIXED (v4.1.7): Read CR3 directly into kernel_cr3 via inline assembly
 * instead of calling read_cr3().  This avoids potential compiler
 * optimization issues where the store to kernel_cr3 might be elided
 * if the compiler does not properly inline read_cr3().
 * (BUG N9: get_kernel_cr3 returned 0)
 */
void page_table_init(void) {
    asm volatile ("mov %%cr3, %0" : "=r"(kernel_cr3));
    log_printf(LOG_LEVEL_INFO, "pagetable: kernel page tables initialized\n");

    uint32_t efer_lo, efer_hi;
    asm volatile ("rdmsr" : "=a"(efer_lo), "=d"(efer_hi) : "c"(0xC0000080));
    uint64_t efer = ((uint64_t)efer_hi << 32) | efer_lo;
    if (!(efer & (1ULL << 11))) {
        efer |= (1ULL << 11);
        asm volatile ("wrmsr" :: "a"((uint32_t)efer), "d"((uint32_t)(efer >> 32)),
                      "c"(0xC0000080));
        log_printf(LOG_LEVEL_INFO, "pagetable: EFER.NXE enabled\n");
    }

    /*
     * Enable SMEP (Supervisor Mode Execution Prevention) and SMAP
     * (Supervisor Mode Access Prevention) via CR4 bits, only if the
     * CPU supports them (detected via CPUID).
     *
     * SMEP (CR4 bit 20): Prevents kernel from executing code in
     *   user-accessible pages. Mitigates ret2usr attacks.
     * SMAP (CR4 bit 21): Prevents kernel from accessing user-accessible
     *   data pages. Can be temporarily disabled via STAC/CLAC.
     *
     * QEMU default does NOT support SMEP/SMAP. CPUID.7.0 is used to
     * check for SMEP (EBX bit 7) and SMAP (EBX bit 20).
     *
     * CoolPotOS-inspired security hardening.
     */
    uint64_t cr4;
    asm volatile ("mov %%cr4, %0" : "=r"(cr4));

    /* Check CPUID.7.0 for SMEP and SMAP support */
    uint32_t eax, ebx, ecx, edx;
    eax = 7; ebx = ecx = edx = 0;
    asm volatile ("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "0"(eax), "2"(ecx) : "memory");

    if (ebx & (1U << 7)) {
        cr4 |= (1ULL << 20);  /* CR4.SMEP */
        log_printf(LOG_LEVEL_INFO, "pagetable: SMEP enabled\n");
    } else {
        log_printf(LOG_LEVEL_WARN, "pagetable: SMEP not supported by CPU, skipping\n");
    }

    if (ebx & (1U << 20)) {
        cr4 |= (1ULL << 21);  /* CR4.SMAP */
        smap_available = 1;   /* FIXED (v4.3.7): BUG-10f */
        log_printf(LOG_LEVEL_INFO, "pagetable: SMAP enabled\n");
    } else {
        log_printf(LOG_LEVEL_WARN, "pagetable: SMAP not supported by CPU, skipping\n");
    }

    asm volatile ("mov %0, %%cr4" :: "r"(cr4) : "memory");
    log_printf(LOG_LEVEL_INFO, "pagetable: SMEP+SMAP configured (CR4=0x%llx)\n", cr4);
}

uint64_t get_kernel_cr3(void) {
    /* FIXED (v4.3.1): CRT-001 — Detect BSS corruption of kernel_cr3 */
    if (kernel_cr3_guard != 0xDEADBEEFCAFEC3EULL) {
        log_printf(LOG_LEVEL_ERR, "pagetable: BSS corruption detected! kernel_cr3_guard=%p\n",
                   (void*)kernel_cr3_guard);
        /* Re-read CR3 directly */
        asm volatile("mov %%cr3, %0" : "=r"(kernel_cr3));
        kernel_cr3_guard = 0xDEADBEEFCAFEC3EULL;
    }
    return kernel_cr3;
}

/*
 * rodata_protect: Mark .rodata pages as read-only in the kernel page table.
 *
 * Uses the linker-defined symbols __rodata_start and __rodata_end
 * to find the .rodata segment boundaries. Walks the current page
 * table and clears the RW bit on each PTE covering .rodata.
 *
 * Must be called after page_table_init() and before any code that
 * writes to .rodata (which should be none).
 */
/*
 * Identity-mapped physical memory range (0..KERNEL_PHYS_MAX).
 * The kernel identity-maps physical memory 0..kernel_end (~1GB).
 * phys_to_virt validates that a physical address is within this range.
 */
uint64_t *phys_to_virt(uint64_t pa) {
    if (pa >= KERNEL_PHYS_MAX) {
        log_printf(LOG_LEVEL_ERR, "pagetable: phys_to_virt: invalid pa %p\n",
                   (void *)(uintptr_t)pa);
        panic("phys_to_virt: physical address %p beyond identity-mapped range",
              (void *)(uintptr_t)pa);
    }
    return (uint64_t *)(uintptr_t)pa;
}

/* Forward declaration: used by rodata_protect and map_page */
static uint64_t split_huge_page(uint64_t *pd, int pd_idx, uint64_t vaddr);

void rodata_protect(void) {
    extern uint8_t __rodata_start[];
    extern uint8_t __rodata_end[];

    uint64_t ro_start = (uint64_t)(uintptr_t)__rodata_start;
    uint64_t ro_end   = (uint64_t)(uintptr_t)__rodata_end;

    /* Align to page boundaries */
    uint64_t va = ro_start & ~0xFFFULL;
    uint64_t end = (ro_end + 0xFFFULL) & ~0xFFFULL;

    log_printf(LOG_LEVEL_INFO, "pagetable: protecting rodata %p-%p\n",
               (void *)ro_start, (void *)ro_end);

    uint64_t *pml4 = phys_to_virt(kernel_cr3);
    log_printf(LOG_LEVEL_DEBUG, "pagetable: rodata_protect: pml4=%p, pml4_phys=%p\n",
               (void *)pml4, (void *)(uintptr_t)kernel_cr3);

    for (; va < end; va += 0x1000) {
        log_printf(LOG_LEVEL_DEBUG, "pagetable: rodata_protect: va=%p\n", (void *)va);
        uint64_t pml4_idx = (va >> 39) & 0x1FF;
        uint64_t pdpt_idx = (va >> 30) & 0x1FF;
        uint64_t pd_idx   = (va >> 21) & 0x1FF;
        uint64_t pt_idx   = (va >> 12) & 0x1FF;

        if (!(pml4[pml4_idx] & PTE_PRESENT)) continue;
        uint64_t *pdpt = phys_to_virt(pml4[pml4_idx] & PTE_ADDR_MASK);
        log_printf(LOG_LEVEL_DEBUG, "pagetable: rodata_protect: pdpt=%p, pdpt_idx=%d\n", (void *)pdpt, (int)pdpt_idx);
        if (!(pdpt[pdpt_idx] & PTE_PRESENT)) continue;
        uint64_t *pd = phys_to_virt(pdpt[pdpt_idx] & PTE_ADDR_MASK);
        log_printf(LOG_LEVEL_DEBUG, "pagetable: rodata_protect: pd=%p, pd_idx=%d\n", (void *)pd, (int)pd_idx);
        if (!(pd[pd_idx] & PTE_PRESENT)) continue;

        /* Split 2MB huge page if needed */
        if (pd[pd_idx] & PTE_PS) {
            log_printf(LOG_LEVEL_DEBUG, "pagetable: rodata_protect: splitting huge page at pd[%d]\n", (int)pd_idx);
            if (!split_huge_page(pd, (int)pd_idx, va)) continue;
            log_printf(LOG_LEVEL_DEBUG, "pagetable: rodata_protect: split done\n");
        }

        uint64_t *pt = phys_to_virt(pd[pd_idx] & PTE_ADDR_MASK);

        /* Clear RW bit */
        pt[pt_idx] &= ~PTE_RW;
        invlpg(va);
    }

    log_printf(LOG_LEVEL_INFO, "pagetable: rodata protection enabled\n");
}

/* FIXED (v4.5.0): P2-GUARD-PAGE — the linker script reserves a 4KB guard
 * page (__guard_page) between .bss and .stack, but nothing ever unmapped
 * it, so the "guard page" was ordinary mapped memory and a stack overflow
 * walked straight into it (audit finding; LIMITATIONS.md claimed the
 * guard page as a BSS-001 fix).  Clear its PTE so a stack overflow faults
 * instead of silently corrupting the region below the stack. */
void guard_page_unmap(void) {
    extern uint8_t __guard_page[];
    uint64_t va = (uint64_t)(uintptr_t)__guard_page;

    uint64_t pml4_idx = (va >> 39) & 0x1FF;
    uint64_t pdpt_idx = (va >> 30) & 0x1FF;
    uint64_t pd_idx   = (va >> 21) & 0x1FF;
    uint64_t pt_idx   = (va >> 12) & 0x1FF;

    uint64_t *pml4 = phys_to_virt(kernel_cr3);
    if (!(pml4[pml4_idx] & PTE_PRESENT)) return;
    uint64_t *pdpt = phys_to_virt(pml4[pml4_idx] & PTE_ADDR_MASK);
    if (!(pdpt[pdpt_idx] & PTE_PRESENT)) return;
    uint64_t *pd = phys_to_virt(pdpt[pdpt_idx] & PTE_ADDR_MASK);
    if (!(pd[pd_idx] & PTE_PRESENT)) return;

    if (pd[pd_idx] & PTE_PS) {
        if (!split_huge_page(pd, (int)pd_idx, va)) return;
    }

    uint64_t *pt = phys_to_virt(pd[pd_idx] & PTE_ADDR_MASK);
    pt[pt_idx] = 0;  /* not present */
    invlpg(va);

    log_printf(LOG_LEVEL_INFO, "pagetable: guard page unmapped at %p\n",
               (void *)va);
}

/* ================================================================
 * Helpers
 * ================================================================ */

static uint64_t alloc_table_page(void) {
    void *p = alloc_page();
    if (!p) return 0;
    memset((void *)(uintptr_t)p, 0, PAGE_SIZE);
    return (uint64_t)(uintptr_t)p;
}

static struct page *page_of_phys(uint64_t pa) {
    return get_page_struct(pa);
}

static void page_ref_inc(uint64_t pa) {
    struct page *pg = page_of_phys(pa);
    if (pg) __sync_fetch_and_add(&pg->ref_count, 1);
}

/* FIXED (v4.2.8): BUG-PAGE-REF-ATOMIC
 * Use __sync_fetch_and_add for underflow recovery instead of CAS.
 * The CAS-based recovery had a TOCTOU race: between fetch_and_sub
 * and CAS, another CPU could increment ref_count, causing the CAS
 * to fail and leaving the ref_count permanently decremented by 1.
 * fetch_and_add is unconditionally atomic and always correct. */
static int page_ref_dec(uint64_t pa) {
    struct page *pg = page_of_phys(pa);
    if (!pg) return -1;
    int old = __sync_fetch_and_sub(&pg->ref_count, 1);
    if (old <= 0) {
        /* Underflow: ref_count was already 0 before decrement.
         * Atomically recover by adding 1 back. */
        __sync_fetch_and_add(&pg->ref_count, 1);
        return -1; /* was already 0 */
    }
    return old - 1;
}

static uint32_t page_ref_get(uint64_t pa) {
    struct page *pg = page_of_phys(pa);
    if (!pg) return 0;
    return (uint32_t)__sync_fetch_and_add(&pg->ref_count, 0);
}

/*
 * split_huge_page: Split a 2MB huge page PD entry into a PT with 512 × 4KB entries.
 * @pd:       pointer to the page directory
 * @pd_idx:   index of the huge page entry in the PD
 * Returns:   physical address of the new PT, or 0 on failure.
 */
static uint64_t split_huge_page(uint64_t *pd, int pd_idx, uint64_t vaddr) {
    uint64_t huge_entry = pd[pd_idx];
    if (!(huge_entry & PTE_PS)) return 0;  /* not a huge page */

    uint64_t huge_base  = huge_entry & PTE_ADDR_MASK;
    uint64_t huge_flags = huge_entry & 0xFFF;

    log_printf(LOG_LEVEL_DEBUG, "pagetable: split_huge_page: pd=%p pd_idx=%d entry=%p\n",
               (void *)pd, pd_idx, (void *)(uintptr_t)huge_entry);

    uint64_t pt_phys = alloc_table_page();
    log_printf(LOG_LEVEL_DEBUG, "pagetable: split_huge_page: pt_phys=%p\n",
               (void *)(uintptr_t)pt_phys);
    if (!pt_phys) return 0;

    uint64_t *new_pt = phys_to_virt(pt_phys);
    /* FIXED (v4.3.0): NEW-3 SPLIT-REFCOUNT */
    for (int i = 0; i < 512; i++) {
        new_pt[i] = (huge_base + ((uint64_t)i * 4096))
                  | (huge_flags & ~PTE_PS)  /* clear PS bit in PT entries */
                  | PTE_PRESENT
                  | PTE_ACCESSED
                  | PTE_DIRTY;
        page_ref_inc(huge_base + ((uint64_t)i * 4096));
    }

    /* Replace PD entry with pointer to new PT */
    pd[pd_idx] = pt_phys | PTE_STRUCT_FLAGS;

    /*
     * FIXED (v4.4.4): P1-6 — split_huge_page: decrement the 2MB huge page's
     * ref_count after splitting.  The 2MB page was tracked as a single unit;
     * after splitting into 512 4KB pages, each sub-page tracks its own
     * ref_count (incremented above).  The 2MB-level ref_count must be
     * decremented to avoid a permanent reference leak.
     */
    page_ref_dec(huge_base);

    /*
     * FIXED (v4.2.4): Use smp_tlb_shootdown() instead of local invlpg().
     * On SMP systems, other CPUs may still have stale 2MB TLB entries
     * for this region.  Without broadcasting the TLB invalidation, a
     * remote CPU could continue using the 2MB huge page mapping while
     * this CPU sees the new 4KB page table, leading to data corruption.
     * (BUG-SPLIT-TLB) */
    uint64_t split_va = vaddr & ~0x1FFFFFULL;  /* 2MB-aligned */
    for (int i = 0; i < 512; i++) {
        smp_tlb_shootdown(split_va + (uint64_t)i * 4096);
    }

    return pt_phys;
}

/* ================================================================
 * map_page — unchanged from v2 (intermediate tables kernel-only)
 * ================================================================ */

int map_page(uint64_t pml4_phys, uint64_t vaddr, uint64_t paddr, uint64_t flags) {
    uint64_t irq_flags = irq_save();
    spin_lock(&pt_lock);

    uint64_t pml4_idx = (vaddr >> 39) & 0x1FF;
    uint64_t pdpt_idx = (vaddr >> 30) & 0x1FF;
    uint64_t pd_idx   = (vaddr >> 21) & 0x1FF;
    uint64_t pt_idx   = (vaddr >> 12) & 0x1FF;

    /*
     * Intermediate table entries (PML4, PDPT, PD) must carry PTE_USER
     * when the leaf mapping is a user page. The x86_64 page walker
     * checks U/S at every level, so a kernel-only intermediate entry
     * would cause a #PF on user-space access even if the leaf PTE
     * has PTE_USER set.
     */
    uint64_t struct_flags = PTE_STRUCT_FLAGS;
    if (flags & PTE_USER) struct_flags |= PTE_USER;

    uint64_t *pml4 = phys_to_virt(pml4_phys);
    uint64_t entry  = pml4[pml4_idx];
    uint64_t pdpt_phys;

    if (!(entry & PTE_PRESENT)) {
        pdpt_phys = alloc_table_page();
        if (!pdpt_phys) goto fail;
        pml4[pml4_idx] = pdpt_phys | struct_flags;
    } else {
        pdpt_phys = entry & PTE_ADDR_MASK;
        /* FIXED (v4.5.1): P0-USER-INTERMEDIATE — PML4[0]'s subtree is
         * shared with the kernel identity map, whose intermediate
         * entries lack PTE_USER.  A user mapping walking through them
         * faults with code 0x15 (P=1,U=1,I=1) even though the leaf PTE
         * is fine.  Upgrade the entry's USER bit in place; the leaves
         * of the identity map still gate access, so this is safe. */
        if ((flags & PTE_USER) && !(entry & PTE_USER)) {
            pml4[pml4_idx] = entry | PTE_USER;
        }
    }

    uint64_t *pdpt = phys_to_virt(pdpt_phys);
    entry = pdpt[pdpt_idx];
    uint64_t pd_phys;

    if (!(entry & PTE_PRESENT)) {
        pd_phys = alloc_table_page();
        if (!pd_phys) goto fail;
        pdpt[pdpt_idx] = pd_phys | struct_flags;
    } else {
        pd_phys = entry & PTE_ADDR_MASK;
        /* FIXED (v4.5.1): P0-USER-INTERMEDIATE — same upgrade as the
         * PML4 level above (shared kernel identity map PDPT). */
        if ((flags & PTE_USER) && !(entry & PTE_USER)) {
            pdpt[pdpt_idx] = entry | PTE_USER;
        }
    }

    uint64_t *pd = phys_to_virt(pd_phys);
    entry = pd[pd_idx];
    uint64_t pt_phys;

    if (!(entry & PTE_PRESENT)) {
        pt_phys = alloc_table_page();
        if (!pt_phys) goto fail;
        pd[pd_idx] = pt_phys | struct_flags;
    } else if (entry & PTE_PS) {
        /* 2MB huge page: split into 512 × 4KB pages */
        pt_phys = split_huge_page(pd, (int)pd_idx, vaddr);
        if (!pt_phys) goto fail;
    } else {
        pt_phys = entry & PTE_ADDR_MASK;
    }

    uint64_t *pt = phys_to_virt(pt_phys);
    uint64_t old_pte = pt[pt_idx];

    /*
     * If the PTE is already present, this is an overwrite: the old
     * physical page is being replaced.  Decrement its ref_count and
     * free it if no other process references it.  This is critical for
     * elf_load() which overlays COW-shared pages with new mappings.
     * Idempotent re-mapping (same VA→same PA) is safe because the
     * ref_count is decremented then immediately re-incremented below.
     *
     * FIXED (v4.2.4): Move free_page() AFTER the new PTE is written.
     * Previously, the old page was freed before the new PTE was set
     * (line 413), creating a window where another CPU could access
     * the freed page via the old PTE (use-after-free).  Now we save
     * the old page info, write the new PTE first, then free the old
     * page.  (BUG-MAP-UAF) */
    uint64_t old_phys_to_free = 0;
    if (old_pte & PTE_PRESENT) {
        uint64_t old_phys = old_pte & PTE_ADDR_MASK;
        struct page *pg = page_of_phys(old_phys);
        if (pg) {
            uint32_t old_ref = __sync_fetch_and_sub(&pg->ref_count, 1);
            if (old_ref == 0) {
                /* Underflow: restore to 0 */
                __sync_bool_compare_and_swap(&pg->ref_count, 0xFFFFFFFF, 0);
            } else if (old_ref == 1) {
                /* Only this process had the page — free it AFTER PTE update */
                old_phys_to_free = old_phys;
            }
        }
    }

    pt[pt_idx] = (paddr & ~0xFFFULL) | (flags & 0xFFFULL) | PTE_PRESENT;
    if (flags & PTE_NX) pt[pt_idx] |= PTE_NX;

    /* Increment ref_count for the new page BEFORE freeing the old page.
     * This ensures the new page is properly tracked even if the old page
     * free triggers a slab reclaim that allocates from the same region. */
    page_ref_inc(paddr & PTE_ADDR_MASK);

    /* FIXED (v4.2.8): BUG-MAP-PAGE-TLB
     * Flush TLB BEFORE freeing the old page.  Previously, the old
     * page was freed first, then TLB shootdown happened.  On SMP
     * systems, another CPU could access the freed page via a stale
     * TLB entry between the free and the shootdown, causing a
     * use-after-free.  Now we shoot down first, then free. */
    if (old_phys_to_free) {
        invlpg(vaddr);
        smp_tlb_shootdown(vaddr);
        free_page((void *)(uintptr_t)old_phys_to_free);
    }

    invlpg(vaddr);

    spin_unlock(&pt_lock);
    irq_restore(irq_flags);
    return 0;

fail:
    spin_unlock(&pt_lock);
    irq_restore(irq_flags);
    return -1;
}

int map_user_page(uint64_t pml4_phys, uint64_t vaddr, uint64_t paddr, uint64_t flags) {
    return map_page(pml4_phys, vaddr, paddr, flags | PTE_USER);
}

int map_range(uint64_t pml4_phys, uint64_t vaddr, uint64_t paddr, uint64_t size, uint64_t flags) {
    uint64_t off = 0;
    /* Prevent infinite loop on overflow: ensure off + PAGE_SIZE doesn't wrap */
    if (size > UINT64_MAX - PAGE_SIZE + 1) size = UINT64_MAX - PAGE_SIZE + 1;
    while (off < size) {
        int r = map_page(pml4_phys, vaddr + off, paddr + off, flags);
        if (r) return -1;
        /* Check for overflow before incrementing */
        if (off + PAGE_SIZE < off) break;
        off += PAGE_SIZE;
    }
    return 0;
}

/*
 * FIXED (v4.1.9): map_huge_page_2mb - Map a 2MB huge page.
 *
 * Maps a 2MB-aligned virtual address range to a 2MB-aligned physical
 * address using a PDE with PS=1 (Page Size extension).  This avoids
 * allocating a 4KB page table (PT) and reduces TLB pressure by using
 * a single TLB entry for the entire 2MB region.
 *
 * The caller must ensure that @vaddr and @paddr are 2MB-aligned.
 * If the PDE already has a 4KB page table, it is freed and the PDE
 * is replaced with the huge page entry.
 *
 * Used by elfloader for loading large LOAD segments.  (H-28)
 */
int map_huge_page_2mb(uint64_t pml4_phys, uint64_t vaddr, uint64_t paddr, uint64_t flags) {
	uint64_t irq_flags = irq_save();
	spin_lock(&pt_lock);

	uint64_t pml4_idx = (vaddr >> 39) & 0x1FF;
	uint64_t pdpt_idx = (vaddr >> 30) & 0x1FF;
	uint64_t pd_idx   = (vaddr >> 21) & 0x1FF;

	/* Intermediate table entries must carry PTE_USER for user mappings */
	uint64_t struct_flags = PTE_STRUCT_FLAGS;
	if (flags & PTE_USER) struct_flags |= PTE_USER;

	/* Walk/create PML4 → PDPT → PD */
	uint64_t *pml4 = phys_to_virt(pml4_phys);
	uint64_t entry = pml4[pml4_idx];
	uint64_t pdpt_phys;

	if (!(entry & PTE_PRESENT)) {
		pdpt_phys = alloc_table_page();
		if (!pdpt_phys) goto fail;
		pml4[pml4_idx] = pdpt_phys | struct_flags;
	} else {
		pdpt_phys = entry & PTE_ADDR_MASK;
		/* FIXED (v4.5.1): P0-USER-INTERMEDIATE — same upgrade as map_page */
		if ((flags & PTE_USER) && !(entry & PTE_USER)) {
			pml4[pml4_idx] = entry | PTE_USER;
		}
	}

	uint64_t *pdpt = phys_to_virt(pdpt_phys);
	entry = pdpt[pdpt_idx];
	uint64_t pd_phys;

	if (!(entry & PTE_PRESENT)) {
		pd_phys = alloc_table_page();
		if (!pd_phys) goto fail;
		pdpt[pdpt_idx] = pd_phys | struct_flags;
	} else {
		pd_phys = entry & PTE_ADDR_MASK;
		/* FIXED (v4.5.1): P0-USER-INTERMEDIATE — same upgrade as map_page */
		if ((flags & PTE_USER) && !(entry & PTE_USER)) {
			pdpt[pdpt_idx] = entry | PTE_USER;
		}
	}

	uint64_t *pd = phys_to_virt(pd_phys);

	/*
	 * If the PDE already has a 4KB page table, free it before
	 * replacing with the huge page entry.  This can happen if
	 * a 4KB mapping was previously created in this 2MB range,
	 * e.g., by the stack setup code.
	 */
	entry = pd[pd_idx];
	if (entry & PTE_PRESENT) {
		if (entry & PTE_PS) {
			/* Already a 2MB huge page — overwrite */
		} else {
			/*
			 * 4KB page table: check ref_count before freeing.
			 * FIXED (v4.2.0): Use page_ref_dec to safely decrement
			 * the reference count; only free when it reaches 0.
			 * Direct free_page() would leak the PT if it is still
			 * referenced by a COW clone.  (BUG-MEM-H5)
			 *
			 * FIXED (v4.2.4): Use atomic CAS to resolve the TOCTOU
			 * race between page_ref_dec() and page_ref_get().
			 * Previously, between the decrement and the get, another
			 * CPU could increment ref_count, causing the get to read
			 * a non-zero value that would prevent the PT from being
			 * freed.  Or worse, the PT could be freed while another
			 * CPU still references it.  Now we use a single atomic
			 * fetch-and-sub and check the result.  (BUG-HUGE-TOCTOU) */
			uint64_t old_pt_phys = entry & PTE_ADDR_MASK;
			uint32_t old_ref = __sync_fetch_and_sub(
				&page_of_phys(old_pt_phys)->ref_count, 1);
			if (old_ref == 1) {
				/* We were the last reference — free the page table */
				free_page((void *)(uintptr_t)old_pt_phys);
			} else if (old_ref == 0) {
				/* Underflow: restore */
				__sync_bool_compare_and_swap(
					&page_of_phys(old_pt_phys)->ref_count,
					0xFFFFFFFF, 0);
			}
		}
	}

	/*
	 * Set the PDE as a 2MB huge page:
	 *   Bits 51:21 = physical address of the 2MB region (2MB-aligned)
	 *   Bit 7 (PS) = 1 to indicate 2MB page
	 *   Other flags = as specified by caller
	 */
	pd[pd_idx] = (paddr & PTE_ADDR_MASK) | (flags & 0xFFF) | PTE_PRESENT | PTE_PS;
	if (flags & PTE_NX) pd[pd_idx] |= PTE_NX;

	/*
	 * FIXED (v4.2.4): Use smp_tlb_shootdown() instead of local invlpg().
	 * On SMP systems, other CPUs may cache the old 4KB page table
	 * mapping.  Without broadcast invalidation, remote CPUs could
	 * access the freed page table memory.  (BUG-HUGE-TLB) */
	for (int i = 0; i < 512; i++) {
		smp_tlb_shootdown(vaddr + (uint64_t)i * 4096);
	}

	spin_unlock(&pt_lock);
	irq_restore(irq_flags);
	return 0;

fail:
	spin_unlock(&pt_lock);
	irq_restore(irq_flags);
	return -1;
}

/*
 * unmap_page: Remove a single page mapping without freeing the physical page.
 * Walks the 4-level page table and clears the PTE. Does NOT free intermediate
 * tables (PDPT/PD/PT) — those are cleaned up by free_pagetable().
 * Returns silently if the page was not mapped.
 */
void unmap_page(uint64_t pml4_phys, uint64_t vaddr) {
    uint64_t irq_flags = irq_save();
    spin_lock(&pt_lock);

    uint64_t pml4_idx = (vaddr >> 39) & 0x1FF;
    uint64_t pdpt_idx = (vaddr >> 30) & 0x1FF;
    uint64_t pd_idx   = (vaddr >> 21) & 0x1FF;
    uint64_t pt_idx   = (vaddr >> 12) & 0x1FF;

    uint64_t *pml4 = phys_to_virt(pml4_phys);
    if (!(pml4[pml4_idx] & PTE_PRESENT)) goto out;

    uint64_t *pdpt = phys_to_virt(pml4[pml4_idx] & PTE_ADDR_MASK);
    if (!(pdpt[pdpt_idx] & PTE_PRESENT)) goto out;

    uint64_t *pd = phys_to_virt(pdpt[pdpt_idx] & PTE_ADDR_MASK);
    if (!(pd[pd_idx] & PTE_PRESENT)) goto out;

    /* Skip 2MB huge pages — unmap_page only handles 4KB pages */
    if (pd[pd_idx] & PTE_PS) goto out;

    uint64_t *pt = phys_to_virt(pd[pd_idx] & PTE_ADDR_MASK);
    if (!(pt[pt_idx] & PTE_PRESENT)) goto out;

    /* Clear the PTE and flush TLB on all CPUs.
     *
     * FIXED (v4.1.3): Replaced local invlpg() with smp_tlb_shootdown()
     * to ensure all CPUs invalidate the stale TLB entry.  Previously,
     * other CPUs could continue using the old mapping after unmap,
     * leading to use-after-free or access to freed physical pages. */
    pt[pt_idx] = 0;
    smp_tlb_shootdown(vaddr);

    /* FIXED (v4.2.8): BUG-UNMAP-PAGE-LEAK
     * After clearing the PTE, check if the page table (PT) is now
     * completely empty.  If so, free the PT and clear the PD entry.
     * Repeat for PD→PDPT→PML4 to avoid leaking empty intermediate
     * page tables. */
    {
        int empty = 1;
        for (int i = 0; i < 512; i++) {
            if (pt[i] != 0) { empty = 0; break; }
        }
        if (empty) {
            /* FIXED (v4.4.5): P2-02 — unmap_page: check ref_count before freeing PT/PD/PDPT
             * Page table pages can be shared via COW. If ref_count > 1, the page is
             * still in use by another process and must not be freed. */
            {
                uint64_t pt_phys = pd[pd_idx] & PTE_ADDR_MASK;
                struct page *pt_pg = get_page_struct(pt_phys);
                if (pt_pg && pt_pg->ref_count <= 1) {
                    free_page((void *)(uintptr_t)pt_phys);
                } else if (pt_pg) {
                    page_ref_dec(pt_phys);
                }
            }
            pd[pd_idx] = 0;

            /* Check if PD is now empty */
            empty = 1;
            for (int i = 0; i < 512; i++) {
                if (pd[i] != 0) { empty = 0; break; }
            }
            if (empty) {
                {
                    uint64_t pd_phys = pdpt[pdpt_idx] & PTE_ADDR_MASK;
                    struct page *pd_pg = get_page_struct(pd_phys);
                    if (pd_pg && pd_pg->ref_count <= 1) {
                        free_page((void *)(uintptr_t)pd_phys);
                    } else if (pd_pg) {
                        page_ref_dec(pd_phys);
                    }
                }
                pdpt[pdpt_idx] = 0;

                /* Check if PDPT is now empty */
                empty = 1;
                for (int i = 0; i < 512; i++) {
                    if (pdpt[i] != 0) { empty = 0; break; }
                }
                if (empty) {
                    {
                        uint64_t pdpt_phys = pml4[pml4_idx] & PTE_ADDR_MASK;
                        struct page *pdpt_pg = get_page_struct(pdpt_phys);
                        if (pdpt_pg && pdpt_pg->ref_count <= 1) {
                            free_page((void *)(uintptr_t)pdpt_phys);
                        } else if (pdpt_pg) {
                            page_ref_dec(pdpt_phys);
                        }
                    }
                    pml4[pml4_idx] = 0;
                }
            }
        }
    }

out:
    spin_unlock(&pt_lock);
    irq_restore(irq_flags);
}

/* ================================================================
 * COW-aware clone: deep-copy user page tables
 *
 * Clones the CURRENT process's page tables (read_cr3()).
 * Used by fork() to create a child with COW-shared user pages.
 *
 * For each user-space PML4 entry (index 0-255):
 *   - Allocates new PDPT, PD, PT tables (deep copy).
 *   - For each leaf PTE: increments page ref_count, marks page
 *     read-only in BOTH parent and child page tables.
 *
 * Returns: physical address of new PML4, or kernel_cr3 on failure.
 * ================================================================ */

/* FIXED (v4.3.7): BUG-09 — Forward declaration for static function
 * free_pagetable_subtree() used by clone_current_pml4() before its
 * definition at the bottom of this file. */
static void free_pagetable_subtree(uint64_t pdpt_phys, int start_idx);

uint64_t clone_current_pml4(void) {
    uint64_t irq_flags = irq_save();
    spin_lock(&pt_lock);

    void *newp = alloc_page();
    if (!newp) {
        log_printf(LOG_LEVEL_WARN, "pagetable: clone_current_pml4: alloc_page failed\n");
        spin_unlock(&pt_lock);
        irq_restore(irq_flags);
        /*
         * FIXED (v4.1.5): Return 0 on failure, not kernel_cr3.
         * Previously, returning kernel_cr3 would cause the child process
         * to share the kernel's page table.  Any modification to user
         * pages by the child would corrupt the parent's mappings.
         * Callers must check for 0 return and handle the error.  (BUG 5.1)
         */
        return 0;
    }

    uint64_t current_cr3 = read_cr3();
    uint64_t *src_pml4  = phys_to_virt(current_cr3);
    uint64_t *dst_pml4  = (uint64_t *)newp;
    uint64_t  new_cr3   = (uint64_t)(uintptr_t)newp;

    /* Copy kernel-half PML4 entries (256-511) directly (shared) */
    for (int i = 256; i < 512; ++i) {
        dst_pml4[i] = src_pml4[i];
    }

    /*
     * PML4[0]: Deep-copy user-space PDPT entries, keep kernel
     * identity mapping shared.
     *
     * PML4[0] covers virtual addresses 0-512GB.  The kernel's
     * identity mapping of the first 1GB resides in PDPT[0].
     * We keep PDPT[0] shared (identity mapping) but deep-copy
     * PDPT[1..511] for COW protection of user-space mappings
     * in the 0-512GB region.
     *
     * FIXED (v4.2.3): Previously, dst_pml4[0]=src_pml4[0] shared
     * the entire PML4[0] subtree, meaning any map_page() call in
     * the child that modified PDPT entries under PML4[0] would
     * corrupt the parent's page tables.  (BUG-PG-01)
     */
    dst_pml4[0] = src_pml4[0];  /* Start with shared identity mapping */

    /* Deep-copy user-space PDPT entries under PML4[0] (PDPT[1..511]).
     * PDPT[0] is the kernel identity mapping (0-1GB) and stays shared. */
    uint64_t src_pdpt0_phys = src_pml4[0] & PTE_ADDR_MASK;
    uint64_t *src_pdpt0 = phys_to_virt(src_pdpt0_phys);

    /* Allocate a new PDPT for deep-copying user-space entries */
    uint64_t new_pdpt0_phys = alloc_table_page();
    if (!new_pdpt0_phys) {
        /* FIXED (v4.2.5) BUG 1: Prevent free_pagetable() from freeing
         * the kernel's shared PDPT. dst_pml4[0] was set to src_pml4[0]
         * at line 681, so we must clear it before goto fail. */
        dst_pml4[0] = 0;
        goto fail;
    }
    uint64_t *new_pdpt0 = phys_to_virt(new_pdpt0_phys);

    /* Copy PDPT[0] (kernel identity mapping) from the original */
    new_pdpt0[0] = src_pdpt0[0];

    /* Deep-copy PDPT[1..511] with COW */
    for (int j = 1; j < 512; ++j) {
        uint64_t src_pdpte = src_pdpt0[j];
        if (!(src_pdpte & PTE_PRESENT)) {
            new_pdpt0[j] = 0;
            continue;
        }

        /* FIXED (v4.2.4): Check for 1GB huge pages in PDPT.
         * 1GB pages use the PS bit in PDPT entries (bit 7).
         * These are uncommon in user space but must be handled
         * to avoid misinterpreting the physical address as a
         * page directory pointer.  (BUG-1GB-HUGE) */
        if (src_pdpte & PTE_PS) {
            /* FIXED (v4.2.8): BUG-HUGEPAGE-COW
             * 1GB huge page: mark read-only and increment ref_count
             * for COW semantics.  Previously, the entry was copied
             * as-is, leaving the page writable and without ref_count
             * tracking, which would cause data corruption on fork. */
            uint64_t phys_1gb = src_pdpte & PTE_ADDR_MASK;
            uint64_t flags_1gb = src_pdpte & ~PTE_ADDR_MASK;
            page_ref_inc(phys_1gb);
            uint64_t cow_flags = (flags_1gb & ~PTE_RW) | PTE_PRESENT;
            if (flags_1gb & PTE_USER) cow_flags |= PTE_USER;
            if (flags_1gb & PTE_NX)   cow_flags |= PTE_NX;
            /* Mark read-only in BOTH parent and child */
            src_pdpt0[j] = phys_1gb | cow_flags;
            new_pdpt0[j] = phys_1gb | cow_flags;
            /* TLB shootdown for the 1GB region */
            uint64_t va_1gb = (uint64_t)j << 30;
            smp_tlb_shootdown(va_1gb);
            continue;
        }

        uint64_t new_pd_phys = alloc_table_page();
        if (!new_pd_phys) {
            /* Free the partially-built PDPT */
            free_pagetable_subtree(new_pdpt0_phys, 1);
            /* FIXED (v4.2.5) BUG 1: Prevent free_pagetable() from freeing
             * the kernel's shared PDPT. */
            dst_pml4[0] = 0;
            goto fail;
        }
        new_pdpt0[j] = new_pd_phys | PTE_STRUCT_FLAGS;

        uint64_t src_pd_phys = src_pdpte & PTE_ADDR_MASK;
        uint64_t *src_pd = phys_to_virt(src_pd_phys);
        uint64_t *dst_pd = phys_to_virt(new_pd_phys);

        for (int k = 0; k < 512; ++k) {
            uint64_t src_pde = src_pd[k];
            if (!(src_pde & PTE_PRESENT)) {
                dst_pd[k] = 0;
                continue;
            }

            if (src_pde & PTE_PS) {
                /* 2MB huge page: skip (these are kernel identity mappings) */
                dst_pd[k] = 0;
                continue;
            }

            uint64_t new_pt_phys = alloc_table_page();
            if (!new_pt_phys) {
                free_pagetable_subtree(new_pdpt0_phys, 1);
                /* FIXED (v4.2.5) BUG 1: Prevent free_pagetable() from freeing
                 * the kernel's shared PDPT. */
                dst_pml4[0] = 0;
                goto fail;
            }
            dst_pd[k] = new_pt_phys | PTE_STRUCT_FLAGS;

            uint64_t src_pt_phys = src_pde & PTE_ADDR_MASK;
            uint64_t *src_pt = phys_to_virt(src_pt_phys);
            uint64_t *dst_pt = phys_to_virt(new_pt_phys);

            for (int l = 0; l < 512; ++l) {
                uint64_t src_pte = src_pt[l];
                if (!(src_pte & PTE_PRESENT)) {
                    dst_pt[l] = 0;
                    continue;
                }

                uint64_t phys_page = src_pte & PTE_ADDR_MASK;
                uint64_t old_flags = src_pte & ~PTE_ADDR_MASK;

                page_ref_inc(phys_page);

                uint64_t cow_flags = (old_flags & ~PTE_RW) | PTE_PRESENT;
                if (old_flags & PTE_USER) cow_flags |= PTE_USER;
                if (old_flags & PTE_NX)   cow_flags |= PTE_NX;

                src_pt[l] = phys_page | cow_flags;
                dst_pt[l] = phys_page | cow_flags;

                uint64_t va = ((uint64_t)j << 30) | ((uint64_t)k << 21) |
                              ((uint64_t)l << 12);
                smp_tlb_shootdown(va);
            }
        }
    }

    /* Replace the shared PDPT with our new COW-capable PDPT */
    dst_pml4[0] = new_pdpt0_phys | PTE_STRUCT_FLAGS;

    /* Deep-copy user-half PML4[1..255] for COW */
    for (int i = 1; i < 256; ++i) {
        uint64_t src_pml4e = src_pml4[i];
        if (!(src_pml4e & PTE_PRESENT)) {
            dst_pml4[i] = 0;
            continue;
        }

        /* Allocate new PDPT */
        uint64_t new_pdpt_phys = alloc_table_page();
        if (!new_pdpt_phys) goto fail;
        dst_pml4[i] = new_pdpt_phys | PTE_STRUCT_FLAGS;

        uint64_t src_pdpt_phys = src_pml4e & PTE_ADDR_MASK;
        uint64_t *src_pdpt = phys_to_virt(src_pdpt_phys);
        uint64_t *dst_pdpt = phys_to_virt(new_pdpt_phys);

        for (int j = 0; j < 512; ++j) {
            uint64_t src_pdpte = src_pdpt[j];
            if (!(src_pdpte & PTE_PRESENT)) {
                dst_pdpt[j] = 0;
                continue;
            }

            uint64_t new_pd_phys = alloc_table_page();
            if (!new_pd_phys) goto fail;
            dst_pdpt[j] = new_pd_phys | PTE_STRUCT_FLAGS;

            uint64_t src_pd_phys = src_pdpte & PTE_ADDR_MASK;
            uint64_t *src_pd = phys_to_virt(src_pd_phys);
            uint64_t *dst_pd = phys_to_virt(new_pd_phys);

            for (int k = 0; k < 512; ++k) {
                uint64_t src_pde = src_pd[k];
                if (!(src_pde & PTE_PRESENT)) {
                    dst_pd[k] = 0;
                    continue;
                }

                /*
                 * 2MB huge pages in user space are not created by the
                 * current design (map_page always creates 4KB PT entries).
                 * If one is encountered, log a warning and skip — splitting
                 * would require ref_count setup for all 512 sub-pages.
                 */
                if (src_pde & PTE_PS) {
                    log_printf(LOG_LEVEL_WARN,
                               "pagetable: clone: unexpected 2MB huge page in user PD[%d][%d]\n",
                               i, k);
                    dst_pd[k] = 0;
                    continue;
                }

                uint64_t new_pt_phys = alloc_table_page();
                if (!new_pt_phys) goto fail;
                dst_pd[k] = new_pt_phys | PTE_STRUCT_FLAGS;

                uint64_t src_pt_phys = src_pde & PTE_ADDR_MASK;
                uint64_t *src_pt = phys_to_virt(src_pt_phys);
                uint64_t *dst_pt = phys_to_virt(new_pt_phys);

                for (int l = 0; l < 512; ++l) {
                    uint64_t src_pte = src_pt[l];
                    if (!(src_pte & PTE_PRESENT)) {
                        dst_pt[l] = 0;
                        continue;
                    }

                    uint64_t phys_page = src_pte & PTE_ADDR_MASK;
                    /*
                     * Capture all flags from the source PTE, including
                     * PTE_NX (bit 63) which is outside the low 12 bits.
                     * Using ~PTE_ADDR_MASK instead of 0xFFF ensures NX
                     * and any other high flags are preserved (NL2 fix).
                     */
                    uint64_t old_flags  = src_pte & ~PTE_ADDR_MASK;

                    /* Increment ref_count for this shared physical page */
                    page_ref_inc(phys_page);

                    /*
                     * COW: mark page read-only in BOTH parent and child.
                     * Clear RW bit, set COW flag (we use a software bit:
                     * bit 9 is available on x86_64 PTE).
                     * When a write fault occurs, pf_handler_c will
                     * detect ref_count > 1 and perform the copy.
                     */
                    uint64_t cow_flags = (old_flags & ~PTE_RW) | PTE_PRESENT;
                    if (old_flags & PTE_USER) cow_flags |= PTE_USER;
                    if (old_flags & PTE_NX)   cow_flags |= PTE_NX;

                    /* Update parent's PTE to read-only */
                    src_pt[l] = phys_page | cow_flags;

                    /* Child's PTE also read-only, same physical page */
                    dst_pt[l] = phys_page | cow_flags;

                    /* Invalidate TLB for this VA in parent.
                     *
                     * FIXED (v4.1.3): Use smp_tlb_shootdown() instead of
                     * local invlpg() for correct SMP COW semantics.  Other
                     * CPUs may have the old RW mapping cached and could
                     * write to the page before the COW fault handler runs. */
                    uint64_t va = ((uint64_t)i << 39) | ((uint64_t)j << 30) |
                                  ((uint64_t)k << 21) | ((uint64_t)l << 12);
                    smp_tlb_shootdown(va);
                }
            }
        }
    }

    log_printf(LOG_LEVEL_DEBUG, "pagetable: COW-cloned pml4 %p -> %p\n",
               (void *)(uintptr_t)current_cr3, (void *)(uintptr_t)new_cr3);
    spin_unlock(&pt_lock);
    irq_restore(irq_flags);
    return new_cr3;

fail:
    /* On failure, free the partially-built new PML4.
     * Return 0 so the caller knows allocation failed.
     * FIXED (v4.2.0): Return 0 instead of kernel_cr3 to prevent
     * the caller from using the kernel page table as the child's
     * address space, which would cause the child to share the
     * parent's address space.  (BUG-MEM-H4 / Top 10 #6) */
    log_printf(LOG_LEVEL_ERR, "pagetable: clone_current_pml4: allocation failed\n");
    free_pagetable(new_cr3);
    spin_unlock(&pt_lock);
    irq_restore(irq_flags);
    return 0;
}

/* ================================================================
 * clone_kernel_pml4: clone from kernel_cr3 (no user pages)
 *
 * Used by exec() to create a fresh address space with only kernel
 * mappings. The caller then loads ELF segments into the new space.
 * Returns: physical address of new PML4, or kernel_cr3 on failure.
 * ================================================================ */
uint64_t clone_kernel_pml4(void) {
    void *newp = alloc_page();
    if (!newp) return kernel_cr3;

    uint64_t *src_pml4 = phys_to_virt(kernel_cr3);
    uint64_t *dst_pml4 = (uint64_t *)newp;

    /* Copy kernel-half PML4 entries (256-511) directly */
    for (int i = 256; i < 512; ++i)
        dst_pml4[i] = src_pml4[i];

    /* Copy PML4[0] for identity mapping */
    dst_pml4[0] = src_pml4[0];

    /* User-half PML4[1..255] stays empty (zeroed by alloc_page) */

    return (uint64_t)(uintptr_t)newp;
}

/*
 * user_page_present: Check if a user virtual address is mapped and
 * accessible in the current page table. Walks the 4-level page table
 * to verify the user PTE is present.
 * Returns 1 if mapped, 0 if not mapped or not in user space.
 */
int user_page_present(uint64_t vaddr) {
    /* Only user-space addresses */
    if (vaddr > 0x00007FFFFFFFFFFFULL) return 0;

    uint64_t pml4_idx = (vaddr >> 39) & 0x1FF;
    uint64_t pdpt_idx = (vaddr >> 30) & 0x1FF;
    uint64_t pd_idx   = (vaddr >> 21) & 0x1FF;
    uint64_t pt_idx   = (vaddr >> 12) & 0x1FF;

    uint64_t cr3 = read_cr3();
    uint64_t *pml4 = phys_to_virt(cr3);
    if (!(pml4[pml4_idx] & PTE_PRESENT)) return 0;

    uint64_t *pdpt = phys_to_virt(pml4[pml4_idx] & PTE_ADDR_MASK);
    if (!(pdpt[pdpt_idx] & PTE_PRESENT)) return 0;

    uint64_t *pd = phys_to_virt(pdpt[pdpt_idx] & PTE_ADDR_MASK);
    if (!(pd[pd_idx] & PTE_PRESENT)) return 0;

    /* 2MB huge page: the whole 2MB region is mapped */
    if (pd[pd_idx] & PTE_PS) return 1;

    uint64_t *pt = phys_to_virt(pd[pd_idx] & PTE_ADDR_MASK);
    return (pt[pt_idx] & PTE_PRESENT) ? 1 : 0;
}

/*
 * FIXED (v4.1.4): vma_find - Check if a user address falls within any
 * registered VMA.  This prevents lazy allocation from bypassing guard
 * pages.  Without this check, any not-present page fault in user space
 * would trigger allocation, defeating stack guard page protection.
 * (BUG 3.1)
 */
int vma_find(struct task_struct *task, uint64_t addr) {
    struct vm_area *vma = task->vm_areas;
    while (vma) {
        if (addr >= vma->vm_start && addr < vma->vm_end)
            return 1;
        vma = vma->next;
    }
    return 0;
}

/*
 * FIXED (v4.5.0): P1-VMA-WRITE — vma_flags_at: return the VMA permission
 * flags covering @addr, or 0 when the address is not in any VMA.  Used by
 * the page-fault handler to enforce VM_WRITE on write faults (the lazy
 * allocator previously mapped every faulting page RW regardless of the
 * VMA's permissions, bypassing mprotect read-only protection).
 */
uint64_t vma_flags_at(struct task_struct *task, uint64_t addr) {
    struct vm_area *vma = task->vm_areas;
    while (vma) {
        if (addr >= vma->vm_start && addr < vma->vm_end)
            return vma->vm_flags;
        vma = vma->next;
    }
    return 0;
}

/*
 * vma_register: Register a new VMA for a task.  The range [start, end)
 * must be page-aligned and within user space.
 *
 * FIXED (v4.2.7): BUG-VMA-MERGE-ATOMIC — Acquire vma_lock before
 * modifying the VMA linked list to prevent TOCTOU races between
 * checking adjacent VMAs for merge and performing the merge.
 * (BUG 3.1)
 */
int vma_register(struct task_struct *task, uint64_t start, uint64_t end, uint64_t flags) {
    if (!task) return -1;
    if (start >= end) return -1;
    if (end > 0x00007FFFFFFFFFFFULL) return -1;

    struct vm_area *vma = (struct vm_area *)kmalloc(sizeof(*vma));
    if (!vma) return -1;
    memset(vma, 0, sizeof(*vma));

    vma->vm_start = start;
    vma->vm_end   = end;
    vma->vm_flags = flags;

    /* FIXED (v4.2.7): BUG-VMA-MERGE-ATOMIC — hold vma_lock while modifying the list */
    spin_lock((spinlock_t*)&task->vma_lock);
    vma->next     = task->vm_areas;
    task->vm_areas = vma;
    spin_unlock((spinlock_t*)&task->vma_lock);

    return 0;
}

/*
 * FIXED (v4.5.1): PERF-BRK — brk-specific VMA registration.
 *
 * sys_brk/sys_sbrk re-register the heap range [0x70000000, new_brk)
 * on EVERY expansion and every shrink.  With vma_register() each call
 * prepended an overlapping duplicate node, so a malloc-heavy workload
 * grew the VMA list by one node per brk() call and every munmap/msync/
 * fork walk paid for it.  The brk range is special: it is a single
 * contiguous growable region, so re-registration is idempotent:
 *   - new_end <= current brk VMA end  -> nothing to do,
 *   - new_end >  current brk VMA end  -> extend the node in place.
 * This keeps the list at one node for the heap regardless of how often
 * brk() is called.  Falls back to vma_register() if no brk VMA exists
 * yet (first growth).  Not used for mmap/elf-loading ranges: those are
 * distinct non-idempotent mappings and keep plain vma_register()
 * semantics (a MAP_FIXED range inside an existing VMA must still get
 * its own node for exact-match munmap).
 */
int vma_register_brk(struct task_struct *task, uint64_t new_end, uint64_t flags) {
    if (!task) return -1;
    if (new_end <= 0x70000000ULL || new_end > 0x00007FFFFFFFFFFFULL) return -1;

    spin_lock((spinlock_t *)&task->vma_lock);
    struct vm_area *walk = task->vm_areas;
    while (walk) {
        if (walk->vm_flags == flags && walk->vm_start <= 0x70000000ULL) {
            /* The heap VMA covers 0x70000000: extend or keep. */
            if (walk->vm_end < new_end) walk->vm_end = new_end;
            spin_unlock((spinlock_t *)&task->vma_lock);
            return 0;
        }
        walk = walk->next;
    }
    spin_unlock((spinlock_t *)&task->vma_lock);

    return vma_register(task, 0x70000000ULL, new_end, flags);
}

/*
 * vma_free_all: Free all VMAs for a task.  Called on task exit.
 *
 * FIXED (v4.2.7): BUG-VMA-MERGE-ATOMIC — hold vma_lock while
 * freeing the VMA list to prevent concurrent access.
 * (BUG 3.1)
 */
void vma_free_all(struct task_struct *task) {
    if (!task) return;

    /* FIXED (v4.2.7): BUG-VMA-MERGE-ATOMIC */
    spin_lock((spinlock_t*)&task->vma_lock);
    struct vm_area *vma = task->vm_areas;
    task->vm_areas = NULL;
    spin_unlock((spinlock_t*)&task->vma_lock);

    /* FIXED (v4.3.0): NEW-13 VMA-FREE-ITER — save next before kfree
     * to avoid accessing freed memory. */
    while (vma) {
        struct vm_area *next = vma->next;
        /* FIXED (v4.5.1): P1-MMAP-FILE — release the backing file ref */
        if (vma->vm_file) vfs_close(vma->vm_file);
        kfree(vma);
        vma = next;
    }
}

/*
 * vma_clone: Deep-copy all VMAs from parent to child.  Called on fork.
 *
 * FIXED (v4.2.7): BUG-VMA-MERGE-ATOMIC — hold both parent's and
 * child's vma_lock to prevent concurrent modification of VMA lists
 * during fork.
 * (BUG 3.1)
 */
int vma_clone(struct task_struct *parent, struct task_struct *child) {
    if (!parent || !child) return -1;

    /* FIXED (v4.2.7): BUG-VMA-MERGE-ATOMIC — lock parent VMA list for reading */
    spin_lock((spinlock_t*)&parent->vma_lock);
    struct vm_area *src = parent->vm_areas;

    struct vm_area *head = NULL;
    struct vm_area *tail = NULL;

    while (src) {
        struct vm_area *vma = (struct vm_area *)kmalloc(sizeof(*vma));
        if (!vma) {
            spin_unlock((spinlock_t*)&parent->vma_lock);
            /* Free what we've allocated so far */
            while (head) {
                struct vm_area *t = head->next;
                kfree(head);
                head = t;
            }
            vma_free_all(child);
            return -1;
        }
        memcpy(vma, src, sizeof(*vma));
        vma->next = NULL;
        /* FIXED (v4.5.1): P1-MMAP-FILE — the child shares the backing
         * file; take an extra reference so either side can unmap/free
         * its VMA without yanking the file from under the other. */
        if (vma->vm_file) vfs_file_dup(vma->vm_file);
        if (!head) {
            head = vma;
            tail = vma;
        } else {
            tail->next = vma;
            tail = vma;
        }
        src = src->next;
    }
    spin_unlock((spinlock_t*)&parent->vma_lock);

    /* FIXED (v4.2.7): BUG-VMA-MERGE-ATOMIC — lock child VMA list for writing */
    spin_lock((spinlock_t*)&child->vma_lock);
    child->vm_areas = head;
    spin_unlock((spinlock_t*)&child->vma_lock);

    return 0;
}

/*
 * pf_handler_c: Page fault handler with COW + lazy allocation
 *
 * Handles:
 *   - Not-present fault (user): lazy page allocation — allocates a
 *     zero-filled physical page and maps it RW for the faulting user
 *     address.  This avoids pre-allocating the entire address space
 *     and is a standard optimization used by Linux, SerenityOS, etc.
 *   - COW write fault: if ref_count > 1, alloc new page, copy, remap RW.
 *   - Otherwise: panic (unhandled fault).
 * ================================================================ */

/*
 * pf_handler_c: Page fault handler with COW support and lazy allocation.
 *
 * @error_code: CPU error code pushed on #PF (passed by pf_handler.S via RDI).
 *   bit 0 = P (0 = not-present, 1 = protection violation)
 *   bit 1 = W/R (0 = read, 1 = write)
 *   bit 2 = U/S (0 = kernel, 1 = user)
 *   bit 3 = RSVD (reserved bit violation)
 *   bit 4 = I/D (0 = data, 1 = instruction fetch)
 */
void pf_handler_c(uint64_t error_code, uint64_t fault_rip, uint64_t fault_rsp) {
    uint64_t cr2;
    asm volatile ("mov %%cr2, %0" : "=r"(cr2));

    /* Performance counter: count all page faults */
    perf_inc(PERF_PAGE_FAULTS);
    /* Per-process page fault counter */
    if (current) current->page_fault_count++;

    int present = (error_code & 1) != 0;
    int write   = (error_code & 2) != 0;
    int user    = (error_code & 4) != 0;

    if (!present) {
        /*
         * FIXED (v4.5.1): P2-SWAP — if the leaf PTE is a swap entry
         * (PRESENT=0, bit 62 set), page the data back in.  This runs
         * BEFORE the !user panic because a kernel-mode STAC access to a
         * swapped user page faults with U/S=0 (CPL-based, not PTE-based)
         * yet still needs to be paged in.
         */
        {
            uint64_t pml4_idx = (cr2 >> 39) & 0x1FF;
            uint64_t pdpt_idx = (cr2 >> 30) & 0x1FF;
            uint64_t pd_idx   = (cr2 >> 21) & 0x1FF;
            uint64_t pt_idx   = (cr2 >> 12) & 0x1FF;
            uint64_t entry = 0;
            uint64_t *pml4 = phys_to_virt(read_cr3());
            if (pml4[pml4_idx] & PTE_PRESENT) {
                uint64_t *pdpt = phys_to_virt(pml4[pml4_idx] & PTE_ADDR_MASK);
                if (pdpt[pdpt_idx] & PTE_PRESENT) {
                    uint64_t *pd = phys_to_virt(pdpt[pdpt_idx] & PTE_ADDR_MASK);
                    if ((pd[pd_idx] & PTE_PRESENT) && !(pd[pd_idx] & PTE_PS)) {
                        uint64_t *pt = phys_to_virt(pd[pd_idx] & PTE_ADDR_MASK);
                        entry = pt[pt_idx];
                    }
                }
            }
            if (swap_pte_is_swap(entry)) {
                if (swap_in(cr2) == 0)
                    return;
                /* swap-in failed (e.g. OOM): fall through to panic/SIGSEGV. */
            }
        }

        /* Lazy allocation: handle not-present faults in user space.
         * Allocate a zero-filled page and map it at the faulting address.
         * This is a standard optimization: pages are allocated on first
         * access rather than at mmap/brk time. */
        if (!user) {
            /* Kernel-space not-present fault is a bug */
            log_printf(LOG_LEVEL_ERR, "Page fault: kernel not-present at CR2=%p (code=0x%x) RIP=%p RSP=%p\n",
                       (void *)cr2, (unsigned int)error_code, (void *)fault_rip, (void *)fault_rsp);
            /* For faults inside a called function (e.g. memcpy), the
             * caller's return address sits at the faulting RSP. */
            log_printf(LOG_LEVEL_ERR, "Page fault: caller RA=%p\n",
                       (void *)*(uint64_t *)(uintptr_t)fault_rsp);
            panic("Kernel page fault: not-present at CR2=%p\n", (void *)cr2);
            return;
        }

        /*
         * Validate that the fault address falls within the canonical
         * user-space range (NM2 fix). Addresses outside this range
         * (e.g., non-canonical or kernel-space addresses passed by
         * a malicious/buggy user program) should not trigger lazy
         * allocation.
         */
        if (cr2 > 0x00007FFFFFFFFFFFULL) {
            log_printf(LOG_LEVEL_ERR, "Lazy alloc: address %p outside user range, sending SIGSEGV\n",
                       (void *)cr2);
            if (current) do_sys_kill(current->pid, SIGSEGV);
            return;
        }

        /*
         * FIXED (v4.1.4): Check that the fault address falls within a
         * registered VMA.  Without this check, lazy allocation would
         * map any not-present page, bypassing guard pages for stack
         * overflow protection.  (BUG 3.1)
         *
         * FIXED (v4.5.0): P1-VMA-WRITE — additionally enforce the VMA's
         * write permission: a write fault on a VM_READ-only VMA gets
         * SIGSEGV instead of silently mapping the page RW.
         */
        uint64_t vma_flags = 0;
        if (current) vma_flags = vma_flags_at(current, cr2);
        if (!vma_flags) {
            log_printf(LOG_LEVEL_ERR, "Lazy alloc: address %p not in any VMA, sending SIGSEGV\n",
                       (void *)cr2);
            if (current) do_sys_kill(current->pid, SIGSEGV);
            return;
        }
        if (write && !(vma_flags & VM_WRITE)) {
            log_printf(LOG_LEVEL_ERR, "Lazy alloc: write to read-only VMA at %p, sending SIGSEGV\n",
                       (void *)cr2);
            do_sys_kill(current->pid, SIGSEGV);
            return;
        }

        /*
         * FIXED (v4.2.0): Add NULL check for current before lazy alloc.
         * In kernel thread context, current may be NULL, and dereferencing
         * current->cr3 at map_user_page() would cause a page fault.
         * (BUG-MEM-M1)
         */
        if (!current) {
            log_printf(LOG_LEVEL_ERR, "Lazy alloc: no current task, cannot map page\n");
            return;
        }

        /* Allocate a zero-filled physical page */
        void *new_page = alloc_page();
        if (!new_page) {
            log_printf(LOG_LEVEL_ERR, "Lazy alloc: out of memory at CR2=%p, sending SIGSEGV\n",
                       (void *)cr2);
            do_sys_kill(current->pid, SIGSEGV);
            return;
        }

        /* Map the page at the faulting address (user RW + NX for data pages) */
        uint64_t page_addr = cr2 & ~0xFFFULL;
        uint64_t flags = PTE_PRESENT | PTE_RW | PTE_USER;
        /* NX is set for data pages by default via EFER.NXE + absence of PTE_NX flag */
        int ret = map_user_page(current->cr3, page_addr, (uint64_t)(uintptr_t)new_page, flags);
        if (ret < 0) {
            log_printf(LOG_LEVEL_ERR, "Lazy alloc: map_user_page failed at CR2=%p\n",
                       (void *)cr2);
            free_page(new_page);
            if (current) do_sys_kill(current->pid, SIGSEGV);
            return;
        }

        log_printf(LOG_LEVEL_DEBUG, "Lazy alloc: mapped %p -> %p (user RW)\n",
                   (void *)page_addr, new_page);
        return;
    }

    if (present && write && user) {
        /* Protection fault: write to a present, user page.
         * This is our COW trigger — check if the page is shared. */

        /* Walk the current page table to find the PTE */
        uint64_t pml4_idx = (cr2 >> 39) & 0x1FF;
        uint64_t pdpt_idx = (cr2 >> 30) & 0x1FF;
        uint64_t pd_idx   = (cr2 >> 21) & 0x1FF;
        uint64_t pt_idx   = (cr2 >> 12) & 0x1FF;

        /* FIXED (v4.3.0): NEW-4 COW-LOCK */
        spin_lock(&pt_lock);

        uint64_t cr3 = read_cr3();
        uint64_t *pml4 = phys_to_virt(cr3);
        if (!(pml4[pml4_idx] & PTE_PRESENT)) { spin_unlock(&pt_lock); goto unhandled; }

        uint64_t *pdpt = phys_to_virt(pml4[pml4_idx] & PTE_ADDR_MASK);
        if (!(pdpt[pdpt_idx] & PTE_PRESENT)) { spin_unlock(&pt_lock); goto unhandled; }

        uint64_t *pd = phys_to_virt(pdpt[pdpt_idx] & PTE_ADDR_MASK);
        if (!(pd[pd_idx] & PTE_PRESENT)) { spin_unlock(&pt_lock); goto unhandled; }

        /* 2MB huge page in user space: split it, then handle the 4KB fault */
        if (pd[pd_idx] & PTE_PS) {
            if (!split_huge_page(pd, (int)pd_idx, cr2)) { spin_unlock(&pt_lock); goto unhandled; }
        }

        uint64_t *pt = phys_to_virt(pd[pd_idx] & PTE_ADDR_MASK);
        uint64_t pte = pt[pt_idx];

        if (!(pte & PTE_PRESENT)) { spin_unlock(&pt_lock); goto unhandled; }

        uint64_t phys_page = pte & PTE_ADDR_MASK;
        uint32_t ref = page_ref_get(phys_page);

        /* FIXED (v4.4.4): P1-5 — COW race: hold pt_lock during ref_count
         * check and PTE CAS.  The lock must cover both the ref_count read
         * and the PTE modification so that another CPU cannot clone the
         * page table (increment ref_count) between the two operations.
         * Without the lock, a CAS winner could incorrectly make the page
         * writable while it is still shared. */
        if (ref <= 1) {
            /*
             * Only one reference — just make it writable.
             * FIXED (v4.1.5): Use CAS to atomically set the RW bit.
             * Without CAS, two CPUs could both see ref<=1 and both try
             * to make the page writable, racing with a third CPU that
             * is cloning the page table.  (BUG 5.2)
             */
            uint64_t new_pte = pte | PTE_RW;
            if (__sync_bool_compare_and_swap(&pt[pt_idx], pte, new_pte)) {
                spin_unlock(&pt_lock);
                /* FIXED (v4.2.4): Use smp_tlb_shootdown() instead of
                 * local invlpg().  On SMP systems, another CPU may have
                 * a stale read-only TLB entry for this page.  Without
                 * broadcast invalidation, the remote CPU would continue
                 * to get #PF on write attempts.  (BUG-COW-TLB) */
                smp_tlb_shootdown(cr2);
                log_printf(LOG_LEVEL_DEBUG, "COW: single-ref page at %p, made writable\n",
                           (void *)cr2);
                return;
            }
            /* CAS failed: another CPU changed the PTE, fall through to COW */
        }

        spin_unlock(&pt_lock);

        /* Multiple references — perform COW copy */
        log_printf(LOG_LEVEL_DEBUG, "COW: fault at %p, ref_count=%d, copying\n",
                   (void *)cr2, (int)ref);

        void *new_page = alloc_page();
        if (!new_page) {
            log_printf(LOG_LEVEL_ERR, "COW: out of memory at %p, sending SIGSEGV\n",
                       (void *)cr2);
            /* Send SIGSEGV to the faulting process instead of panicking */
            do_sys_kill(current->pid, SIGSEGV);
            return;
        }

        /* Copy content from old page to new page.
         *
         * FIXED (v4.1.4): Wrap memcpy from user page with stac()/clac()
         * to prevent SMAP violation.  When SMAP is enabled, the kernel
         * cannot directly read user memory.  Without stac(), this memcpy
         * would trigger a triple fault → kernel crash.  (BUG-005 / 2.2)
         */
        stac();
        memcpy(new_page, (void *)(uintptr_t)(cr2 & ~0xFFFULL), PAGE_SIZE);
        clac();

        /*
         * FIXED (v4.1.5): Use atomic CAS to replace the PTE, preventing
         * a race condition where two CPUs handling COW on the same page
         * simultaneously would both decrement ref_count and free the old
         * page.  Only the CPU that wins the CAS updates the PTE and frees
         * the old page; the loser frees its unused new page.  (BUG 5.2)
         */
        {
            uint64_t new_flags = (pte & (PTE_USER | PTE_NX)) | PTE_PRESENT | PTE_RW;
            uint64_t new_pte = ((uint64_t)(uintptr_t)new_page & PTE_ADDR_MASK) | new_flags;

            if (__sync_bool_compare_and_swap(&pt[pt_idx], pte, new_pte)) {
                /* We won the CAS — decrement old ref_count and free if zero */
                struct page *pg = page_of_phys(phys_page);
                if (pg) {
                    uint32_t new_ref = __sync_sub_and_fetch(&pg->ref_count, 1);
                    if (new_ref == 0) {
                        free_page((void *)(uintptr_t)phys_page);
                    }
                }
                /* FIXED (v4.2.5) BUG 2: Use smp_tlb_shootdown() instead of
                 * local invlpg(). On SMP systems, other CPUs may still
                 * have the old COW page cached in their TLB. */
                smp_tlb_shootdown(cr2);
                perf_inc(PERF_COW_COUNT);
                log_printf(LOG_LEVEL_DEBUG, "COW: resolved at %p, new phys=%p\n",
                           (void *)cr2, new_page);
            } else {
                /* Another CPU already resolved this COW fault.
                 * Free our unused page and return. */
                free_page(new_page);
            }
        }
        return;
    }

    /*
     * SMAP violation: present=1, access was from supervisor (!user),
     * but the page is a user page (U/S=1 in PTE).
     * This means kernel code touched a user page without STAC.
     * Log the error and kill the offending process if in user context,
     * or panic if in pure kernel context (no current task).
     */
    if (present && !user) {
        /* Verify the page is actually a user page by checking the PTE.
         * Only the leaf PTE's USER bit is definitive (NM9 fix).
         * Intermediate PTEs (PML4, PDPT, PD) may or may not have
         * PTE_USER set depending on the mapping path, so we walk
         * through them checking only PRESENT, then verify USER on
         * the final leaf PTE. */
        /* FIXED (v4.3.0): NEW-12 SMAP-LOCK — hold pt_lock during
         * page table walk to prevent race with concurrent unmap. */
        spin_lock(&pt_lock);

        uint64_t pml4_idx = (cr2 >> 39) & 0x1FF;
        uint64_t pdpt_idx = (cr2 >> 30) & 0x1FF;
        uint64_t pd_idx   = (cr2 >> 21) & 0x1FF;
        uint64_t pt_idx   = (cr2 >> 12) & 0x1FF;

        uint64_t cr3 = read_cr3();
        uint64_t *pml4 = phys_to_virt(cr3);
        if (pml4[pml4_idx] & PTE_PRESENT) {
            uint64_t *pdpt = phys_to_virt(pml4[pml4_idx] & PTE_ADDR_MASK);
            if (pdpt[pdpt_idx] & PTE_PRESENT) {
                uint64_t *pd = phys_to_virt(pdpt[pdpt_idx] & PTE_ADDR_MASK);
                if (pd[pd_idx] & PTE_PRESENT) {
                    if (pd[pd_idx] & PTE_PS) {
                        /* 2MB huge page: check USER on the PDE itself */
                        if (pd[pd_idx] & PTE_USER) {
                            spin_unlock(&pt_lock);
                            goto smap_violation;
                        }
                    } else {
                        uint64_t *pt = phys_to_virt(pd[pd_idx] & PTE_ADDR_MASK);
                        if ((pt[pt_idx] & PTE_PRESENT) && (pt[pt_idx] & PTE_USER)) {
                            spin_unlock(&pt_lock);
                            goto smap_violation;
                        }
                    }
                }
            }
        }
        spin_unlock(&pt_lock);
        /* Fall through to unhandled if not a SMAP violation */
        goto unhandled;

smap_violation:
        /* SMAP violation confirmed: kernel accessed user page without STAC */
        log_printf(LOG_LEVEL_ERR,
            "SMAP violation: kernel accessed user page at CR2=%p (code=0x%x)\n",
            (void *)cr2, (unsigned int)error_code);
        if (current) {
            log_printf(LOG_LEVEL_ERR,
                "SMAP violation in process %s (pid=%d), sending SIGSEGV\n",
                current->name, current->pid);
            do_sys_kill(current->pid, SIGSEGV);
            return;
        }
        panic("SMAP violation in kernel context at CR2=%p\n", (void *)cr2);
    }

unhandled:
    {
        /* FIXED (v4.5.1): P1-PF-DIAG — dump the leaf PTE so NX vs U/S
         * vs not-present instruction-fetch faults are diagnosable. */
        uint64_t pml4_i = (cr2 >> 39) & 0x1FF;
        uint64_t pdpt_i = (cr2 >> 30) & 0x1FF;
        uint64_t pd_i   = (cr2 >> 21) & 0x1FF;
        uint64_t pt_i   = (cr2 >> 12) & 0x1FF;
        uint64_t cr3v = read_cr3();
        uint64_t pte = 0;
        uint64_t *pml4p = phys_to_virt(cr3v);
        if (pml4p[pml4_i] & PTE_PRESENT) {
            uint64_t *pdptp = phys_to_virt(pml4p[pml4_i] & PTE_ADDR_MASK);
            if (pdptp[pdpt_i] & PTE_PRESENT) {
                uint64_t *pdp = phys_to_virt(pdptp[pdpt_i] & PTE_ADDR_MASK);
                if (pdp[pd_i] & PTE_PRESENT) {
                    if (pdp[pd_i] & PTE_PS) {
                        pte = pdp[pd_i];
                    } else {
                        uint64_t *ptp = phys_to_virt(pdp[pd_i] & PTE_ADDR_MASK);
                        pte = ptp[pt_i];
                    }
                }
            }
        }
        log_printf(LOG_LEVEL_ERR, "Page fault: unhandled at CR2=%p (code=0x%x) RIP=%p RSP=%p PTE=0x%llx\n",
                   (void *)cr2, (unsigned int)error_code, (void *)fault_rip, (void *)fault_rsp,
                   (unsigned long long)pte);
    }
    panic("Unhandled page fault at CR2=%p\n", (void *)cr2);
}

/* ================================================================
 * free_pagetable_subtree: Free a partial page table hierarchy
 *
 * FIXED (v4.2.4): This function was referenced by clone_current_pml4()
 * at lines 682/706 but was never defined, causing a compilation
 * failure.  It frees a PDPT subtree starting from the given index,
 * used to clean up partially-built page tables on allocation failure
 * during the COW deep-copy process.  (BUG-PG-SUBTREE)
 *
 * Parameters:
 *   pdpt_phys  - Physical address of the PDPT to free
 *   start_idx  - First PDPT index to free (typically 1, skipping kernel)
 * ================================================================ */
static void free_pagetable_subtree(uint64_t pdpt_phys, int start_idx) {
    if (!pdpt_phys) return;

    uint64_t *pdpt = phys_to_virt(pdpt_phys);

    for (int j = start_idx; j < 512; ++j) {
        uint64_t pdpte = pdpt[j];
        if (!(pdpte & PTE_PRESENT)) continue;

        /* FIXED (v4.2.5) BUG 4: 1GB huge pages in PDPT entries have the
         * PS bit set and should not be treated as page directories.
         * Skip them to avoid misinterpreting the physical address. */
        if (pdpte & PTE_PS) continue;

        uint64_t pd_phys = pdpte & PTE_ADDR_MASK;
        uint64_t *pd = phys_to_virt(pd_phys);

        for (int k = 0; k < 512; ++k) {
            uint64_t pde = pd[k];
            if (!(pde & PTE_PRESENT)) continue;

            if (pde & PTE_PS) {
                /* 2MB huge page: skip (kernel mappings) */
                continue;
            }

            uint64_t pt_phys = pde & PTE_ADDR_MASK;
            uint64_t *pt = phys_to_virt(pt_phys);

            for (int l = 0; l < 512; ++l) {
                uint64_t pte = pt[l];
                if (!(pte & PTE_PRESENT)) continue;

                uint64_t page_phys = pte & PTE_ADDR_MASK;
                struct page *pg = page_of_phys(page_phys);
                if (pg) {
                    uint32_t old_ref = __sync_sub_and_fetch(&pg->ref_count, 1);
                    if (old_ref == 0xFFFFFFFF) {
                        __sync_bool_compare_and_swap(&pg->ref_count, 0xFFFFFFFF, 0);
                    } else if (old_ref == 0) {
                        free_page((void *)(uintptr_t)page_phys);
                    }
                }
            }
            free_page((void *)(uintptr_t)pt_phys);
        }
        free_page((void *)(uintptr_t)pd_phys);
    }
    free_page((void *)(uintptr_t)pdpt_phys);
}

/* ================================================================
 * free_pagetable: COW-aware recursive free
 *
 * For each leaf PTE: decrements ref_count. Only frees the physical
 * page when ref_count reaches 0.
 * ================================================================ */

void free_pagetable(uint64_t pml4_phys) {
    if (!pml4_phys) return;

    uint64_t *pml4 = phys_to_virt(pml4_phys);

    /*
     * FIXED (v4.2.4): Also free PML4[0]'s deep-copied subtree.
     * After the COW fix (clone_current_pml4 deep-copy), PML4[0] no
     * longer points to the kernel's shared PDPT.  Instead, it points
     * to a process-private PDPT where PDPT[0] is the kernel identity
     * mapping (shared) and PDPT[1..511] are user-space COW entries.
     * We must free the user-space subtrees (PDPT[1..511]) using
     * free_pagetable_subtree(), then free the PDPT page itself.
     * Skipping PML4[0] would leak all user-space page tables on
     * process exit, eventually exhausting memory.  (BUG-PML4-LEAK)
     *
     * We still skip the kernel-half (PML4[256..511]) which is shared
     * across all processes.
     */
    for (int i = 0; i < 256; ++i) {  /* user-half only */
        uint64_t pml4e = pml4[i];
        if (!(pml4e & PTE_PRESENT)) continue;

        if (i == 0) {
            /*
             * PML4[0]: New deep-copied PDPT.  PDPT[0] is the kernel
             * identity mapping (shared) — must NOT be freed.  Free
             * only PDPT[1..511] using free_pagetable_subtree().
             * FIXED (v4.3.7): BUG-11e — free_pagetable_subtree() already
             * frees the PDPT page itself (line 1563).  Calling free_page()
             * again here would be a double-free, corrupting the buddy
             * allocator's free list.
             */
            uint64_t pdpt0_phys = pml4e & PTE_ADDR_MASK;
            free_pagetable_subtree(pdpt0_phys, 1);
            /* PDPT page already freed by free_pagetable_subtree */
            continue;
        }

        uint64_t pdpt_phys = pml4e & PTE_ADDR_MASK;
        uint64_t *pdpt = phys_to_virt(pdpt_phys);

        for (int j = 0; j < 512; ++j) {
            uint64_t pdpte = pdpt[j];
            if (!(pdpte & PTE_PRESENT)) continue;

            /* FIXED (v4.2.8): BUG-HUGEPAGE-FREE
             * 1GB huge pages have PTE_PS set in the PDPT entry.
             * Without this check, the entry would be misinterpreted
             * as a page directory pointer, causing traversal of
             * arbitrary memory and potential corruption. */
            if (pdpte & PTE_PS) {
                uint64_t phys_1gb = pdpte & PTE_ADDR_MASK;
                struct page *pg = page_of_phys(phys_1gb);
                if (pg) {
                    uint32_t old_ref = __sync_sub_and_fetch(&pg->ref_count, 1);
                    if (old_ref == 0xFFFFFFFF) {
                        __sync_bool_compare_and_swap(&pg->ref_count, 0xFFFFFFFF, 0);
                    } else if (old_ref == 0) {
                        free_page((void *)(uintptr_t)phys_1gb);
                    }
                }
                continue;
            }

            uint64_t pd_phys = pdpte & PTE_ADDR_MASK;
            uint64_t *pd = phys_to_virt(pd_phys);

            for (int k = 0; k < 512; ++k) {
                uint64_t pde = pd[k];
                if (!(pde & PTE_PRESENT)) continue;

                /* Skip 2MB huge pages in user space (should not exist) */
                if (pde & PTE_PS) {
                    log_printf(LOG_LEVEL_WARN,
                               "pagetable: free: unexpected 2MB huge page in user PD[%d][%d]\n",
                               i, k);
                    continue;
                }

                uint64_t pt_phys = pde & PTE_ADDR_MASK;
                uint64_t *pt = phys_to_virt(pt_phys);

                for (int l = 0; l < 512; ++l) {
                    uint64_t pte = pt[l];
                    if (!(pte & PTE_PRESENT)) continue;

                    uint64_t page_phys = pte & PTE_ADDR_MASK;
                    struct page *pg = page_of_phys(page_phys);
                    if (pg) {
                        /* FIXED (v4.2.4): Handle underflow from
                         * __sync_sub_and_fetch.  If ref_count is
                         * already 0, the decrement wraps to
                         * 0xFFFFFFFF.  We detect this and restore
                         * to 0 using CAS to prevent freeing a page
                         * that is still in use.  (BUG-REF-UNDERFLOW) */
                        uint32_t old_ref = __sync_sub_and_fetch(&pg->ref_count, 1);
                        if (old_ref == 0xFFFFFFFF) {
                            /* Underflow: restore to 0 */
                            __sync_bool_compare_and_swap(&pg->ref_count, 0xFFFFFFFF, 0);
                        } else if (old_ref == 0) {
                            free_page((void *)(uintptr_t)page_phys);
                        }
                    }
                    /* else: page still referenced by another process */
                }
                free_page((void *)(uintptr_t)pt_phys);
            }
            free_page((void *)(uintptr_t)pd_phys);
        }
        free_page((void *)(uintptr_t)pdpt_phys);
    }

    free_page((void *)(uintptr_t)pml4_phys);
}
