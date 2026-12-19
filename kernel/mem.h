/*
 * mem.h - Buddy physical page allocator + slab kernel heap allocator
 *
 * Replaces the original bitmap allocator and no-op kfree with:
 *  - E820 memory map parsing from Multiboot1/Multiboot2 info
 *  - Buddy system for page allocation (order 0..MAX_ORDER)
 *  - Slab-based kmalloc/kfree for small kernel objects
 *  - Spinlock protection for concurrency safety
 */
#ifndef MEM_H
#define MEM_H

#include <stdint.h>
#include <stddef.h>

/* ============ Constants ============ */
/* FIXED (v4.12.0): §6.E E4 — PAGE_SIZE is defined once, in include/types.h. */
#include "include/types.h"
#ifndef PAGE_SIZE
#define PAGE_SIZE   4096ULL
#endif
#define MAX_ORDER   10                /* max 2^10 = 1024 pages = 4 MiB */
#define MAX_PAGES   (256ULL * 1024 * 1024 / PAGE_SIZE)  /* 256 MiB max */

/* Page frame flags */
#define PAGE_FLAG_FREE      0x01
#define PAGE_FLAG_RESERVED  0x02
#define PAGE_FLAG_KERNEL    0x04
#define PAGE_FLAG_SLAB      0x08
/* FIXED (v4.6.0): RPT-§5.1 — mark the non-head half of a merged buddy block.
 * The tail's PAGE_FLAG_FREE bit is cleared when the block is coalesced, so a
 * later bogus free of the tail could not be recognised as a double free and
 * would corrupt the free lists.  MERGED keeps that tail poisoned until the
 * containing block is allocated again. */
#define PAGE_FLAG_MERGED    0x10

/* Slab cache sizes (power of 2) */
#define SLAB_MIN_SHIFT  5    /* 32 bytes */
#define SLAB_MAX_SHIFT  12   /* 4096 bytes */
#define SLAB_NUM_CACHES (SLAB_MAX_SHIFT - SLAB_MIN_SHIFT + 1)

/* ============ Structures ============ */

/* Page frame descriptor */
struct page {
    uint32_t flags;           /* PAGE_FLAG_* */
    uint32_t order;           /* allocation order (0..MAX_ORDER) */
    uint32_t ref_count;       /* reference count for COW */
    uint32_t slab_free_count; /* FIXED (v4.1.4): number of free objects from this slab page (BUG 3.2) */
    uint64_t phys_addr;       /* physical address of this page */
    struct page *buddy;       /* buddy pointer for buddy system */
    struct page *next;        /* free list link */
    void *slab_cache;         /* owning slab cache if PAGE_FLAG_SLAB */
    /* FIXED (v4.6.0): RPT-§5.1 — per-object allocation bitmap for slab pages.
     * The old "freed magic written into the object" double-free detector was
     * erased by kmalloc's zero-fill and could be forged by user-controlled
     * data, so it could neither catch a real double free nor be trusted.
     * One bit per object; a 4 KiB slab page holds at most 128 x 32-byte
     * objects, i.e. 128 bits. */
    uint64_t slab_alloc_bitmap[2];
};

/* Slab cache descriptor */
struct slab_cache {
    size_t obj_size;          /* object size in bytes */
    size_t objs_per_page;     /* objects per page */
    struct page *partial;     /* partially free pages */
    struct page *full;        /* fully allocated pages */
    void *free_list;          /* free object list (intrusive) */
    volatile int growing;     /* prevent concurrent slab_grow() */
};

/* ============ API: Physical Memory ============ */

/*
 * phys_mem_init: Initialize physical memory manager.
 * @mb_info: pointer to Multiboot info structure from GRUB2 (physical addr).
 *           Supports both Multiboot1 and Multiboot2 (auto-detected).
 *           If NULL, falls back to a default 64 MiB.
 *
 * Parses E820/memory map, builds the buddy allocator,
 * and reserves kernel/ACPI/MMIO regions.
 */
void phys_mem_init(void *mb_info);

/*
 * phys_mem_init_uefi: Initialize physical memory manager from UEFI boot info.
 * @bi: pointer to struct uefi_boot_info passed by the UEFI bootloader.
 *
 * Parses the UEFI memory map, builds the buddy allocator,
 * and reserves kernel/ACPI/MMIO regions.
 */
void phys_mem_init_uefi(void *bi);

/*
 * alloc_pages: Allocate 2^order contiguous physical pages.
 * @order: allocation order (0..MAX_ORDER).
 * Returns: physical address of first page, or NULL on failure.
 *
 * FIXED (v4.12.0): §11.4 — documented here rather than annotated: the size is
 * 2^order pages, not a byte count argument, so `alloc_size(1)` would be a lie
 * (it would tell the compiler alloc_pages(3) returns a 3-byte object).  The
 * `malloc` family of attributes is therefore deliberately not used; the
 * canonical allocation annotation lives on kmalloc(), whose argument really is
 * a byte count.
 */
void *alloc_pages(uint32_t order);

/*
 * FIXED (v4.4.5): P3-01 — alloc_pages_zero: always-zero variant for
 * callers that need zeroed huge pages.  alloc_pages() skips memset
 * for order == MAX_ORDER for performance.
 */
void *alloc_pages_zero(uint32_t order);

/*
 * free_pages: Free 2^order contiguous physical pages.
 * @ptr: physical address returned by alloc_pages.
 * @order: must match the order used at allocation.
 */
void free_pages(void *ptr, uint32_t order);

/*
 * alloc_page: Convenience wrapper for alloc_pages(0).
 */
void *alloc_page(void);

/*
 * free_page: Convenience wrapper for free_pages(ptr, 0).
 */
void free_page(void *page);

/*
 * get_page_struct: Get the page descriptor for a physical address.
 */
struct page *get_page_struct(uint64_t phys_addr);

/*
 * FIXED (v4.6.0): RPT-§4.5 — unified physical page reference-count API.
 *
 * Ownership protocol (one reference per page-table wiring):
 *   - alloc_page()/alloc_pages() return a page with ref_count == 1;
 *   - every additional mapping of the same page (fork COW share, SysV
 *     SHM attach, temporary kernel alias) must call page_ref_inc();
 *   - every teardown of one mapping (munmap, free_pagetable per PTE,
 *     shmdt, process exit) must call page_ref_dec();
 *   - map_page() itself does not change the count: the caller owns the
 *     accounting, so a freshly allocated page can be mapped without an
 *     extra bump.
 * page_ref_dec() frees the page back to the buddy allocator when the
 * count reaches zero (unless the page is reserved/slab metadata).
 */
uint32_t page_ref_count(uint64_t phys);
int      page_ref_inc(uint64_t phys);
int      page_ref_dec(uint64_t phys);

/*
 * FIXED (v4.11.0): P1-4 regression — the buddy allocator aligns blocks in
 * PFN space, i.e. relative to phys_mem_base (1 MiB on BIOS/UEFI boots), NOT
 * relative to physical address 0.  An order-9 block therefore starts at
 * 1 MiB + k*2 MiB, which is not 8-aligned in physical-address terms; any code
 * that resolves an interior page to its block head must use this helper
 * instead of masking the physical address.  Returns the head's physical
 * address, or 0 when @pa is not a managed page.
 */
uint64_t buddy_block_head_phys(uint64_t pa, uint32_t order);

/* ============ API: Kernel Heap (Slab) ============ */

/*
 * kmalloc: Allocate kernel heap memory.
 * @size: requested size in bytes.
 * Returns: pointer to allocated memory (aligned to sizeof(max_align_t)),
 *          or NULL on failure.
 *
 * Uses slab caches for sizes <= 4096; falls back to page allocation
 * for larger requests.
 *
 * FIXED (v4.12.0): §11.4 — the declaration carries `__attribute__((malloc))`.
 * Every allocation returns storage that aliases nothing else, which is the
 * attribute's exact contract, and it lets the compiler drop loads it can
 * otherwise not prove dead around a kmalloc()ed buffer.  It was missing on
 * both kmalloc() and the page allocators, so none of their call sites could
 * be optimised on that basis — the audit's "zero hits for a malloc
 * annotation" finding.  The page allocators (alloc_page/alloc_pages) do
 * NOT carry `alloc`/`malloc`: callers legitimately re-derive their pointers
 * from the physical address (and from the buddy/refcount side), which both
 * attributes would forbid the optimiser to alias.  Only kmalloc is marked.
 * (FIXED v4.13.0: the old wording claimed the page allocator carried
 * `alloc`, but no such attribute existed anywhere in the tree.)
 */
void *kmalloc(size_t size) __attribute__((malloc));

/*
 * kfree: Free memory allocated by kmalloc.
 * @ptr: pointer returned by kmalloc. NULL is safe.
 */
void kfree(void *ptr);

/*
 * slab_init: Initialize the slab allocator subsystem.
 * Must be called after phys_mem_init and before any kmalloc.
 */
void slab_init(void);

/* ============ API: Statistics (for debugging) ============ */

void mem_get_stats(uint64_t *total, uint64_t *free, uint64_t *used);
void slab_get_stats(size_t *total_alloc, size_t *total_free);

#endif /* MEM_H */
