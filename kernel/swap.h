/*
 * swap.h - Swap subsystem (anonymous page swapping)
 *
 * HONESTY NOTE (v4.6.0): this is NOT a disk-backed swap.  The "backing
 * store" is a single 64-page (256 KiB) kernel-RAM block, swapped to and
 * from with memcpy.  It exists as a bounded, testable OOM-relief mechanism
 * for anonymous user pages; calling it "swap" is only accurate in the sense
 * of "page out to a slower backing area".  Do not expect it to save a
 * system that is genuinely out of memory beyond a few hundred KiB, and do
 * not treat the data as persistent.
 *
 * PTE encoding: when a page is swapped out, its leaf PTE has
 * PRESENT=0, bit 62 (PTE_SWAP_MARK) set, and the swap-slot index in
 * bits 11..3.  The original RW/NX protection bits and the USER bit are
 * stored in the spare low bits so a swapped page keeps its permissions on
 * the way back in (the old code unconditionally restored RW|NX, which
 * silently changed W^X semantics for executable pages and forced every
 * swapped page to be NX).
 *
 * Swap-out policy (conservative, safe): only pages that are
 *   - present + user + writable,
 *   - referenced exactly once (single mapping; COW-shared pages are kept),
 *   - anonymous (no backing file, not shared memory, not the stack),
 *   - outside the low 1GiB kernel identity region,
 * are candidates.  PTE updates go through pagetable_get_pte() /
 * pagetable_replace_pte(), which serialise them with map/unmap/COW under
 * pt_lock.
 */
#ifndef SWAP_H
#define SWAP_H

#include <stdint.h>

#define SWAP_SLOT_ORDER   6                /* 2^6 = 64 slots */
#define SWAP_SLOTS        (1u << SWAP_SLOT_ORDER)

/* Swap PTE encoding (PRESENT=0 leaves the other 63 bits free). */
#define PTE_SWAP_MARK         (1ULL << 62)

/* Protection bits preserved across swap-out live in the low bits of the
 * non-present swap entry.  FIXED (v4.6.0): RPT-§5.3 — the slot index was
 * shifted by 3, i.e. it overlapped the RW (bit 3) and NX (bit 4) flags:
 * swapping out a writable non-exec page encoded slot 0 but decoded it as
 * slot 3, so page-in rejected the (valid) slot and the fault handler fell
 * through to a kernel panic.  The slot now starts above all flag bits. */
#define PTE_SWAP_RW_FLAG      (1ULL << 3)  /* original PTE had PTE_RW */
#define PTE_SWAP_NX_FLAG      (1ULL << 4)  /* original PTE had PTE_NX */
#define PTE_SWAP_USER_FLAG    (1ULL << 2)  /* keep USER semantics for faults */
#define PTE_SWAP_SLOT_SHIFT   5            /* bits 0..4 are protection flags */
#define PTE_SWAP_INDEX_MASK   0x000000FFFFFFFFFFULL

/* Is this leaf PTE a swap entry? */
static inline int swap_pte_is_swap(uint64_t pte) {
    return (!(pte & 0x1ULL)) && (pte & PTE_SWAP_MARK);
}

/* Initialize the backing store + free-slot bitmap.  Returns 0 on
 * success, -1 if no memory could be reserved (swap disabled). */
int  swap_init(void);

/* Swap out a single anonymous page somewhere in current's user address
 * space.  Returns 1 if a page was swapped out, 0 otherwise. */
int  swap_out_any(void);

/* Swap out the page mapped at vaddr (must be present + swappable). */
int  swap_out_vaddr(uint64_t vaddr);

/* FIXED (v4.7.0): release the swap slot referenced by a leaf swap PTE
 * (used when tearing down an address space). */
void swap_slot_release_pte(uint64_t pte);

/* Page in the swap entry at vaddr.  Returns 0 on success, -1 on error.
 * On success the leaf PTE is restored with the permissions recorded at
 * swap-out time. */
int  swap_in(uint64_t vaddr);

/*
 * FIXED (v4.6.0): RPT-§5.3 — fork() support for swapped-out pages.
 *
 * Returns in @child_pte_out a PRESENT, private, writable leaf PTE holding a
 * copy of the swapped page's data, or -1 on failure.  The child must not
 * share the parent's swap slot: paging one process in frees/overwrites that
 * slot, which would silently lose the other process's data.  The parent's
 * swap entry is left untouched.  The returned page is allocated with one
 * reference, which is exactly the child's mapping reference.
 */
int  swap_fork_dup(uint64_t swap_pte, uint64_t *child_pte_out);

/* Statistics: total slots and currently-used slots. */
void swap_get_stats(uint64_t *total, uint64_t *used);

#endif /* SWAP_H */
