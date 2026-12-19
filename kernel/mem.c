/*
 * mem.c - Buddy system physical page allocator + slab kernel heap
 * Author: AuroraOS Team (self-developed from scratch)
 * Date: 2026-06-12
 *
 * Design:
 *   Physical allocator: Buddy system with MAX_ORDER=10.
 *     - Maintains free_area[] arrays, one per order.
 *     - alloc_pages(order): finds smallest available block >= order,
 *       splits down, returns physical address.
 *     - free_pages(ptr, order): merges with buddy if free, coalesces up.
 *     - Parses Multiboot2 E820 memory map to avoid ACPI/MMIO regions.
 *   Kernel heap: Simple slab allocator with 8 size classes (32..4096).
 *     - Each slab cache manages pages divided into fixed-size objects.
 *     - Free list is intrusive (first 8 bytes of free object = next ptr).
 *     - For sizes > 4096, falls back to alloc_pages directly.
 *   Concurrency: MCS queued spinlocks (mcs_lock.h) taken with interrupts
 *   disabled, so they are safe on SMP and from IRQ context.
 *
 *   Locking rules:
 *     - buddy_lock protects: free_area[], page->flags, page->order.
 *     - slab_lock protects: all slab_cache structures and free lists.
 *     - Lock order: always buddy_lock before slab_lock.
 *
 * FIXED (v4.6.0): RPT-§5.1 — this file is x86-64 specific (it uses
 * RDTSC-free but CLI/STI/PAUSE through mcs_lock.h and identity-mapped
 * physical addressing).  The previous header implied an architecture-
 * neutral allocator; it never was one, and pretending otherwise hid the
 * fact that the lock primitives and the identity map assume x86-64.
 */

#include "mem.h"
#include "pagetable.h"
#include "aslr.h"     /* L1: kaslr_offset for the relocated-image reservation */
#include "include/log.h"
#include "include/assert.h"
#include "../boot/boot_info.h"
#include "perf.h"
#include <stdint.h>
#include <stddef.h>
#include <string.h>

/* ================================================================
 * Multiboot constants (Multiboot1 + Multiboot2)
 *
 * AuroraOS boots via Multiboot1 (GRUB2 \`multiboot\` command).
 * The kernel also supports Multiboot2 for forward compatibility.
 * ================================================================ */

/* Multiboot1 magic */
#define MULTIBOOT1_MAGIC        0x2BADB002

/* Multiboot1 info structure fields (offsets from mb_info base) */
#define MB1_FLAGS_OFFSET        0
#define MB1_MEM_LOWER_OFFSET    4
#define MB1_MEM_UPPER_OFFSET    8
#define MB1_MMAP_LENGTH_OFFSET  44
#define MB1_MMAP_ADDR_OFFSET    48

/* Multiboot1 flags */
#define MB1_FLAG_MEMINFO        (1 << 0)   /* mem_* fields valid */
#define MB1_FLAG_MMAP           (1 << 6)   /* mmap_* fields valid */

/* Multiboot1 memory map entry */
struct mb1_mmap_entry {
    uint32_t size;          /* entry size (>= 20) */
    uint64_t base_addr;     /* 64-bit base address */
    uint64_t length;        /* 64-bit length */
    uint32_t type;          /* 1=available, 2=reserved, 3=ACPI, 4=NVS, 5=bad */
};
#define MB1_MMAP_AVAILABLE  1

/* Multiboot2 magic */
#define MULTIBOOT2_MAGIC        0x36d76289

/* Multiboot2 tag type constants */
#define MULTIBOOT2_TAG_END      0
#define MULTIBOOT2_TAG_MMAP     6
#define MULTIBOOT2_TAG_BASIC    4

/* Multiboot2 tag header */
struct mb2_tag {
    uint32_t type;
    uint32_t size;
};

/* Multiboot2 memory map entry */
struct mb2_mmap_entry {
    uint64_t base_addr;
    uint64_t length;
    uint32_t type;
    uint32_t reserved;
};

#define MB2_MMAP_AVAILABLE  1
#define MB2_MMAP_RESERVED   2
#define MB2_MMAP_ACPI       3
#define MB2_MMAP_NVS        4
#define MB2_MMAP_BADRAM     5

/* ================================================================
 * Spinlock (atomic lock cmpxchg with pause — SMP-safe)
 *
 * Upgraded from CLI/STI (single-core only) to atomic test-and-set
 * for SMP correctness. Uses lock cmpxchg with PAUSE in the spin loop
 * to reduce bus contention on multi-core systems.
 *
 * BUGFIX: spin_lock_irqsave / spin_unlock_irqrestore disable interrupts
 * during the critical section.  Without this, an IRQ handler that calls
 * kmalloc/kfree would deadlock if it interrupts code already holding
 * the buddy or slab lock.  The saved interrupt flag is restored on
 * unlock, so nested interrupt-disable regions are preserved.
 *
 * NOTE: mem.c must not include smp.h (which pulls in sched.h -> mem.h,
 * a circular dependency), so the lock machinery (MCS queued lock,
 * MCS-001, v4.5.1) is pulled in from mcs_lock.h, which is freestanding
 * by design.  mcs_nodes itself lives in smp.c.
 * ================================================================ */
#include "mcs_lock.h"

/*
 * FIXED (v4.12.0): P1-1 (unification half) — the named sites and the generic
 * primitive now use ONE ordering.
 *
 * v4.11.0 changed mem.c and console.c to "acquire the lock, then CLI" so that
 * a CPU waiting on buddy_lock/slab_lock kept interrupts enabled and could
 * still service a TLB-shootdown IPI.  That intent is right, but the ordering
 * is not safe, and it left the tree with two contradictory conventions
 * (mcs_lock.h's spin_lock_irqsave_ex is CLI-first).  The hazard in
 * "lock then cli" is a same-CPU re-entry: MCS identifies the holder by the
 * current *task*, and an interrupt does not change the task, so an IRQ that
 * lands in the one-instruction window between spin_lock() and CLI is treated
 * as a recursive acquisition and walks straight into the critical section
 * (the exact mechanism signal.c documents for S-C3).  For buddy_lock the IRQ
 * path really does allocate, so that window is a live memory-corruption bug,
 * not a theoretical one.
 *
 * The ACK-latency concern that motivated the change is already handled
 * elsewhere: since v4.11.0 a shootdown that cannot collect an ACK gives up
 * and *defers* the page release (pagetable.c tlb_release_or_defer), so a
 * CPU spinning with IF=0 costs one deferred flush, never a lost page and
 * never a deadlock.  Correctness therefore wins: both orders are unified on
 * the CLI-first semantics of spin_lock_irqsave_ex().
 */
static inline void spin_lock_irqsave(spinlock_t *lock, uint64_t *flags) {
    *flags = spin_lock_irqsave_ex(lock);
}

/*
 * spin_unlock_irqrestore: Release lock, then restore the interrupt flag
 * that was saved by spin_lock_irqsave.  This correctly handles the case
 * where interrupts were already disabled before the lock was acquired.
 */
static inline void spin_unlock_irqrestore(spinlock_t *lock, uint64_t flags) {
    spin_unlock_irqrestore_ex(lock, flags);
}

static spinlock_t buddy_lock_ = {0};
static spinlock_t slab_lock_  = {0};

/*
 * Use irqsave/irqrestore to prevent deadlock when IRQ handlers
 * call kmalloc/kfree while the buddy or slab lock is held.
 * Each macro pair declares a local variable to hold the saved
 * interrupt flags, avoiding the SMP race where multiple CPUs
 * would share a single saved_flags field.
 */
#define buddy_lock()   uint64_t __buddy_saved_flags; spin_lock_irqsave(&buddy_lock_, &__buddy_saved_flags)
#define buddy_unlock() spin_unlock_irqrestore(&buddy_lock_, __buddy_saved_flags)
#define slab_lock()    uint64_t __slab_saved_flags; spin_lock_irqsave(&slab_lock_, &__slab_saved_flags)
#define slab_unlock()  spin_unlock_irqrestore(&slab_lock_, __slab_saved_flags)

/* ================================================================
 * Buddy system internal data
 * ================================================================ */

/* Maximum pages the buddy system can manage */
#define BUDDY_MAX_PAGES  (256 * 1024 * 1024 / 4096)  /* 256 MiB → 65536 pages */

/* Page descriptor array */
static struct page page_array[BUDDY_MAX_PAGES];
static uint64_t total_phys_pages = 0;
static uint64_t phys_mem_base = 0x100000;   /* 1 MiB */
static uint64_t phys_mem_end  = 0;

/* Free area heads (one linked list per order) */
static struct page *free_area[MAX_ORDER + 1];

/* Track alloc/free for stats */
static uint64_t stat_total_pages = 0;
static uint64_t stat_used_pages  = 0;

/* ================================================================
 * Page descriptor helpers
 * ================================================================ */

static inline uint64_t page_to_pfn(struct page *p) {
    return (uint64_t)(p - page_array);
}

static inline struct page *pfn_to_page(uint64_t pfn) {
    if (pfn >= BUDDY_MAX_PAGES) return NULL;
    return &page_array[pfn];
}

static inline uint64_t phys_to_pfn(uint64_t pa) {
    if (pa < phys_mem_base) return (uint64_t)-1;
    return (pa - phys_mem_base) / PAGE_SIZE;
}

static inline uint64_t pfn_to_phys(uint64_t pfn) {
    return phys_mem_base + pfn * PAGE_SIZE;
}

/* Buddy calculation: page ^ (1 << order) gives the buddy */
/* FIXED (v4.3.7): BUG-11b — Use total_phys_pages instead of BUDDY_MAX_PAGES
 * for consistency with buddy_split().  BUDDY_MAX_PAGES is the array size,
 * but pages beyond total_phys_pages are not managed and should not be
 * treated as valid buddies. */
static inline struct page *get_buddy(struct page *p, uint32_t order) {
    uint64_t pfn = page_to_pfn(p);
    uint64_t buddy_pfn = pfn ^ (1ULL << order);
    if (buddy_pfn >= total_phys_pages) return NULL;
    return &page_array[buddy_pfn];
}

/* ================================================================
 * Free list operations (buddy system)
 * ================================================================ */

static void list_add(struct page **head, struct page *p) {
    p->next = *head;
    *head = p;
}

static void list_del(struct page **head, struct page *p) {
    if (*head == p) {
        *head = p->next;
        p->next = NULL;
        return;
    }
    struct page *prev = *head;
    while (prev && prev->next != p) prev = prev->next;
    if (prev) {
        prev->next = p->next;
        p->next = NULL;
    }
}

/* ================================================================
 * Buddy allocator core
 * ================================================================ */

/* Mark a page range as reserved */
static void buddy_mark_reserved(uint64_t start_pfn, uint64_t end_pfn) {
    if (start_pfn >= BUDDY_MAX_PAGES) return;
    if (end_pfn > BUDDY_MAX_PAGES) end_pfn = BUDDY_MAX_PAGES;
    for (uint64_t pfn = start_pfn; pfn < end_pfn; ++pfn) {
        page_array[pfn].flags |= PAGE_FLAG_RESERVED;
    }
}

/* Turn one managed page into an order-0 free-list entry. */
static void buddy_mark_page_free(uint64_t pfn) {
    struct page *p = &page_array[pfn];
    p->flags      = PAGE_FLAG_FREE;
    p->order      = 0;
    p->ref_count  = 0;
    p->phys_addr  = pfn_to_phys(pfn);
    p->buddy      = NULL;
    p->next       = NULL;
    p->slab_cache = NULL;
    p->slab_free_count = 0;
    p->slab_alloc_bitmap[0] = 0;
    p->slab_alloc_bitmap[1] = 0;
    list_add(&free_area[0], p);
    stat_total_pages++;
}

/* Coalesce all free pages into larger blocks.
 * Called once after initialization to build large contiguous blocks. */
static struct page *buddy_merge(struct page *p);
static void buddy_coalesce_all(void) {
    for (uint32_t order = 0; order < MAX_ORDER; order++) {
        /*
         * buddy_merge() can recursively merge pages, which removes
         * elements from the current order's free list and may set
         * their ->next to NULL.  Saving a 'next' pointer before
         * calling buddy_merge() is unsafe because the buddy may be
         * the saved 'next' element, causing premature termination.
         *
         * Fix: restart from the head of free_area[order] after each
         * merge.  This is O(n^2) but correct, and runs only once
         * at boot time.
         */
        int merged;
        do {
            merged = 0;
            struct page *p = free_area[order];
            while (p) {
                if (!(p->flags & PAGE_FLAG_FREE)) {
                    p = p->next;
                    continue;
                }
                struct page *result = buddy_merge(p);
                if (result != p) {
                    /* merge succeeded — restart from head */
                    merged = 1;
                    break;
                }
                p = p->next;
            }
        } while (merged);
    }
}

/* Split a block of given order into two blocks of order-1 */
static struct page *buddy_split(uint32_t order) {
    if (order == 0 || order > MAX_ORDER) return NULL;
    if (!free_area[order]) return NULL;

    struct page *p = free_area[order];
    list_del(&free_area[order], p);

    uint32_t new_order = order - 1;
    uint64_t pfn = page_to_pfn(p);
    uint64_t buddy_pfn = pfn + (1ULL << new_order);

    /* FIXED (v4.2.0): Bounds-check buddy_pfn to prevent array
     * out-of-bounds access if the block is near the end of memory.
     * (BUG-MEM-H2) */
    if (buddy_pfn >= total_phys_pages) {
        /* FIXED (v4.2.3): Return the page to free list before failing.
         * The page was removed from free_area[order] above via list_del.
         * Without returning it, the page is permanently leaked.  (BUG-MEM-06) */
        list_add(&free_area[order], p);
        return NULL;
    }

    struct page *left  = &page_array[pfn];
    struct page *right = &page_array[buddy_pfn];

    left->flags  = PAGE_FLAG_FREE;
    left->order  = new_order;
    left->phys_addr = pfn_to_phys(pfn);
    /* FIXED (v4.2.4): Reset ref_count to 0 for newly split pages.
     * Previously, the ref_count was inherited from the parent page,
     * which could cause the page to never be freed (ref_count > 0)
     * or be prematurely freed (ref_count == 0 but page still in use).
     * (BUG-BUDDY-REF) */
    left->ref_count = 0;

    right->flags  = PAGE_FLAG_FREE;
    right->order  = new_order;
    right->phys_addr = pfn_to_phys(buddy_pfn);
    right->ref_count = 0;

    list_add(&free_area[new_order], left);
    list_add(&free_area[new_order], right);

    return left;
}

/* Try to merge a page with its buddy, recursively */
/* FIXED (v4.3.7): BUG-11d — Clear the non-merged page's flags after a
 * successful merge.  After merging, the non-merged page (the one with
 * the higher PFN) is no longer in any free list but still has
 * PAGE_FLAG_FREE set.  This could cause a false double-free detection
 * if someone later tries to free it.  Clearing the flags prevents this. */
static struct page *buddy_merge(struct page *p) {
    uint32_t order = p->order;
    if (order >= MAX_ORDER) return p;

    struct page *buddy = get_buddy(p, order);
    if (!buddy) return p;
    if (!(buddy->flags & PAGE_FLAG_FREE)) return p;
    if (buddy->order != order) return p;

    /* Remove both from free list */
    list_del(&free_area[order], p);
    list_del(&free_area[order], buddy);

    /* Merge into larger block */
    uint64_t pfn = page_to_pfn(p);
    uint64_t buddy_pfn = page_to_pfn(buddy);
    uint64_t base_pfn = (pfn < buddy_pfn) ? pfn : buddy_pfn;

    struct page *merged = &page_array[base_pfn];
    merged->flags = PAGE_FLAG_FREE;
    merged->order = order + 1;
    merged->phys_addr = pfn_to_phys(base_pfn);

    /* FIXED (v4.3.7): BUG-11d — Clear the non-merged page's metadata
     * to prevent stale PAGE_FLAG_FREE from causing false double-free
     * detection or confusing debug output.
     *
     * FIXED (v4.6.0): RPT-§5.1 — instead of clearing the tail to 0 (which
     * makes a double free of the tail undetectable), poison it with
     * PAGE_FLAG_MERGED.  free_pages() rejects both FREE and MERGED pages;
     * the marker is cleared for the whole block when it is allocated
     * again (see alloc_pages()). */
    {
        struct page *other = (pfn < buddy_pfn) ? buddy : p;
        other->flags = PAGE_FLAG_MERGED;
        other->order = 0;
        other->next = NULL;
    }

    list_add(&free_area[order + 1], merged);

    /* Recursively try to merge further */
    return buddy_merge(merged);
}

/*
 * Verify that no page of the (possibly KASLR-relocated) kernel image ended
 * up on a free list.  This is the exact failure mode of the
 * buddy_mark_reserved() unit bug fixed in phys_mem_init(): the reservation
 * is security critical, so it is checked instead of assumed.
 */
static void buddy_verify_kernel_reserved(void) {
    extern uint8_t __kernel_start[];
    extern uint8_t __kernel_end[];
    uint64_t s = (uint64_t)(uintptr_t)__kernel_start;
    uint64_t e = (uint64_t)(uintptr_t)__kernel_end;
    uint64_t unreserved = 0;
    for (uint64_t p = phys_to_pfn(s); p < phys_to_pfn(e); ++p)
        if (!(page_array[p].flags & PAGE_FLAG_RESERVED)) unreserved++;
    if (unreserved) {
        log_printf(LOG_LEVEL_ERR,
                   "phys_mem: BUG — %lu page(s) of the kernel image are allocatable "
                   "(pfn %lu..%lu)\n",
                   (unsigned long)unreserved,
                   (unsigned long)phys_to_pfn(s),
                   (unsigned long)phys_to_pfn(e));
    } else {
        log_printf(LOG_LEVEL_INFO,
                   "phys_mem: kernel image pfn %lu..%lu fully reserved\n",
                   (unsigned long)phys_to_pfn(s),
                   (unsigned long)phys_to_pfn(e));
    }
}

/* ================================================================
 * Public API: Physical Memory
 * ================================================================ */

/*
 * FIXED (v4.6.0): RPT-§5.1 — boot-time list of firmware-reported
 * AVAILABLE physical ranges.  phys_mem_init() collects these while
 * parsing the Multiboot1/Multiboot2 map and then marks exactly those
 * ranges available, so reserved holes stay reserved.  Kept small and
 * static: the list is only used once, during single-threaded boot.
 */
#define MEM_MAX_AVAIL_RANGES 64
static struct {
    uint64_t start;
    uint64_t end;
} mem_avail_ranges[MEM_MAX_AVAIL_RANGES];
static int mem_avail_range_count = 0;

static void mem_clear_avail_ranges(void) {
    mem_avail_range_count = 0;
}

static void mem_add_avail_range(uint64_t start, uint64_t end) {
    if (end <= start) return;
    if (mem_avail_range_count >= MEM_MAX_AVAIL_RANGES) return;
    mem_avail_ranges[mem_avail_range_count].start = start;
    mem_avail_ranges[mem_avail_range_count].end   = end;
    mem_avail_range_count++;
}

void phys_mem_init(void *mb_info) {
    /* Initialize page array */
    memset(page_array, 0, sizeof(page_array));
    for (uint32_t o = 0; o <= MAX_ORDER; ++o) free_area[o] = NULL;

    uint64_t total_ram = 0;

    /* Highest available physical address (the RAM ceiling), plus the sum
     * of available regions.  The ceiling is what phys_mem_end and the
     * buddy allocator must use; taking the largest single region instead
     * reported 8 MiB on a UEFI/OVMF boot whose usable RAM sits above
     * 256 MiB, leaving the buddy with zero free pages and panicking in
     * scheduler_init (audit finding R-08).
     *
     * DETECT_CAP is a sanity bound on the address arithmetic, NOT the
     * allocator's managed limit: the buddy clamps itself to
     * BUDDY_MAX_PAGES, so reporting a higher ceiling is safe and simply
     * lets it mark all pages it can actually manage. */
    uint64_t avail_top = 0;
    uint64_t avail_sum = 0;
    const uint64_t DETECT_CAP = 4ULL * 1024 * 1024 * 1024;  /* 4 GiB */

    /*
     * FIXED (v4.6.0): RPT-§5.1 — record the AVAILABLE ranges from the
     * firmware memory map and mark exactly those ranges free afterwards.
     * The old Multiboot paths only remembered the highest available
     * address and then blanket-marked [kernel_end, ceiling) as usable,
     * turning E820 reserved holes (ACPI NVS, firmware-reserved, MMIO
     * apertures) into allocatable pages.  Writing to such a page corrupts
     * firmware tables; the buddy allocator must never hand them out.
     * The UEFI path already parsed the map properly; this brings the
     * Multiboot1/Multiboot2 paths in line.
     */
    mem_clear_avail_ranges();

    if (mb_info) {
        /*
         * Detect Multiboot version by checking the info structure layout.
         *
         * KNOWN LIMITATION: The Multiboot magic values (MB1: 0x2BADB002,
         * MB2: 0x36D76289) are passed in EAX by the bootloader, NOT stored
         * in the info structure.  Since this function only receives the info
         * pointer (not the magic value), we cannot perform an explicit magic
         * check.  Instead we use a heuristic based on the info structure layout:
         *   - Multiboot1 info: offset 0 = uint32_t flags, offset 4 = mem_lower
         *   - Multiboot2 info: offset 0 = uint32_t total_size, offset 4 = reserved (0)
         *
         * The reserved field at offset 4 being 0 is a strong indicator of
         * Multiboot2, since MB1's mem_lower is typically non-zero.
         */
        uint32_t first_word  = *(uint32_t *)mb_info;
        uint32_t second_word = *((uint32_t *)mb_info + 1);

        if (second_word == 0 && first_word > 0 && first_word < 0x100000) {
            /* === Multiboot2 parsing (reserved=0 at offset 4) === */
            struct mb2_tag *tag = (struct mb2_tag *)((uint8_t*)mb_info + 8);
            uint32_t total_size = first_word;

            while (tag->type != MULTIBOOT2_TAG_END &&
                   (uintptr_t)tag < (uintptr_t)mb_info + total_size) {

                if (tag->type == MULTIBOOT2_TAG_BASIC) {
                    uint32_t *basic = (uint32_t*)((uint8_t*)tag + 8);
                    uint32_t mem_upper = basic[1];
                    /* mem_upper counts KiB above 1 MiB. */
                    uint64_t top = (uint64_t)mem_upper * 1024 + 1024 * 1024;
                    if (top > avail_top) avail_top = top;
                }

                if (tag->type == MULTIBOOT2_TAG_MMAP) {
                    uint32_t entry_size  = *(uint32_t*)((uint8_t*)tag + 8);
                    uint8_t *entries = (uint8_t*)tag + 16;
                    /* FIXED (v4.6.0): RPT-§5.1 — keep the tag end in a
                     * pointer-sized value.  Truncating to uint32_t made the
                     * bound wrong once the tag lives above 4 GiB (and was a
                     * latent wrap on 32-bit arithmetic). */
                    uintptr_t tag_end = (uintptr_t)tag + tag->size;

                    while (entry_size >= sizeof(struct mb2_mmap_entry) &&
                           (uintptr_t)entries + entry_size <= tag_end) {
                        struct mb2_mmap_entry *e = (struct mb2_mmap_entry*)entries;
                        if (e->type == MB2_MMAP_AVAILABLE && e->length > 0) {
                            uint64_t end_addr = e->base_addr + e->length;
                            if (end_addr > e->base_addr && end_addr <= DETECT_CAP) {
                                if (end_addr > avail_top) avail_top = end_addr;
                                mem_add_avail_range(e->base_addr, end_addr);
                                avail_sum += e->length;
                            }
                        }
                        entries += entry_size;
                    }
                }

                uint32_t tag_size = tag->size;
                if (tag_size < 8) tag_size = 8;
                tag_size = (tag_size + 7) & ~7U;
                tag = (struct mb2_tag *)((uint8_t*)tag + tag_size);
            }

        } else {
            /* === Multiboot1 parsing (flags at offset 0, mem_lower at offset 4) === */
            uint32_t flags = first_word;
            uint8_t *info = (uint8_t *)mb_info;

            /* Basic memory info (mem_lower, mem_upper in KB) */
            if (flags & MB1_FLAG_MEMINFO) {
                uint32_t mem_lower = *(uint32_t *)(info + MB1_MEM_LOWER_OFFSET);
                uint32_t mem_upper = *(uint32_t *)(info + MB1_MEM_UPPER_OFFSET);
                /* Cast to uint64_t before addition to prevent overflow */
                uint64_t top = ((uint64_t)mem_lower + (uint64_t)mem_upper) * 1024;
                if (top > avail_top) avail_top = top;
            }

            /* E820 memory map (more precise than mem_upper) */
            if (flags & MB1_FLAG_MMAP) {
                uint32_t mmap_length = *(uint32_t *)(info + MB1_MMAP_LENGTH_OFFSET);
                uint32_t mmap_addr   = *(uint32_t *)(info + MB1_MMAP_ADDR_OFFSET);

                uint8_t *entries = (uint8_t *)(uintptr_t)mmap_addr;
                uint8_t *end     = entries + mmap_length;

                while (entries < end) {
                    struct mb1_mmap_entry *e = (struct mb1_mmap_entry *)entries;
                    if (e->size < 20) break;  /* minimum entry size */

                    if (e->type == MB1_MMAP_AVAILABLE && e->length > 0) {
                        uint64_t end_addr = e->base_addr + e->length;
                        if (end_addr > e->base_addr && end_addr <= DETECT_CAP) {
                            if (end_addr > avail_top) avail_top = end_addr;
                            mem_add_avail_range(e->base_addr, end_addr);
                            avail_sum += e->length;
                        }
                    }

                    /* Multiboot1 spec: entry->size is the size of the data
                     * portion (excluding the size field itself).
                     * Total entry size = size + sizeof(uint32_t).
                     * FIXED: guard against integer overflow in size field. */
                    if (e->size > UINT32_MAX - sizeof(uint32_t)) break;
                    entries += e->size + sizeof(uint32_t);
                }
            }
        }

        if (avail_top > 0) total_ram = avail_top;
    }

    /* Fallback: assume 64 MiB */
    if (total_ram == 0) total_ram = 64ULL * 1024 * 1024;

    /*
     * FIXED (v4.6.0): RPT-§5.1 — a malformed/firmware memory map whose
     * ceiling is at or below phys_mem_base (1 MiB) made
     * `total_ram - phys_mem_base` underflow to a huge unsigned value, so
     * the buddy validated PFNs for pages that do not exist.  Require a
     * sane ceiling and clamp the managed window to the descriptor array.
     */
    if (total_ram <= phys_mem_base + PAGE_SIZE)
        total_ram = 64ULL * 1024 * 1024;
    uint64_t managed_top = phys_mem_base +
                           (uint64_t)BUDDY_MAX_PAGES * PAGE_SIZE;
    if (total_ram > managed_top) total_ram = managed_top;

    phys_mem_end = total_ram;
    /* FIXED (v4.5.1): P0-MEM-BASE — phys_mem_base is 1 MiB (BIOS/real-mode
     * reserved below the kernel), so the managed page count must exclude
     * that offset; counting total_ram/PAGE_SIZE makes the buddy mark pages
     * above the actual RAM ceiling (observed: alloc_page returned
     * 0x100b6000 > 256 MiB RAM on a 256M guest). */
    total_phys_pages = (total_ram - phys_mem_base) / PAGE_SIZE;

    log_printf(LOG_LEVEL_INFO, "phys_mem: total RAM = %d MiB, %d pages (firmware reports %d MiB usable)\n",
               (int)(total_ram / (1024*1024)),
               (int)total_phys_pages,
               (int)(avail_sum / (1024*1024)));

    /* Reserve the kernel image region BEFORE marking pages available.
     * FIXED (v4.5.0): P0-MEM-RESERVE — previously only 2MB was reserved,
     * but the kernel image (text+rodata+.data with the entry.S pml4/pdpt/
     * pd tables + .bss + the 4KB guard page + 64KB .stack) extends to
     * __kernel_end (~6.3MB).  The buddy therefore handed out pages INSIDE
     * the kernel's own data/bss/stack, which corrupted kernel globals and
     * page tables at runtime (observed in QEMU: the LAPIC page tables and
     * the identity PD overwriting each other).  Reserve the full kernel
     * footprint instead. */
    extern uint8_t __kernel_end[];
    uint64_t kernel_end_addr = (uint64_t)(uintptr_t)__kernel_end;
    /*
     * L1: __kernel_end is the runtime end of the image (linker symbols are
     * PC-relative, so they follow the KASLR move).  Two ranges must be kept
     * out of the buddy allocator:
     *   - [0, link-time end): the bootloader's copy of the image, plus the
     *     low-memory structures GRUB/UEFI left there;
     *   - [runtime start, runtime end): the relocated image itself, which may
     *     sit near the top of RAM where the allocator would otherwise hand
     *     out pages that are part of .text/.data.
     */
    extern uint8_t __kernel_start[];
    uint64_t link_end = kernel_end_addr - kaslr_offset;
    uint64_t kernel_reserved_pages = (link_end + PAGE_SIZE - 1) / PAGE_SIZE;
    buddy_mark_reserved(0, kernel_reserved_pages);
    if (kaslr_offset) {
        uint64_t rt_start = (uint64_t)(uintptr_t)__kernel_start;
        uint64_t rt_end   = kernel_end_addr;
        log_printf(LOG_LEVEL_INFO,
                   "phys_mem: reserving relocated kernel 0x%llx-0x%llx (slide 0x%llx)\n",
                   (unsigned long long)rt_start, (unsigned long long)rt_end,
                   (unsigned long long)kaslr_offset);
        /*
         * L1-BUGFIX: buddy_mark_reserved() takes PFNs, and PFN 0 is
         * phys_mem_base (1 MiB), not physical address 0.  Passing the
         * addresses divided by PAGE_SIZE shifted the whole reservation
         * *up* by exactly phys_mem_base, so physical
         * [rt_start, rt_start + 1 MiB) — the lowest megabyte of the
         * relocated image — stayed in the free lists and was handed out by
         * the page allocator.  That window holds the .bootstub early page
         * tables (pml4/pdpt/pd from entry.S), so one zeroing allocation
         * landing inside it destroyed the live page tables and the CPU
         * triple-faulted with no output at all.
         */
        buddy_mark_reserved(phys_to_pfn(rt_start),
                            phys_to_pfn(rt_end) + 1);
    }

    /*
     * FIXED (v4.11.0): P3 — removed the legacy "kernel heap" reservation of
     * (8 MiB, 32 MiB).  It dates from the fixed-address kernel heap of
     * v2.x/v3.0; since the slab allocator was introduced every heap page
     * comes from alloc_page(), so nothing consumes that range.  It also had
     * an off-by-one-MiB bug: buddy_mark_reserved() takes PFNs relative to
     * phys_mem_base (1 MiB), so the values reserved physical 9-33 MiB
     * instead of 8-32 MiB.  On a 128 MiB guest that wasted ~19% of RAM for
     * no benefit.
     */

    /*
     * FIXED (v4.6.0): RPT-§5.1 — only pages inside a firmware-reported
     * AVAILABLE range become free; every other managed page (ACPI NVS,
     * firmware-reserved, MMIO holes) is marked RESERVED so the buddy can
     * never hand it out and free_pages() can never accept it.
     * When the firmware supplied no memory map at all we fall back to the
     * legacy behaviour of using the whole [kernel_end, RAM ceiling) window.
     */
    for (uint64_t pfn = kernel_reserved_pages; pfn < total_phys_pages; ++pfn) {
        if (page_array[pfn].flags & PAGE_FLAG_RESERVED) continue;  /* kernel image */

        int available;
        if (mem_avail_range_count == 0) {
            available = 1;  /* no map: legacy blanket range */
        } else {
            uint64_t pa = pfn_to_phys(pfn);
            available = 0;
            for (int r = 0; r < mem_avail_range_count; ++r) {
                if (pa >= mem_avail_ranges[r].start &&
                    pa + PAGE_SIZE <= mem_avail_ranges[r].end) {
                    available = 1;
                    break;
                }
            }
        }

        if (available) buddy_mark_page_free(pfn);
        else           page_array[pfn].flags |= PAGE_FLAG_RESERVED;
    }

    buddy_coalesce_all();
    buddy_verify_kernel_reserved();

    log_printf(LOG_LEVEL_INFO, "phys_mem: buddy system initialized, free pages = %d\n",
               (int)stat_total_pages);
}

/*
 * phys_mem_init_uefi: Initialize physical memory from UEFI memory map.
 * @bi_raw: pointer to struct uefi_boot_info from the UEFI bootloader.
 *
 * Parses the UEFI memory map entries, marks available conventional memory
 * as free, and marks reserved/ACPI/MMIO/other regions as reserved.
 */
void phys_mem_init_uefi(void *bi_raw) {
    struct uefi_boot_info *bi = (struct uefi_boot_info *)bi_raw;

    /* Initialize page array */
    memset(page_array, 0, sizeof(page_array));
    for (uint32_t o = 0; o <= MAX_ORDER; ++o) free_area[o] = NULL;

    uint64_t total_ram = 0;
    uint64_t highest_available = 0;

    /*
     * FIXED (v4.6.0): RPT-§5.1 — only CONVENTIONAL (usable RAM) entries
     * define the managed ceiling.  The old first pass took the maximum over
     * every entry, so an MMIO/firmware entry above RAM clamped the total to
     * 256 MiB and could leave the buddy with zero free pages (works with
     * the OVMF layout where all usable RAM sits above 256 MiB) -> boot-time
     * panic in the scheduler.  Also clamp to the descriptor array instead
     * of a hard-coded 256 MiB.
     */
    for (uint32_t i = 0; i < bi->mmap_num_entries; i++) {
        if (bi->mmap[i].type != UEFI_MMAP_CONVENTIONAL) continue;
        if (bi->mmap[i].num_pages == 0) continue;
        uint64_t end_addr = bi->mmap[i].phys_start +
                            (uint64_t)bi->mmap[i].num_pages * PAGE_SIZE;
        if (end_addr > highest_available) highest_available = end_addr;
    }

    uint64_t managed_top = phys_mem_base +
                           (uint64_t)BUDDY_MAX_PAGES * PAGE_SIZE;
    if (highest_available > managed_top) highest_available = managed_top;

    /* No usable RAM reported above the 1 MiB base: fall back to 64 MiB
     * instead of underflowing the page count (see RPT-§5.1). */
    if (highest_available <= phys_mem_base + PAGE_SIZE)
        highest_available = 64ULL * 1024 * 1024;

    total_ram = highest_available;
    phys_mem_end = total_ram;
    /* FIXED (v4.5.1): P0-MEM-BASE — phys_mem_base is 1 MiB (BIOS/real-mode
     * reserved below the kernel), so the managed page count must exclude
     * that offset; counting total_ram/PAGE_SIZE makes the buddy mark pages
     * above the actual RAM ceiling (observed: alloc_page returned
     * 0x100b6000 > 256 MiB RAM on a 256M guest). */
    total_phys_pages = (total_ram - phys_mem_base) / PAGE_SIZE;

    log_printf(LOG_LEVEL_INFO, "phys_mem_uefi: total RAM = %d MiB, %d pages\n",
               (int)(total_ram / (1024*1024)),
               (int)total_phys_pages);

    /* Second pass: mark each entry as reserved or available */
    for (uint32_t i = 0; i < bi->mmap_num_entries; i++) {
        uint64_t start = bi->mmap[i].phys_start;
        uint64_t end   = start + bi->mmap[i].num_pages * PAGE_SIZE;

        /* Clamp to our managed range */
        if (start >= total_ram) continue;
        if (end > total_ram) end = total_ram;

        uint64_t start_pfn = phys_to_pfn(start);
        uint64_t end_pfn   = phys_to_pfn(end);

        if (start_pfn >= BUDDY_MAX_PAGES) continue;
        if (end_pfn > BUDDY_MAX_PAGES) end_pfn = BUDDY_MAX_PAGES;

        uint32_t type = bi->mmap[i].type;

        if (type == UEFI_MMAP_CONVENTIONAL) {
            /* Available memory: mark as free */
            /* But reserve the kernel image first */
            /* (We'll do that after the pass) */
        } else {
            /* Reserved, ACPI, MMIO, etc.: mark as reserved */
            buddy_mark_reserved(start_pfn, end_pfn);
        }
    }

    /* Reserve the kernel image region BEFORE marking pages available.
     * FIXED (v4.5.0): P0-MEM-RESERVE — same full-footprint reservation as
     * the Multiboot path (see phys_mem_init); 2MB was far too small. */
    extern uint8_t __kernel_end[];
    uint64_t kernel_end_addr = (uint64_t)(uintptr_t)__kernel_end;
    /*
     * L1: __kernel_end is the runtime end of the image (linker symbols are
     * PC-relative, so they follow the KASLR move).  Two ranges must be kept
     * out of the buddy allocator:
     *   - [0, link-time end): the bootloader's copy of the image, plus the
     *     low-memory structures GRUB/UEFI left there;
     *   - [runtime start, runtime end): the relocated image itself, which may
     *     sit near the top of RAM where the allocator would otherwise hand
     *     out pages that are part of .text/.data.
     */
    extern uint8_t __kernel_start[];
    uint64_t link_end = kernel_end_addr - kaslr_offset;
    uint64_t kernel_reserved_pages = (link_end + PAGE_SIZE - 1) / PAGE_SIZE;
    buddy_mark_reserved(0, kernel_reserved_pages);
    if (kaslr_offset) {
        uint64_t rt_start = (uint64_t)(uintptr_t)__kernel_start;
        uint64_t rt_end   = kernel_end_addr;
        log_printf(LOG_LEVEL_INFO,
                   "phys_mem: reserving relocated kernel 0x%llx-0x%llx (slide 0x%llx)\n",
                   (unsigned long long)rt_start, (unsigned long long)rt_end,
                   (unsigned long long)kaslr_offset);
        /*
         * L1-BUGFIX: buddy_mark_reserved() takes PFNs, and PFN 0 is
         * phys_mem_base (1 MiB), not physical address 0.  Passing the
         * addresses divided by PAGE_SIZE shifted the whole reservation
         * *up* by exactly phys_mem_base, so physical
         * [rt_start, rt_start + 1 MiB) — the lowest megabyte of the
         * relocated image — stayed in the free lists.  That window holds
         * the .bootstub early page tables (pml4/pdpt/pd from entry.S), so
         * one zeroing allocation landing inside it destroyed the live page
         * tables and the CPU triple-faulted with no output at all.
         */
        buddy_mark_reserved(phys_to_pfn(rt_start),
                            phys_to_pfn(rt_end) + 1);
    }

    /* FIXED (v4.11.0): P3 — the legacy (8 MiB, 32 MiB) "kernel heap"
     * reservation was removed here as well (see phys_mem_init): nothing
     * consumes that range and its PFN arithmetic was off by 1 MiB. */

    /*
     * Mark conventional memory regions as available based on the
     * UEFI memory map. We do NOT do a blanket mark_available first,
     * because that would incorrectly add non-Conventional pages
     * (ACPI, MMIO, reserved) to the free lists, causing double-counting
     * and potential buddy list corruption.
     *
     * FIXED (v4.6.0): RPT-§5.1 — walk the managed PFN space instead of
     * relying on the map to tile it completely: any page not covered by a
     * CONVENTIONAL entry is marked RESERVED, so an incomplete/overlapping
     * firmware map can never leave unclassified pages allocatable (or
     * double-add the same conventional page). */
    for (uint64_t pfn = kernel_reserved_pages; pfn < total_phys_pages; ++pfn) {
        if (page_array[pfn].flags & PAGE_FLAG_RESERVED) continue;  /* kernel/heap/non-conventional */

        uint64_t pa = pfn_to_phys(pfn);
        int available = 0;
        for (uint32_t i = 0; i < bi->mmap_num_entries; i++) {
            if (bi->mmap[i].type != UEFI_MMAP_CONVENTIONAL) continue;
            uint64_t start = bi->mmap[i].phys_start;
            uint64_t end   = start +
                             (uint64_t)bi->mmap[i].num_pages * PAGE_SIZE;
            if (pa >= start && pa + PAGE_SIZE <= end) { available = 1; break; }
        }

        if (available) buddy_mark_page_free(pfn);
        else           page_array[pfn].flags |= PAGE_FLAG_RESERVED;
    }

    buddy_coalesce_all();
    buddy_verify_kernel_reserved();

    log_printf(LOG_LEVEL_INFO, "phys_mem_uefi: buddy system initialized, free pages = %d\n",
               (int)stat_total_pages);
}

void *alloc_pages(uint32_t order) {
    if (order > MAX_ORDER) return NULL;

    buddy_lock();

    /* Find the smallest available order >= requested */
    uint32_t current_order = order;
    while (current_order <= MAX_ORDER && !free_area[current_order])
        current_order++;

    if (current_order > MAX_ORDER) {
        /*
         * No single block large enough.
         * Fallback: allocate 2^order individual pages.
         * They won't be contiguous, but callers of alloc_pages(N)
         * should handle this. For order 0 this is a no-op.
         */
        if (order == 0) {
            buddy_unlock();
            log_printf(LOG_LEVEL_WARN, "alloc_pages: out of memory (order=%d)\n", (int)order);
            return NULL;
        }
        /* For order > 0: just warn and return NULL */
        buddy_unlock();
        log_printf(LOG_LEVEL_WARN, "alloc_pages: out of memory (order=%d)\n", (int)order);
        return NULL;
    }

    /* Split down to the requested order */
    /* FIXED (v4.2.5): BUG-ALLOC-RETRY — remove useless retry loop.
     * The retry loop checked buddy_split(current_order) != NULL but
     * buddy_split is called while holding buddy_lock.  If free_area[order]
     * is empty, it cannot become non-empty until the lock is released,
     * so retrying is pointless.  Do a single split attempt and fail
     * cleanly if it doesn't succeed. */
    while (current_order > order) {
        if (buddy_split(current_order) == NULL) {
            buddy_unlock();
            log_printf(LOG_LEVEL_WARN, "alloc_pages: buddy_split(%d) failed\n",
                       (int)current_order);
            return NULL;
        }
        current_order--;
    }

    /* Take the first page from free_area[order] */
    struct page *p = free_area[order];
    if (!p) {
        buddy_unlock();
        log_printf(LOG_LEVEL_WARN, "alloc_pages: ASSERT: free_area[%d] is NULL after split\n", (int)order);
        return NULL;
    }
    list_del(&free_area[order], p);

    /*
     * FIXED (v4.6.0): RPT-§5.1 — reset the block's descriptors on every
     * allocation: clear the stale free/merged markers from coalescing and
     * clear any residual reference count.  Only the head page of an
     * allocation carries a reference (interior pages become independently
     * reference-counted only if a huge page is split into 4 KiB pages).
     */
    {
        uint64_t pfn = page_to_pfn(p);
        for (uint64_t i = 0; i < (1ULL << order); ++i) {
            page_array[pfn + i].flags = 0;
            page_array[pfn + i].order = 0;
            page_array[pfn + i].ref_count = 0;
            page_array[pfn + i].slab_free_count = 0;
            page_array[pfn + i].slab_cache = NULL;
        }
    }
    p->flags &= ~PAGE_FLAG_FREE;
    p->order = order;
    p->ref_count = 1;

    stat_used_pages += (1ULL << order);

    /* Bug #14: Physical addresses beyond KERNEL_PHYS_MAX (1GB) are not
     * identity-mapped, so casting pa to a virtual address would access
     * unmapped memory. Return NULL to signal failure to the caller.
     * Check must be done before releasing the buddy lock. */
    uint64_t pa = p->phys_addr;
    if (pa >= KERNEL_PHYS_MAX) {
        log_printf(LOG_LEVEL_WARN,
                   "alloc_pages: physical address %p beyond identity-mapped range (max %p), returning NULL\n",
                   (void*)(uintptr_t)pa, (void*)(uintptr_t)KERNEL_PHYS_MAX);
        /* Return the page to the free list */
        p->flags |= PAGE_FLAG_FREE;
        p->order = order;
        p->ref_count = 0;
        list_add(&free_area[order], p);
        if (stat_used_pages >= (1ULL << order))
            stat_used_pages -= (1ULL << order);
        else
            stat_used_pages = 0;
        buddy_unlock();
        return NULL;
    }

    buddy_unlock();

    /*
     * Invariant guard: never hand out memory that belongs to the kernel
     * image.  alloc_pages() is a zeroing allocator, so a block overlapping
     * .text/.rodata/.data/.bss (or the .bootstub page tables) is destroyed
     * silently and the machine triple-faults with no diagnostic at all.
     * Failing the allocation loudly is strictly better than corrupting the
     * kernel, and the check costs two comparisons per allocation.
     */
    {
        extern uint8_t __kernel_start[];
        extern uint8_t __kernel_end[];
        uint64_t ks = (uint64_t)(uintptr_t)__kernel_start;
        uint64_t ke = (uint64_t)(uintptr_t)__kernel_end;
        uint64_t blk_end = (uint64_t)(uintptr_t)pa +
                           ((uint64_t)PAGE_SIZE << order);
        if ((uint64_t)(uintptr_t)pa < ke && blk_end > ks) {
            log_printf(LOG_LEVEL_ERR,
                       "alloc_pages: refusing image overlap order=%d pa=0x%llx..0x%llx "
                       "kernel=0x%llx..0x%llx\n",
                       (int)order,
                       (unsigned long long)(uint64_t)(uintptr_t)pa,
                       (unsigned long long)blk_end,
                       (unsigned long long)ks, (unsigned long long)ke);
            free_pages((void *)(uintptr_t)pa, order);
            return NULL;
        }
    }

    /*
     * Identity-mapping cast: physical addresses within the first 1GB
     * (KERNEL_PHYS_MAX) are identity-mapped, so the physical address is
     * directly usable as a virtual address.  Addresses beyond this range
     * are rejected by the check above.
     */
    void *va = (void*)(uintptr_t)pa;

    /*
     * FIXED (v4.4.5): P3-01 — alloc_pages: skip unnecessary 4MB memset
     * For order=10 allocations (2MB/4MB huge pages), the unconditional
     * memset was a performance bottleneck. Now only zero when order < 10
     * (small pages). Huge pages are zeroed on-demand by the page fault
     * handler. Callers that need zeroed huge pages should call
     * alloc_pages_zero() instead.
     *
     * FIXED (v4.6.0): RPT-§5.1 — the "order == MAX_ORDER is returned
     * dirty" contract break is removed: alloc_pages() has always been a
     * zeroing allocator for every order, and kmalloc()'s large-size path
     * relies on it.  Returning uninitialised memory for 2 MiB < size <=
     * 4 MiB requests leaked stale kernel data and handed callers pages
     * whose "zeroed" invariant was silently false.  Always zero; the
     * extra 4 MiB memset only happens for a rare allocation size.
     */
    memset(va, 0, (size_t)(PAGE_SIZE << order));

    log_printf(LOG_LEVEL_DEBUG, "alloc_pages: order=%d pa=%p\n", (int)order, (void*)(uintptr_t)pa);
    return (void*)(uintptr_t)pa;
}

/*
 * FIXED (v4.4.5): P3-01 — alloc_pages_zero: always-zero variant for
 * callers that need zeroed huge pages (e.g., page tables, DMA buffers).
 */
void *alloc_pages_zero(uint32_t order) {
    void *ptr = alloc_pages(order);
    if (!ptr) return NULL;
    memset(ptr, 0, (size_t)(PAGE_SIZE << order));
    return ptr;
}

/*
 * FIXED (v4.11.0): P1-6 — free_pages_core() is the implementation shared by
 * the public free_pages() (a caller releasing an allocation it still owns,
 * so the page must carry its reference) and page_ref_dec() (which has just
 * taken the count to zero).  Only the latter may pass ref_already_dropped=1.
 */
static void free_pages_core(void *ptr, uint32_t order, int ref_already_dropped) {
    if (!ptr) return;
    /* FIXED (v4.2.7): BUG-FREE-PAGES-ORDER — validate the order parameter
     * to prevent buddy system metadata corruption from invalid orders. */
    if (order > MAX_ORDER) {
        log_printf(LOG_LEVEL_ERR, "free_pages: invalid order %u\n", (unsigned int)order);
        return;
    }

    uint64_t pa = (uint64_t)(uintptr_t)ptr;
    if (pa < phys_mem_base) return;

    uint64_t pfn = phys_to_pfn(pa);
    if (pfn == (uint64_t)-1 || pfn >= total_phys_pages) return;

    buddy_lock();

    struct page *p = &page_array[pfn];
    if (p->flags & PAGE_FLAG_RESERVED) {
        buddy_unlock();
        return; /* cannot free reserved pages */
    }

    /*
     * BUGFIX: Detect and reject double-free.  If the page is already
     * marked FREE, adding it to the free list again would corrupt the
     * linked list (duplicate entries, cycles, or lost pages).
     *
     * FIXED (v4.6.0): RPT-§5.1 — also reject a page that is the tail of a
     * merged buddy block: such a page has PAGE_FLAG_FREE cleared (only the
     * block head owns the flag) but it is NOT allocated, so without the
     * MERGED marker a second free of the tail would be accepted and the
     * page inserted into an order-0 list while it is already part of a
     * larger free block.
     */
    if (p->flags & (PAGE_FLAG_FREE | PAGE_FLAG_MERGED)) {
        buddy_unlock();
        log_printf(LOG_LEVEL_WARN, "free_pages: double-free detected at pa=%p, order=%u\n",
                   (void *)(uintptr_t)pa, (unsigned int)order);
        return;
    }

    /*
     * FIXED (v4.2.0): Validate that the order matches what was
     * recorded at allocation time.  A mismatch means the caller
     * passed the wrong order, which can corrupt the buddy system:
     * too small leaves buddy pages still in use, too large covers
     * adjacent memory.  (BUG-MEM-H1)
     *
     * FIXED (v4.6.0): RPT-§5.1 — reject ANY mismatch.  The old test
     * `order > p->order && p->order != 0` waved through the dangerous
     * direction: freeing a multi-page allocation as order 0 (or freeing
     * an order-0 allocation with a bogus order when p->order was 0) put
     * 2^order-1 still-used pages on a free list (metadata corruption) or
     * silently leaked the tail of the block.  Callers must always pass
     * the order they allocated with; alloc_pages() records it in the page
     * descriptor precisely so they can (kfree() does).
     */
    if (order != p->order) {
        buddy_unlock();
        log_printf(LOG_LEVEL_ERR, "free_pages: order mismatch at pa=%p: "
                   "expected %u, got %u\n",
                   (void *)(uintptr_t)pa, (unsigned int)p->order, (unsigned int)order);
        return;
    }

    /*
     * FIXED (v4.11.0): P1-6 — refuse a page that carries no allocation
     * reference.  The flags-based checks above only recognise a page the
     * allocator itself has marked (FREE/MERGED/RESERVED); a page that was
     * never handed out (or whose descriptor was never initialised, e.g. an
     * address inside a truncated UEFI memory map) has flags == 0 and
     * ref_count == 0, so the old code accepted it as an order-0 allocation
     * and merged it into the free lists — handing kernel/firmware memory to
     * the allocator.  Every legitimate direct free_pages()/free_page()
     * caller owns the reference alloc_pages() installed (ref_count == 1, or
     * > 1 for a shared page being explicitly unmapped); page_ref_dec()
     * reaches zero first and uses the ref_already_dropped path.
     */
    if (!ref_already_dropped &&
        __atomic_load_n(&p->ref_count, __ATOMIC_ACQUIRE) == 0) {
        buddy_unlock();
        log_printf(LOG_LEVEL_ERR,
                   "free_pages: refusing to free page %p (order=%u, flags=0x%x): "
                   "no allocation reference\n",
                   (void *)(uintptr_t)pa, (unsigned int)order,
                   (unsigned int)p->flags);
        return;
    }

    p->flags |= PAGE_FLAG_FREE;
    p->flags &= ~PAGE_FLAG_MERGED;
    p->order = order;
    p->ref_count = 0;

    list_add(&free_area[order], p);
    /* Guard against unsigned underflow: only decrement if enough pages
     * were previously accounted.  Double-free or freeing never-allocated
     * pages would otherwise cause stat_used_pages to wrap to ~2^64. */
    if (stat_used_pages >= (1ULL << order))
        stat_used_pages -= (1ULL << order);
    else
        stat_used_pages = 0;

    /* Try to merge with buddy */
    buddy_merge(p);

    buddy_unlock();
}

/* Public entry point: the caller still owns an allocation reference. */
void free_pages(void *ptr, uint32_t order) {
    free_pages_core(ptr, order, 0);
}

void *alloc_page(void) {
    void *p = alloc_pages(0);
    if (p) return p;
    /*
     * Out of memory: attempt to reclaim by swapping out an anonymous
     * user page, then retry once.  swap_out_any() only frees pages
     * (never allocates), so it cannot recurse back into alloc_page.
     */
    extern int swap_out_any(void);
    if (swap_out_any() > 0)
        p = alloc_pages(0);
    return p;
}

void free_page(void *page) {
    /* FIXED (v4.2.4): free_page always passes order=0, which is correct
     * for single-page allocations (alloc_page()).  For multi-page
     * allocations, use free_pages() with the correct order.  The
     * page descriptor tracks the original order, so free_pages()
     * can correctly merge with buddy.  (BUG-FREE-ORDER) */
    free_pages(page, 0);
}

struct page *get_page_struct(uint64_t phys_addr) {
    uint64_t pfn = phys_to_pfn(phys_addr);
    if (pfn == (uint64_t)-1 || pfn >= total_phys_pages) return NULL;
    return &page_array[pfn];
}

/*
 * FIXED (v4.11.0): P1-4 regression — return the block head of the order-@order
 * buddy block that contains physical page @pa.
 *
 * The buddy allocator's alignment is defined on PFNs from phys_mem_base
 * (1 MiB), so an order-9 block starts at phys_mem_base + k*2 MiB — which is
 * NOT 2 MiB aligned as a physical address.  Callers that need to find the
 * owning block (e.g. the PTE_USER sanity check in pagetable.c) must use the
 * same PFN-space arithmetic as the allocator, never a physical mask.
 */
uint64_t buddy_block_head_phys(uint64_t pa, uint32_t order) {
    if (order > MAX_ORDER) return 0;
    uint64_t pfn = phys_to_pfn(pa);
    if (pfn == (uint64_t)-1 || pfn >= total_phys_pages) return 0;
    pfn &= ~((1ULL << order) - 1);
    return pfn_to_phys(pfn);
}

/* ================================================================
 * Physical page reference counting
 *
 * FIXED (v4.6.0): RPT-§4.5 — unified page reference protocol.
 *
 * Every page returned by alloc_page()/alloc_pages() owns exactly one
 * reference.  Additional mappings (fork COW share, SysV SHM attach) take
 * one more reference; every mapping teardown (munmap, free_pagetable per
 * leaf PTE, shmdt, process exit) drops one.  The page is returned to the
 * buddy allocator only when the last reference goes away, and the whole
 * allocation is released at once (a 2 MiB huge-page allocation is freed
 * as one order-9 block, never as 512 unrelated order-0 pages).
 *
 * map_page()/unmap_page() deliberately do NOT touch the count: they are
 * wiring helpers, the caller owns the accounting.  This is the only way
 * one protocol can describe both "the page table owns the page" and
 * "another address space shares the page" without double counting.
 * ================================================================ */

uint32_t page_ref_count(uint64_t phys) {
    struct page *pg = get_page_struct(phys);
    if (!pg) return 0;
    return __atomic_load_n(&pg->ref_count, __ATOMIC_ACQUIRE);
}

int page_ref_inc(uint64_t phys) {
    struct page *pg = get_page_struct(phys);
    if (!pg) return -1;                 /* not managed by the buddy allocator */
    if (pg->flags & PAGE_FLAG_RESERVED) return -1;
    uint32_t old = __atomic_fetch_add(&pg->ref_count, 1, __ATOMIC_ACQ_REL);
    /* A reference on a page the allocator believes is free is a caller bug
     * (stale PTE).  It is repaired by the matching dec (double-free is then
     * rejected by free_pages), but log it once at debug level. */
    if (pg->flags & PAGE_FLAG_FREE) {
        log_printf(LOG_LEVEL_DEBUG, "mem: page_ref_inc on free page %p (stale pte?)\n",
                   (void *)(uintptr_t)phys);
    }
    return (int)(old + 1);
}

int page_ref_dec(uint64_t phys) {
    struct page *pg = get_page_struct(phys);
    if (!pg) return -1;

    uint32_t old = __atomic_load_n(&pg->ref_count, __ATOMIC_ACQUIRE);
    for (;;) {
        if (old == 0) {
            log_printf(LOG_LEVEL_WARN,
                       "mem: page_ref_dec underflow at %p (stale mapping freed twice?)\n",
                       (void *)(uintptr_t)phys);
            return 0;
        }
        uint32_t desired = old - 1;
        if (__atomic_compare_exchange_n(&pg->ref_count, &old, desired, (int)0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            old = desired;   /* CAS succeeded: 'old' now holds the new count */
            break;
        }
        /* CAS failed: 'old' was reloaded with the current value; retry. */
    }

    if (old != 0) return (int)old;      /* still referenced elsewhere */

    /*
     * Last reference gone.  Reserved and slab pages are never handed back
     * to the buddy allocator here: reserved pages are not managed regions
     * (MMIO/ACPI/kernel image) and slab pages are owned by their cache.
     */
    if (pg->flags & (PAGE_FLAG_RESERVED | PAGE_FLAG_SLAB | PAGE_FLAG_FREE)) {
        return 0;
    }

    uint32_t order = pg->order;
    if (order > MAX_ORDER) order = 0;
    /* FIXED (v4.11.0): P1-6 — this path already dropped the last reference,
     * so it must bypass free_pages()'s "page must be referenced" check. */
    free_pages_core((void *)(uintptr_t)phys, order, 1);
    return 0;
}

/* ================================================================
 * Slab allocator
 * ================================================================ */

static struct slab_cache slab_caches[SLAB_NUM_CACHES];
/* FIXED (v4.13.0): P3 #6 — slab_get_stats reported total_alloc as a constant
 * 0; track live slab bytes on allocation/free. */
static volatile size_t slab_live_bytes = 0;

/*
 * FIXED (v4.11.0): P2-8 — the slab path identifies an object's owning page
 * (and therefore its PFN/bitmap) from the object pointer itself, i.e. it
 * assumes "kernel virtual address == physical address" (identity map below
 * KERNEL_PHYS_MAX).  alloc_pages() enforces that invariant today, but if it
 * ever starts handing out pages outside the identity map, slab_obj_index()
 * would silently fail and the double-free detector would stop working while
 * kfree() kept accepting pointers.  Make the invariant an explicit,
 * fail-loud check at the two places that rely on it (allocation and free).
 */
static inline int slab_identity_ok(uint64_t pa) {
    return pa >= phys_mem_base && pa < KERNEL_PHYS_MAX;
}

/* Get slab cache index for a given size */
static inline int slab_size_to_index(size_t size) {
    if (size <= 32)   return 0;
    if (size <= 64)   return 1;
    if (size <= 128)  return 2;
    if (size <= 256)  return 3;
    if (size <= 512)  return 4;
    if (size <= 1024) return 5;
    if (size <= 2048) return 6;
    return 7; /* 4096 */
}

static inline size_t slab_index_to_size(int idx) {
    return (size_t)(32 << idx);  /* 32, 64, 128, 256, 512, 1024, 2048, 4096 */
}

/* FIXED (v4.6.0): RPT-§5.1 — shared helpers for the slab object layout and
 * its per-page allocation bitmap.  The bitmap is the authoritative
 * allocation state: free-list membership alone cannot tell a double free
 * from a legitimate free, and the old in-object magic value was erased by
 * kmalloc's zero-fill. */
static inline size_t slab_object_size(const struct slab_cache *cache) {
    size_t obj_size = cache->obj_size;
    if (obj_size < sizeof(void *)) obj_size = sizeof(void *);
    obj_size = (obj_size + sizeof(void *) - 1) & ~(sizeof(void *) - 1);
    return obj_size;
}

static inline int slab_obj_index(const struct page *pg, uint64_t pa,
                                 size_t obj_size) {
    if (!pg || obj_size == 0 || pa < pg->phys_addr) return -1;
    uint64_t off = pa - pg->phys_addr;
    if ((off & (obj_size - 1)) != 0) return -1;
    uint64_t idx = off / obj_size;
    if (idx >= 128) return -1;
    return (int)idx;
}

static inline int slab_bit_test(const struct page *pg, int idx) {
    if (idx < 0 || idx >= 128) return 0;
    return (int)((pg->slab_alloc_bitmap[idx >> 6] >> (idx & 63)) & 1ULL);
}

static inline void slab_bit_set(struct page *pg, int idx) {
    if (idx < 0 || idx >= 128) return;
    pg->slab_alloc_bitmap[idx >> 6] |= (1ULL << (idx & 63));
}

static inline void slab_bit_clear(struct page *pg, int idx) {
    if (idx < 0 || idx >= 128) return;
    pg->slab_alloc_bitmap[idx >> 6] &= ~(1ULL << (idx & 63));
}

/*
 * Allocate a new slab page for a cache and carve it into objects.
 *
 * FIXED (v4.6.0): RPT-§5.1 — the free objects are first threaded into a
 * PRIVATE list; the shared cache->free_list is only modified while holding
 * slab_lock.  Previously slab_grow() ran with the lock dropped (it has to:
 * alloc_page() takes buddy_lock, and the documented order is buddy before
 * slab) and pushed every object straight into cache->free_list, so its
 * non-atomic read-modify-write raced with another CPU popping under the
 * lock and could hand the same object to two callers.
 */
static int slab_grow(struct slab_cache *cache) {
    void *page = alloc_page();
    if (!page) return -1;

    /* FIXED (v4.11.0): P2-8 — the slab bookkeeping below treats the object
     * address as a physical address; a page outside the identity map would
     * break it silently.  Refuse and release the page instead. */
    if (!slab_identity_ok((uint64_t)(uintptr_t)page)) {
        log_printf(LOG_LEVEL_ERR,
                   "slab: alloc_page returned %p outside the identity-mapped "
                   "range (0x%llx..0x%llx) — page released, slab grow failed\n",
                   page, (unsigned long long)phys_mem_base,
                   (unsigned long long)KERNEL_PHYS_MAX);
        free_page(page);
        return -1;
    }

    uint8_t *base = (uint8_t *)page;
    size_t obj_size = slab_object_size(cache);
    struct page *pg = get_page_struct((uint64_t)(uintptr_t)page);
    if (!pg) {
        /* The slab needs the page descriptor to track objects; without one
         * the object could never be freed correctly. */
        free_page(page);
        return -1;
    }

    /* Build the whole chain locally: no shared state is touched here. */
    void *local = NULL;
    uint32_t count = 0;
    for (size_t i = 0; i + obj_size <= PAGE_SIZE; i += obj_size) {
        void *obj = base + i;
        *(void **)obj = local;
        local = obj;
        count++;
    }

    /* Publish the chain and the page metadata atomically under the lock. */
    {
        slab_lock();

        pg->flags |= PAGE_FLAG_SLAB;
        pg->slab_cache = cache;
        pg->slab_free_count = count;
        pg->slab_alloc_bitmap[0] = 0;
        pg->slab_alloc_bitmap[1] = 0;

        void *tail = local;
        while (tail && *(void **)tail) tail = *(void **)tail;
        if (tail) *(void **)tail = cache->free_list;
        if (local) cache->free_list = local;

        slab_unlock();
    }

    return 0;
}

void slab_init(void) {
    for (int i = 0; i < SLAB_NUM_CACHES; ++i) {
        slab_caches[i].obj_size = slab_index_to_size(i);
        slab_caches[i].objs_per_page = PAGE_SIZE / slab_caches[i].obj_size;
        slab_caches[i].partial = NULL;
        slab_caches[i].full = NULL;
        slab_caches[i].free_list = NULL;
        slab_caches[i].growing = 0;
    }
    log_printf(LOG_LEVEL_INFO, "slab: initialized %d caches (32..4096 bytes)\n", SLAB_NUM_CACHES);
}

void *kmalloc(size_t size) {
    if (size == 0) return NULL;

    /* Performance counter: kmalloc call */
    perf_inc(PERF_MALLOC_COUNT);

    if (size <= PAGE_SIZE) {
        /* Slab allocation */
        int idx = slab_size_to_index(size);
        struct slab_cache *cache = &slab_caches[idx];

        /*
         * FIXED (v4.6.0): RPT-§5.1 — bounded grow/retry loop.
         *
         * The old code had three defects in the "cache empty, someone else
         * is growing" path: it read the non-atomic `growing` flag without
         * any ordering (could miss the clear forever on a weak memory
         * model), it had no preemption/priority protection, and when the
         * wait ended it treated "the other grower has not finished yet" as
         * permanent failure (kmalloc returned NULL even though memory was
         * available a moment later).
         *
         * Now: the flag is accessed with acquire/release atomics; a waiter
         * spins a bounded time and then RETRIES the whole "pop or grow"
         * decision, becoming the grower itself if needed.  Every grow has
         * a single owner, so no double-grow and no unlocked free_list write.
         */
        for (int attempt = 0; attempt < 4; ++attempt) {
            int grew_here = 0;
            void *obj = NULL;

            {
                slab_lock();

                if (cache->free_list) {
                    obj = cache->free_list;
                    cache->free_list = *(void **)obj;

                    struct page *pg = get_page_struct((uint64_t)(uintptr_t)obj);
                    if (pg && (pg->flags & PAGE_FLAG_SLAB)) {
                        if (pg->slab_free_count > 0) pg->slab_free_count--;
                        int oi = slab_obj_index(pg, (uint64_t)(uintptr_t)obj,
                                                slab_object_size(cache));
                        /* Mark the object allocated in the bitmap. */
                        slab_bit_set(pg, oi);
                    }
                } else if (!__atomic_load_n(&cache->growing, __ATOMIC_ACQUIRE)) {
                    __atomic_store_n(&cache->growing, 1, __ATOMIC_RELEASE);
                    grew_here = 1;
                }

                slab_unlock();
            }

            if (obj) {
                /* Zero the entire slab object for security (prevent info
                 * leak).  Using cache->obj_size instead of the requested
                 * size ensures residual data from previous allocations is
                 * cleared even when the object is larger than the request
                 * (NL3 fix).  FIXED (v4.3.0): NEW-16 SLAB-INFO-LEAK. */
                memset(obj, 0, cache->obj_size);
                __sync_fetch_and_add(&slab_live_bytes, slab_object_size(cache));
                return obj;
            }

            if (grew_here) {
                int rc = slab_grow(cache);
                {
                    slab_lock();
                    __atomic_store_n(&cache->growing, 0, __ATOMIC_RELEASE);
                    slab_unlock();
                }
                if (rc != 0) {
                    log_printf(LOG_LEVEL_WARN,
                               "kmalloc: slab grow failed (size=%d)\n", (int)size);
                    /* Another grower may have succeeded; retry before
                     * giving up. */
                    continue;
                }
                continue;  /* pop from the freshly grown cache */
            }

            /* Another CPU is growing this cache: wait for it (bounded) and
             * retry the decision instead of failing outright. */
            for (int spin = 0; spin < 1000000; ++spin) {
                if (!__atomic_load_n(&cache->growing, __ATOMIC_ACQUIRE)) break;
                asm volatile ("pause" ::: "memory");
            }
        }

        log_printf(LOG_LEVEL_WARN, "kmalloc: slab allocation failed (size=%d)\n", (int)size);
        return NULL;
    }

    /* Large allocation: use page allocator directly */
    /* Align size to page boundary, calculate order.
     * Guard against integer overflow: if size + PAGE_SIZE - 1 overflows,
     * the allocation is impossibly large (close to SIZE_MAX). */
    if (size > SIZE_MAX - PAGE_SIZE) return NULL;
    size_t pages_needed = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    uint32_t order = 0;
    while ((1ULL << order) < pages_needed && order <= MAX_ORDER) order++;
    if (order > MAX_ORDER) return NULL;

    return alloc_pages(order);
}

void kfree(void *ptr) {
    if (!ptr) return;

    /* Performance counter: kfree call */
    perf_inc(PERF_FREE_COUNT);

    uint64_t pa = (uint64_t)(uintptr_t)ptr;
    /* FIXED (v4.11.0): P2-8 — slab bookkeeping (and the PFN lookup) assumes
     * an identity-mapped kernel pointer; fail loudly instead of silently
     * mis-identifying the owning page. */
    if (!slab_identity_ok(pa)) {
        log_printf(LOG_LEVEL_ERR,
                   "kfree: pointer %p is outside the identity-mapped kernel "
                   "range (0x%llx..0x%llx) — refusing\n",
                   ptr, (unsigned long long)phys_mem_base,
                   (unsigned long long)KERNEL_PHYS_MAX);
        return;
    }
    struct page *pg = get_page_struct(pa);

    if (pg && (pg->flags & PAGE_FLAG_SLAB)) {
        /* Slab object: return to free list */
        struct slab_cache *cache = (struct slab_cache*)pg->slab_cache;
        if (!cache) {
            /* FIXED (v4.2.5): BUG-KFREE-EARLY — use page-aligned physical
             * address instead of slab object address */
            free_page((void *)(uintptr_t)pg->phys_addr);
            return;
        }

        size_t obj_size = slab_object_size(cache);
        int oi = slab_obj_index(pg, pa, obj_size);

        {
            slab_lock();

            /*
             * FIXED (v4.6.0): RPT-§5.1 — double-free detection uses the
             * per-slab-page allocation bitmap, which is authoritative and
             * cannot be forged or erased by object contents.  The old
             * in-object magic value was cleared by kmalloc()'s zero-fill
             * (so a genuine double free after reallocation went unnoticed)
             * and could be planted by user data to make a valid free abort.
             */
            if (oi < 0) {
                slab_unlock();
                log_printf(LOG_LEVEL_ERR,
                           "slab: kfree of non-slab-aligned pointer %p\n", ptr);
                return;
            }
            if (!slab_bit_test(pg, oi)) {
                slab_unlock();
                log_printf(LOG_LEVEL_ERR,
                           "slab: double free detected at %p (object %d)\n", ptr, oi);
                return;
            }
            slab_bit_clear(pg, oi);

            if (slab_live_bytes >= obj_size)
                __sync_fetch_and_sub(&slab_live_bytes, obj_size);
            /* Zero memory before returning to free list (prevent info leak) */
            memset(ptr, 0, cache->obj_size);

            *(void**)ptr = cache->free_list;
            cache->free_list = ptr;

            /*
             * FIXED (v4.1.4): Track free objects per slab page and reclaim
             * pages when all objects are free.  Without this, slab pages
             * are never returned to the buddy allocator, causing unbounded
             * memory growth.  (BUG 3.2)
             */
            if (pg->slab_free_count < 0xFFFFFFu) pg->slab_free_count++;
            if (pg->slab_free_count >= cache->objs_per_page &&
                pg->slab_alloc_bitmap[0] == 0 && pg->slab_alloc_bitmap[1] == 0) {
                /* All objects in this page are free — reclaim the page.
                 * Scan the free list and remove all objects belonging to
                 * this page, then free the page back to the buddy allocator. */
                uint64_t page_start = pg->phys_addr;
                uint64_t page_end   = page_start + PAGE_SIZE;

                void **prev_ptr = &cache->free_list;
                void *cur = cache->free_list;
                while (cur) {
                    uint64_t cur_pa = (uint64_t)(uintptr_t)cur;
                    if (cur_pa >= page_start && cur_pa < page_end) {
                        /* This object belongs to the reclaimed page — unlink */
                        *prev_ptr = *(void**)cur;
                        cur = *prev_ptr;
                    } else {
                        prev_ptr = (void**)cur;
                        cur = *(void**)cur;
                    }
                }

                /* Clear page flags and return to buddy allocator.
                 * FIXED (v4.2.4): Use pg->phys_addr instead of ptr.
                 * ptr is a slab object address (not page-aligned), so
                 * free_page(ptr) would calculate the wrong PFN, corrupting
                 * the buddy allocator metadata.  pg->phys_addr is the
                 * page-aligned physical address of the slab page.  (BUG-MEM-SLAB) */
                pg->flags &= ~PAGE_FLAG_SLAB;
                pg->slab_cache = NULL;
                pg->slab_free_count = 0;
                pg->slab_alloc_bitmap[0] = 0;
                pg->slab_alloc_bitmap[1] = 0;
                slab_unlock();
                free_page((void *)(uintptr_t)pg->phys_addr);
                return;
            }

            slab_unlock();
        }
        return;
    }

    /* Not a slab page: treat as page allocation.  alloc_pages() stores the
     * order in the page descriptor, so we can free it correctly. */
    uint32_t order = pg ? pg->order : 0;
    free_pages(ptr, order);
}

/* ================================================================
 * Statistics
 * ================================================================ */

void mem_get_stats(uint64_t *total, uint64_t *free, uint64_t *used) {
    /*
     * FIXED (v4.6.0): RPT-§5.1 — clamp instead of underflowing.  The two
     * counters are maintained by different code paths (boot reservation vs.
     * runtime alloc/free); if they ever drift, `total - used` wrapped to
     * ~2^64 and every caller reported a nonsensical free-memory figure.
     */
    uint64_t total_bytes = stat_total_pages * PAGE_SIZE;
    uint64_t used_bytes  = stat_used_pages  * PAGE_SIZE;
    if (used_bytes > total_bytes) used_bytes = total_bytes;
    if (total) *total = total_bytes;
    if (used)  *used  = used_bytes;
    if (free)  *free  = total_bytes - used_bytes;
}

void slab_get_stats(size_t *total_alloc, size_t *total_free) {
    *total_alloc = slab_live_bytes;
    *total_free  = 0;
    /* Simplified: count objects in free lists across all caches */
    slab_lock();
    for (int i = 0; i < SLAB_NUM_CACHES; ++i) {
        void *obj = slab_caches[i].free_list;
        while (obj) {
            *total_free += slab_caches[i].obj_size;
            obj = *(void**)obj;
        }
    }
    slab_unlock();
}
