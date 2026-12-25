/*
 * pagetable.h - Page table management interface
 *
 * Architecture:
 *   - 4-level x86_64 paging: PML4 → PDPT → PD → PT → Page (4KB).
 *   - Kernel identity-maps 0–1GB via 2MB huge pages (PML4[0]).
 *   - User space: PML4[1..255], kernel-half PML4[256..511] shared.
 *   - Copy-On-Write (COW): clone_current_pml4() deep-copies user page
 *     tables, marking leaf pages read-only and incrementing ref_count.
 *     pf_handler_c() handles write faults by copying pages.
 *   - 2MB huge pages in kernel mapping: split on-demand via split_huge_page().
 *   - map_page() handles PTE overwrite: decrements old page's ref_count,
 *     frees it if ref_count reaches 0, then maps the new page.
 *
 * Memory model:
 *   - Physical addresses 0–1GB are identity-mapped (kernel accessible).
 *   - phys_to_virt(pa) = (uint64_t *)(uintptr_t)pa for identity-mapped range.
 *   - Page table pages are allocated via alloc_page() from buddy allocator.
 *   - ref_count is tracked via page descriptors in mem.c.
 */
#ifndef PAGETABLE_H
#define PAGETABLE_H

#include <stdint.h>

/* Page table entry flags (usable by callers) */
#define PTE_PRESENT    0x001ULL
#define PTE_RW         0x002ULL
#define PTE_USER       0x004ULL
#define PTE_PWT        0x008ULL  /* FIXED (v4.7.0): write-through (MMIO) */
#define PTE_PCD        0x010ULL  /* FIXED (v4.7.0): cache-disable (MMIO) */
#define PTE_ACCESSED   0x020ULL  /* FIXED (v4.5.1): shared with pagetable.c */
#define PTE_DIRTY      0x040ULL  /* FIXED (v4.5.1): dirty bit (leaf PTEs) */
#define PTE_PS         0x080ULL  /* Page Size (2MB in PD, 1GB in PDPT) */
#define PTE_NX         (1ULL << 63)
/*
 * FIXED (v4.14.0): P2-1 — software-only leaf bit (x86_64 bit 9 is AVAIL:
 * ignored by the MMU).  It marks a mapping whose physical frames are owned
 * by someone else (the kernel GUI window framebuffer) and therefore must
 * NOT be reference-counted through this PTE: fork does not clone the leaf,
 * free_pagetable() does not page_ref_dec() it, and an explicit unmap must
 * not release it.  mprotect/COW preserve the bit.
 */
#ifndef PTE_DONTCOPY
#define PTE_DONTCOPY   (1ULL << 9)
#endif

/* SMAP/SMEP: Supervisor Mode Access/Execution Prevention
 * STAC sets AC flag (temporarily allow kernel to access user pages).
 * CLAC clears AC flag (re-enable SMAP protection).
 * Must be used in pairs around copy_from_user/copy_to_user.
 *
 * FIXED (v4.3.7): BUG-10f — Check SMAP availability before stac/clac.
 * On CPUs without SMAP, stac/clac are no-ops to avoid #UD. */
static inline void stac(void) {
    extern int smap_available;
    if (smap_available) {
        asm volatile ("stac" ::: "memory");
    }
}
static inline void clac(void) {
    extern int smap_available;
    if (smap_available) {
        asm volatile ("clac" ::: "memory");
    }
}

/* FIXED (v4.12.0): §6.E E4 — page size comes from include/types.h (as does
 * mem.h's alias); this header only names the shift that goes with it. */
#include "include/types.h"
#ifndef PAGE_SIZE
#define PAGE_SIZE      4096ULL
#endif
#define PAGE_SHIFT     12
#define PAGE_MASK      0xFFFFFFFFFFFFF000ULL

/* Identity-mapped physical memory range (0..KERNEL_PHYS_MAX).
 * The kernel identity-maps physical memory 0..kernel_end (~1GB).
 * phys_to_virt validates that a physical address is within this range. */
#define KERNEL_PHYS_MAX  (0x40000000ULL)  /* 1GB identity-mapped */

/* ================================================================
 * M9: high kernel window for firmware runtime services.
 *
 * RuntimeServicesCode/Data are placed by the firmware wherever it likes —
 * with 4 GiB of RAM OVMF puts them near the top of RAM, far above the
 * 1 GiB identity map.  The kernel therefore keeps a second, large-page
 * window at KERNEL_WINDOW_BASE that mirrors physical 0..4 GiB.  It lives
 * in PML4[256] (the shared kernel half), so every task address space can
 * reach it, and it is executable because runtime *code* is called through
 * it after SetVirtualAddressMap().
 * ================================================================ */
#define KERNEL_WINDOW_BASE  0xFFFF808000000000ULL  /* PML4[257]: 0xFFFF800000000000 is the UEFI framebuffer */
#define KERNEL_WINDOW_SIZE  0x100000000ULL          /* 4 GiB */
#define KERNEL_WINDOW_END   (KERNEL_WINDOW_BASE + KERNEL_WINDOW_SIZE)

/*
 * FIXED (v4.14.0): P2-1 — VMA counterpart of PTE_DONTCOPY: a VMA carrying
 * this flag is not copied into a fork child.  The definition lives here
 * next to the PTE bit it pairs with (the other VM_* bits are in sched.h,
 * which is concurrently edited by another subsystem); it can be moved to
 * sched.h later without changing the value.
 */
#ifndef VM_DONTCOPY
#define VM_DONTCOPY    0x400ULL
#endif

/* Map the window (idempotent; called from page_table_init). */
void kernel_window_init(void);
/* Window virtual address for a physical address below KERNEL_WINDOW_SIZE. */
void *kernel_window_ptr(uint64_t phys);

/* Convert physical address to kernel virtual address.
 * Physical addresses in the identity-mapped range (0..1GB) are
 * directly accessible as virtual addresses. */
uint64_t *phys_to_virt(uint64_t pa);

/* Physical address mask for PTE (bits 12-51) */
#define PTE_ADDR_MASK  0x000FFFFFFFFFF000ULL

void page_table_init(void);
uint64_t get_kernel_cr3(void);

/*
 * clone_current_pml4: COW-aware deep clone of user-space page tables.
 * Allocates new intermediate tables (PDPT/PD/PT) and marks leaf pages
 * read-only with incremented ref_count in both parent and child.
 * Handles 2MB huge pages (read-only: shared; writable: private copy for
 * the child) and swapped-out pages (swap slot duplicated for the child).
 * Returns: physical address of new PML4, or 0 on failure.
 */
uint64_t clone_current_pml4(void);

/*
 * clone_kernel_pml4: create a fresh address space for exec().
 * Copies the kernel-half PML4 entries and installs a process-private
 * PDPT0 whose entry [0] is the shared kernel identity subtree (0-1GiB)
 * and whose entries [1..511] are empty.
 * FIXED (v4.6.0): RPT-§4.3 — exec used to share the entire kernel PDPT0
 * (cross-process heap corruption, kernel page tables freed on exit).
 * FIXED (v4.6.0): RPT-§5.2 — returns 0 on OOM (never kernel_cr3).
 */
uint64_t clone_kernel_pml4(void);

/* Map a single page. Intermediate tables are always kernel-only.
 *
 * FIXED (v4.6.0): RPT-§4.5 — map_page() does NOT take a reference on the
 * new page (the caller owns the allocation reference); it drops the mapping
 * reference of a PTE it replaces.  FIXED (v4.6.0): RPT-§4.1 — user mappings
 * below 1GiB are rejected for user address spaces (kernel identity region). */
int map_page(uint64_t pml4_phys, uint64_t vaddr, uint64_t paddr, uint64_t flags);

/*
 * FIXED (v4.1.9): Map a 2MB huge page.  Uses a PDE with PS=1 to map
 * a 2MB-aligned region as a single huge page, reducing TLB pressure
 * and page table memory usage.  (H-28: elfloader huge page handling)
 *
 * @pml4_phys:  physical address of PML4 table
 * @vaddr:      2MB-aligned virtual address
 * @paddr:      2MB-aligned physical address
 * @flags:      PTE flags (USER, RW, NX, etc.)
 * Returns:     0 on success, -1 on failure
 */
int map_huge_page_2mb(uint64_t pml4_phys, uint64_t vaddr, uint64_t paddr, uint64_t flags);

/* Convenience: map a user-accessible page. */
int map_user_page(uint64_t pml4_phys, uint64_t vaddr, uint64_t paddr, uint64_t flags);

/*
 * Unmap the mapping that covers @vaddr, without freeing the physical page.
 *
 * FIXED (v4.6.0): RPT-§5.2 — huge-page semantics:
 *  - user 2MB page (vaddr >= 1GiB, process-private order-9 mapping): the PDE
 *    is dropped; the caller must page_ref_dec() the address it read from the
 *    PDE (that frees the block when the last mapping is gone);
 *  - kernel identity 2MB page (vaddr < 1GiB, shared direct map): the PDE is
 *    SPLIT into 4KB identity entries and only @vaddr's page is removed; the
 *    shared kernel page tables are never released.  (Clearing the PDE would
 *    unmap 2MB of the kernel's own memory — observed as a boot-time triple
 *    fault from scheduler_init()'s kernel-stack guard.)
 *  - 4KB mappings: PTE cleared + TLB shootdown; empty process-private tables
 *    are released, shared kernel tables never are.
 */
void unmap_page(uint64_t pml4_phys, uint64_t vaddr);

/*
 * FIXED (v4.14.0): P1-1 — unmap @vaddr and return the physical address of
 * the leaf whose mapping reference the caller now owns.  Unlike
 * pagetable_get_pte(), this also resolves a 2MB huge PDE and returns the
 * order-9 block base, so munmap() releases exactly one reference for the
 * whole huge page (the same unit free_pagetable_subtree() drops on exit).
 *
 * Returns 0 for holes, swap entries (the swap slot is released here and
 * there is no page reference to drop), kernel identity mappings, and
 * PTE_DONTCOPY foreign mappings (which never owned a reference).  A TLB
 * invalidation has been issued; the caller must confirm it (see
 * tlb_confirm_and_release in syscall.c) before calling page_ref_dec().
 */
uint64_t pagetable_unmap_for_release(uint64_t pml4_phys, uint64_t vaddr);

/*
 * FIXED (v4.14.0): P1-1 — locked leaf peek that also exposes huge entries
 * (PS set in the PD/PDPT entry), unlike pagetable_get_pte() which
 * contractually returns 0 for huge pages.  Used by MAP_FIXED validation so
 * that a huge mapping is actually seen and refused instead of silently
 * skipped.  A swap entry is returned as-is; holes return 0.
 */
uint64_t pagetable_peek_leaf(uint64_t pml4_phys, uint64_t vaddr);

/*
 * FIXED (v4.6.0): RPT-§5.3 — lock-protected leaf PTE access for the swap
 * subsystem.  Both must be used together: pagetable_get_pte() inspects the
 * PTE under pt_lock, pagetable_replace_pte() commits the change only if the
 * PTE still equals the inspected value (so a racing fork/unmap/COW makes the
 * update fail cleanly instead of writing through a stale table pointer).
 * pagetable_get_pte() returns 0 for addresses not backed by a 4KB page table
 * (holes and 2MB huge pages); a swap entry is returned unchanged.
 */
uint64_t pagetable_get_pte(uint64_t pml4_phys, uint64_t vaddr);
int pagetable_replace_pte(uint64_t pml4_phys, uint64_t vaddr,
                          uint64_t expected, uint64_t new_pte);

/*
 * FIXED (1.0): MPROTECT-RACE — apply @new_flags to every present 4KB leaf
 * PTE in [start, end) under pt_lock, then flush the TLB on all CPUs with a
 * single broadcast.  Frame address and A/D bits are preserved.
 *
 * FIXED (v4.15.1): P1-I / P1-J — 2MB huge pages are no longer skipped: an
 * exclusive huge page is split into 4KB leaves and protected per page; a
 * shared read-only huge page is updated in place (PDE kept PS).  Granting
 * PTE_RW on a leaf whose page is still COW-shared (page_ref > 1) keeps the
 * leaf read-only so the next store faults into the COW path, unless
 * @allow_shared_rw is non-zero (VM_SHM / MAP_SHARED VMA, where sharing is
 * intentional).  Returns the number of PTEs actually changed.
 *
 * This is the only entry point mprotect() may use: writing leaf PTEs from
 * outside pagetable.c bypasses both the lock and the shootdown.
 */
int pagetable_protect_range(uint64_t pml4_phys, uint64_t start, uint64_t end,
                            uint64_t new_flags, int allow_shared_rw);

/*
 * FIXED (v4.6.0): RPT-§5.3 — swap-out scanner support: find the next mapped
 * user 4KB page at or after @start_va (page-aligned) in the current address
 * space.  Returns 1 with *out_va set, 0 if none.  The walk is locked.
 */
int pagetable_next_user_page(uint64_t start_va, uint64_t *out_va);

/* Map a contiguous range. */
int map_range(uint64_t pml4_phys, uint64_t vaddr, uint64_t paddr, uint64_t size, uint64_t flags);

/*
 * FIXED (v4.11.0): P0-5 — deferred physical-page release.
 *
 * A page-table mutation that replaces or removes a mapping may only release
 * the old physical page once every online CPU has confirmed the TLB
 * invalidation (a stale remote translation would otherwise let another task
 * touch a page already returned to the buddy allocator: cross-process UAF).
 * smp_tlb_shootdown_ex() reports exactly which CPUs could not be confirmed;
 * pagetable.c internally queues such pages in a bounded delayed-release
 * queue and retires them when a later FULL TLB flush advances those CPUs'
 * confirmed-flush generation past the recorded requirement.
 *
 * pagetable_tlb_deferred_drain() is called by the SMP layer after a
 * confirmed full flush; it may also be called by any component that wants
 * to retry the release (entries whose requirement is still unmet simply
 * stay queued).
 */
void pagetable_tlb_deferred_drain(void);

/* FIXED (v4.15.1): P3-19 — release (or defer when the flush in @fail was not
 * confirmed) a batch of unmapped page references. */
struct tlb_flush_fail;
void pagetable_tlb_release_batch(uint64_t *pa, int count,
                                 const struct tlb_flush_fail *fail);

/*
 * free_pagetable: COW-aware recursive free.
 * Decrements ref_count for each leaf page; frees physical pages
 * only when ref_count reaches 0.
 */
void free_pagetable(uint64_t pml4_phys);

/*
 * user_page_present: Check if a user virtual address is mapped in the
 * current page table. Used by copy_from_user/copy_to_user to avoid
 * kernel panics when accessing unmapped user addresses.
 */
int user_page_present(uint64_t vaddr);

/*
 * pf_handler_c: Page fault handler with COW support.
 * @error_code: CPU error code from #PF exception.
 * @fault_rip:  faulting instruction pointer (FIXED v4.5.0: P1-PF-RIP).
 * @fault_rsp:  stack pointer at fault time (caller-RA probe).
 * @saved_rax:  saved-RAX slot of the interrupt frame (user-copy fixup).
 * @saved_rip:  saved-RIP slot of the interrupt frame (user-copy fixup).
 * Called from arch/x86_64/pf_handler.S.
 * Returns 1 when the fault was resolved (the instruction may be retried, or
 * a copy primitive resumes at its fixup label with RAX = -1), 0 when it was
 * not (pf_handler_tail terminates the task).  FIXED (v4.15.0): P0-1/P1-G.
 */
int pf_handler_c(uint64_t error_code, uint64_t fault_rip, uint64_t fault_rsp,
                 uint64_t *saved_rax, uint64_t *saved_rip);

/*
 * FIXED (v4.1.4): VMA management for guard page protection.
 * (BUG 3.1)
 */
struct vm_area;
struct task_struct;
struct file;
/* Register a VMA for a task.  Returns 0 on success, -1 on failure. */
int vma_register(struct task_struct *task, uint64_t start, uint64_t end, uint64_t flags);
/*
 * FIXED (v4.14.0): P2-3 — register a VMA and return the exact node that
 * was installed.  @file (may be NULL) is attached, together with @offset
 * and @shared, BEFORE the node is linked under vma_lock; on success the
 * node owns the caller's @file reference.  This replaces sys_mmap's old
 * "current->vm_areas is my new node" guess, which lost the backing file
 * when a CLONE_VM sibling prepended another VMA concurrently.
 */
struct vm_area *vma_register_node(struct task_struct *task, uint64_t start,
                                  uint64_t end, uint64_t flags,
                                  struct file *file, uint64_t offset,
                                  int shared);
/* FIXED (v4.5.1): PERF-BRK — idempotent brk-heap registration (see
 * pagetable.c): extends the existing heap VMA in place instead of
 * prepending a duplicate on every brk()/sbrk() call. */
int vma_register_brk(struct task_struct *task, uint64_t new_end, uint64_t flags);
/* Free all VMAs for a task (called on task exit). */
void vma_free_all(struct task_struct *task);
/* Deep-copy all VMAs from parent to child (called on fork). */
int vma_clone(struct task_struct *parent, struct task_struct *child);
/* Check if an address falls within any registered VMA.  (BUG 4.8) */
int vma_find(struct task_struct *task, uint64_t addr);
/* FIXED (v4.7.0): find a free range [start, start+len) below limit,
 * skipping every registered VMA.  Returns the chosen base or 0. */
uint64_t vma_find_gap(struct task_struct *task, uint64_t start, uint64_t len,
                      uint64_t limit);
/* FIXED (v4.7.0): drop/trim/split VMAs overlapping [start, end) — used by
 * MAP_FIXED before installing a replacement mapping. */
int vma_unmap_range(struct task_struct *task, uint64_t start, uint64_t end);
/* FIXED (v4.7.2): apply a protection to exactly [start,end), splitting VMAs. */
int vma_set_prot_range(struct task_struct *task, uint64_t start, uint64_t end,
                       uint64_t perm);
/* FIXED (v4.5.0): P1-VMA-WRITE — permission flags of the VMA covering addr (0 if none). */
uint64_t vma_flags_at(struct task_struct *task, uint64_t addr);
int vma_is_anonymous_at(struct task_struct *task, uint64_t addr); /* FIXED (v4.13.0): P1-7 */
int vma_shared_at(struct task_struct *task, uint64_t addr); /* FIXED (v4.15.1): P1-J */
/* FIXED (v4.5.0): P2-GUARD-PAGE — unmap the linker-reserved stack guard page. */
void guard_page_unmap(void);

/*
 * exec_elf: Load an ELF executable and create a new process.
 * @path: VFS path to the ELF binary.
 * Returns: new PID on success, negative on error.
 *
 * DEPRECATED: Use exec_elf_replace() instead for correct POSIX
 * exec() semantics (replaces current process in-place).
 */
int exec_elf(const char *path);
/* FIXED (v4.12.0): §6.D D14 — the argv/envp-carrying form used by
 * the kernel shell so `exec prog a b` really passes a and b. */
int exec_elf_argv(const char *path, char *const argv[],
                  char *const envp[]);

/*
 * FIXED (v4.2.0): exec_elf_replace - Replace current process with
 * a new ELF image (proper POSIX exec semantics).
 * @path:          VFS path to the ELF binary.
 * @new_rsp_out:   output — new user stack pointer.
 * @new_pml4_out:  output — new PML4 physical address.
 * @argv:          argument vector (NULL-terminated, may be NULL).
 * @envp:          environment vector (NULL-terminated, may be NULL).
 * Returns: new user entry point, or NULL on failure.
 * (Top 10 #1 / BUG-PROC-H1)
 */
/* FIXED (v4.4.4): P0-3 — Added argv/envp parameters */
void *exec_elf_replace(const char *path, uint64_t *new_rsp_out,
                       uint64_t *new_pml4_out,
                       char *const argv[], char *const envp[]);

/*
 * rodata_protect: Mark the kernel's read-only data segment as
 * read-only in the page tables. Called during boot.
 */
void rodata_protect(void);

/*
 * kernel_selftest: Run the kernel self-test suite.
 */
void kernel_selftest(void);

#endif
