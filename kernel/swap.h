/*
 * swap.h - Swap subsystem (anonymous page swapping, first revision)
 *
 * Implements page-out / page-in for user anonymous pages using a
 * reserved in-kernel backing store (synchronous memcpy).  This keeps
 * the mechanism fully testable end-to-end in selftest without the
 * complexity of async block-device I/O inside the page-fault path; the
 * backing store can later be swapped for a real disk partition.
 *
 * PTE encoding: when a page is swapped out, its leaf PTE has
 * PRESENT=0, bit 62 (PTE_SWAP_MARK) set, and the swap-slot index in
 * the low 40 bits.  pf_handler_c() recognises this and pages in.
 *
 * Swap-out policy (conservative, safe): only swap out pages that are
 *   - present + user + writable,
 *   - ref_count == 2  (alloc + single mapping; NOT COW-shared),
 *   - anonymous (no backing file, not shared-memory, not the stack).
 */
#ifndef SWAP_H
#define SWAP_H

#include <stdint.h>

#define SWAP_SLOT_ORDER   6                /* 2^6 = 64 slots */
#define SWAP_SLOTS        (1u << SWAP_SLOT_ORDER)

/* Swap PTE encoding (PRESENT=0 leaves the other 63 bits free).
 * The slot index is shifted left by 3 so bits 0/1/2 stay free for the
 * hardware PRESENT/RW/USER semantics — bit 2 (PTE_USER) is preserved so
 * a fault on a swapped page still reads as a user fault in pf_handler_c. */
#define PTE_SWAP_MARK         (1ULL << 62)
#define PTE_SWAP_SLOT_SHIFT   3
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

/* Page in the swap entry at vaddr.  Returns 0 on success, -1 on error.
 * On success the leaf PTE is restored (present + USER|RW|NX). */
int  swap_in(uint64_t vaddr);

/* Statistics: total slots and currently-used slots. */
void swap_get_stats(uint64_t *total, uint64_t *used);

#endif /* SWAP_H */
