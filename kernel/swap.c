/*
 * swap.c - Swap subsystem (anonymous page swapping)
 *
 * See swap.h for the honest scope of this implementation: the backing store
 * is a small kernel-RAM block (64 pages), swapped synchronously with memcpy.
 * It is an OOM-relief valve, not a real disk swap.
 *
 * Locking (FIXED (v4.6.0): RPT-§5.3):
 *   - swap_lock protects the slot bitmap and the backing-store contents
 *     for slot allocation/free, taken with interrupts disabled.
 *   - All leaf-PTE inspection and modification goes through
 *     pagetable_get_pte()/pagetable_replace_pte(), which hold pt_lock, so a
 *     concurrent unmap/mprotect/fork can no longer free the page table
 *     under this file's walk (the old code walked the page tables holding
 *     only swap_lock and wrote through a PT pointer that another CPU could
 *     have released).
 *   - Lock order: swap_lock may be held while calling the pagetable
 *     accessors, but never the reverse (the COW clone path calls
 *     swap_fork_dup() with pt_lock held, and that helper deliberately does
 *     not take swap_lock).
 *
 * Reference protocol (FIXED (v4.6.0): RPT-§4.5): a single-mapping page has
 * ref_count == 1.  swap-out requires exactly that (a COW-shared page must
 * not be swapped out), and it drops the mapping reference through
 * page_ref_dec() instead of freeing the page unconditionally.  swap-in
 * allocates the page with the allocation reference that the new PTE owns.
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
/* FIXED (v4.11.0): P0-5 closure — pages whose mapping reference could not be
 * dropped because the TLB invalidation was not confirmed; leaked on purpose
 * (rate-limited WARN).  Counted, not a queue: the data is already in the swap
 * slot, so only the allocation reference is lost. */
static uint64_t   swap_tlb_leaked;

static inline uint64_t swap_lock_irqsave(void) {
    uint64_t flags = mcs_irq_save();
    spin_lock(&swap_lock);
    return flags;
}

static inline void swap_unlock_irqrestore(uint64_t flags) {
    spin_unlock(&swap_lock);
    mcs_irq_restore(flags);
}

int swap_init(void) {
    void *mem = alloc_pages(SWAP_SLOT_ORDER);
    if (!mem) {
        log_printf(LOG_LEVEL_WARN, "swap: cannot reserve backing store, swap disabled\n");
        swap_base = NULL;
        return -1;
    }
    swap_base = (uint8_t *)mem;
    swap_bitmap = 0;
    log_printf(LOG_LEVEL_INFO, "swap: %u slots ready (%u KiB RAM-backed, NOT a disk swap)\n",
               (unsigned)SWAP_SLOTS, (unsigned)((SWAP_SLOTS * 4096) / 1024));
    return 0;
}

/* ---------------------------------------------------------------- slots */

static int swap_slot_alloc_locked(void) {
    for (int i = 0; i < (int)SWAP_SLOTS; i++) {
        if (!(swap_bitmap & (1ULL << i))) {
            swap_bitmap |= (1ULL << i);
            return i;
        }
    }
    return -1;
}

static void swap_slot_free_locked(int idx) {
    if (idx >= 0 && idx < (int)SWAP_SLOTS)
        swap_bitmap &= ~(1ULL << idx);
}

static void swap_slot_free(int idx) {
    uint64_t irq = swap_lock_irqsave();
    swap_slot_free_locked(idx);
    swap_unlock_irqrestore(irq);
}

/* FIXED (v4.7.0): release the slot encoded in a swap PTE.
 *
 * Process teardown walks the leaf PTEs and used to skip every non-present
 * entry, including swap entries, so each "swap out -> exit" cycle leaked
 * its slot.  With SWAP_SLOTS = 64 the subsystem died after 64 cycles.
 * pagetable.c calls this for every swap PTE it finds. */
void swap_slot_release_pte(uint64_t pte) {
    if (!swap_pte_is_swap(pte)) return;
    int idx = (int)((pte & PTE_SWAP_INDEX_MASK) >> PTE_SWAP_SLOT_SHIFT);
    swap_slot_free(idx);
}

/* ------------------------------------------------------------- swap out */

/* Try to swap out the page mapped at @vaddr.  Caller holds no locks. */
static int swap_try_pte(uint64_t vaddr) {
    if (!swap_base || !current || !current->cr3) return 0;

    /*
     * Inspect the leaf PTE through the pt_lock-protected accessor.  It
     * returns a swap entry unchanged; a nonzero result without PRESENT is
     * therefore either a swap entry (skip) or garbage from a racing swap.
     */
    uint64_t pte = pagetable_get_pte(current->cr3, vaddr);
    if (!(pte & PTE_PRESENT)) return 0;   /* hole, huge page or swap entry */
    if (!(pte & PTE_USER))    return 0;   /* kernel pages only */
    if (!(pte & PTE_RW))      return 0;   /* only writable anonymous data */

    uint64_t pa = pte & PTE_ADDR_MASK;
    /* FIXED (v4.6.0): RPT-§5.3 — under the unified protocol a page with a
     * single mapping has ref_count == 1 (the allocation reference).  The old
     * hard-coded `ref_count != 2` was based on map_page adding a second
     * reference, so after the first swap-in the page could never be swapped
     * out again. */
    if (page_ref_count(pa) != 1) return 0;

    /* Reject shared memory and the stack. */
    uint64_t vflags = vma_flags_at(current, vaddr);
    if (!vflags) return 0;                        /* not in a VMA */
    if (vflags & (VM_SHM | VM_GROWSDOWN)) return 0;
    /* FIXED (v4.13.0): AUDIT-P1-7 — only anonymous private pages are
     * swappable.  A file-backed MAP_SHARED VMA (vm_file/vm_shared set) has
     * no write-back path out of the swap slot, so swapping it out silently
     * lost dirty data. */
    if (!vma_is_anonymous_at(current, vaddr)) return 0;

    /* Allocate the slot and copy the page contents.  The page is writable by
     * this process, so a concurrent writer could race with the copy; the
     * window is bounded to one page copy and the PTE is replaced immediately
     * afterwards (documented limitation of this RAM-backed design: there is
     * no per-page lock to pin it). */
    uint64_t irq = swap_lock_irqsave();
    int slot = swap_slot_alloc_locked();
    if (slot < 0) {
        swap_unlock_irqrestore(irq);
        return 0;
    }
    memcpy(swap_base + (size_t)slot * PAGE_SIZE, (void *)(uintptr_t)pa, PAGE_SIZE);

    uint64_t new_flags = PTE_SWAP_USER_FLAG;
    if (pte & PTE_RW) new_flags |= PTE_SWAP_RW_FLAG;
    if (pte & PTE_NX) new_flags |= PTE_SWAP_NX_FLAG;
    uint64_t swap_pte = PTE_SWAP_MARK |
                        ((uint64_t)slot << PTE_SWAP_SLOT_SHIFT) | new_flags;
    swap_unlock_irqrestore(irq);

    /* Commit the PTE replacement under pt_lock.  If the PTE changed while we
     * were copying (fork COW, unmap, another COW), the replacement fails and
     * nothing is lost: we just release the slot and leave the page alone. */
    if (!pagetable_replace_pte(current->cr3, vaddr, pte, swap_pte)) {
        swap_slot_free(slot);
        return 0;
    }

    /*
     * FIXED (v4.11.0): P0-5 (a6 cross-scope closure) — confirm the TLB
     * invalidation BEFORE dropping the mapping reference.
     *
     * pagetable_replace_pte() performs a single-page shootdown but only
     * returns "PTE replaced" — the confirmed/unconfirmed status of that
     * shootdown is discarded, and the old code then page_ref_dec()d
     * unconditionally.  On the two give-up paths (TLB mailbox busy, ACK
     * timeout) a remote CPU may still translate @vaddr to @pa; handing @pa
     * back to the buddy allocator while that stale translation is live is a
     * cross-process UAF (exactly the P0-5 failure mode).
     *
     * Ask the SMP layer for a confirmed invalidation.  The single-page retry
     * is cheap (this path already copied a whole page) and normally
     * succeeds; a full flush is tried as the fallback because it is a
     * superset of the page invalidation, and it also retires other deferred
     * releases.  If even that cannot be confirmed, the page is deliberately
     * LEAKED: it is already replaced by a swap PTE (unreachable from this
     * address space), so leaking one allocation is always preferable to a
     * possible use-after-free.
     */
    {
        struct tlb_flush_fail flush_fail;
        memset(&flush_fail, 0, sizeof(flush_fail));
        int confirmed = (smp_tlb_shootdown_ex(0, vaddr, &flush_fail) == 0);
        if (!confirmed) {
            memset(&flush_fail, 0, sizeof(flush_fail));
            confirmed = (smp_tlb_shootdown_ex(1, 0, &flush_fail) == 0);
        }
        if (!confirmed) {
            swap_tlb_leaked++;
            if (swap_tlb_leaked <= 4 || (swap_tlb_leaked & 0x3F) == 0) {
                log_printf(LOG_LEVEL_WARN,
                           "swap: TLB invalidation unconfirmed (mask=0x%x) at %p; "
                           "leaking page %p instead of freeing it below a live "
                           "remote translation (total leaked=%llu)\n",
                           (unsigned)flush_fail.mask, (void *)(uintptr_t)vaddr,
                           (void *)(uintptr_t)pa,
                           (unsigned long long)swap_tlb_leaked);
            }
            return 1;   /* data is safely in the swap slot; only pa leaks */
        }
    }

    /* Drop this mapping's reference; the page returns to the buddy allocator
     * when it was the last one (it is not: a concurrent clone would have made
     * the replace above fail). */
    (void)page_ref_dec(pa);
    return 1;
}

int swap_out_vaddr(uint64_t vaddr) {
    if (!swap_base || !current || !current->cr3) return 0;
    return swap_try_pte(vaddr & ~(uint64_t)(PAGE_SIZE - 1));
}

int swap_out_any(void) {
    if (!swap_base || !current || !current->cr3) return 0;

    /*
     * FIXED (v4.6.0): RPT-§5.3 — the old scanner walked all three page
     * table levels itself (up to 512^3 checks) and without pt_lock.  Now it
     * asks the pagetable layer for the next mapped user page (a single
     * locked walk) and bounds the number of candidates examined, so an OOM
     * path cannot spend unbounded time deep-scanning the address space.
     */
    uint64_t va = 0;
    int scanned = 0;
    while (scanned < 4096) {
        if (!pagetable_next_user_page(va, &va)) break;
        scanned++;
        if (swap_try_pte(va)) return 1;
        va += PAGE_SIZE;
    }
    return 0;
}

/* -------------------------------------------------------------- swap in */

/*
 * FIXED (v4.15.1): P1-K — return codes:
 *   0  page paged in by this call
 *  -2  lost a race: the PTE is no longer the swap entry we read (another CPU
 *      paged it in first, or it was unmapped/modified).  This is NOT an OOM
 *      and the faulting instruction must simply retry.
 *  -1  genuine failure (OOM / corrupt swap metadata).
 */
int swap_in(uint64_t vaddr) {
    if (!swap_base || !current || !current->cr3) return -1;
    vaddr &= ~(uint64_t)(PAGE_SIZE - 1);

    uint64_t pte = pagetable_get_pte(current->cr3, vaddr);
    if (!swap_pte_is_swap(pte)) return -2;   /* raced: already resolved */

    uint64_t slot = (pte & PTE_SWAP_INDEX_MASK) >> PTE_SWAP_SLOT_SHIFT;
    if (slot >= SWAP_SLOTS) return -1;

    /* Allocate the page that will back the mapping (allocation reference). */
    void *new_page = alloc_pages(0);
    if (!new_page) return -1;

    /* Copy the contents out of the backing store.  Nothing else can consume
     * this slot while the swap PTE exists, but take the lock anyway so the
     * bitmap/backing-store reads are serialised with swap-out. */
    uint64_t irq = swap_lock_irqsave();
    if (!(swap_bitmap & (1ULL << slot))) {
        swap_unlock_irqrestore(irq);
        free_page(new_page);
        log_printf(LOG_LEVEL_ERR, "swap: swap-in of invalid slot %u at %p\n",
                   (unsigned)slot, (void *)(uintptr_t)vaddr);
        return -1;
    }
    memcpy(new_page, swap_base + (size_t)slot * PAGE_SIZE, PAGE_SIZE);

    /* Restore the recorded protection: RW only if it was writable, NX only if
     * it was non-executable.  USER is always set (swap entries only come from
     * user pages). */
    /* FIXED (v4.13.0): AUDIT-P2-6 — honour the USER flag recorded in the
     * swap entry: mprotect(PROT_NONE) clears it (a swapped page must stay
     * inaccessible after page-in). */
    uint64_t restore = PTE_PRESENT;
    if (pte & PTE_SWAP_USER_FLAG) restore |= PTE_USER;
    if (pte & PTE_SWAP_RW_FLAG) restore |= PTE_RW;
    if (pte & PTE_SWAP_NX_FLAG) restore |= PTE_NX;
    uint64_t new_pte = ((uint64_t)(uintptr_t)new_page & PTE_ADDR_MASK) | restore;
    swap_unlock_irqrestore(irq);

    if (!pagetable_replace_pte(current->cr3, vaddr, pte, new_pte)) {
        /* Somebody else paged this address in first (CLONE_VM sibling or a
         * concurrent fault on another CPU).  Our copy is unused and the slot
         * was released by the winner; report "retry", not OOM. */
        free_page(new_page);
        return -2;
    }

    /* We consumed the swap entry: release its slot. */
    swap_slot_free((int)slot);
    return 0;
}

/* ------------------------------------------------- fork of a swapped page */

int swap_fork_dup(uint64_t swap_pte, uint64_t *child_pte_out) {
    if (!child_pte_out) return -1;
    *child_pte_out = 0;
    if (!swap_base || !swap_pte_is_swap(swap_pte)) return -1;

    uint64_t slot = (swap_pte & PTE_SWAP_INDEX_MASK) >> PTE_SWAP_SLOT_SHIFT;
    if (slot >= SWAP_SLOTS) return -1;

    /*
     * Give the child a private, present copy of the page instead of a copy of
     * the swap entry.  Sharing a swap slot between two address spaces is
     * impossible to keep correct: the first process that faults frees the
     * slot, and the other one would then read a reused slot.  A private page
     * also needs no swap_lock (it never touches the bitmap), which keeps the
     * pt_lock -> swap_lock lock order out of the fork path entirely.
     */
    void *page = alloc_pages(0);
    if (!page) return -1;

    uint64_t irq = swap_lock_irqsave();
    memcpy(page, swap_base + (size_t)slot * PAGE_SIZE, PAGE_SIZE);
    swap_unlock_irqrestore(irq);

    uint64_t flags = PTE_PRESENT | PTE_USER;
    if (swap_pte & PTE_SWAP_RW_FLAG) flags |= PTE_RW;
    if (swap_pte & PTE_SWAP_NX_FLAG) flags |= PTE_NX;
    *child_pte_out = ((uint64_t)(uintptr_t)page & PTE_ADDR_MASK) | flags;
    return 0;
}

/* ----------------------------------------------------------- statistics */

void swap_get_stats(uint64_t *total, uint64_t *used) {
    uint64_t irq = swap_lock_irqsave();
    uint64_t u = 0;
    for (int i = 0; i < (int)SWAP_SLOTS; i++)
        if (swap_bitmap & (1ULL << i)) u++;
    swap_unlock_irqrestore(irq);

    if (total) *total = SWAP_SLOTS;
    if (used)  *used  = u;
}
