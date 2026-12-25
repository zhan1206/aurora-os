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
#include "include/portio.h"   /* M: #PF 现场输出需要 inb/outb */
#include "include/log.h"
#include "include/assert.h"
#include "mem.h"
#include "smp.h"
#include "signal.h"
#include "sched.h"
#include "perf.h"
#include "vfs.h"       /* FIXED (v4.5.1): P1-MMAP-FILE — vfs_close/vfs_file_dup */
#include "swap.h"      /* FIXED (v4.5.1): P2-SWAP — swap-in on page fault */
#include "user_copy.h" /* FIXED (v4.15.0): P0-1/P1-G — kernel copy-primitive fixup */
#include "include/userspace.h" /* USER_ADDR_MAX (P1-G lazy-alloc bound) */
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
 *
 * FIXED (v4.11.0): lock order documented and enforced by inspection:
 *
 *     pt_lock  ->  tlb_defer_lock  ->  buddy_lock (mem.c)
 *
 * A pt_lock holder may drop page references (alloc_table_page(),
 * page_ref_dec(), the deferred-free drain), which takes the buddy lock;
 * the reverse order is forbidden everywhere (nothing in mem.c calls into
 * the page-table layer).  Every pt_lock acquisition happens with
 * interrupts ENABLED first and masks them only after the lock is held
 * (the v4.7.5 discipline) so a CPU queued on pt_lock can still service a
 * TLB-shootdown IPI.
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

    /* M9: firmware runtime services may live above the 1 GiB identity map. */
    kernel_window_init();
}

/*
 * M9: map physical 0..4 GiB into the high kernel window with 2 MiB pages.
 *
 * 2048 huge pages = 4 PDPT entries + 4 PD pages (20 KiB), all in the
 * kernel half of the PML4, so clone_kernel_pml4()/exec() inherit it.
 * Executable on purpose: after SetVirtualAddressMap() the firmware's own
 * ResetSystem/GetTime code runs from these virtual addresses.
 */
void kernel_window_init(void) {
    static int done = 0;
    if (done) return;
    done = 1;

    uint64_t cr3 = get_kernel_cr3();

    /*
     * The Multiboot entry code (kernel/entry.S) already installs this
     * window before the first C instruction: the BIOS/VBE framebuffer lives
     * at 0xFD000000 and the splash console draws to it long before the page
     * allocator exists.  Only build it here on boot paths that did not
     * (currently none, but keep the check so a future loader cannot end up
     * with two different mappings of the same VA range).
     */
    {
        uint64_t *pml4 = phys_to_virt(cr3);
        int idx = (int)((KERNEL_WINDOW_BASE >> 39) & 511);
        if (pml4[idx] & PTE_PRESENT) {
            log_printf(LOG_LEVEL_INFO,
                       "pagetable: runtime window 0x%llx already mapped by the "
                       "entry code\n", (unsigned long long)KERNEL_WINDOW_BASE);
            return;
        }
    }

    /*
     * FIXED (v4.11.0): P1-5 — this C fallback is only safe before SMP
     * bring-up.
     *
     * It maps into the shared kernel page table through map_huge_page_2mb(),
     * which takes pt_lock and broadcasts TLB invalidations.  The calls below
     * implicitly relied on num_cpus == 0 (so smp_tlb_shootdown_all() degrades
     * to a local flush): main.c calls page_table_init() long before
     * irq_init()/smp_init(), and if anyone reordered those, the broadcast
     * would send IPIs through an IDT that is not loaded yet (or wait for
     * ACKs from CPUs that are still in the trampoline).  Make the
     * precondition explicit instead of relying on call order; the normal
     * boot path never reaches this code because entry.S already installs the
     * window.
     */
    if (num_cpus > 1) {
        log_printf(LOG_LEVEL_ERR,
                   "pagetable: kernel_window_init: C fallback must run before "
                   "SMP bring-up (num_cpus=%d); refusing to broadcast TLB "
                   "invalidations this early\n", num_cpus);
        return;
    }

    int mapped = 0;
    for (uint64_t pa = 0; pa < KERNEL_WINDOW_SIZE; pa += 0x200000ULL) {
        if (map_huge_page_2mb(cr3, KERNEL_WINDOW_BASE + pa, pa,
                              PTE_RW) != 0) {
            log_printf(LOG_LEVEL_WARN,
                       "pagetable: runtime window mapping stopped at %llu MiB\n",
                       (unsigned long long)(pa >> 20));
            return;
        }
        mapped++;
    }
    log_printf(LOG_LEVEL_INFO,
               "pagetable: runtime window 0x%llx..0x%llx mapped (%d x 2MiB)\n",
               (unsigned long long)KERNEL_WINDOW_BASE,
               (unsigned long long)KERNEL_WINDOW_END, mapped);
}

void *kernel_window_ptr(uint64_t phys) {
    if (phys >= KERNEL_WINDOW_SIZE) return NULL;
    return (void *)(uintptr_t)(KERNEL_WINDOW_BASE + phys);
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
static uint64_t split_huge_page(uint64_t *pd, int pd_idx);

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
            if (!split_huge_page(pd, (int)pd_idx)) continue;
            log_printf(LOG_LEVEL_DEBUG, "pagetable: rodata_protect: split done\n");
        }

        uint64_t *pt = phys_to_virt(pd[pd_idx] & PTE_ADDR_MASK);

        /* Clear RW bit.
         * FIXED (v4.6.0): RPT-§5.2 — broadcast the invalidation.  Other CPUs
         * may cache the writable translation of the kernel's .rodata through
         * the shared kernel page table, so a local invlpg() alone left the
         * protection ineffective on SMP. */
        pt[pt_idx] &= ~PTE_RW;
        invlpg(va);
        smp_tlb_shootdown(va);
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
        if (!split_huge_page(pd, (int)pd_idx)) return;
    }

    uint64_t *pt = phys_to_virt(pd[pd_idx] & PTE_ADDR_MASK);
    pt[pt_idx] = 0;  /* not present */
    invlpg(va);
    /* FIXED (v4.6.0): RPT-§5.2 — the guard page lives in the shared kernel
     * page table; other CPUs must drop their translation too. */
    smp_tlb_shootdown(va);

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

/*
 * FIXED (v4.6.0): RPT-§4.5 — the local reference-counting helpers were
 * removed: page_ref_count()/page_ref_inc()/page_ref_dec() are now a single
 * kernel-wide protocol implemented in mem.c (see mem.h).  Having two
 * different "page_ref_dec" implementations (the local one never returned a
 * page to the buddy allocator) is exactly what made their accounting drift
 * apart.  Page-table pages are reference counted like any other page:
 * alloc_table_page() allocates them with one reference and every teardown
 * path drops that reference through page_ref_dec().
 */

/* Release one reference to a page-table page (returns it to the buddy
 * allocator when it was the last reference). */
static inline void release_table_page(uint64_t pa) {
    if (pa) (void)page_ref_dec(pa);
}

/* ================================================================
 * FIXED (v4.11.0): P0-5 — bounded delayed-release queue for physical pages
 * whose TLB invalidation could NOT be confirmed.
 *
 * map_page()/map_huge_page_2mb() install the replacement PTE first and only
 * then drop the old page's mapping reference, so that "a stale translation
 * can never point at a page that is already released".  That invariant only
 * holds when the invalidating shootdown was confirmed on every online CPU.
 * Both give-up paths of the shootdown protocol (mailbox busy, ACK timeout)
 * used to be silent and the caller released the old page anyway: a remote
 * CPU could keep translating the VA through its stale TLB entry while the
 * page was already back in the buddy allocator and reused (cross-process
 * UAF / data corruption).  The ACK-timeout path really does execute during
 * an ordinary -smp 4 boot (see LIMITATIONS.md), so this is not theoretical.
 *
 * A page that missed its flush is queued here instead of being released.
 * Each entry remembers the CPUs that missed the ACK and the generation of
 * the last FULL-flush request published to them.  smp_tlb_shootdown_ex()
 * escalates retries to a full flush, and a full flush is a superset of the
 * single-page invalidation we failed to deliver, so the page may be
 * released as soon as every such CPU's confirmed full-flush generation
 * (smp_tlb_fullflush_gen(), advanced by the remote IPI handler even when
 * the sender already gave up) reaches the recorded value.
 *
 * The queue is static/bounded; an entry that is never confirmed is a
 * deliberate, counted leak (safe: a leak can never be a UAF).  It must be
 * usable from the page-fault path, so it never allocates.
 *
 * Lock ordering: pt_lock -> tlb_defer_lock -> buddy_lock.  Never the other
 * way round; in particular no path may take pt_lock while holding
 * tlb_defer_lock (nothing here does).
 * ================================================================ */
#define TLB_DEFER_MAX 256
struct tlb_defer_entry {
    uint64_t pa;                  /* physical address to page_ref_dec() */
    uint32_t wait_mask;           /* CPUs that still owe a full flush */
    uint32_t wait_gen[MAX_CPUS];  /* required full-flush generation per CPU */
};
static struct tlb_defer_entry tlb_defer_q[TLB_DEFER_MAX];
static int tlb_defer_count;
static spinlock_t tlb_defer_lock = {0};
static uint64_t tlb_defer_leaked;      /* dropped because the queue was full */
static uint64_t tlb_defer_released;    /* eventually released to the buddy */
static uint64_t tlb_defer_warned;      /* rate limit for "deferred" reports */

/* Queue @pa for release once every CPU in @fail->mask has proved a full
 * flush at the recorded generation.  Caller does NOT keep a reference: this
 * takes over the page_ref_dec() the immediate path would have done. */
static void tlb_defer_enqueue(uint64_t pa, const struct tlb_flush_fail *fail) {
    if (!pa || !fail || fail->mask == 0) return;

    /* v4.7.5 lock discipline: wait for the lock with interrupts enabled,
     * mask them only inside the critical section. */
    spin_lock(&tlb_defer_lock);
    uint64_t irq = irq_save();
    if (tlb_defer_count >= TLB_DEFER_MAX) {
        tlb_defer_leaked++;
        uint64_t leaked = tlb_defer_leaked;
        spin_unlock(&tlb_defer_lock);
        irq_restore(irq);
        /* Report the first few leaks and then a periodic summary: a full
         * queue is a correctness-vs-liveness trade (leak, never UAF), but it
         * must never be silent. */
        if (leaked <= 4 || (leaked & 0x3F) == 0) {
            log_printf(LOG_LEVEL_ERR,
                       "pagetable: deferred-free queue full, leaking page %p "
                       "(total leaked=%llu) to keep it out of the buddy allocator\n",
                       (void *)(uintptr_t)pa, (unsigned long long)leaked);
        }
        return;
    }
    struct tlb_defer_entry *e = &tlb_defer_q[tlb_defer_count++];
    e->pa = pa;
    e->wait_mask = fail->mask;
    for (int c = 0; c < MAX_CPUS; c++) e->wait_gen[c] = fail->gen[c];
    spin_unlock(&tlb_defer_lock);
    irq_restore(irq);

    if (tlb_defer_warned < 4) {
        tlb_defer_warned++;
        log_printf(LOG_LEVEL_WARN,
                   "pagetable: TLB invalidation unconfirmed, deferring release "
                   "of page %p (mask=0x%x)\n",
                   (void *)(uintptr_t)pa, (unsigned)fail->mask);
    }
}

/*
 * FIXED (v4.12.0): §8 #16 — the deferred-release counters are now readable.
 *
 * The v4.11.0 repair ledger claimed "the deferred/leaked counters can be
 * inspected in /proc", but both were file-static and nothing ever printed
 * them: the deliberate-leak safety valve was unobservable, so an operator
 * could not tell a healthy machine from one that had been leaking pages for
 * hours.  These accessors are consumed by /proc/tlb.
 */
void pagetable_tlb_defer_stats(uint64_t *leaked, uint64_t *released,
                               int *pending, int *capacity) {
    /* FIXED (v4.13.0): verification report §7 #3 — same acquire order as
     * the enqueue/drain paths (lock, then mask interrupts). */
    spin_lock(&tlb_defer_lock);
    uint64_t irq = irq_save();
    if (leaked)   *leaked   = tlb_defer_leaked;
    if (released) *released = tlb_defer_released;
    if (pending)  *pending  = tlb_defer_count;
    if (capacity) *capacity = TLB_DEFER_MAX;
    irq_restore(irq);
    spin_unlock(&tlb_defer_lock);
}

/* Release every queued page whose required full flushes have been proved. */
void pagetable_tlb_deferred_drain(void) {    /* Same lock discipline as the enqueue path: wait with interrupts on. */
    spin_lock(&tlb_defer_lock);
    uint64_t irq = irq_save();
    int keep = 0;
    for (int i = 0; i < tlb_defer_count; i++) {
        struct tlb_defer_entry *e = &tlb_defer_q[i];
        int ready = 1;
        for (int c = 0; c < MAX_CPUS; c++) {
            if (!(e->wait_mask & (1u << c))) continue;
            if (smp_tlb_fullflush_gen(c) < e->wait_gen[c]) {
                ready = 0;
                break;
            }
        }
        if (!ready) {
            if (keep != i) tlb_defer_q[keep] = *e;
            keep++;
            continue;
        }
        uint64_t pa = e->pa;
        tlb_defer_released++;
        /* One mapping reference.  page_ref_dec() frees the page (at its
         * recorded order) when this was the last reference. */
        (void)page_ref_dec(pa);
    }
    tlb_defer_count = keep;
    spin_unlock(&tlb_defer_lock);
    irq_restore(irq);
}

/* Release @pa immediately when the invalidation was confirmed, otherwise
 * hand it to the deferred queue.  This is the single decision point used by
 * every reference-dropping path in this file. */
static void tlb_release_or_defer(uint64_t pa,
                                 const struct tlb_flush_fail *fail) {
    if (!pa) return;
    if (!fail || fail->mask == 0) {
        (void)page_ref_dec(pa);
        return;
    }
    /*
     * Do not defer a reference that does not exist.  A kernel identity
     * mapping points at RAM without holding an allocation reference, so the
     * matching drop is a no-op underflow guard; keeping it immediate (the
     * pre-v4.11.0 behaviour) avoids the far worse case of queueing a dec
     * that would later hit a page that the allocator has since handed out
     * again.
     */
    if (page_ref_count(pa) == 0) {
        (void)page_ref_dec(pa);
        return;
    }
    tlb_defer_enqueue(pa, fail);
}

/*
 * FIXED (v4.15.1): P3-19 — bulk release for the syscall layer's unmap
 * batches.  When the batch's full-flush attempt failed (fail->mask != 0)
 * syscall.c used to leak those pages; they now go through the same bounded
 * deferred-release queue as every other path in this file, and retire once a
 * later confirmed full flush covers the lagging CPUs.
 */
void pagetable_tlb_release_batch(uint64_t *pa, int count,
                                 const struct tlb_flush_fail *fail) {
    if (!pa || count <= 0) return;
    if (!fail || fail->mask == 0) {
        for (int i = 0; i < count; i++) (void)page_ref_dec(pa[i]);
        return;
    }
    for (int i = 0; i < count; i++) tlb_release_or_defer(pa[i], fail);
}

/*
 * FIXED (v4.11.0): P1-4 — validate a physical address that is about to be
 * installed as a USER-accessible mapping.
 *
 * The vaddr side has always been strict (no user mapping below 1 GiB, which
 * would alias the kernel identity map), but the paddr side accepted any
 * value: a caller that wires kernel memory into a PTE_USER|PTE_RW leaf
 * creates a user-writable alias of kernel data that SMEP/SMAP cannot stop.
 * All current in-tree callers pass freshly allocated buddy pages, so this is
 * defense in depth, not a reachable bug today.
 *
 * Requirements: page-aligned, managed by the buddy allocator, belonging to a
 * LIVE allocation (not reserved/free/merged), with a reference held by the
 * allocator.
 *
 * FIXED (v4.11.0): P1-4 regression — a compound (order > 0) allocation tags
 * only its HEAD descriptor: alloc_pages() resets every descriptor in the
 * block and then sets order/ref_count on the head only, so an interior page
 * is legitimately flags==0 / order==0 / ref_count==0.  The first version of
 * this check required ref_count > 0 on the given page, which rejected the
 * second and later pages of any >order-0 allocation and broke gui_map():
 * the GUI client framebuffer is kmalloc(w*h*4) (drm.c), which uses
 * alloc_pages(order) for >4 KiB sizes (e.g. 320x200x4 = 256000 B -> order 6),
 * and sys_gui_map() installs one PTE_USER per 4 KiB page of it.  The check
 * must therefore resolve an interior page to its allocation head.
 *
 * The head is found arithmetically: for each possible block order o, the
 * only candidate head is paddr rounded down to 2^o pages, and it is accepted
 * only when its descriptor is a live allocation head (order == o, no
 * FREE/MERGED/RESERVED flag, ref_count > 0).  This cannot accept a freed or
 * unmanaged page: every page of a free block carries FREE or MERGED (the
 * buddy allocator only clears the flags for the block it hands out), and a
 * page never covered by a live head has no candidate that satisfies the
 * order test.
 *
 * NOTE: SLAB pages are accepted on purpose — kernel heap pages are
 * legitimately user-mapped today (the GUI client framebuffer is kmalloc'd);
 * flagging them here would break that path.  They are order-0 allocation
 * heads with a live reference, which the fast path already covers.
 */
static int user_phys_is_valid(uint64_t paddr) {
    if (paddr & (PAGE_SIZE - 1)) return 0;
    struct page *pg = page_of_phys(paddr);
    if (!pg) return 0;

    /* Fast path: the given page is the allocation head itself (order 0 or a
     * compound block head, including slab pages). */
    if (!(pg->flags & (PAGE_FLAG_RESERVED | PAGE_FLAG_FREE | PAGE_FLAG_MERGED)) &&
        page_ref_count(paddr) > 0) {
        return 1;
    }

    /* Interior page of a compound allocation: resolve it to the block head.
     * MAX_ORDER is 10 (4 MiB), so at most 10 candidate alignments.
     *
     * FIXED (v4.11.0): P1-4 follow-up — the head is resolved in PFN space via
     * buddy_block_head_phys().  phys_mem_base is 1 MiB, so an order-9 block
     * starts at 1 MiB + k*2 MiB, which is NOT 2 MiB aligned as a physical
     * address; the old physical mask here resolved the wrong descriptor and
     * rejected the interior pages of every >1 MiB kmalloc buffer — exactly the
     * GUI_MAP framebuffer path (drm window buffers are kmalloc'd and larger
     * than one page), i.e. a regression of the P1-4 hardening.
     */
    for (uint32_t o = 1; o <= MAX_ORDER; o++) {
        uint64_t head = buddy_block_head_phys(paddr, o);
        if (head == 0 || head == paddr) continue;   /* unmapped / not interior */
        struct page *hp = page_of_phys(head);
        if (!hp) continue;
        if (hp->flags & (PAGE_FLAG_RESERVED | PAGE_FLAG_FREE | PAGE_FLAG_MERGED))
            continue;
        if (hp->order != o) continue;
        if (page_ref_count(head) == 0) continue;
        return 1;
    }
    return 0;
}


/*
 * split_huge_page: Split a 2MB huge page PD entry into a PT with 512 × 4KB entries.
 * @pd:       pointer to the page directory
 * @pd_idx:   index of the huge page entry in the PD
 * Returns:   physical address of the new PT, or 0 on failure.
 *
 * FIXED (v4.6.0): RPT-§5.2 — the old reference accounting was wrong in both
 * directions and has been replaced by the unified page_ref protocol:
 *
 *  - Kernel identity-mapped huge pages (no PTE_USER) map ordinary physical
 *    memory that is not owned by a user mapping.  The old code did 512
 *    page_ref_inc()s and one page_ref_dec() of the base on them — pure
 *    noise on reserved/unmanaged descriptors.  They are now only re-written.
 *
 *  - User 2MB pages are one order-9 allocation with a single reference on
 *    the head page.  Splitting transfers that reference to the head 4 KiB
 *    mapping and gives each interior sub-page its own mapping reference
 *    (0 -> 1), then retags the head descriptor as order 0 so that the later
 *    per-page page_ref_dec() frees 4 KiB pages instead of trying to free
 *    the whole block 512 times.
 *
 *  - A SHARED user huge page (head ref > 1, e.g. the read-only huge segment
 *    shared by fork) must not be split: the other address space keeps a PS
 *    entry whose single block reference would then be freed as an order-0
 *    page, and the 511 sub-pages it still maps would have been returned to
 *    the buddy allocator already.  Refuse the split; callers either share
 *    the page as-is or COW it at 2 MiB granularity (pf_handler_c).
 */
static uint64_t split_huge_page(uint64_t *pd, int pd_idx) {
    uint64_t huge_entry = pd[pd_idx];
    if (!(huge_entry & PTE_PS)) return 0;  /* not a huge page */

    uint64_t huge_base  = huge_entry & PTE_ADDR_MASK;
    uint64_t huge_flags = huge_entry & ~PTE_ADDR_MASK;   /* includes NX */
    int is_user = (huge_entry & PTE_USER) != 0;

    log_printf(LOG_LEVEL_DEBUG, "pagetable: split_huge_page: pd=%p pd_idx=%d entry=%p\n",
               (void *)pd, pd_idx, (void *)(uintptr_t)huge_entry);

    if (is_user && page_ref_count(huge_base) > 1) {
        log_printf(LOG_LEVEL_WARN,
                   "pagetable: split_huge_page: refusing to split shared 2MB page at %p (ref=%u)\n",
                   (void *)(uintptr_t)huge_base, (unsigned)page_ref_count(huge_base));
        return 0;
    }

    uint64_t pt_phys = alloc_table_page();
    log_printf(LOG_LEVEL_DEBUG, "pagetable: split_huge_page: pt_phys=%p\n",
               (void *)(uintptr_t)pt_phys);
    if (!pt_phys) return 0;

    uint64_t *new_pt = phys_to_virt(pt_phys);
    uint64_t leaf_flags = (huge_flags & ~PTE_PS) | PTE_PRESENT |
                          PTE_ACCESSED | PTE_DIRTY;
    for (int i = 0; i < 512; i++) {
        uint64_t pa = huge_base + (uint64_t)i * 4096;
        new_pt[i] = pa | leaf_flags;
        if (is_user && i > 0) {
            /* Interior sub-pages had no reference of their own; each 4 KiB
             * mapping now owns one.  The head sub-page inherits the block's
             * existing reference. */
            (void)page_ref_inc(pa);
        }
    }

    if (is_user) {
        struct page *head = page_of_phys(huge_base);
        if (head) head->order = 0;   /* freed as 4 KiB pages from now on */
    }

    /* Replace PD entry with pointer to new PT */
    pd[pd_idx] = pt_phys | PTE_STRUCT_FLAGS;

    /*
     * FIXED (v4.2.4): Use smp_tlb_shootdown() instead of local invlpg().
     * On SMP systems, other CPUs may still have stale 2MB TLB entries
     * for this region.  Without broadcasting the TLB invalidation, a
     * remote CPU could continue using the 2MB huge page mapping while
     * this CPU sees the new 4KB page table, leading to data corruption.
     * (BUG-SPLIT-TLB)
     * FIXED (v4.7.5): one full-flush broadcast instead of 512 per-page
     * shootdowns.  Each shootdown waits for an ACK from every CPU, and this
     * loop runs with pt_lock held and IF=0; on -smp 4 that kept pt_lock shut
     * for long enough that concurrent TLB requests timed out on this CPU
     * ("tlb: ACK timeout from CPU 3 ... its TLB may be stale").  A full flush
     * is a superset of the 2MB range and needs a single ACK round.
     */
    smp_tlb_shootdown_all();

    return pt_phys;
}

/* ================================================================
 * map_page — unchanged from v2 (intermediate tables kernel-only)
 * ================================================================ */

/*
 * map_page: install a single 4KB mapping.
 *
 * FIXED (v4.6.0): RPT-§4.1/§4.5/§5.2 — this function changed in four places:
 *
 *  1. REFERENCE PROTOCOL: it no longer takes a reference on the NEW page
 *     (the caller already owns the allocation reference, see mem.h); it
 *     only drops the reference belonging to a mapping it replaces.  The
 *     old unconditional page_ref_inc(paddr) made every mapped page cost
 *     two references while free_pagetable() dropped only one, so process
 *     exit never freed any user page.
 *  2. USER BELOW 1 GiB: the low 1 GiB is the kernel's identity map, shared
 *     by every address space.  Installing a PTE_USER entry there requires
 *     splitting the shared kernel identity tables and makes a user virtual
 *     address alias physical kernel memory (the execve ET_EXEC-@-0x400000
 *     attack).  User mappings below KERNEL_PHYS_MAX are rejected for every
 *     address space, including the boot page table (the in-kernel
 *     self-tests had their scratch pages moved above 1GiB in the same
 *     change).
 *  3. 1 GiB huge page in the PDPT cannot be split by this function; fail
 *     cleanly instead of treating the large-page entry as a PD pointer.
 *  4. TLB: replacing an existing translation requires a broadcast
 *     invalidation even when the old page is not freed (another CPU may
 *     still cache the old VA->PA translation).
 */
int map_page(uint64_t pml4_phys, uint64_t vaddr, uint64_t paddr, uint64_t flags) {
    if (!pml4_phys) return -1;

    /* RPT-§4.1 — never wire a user-accessible page into the low 1GiB kernel
     * identity region (see user_page_present for the policy details). */
    if ((flags & PTE_USER) && vaddr < KERNEL_PHYS_MAX) {
        log_printf(LOG_LEVEL_ERR,
                   "pagetable: map_page: refusing user mapping at %p inside the 0-1GiB kernel identity region\n",
                   (void *)(uintptr_t)vaddr);
        return -1;
    }

    /*
     * FIXED (v4.11.0): P1-4 — a user-accessible leaf must point at a page
     * the buddy allocator actually manages and currently owns.  Anything
     * else would create a user alias of kernel/MMIO/reserved memory.
     */
    if ((flags & PTE_USER) && !user_phys_is_valid(paddr)) {
        log_printf(LOG_LEVEL_ERR,
                   "pagetable: map_page: refusing user mapping of unmanaged/reserved "
                   "physical address %p (va=%p)\n",
                   (void *)(uintptr_t)paddr, (void *)(uintptr_t)vaddr);
        return -1;
    }

    /*
     * FIXED (v4.7.5): acquire pt_lock BEFORE masking interrupts.
     *
     * Every task-context page-table operation used to do irq_save() first,
     * so a CPU queued on pt_lock waited with IF=0 and could not service a
     * TLB-shootdown IPI.  The holder then timed out waiting for that CPU's
     * ACK ("tlb: ACK timeout from CPU 3", sender CPU 0) and escalated to a
     * full flush; with three timeouts in a row it gave up and left a possibly
     * stale TLB.  Waiting with interrupts enabled lets the waiter ACK; the
     * critical section itself is still protected by irq_save() below, so no
     * interrupt can re-enter the page-table code while it is being mutated.
     */
    spin_lock(&pt_lock);
    uint64_t irq_flags = irq_save();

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
        /* PML4 entries never carry PS; they are always table pointers. */
        pdpt_phys = entry & PTE_ADDR_MASK;
        if ((flags & PTE_USER) && !(entry & PTE_USER)) {
            /* RPT-§4.1 — user mappings never live below 1GiB (rejected
             * above), so this only upgrades the user-half subtree entry. */
            if (vaddr >= KERNEL_PHYS_MAX) {
                pml4[pml4_idx] = entry | PTE_USER;
            }
        }
    }

    uint64_t *pdpt = phys_to_virt(pdpt_phys);
    entry = pdpt[pdpt_idx];
    uint64_t pd_phys;

    if (!(entry & PTE_PRESENT)) {
        pd_phys = alloc_table_page();
        if (!pd_phys) goto fail;
        pdpt[pdpt_idx] = pd_phys | struct_flags;
    } else if (entry & PTE_PS) {
        /* RPT-§5.2 — a 1 GiB page cannot be split here (it would need 512
         * PT pages and its own reference accounting); fail rather than
         * interpreting the physical address as a page directory. */
        log_printf(LOG_LEVEL_ERR,
                   "pagetable: map_page: cannot split 1GiB huge page for %p\n",
                   (void *)(uintptr_t)vaddr);
        goto fail;
    } else {
        pd_phys = entry & PTE_ADDR_MASK;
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
        pt_phys = split_huge_page(pd, (int)pd_idx);
        if (!pt_phys) goto fail;
    } else {
        pt_phys = entry & PTE_ADDR_MASK;
    }

    uint64_t *pt = phys_to_virt(pt_phys);
    uint64_t old_pte = pt[pt_idx];
    uint64_t new_page = paddr & PTE_ADDR_MASK;

    /*
     * Overwrite: the new PTE is installed first and the old page's mapping
     * reference is dropped afterwards, so a stale translation can never
     * point at a page that was already released.  The broadcast flush
     * happens between the two (see RPT-§5.2).
     */
    /*
     * FIXED (v4.11.0): P3 — pass only the real 4KB leaf permission bits
     * through.  `flags & 0xFFF` used to forward bit 7 (PTE_PS) as well, but
     * in a 4KB PTE that bit is PAT: an accidental PTE_PS in @flags silently
     * changed the cache attribute of the page.  PTE_PS is meaningful only on
     * PDE/PDPTE entries (map_huge_page_2mb() sets it itself).
     */
    pt[pt_idx] = new_page | (flags & (0xFFFULL & ~PTE_PS)) | PTE_PRESENT;
    if (flags & PTE_NX) pt[pt_idx] |= PTE_NX;

    if (old_pte & PTE_PRESENT) {
        invlpg(vaddr);
        /*
         * FIXED (v4.11.0): P0-5 — only release the old page when every CPU
         * confirmed that it dropped the stale translation.  When a target
         * missed the ACK (or its mailbox was busy) the page is handed to the
         * bounded delayed-release queue instead of the buddy allocator; a
         * remote CPU must never be able to touch a page that is already
         * recyclable (cross-process UAF).
         */
        struct tlb_flush_fail flush_fail;
        (void)smp_tlb_shootdown_ex(0, vaddr, &flush_fail);
        uint64_t old_page = old_pte & PTE_ADDR_MASK;
        /*
         * FIXED (v4.14.0): P2-1 — a PTE_DONTCOPY leaf is a borrowed
         * mapping (kernel GUI framebuffer); it never took a page reference,
         * so replacing it must not drop one.
         */
        if (old_page && old_page != new_page && !(old_pte & PTE_DONTCOPY)) {
            /* One mapping fewer for the old page; frees it when this was
             * the last mapping (or hands the 2MB block back for huge). */
            tlb_release_or_defer(old_page, &flush_fail);
        }
    } else {
        /* FIXED (v4.13.0): AUDIT-P1-6 — overwriting a swap PTE replaces the
         * mapping; release the swap slot it encoded or the slot leaks. */
        if (swap_pte_is_swap(old_pte)) swap_slot_release_pte(old_pte);
        invlpg(vaddr);
    }

    irq_restore(irq_flags);
    spin_unlock(&pt_lock);
    return 0;

fail:
    irq_restore(irq_flags);
    spin_unlock(&pt_lock);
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
 * map_huge_page_2mb: Map a 2MB-aligned virtual range as one 2MB huge page.
 *
 * FIXED (v4.6.0): RPT-§5.2 — the old "if a 4KB page table already exists,
 * free it and replace the PDE" path destroyed up to 512 live 4KB mappings
 * with no reference accounting: the data pages stayed allocated but became
 * unreachable (a leak plus silent data loss) and the PT was released with a
 * hand-rolled ref-count dance.
 *
 * Now every pre-existing leaf mapping in the range is unmapped and its
 * mapping reference is dropped through page_ref_dec() (a page COW-shared
 * with another address space survives), the now-unused PT is released via
 * the same protocol, an existing huge PDE's block reference is dropped
 * before replacement, and the whole 2MB range is invalidated on all CPUs.
 *
 * A user mapping below 1 GiB is rejected for the same reason as map_page.
 *
 * The caller must ensure @vaddr and @paddr are 2MB aligned.  Used by
 * elfloader for large LOAD segments.  (H-28)
 */
int map_huge_page_2mb(uint64_t pml4_phys, uint64_t vaddr, uint64_t paddr, uint64_t flags) {
    if (!pml4_phys) return -1;
    if ((vaddr & 0x1FFFFFULL) || (paddr & 0x1FFFFFULL)) {
        log_printf(LOG_LEVEL_ERR,
                   "pagetable: map_huge_page_2mb: unaligned va=%p pa=%p\n",
                   (void *)(uintptr_t)vaddr, (void *)(uintptr_t)paddr);
        return -1;
    }
    if ((flags & PTE_USER) && vaddr < KERNEL_PHYS_MAX) {
        log_printf(LOG_LEVEL_ERR,
                   "pagetable: map_huge_page_2mb: refusing user huge page at %p inside the 0-1GiB kernel identity region\n",
                   (void *)(uintptr_t)vaddr);
        return -1;
    }
    /* FIXED (v4.11.0): P1-4 — a 2MB USER mapping must reference a managed,
     * live buddy block; see user_phys_is_valid(). */
    if ((flags & PTE_USER) && !user_phys_is_valid(paddr)) {
        log_printf(LOG_LEVEL_ERR,
                   "pagetable: map_huge_page_2mb: refusing user huge page backed by "
                   "unmanaged/reserved physical address %p (va=%p)\n",
                   (void *)(uintptr_t)paddr, (void *)(uintptr_t)vaddr);
        return -1;
    }

    /*
     * FIXED (v4.7.5): acquire pt_lock BEFORE masking interrupts.
     *
     * Every task-context page-table operation used to do irq_save() first,
     * so a CPU queued on pt_lock waited with IF=0 and could not service a
     * TLB-shootdown IPI.  The holder then timed out waiting for that CPU's
     * ACK ("tlb: ACK timeout from CPU 3", sender CPU 0) and escalated to a
     * full flush; with three timeouts in a row it gave up and left a possibly
     * stale TLB.  Waiting with interrupts enabled lets the waiter ACK; the
     * critical section itself is still protected by irq_save() below, so no
     * interrupt can re-enter the page-table code while it is being mutated.
     */
    spin_lock(&pt_lock);
    uint64_t irq_flags = irq_save();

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
    }

    uint64_t *pdpt = phys_to_virt(pdpt_phys);
    entry = pdpt[pdpt_idx];
    uint64_t pd_phys;

    if (!(entry & PTE_PRESENT)) {
        pd_phys = alloc_table_page();
        if (!pd_phys) goto fail;
        pdpt[pdpt_idx] = pd_phys | struct_flags;
    } else if (entry & PTE_PS) {
        log_printf(LOG_LEVEL_ERR,
                   "pagetable: map_huge_page_2mb: cannot split 1GiB huge page for %p\n",
                   (void *)(uintptr_t)vaddr);
        goto fail;
    } else {
        pd_phys = entry & PTE_ADDR_MASK;
    }

    uint64_t *pd = phys_to_virt(pd_phys);
    uint64_t old_entry = pd[pd_idx];
    uint64_t old_huge = 0;
    uint64_t old_pt = 0;
    if (old_entry & PTE_PRESENT) {
        if (old_entry & PTE_PS) old_huge = old_entry & PTE_ADDR_MASK;
        else                     old_pt   = old_entry & PTE_ADDR_MASK;
    }

    /* Install the huge PDE first: after this point no new 4KB lookup can
     * reach the old page table. */
    pd[pd_idx] = (paddr & PTE_ADDR_MASK) | (flags & 0xFFFULL) |
                 PTE_PRESENT | PTE_PS;
    if (flags & PTE_NX) pd[pd_idx] |= PTE_NX;

    /* Invalidate the whole 2MB range everywhere BEFORE any old page is
     * released, so no CPU can use a stale translation to touch a page that
     * is being handed back to the allocator.
     *
     * FIXED (v4.9.3): A-HUGE-TLB — one broadcast full flush instead of 512
     * synchronous per-page shootdowns inside the pt_lock + IF=0 window.  That
     * loop was the anti-pattern v4.7.5 removed from split_huge_page() and
     * unmap_page() (each iteration waited for an ACK from every CPU, so an
     * ELF load of a >=2 MB segment held pt_lock shut for milliseconds and
     * concurrent requests timed out).
     *
     * FIXED (v4.11.0): P0-5 — the flush status decides whether the old
     * block/PT/leaves may be released now; an unconfirmed target defers
     * them (a stale 2MB translation must not outlive the pages it maps).
     * smp_tlb_shootdown_ex() flushes this CPU as well, so no separate
     * invlpg is needed. */
    struct tlb_flush_fail flush_fail;
    (void)smp_tlb_shootdown_ex(1, 0, &flush_fail);

    if (old_huge && old_huge != (paddr & PTE_ADDR_MASK)) {
        tlb_release_or_defer(old_huge, &flush_fail);  /* release the block mapping */
    }

    if (old_pt) {
        uint64_t *old_pt_v = phys_to_virt(old_pt);
        for (int i = 0; i < 512; i++) {
            uint64_t pte = old_pt_v[i];
            /*
             * FIXED (v4.14.0): P2-4 — this was the third PTE teardown site
             * (map_page() and unmap_page() got AUDIT-P1-6 in v4.13.0).  A
             * swapped-out leaf in the old page table has PRESENT=0, so the
             * old `if (present)` loop dropped it without returning its swap
             * slot.  Release the slot here; assert the entry really is a
             * swap encoding and never a reference-carrying 4KB leaf.
             */
            if (swap_pte_is_swap(pte)) {
                ASSERT(!(pte & PTE_PRESENT));
                swap_slot_release_pte(pte);
                continue;
            }
            if (pte & PTE_PRESENT) {
                /* A PT leaf can never be a huge-page entry (PS is PAT at
                 * this level); assert the invariant instead of silently
                 * leaking the page. */
                ASSERT(!(pte & PTE_PS));
                if (!(pte & PTE_DONTCOPY))
                    tlb_release_or_defer(pte & PTE_ADDR_MASK, &flush_fail);
                continue;
            }
            /* Neither mapped nor a swap entry: the slot must be untouched. */
            ASSERT(pte == 0);
        }
        tlb_release_or_defer(old_pt, &flush_fail);
    }

    irq_restore(irq_flags);
    spin_unlock(&pt_lock);
    return 0;

fail:
    irq_restore(irq_flags);
    spin_unlock(&pt_lock);
    return -1;
}

/*
 * unmap_page: Remove the mapping that covers @vaddr.
 *
 * FIXED (v4.6.0): RPT-§5.2 — 2MB huge pages are no longer silently ignored,
 * but they are handled differently depending on which map they belong to:
 *
 *  - USER huge page (vaddr >= 1GiB, process-private order-9 mapping): the
 *    whole PDE is dropped; the caller must page_ref_dec() the PDE's block
 *    address, which frees the order-9 block when the last mapping is gone.
 *
 *  - KERNEL IDENTITY huge page (vaddr < 1GiB): the low 1GiB direct map is
 *    built from 2MB pages by the boot page tables and is SHARED by every
 *    address space.  Clearing such a PDE would unmap 2MB of the kernel's own
 *    memory: scheduler_init() unmaps a kernel-stack guard page, and the
 *    first version of this fix wiped the PD entry containing `current`; the
 *    very next store faulted with the IDT not yet loaded -> #DF -> triple
 *    fault.  Kernel identity 2MB pages are therefore SPLIT into a 4KB page
 *    table (511 pages stay identity-mapped) and only the requested page is
 *    cleared.  The kernel's shared PML4/PDPT/PD/PT tables are never released
 *    here.
 *
 * Empty process-private page-table pages are released through the unified
 * page_ref_dec() protocol instead of the old "ref_count <= 1 ? free_page :
 * dec" dance, which leaked a table whose count happened to be 0 and could
 * free one that was still referenced.
 *
 * NOTE: does not drop the reference of the leaf page it unmaps (contract:
 * map_page/unmap_page are wiring helpers, callers own the accounting; the
 * kernel guard path re-maps the identity page before its buddy reference is
 * dropped by free_pages).
 */
static void unmap_page_common(uint64_t pml4_phys, uint64_t vaddr,
                              uint64_t *released_phys) {
    if (released_phys) *released_phys = 0;
    if (!pml4_phys) return;

    /*
     * FIXED (v4.7.5): acquire pt_lock BEFORE masking interrupts.
     *
     * Every task-context page-table operation used to do irq_save() first,
     * so a CPU queued on pt_lock waited with IF=0 and could not service a
     * TLB-shootdown IPI.  The holder then timed out waiting for that CPU's
     * ACK ("tlb: ACK timeout from CPU 3", sender CPU 0) and escalated to a
     * full flush; with three timeouts in a row it gave up and left a possibly
     * stale TLB.  Waiting with interrupts enabled lets the waiter ACK; the
     * critical section itself is still protected by irq_save() below, so no
     * interrupt can re-enter the page-table code while it is being mutated.
     */
    spin_lock(&pt_lock);
    uint64_t irq_flags = irq_save();

    /* FIXED (v4.11.0): P0-5 — status of the invalidation performed by this
     * call.  Page-table pages are only released immediately when it was
     * confirmed on every CPU; otherwise they are deferred, because a remote
     * CPU's paging-structure cache could still walk the freed table. */
    struct tlb_flush_fail unmap_flush;
    unmap_flush.mask = 0;   /* "nothing flushed yet" */

    uint64_t pml4_idx = (vaddr >> 39) & 0x1FF;
    uint64_t pdpt_idx = (vaddr >> 30) & 0x1FF;
    uint64_t pd_idx   = (vaddr >> 21) & 0x1FF;
    uint64_t pt_idx   = (vaddr >> 12) & 0x1FF;

    uint64_t *pml4 = phys_to_virt(pml4_phys);
    if (!(pml4[pml4_idx] & PTE_PRESENT)) goto out;

    uint64_t *pdpt = phys_to_virt(pml4[pml4_idx] & PTE_ADDR_MASK);
    if (!(pdpt[pdpt_idx] & PTE_PRESENT)) goto out;
    if (pdpt[pdpt_idx] & PTE_PS) {
        /* A 1 GiB page is not created for user address spaces; unmapping it
         * would require dropping a reference the buddy order model cannot
         * represent.  Refuse loudly instead of leaking silently. */
        log_printf(LOG_LEVEL_ERR,
                   "pagetable: unmap_page: 1GiB huge page at %p not supported\n",
                   (void *)(uintptr_t)vaddr);
        goto out;
    }

    uint64_t *pd = phys_to_virt(pdpt[pdpt_idx] & PTE_ADDR_MASK);
    if (!(pd[pd_idx] & PTE_PRESENT)) goto out;

    if (pd[pd_idx] & PTE_PS) {
        uint64_t huge_va = vaddr & ~0x1FFFFFULL;
        uint64_t huge_entry = pd[pd_idx];

        if (vaddr < KERNEL_PHYS_MAX) {
            /*
             * FIXED (v4.6.0): RPT-§5.2 follow-up — kernel identity 2MB page
             * (shared direct map): split, then unmap only the requested page.
             * Never drop the PDE and never release the shared kernel tables.
             */
            if (pd[pd_idx] & PTE_USER) {
                log_printf(LOG_LEVEL_ERR,
                           "pagetable: unmap_page: unexpected user 2MB page below 1GiB at %p (refusing)\n",
                           (void *)(uintptr_t)vaddr);
                goto out;
            }
            if (!split_huge_page(pd, (int)pd_idx)) {
                /* OOM: leave the identity mapping intact (the guard page is
                 * then simply not enforced) rather than breaking the kernel
                 * direct map. */
                log_printf(LOG_LEVEL_WARN,
                           "pagetable: unmap_page: cannot split kernel identity 2MB page at %p; guard not installed\n",
                           (void *)(uintptr_t)vaddr);
                goto out;
            }
            uint64_t *kpt = phys_to_virt(pd[pd_idx] & PTE_ADDR_MASK);
            kpt[pt_idx] = 0;              /* unmap this 4KB page only */
            invlpg(vaddr);
            (void)smp_tlb_shootdown(vaddr);

            /* Runtime self-check: the rest of the 2MB block must still be
             * identity-mapped.  An all-zero PT here means the direct map was
             * destroyed (the failure mode this code exists to prevent). */
            {
                int remaining = 0;
                for (int i = 0; i < 512; i++) {
                    if (kpt[i] != 0) remaining++;
                }
                if (remaining == 0) {
                    log_printf(LOG_LEVEL_ERR,
                               "pagetable: unmap_page: kernel identity 2MB block at %p fully unmapped!\n",
                               (void *)(uintptr_t)huge_va);
                }
            }
            goto out;
        }

        /* User 2MB huge page: drop the whole PDE.  The caller owns the block
         * reference (page_ref_dec on the PDE address). */
        pd[pd_idx] = 0;
        invlpg(vaddr);
        /* FIXED (v4.7.5): one full-flush broadcast instead of 512 per-page
         * shootdowns under pt_lock (same ACK-timeout reason as
         * split_huge_page above).
         * FIXED (v4.11.0): P0-5 — the confirmed/unconfirmed status gates the
         * upper-level table release below. */
        (void)smp_tlb_shootdown_ex(1, 0, &unmap_flush);
        /*
         * FIXED (v4.14.0): P1-1 — report the block whose single mapping
         * reference the caller now owns.  The old caller (munmap) read the
         * leaf with pagetable_get_pte(), which returns 0 for a huge PDE, so
         * the order-9 block was never page_ref_dec()'d on explicit munmap
         * (every 2MB munmap leaked the whole block).  This helper returns
         * the block base for exactly this one PDE; subsequent 4KB addresses
         * inside the same range find no PDE and return 0.  Kernel-identity
         * huge entries (handled above) and PTE_DONTCOPY foreign mappings
         * own no reference and stay 0.
         */
        if (released_phys && (huge_entry & PTE_USER) &&
            !(huge_entry & PTE_DONTCOPY)) {
            *released_phys = huge_entry & PTE_ADDR_MASK;
        }
        /* Fall through to empty-table cleanup of the upper levels (there is
         * no PT level for this entry). */
        goto cleanup_pd;
    }

    uint64_t *pt = phys_to_virt(pd[pd_idx] & PTE_ADDR_MASK);
    if (!(pt[pt_idx] & PTE_PRESENT)) {
        /* FIXED (v4.13.0): AUDIT-P1-6 — a non-present leaf can be a SWAP
         * entry (swap-out keeps the mapping as a swap PTE).  The old code
         * treated it as a hole: the PTE stayed behind across munmap /
         * MAP_FIXED, so the next page fault re-installed the page from swap
         * (mapping resurrected after munmap) and the slot was never freed
         * (64-slot leak).  Drop the swap entry and release its slot. */
        uint64_t swap_pte = pt[pt_idx];
        if (swap_pte_is_swap(swap_pte)) {
            pt[pt_idx] = 0;
            invlpg(vaddr);
            (void)smp_tlb_shootdown_ex(0, vaddr, &unmap_flush);
            swap_slot_release_pte(swap_pte);
        }
        goto out;
    }

    /* Clear the PTE and flush TLB on all CPUs.
     *
     * FIXED (v4.1.3): Replaced local invlpg() with smp_tlb_shootdown()
     * to ensure all CPUs invalidate the stale TLB entry.  Previously,
     * other CPUs could continue using the old mapping after unmap,
     * leading to use-after-free or access to freed physical pages.
     * FIXED (v4.11.0): P0-5 — remember whether the invalidation was
     * confirmed; only then may the now-empty page-table pages be released. */
    uint64_t old_pte = pt[pt_idx];
    pt[pt_idx] = 0;
    invlpg(vaddr);
    (void)smp_tlb_shootdown_ex(0, vaddr, &unmap_flush);

    /*
     * FIXED (v4.6.0): RPT-§5.2 follow-up — addresses below 1GiB use the shared
     * kernel identity page tables.  Even if this PT momentarily looks empty,
     * it belongs to the kernel's direct map (e.g. several kernel-stack guard
     * pages inside one 2MB region); never release it from here.
     */
    if (vaddr < KERNEL_PHYS_MAX) goto out;

    /*
     * FIXED (v4.14.0): P1-1 — the 4KB leaf's mapping reference now belongs
     * to the caller when it asked for the released address.  PTE_DONTCOPY
     * leaves (GUI framebuffer) are borrowed mappings and own none; swap
     * entries were already released above and return 0.
     */
    if (released_phys && (old_pte & PTE_ADDR_MASK) &&
        !(old_pte & PTE_DONTCOPY)) {
        *released_phys = old_pte & PTE_ADDR_MASK;
    }

    /* FIXED (v4.2.8): BUG-UNMAP-PAGE-LEAK — release empty page-table pages
     * so repeated map/unmap cycles do not leak intermediate tables. */
    {
        int empty = 1;
        for (int i = 0; i < 512; i++) {
            if (pt[i] != 0) { empty = 0; break; }
        }
        if (!empty) goto out;

        tlb_release_or_defer(pd[pd_idx] & PTE_ADDR_MASK, &unmap_flush);
        pd[pd_idx] = 0;
    }

cleanup_pd:
    {
        int empty = 1;
        for (int i = 0; i < 512; i++) {
            if (pd[i] != 0) { empty = 0; break; }
        }
        if (!empty) goto out;

        tlb_release_or_defer(pdpt[pdpt_idx] & PTE_ADDR_MASK, &unmap_flush);
        pdpt[pdpt_idx] = 0;

        empty = 1;
        for (int i = 0; i < 512; i++) {
            if (pdpt[i] != 0) { empty = 0; break; }
        }
        if (!empty) goto out;

        /* pml4[pml4_idx] is the process-private PML4 entry; the kernel
         * identity subtree lives one level below (PDPT[0]) and is never
         * released here, only the PDPT page itself. */
        tlb_release_or_defer(pml4[pml4_idx] & PTE_ADDR_MASK, &unmap_flush);
        pml4[pml4_idx] = 0;
    }

out:
    irq_restore(irq_flags);
    spin_unlock(&pt_lock);
}

void unmap_page(uint64_t pml4_phys, uint64_t vaddr) {
    unmap_page_common(pml4_phys, vaddr, NULL);
}

/*
 * FIXED (v4.14.0): P1-1 — see pagetable.h.  munmap()/MAP_FIXED/brk/madvise
 * use this instead of peek-then-unmap so the address they release is the
 * one actually removed (including a 2MB huge PDE's block base), and so a
 * PTE_DONTCOPY leaf never leaks into page_ref_dec().
 */
uint64_t pagetable_unmap_for_release(uint64_t pml4_phys, uint64_t vaddr) {
    uint64_t pa = 0;
    unmap_page_common(pml4_phys, vaddr, &pa);
    return pa;
}

/* ================================================================
 * FIXED (v4.6.0): RPT-§5.3 — lock-protected leaf PTE accessors.
 *
 * The swap subsystem used to walk the page table and rewrite leaf PTEs
 * holding only swap_lock: a concurrent unmap_page/mprotect/COW could release
 * the PT page underneath the returned pointer, turning the subsequent write
 * into a write to recycled memory.  These accessors perform the walk and the
 * update under pt_lock (the same lock that protects every other page-table
 * mutation), and the replace variant only commits if the PTE still holds the
 * value the caller inspected (compare-and-swap semantics), so a racing fork
 * or unmap makes the swap-out fail cleanly instead of corrupting state.
 * ================================================================ */

/* Return the leaf PTE for @vaddr, or 0 when the address is not mapped by a
 * 4KB page table (huge pages and unmapped ranges return 0).  A swap entry is
 * returned as-is (PRESENT=0, swap mark set). */
uint64_t pagetable_get_pte(uint64_t pml4_phys, uint64_t vaddr) {
    if (!pml4_phys) return 0;
    uint64_t result = 0;

    /*
     * FIXED (v4.7.5): acquire pt_lock BEFORE masking interrupts.
     *
     * Every task-context page-table operation used to do irq_save() first,
     * so a CPU queued on pt_lock waited with IF=0 and could not service a
     * TLB-shootdown IPI.  The holder then timed out waiting for that CPU's
     * ACK ("tlb: ACK timeout from CPU 3", sender CPU 0) and escalated to a
     * full flush; with three timeouts in a row it gave up and left a possibly
     * stale TLB.  Waiting with interrupts enabled lets the waiter ACK; the
     * critical section itself is still protected by irq_save() below, so no
     * interrupt can re-enter the page-table code while it is being mutated.
     */
    spin_lock(&pt_lock);
    uint64_t irq_flags = irq_save();

    uint64_t *pml4 = phys_to_virt(pml4_phys);
    uint64_t e = pml4[(vaddr >> 39) & 0x1FF];
    if (e & PTE_PRESENT) {
        uint64_t *pdpt = phys_to_virt(e & PTE_ADDR_MASK);
        e = pdpt[(vaddr >> 30) & 0x1FF];
        if ((e & PTE_PRESENT) && !(e & PTE_PS)) {
            uint64_t *pd = phys_to_virt(e & PTE_ADDR_MASK);
            e = pd[(vaddr >> 21) & 0x1FF];
            if ((e & PTE_PRESENT) && !(e & PTE_PS)) {
                uint64_t *pt = phys_to_virt(e & PTE_ADDR_MASK);
                result = pt[(vaddr >> 12) & 0x1FF];
            }
        }
    }

    irq_restore(irq_flags);
    spin_unlock(&pt_lock);
    return result;
}

/*
 * FIXED (v4.14.0): P1-1 — huge-aware locked leaf peek (see pagetable.h).
 * pagetable_get_pte() must keep returning 0 for huge pages for its swap
 * callers, so MAP_FIXED validation gets this separate accessor instead.
 */
uint64_t pagetable_peek_leaf(uint64_t pml4_phys, uint64_t vaddr) {
    if (!pml4_phys) return 0;
    uint64_t result = 0;

    spin_lock(&pt_lock);
    uint64_t irq_flags = irq_save();

    uint64_t *pml4 = phys_to_virt(pml4_phys);
    uint64_t e = pml4[(vaddr >> 39) & 0x1FF];
    if (e & PTE_PRESENT) {
        uint64_t *pdpt = phys_to_virt(e & PTE_ADDR_MASK);
        e = pdpt[(vaddr >> 30) & 0x1FF];
        if (e & PTE_PRESENT) {
            if (e & PTE_PS) {
                result = e;                       /* 1GB huge page */
            } else {
                uint64_t *pd = phys_to_virt(e & PTE_ADDR_MASK);
                e = pd[(vaddr >> 21) & 0x1FF];
                if (e & PTE_PRESENT) {
                    if (e & PTE_PS) {
                        result = e;               /* 2MB huge page */
                    } else {
                        uint64_t *pt = phys_to_virt(e & PTE_ADDR_MASK);
                        result = pt[(vaddr >> 12) & 0x1FF];
                    }
                }
            }
        }
    }

    irq_restore(irq_flags);
    spin_unlock(&pt_lock);
    return result;
}

/* Replace the leaf PTE for @vaddr with @new_pte iff it currently equals
 * @expected.  Returns 1 and flushes the TLB on success, 0 if the PTE changed
 * or the address is not covered by a 4KB page table. */
int pagetable_replace_pte(uint64_t pml4_phys, uint64_t vaddr,
                          uint64_t expected, uint64_t new_pte) {
    if (!pml4_phys) return 0;
    int replaced = 0;

    /*
     * FIXED (v4.7.5): acquire pt_lock BEFORE masking interrupts.
     *
     * Every task-context page-table operation used to do irq_save() first,
     * so a CPU queued on pt_lock waited with IF=0 and could not service a
     * TLB-shootdown IPI.  The holder then timed out waiting for that CPU's
     * ACK ("tlb: ACK timeout from CPU 3", sender CPU 0) and escalated to a
     * full flush; with three timeouts in a row it gave up and left a possibly
     * stale TLB.  Waiting with interrupts enabled lets the waiter ACK; the
     * critical section itself is still protected by irq_save() below, so no
     * interrupt can re-enter the page-table code while it is being mutated.
     */
    spin_lock(&pt_lock);
    uint64_t irq_flags = irq_save();

    uint64_t *pml4 = phys_to_virt(pml4_phys);
    uint64_t e = pml4[(vaddr >> 39) & 0x1FF];
    if (e & PTE_PRESENT) {
        uint64_t *pdpt = phys_to_virt(e & PTE_ADDR_MASK);
        e = pdpt[(vaddr >> 30) & 0x1FF];
        if ((e & PTE_PRESENT) && !(e & PTE_PS)) {
            uint64_t *pd = phys_to_virt(e & PTE_ADDR_MASK);
            e = pd[(vaddr >> 21) & 0x1FF];
            if ((e & PTE_PRESENT) && !(e & PTE_PS)) {
                uint64_t *pt = phys_to_virt(e & PTE_ADDR_MASK);
                uint64_t *slot = &pt[(vaddr >> 12) & 0x1FF];
                if (*slot == expected) {
                    *slot = new_pte;
                    invlpg(vaddr);
                    replaced = 1;
                }
            }
        }
    }

    irq_restore(irq_flags);
    spin_unlock(&pt_lock);

    if (replaced) smp_tlb_shootdown(vaddr);
    return replaced;
}

/*
 * FIXED (1.0): MPROTECT-RACE — apply a protection change to every present
 * 4KB leaf PTE in [start, end) as one locked operation.
 *
 * sys_mprotect() used to walk the four levels itself and write pt[pt_idx]
 * directly: no pt_lock (so it raced fork/unmap/COW and could write through a
 * page table that had just been released), and only a local invlpg (so other
 * CPUs kept a stale writable translation and bypassed the new protection).
 * The 64-bit arithmetic also overflowed on a range near the top of the
 * address space.
 *
 * Protection bits are replaced; the physical address and the access/dirty
 * bits are preserved.  2MB huge pages are skipped — callers split them
 * first, exactly as unmap_page() does.
 *
 * One broadcast flush at the end instead of one IPI per page: a per-page
 * shootdown under pt_lock is the ACK-timeout scenario documented at
 * pagetable_replace_pte().  smp_tlb_shootdown_all() flushes this CPU too.
 */
int pagetable_protect_range(uint64_t pml4_phys, uint64_t start, uint64_t end,
                            uint64_t new_flags, int allow_shared_rw) {
    if (!pml4_phys || start >= end) return 0;

    uint64_t va = start & ~(PAGE_SIZE - 1);
    uint64_t stop = (end + (PAGE_SIZE - 1)) & ~(PAGE_SIZE - 1);
    if (stop < end) stop = ~0ULL;             /* overflow: clamp to the top */
    int changed = 0;

    spin_lock(&pt_lock);
    uint64_t irq_flags = irq_save();

    uint64_t *pml4 = phys_to_virt(pml4_phys);
    /*
     * FIXED (v4.11.0): P2-3 — hot-path optimisation.  The walk used to test
     * all four levels for every 4KB page even when an upper table was
     * absent: a 64MB mprotect meant 16K four-level walks with pt_lock held
     * and interrupts off.  When a level's entry is missing (or is a huge
     * page, which this function deliberately skips) the entire covered
     * range contains no 4KB leaf, so jump straight to its end.
     *
     * FIXED (v4.15.1): P1-I / P1-J —
     *  - A 2MB huge page is no longer silently skipped: an exclusive (or
     *    kernel) huge page is split into 4KB leaves with split_huge_page()
     *    and then gets the requested protection on each 4KB leaf, so
     *    mprotect(PROT_NONE) / mprotect(PROT_EXEC) really take effect.  A
     *    shared user huge page (forked read-only, reference count > 1)
     *    cannot be split; its PDE is rewritten in place keeping PTE_PS.
     *  - Adding PTE_RW to a page whose physical page is still referenced by
     *    more than one address space (COW-shared after fork) would make the
     *    next store write the SHARED physical page and silently corrupt the
     *    sibling process.  Such a leaf is kept read-only; the next store
     *    takes a write fault, and because the VMA now carries VM_WRITE the
     *    COW path makes the caller's private copy.  Shared-memory VMAs
     *    (VM_SHM / MAP_SHARED, passed as allow_shared_rw) are exempt —
     *    their sharing is intentional.
     */
    while (va < stop) {
        uint64_t e = pml4[(va >> 39) & 0x1FF];
        if (!(e & PTE_PRESENT)) {
            uint64_t next = (va & ~((1ULL << 39) - 1ULL)) + (1ULL << 39);
            if (next <= va) break;             /* overflow: done */
            va = next;
            continue;
        }
        uint64_t *pdpt = phys_to_virt(e & PTE_ADDR_MASK);
        e = pdpt[(va >> 30) & 0x1FF];
        if (!(e & PTE_PRESENT) || (e & PTE_PS)) {
            uint64_t next = (va & ~((1ULL << 30) - 1ULL)) + (1ULL << 30);
            if (next <= va) break;
            va = next;
            continue;
        }
        uint64_t *pd = phys_to_virt(e & PTE_ADDR_MASK);
        uint32_t pde_idx = (uint32_t)((va >> 21) & 0x1FF);
        uint64_t pde = pd[pde_idx];
        if (!(pde & PTE_PRESENT)) {
            uint64_t next = (va & ~((1ULL << 21) - 1ULL)) + (1ULL << 21);
            if (next <= va) break;
            va = next;
            continue;
        }
        if (pde & PTE_PS) {
            uint64_t huge_base = pde & PTE_ADDR_MASK;
            int is_user = (pde & PTE_USER) != 0;
            if (!is_user || page_ref_count(huge_base) <= 1) {
                /* Exclusive (or kernel) 2MB page: split and re-walk as 4KB
                 * leaves so the per-page protection below applies. */
                if (split_huge_page(pd, (int)pde_idx)) {
                    changed++;
                    continue;              /* same va, now a PT pointer */
                }
                /* split failed (e.g. table allocation OOM): fall through to
                 * the in-place PDE update below. */
            }
            uint64_t nv = (pde & PTE_ADDR_MASK) | PTE_PRESENT | PTE_PS;
            if (new_flags & PTE_USER) nv |= PTE_USER;
            if (new_flags & PTE_NX)   nv |= PTE_NX;
            if ((new_flags & PTE_RW) &&
                ((pde & PTE_RW) || allow_shared_rw ||
                 page_ref_count(huge_base) <= 1)) {
                nv |= PTE_RW;
            }
            if (nv != pde) {
                pd[pde_idx] = nv;
                changed++;
            }
            uint64_t next = (va & ~((1ULL << 21) - 1ULL)) + (1ULL << 21);
            if (next <= va) break;
            va = next;
            continue;
        }
        uint64_t *pt = phys_to_virt(pde & PTE_ADDR_MASK);
        uint64_t *slot = &pt[(va >> 12) & 0x1FF];
        uint64_t old = *slot;
        if (old & PTE_PRESENT) {
            /* Keep the frame plus the soft/hardware status bits (A/D), swap
             * in the caller's protection.  PWT/PCD belong to the old
             * mapping's cache policy, so they are dropped for a normal user
             * page. */
            uint64_t nv = (old & (PTE_ADDR_MASK | PTE_ACCESSED | PTE_DIRTY |
                                  PTE_DONTCOPY)) |
                          new_flags;
            /* FIXED (v4.15.1): P1-J — never restore PTE_RW on a COW-shared
             * page (see the block comment above). */
            if ((new_flags & PTE_RW) && !(old & PTE_RW)) {
                uint64_t pa = old & PTE_ADDR_MASK;
                if (pa && page_ref_count(pa) > 1 && !allow_shared_rw) {
                    nv &= ~(uint64_t)PTE_RW;
                }
            }
            if (nv != old) {
                *slot = nv;
                changed++;
            }
        } else if (swap_pte_is_swap(old)) {
            /* FIXED (v4.13.0): AUDIT-P2-6 — a swapped-out page kept its old
             * protection in the swap entry low bits, so mprotect() silently
             * reverted when the page was later paged in.  Rewrite those bits
             * (USER / RW / NX), keeping the slot index untouched. */
            uint64_t nv = old & ~(uint64_t)(PTE_SWAP_USER_FLAG |
                                            PTE_SWAP_RW_FLAG |
                                            PTE_SWAP_NX_FLAG);
            if (new_flags & PTE_USER) nv |= PTE_SWAP_USER_FLAG;
            if (new_flags & PTE_RW)   nv |= PTE_SWAP_RW_FLAG;
            if (new_flags & PTE_NX)   nv |= PTE_SWAP_NX_FLAG;
            if (nv != old) {
                *slot = nv;
                changed++;
            }
        }
        if (va > UINT64_MAX - PAGE_SIZE) break;  /* overflow: done */
        va += PAGE_SIZE;
    }

    irq_restore(irq_flags);
    spin_unlock(&pt_lock);

    if (changed) smp_tlb_shootdown_all();
    return changed;
}

/* ================================================================
 * FIXED (v4.6.0): RPT-§5.3 — swap-out page scanner support.
 *
 * Return the next present user 4KB mapping at or after @start_va (rounded
 * down to a page) in the current address space, or 0 when there is none.
 * The walk is done under pt_lock so the caller never dereferences a page
 * table that another CPU could free; the kernel identity subtree in
 * PML4[0].PDPT[0] and the low 1GiB region are skipped, as are holes and
 * 2MB huge pages (huge pages are not swappable).
 * ================================================================ */
int pagetable_next_user_page(uint64_t start_va, uint64_t *out_va) {
    if (!out_va) return 0;
    uint64_t va = start_va & ~0xFFFULL;
    int found = 0;

    /*
     * FIXED (v4.7.5): acquire pt_lock BEFORE masking interrupts.
     *
     * Every task-context page-table operation used to do irq_save() first,
     * so a CPU queued on pt_lock waited with IF=0 and could not service a
     * TLB-shootdown IPI.  The holder then timed out waiting for that CPU's
     * ACK ("tlb: ACK timeout from CPU 3", sender CPU 0) and escalated to a
     * full flush; with three timeouts in a row it gave up and left a possibly
     * stale TLB.  Waiting with interrupts enabled lets the waiter ACK; the
     * critical section itself is still protected by irq_save() below, so no
     * interrupt can re-enter the page-table code while it is being mutated.
     */
    spin_lock(&pt_lock);
    uint64_t irq_flags = irq_save();

    uint64_t *pml4 = phys_to_virt(read_cr3());
    uint64_t i_start = (va >> 39) & 0x1FF;
    uint64_t j_start = (va >> 30) & 0x1FF;
    uint64_t k_start = (va >> 21) & 0x1FF;
    uint64_t l_start = (va >> 12) & 0x1FF;

    for (uint64_t i = i_start; i < 256 && !found; ++i) {
        uint64_t e = pml4[i];
        if (!(e & PTE_PRESENT)) continue;
        /* The kernel identity subtree (PML4[0].PDPT[0]) is not user space. */
        if (i == 0 && (e & PTE_USER) == 0) continue;

        uint64_t *pdpt = phys_to_virt(e & PTE_ADDR_MASK);
        for (uint64_t j = (i == i_start) ? j_start : 0; j < 512 && !found; ++j) {
            if (i == 0 && j == 0) continue;
            e = pdpt[j];
            if (!(e & PTE_PRESENT) || (e & PTE_PS)) continue;

            uint64_t *pd = phys_to_virt(e & PTE_ADDR_MASK);
            for (uint64_t k = ((i == i_start && j == j_start) ? k_start : 0);
                 k < 512 && !found; ++k) {
                e = pd[k];
                if (!(e & PTE_PRESENT) || (e & PTE_PS)) continue;

                uint64_t *pt = phys_to_virt(e & PTE_ADDR_MASK);
                for (uint64_t l = ((i == i_start && j == j_start && k == k_start)
                                       ? l_start : 0);
                     l < 512; ++l) {
                    uint64_t pte = pt[l];
                    if (!(pte & PTE_PRESENT)) continue;
                    if (pte & PTE_DONTCOPY) continue;   /* FIXED (v4.14.0): P2-1 — borrowed mapping, never swappable */
                    uint64_t cand = (i << 39) | (j << 30) | (k << 21) | (l << 12);
                    if (cand < va) continue;
                    if (cand < KERNEL_PHYS_MAX) continue;   /* kernel identity */
                    *out_va = cand;
                    found = 1;
                    break;
                }
            }
        }
    }

    irq_restore(irq_flags);
    spin_unlock(&pt_lock);
    return found;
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
 * Returns: physical address of new PML4, or 0 on failure (never kernel_cr3).
 * ================================================================ */

/* FIXED (v4.3.7): BUG-09 — Forward declaration for static function
 * free_pagetable_subtree() used by clone_current_pml4() before its
 * definition at the bottom of this file. */
static void free_pagetable_subtree(uint64_t pdpt_phys, int start_idx);

/* Order of a 2MB huge page allocation. */
#define FORK_HUGE_PAGE_ORDER 9

/*
 * FIXED (v4.6.0): RPT-§4.5/§5.2/§5.3 — fork helpers.
 *
 * clone_leaf_cow() copies one 4KB leaf mapping into the child page table
 * with COW semantics:
 *   - present page: take one extra reference and mark it read-only in BOTH
 *     page tables (the parent's write access is restored by the COW fault
 *     handler);
 *   - swapped-out page: the child gets its own copy of the swap slot, so
 *     paging one process in can never invalidate the other's swap entry
 *     (the old code simply zeroed non-present PTEs, silently losing the
 *     child's data);
 *   - hole: stays a hole (the lazy fault path will allocate on demand).
 * Called with pt_lock held; returns 0 on success, -1 if the clone must be
 * aborted (OOM while duplicating a swap slot).
 *
 * FIXED (v4.9.3): B-COW-TLB — @parent_ro is incremented whenever the parent's
 * PTE had to lose write access.  clone_current_pml4() then issues ONE
 * smp_tlb_shootdown_all() after the walk instead of broadcasting per page,
 * which keeps the critical section short while making the write-protection
 * visible on every CPU.  The old comment justified the local-only invlpg with
 * "the address space belongs to exactly one task", which stopped being true
 * when CLONE_VM threads landed: a sibling thread on another CPU can keep a
 * stale writable translation and write straight through the COW isolation.
 */
static int clone_leaf_cow(uint64_t *src_pt, uint64_t *dst_pt, int l,
                          uint64_t va, int *parent_ro) {
    uint64_t src_pte = src_pt[l];
    if (src_pte & PTE_PRESENT) {
        /*
         * FIXED (v4.14.0): P2-1 — PTE_DONTCOPY marks a borrowed,
         * kernel-owned mapping (the GUI window framebuffer).  It must not
         * be inherited by fork: sharing it would let the child read pages
         * after the parent's gui_release_pid() kfree()d them, and the extra
         * page_ref_inc() would even let a child teardown free pages of the
         * parent's kmalloc block.  Leave a hole in the child; vma_clone()
         * drops the matching VMA.  NOTE: this test must stay inside the
         * PRESENT branch — bit 9 is also part of the swap-slot index in a
         * non-present swap PTE (PRESENT=0, swap mark set).
         */
        if (src_pte & PTE_DONTCOPY) {
            dst_pt[l] = 0;
            return 0;
        }
        uint64_t phys_page  = src_pte & PTE_ADDR_MASK;
        uint64_t old_flags  = src_pte & ~PTE_ADDR_MASK;
        (void)page_ref_inc(phys_page);
        uint64_t cow_flags = (old_flags & ~PTE_RW) | PTE_PRESENT;
        src_pt[l] = phys_page | cow_flags;
        dst_pt[l] = phys_page | cow_flags;
        if (parent_ro && (old_flags & PTE_RW)) (*parent_ro)++;
        /* Local invalidation keeps this CPU correct immediately; the
         * cross-CPU flush is batched by the caller (see above). */
        invlpg(va);
        return 0;
    }

    if (swap_pte_is_swap(src_pte)) {
        uint64_t child_pte = 0;
        if (swap_fork_dup(src_pte, &child_pte) != 0) {
            log_printf(LOG_LEVEL_ERR,
                       "pagetable: fork: cannot duplicate swap entry at %p\n",
                       (void *)(uintptr_t)va);
            return -1;
        }
        dst_pt[l] = child_pte;
        return 0;
    }

    dst_pt[l] = 0;   /* never-mapped hole */
    return 0;
}

/*
 * clone_pde_2mb_cow() clones one 2MB huge PDE into the child page directory.
 *  - Read-only huge page (e.g. a large .text segment): share it between
 *    parent and child.  One extra block reference is taken; the block is
 *    released once both address spaces are gone.
 *  - Writable huge page: give the child a private 2MB copy.  COW at 4KB
 *    granularity would require splitting a shared 2MB block, whose
 *    reference accounting cannot represent "the other address space still
 *    maps it as one huge page"; an eager copy keeps both the data and the
 *    accounting exact (this only affects large writable segments, which the
 *    ELF loader creates only for >=2MB 2MB-aligned data).
 * Called with pt_lock held.  Returns 0 on success, 1 when the block could
 * not be copied and was shared read-only instead (the caller must then clear
 * PTE_RW in the parent's PDE), -1 on a hard failure.
 */
static int clone_pde_2mb_cow(uint64_t src_pde, uint64_t *dst_pd_slot) {
    uint64_t base  = src_pde & PTE_ADDR_MASK;
    uint64_t flags = src_pde & ~PTE_ADDR_MASK;   /* includes PS and NX */

    if (!(flags & PTE_RW)) {
        (void)page_ref_inc(base);
        *dst_pd_slot = src_pde;
        return 0;
    }

    /*
     * FIXED (v4.7.2): writable 2 MiB pages are shared read-only instead of
     * being copied eagerly.
     *
     * The eager 2 MiB copy made clone O(size) and, under TCG, pushed the
     * selftest past its 20 s budget (it reported TIMEOUT once the clone
     * stopped failing early).  Sharing read-only with one extra block
     * reference is the same protocol the read-only branch has always used,
     * and the first store takes a protection fault that
     * cow_try_resolve_2mb() resolves with a private 2 MiB block.  Both
     * address spaces lose write access (the caller clears the parent's
     * PTE_RW), so no store can leak across.
     */
    (void)page_ref_inc(base);
    *dst_pd_slot = src_pde & ~(uint64_t)PTE_RW;
    return 1;
}


uint64_t clone_current_pml4(void) {
    int dbg_walked = 0, dbg_allocs = 0;
    /* FIXED (v4.9.3): B-COW-TLB — number of parent leaf PTEs / 2MB PDEs that
     * lost write access during the walk; flushed on every CPU once at the
     * end (FIXED (v4.11.0): P1-2 — 2MB entries join the same batch). */
    int parent_ro = 0;
    /*
     * FIXED (v4.7.5): acquire pt_lock BEFORE masking interrupts.
     *
     * Every task-context page-table operation used to do irq_save() first,
     * so a CPU queued on pt_lock waited with IF=0 and could not service a
     * TLB-shootdown IPI.  The holder then timed out waiting for that CPU's
     * ACK ("tlb: ACK timeout from CPU 3", sender CPU 0) and escalated to a
     * full flush; with three timeouts in a row it gave up and left a possibly
     * stale TLB.  Waiting with interrupts enabled lets the waiter ACK; the
     * critical section itself is still protected by irq_save() below, so no
     * interrupt can re-enter the page-table code while it is being mutated.
     */
    spin_lock(&pt_lock);
    uint64_t irq_flags = irq_save();

    void *newp = alloc_page();
    if (!newp) {
        log_printf(LOG_LEVEL_WARN, "pagetable: clone_current_pml4: alloc_page failed\n");
        irq_restore(irq_flags);
        spin_unlock(&pt_lock);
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

    /* Every address space must carry the kernel identity subtree; if it is
     * missing this page table is not usable and the clone must fail instead
     * of dereferencing physical address 0 below. */
    if (!(src_pml4[0] & PTE_PRESENT)) {
        dst_pml4[0] = 0;
        goto fail;
    }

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
         * 1GB pages use the PS bit in PDPT entries (bit 7).  This kernel
         * never creates them for user space (the buddy allocator tops out
         * at 4MB blocks), so this branch is purely defensive.
         *
         * FIXED (v4.6.0): RPT-§4.5 — the old branch took a page reference
         * on a 1GB block and marked it read-only on the assumption that a
         * 1GB page is a buddy allocation, which it cannot be here (order
         * 18 > MAX_ORDER): the reference could never be released with a
         * matching block order.  Share the entry unchanged and log it; the
         * teardown path does not try to free 1GB pages either. */
        /*
         * FIXED (v4.7.2): kernel mappings stay shared.
         *
         * Only user mappings need a private page-table subtree.  Under the
         * EFI loader the kernel identity map covers 0-4 GiB, so PDPT[1..3]
         * are also kernel identity (U/S=0) — the old code deep-copied them
         * and, because they are RW 2 MiB pages, clone_pde_2mb_cow() copied
         * every 2 MiB block: several GiB of allocations, which failed and
         * made the selftest report "[SKIP] COW clone (allocation failed)"
         * (204 instead of 206 assertions on that boot path, audit D-6).
         */
        if (!(src_pdpte & PTE_USER)) {
            new_pdpt0[j] = src_pdpte;
            continue;
        }
        dbg_walked++;

        if (src_pdpte & PTE_PS) {
            log_printf(LOG_LEVEL_WARN,
                       "pagetable: clone: unexpected 1GB huge page in PDPT[%d] (shared as-is)\n",
                       j);
            new_pdpt0[j] = src_pdpte;
            continue;
        }

        uint64_t new_pd_phys = alloc_table_page();
        dbg_allocs++;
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
                /* FIXED (v4.6.0): RPT-§5.2 — a user 2MB huge page must not
                 * be dropped from the child: a read-only segment is shared
                 * (extra block reference), a writable one is copied so the
                 * child sees the parent's data (see clone_pde_2mb_cow). */
                {
                    int crc = clone_pde_2mb_cow(src_pde, &dst_pd[k]);
                    if (crc < 0) {
                        free_pagetable_subtree(new_pdpt0_phys, 1);
                        dst_pml4[0] = 0;
                        goto fail;
                    }
                    if (crc == 1) {
                        /* Shared read-only: the parent must lose write
                         * access as well, or its stores would leak into the
                         * child.  The VMA still allows writes, so this only
                         * costs one fault on the next store.
                         * FIXED (v4.11.0): P1-2 — count it and let the single
                         * batched full flush at the end of the clone publish
                         * it, instead of waiting for an ACK round per 2MB
                         * entry while pt_lock is held (that per-page
                         * broadcast was another P0-5 timeout feeder). */
                        src_pd[k] = src_pde & ~(uint64_t)PTE_RW;
                        parent_ro++;
                    }
                }
                continue;
            }

            uint64_t new_pt_phys = alloc_table_page();
            dbg_allocs++;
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
                uint64_t va = ((uint64_t)j << 30) | ((uint64_t)k << 21) |
                              ((uint64_t)l << 12);
                /* FIXED (v4.6.0): RPT-§4.5/§5.3 — COW-share the leaf page
                 * (or duplicate its swap slot) via the unified helper. */
                if (clone_leaf_cow(src_pt, dst_pt, l, va, &parent_ro) != 0) {
                    free_pagetable_subtree(new_pdpt0_phys, 1);
                    dst_pml4[0] = 0;
                    goto fail;
                }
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

            /* FIXED (v4.6.0): RPT-§4.5 — 1GB huge page (defensive; never
             * created for user space): share unchanged, see the PML4[0]
             * branch above for why the old ref-count COW was unsound. */
            if (src_pdpte & PTE_PS) {
                log_printf(LOG_LEVEL_WARN,
                           "pagetable: clone: unexpected 1GB huge page in PML4[%d].PDPT[%d] (shared as-is)\n",
                           i, j);
                dst_pdpt[j] = src_pdpte;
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

                /* FIXED (v4.6.0): RPT-§5.2 — user 2MB huge pages are
                 * created by the ELF loader for large aligned segments.
                 * The old code logged a warning and DROPPED them, so the
                 * child's segment became a hole that the lazy fault path
                 * filled with zero pages (silent data corruption on fork).
                 * Now they are shared (read-only) or copied (writable). */
                if (src_pde & PTE_PS) {
                    /* FIXED (v4.9.3): A-FORK-2MB — clone_pde_2mb_cow()
                     * returns 0 = shared unchanged, 1 = shared read-only and
                     * the PARENT must lose write access, -1 = hard failure.
                     * This branch used to treat a non-zero return as failure,
                     * so any writable 2 MB user page above 512 GiB made the
                     * whole fork fail with ENOMEM; it also never cleared the
                     * parent's PTE_RW, so a writable huge page stayed writable
                     * in the parent and its stores leaked into the child's
                     * "shared" block.  This is the same protocol the PML4[0]
                     * path above uses (see the crc == 1 block there). */
                    int crc = clone_pde_2mb_cow(src_pde, &dst_pd[k]);
                    if (crc < 0) goto fail;
                    if (crc == 1) {
                        /* FIXED (v4.11.0): P1-2 — batched flush (see the
                         * PML4[0] branch above). */
                        src_pd[k] = src_pde & ~(uint64_t)PTE_RW;
                        parent_ro++;
                    }
                    continue;
                }

                uint64_t new_pt_phys = alloc_table_page();
                if (!new_pt_phys) goto fail;
                dst_pd[k] = new_pt_phys | PTE_STRUCT_FLAGS;

                uint64_t src_pt_phys = src_pde & PTE_ADDR_MASK;
                uint64_t *src_pt = phys_to_virt(src_pt_phys);
                uint64_t *dst_pt = phys_to_virt(new_pt_phys);

                for (int l = 0; l < 512; ++l) {
                    /* FIXED (v4.6.0): RPT-§4.5/§5.3 — COW-share the leaf
                     * page or duplicate its swap entry (see helper). */
                    uint64_t va = ((uint64_t)i << 39) | ((uint64_t)j << 30) |
                                  ((uint64_t)k << 21) | ((uint64_t)l << 12);
                    if (clone_leaf_cow(src_pt, dst_pt, l, va, &parent_ro) != 0)
                        goto fail;
                }
            }
        }
    }

    /* FIXED (v4.9.3): B-COW-TLB — one batched cross-CPU flush for every
     * parent PTE that lost write access.  The per-page invlpg inside
     * clone_leaf_cow() only fixes this CPU; a CLONE_VM sibling running
     * elsewhere could still hold a writable translation and write through
     * the COW isolation.
     * FIXED (v4.11.0): P1-2 — parent 2MB PDEs that were shared read-only are
     * counted in the same batch (they used to issue a synchronous
     * shootdown+ACK per entry while pt_lock was held). */
    if (parent_ro > 0) (void)smp_tlb_shootdown_all();

    log_printf(LOG_LEVEL_DEBUG, "pagetable: COW-cloned pml4 %p -> %p\n",
               (void *)(uintptr_t)current_cr3, (void *)(uintptr_t)new_cr3);
    irq_restore(irq_flags);
    spin_unlock(&pt_lock);
    return new_cr3;

fail:
    /* On failure, free the partially-built new PML4.
     * Return 0 so the caller knows allocation failed.
     * FIXED (v4.2.0): Return 0 instead of kernel_cr3 to prevent
     * the caller from using the kernel page table as the child's
     * address space, which would cause the child to share the
     * parent's address space.  (BUG-MEM-H4 / Top 10 #6) */
    /*
     * FIXED (v4.11.0): P1-2 — the reference counts taken by clone_leaf_cow()
     * and clone_pde_2mb_cow() ARE rolled back here: free_pagetable() walks
     * the partially-built child tree and calls page_ref_dec() for every leaf
     * and every shared 2MB block it contains, which cancels the increments
     * exactly.  (The parent's PTE_RW bits are left cleared; that is
     * self-healing — the page is no longer shared, so the next store takes a
     * COW fault whose ref_count <= 1 fast path restores write access — and
     * it is deliberately not reverted blindly: a scan cannot distinguish our
     * temporary COW marker from an mprotect(PROT_READ) the caller asked for.)
     * A failure can therefore not pin a page at ref >= 2.
     */
    log_printf(LOG_LEVEL_ERR,
               "pagetable: clone_current_pml4: allocation failed "
               "(walked PDPTE=%d, table allocs=%d)\n", dbg_walked, dbg_allocs);
    free_pagetable(new_cr3);
    irq_restore(irq_flags);
    spin_unlock(&pt_lock);
    return 0;
}

/* ================================================================
 * clone_kernel_pml4: create a fresh address space for exec()
 *
 * Used by exec() to create a new, empty user address space that shares
 * only the kernel mappings.  The caller then loads ELF segments into it.
 *
 * FIXED (v4.6.0): RPT-§4.3 — this function used to do
 *     dst_pml4[0] = src_pml4[0];
 * which shared the ENTIRE PML4[0] subtree (the kernel's PDPT) between the
 * new user process and the kernel:
 *   - every exec'd process copied-on-wrote into the kernel's own PDPT
 *     entries: two processes' user heaps (0x70000000 lives under
 *     PDPT[1]) overwrote each other's page tables;
 *   - free_pagetable() on exit walked that shared PDPT and handed the
 *     kernel's own page-table page back to the buddy allocator, destroying
 *     the 0-1GiB identity mapping for the whole system.
 * The fork path was fixed in v4.2.3 but exec was forgotten.  Now every
 * address space gets its own PDPT0 whose entry [0] is the kernel identity
 * subtree (shared, never written to or freed) and whose entries [1..511]
 * start empty.
 *
 * FIXED (v4.6.0): RPT-§5.2 — also return 0 on OOM instead of kernel_cr3.
 * The caller (elf loader) only checks for 0; returning the kernel CR3 let
 * an OOM'd exec run the new user program on the KERNEL page table.
 * ================================================================ */
uint64_t clone_kernel_pml4(void) {
    void *newp = alloc_page();
    if (!newp) {
        log_printf(LOG_LEVEL_WARN, "pagetable: clone_kernel_pml4: alloc_page failed\n");
        return 0;
    }

    uint64_t *src_pml4 = phys_to_virt(kernel_cr3);
    uint64_t *dst_pml4 = (uint64_t *)newp;

    /* Copy kernel-half PML4 entries (256-511) directly (shared kernel
     * mappings; the kernel half is never modified per-process). */
    for (int i = 256; i < 512; ++i)
        dst_pml4[i] = src_pml4[i];

    if (!(src_pml4[0] & PTE_PRESENT)) {
        /* No identity mapping at all (very early boot / exotic loader). */
        dst_pml4[0] = 0;
        return (uint64_t)(uintptr_t)newp;
    }

    /* PML4[0]: process-private PDPT, only entry [0] (kernel identity
     * mapping, 0-1GiB) shared.  Entries [1..511] cover user virtual
     * addresses 1-512GiB and must start empty. */
    uint64_t new_pdpt0_phys = alloc_table_page();
    if (!new_pdpt0_phys) {
        /* FIXED (v4.7.2): say which allocation failed — the EFI-loader path
         * reported a bare "[SKIP] COW clone (allocation failed)" with no
         * further clue (audit D-6). */
        log_printf(LOG_LEVEL_WARN,
                   "pagetable: clone_kernel_pml4: PDPT allocation failed "
                   "(cr3=0x%llx pml4[0]=0x%llx)\n",
                   (unsigned long long)kernel_cr3,
                   (unsigned long long)(phys_to_virt(kernel_cr3))[0]);
        release_table_page((uint64_t)(uintptr_t)newp);
        return 0;
    }

    uint64_t *src_pdpt0 = phys_to_virt(src_pml4[0] & PTE_ADDR_MASK);
    uint64_t *dst_pdpt0 = phys_to_virt(new_pdpt0_phys);
    dst_pdpt0[0] = src_pdpt0[0];
    /* dst_pdpt0[1..511] are already zero (alloc_table_page zeroes). */

    dst_pml4[0] = new_pdpt0_phys | PTE_STRUCT_FLAGS;

    return (uint64_t)(uintptr_t)newp;
}

/*
 * user_page_present: Check if a user virtual address is mapped and
 * accessible in the current page table.
 *
 * FIXED (v4.6.0): RPT-§4.1 — the old implementation only checked
 * PTE_PRESENT and accepted any address below the canonical user limit.
 * Because the kernel identity-maps physical 0-1GiB in the shared low
 * address space WITHOUT the user bit, a user process could pass kernel
 * heap/PTE addresses as syscall buffers: the kernel then copied kernel
 * memory to/from user-controlled file data (full kernel read/write).
 *
 * Now:
 *  - addresses below 1GiB are rejected outright.  That range is the kernel
 *    identity region; user address spaces never contain user mappings
 *    there (every task that can execute user code owns a private PML4
 *    built by fork/exec, and the loaders refuse to map user pages below
 *    1GiB);
 *  - the leaf PTE (or the 2MB PDE for a huge page) must carry PTE_USER,
 *    otherwise it is kernel-only memory and must not be touched through a
 *    user pointer;
 *  - swapped-out pages (PRESENT=0, swap mark) are reported absent: the
 *    caller must not touch them without paging them in.
 *
 * Returns 1 if the address is a valid user mapping, 0 otherwise.
 */
int user_page_present(uint64_t vaddr) {
    /* Canonical user-space limit */
    if (vaddr > 0x00007FFFFFFFFFFFULL) return 0;

    /* RPT-§4.1 — the low 1GiB is the kernel identity map. */
    if (vaddr < KERNEL_PHYS_MAX) return 0;

    uint64_t pml4_idx = (vaddr >> 39) & 0x1FF;
    uint64_t pdpt_idx = (vaddr >> 30) & 0x1FF;
    uint64_t pd_idx   = (vaddr >> 21) & 0x1FF;
    uint64_t pt_idx   = (vaddr >> 12) & 0x1FF;

    /* FIXED (v4.13.0): AUDIT-P2-5 — the walk ran with no pt_lock, so a
     * concurrent munmap() could free a page-table page the walk was still
     * reading (use-after-free read of a recycled table). */
    spin_lock(&pt_lock);
    int ok = 0;
    uint64_t cr3 = read_cr3();
    uint64_t *pml4 = phys_to_virt(cr3);
    if (!(pml4[pml4_idx] & PTE_PRESENT) || !(pml4[pml4_idx] & PTE_USER)) goto out;
    uint64_t *pdpt = phys_to_virt(pml4[pml4_idx] & PTE_ADDR_MASK);
    if (!(pdpt[pdpt_idx] & PTE_PRESENT) || !(pdpt[pdpt_idx] & PTE_USER)) goto out;
    uint64_t *pd = phys_to_virt(pdpt[pdpt_idx] & PTE_ADDR_MASK);
    if (!(pd[pd_idx] & PTE_PRESENT) || !(pd[pd_idx] & PTE_USER)) goto out;
    if (pd[pd_idx] & PTE_PS) {
        ok = (pd[pd_idx] & PTE_USER) ? 1 : 0;
        goto out;
    }
    uint64_t *pt = phys_to_virt(pd[pd_idx] & PTE_ADDR_MASK);
    uint64_t pte = pt[pt_idx];
    if ((pte & PTE_PRESENT) && (pte & PTE_USER)) ok = 1;
out:
    spin_unlock(&pt_lock);
    return ok;
}

/*
 * FIXED (v4.1.4): vma_find - Check if a user address falls within any
 * registered VMA.  This prevents lazy allocation from bypassing guard
 * pages.  Without this check, any not-present page fault in user space
 * would trigger allocation, defeating stack guard page protection.
 * (BUG 3.1)
 *
 * FIXED (v4.6.0): RPT-§5.2 — traverse under the task's vma_lock.  The
 * registration/removal/exit paths take this lock and free VMA nodes, so an
 * unlocked walk could read a half-linked list or a node that was just
 * kfree()d.  Called from the page-fault handler, which runs with interrupts
 * already disabled; a re-entrant acquire by the same task is handled by the
 * MCS lock's recursion bookkeeping.
 */
int vma_find(struct task_struct *task, uint64_t addr) {
    if (!task) return 0;
    int found = 0;
    spin_lock((spinlock_t *)&task->vma_lock);
    struct vm_area *vma = task->vm_areas;
    while (vma) {
        if (addr >= vma->vm_start && addr < vma->vm_end) { found = 1; break; }
        vma = vma->next;
    }
    spin_unlock((spinlock_t *)&task->vma_lock);
    return found;
}

/*
 * FIXED (v4.5.0): P1-VMA-WRITE — vma_flags_at: return the VMA permission
 * flags covering @addr, or 0 when the address is not in any VMA.  Used by
 * the page-fault handler to enforce VM_WRITE on write faults (the lazy
 * allocator previously mapped every faulting page RW regardless of the
 * VMA's permissions, bypassing mprotect read-only protection).
 *
 * FIXED (v4.6.0): RPT-§5.2 — locked walk (see vma_find).
 */
uint64_t vma_flags_at(struct task_struct *task, uint64_t addr) {
    if (!task) return 0;
    uint64_t flags = 0;
    spin_lock((spinlock_t *)&task->vma_lock);
    struct vm_area *vma = task->vm_areas;
    while (vma) {
        if (addr >= vma->vm_start && addr < vma->vm_end) {
            flags = vma->vm_flags;
            break;
        }
        vma = vma->next;
    }
    spin_unlock((spinlock_t *)&task->vma_lock);
    return flags;
}

/*
 * FIXED (v4.13.0): AUDIT-P1-7 — swap-out is only valid for anonymous pages.
 * A file-backed mapping (MAP_PRIVATE or MAP_SHARED) has a backing store the
 * swap path cannot write back (MAP_SHARED dirty pages would silently stay in
 * the swap slot while the file on disk never sees them).  Returns 1 only for
 * a VMA with addr inside it and no vm_file / vm_shared.
 */
int vma_is_anonymous_at(struct task_struct *task, uint64_t addr) {
    if (!task) return 0;
    int anon = 0;
    spin_lock((spinlock_t *)&task->vma_lock);
    struct vm_area *vma = task->vm_areas;
    while (vma) {
        if (addr >= vma->vm_start && addr < vma->vm_end) {
            anon = (vma->vm_file == NULL && !vma->vm_shared);
            break;
        }
        vma = vma->next;
    }
    spin_unlock((spinlock_t *)&task->vma_lock);
    return anon;
}

/*
 * FIXED (v4.15.1): P1-J — 1 when @addr lies in a VMA whose pages are meant
 * to be shared between mappings (System V shm attach or MAP_SHARED file
 * mapping).  mprotect() passes this to pagetable_protect_range() so that
 * granting PROT_WRITE on such a mapping really sets PTE_RW even though the
 * physical page's reference count is > 1; for private VMAs the same
 * condition means COW-shared (fork) and the leaf must stay read-only.
 */
int vma_shared_at(struct task_struct *task, uint64_t addr) {
    if (!task) return 0;
    int shared = 0;
    spin_lock((spinlock_t *)&task->vma_lock);
    struct vm_area *vma = task->vm_areas;
    while (vma) {
        if (addr >= vma->vm_start && addr < vma->vm_end) {
            shared = ((vma->vm_flags & VM_SHM) != 0) || vma->vm_shared;
            break;
        }
        vma = vma->next;
    }
    spin_unlock((spinlock_t *)&task->vma_lock);
    return shared;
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
struct vm_area *vma_register_node(struct task_struct *task, uint64_t start,
                                  uint64_t end, uint64_t flags,
                                  struct file *file, uint64_t offset,
                                  int shared) {
    if (!task) return NULL;
    if (start >= end) return NULL;
    if (end > 0x00007FFFFFFFFFFFULL) return NULL;

    struct vm_area *vma = (struct vm_area *)kmalloc(sizeof(*vma));
    if (!vma) return NULL;
    memset(vma, 0, sizeof(*vma));

    vma->vm_start = start;
    vma->vm_end   = end;
    vma->vm_flags = flags;
    /*
     * FIXED (v4.14.0): P2-3 — attach the backing-file fields BEFORE the
     * node becomes visible in task->vm_areas.  The old sys_mmap() registered
     * a bare VMA and then guessed that current->vm_areas was its new node;
     * a CLONE_VM sibling prepending another VMA won that race and left
     * MAP_SHARED mappings without vm_file (dirty pages never written back,
     * file reference leaked).  Returning the exact node (and filling it
     * under vma_lock) removes both the guess and the half-initialised
     * window.
     */
    vma->vm_file   = file;
    vma->vm_offset = offset;
    vma->vm_shared = shared;

    /* FIXED (v4.2.7): BUG-VMA-MERGE-ATOMIC — hold vma_lock while modifying the list */
    spin_lock((spinlock_t*)&task->vma_lock);
    vma->next     = task->vm_areas;
    task->vm_areas = vma;
    spin_unlock((spinlock_t*)&task->vma_lock);

    return vma;
}

int vma_register(struct task_struct *task, uint64_t start, uint64_t end, uint64_t flags) {
    /* FIXED (v4.14.0): P2-3 — existing callers keep the int status API. */
    return vma_register_node(task, start, end, flags, NULL, 0, 0) ? 0 : -1;
}

/*
 * FIXED (v4.7.2): vma_set_prot_range — apply a new protection to exactly
 * [start, end), splitting VMAs as needed.
 *
 * mprotect() used to walk the list *after* its PTE loop had advanced
 * va_page to the end of the range, then test `v->vm_end <= va_page`.  For
 * the most common call (a range that exactly covers one VMA) that test was
 * true and the VMA was skipped entirely; for a sub-range it overwrote the
 * whole VMA.  Either way the VMA's VM_WRITE no longer matched the PTEs, and
 * the COW fast path — which trusts VM_WRITE — silently restored write
 * access on the next fault, defeating mprotect (audit S-A1).
 *
 * Returns 0 on success, -1 when a split cannot be allocated (callers
 * should then fail the syscall without having changed the PTEs).
 */
int vma_set_prot_range(struct task_struct *task, uint64_t start, uint64_t end,
                       uint64_t perm) {
    if (!task || start >= end) return 0;

    spin_lock((spinlock_t *)&task->vma_lock);

    for (struct vm_area *v = task->vm_areas; v; v = v->next) {
        if (v->vm_end <= start || v->vm_start >= end) continue;

        if (v->vm_start >= start && v->vm_end <= end) {
            v->vm_flags = (v->vm_flags & ~(uint64_t)(VM_READ | VM_WRITE | VM_EXEC))
                          | perm;
            continue;
        }

        if (v->vm_start < start && v->vm_end > end) {
            /* Split into keep / protected / keep. */
            struct vm_area *mid  = (struct vm_area *)kmalloc(sizeof(*mid));
            struct vm_area *right = (struct vm_area *)kmalloc(sizeof(*right));
            if (!mid || !right) {
                if (mid) kfree(mid);
                if (right) kfree(right);
                spin_unlock((spinlock_t *)&task->vma_lock);
                return -1;
            }
            if (v->vm_file) {
                (void)vfs_file_dup(v->vm_file);
                (void)vfs_file_dup(v->vm_file);
            }
            *right = *v;
            right->vm_start = end;
            right->next = v->next;

            *mid = *v;
            mid->vm_start = start;
            mid->vm_end = end;
            mid->vm_flags = (v->vm_flags & ~(uint64_t)(VM_READ | VM_WRITE | VM_EXEC))
                            | perm;
            mid->next = right;

            v->vm_end = start;
            v->next = mid;
            v = right;            /* continue after the three nodes */
            continue;
        }

        struct vm_area *nn = (struct vm_area *)kmalloc(sizeof(*nn));
        if (!nn) {
            spin_unlock((spinlock_t *)&task->vma_lock);
            return -1;
        }
        if (v->vm_file) (void)vfs_file_dup(v->vm_file);

        if (v->vm_start < start) {
            /* Tail [start, vm_end) gets the new protection. */
            *nn = *v;
            nn->vm_start = start;
            nn->vm_flags = (v->vm_flags & ~(uint64_t)(VM_READ | VM_WRITE | VM_EXEC))
                           | perm;
            nn->next = v->next;
            v->vm_end = start;
            v->next = nn;
            v = nn;
        } else {
            /* Head [vm_start, end) gets the new protection.
             * FIXED (v4.13.0): AUDIT-P1-5 — the new protection used to be
             * written to v AFTER v had been advanced past `end` (v became
             * [end, vm_end), outside the requested range), while the new head
             * node nn kept the OLD flags.  A single-page mprotect therefore
             * marked the whole tail read-only in the VMA table while leaving
             * its PTEs writable (or, upgrading, granted write permission to
             * the part outside the range).  Write the new flags to nn and
             * leave the remainder v untouched. */
            *nn = *v;
            nn->vm_end = end;
            nn->vm_flags = (v->vm_flags & ~(uint64_t)(VM_READ | VM_WRITE | VM_EXEC))
                           | perm;
            nn->next = v->next;
            v->vm_start = end;
            v->next = nn;
            v = nn;
        }
        continue;
    }

    spin_unlock((spinlock_t *)&task->vma_lock);
    return 0;
}

/*
 * FIXED (v4.7.0): vma_unmap_range — remove or trim every VMA that overlaps
 * [start, end).
 *
 * MAP_FIXED used to unmap the page tables and then register a second VMA on
 * top of the old one; the stale node stayed in the list forever, so
 * vma_flags_at() could return the old (possibly read-only) flags for the
 * new mapping, munmap() matched the wrong node and fork()/exec() cloned a
 * range that no longer existed.  A range fully inside a VMA drops that
 * node; a range cutting one edge trims it; a range in the middle splits
 * the node in two (one extra kmalloc, failure leaves the range untouched).
 *
 * Returns 0 on success, -1 on allocation failure (nothing modified).
 */
int vma_unmap_range(struct task_struct *task, uint64_t start, uint64_t end) {
    if (!task || start >= end) return -1;

    spin_lock((spinlock_t *)&task->vma_lock);

    struct vm_area *v = task->vm_areas;
    struct vm_area *prev = NULL;
    while (v) {
        struct vm_area *next = v->next;
        if (v->vm_end <= start || v->vm_start >= end) {
            prev = v;
            v = next;
            continue;
        }

        if (v->vm_start >= start && v->vm_end <= end) {
            /* Fully covered: unlink and free. */
            if (prev) prev->next = next;
            else task->vm_areas = next;
            if (v->vm_file) vfs_close(v->vm_file);
            kfree(v);
            v = next;
            continue;
        }

        if (v->vm_start < start && v->vm_end > end) {
            /* Split: right half becomes a new node. */
            struct vm_area *right = (struct vm_area *)kmalloc(sizeof(*right));
            if (!right) {
                spin_unlock((spinlock_t *)&task->vma_lock);
                return -1;
            }
            /*
             * FIXED (v4.7.6): take a reference for the split-off node.
             *
             * *right = *v copies vm_file, but the fully-covered path above
             * closes it once, so a partial munmap left two nodes sharing one
             * reference: the second close underflowed the file refcount
             * (use-after-free on the next access).  vma_set_prot_range()
             * already duplicates; this path was missed (audit v4.7.5 P1).
             */
            if (v->vm_file) (void)vfs_file_dup(v->vm_file);
            *right = *v;
            right->vm_start = end;
            right->next = next;
            v->vm_end = start;
            v->next = right;
            prev = right;               /* the new node starts at @end */
            v = next;
            continue;
        }

        if (v->vm_start < start) {
            v->vm_end = start;          /* trim the tail */
        } else {
            v->vm_start = end;          /* trim the head */
        }
        prev = v;
        v = next;
    }

    spin_unlock((spinlock_t *)&task->vma_lock);
    return 0;
}

/*
 * FIXED (v4.7.0): vma_find_gap — find a free user range of @len bytes at or
 * above @start, below @limit, skipping every registered VMA.
 *
 * sys_mmap() used to hand out current->mmap_base blindly.  The ASLR window
 * for mmap ([0x7F0000000000, 0x7FFFFFFFFFFF]) completely covered the stack
 * ASLR region ([0x7FFFF0000000, 0x7FFFF3FFF000]) and nothing checked for
 * overlap, so a draw near the top of the window could place an anonymous
 * mapping on top of the user stack (or an ELF segment).  The mapping then
 * either replaced the stack PTEs or was later unmapped by the stack guard,
 * and the first user write faulted at an address with no VMA.  The caller
 * now walks its existing VMAs and only accepts a gap.
 */
uint64_t vma_find_gap(struct task_struct *task, uint64_t start, uint64_t len,
                      uint64_t limit) {
    if (!task || len == 0) return 0;
    if (start >= limit) return 0;

    uint64_t addr = start;
    for (int guard = 0; guard < 512; guard++) {
        if (addr >= limit || len > limit - addr) return 0;

        uint64_t conflict_end = 0;
        spin_lock((spinlock_t *)&task->vma_lock);
        for (struct vm_area *v = task->vm_areas; v; v = v->next) {
            if (addr < v->vm_end && addr + len > v->vm_start) {
                if (v->vm_end > conflict_end) conflict_end = v->vm_end;
            }
        }
        spin_unlock((spinlock_t *)&task->vma_lock);

        if (conflict_end == 0) return addr;
        addr = (conflict_end + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    }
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
        /* FIXED (v4.7.2): anchor on the exact heap base.  `<=` matched any
         * RW VMA that happened to start below 0x70000000 (e.g. an ET_EXEC
         * data segment), and extending it swallowed that mapping
         * (audit S-A10). */
        if (walk->vm_flags == flags && walk->vm_start == 0x70000000ULL) {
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
        /*
         * FIXED (v4.14.0): P2-1 — a VM_DONTCOPY VMA (the kernel-owned GUI
         * framebuffer mapping) is not inherited by the fork child.  The
         * matching PTE was already dropped by clone_leaf_cow().
         */
        if (src->vm_flags & VM_DONTCOPY) {
            src = src->next;
            continue;
        }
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
/*
 * FIXED (v4.6.0): RPT-§4.6/§5.2 — COW resolution helpers.
 *
 * The old code checked the reference count under pt_lock, released the lock,
 * then did the PTE compare-and-swap after the copy.  Two CPUs (or a fork
 * cloning the page table in the window) could therefore make a page writable
 * while it was still shared, and the CAS wrote into a PT that an unmap could
 * already have released.  These helpers keep the reference check, the PTE
 * update and the reference drop inside one pt_lock critical section; the
 * only work done outside is the page allocation and copy, after which the
 * PTE is revalidated against the value sampled on entry.
 *
 * cow_try_resolve_4k() return values:
 *   0 - fault no longer applies (already resolved / swapped / unmapped): retry
 *   1 - resolved: the page is writable in this address space
 *   2 - page is shared and new_page is NULL: caller must allocate and recall
 */
static int cow_try_resolve_4k(uint64_t cr3, uint64_t vaddr,
                              uint64_t expected_pte, void *new_page) {
    /*
     * FIXED (v4.7.5): acquire pt_lock BEFORE masking interrupts.
     *
     * Every task-context page-table operation used to do irq_save() first,
     * so a CPU queued on pt_lock waited with IF=0 and could not service a
     * TLB-shootdown IPI.  The holder then timed out waiting for that CPU's
     * ACK ("tlb: ACK timeout from CPU 3", sender CPU 0) and escalated to a
     * full flush; with three timeouts in a row it gave up and left a possibly
     * stale TLB.  Waiting with interrupts enabled lets the waiter ACK; the
     * critical section itself is still protected by irq_save() below, so no
     * interrupt can re-enter the page-table code while it is being mutated.
     */
    spin_lock(&pt_lock);
    uint64_t irq_flags = irq_save();

    uint64_t *pml4 = phys_to_virt(cr3);
    uint64_t e = pml4[(vaddr >> 39) & 0x1FF];
    if (!(e & PTE_PRESENT)) { irq_restore(irq_flags); spin_unlock(&pt_lock); return 0; }
    uint64_t *pdpt = phys_to_virt(e & PTE_ADDR_MASK);
    e = pdpt[(vaddr >> 30) & 0x1FF];
    if (!(e & PTE_PRESENT) || (e & PTE_PS)) { irq_restore(irq_flags); spin_unlock(&pt_lock); return 0; }
    uint64_t *pd = phys_to_virt(e & PTE_ADDR_MASK);
    e = pd[(vaddr >> 21) & 0x1FF];
    if (!(e & PTE_PRESENT) || (e & PTE_PS)) { irq_restore(irq_flags); spin_unlock(&pt_lock); return 0; }
    uint64_t *pt = phys_to_virt(e & PTE_ADDR_MASK);
    uint64_t *slot = &pt[(vaddr >> 12) & 0x1FF];
    uint64_t pte = *slot;

    if (!(pte & PTE_PRESENT)) { irq_restore(irq_flags); spin_unlock(&pt_lock); return 0; }
    /* FIXED (v4.13.0): AUDIT-P2-3 — a present leaf WITHOUT PTE_USER (kernel /
     * supervisor mapping, or a PROT_NONE-mapped page) is not a COW page: the
     * old fast path restored RW on it (for rc=1) or copied it, turning a
     * permission violation into a retry-forever fault storm.  Report a
     * violation to the caller (-1) so it delivers SIGSEGV. */
    if (!(pte & PTE_USER)) { irq_restore(irq_flags); spin_unlock(&pt_lock); return -1; }
    if (new_page && expected_pte && pte != expected_pte) {
        irq_restore(irq_flags); spin_unlock(&pt_lock); return 0;
    }

    uint64_t phys_page = pte & PTE_ADDR_MASK;
    if (page_ref_count(phys_page) <= 1) {
        /* Sole mapping: just restore write permission.  Done under pt_lock so
         * a concurrent fork (which also takes pt_lock before taking its
         * reference) cannot turn this into "writable while shared". */
        *slot = pte | PTE_RW;
        irq_restore(irq_flags);
        spin_unlock(&pt_lock);
        smp_tlb_shootdown(vaddr);
        return 1;
    }

    if (!new_page) { irq_restore(irq_flags); spin_unlock(&pt_lock); return 2; }

    /* Shared: install the private copy under the lock. */
    stac();
    memcpy(new_page, (void *)(uintptr_t)(vaddr & ~0xFFFULL), PAGE_SIZE);
    clac();

    /* FIXED (v4.14.0): P2-1 — never lose the DONTCOPY mark on COW. */
    uint64_t new_flags = (pte & (PTE_USER | PTE_NX | PTE_DONTCOPY)) |
                         PTE_PRESENT | PTE_RW;
    uint64_t new_pte = ((uint64_t)(uintptr_t)new_page & PTE_ADDR_MASK) | new_flags;
    *slot = new_pte;
    irq_restore(irq_flags);
    spin_unlock(&pt_lock);

    /* Drop this mapping's reference to the shared page.  If another process
     * still maps it, the page survives there.
     * FIXED (v4.11.0): P0-5/P2-1 — flush FIRST and release the reference
     * only once the invalidation is confirmed.  The old order (dec, then
     * shootdown) could free the page while a remote CPU still used its stale
     * read-only translation; if the flush cannot be confirmed the reference
     * goes to the deferred-free queue. */
    struct tlb_flush_fail cow_fail;
    (void)smp_tlb_shootdown_ex(0, vaddr, &cow_fail);
    tlb_release_or_defer(phys_page, &cow_fail);
    return 1;
}

/*
 * Resolve a write fault on a user 2MB huge page.  Same two-phase protocol as
 * the 4KB variant, but a shared page is COW'd by giving this address space a
 * private 2MB copy (splitting a shared block is unsound with the block-level
 * reference accounting; see split_huge_page()).
 *
 * FIXED (v4.11.0): P2-1 — the 2 MiB copy is NOT performed under pt_lock
 * anymore: a 2 MiB memcpy takes milliseconds under TCG, and the pt_lock +
 * IF=0 window is exactly what starves the TLB-shootdown protocol (P0-5).
 * Phase 1 (new_block == NULL) only checks for sharing and, when a copy is
 * needed, PINS the shared block with one extra reference so the caller can
 * allocate and copy outside the lock without risking that a concurrent
 * munmap/exit frees the source.  Phase 2 (new_block != NULL) copies outside
 * the lock, then revalidates the PDE and commits; the pin is released with
 * the mapping reference, or handed to the deferred-free queue when the
 * final full flush is unconfirmed.
 *
 * @pin_base (in/out): phase 1 stores the pinned block here; the caller must
 * pass it back in phase 2, or release it with page_ref_dec(*pin_base) if it
 * aborts before phase 2.  Always set to 0 on return.
 *
 * Return values: 0 retry, 1 resolved, 2 needs a 2MB copy (block pinned).
 */
static int cow_try_resolve_2mb(uint64_t cr3, uint64_t vaddr, void *new_block,
                               uint64_t *pin_base) {
    uint64_t pinned = pin_base ? *pin_base : 0;
    if (pin_base) *pin_base = 0;

    /*
     * FIXED (v4.7.5): acquire pt_lock BEFORE masking interrupts.
     *
     * Every task-context page-table operation used to do irq_save() first,
     * so a CPU queued on pt_lock waited with IF=0 and could not service a
     * TLB-shootdown IPI.  The holder then timed out waiting for that CPU's
     * ACK ("tlb: ACK timeout from CPU 3", sender CPU 0) and escalated to a
     * full flush; with three timeouts in a row it gave up and left a possibly
     * stale TLB.  Waiting with interrupts enabled lets the waiter ACK; the
     * critical section itself is still protected by irq_save() below, so no
     * interrupt can re-enter the page-table code while it is being mutated.
     */
    spin_lock(&pt_lock);
    uint64_t irq_flags = irq_save();

    uint64_t *pml4 = phys_to_virt(cr3);
    uint64_t e = pml4[(vaddr >> 39) & 0x1FF];
    if (!(e & PTE_PRESENT)) { irq_restore(irq_flags); spin_unlock(&pt_lock); return 0; }
    uint64_t *pdpt = phys_to_virt(e & PTE_ADDR_MASK);
    e = pdpt[(vaddr >> 30) & 0x1FF];
    if (!(e & PTE_PRESENT) || (e & PTE_PS)) { irq_restore(irq_flags); spin_unlock(&pt_lock); return 0; }
    uint64_t *pd = phys_to_virt(e & PTE_ADDR_MASK);
    uint64_t pde = pd[(vaddr >> 21) & 0x1FF];
    if (!(pde & PTE_PRESENT) || !(pde & PTE_PS)) {
        irq_restore(irq_flags); spin_unlock(&pt_lock); return 0;
    }

    uint64_t huge_base = pde & PTE_ADDR_MASK;
    /* When the caller holds the phase-1 pin, the reference count includes
     * it: "one mapping left" means count <= 2. */
    uint32_t refs = page_ref_count(huge_base);
    uint32_t mapped_refs = (pinned && refs > 0) ? refs - 1 : refs;
    if (mapped_refs <= 1) {
        pd[(vaddr >> 21) & 0x1FF] = pde | PTE_RW;
        irq_restore(irq_flags);
        spin_unlock(&pt_lock);
        if (pinned) (void)page_ref_dec(pinned);
        /* FIXED (v4.7.5): one full-flush broadcast (superset of the 2MB
         * range) instead of 512 IPI/ACK rounds. */
        (void)smp_tlb_shootdown_all();
        return 1;
    }

    if (!new_block) {
        /* Phase 1: pin the shared block for the out-of-lock copy. */
        if (pinned) { irq_restore(irq_flags); spin_unlock(&pt_lock); return 2; }
        if (page_ref_inc(huge_base) < 0) {
            irq_restore(irq_flags);
            spin_unlock(&pt_lock);
            return 0;
        }
        if (pin_base) *pin_base = huge_base;
        irq_restore(irq_flags);
        spin_unlock(&pt_lock);
        return 2;
    }

    if (!pinned) {
        /* Defensive fallback for a one-phase caller: copy under the lock.
         * (The page-fault path always uses the two-phase form.) */
        stac();
        memcpy(new_block, (void *)(uintptr_t)huge_base, 0x200000);
        clac();
        uint64_t flags0 = pde & ~PTE_ADDR_MASK;
        uint64_t new_pde0 = ((uint64_t)(uintptr_t)new_block & PTE_ADDR_MASK) |
                            (flags0 & 0xFFFULL) | PTE_PRESENT | PTE_PS | PTE_RW;
        if (flags0 & PTE_NX) new_pde0 |= PTE_NX;
        pd[(vaddr >> 21) & 0x1FF] = new_pde0;
        irq_restore(irq_flags);
        spin_unlock(&pt_lock);
        struct tlb_flush_fail ff0;
        (void)smp_tlb_shootdown_ex(1, 0, &ff0);
        tlb_release_or_defer(huge_base, &ff0);
        return 1;
    }

    /* A pin is held for a different block (should not happen): drop it. */
    if (pinned != huge_base) {
        irq_restore(irq_flags);
        spin_unlock(&pt_lock);
        (void)page_ref_dec(pinned);
        return 0;
    }

    /* Phase 2: copy OUTSIDE the lock; the pin keeps huge_base alive even if
     * this address space is torn down concurrently.  The source is in the
     * kernel identity map (< 1 GiB), so the copy is not subject to SMAP. */
    irq_restore(irq_flags);
    spin_unlock(&pt_lock);

    stac();
    memcpy(new_block, (void *)(uintptr_t)huge_base, 0x200000);
    clac();

    /* Revalidate and commit under the lock: the PDE must still map exactly
     * the pinned block.  (Another CPU — e.g. a CLONE_VM sibling — may have
     * resolved the same fault or unmapped the range in the meantime.) */
    spin_lock(&pt_lock);
    irq_flags = irq_save();
    pml4 = phys_to_virt(cr3);
    e = pml4[(vaddr >> 39) & 0x1FF];
    if (!(e & PTE_PRESENT)) goto commit_abort;
    pdpt = phys_to_virt(e & PTE_ADDR_MASK);
    e = pdpt[(vaddr >> 30) & 0x1FF];
    if (!(e & PTE_PRESENT) || (e & PTE_PS)) goto commit_abort;
    pd = phys_to_virt(e & PTE_ADDR_MASK);
    pde = pd[(vaddr >> 21) & 0x1FF];
    if (!(pde & PTE_PRESENT) || !(pde & PTE_PS) ||
        (pde & PTE_ADDR_MASK) != huge_base) {
        goto commit_abort;
    }
    {
        uint64_t flags = pde & ~PTE_ADDR_MASK;
        uint64_t new_pde = ((uint64_t)(uintptr_t)new_block & PTE_ADDR_MASK) |
                           (flags & 0xFFFULL) | PTE_PRESENT | PTE_PS | PTE_RW;
        if (flags & PTE_NX) new_pde |= PTE_NX;
        pd[(vaddr >> 21) & 0x1FF] = new_pde;
    }
    irq_restore(irq_flags);
    spin_unlock(&pt_lock);

    /*
     * FIXED (v4.11.0): P0-5 — flush before dropping either reference (the
     * mapping's or the pin's): the old block must not be recyclable while a
     * remote CPU can still translate it through its stale read-only entry.
     */
    {
        struct tlb_flush_fail cow_fail;
        (void)smp_tlb_shootdown_ex(1, 0, &cow_fail);
        tlb_release_or_defer(huge_base, &cow_fail);  /* mapping reference */
        tlb_release_or_defer(pinned, &cow_fail);     /* phase-1 pin */
    }
    return 1;

commit_abort:
    irq_restore(irq_flags);
    spin_unlock(&pt_lock);
    /* The fault was already resolved (or the mapping is gone): release the
     * pin, the caller frees the unused private copy. */
    (void)page_ref_dec(pinned);
    return 0;
}

/* Is @va mapped in the current kernel page table?  Used only to decide
 * whether reading the faulting RSP for diagnostics would fault again. */
static int kernel_va_mapped(uint64_t va) {
    /*
     * FIXED (v4.15.1): P3-18 — the diagnostic walk ran without pt_lock, so
     * another CPU unmapping/forking could free an intermediate table while
     * this CPU dereferenced it.  Take pt_lock; trylock only, because the
     * panic path must never deadlock if the lock is already held (a
     * faulting CPU that died inside the critical section, or a lock owned
     * by the faulting context).  "Unknown" reports 0 and the caller falls
     * back to printing "caller RA unavailable".
     */
    if (!spin_trylock(&pt_lock)) return 0;
    uint64_t irq = irq_save();
    int mapped = 0;
    uint64_t *pml4 = phys_to_virt(read_cr3());
    uint64_t e = pml4[(va >> 39) & 0x1FF];
    if (e & PTE_PRESENT) {
        uint64_t *pdpt = phys_to_virt(e & PTE_ADDR_MASK);
        e = pdpt[(va >> 30) & 0x1FF];
        if (e & PTE_PRESENT) {
            if (e & PTE_PS) mapped = 1;
            else {
                uint64_t *pd = phys_to_virt(e & PTE_ADDR_MASK);
                e = pd[(va >> 21) & 0x1FF];
                if (e & PTE_PRESENT) {
                    if (e & PTE_PS) mapped = 1;
                    else {
                        uint64_t *pt = phys_to_virt(e & PTE_ADDR_MASK);
                        mapped = (pt[(va >> 12) & 0x1FF] & PTE_PRESENT) ? 1 : 0;
                    }
                }
            }
        }
    }
    irq_restore(irq);
    spin_unlock(&pt_lock);
    return mapped;
}

/*
 * 不依赖 console / .rodata 的 #PF 现场输出。
 *
 * 每次崩溃只能看到一串页表 dump，原因是 panic 自己也要走 console 和
 * .rodata；内存一坏，panic 就哑了。这里用**字符常量 + 局部变量**直接
 * 写 COM1：编译后全是立即数，不引用任何数据段。
 */
static void pf_raw_char(char c) {
    for (int i = 0; i < 50000; i++) {
        if (inb(0x3FD) & 0x20) { outb(0x3F8, (uint8_t)c); return; }
    }
}

static void pf_raw_u64(uint64_t v) {
    pf_raw_char('0');
    pf_raw_char('x');
    for (int sh = 60; sh >= 0; sh -= 4) {
        int d = (int)((v >> sh) & 0xF);
        pf_raw_char(d < 10 ? (char)('0' + d) : (char)('a' + d - 10));
    }
}

/*
 * FIXED (v4.10.1): PF-RAW-NOISE (v4.10.0 acceptance report §3.2) — the raw
 * COM1 dump is meant for a crash where the normal logging path may be
 * unusable, but it ran for EVERY page fault (the first 40 of them), so
 * ordinary COW faults printed
 *   [PF] CR2=0x00007ffff746edf8 IP=0x00000000400015bd ERR=0x0000000000000007
 * on the console while the kernel was working correctly.  A user reading the
 * console sees what looks like a page-fault storm during a normal fork (the
 * acceptance report observed five such lines during `mstress all 1000` on
 * -smp 4).
 *
 * It is now (a) compiled out by default (opt in with -DPF_RAW_DIAG=1 when
 * debugging exactly this path) and (b) still emitted unconditionally right
 * before every panic(), so a fatal fault loses no information.
 */
#ifndef PF_RAW_DIAG
#define PF_RAW_DIAG 0
#endif

static void pf_raw_report(uint64_t cr2, uint64_t rip, uint64_t err) {
    static volatile int budget = 40;      /* 只报前 40 次，避免正常 COW 刷屏 */
    if (budget <= 0) return;
    budget--;
    pf_raw_char('\n'); pf_raw_char('['); pf_raw_char('P'); pf_raw_char('F');
    pf_raw_char(']'); pf_raw_char(' ');
    pf_raw_char('C'); pf_raw_char('R'); pf_raw_char('2'); pf_raw_char('=');
    pf_raw_u64(cr2);
    pf_raw_char(' '); pf_raw_char('I'); pf_raw_char('P'); pf_raw_char('=');
    pf_raw_u64(rip);
    pf_raw_char(' '); pf_raw_char('E'); pf_raw_char('R'); pf_raw_char('R'); pf_raw_char('=');
    pf_raw_u64(err);
    pf_raw_char('\n');
}

/*
 * FIXED (v4.15.0): P0-1 / P1-G — kernel-mode faults on user mappings.
 *
 * The #PF error code's U/S bit describes the privilege of the ACCESS (CPL),
 * not the page.  A kernel copy under STAC therefore raises:
 *   - present+write, U/S=0 when it touches a COW-protected leaf (the PTE is
 *     present, user, and read-only after fork/clone);
 *   - not-present, U/S=0 when it touches a VMA-registered page that has not
 *     been materialised yet (mmap()+read()).
 * Both are legitimate accesses to a user mapping.  pf_handler_c() resolves
 * them exactly like the user-mode variants (COW copy / demand allocation);
 * when that is impossible the copy primitive gets -EFAULT through its
 * exception-table entry.  pf_kernel_fixup() performs that rewrite on the
 * saved interrupt frame: RAX = -1, RIP = fixup label.
 */
static int pf_kernel_fixup(uint64_t fault_rip, uint64_t *saved_rax,
                           uint64_t *saved_rip) {
    uint64_t fixup = 0;
    if (!saved_rax || !saved_rip) return 0;
    if (!user_copy_fault_fixup(fault_rip, &fixup)) return 0;
    *saved_rip = fixup;
    *saved_rax = (uint64_t)-1;
    return 1;
}

int pf_handler_c(uint64_t error_code, uint64_t fault_rip, uint64_t fault_rsp,
                 uint64_t *saved_rax, uint64_t *saved_rip) {
    uint64_t cr2;
    asm volatile ("mov %%cr2, %0" : "=r"(cr2));
    if (PF_RAW_DIAG) pf_raw_report(cr2, fault_rip, error_code);

    /* Performance counter: count all page faults */
    perf_inc(PERF_PAGE_FAULTS);
    /* Per-process page fault counter */
    if (current) current->page_fault_count++;

    /*
     * FIXED (v4.10.1): the #PF gate is an interrupt gate, so the CPU enters
     * this handler with IF=0.  Any pt_lock acquisition attempted from here
     * then waits with interrupts disabled, and a pt_lock holder that is
     * itself waiting for a TLB ACK from THIS CPU deadlocks until its full
     * retry budget expires (three 20M-spin attempts).  The v4.7.5 lock
     * discipline — "wait for pt_lock with interrupts enabled, disable them
     * only inside the critical section" — cannot hold inside an interrupt
     * gate unless the handler turns IF on first, so do that here.  Page-
     * fault handling is safe with interrupts enabled: the pt_lock critical
     * sections re-disable them via irq_save(), and this kernel does not
     * context-switch from an IRQ (only from syscall/blocking return points).
     * The final iretq restores the interrupted RFLAGS.
     *
     * Note: the one boot-time TLB ACK timeout still observed at gen≈279 on
     * -smp 4 (LIMITATIONS, TLB shootdown) is NOT this path — the monitor
     * capture showed the target CPU inside spin_lock(pt_lock) called from
     * map_page with IF=0, i.e. a caller that entered with interrupts already
     * off.  This fix removes the page-fault class of that window; the
     * remaining one is tracked honestly in LIMITATIONS.
     */
    irq_enable();

    int present = (error_code & 1) != 0;
    int write   = (error_code & 2) != 0;
    int user    = (error_code & 4) != 0;
    int instr   = (error_code & 0x10) != 0;   /* instruction fetch */

    if (!present) {
        /*
         * FIXED (v4.5.1): P2-SWAP — if the leaf PTE is a swap entry
         * (PRESENT=0, bit 62 set), page the data back in.  This runs
         * BEFORE the !user panic because a kernel-mode STAC access to a
         * swapped user page faults with U/S=0 (CPL-based, not PTE-based)
         * yet still needs to be paged in.
         *
         * FIXED (v4.6.0): RPT-§5.3 — the leaf walk is done through the
         * locked pagetable_get_pte() accessor (the old inline walk raced
         * with unmap/mprotect and could read a freed PT).
         */
        {
            uint64_t entry = pagetable_get_pte(read_cr3(), cr2);
            if (swap_pte_is_swap(entry)) {
                int sret = swap_in(cr2);
                if (sret == 0)
                    return 1;
                /*
                 * FIXED (v4.15.1): P1-K — swap_in() returns -2 when it lost
                 * the CAS race to another CPU (a CLONE_VM sibling faulting on
                 * the same swapped-out page): the winner installed the page,
                 * so this fault must simply retry.  The old code treated
                 * every failure as OOM and killed the whole process with
                 * SIGSEGV on a healthy retry.
                 */
                if (sret == -2)
                    return 1;
                /*
                 * FIXED (v4.7.0): a failed swap-in (OOM) must NOT fall
                 * through to lazy allocation.  Doing so replaced the swap
                 * entry with a fresh zero page: the process silently lost
                 * the page's contents AND the slot was never released.
                 * The data is still intact in the backing store, so tell
                 * the process it cannot fault this page in right now.
                 */
                log_printf(LOG_LEVEL_ERR,
                           "pf: swap-in failed at %p (out of memory), delivering SIGSEGV\n",
                           (void *)cr2);
                if (current) do_sys_kill(current->pid, SIGSEGV);
                return 0;
            } else if (entry & PTE_PRESENT) {
                /* Raced with another CPU that installed the mapping: just
                 * let the faulting instruction retry. */
                return 1;
            }
        }

        /*
         * Lazy allocation: allocate a zero-filled page and map it at the
         * faulting address on first access instead of at mmap/brk time.
         *
         * FIXED (v4.15.0): P1-G — the same demand-allocation path now also
         * serves kernel-mode faults (U/S=0) raised inside the user-copy
         * primitives.  A kernel read()/write() into a freshly mmap()ed page
         * is a legitimate first touch: the VMA is the authority, exactly as
         * in the user-mode case.  The address still has to be canonical
         * user space, above the kernel identity region, belong to a VMA and
         * satisfy that VMA's permissions; only the failure handling differs
         * (user -> SIGSEGV, kernel -> EFAULT fixup for copy primitives,
         * panic for anything else).
         *
         * FIXED (v4.1.4): (BUG 3.1) the VMA check stops lazy allocation from
         * mapping any not-present page and bypassing guard pages.
         * FIXED (v4.5.0): P1-VMA-WRITE — enforce the VMA's write permission.
         * FIXED (v4.6.0): RPT-§5.2 — enforce EXEC for instruction fetches and
         * honour read-only VMAs for data faults (W^X).
         */
        const char *lazy_reason = NULL;
        uint64_t vma_flags = 0;
        if (cr2 > USER_ADDR_MAX) {
            lazy_reason = "address outside user range";
        } else if (cr2 < KERNEL_PHYS_MAX) {
            lazy_reason = "page inside the 0-1GiB kernel identity region";
        } else if (!current) {
            lazy_reason = "no current task";
        } else {
            vma_flags = vma_flags_at(current, cr2);
            if (!vma_flags) lazy_reason = "address not in any VMA";
            else if (write && !(vma_flags & VM_WRITE)) lazy_reason = "write to read-only VMA";
            else if (!write && !(vma_flags & VM_READ)) lazy_reason = "read from non-readable VMA";
            else if (instr && !(vma_flags & VM_EXEC)) lazy_reason = "instruction fetch from non-executable VMA";
        }

        if (lazy_reason) {
            if (user) {
                log_printf(LOG_LEVEL_ERR, "Lazy alloc: %s at %p, sending SIGSEGV\n",
                           lazy_reason, (void *)cr2);
                if (current) do_sys_kill(current->pid, SIGSEGV);
                return 0;
            }
            /* Kernel-mode fault that cannot be satisfied from a VMA: a copy
             * primitive returns -EFAULT; anything else is a kernel bug. */
            if (pf_kernel_fixup(fault_rip, saved_rax, saved_rip)) return 1;
            log_printf(LOG_LEVEL_ERR,
                       "Page fault: kernel not-present at CR2=%p (code=0x%x) RIP=%p RSP=%p [%s]\n",
                       (void *)cr2, (unsigned int)error_code, (void *)fault_rip,
                       (void *)fault_rsp, lazy_reason);
            /*
             * FIXED (v4.6.0): RPT-§5.2 — the caller return address lives at
             * the faulting RSP, but that value is only meaningful (and only
             * safe to dereference) when the faulting RSP is a plausible,
             * mapped kernel stack address.  The old unconditional load could
             * fault a second time inside the fault handler.
             */
            if (fault_rsp >= PAGE_SIZE && fault_rsp < KERNEL_PHYS_MAX &&
                (fault_rsp & 7) == 0 && kernel_va_mapped(fault_rsp)) {
                log_printf(LOG_LEVEL_ERR, "Page fault: caller RA=%p\n",
                           (void *)*(uint64_t *)(uintptr_t)fault_rsp);
            } else {
                log_printf(LOG_LEVEL_ERR, "Page fault: caller RA unavailable (RSP=%p not mapped)\n",
                           (void *)fault_rsp);
            }
            pf_raw_report(cr2, fault_rip, error_code);
            panic("Kernel page fault: not-present at CR2=%p\n", (void *)cr2);
            return 0;
        }

        /* Allocate a zero-filled physical page */
        void *new_page = alloc_page();
        if (!new_page) {
            /*
             * FIXED (v4.7.0): under memory pressure SIGSEGV is not enough.
             * If the process has a handler (or the signal is blocked) the
             * faulting instruction simply retries and the CPU spins in a
             * fault storm.  OOM is unrecoverable for this instruction, so
             * terminate the task with the uncatchable SIGKILL.
             */
            log_printf(LOG_LEVEL_ERR, "Lazy alloc: out of memory at CR2=%p, killing task\n",
                       (void *)cr2);
            do_sys_kill(current->pid, SIGKILL);
            return 0;
        }

        /* Map the page at the faulting address with the VMA's permissions:
         * RW only for writable VMAs, executable only for VM_EXEC VMAs (all
         * other pages get PTE_NX, restoring W^X for user data). */
        uint64_t page_addr = cr2 & ~0xFFFULL;
        uint64_t flags = PTE_PRESENT | PTE_USER;
        if (vma_flags & VM_WRITE) flags |= PTE_RW;
        if (!(vma_flags & VM_EXEC)) flags |= PTE_NX;
        int ret = map_user_page(current->cr3, page_addr, (uint64_t)(uintptr_t)new_page, flags);
        if (ret < 0) {
            log_printf(LOG_LEVEL_ERR, "Lazy alloc: map_user_page failed at CR2=%p\n",
                       (void *)cr2);
            free_page(new_page);
            if (current) do_sys_kill(current->pid, SIGSEGV);
            return 0;
        }

        log_printf(LOG_LEVEL_DEBUG, "Lazy alloc: mapped %p -> %p (vma_flags=0x%llx)\n",
                   (void *)page_addr, new_page, (unsigned long long)vma_flags);
        return 1;
    }

    /*
     * FIXED (v4.15.0): P0-1 — protection fault on a write to a present
     * page.  This is the COW trigger (or an mprotect-protected page).
     *
     * After fork/clone both the parent and the child run with PTE_RW
     * cleared on every shared page.  A kernel copy_to_user() under STAC
     * that writes into one of those pages faults with present=1, write=1,
     * U/S=0 (the U/S bit is the CPL of the access, not the page).  The old
     * code required `user` here, so such a fault fell through to the
     * SMAP-violation branch and killed a perfectly healthy process with
     * SIGSEGV (read()/fstat()/getcwd() back-filling a buffer that was
     * touched before fork()).
     *
     * A kernel-mode write fault is treated as COW only when the leaf is
     * genuinely COW-protected: present, PTE_USER, and PTE_RW **clear**.
     * A write fault on an already-writable user page from CPL=0 is a real
     * SMAP violation (kernel touched a user page without STAC) and still
     * goes to the SMAP branch below.  Everything else about the resolution
     * is identical to the user-mode path: the VMA owns write permission
     * and cow_try_resolve_* performs the reference check / copy atomically.
     *
     * FIXED (v4.6.0): RPT-§4.6 — the COW fast path used to make any
     * present+write+user page writable when its reference count was 1,
     * WITHOUT consulting the VMA.  A page made read-only by
     * mprotect(PROT_READ) (or a read-only ELF segment) therefore became
     * writable again on the first write fault, completely bypassing
     * write protection.  The VMA is the authority on whether a write is
     * allowed; only then may COW restore write permission.
     */
    if (present && write) {
        if (!current) goto unhandled;

        uint64_t cr3 = read_cr3();
        uint64_t pte0 = pagetable_get_pte(cr3, cr2);

        if (!user) {
            /* Kernel-mode: only a present, user, read-only (COW) leaf is
             * eligible.  A 2MB huge page carries PTE_RW on the PDE itself,
             * which pagetable_peek_leaf() returns. */
            uint64_t leaf = (pte0 & PTE_PRESENT) ? pte0
                                                 : pagetable_peek_leaf(cr3, cr2);
            if (!((leaf & PTE_PRESENT) && (leaf & PTE_USER) && !(leaf & PTE_RW)))
                goto smap_check;
        }

        uint64_t vma_flags = vma_flags_at(current, cr2);
        if (!vma_flags || !(vma_flags & VM_WRITE)) {
            if (user) {
                log_printf(LOG_LEVEL_ERR,
                           "COW: write to read-only VMA at CR2=%p (vma_flags=0x%llx), sending SIGSEGV\n",
                           (void *)cr2, (unsigned long long)vma_flags);
                do_sys_kill(current->pid, SIGSEGV);
                return 0;
            }
            /* Kernel-mode write to a non-writable user VMA: copy primitives
             * report EFAULT; anything else is a bug and goes to SMAP below. */
            if (pf_kernel_fixup(fault_rip, saved_rax, saved_rip)) return 1;
            goto smap_check;
        }

        /*
         * FIXED (v4.6.0): RPT-§4.5/§5.2 — COW resolution happens inside the
         * pt_lock-protected helper: reference check, PTE update and the
         * reference drop of the old page are atomic with respect to fork,
         * unmap and other CPUs' COW.  Page allocation and the copy happen
         * outside the lock; the PTE is revalidated before committing.
         */
        if (swap_pte_is_swap(pte0)) {
            /* Raced with swap-out: let the instruction retry and take the
             * swap-in path above. */
            return 1;
        }

        if (pte0 & PTE_PRESENT) {
            int rc = cow_try_resolve_4k(cr3, cr2, 0, NULL);
            if (rc < 0) { do_sys_kill(current->pid, SIGSEGV); return 0; }
            if (rc == 1) {
                log_printf(LOG_LEVEL_DEBUG, "COW: single-ref page at %p, made writable\n",
                           (void *)cr2);
                return 1;
            }
            if (rc == 0) return 1;    /* already resolved by another CPU */

            /* rc == 2: shared page, needs a private copy. */
            void *new_page = alloc_page();
            if (!new_page) {
                /* FIXED (v4.7.0): see the lazy-alloc OOM note — SIGSEGV
                 * could be caught, leaving the page read-only and the
                 * instruction retrying forever. */
                log_printf(LOG_LEVEL_ERR, "COW: out of memory at %p, killing task\n",
                           (void *)cr2);
                do_sys_kill(current->pid, SIGKILL);
                return 0;
            }
            int rc3 = cow_try_resolve_4k(cr3, cr2, pte0, new_page);
            if (rc3 < 0) {
                free_page(new_page);
                do_sys_kill(current->pid, SIGSEGV);
                return 0;
            }
            if (rc3 == 1) {
                /*
                 * FIXED (v4.7.2): the page may have become sole-mapped in
                 * the window, in which case the helper just restores PTE_RW
                 * and never installs our copy — free it instead of leaking
                 * 4 KiB per race (audit S-A5).
                 */
                uint64_t installed = pagetable_get_pte(cr3, cr2) & PTE_ADDR_MASK;
                if (installed != ((uint64_t)(uintptr_t)new_page & PTE_ADDR_MASK))
                    free_page(new_page);
                perf_inc(PERF_COW_COUNT);
                log_printf(LOG_LEVEL_DEBUG, "COW: resolved at %p, new phys=%p\n",
                           (void *)cr2, new_page);
            } else {
                /* Another CPU resolved the fault: release the unused copy. */
                free_page(new_page);
            }
            return 1;
        }

        /* Not a 4KB leaf: the fault may be on a 2MB huge page. */
        uint64_t cow_pin = 0;
        int rc2 = cow_try_resolve_2mb(cr3, cr2, NULL, &cow_pin);
        if (rc2 == 1) {
            perf_inc(PERF_COW_COUNT);
            return 1;
        }
        if (rc2 == 0) return 1;
        {
            /* rc2 == 2: the shared block is pinned for the out-of-lock copy
             * (FIXED (v4.11.0): P2-1). */
            void *new_block = alloc_pages(FORK_HUGE_PAGE_ORDER);
            if (!new_block) {
                /* FIXED (v4.7.0): OOM must terminate, not raise a catchable
                 * SIGSEGV that leaves the instruction retrying. */
                if (cow_pin) (void)page_ref_dec(cow_pin);  /* P2-1: drop pin */
                log_printf(LOG_LEVEL_ERR,
                           "COW: out of memory for 2MB page at %p, killing task\n",
                           (void *)cr2);
                do_sys_kill(current->pid, SIGKILL);
                return 0;
            }
            if (cow_try_resolve_2mb(cr3, cr2, new_block, &cow_pin) == 1) {
                /* FIXED (v4.7.2): same race as the 4 KiB path — release the
                 * unused 2 MiB block if it was not installed. */
                uint64_t installed2 = pagetable_get_pte(cr3, cr2) & PTE_ADDR_MASK;
                if (installed2 != ((uint64_t)(uintptr_t)new_block & PTE_ADDR_MASK))
                    free_pages(new_block, FORK_HUGE_PAGE_ORDER);
                perf_inc(PERF_COW_COUNT);
                log_printf(LOG_LEVEL_DEBUG, "COW: 2MB page resolved at %p\n", (void *)cr2);
            } else {
                free_pages(new_block, FORK_HUGE_PAGE_ORDER);
            }
        }
        return 1;
    }

    /*
     * SMAP violation: present=1, access was from supervisor (!user),
     * but the page is a user page (U/S=1 in PTE).
     * This means kernel code touched a user page without STAC.
     * Log the error and kill the offending process if in user context,
     * or panic if in pure kernel context (no current task).
     */
smap_check:
    if (present && !user) {
        /*
         * FIXED (v4.15.0): P0-1/P1-G — a kernel-mode protection fault whose
         * RIP is one of the protected user-copy instructions is a copy
         * primitive that hit a user mapping it may not write (read-only VMA,
         * mprotected page, ...).  The primitive's exception-table entry turns
         * it into -EFAULT, exactly as Linux does for copy_to_user() on a
         * read-only mapping; it is not a SMAP bug.
         */
        if (pf_kernel_fixup(fault_rip, saved_rax, saved_rip)) return 1;
        /* Verify the page is actually a user page by checking the PTE.
         * Only the leaf PTE's USER bit is definitive (NM9 fix).
         * Intermediate PTEs (PML4, PDPT, PD) may or may not have
         * PTE_USER set depending on the mapping path, so we walk
         * through them checking only PRESENT, then verify USER on
         * the final leaf PTE. */
        /* FIXED (v4.3.0): NEW-12 SMAP-LOCK — hold pt_lock during
         * page table walk to prevent race with concurrent unmap.
         *
         * FIXED (v4.6.0): RPT-§5.2 — take pt_lock with interrupts disabled
         * (same discipline as map_page/unmap_page).  The old bare
         * spin_lock() left interrupts enabled: a page fault raised in an
         * IRQ context (or an IRQ arriving while this handler held the lock)
         * could re-enter this path on the same CPU and self-deadlock.
         *
         * FIXED (v4.10.1): but the WAIT must be with interrupts enabled
         * (spin_lock first, then irq_save — the v4.7.5 discipline used by
         * every other pt_lock site).  The old order here disabled interrupts
         * before spin_lock(), so the wait happened with IF=0 and deadlocked
         * against a pt_lock holder that was waiting for this CPU's TLB ACK;
         * see the note at the top of pf_handler_c. */
        spin_lock(&pt_lock);
        uint64_t pf_irq = irq_save();

        int is_user_page = 0;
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
                        is_user_page = (pd[pd_idx] & PTE_USER) != 0;
                    } else {
                        uint64_t *pt = phys_to_virt(pd[pd_idx] & PTE_ADDR_MASK);
                        is_user_page = ((pt[pt_idx] & PTE_PRESENT) &&
                                        (pt[pt_idx] & PTE_USER)) != 0;
                    }
                }
            }
        }
        spin_unlock(&pt_lock);
        irq_restore(pf_irq);

        if (is_user_page) goto smap_violation;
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
            return 0;
        }
        pf_raw_report(cr2, fault_rip, error_code);
        panic("SMAP violation in kernel context at CR2=%p\n", (void *)cr2);
        return 0;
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

    /*
     * FIXED (v4.7.0): a user-mode fault that no branch above claimed is a
     * normal segmentation fault, not a kernel bug.
     *
     * The x86 error code's P bit means "the page was PRESENT", not "the
     * access was legal", so a user READ of a supervisor page (the classic
     * `int x = *(volatile int*)0;` — address 0 is present via the kernel
     * identity map but carries U/S=0) arrives here as
     * present=1, write=0, user=1.  v4.6.0 only handled the write variant
     * (COW) and the kernel-mode variant (SMAP), so the read and
     * instruction-fetch variants fell into panic() and one line of user
     * code halted the whole machine.  POSIX requires SIGSEGV for the
     * process instead.
     */
    if (user && current) {
        log_printf(LOG_LEVEL_WARN,
                   "pf: user fault at CR2=%p (code=0x%x) rip=%p -> SIGSEGV\n",
                   (void *)cr2, (unsigned int)error_code, (void *)fault_rip);
        do_sys_kill(current->pid, SIGSEGV);
        return 0;
    }

    pf_raw_report(cr2, fault_rip, error_code);
    panic("Unhandled page fault at CR2=%p\n", (void *)cr2);
    return 0;
}

/* ================================================================
 * free_pagetable_subtree: release one PDPT subtree and the PDPT page
 *
 * Used to tear down a process-private PDPT (process exit) and to roll back
 * a partially built clone on OOM.  start_idx = 1 skips PDPT[0], which for
 * PML4[0] is the shared kernel identity subtree and must never be released.
 *
 * FIXED (v4.6.0): RPT-§4.5/§5.2 — all release decisions now go through the
 * unified page reference protocol:
 *   - 4KB leaves: page_ref_dec(), which frees the page only when the last
 *     mapping is gone (the old hand-rolled underflow dance could free twice
 *     or leak);
 *   - 2MB huge PDEs (read-only COW-shared segment inherited from the
 *     parent): page_ref_dec() drops this address space's block reference;
 *   - PT/PD/PDPT pages: page_ref_dec() as well, since alloc_table_page()
 *     gives them exactly one reference.
 * 1GB huge pages are never created for user space; they are skipped (the
 * defensive sharing in clone_current_pml4 does not take a reference either).
 * ================================================================ */
static void free_pagetable_subtree(uint64_t pdpt_phys, int start_idx) {
    if (!pdpt_phys) return;

    uint64_t *pdpt = phys_to_virt(pdpt_phys);

    for (int j = start_idx; j < 512; ++j) {
        uint64_t pdpte = pdpt[j];
        if (!(pdpte & PTE_PRESENT)) continue;

        if (pdpte & PTE_PS) {
            /* 1GB huge page: not a buddy allocation here; never freed. */
            continue;
        }

        uint64_t pd_phys = pdpte & PTE_ADDR_MASK;
        uint64_t *pd = phys_to_virt(pd_phys);

        for (int k = 0; k < 512; ++k) {
            uint64_t pde = pd[k];
            if (!(pde & PTE_PRESENT)) continue;

            if (pde & PTE_PS) {
                /* 2MB huge page: one block reference per address space. */
                /* FIXED (v4.14.0): P2-1 — borrowed DONTCOPY mappings own no reference. */
                if (!(pde & PTE_DONTCOPY))
                    (void)page_ref_dec(pde & PTE_ADDR_MASK);
                continue;
            }

            uint64_t pt_phys = pde & PTE_ADDR_MASK;
            uint64_t *pt = phys_to_virt(pt_phys);

            for (int l = 0; l < 512; ++l) {
                uint64_t pte = pt[l];
                /*
                 * FIXED (v4.7.0): a swapped-out page has PRESENT=0 but is
                 * still owned by this address space.  Skipping it (the old
                 * `if (!present) continue`) leaked its swap slot forever:
                 * SWAP_SLOTS is 64, so after 64 "page out -> process exit"
                 * cycles the swap subsystem failed permanently.
                 */
                if (swap_pte_is_swap(pte)) {
                    swap_slot_release_pte(pte);
                    continue;
                }
                if (!(pte & PTE_PRESENT)) continue;
                /*
                 * FIXED (v4.14.0): P2-1 — a PTE_DONTCOPY leaf points at
                 * kernel-owned memory (GUI framebuffer) and never took a
                 * page reference; dropping one here would free a page of
                 * the kmalloc block (or underflow its head) on exit/exec.
                 */
                if (pte & PTE_DONTCOPY) continue;
                (void)page_ref_dec(pte & PTE_ADDR_MASK);
            }
            release_table_page(pt_phys);
        }
        release_table_page(pd_phys);
    }
    release_table_page(pdpt_phys);
}

/* ================================================================
 * free_pagetable: tear down a process address space
 *
 * For each leaf mapping: drop its reference; the page is returned to the
 * buddy allocator only when the last reference is gone.
 *
 * FIXED (v4.6.0): RPT-§4.3/§4.5 — two structural fixes:
 *  1. PML4[0] may still point at the KERNEL's shared PDPT on address
 *     spaces created by the old clone_kernel_pml4 / vfork sharing.  Walking
 *     it released the kernel identity subtree and handed the kernel's own
 *     PDPT page back to the buddy allocator, destroying the 0-1GiB mapping
 *     for the whole machine.  The kernel half and any PML4[0] entry that is
 *     literally the kernel's PML4[0] entry are now left untouched.
 *  2. Every release goes through page_ref_dec(), including the
 *     page-table pages themselves; the old code mixed raw free_page() with
 *     a private decrement implementation.
 * The walk holds pt_lock (recursive acquisition is supported by the MCS
 * lock, which matters for the clone rollback path that already holds it).
 * ================================================================ */

void free_pagetable(uint64_t pml4_phys) {
    if (!pml4_phys) return;

    if (pml4_phys == get_kernel_cr3()) {
        log_printf(LOG_LEVEL_ERR,
                   "pagetable: free_pagetable: refusing to free the kernel page table\n");
        return;
    }

    /*
     * FIXED (v4.7.5): acquire pt_lock BEFORE masking interrupts.
     *
     * Every task-context page-table operation used to do irq_save() first,
     * so a CPU queued on pt_lock waited with IF=0 and could not service a
     * TLB-shootdown IPI.  The holder then timed out waiting for that CPU's
     * ACK ("tlb: ACK timeout from CPU 3", sender CPU 0) and escalated to a
     * full flush; with three timeouts in a row it gave up and left a possibly
     * stale TLB.  Waiting with interrupts enabled lets the waiter ACK; the
     * critical section itself is still protected by irq_save() below, so no
     * interrupt can re-enter the page-table code while it is being mutated.
     */
    spin_lock(&pt_lock);
    uint64_t irq_flags = irq_save();

    uint64_t *pml4 = phys_to_virt(pml4_phys);
    uint64_t *kpml4 = phys_to_virt(get_kernel_cr3());
    uint64_t shared_kernel_pdpt0 = kpml4[0];

    for (int i = 0; i < 256; ++i) {  /* user half only */
        uint64_t pml4e = pml4[i];
        if (!(pml4e & PTE_PRESENT)) continue;

        if (i == 0 && pml4e == shared_kernel_pdpt0) {
            /* Shared kernel PML4[0] entry: not ours, must not be freed. */
            log_printf(LOG_LEVEL_WARN,
                       "pagetable: free_pagetable: pml4[0] still shares the kernel identity subtree, skipping it\n");
            pml4[0] = 0;
            continue;
        }

        /* PML4[0] holds the kernel identity subtree in PDPT[0]: start at 1.
         * All other PML4 entries are fully process-private. */
        free_pagetable_subtree(pml4e & PTE_ADDR_MASK, (i == 0) ? 1 : 0);
        pml4[i] = 0;
    }

    release_table_page(pml4_phys);

    irq_restore(irq_flags);
    spin_unlock(&pt_lock);
}
