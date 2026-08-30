/*
 * swap.c - Swap subsystem (anonymous page swapping, first revision)
 *
 * Backing store is a reserved in-kernel block (SWAP_SLOTS pages),
 * swapped synchronously with memcpy.  See swap.h for the PTE encoding
 * and swap-out policy.
 *
 * Locking: a single swap_lock serialises slot allocation and PTE
 * rewrite.  swap_in() uses the raw alloc_pages(0) (NOT alloc_page()) to
 * avoid re-entering the swap-out path and deadlocking on swap_lock.
 */
#include "swap.h"
#include "mem.h"
#include "pagetable.h"
#include "sched.h"
#include "mcs_lock.h"
#include "smp.h"       /* smp_tlb_shootdown */
#include "include/log.h"
#include <string.h>

static uint8_t   *swap_base = NULL;   /* SWAP_SLOTS pages of backing store */
static uint64_t   swap_bitmap = 0;    /* 1 bit per slot; 1 = in use */
static spinlock_t swap_lock = {0};    /* MCS lock; 0 == unlocked */

int swap_init(void) {
    void *mem = alloc_pages(SWAP_SLOT_ORDER);
    if (!mem) {
        log_printf(LOG_LEVEL_WARN, "swap: cannot reserve backing store, swap disabled\n");
        swap_base = NULL;
        return -1;
    }
    swap_base = (uint8_t *)mem;
    swap_bitmap = 0;
    log_printf(LOG_LEVEL_INFO, "swap: %u slots ready (%u KiB backing store)\n",
               (unsigned)SWAP_SLOTS, (unsigned)((SWAP_SLOTS * 4096) / 1024));
    return 0;
}

static int swap_slot_alloc(void) {
    for (int i = 0; i < (int)SWAP_SLOTS; i++) {
        if (!(swap_bitmap & (1ULL << i))) {
            swap_bitmap |= (1ULL << i);
            return i;
        }
    }
    return -1;
}

static void swap_slot_free(int idx) {
    if (idx >= 0 && idx < (int)SWAP_SLOTS)
        swap_bitmap &= ~(1ULL << idx);
}

/* Locate the leaf PTE for vaddr in current's page table.  Returns the
 * PT pointer (caller updates *idx) or NULL if not reachable as a 4K page. */
static uint64_t *swap_locate_pte(uint64_t vaddr, int *out_idx) {
    uint64_t pml4_idx = (vaddr >> 39) & 0x1FF;
    uint64_t pdpt_idx = (vaddr >> 30) & 0x1FF;
    uint64_t pd_idx   = (vaddr >> 21) & 0x1FF;
    uint64_t pt_idx   = (vaddr >> 12) & 0x1FF;

    uint64_t *pml4 = phys_to_virt(current->cr3);
    if (!(pml4[pml4_idx] & PTE_PRESENT)) return NULL;
    uint64_t *pdpt = phys_to_virt(pml4[pml4_idx] & PTE_ADDR_MASK);
    if (!(pdpt[pdpt_idx] & PTE_PRESENT)) return NULL;
    uint64_t *pd = phys_to_virt(pdpt[pdpt_idx] & PTE_ADDR_MASK);
    if (!(pd[pd_idx] & PTE_PRESENT)) return NULL;
    if (pd[pd_idx] & PTE_PS) return NULL;   /* 2MB huge page: skip */
    uint64_t *pt = phys_to_virt(pd[pd_idx] & PTE_ADDR_MASK);
    *out_idx = (int)pt_idx;
    return pt;
}

/* Swap out the page referenced by pt[pt_idx] if it is swappable. */
static int swap_try_pte(uint64_t *pt, int pt_idx, uint64_t vaddr) {
    uint64_t pte = pt[pt_idx];
    if (!(pte & PTE_PRESENT)) return 0;
    if (!(pte & PTE_USER))    return 0;   /* user pages only */
    if (!(pte & PTE_RW))      return 0;   /* writable anonymous pages only */

    uint64_t pa = pte & PTE_ADDR_MASK;
    struct page *pg = get_page_struct(pa);
    if (!pg || pg->ref_count != 2) return 0;   /* single mapping only (no COW share) */

    /* Reject shared memory and stack VMAs. */
    uint64_t vflags = vma_flags_at(current, vaddr);
    if (!vflags) return 0;                 /* not in a VMA */
    if (vflags & VM_SHM) return 0;
    if (vflags & VM_GROWSDOWN) return 0;

    int slot = swap_slot_alloc();
    if (slot < 0) return 0;

    /* Copy the page contents to the backing store (physical page is
     * identity-mapped, so no STAC is needed). */
    memcpy(swap_base + (size_t)slot * PAGE_SIZE, (void *)(uintptr_t)pa, PAGE_SIZE);

    /* Encode the swap entry into the PTE and free the physical page.
     * PTE_USER is preserved so a later fault reads as a user fault. */
    pt[pt_idx] = PTE_SWAP_MARK | ((uint64_t)slot << PTE_SWAP_SLOT_SHIFT) | PTE_USER;
    smp_tlb_shootdown(vaddr);
    free_page((void *)(uintptr_t)pa);

    return 1;
}

int swap_out_vaddr(uint64_t vaddr) {
    if (!swap_base || !current || !current->cr3) return 0;
    vaddr &= ~(uint64_t)(PAGE_SIZE - 1);

    spin_lock(&swap_lock);
    int idx = 0;
    uint64_t *pt = swap_locate_pte(vaddr, &idx);
    int swapped = 0;
    if (pt) swapped = swap_try_pte(pt, idx, vaddr);
    spin_unlock(&swap_lock);
    return swapped;
}

int swap_out_any(void) {
    if (!swap_base || !current || !current->cr3) return 0;

    spin_lock(&swap_lock);

    int swapped = 0;
    uint64_t *pml4 = phys_to_virt(current->cr3);

    for (int i = 0; i < 256 && !swapped; i++) {
        if (!(pml4[i] & PTE_PRESENT)) continue;
        uint64_t *pdpt = phys_to_virt(pml4[i] & PTE_ADDR_MASK);
        int j_start = (i == 0) ? 1 : 0;   /* PML4[0].PDPT[0] is kernel identity map */
        for (int j = j_start; j < 512 && !swapped; j++) {
            if (!(pdpt[j] & PTE_PRESENT)) continue;
            if (pdpt[j] & PTE_PS) continue;
            uint64_t *pd = phys_to_virt(pdpt[j] & PTE_ADDR_MASK);
            for (int k = 0; k < 512 && !swapped; k++) {
                if (!(pd[k] & PTE_PRESENT)) continue;
                if (pd[k] & PTE_PS) continue;
                uint64_t *pt = phys_to_virt(pd[k] & PTE_ADDR_MASK);
                for (int l = 0; l < 512; l++) {
                    if (!(pt[l] & PTE_PRESENT)) continue;
                    uint64_t vaddr = ((uint64_t)i << 39) | ((uint64_t)j << 30) |
                                     ((uint64_t)k << 21) | ((uint64_t)l << 12);
                    if (swap_try_pte(pt, l, vaddr)) { swapped = 1; break; }
                }
            }
        }
    }

    spin_unlock(&swap_lock);
    return swapped;
}

int swap_in(uint64_t vaddr) {
    if (!swap_base || !current || !current->cr3) return -1;
    vaddr &= ~(uint64_t)(PAGE_SIZE - 1);

    spin_lock(&swap_lock);

    int idx = 0;
    uint64_t *pt = swap_locate_pte(vaddr, &idx);
    if (!pt) { spin_unlock(&swap_lock); return -1; }

    uint64_t pte = pt[idx];
    if (!swap_pte_is_swap(pte)) { spin_unlock(&swap_lock); return -1; }
    uint64_t slot = (pte & PTE_SWAP_INDEX_MASK) >> PTE_SWAP_SLOT_SHIFT;
    if (slot >= SWAP_SLOTS || !(swap_bitmap & (1ULL << slot))) {
        spin_unlock(&swap_lock); return -1;
    }

    /* Raw alloc (no swap-out re-entry) to avoid swap_lock deadlock. */
    void *new_page = alloc_pages(0);
    if (!new_page) { spin_unlock(&swap_lock); return -1; }

    memcpy(new_page, swap_base + slot * PAGE_SIZE, PAGE_SIZE);

    pt[idx] = ((uint64_t)(uintptr_t)new_page & PTE_ADDR_MASK) |
              PTE_PRESENT | PTE_RW | PTE_USER | PTE_NX;
    swap_slot_free((int)slot);
    smp_tlb_shootdown(vaddr);

    spin_unlock(&swap_lock);
    return 0;
}

void swap_get_stats(uint64_t *total, uint64_t *used) {
    uint64_t u = 0;
    for (int i = 0; i < (int)SWAP_SLOTS; i++)
        if (swap_bitmap & (1ULL << i)) u++;
    if (total) *total = SWAP_SLOTS;
    if (used)  *used  = u;
}
