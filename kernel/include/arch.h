/*
 * arch.h - Architecture abstraction layer
 *
 * Provides architecture-independent macros and inline functions.
 * x86_64 is the only architecture with a real port (kernel_main, memory
 * management, scheduler, drivers).  riscv64 / aarch64 / loongarch64 are
 * bootstrap skeletons: they have an entry stub and early init, but no
 * scheduler integration and no runnable kernel (see .review/FIX-boot-arch.md
 * and LIMITATIONS.md).  Do not advertise them as usable.
 *
 * FIXED (v4.6.0): RPT-§13.1 — architecture selection is now explicit.
 * The build system passes exactly one -DARCH_xxx (kernel/Makefile:
 * `-DARCH_$(ARCH)`); when no -D is given the compiler's own target macros
 * select the architecture instead of an unconditional `#define ARCH_X86_64`
 * fallback, which used to make a riscv64 cross compiler build x86-64 asm.
 * An explicit -D that disagrees with the compiler target is a hard error,
 * so a mismatched build fails at the first translation unit instead of at
 * the first inline-asm statement.
 */
#ifndef KERNEL_ARCH_H
#define KERNEL_ARCH_H

#include <stdint.h>

/* ================================================================
 * Architecture selection
 * ================================================================ */
#if (defined(ARCH_X86_64) ? 1 : 0) + (defined(ARCH_RISCV64) ? 1 : 0) + \
    (defined(ARCH_AARCH64) ? 1 : 0) + (defined(ARCH_LOONGARCH64) ? 1 : 0) > 1
#error "more than one ARCH_* macro is defined; select exactly one architecture"
#endif

#if !defined(ARCH_X86_64) && !defined(ARCH_RISCV64) && \
    !defined(ARCH_AARCH64) && !defined(ARCH_LOONGARCH64)
#  if defined(__x86_64__) || defined(_M_X64)
#    define ARCH_X86_64 1
#  elif defined(__riscv) && (__riscv_xlen == 64)
#    define ARCH_RISCV64 1
#  elif defined(__aarch64__)
#    define ARCH_AARCH64 1
#  elif defined(__loongarch64) || defined(__loongarch_lp64) || \
        defined(__loongarch_lp64__) || defined(__loongarch64__)
#    define ARCH_LOONGARCH64 1
#  else
#    error "no architecture selected: pass -DARCH_X86_64, -DARCH_RISCV64, -DARCH_AARCH64 or -DARCH_LOONGARCH64"
#  endif
#endif

/* Consistency: an explicit -DARCH_* must match the compiler target. */
#if defined(ARCH_X86_64) && !(defined(__x86_64__) || defined(_M_X64))
#error "ARCH_X86_64 selected but the compiler does not target x86-64"
#endif
#if defined(ARCH_RISCV64) && !(defined(__riscv) && (__riscv_xlen == 64))
#error "ARCH_RISCV64 selected but the compiler does not target RV64"
#endif
#if defined(ARCH_AARCH64) && !defined(__aarch64__)
#error "ARCH_AARCH64 selected but the compiler does not target AArch64"
#endif
#if defined(ARCH_LOONGARCH64) && \
    !(defined(__loongarch64) || defined(__loongarch_lp64) || \
      defined(__loongarch_lp64__) || defined(__loongarch64__))
#error "ARCH_LOONGARCH64 selected but the compiler does not target LoongArch64"
#endif

/* Human-readable architecture name (ARCH_NAME was previously undefined for
 * every architecture; arch/riscv64/arch_init.c used it and could not
 * compile — RPT-§13.1). */
#if defined(ARCH_X86_64)
#  define ARCH_NAME "x86_64"
#elif defined(ARCH_RISCV64)
#  define ARCH_NAME "riscv64"
#elif defined(ARCH_AARCH64)
#  define ARCH_NAME "aarch64"
#elif defined(ARCH_LOONGARCH64)
#  define ARCH_NAME "loongarch64"
#endif

/* ================================================================
 * Memory barrier
 * ================================================================ */
#if defined(ARCH_X86_64)
static inline void arch_mfence(void) {
    asm volatile ("mfence" ::: "memory");
}
#elif defined(ARCH_RISCV64)
static inline void arch_mfence(void) {
    asm volatile ("fence iorw, iorw" ::: "memory");
}
#elif defined(ARCH_AARCH64)
static inline void arch_mfence(void) {
    asm volatile ("dmb ish" ::: "memory");
}
#elif defined(ARCH_LOONGARCH64)
static inline void arch_mfence(void) {
    asm volatile ("dbar 0" ::: "memory");
}
#endif

/* ================================================================
 * Halt instruction
 * ================================================================ */
#if defined(ARCH_X86_64)
static inline void arch_halt(void) {
    asm volatile ("hlt" ::: "memory");
}
#elif defined(ARCH_RISCV64)
static inline void arch_halt(void) {
    asm volatile ("wfi" ::: "memory");
}
#elif defined(ARCH_AARCH64)
static inline void arch_halt(void) {
    asm volatile ("wfi" ::: "memory");
}
#elif defined(ARCH_LOONGARCH64)
static inline void arch_halt(void) {
    asm volatile ("idle 0" ::: "memory");
}
#endif

/* ================================================================
 * Interrupt control
 * ================================================================ */
#if defined(ARCH_X86_64)
static inline void arch_disable_irq(void) {
    asm volatile ("cli" ::: "memory");
}
static inline void arch_enable_irq(void) {
    asm volatile ("sti" ::: "memory");
}
#elif defined(ARCH_RISCV64)
static inline void arch_disable_irq(void) {
    asm volatile ("csrc sstatus, %0" : : "i"(1 << 1) : "memory");
}
static inline void arch_enable_irq(void) {
    asm volatile ("csrs sstatus, %0" : : "i"(1 << 1) : "memory");
}
#elif defined(ARCH_AARCH64)
static inline void arch_disable_irq(void) {
    asm volatile ("msr daifset, #2" ::: "memory");
}
static inline void arch_enable_irq(void) {
    asm volatile ("msr daifclr, #2" ::: "memory");
}
#elif defined(ARCH_LOONGARCH64)
static inline void arch_disable_irq(void) {
    uint64_t val;
    asm volatile ("csrrd %0, 0x0" : "=r"(val));
    val &= ~(1ULL << 2);
    asm volatile ("csrwr %0, 0x0" : : "r"(val) : "memory");
}
static inline void arch_enable_irq(void) {
    uint64_t val;
    asm volatile ("csrrd %0, 0x0" : "=r"(val));
    val |= (1ULL << 2);
    asm volatile ("csrwr %0, 0x0" : : "r"(val) : "memory");
}
#endif

/* ================================================================
 * Get stack pointer
 * ================================================================ */
#if defined(ARCH_X86_64)
static inline uint64_t arch_get_sp(void) {
    uint64_t sp;
    asm volatile ("mov %%rsp, %0" : "=r"(sp));
    return sp;
}
#elif defined(ARCH_RISCV64)
static inline uint64_t arch_get_sp(void) {
    uint64_t sp;
    asm volatile ("mv %0, sp" : "=r"(sp));
    return sp;
}
#elif defined(ARCH_AARCH64)
static inline uint64_t arch_get_sp(void) {
    uint64_t sp;
    asm volatile ("mov %0, sp" : "=r"(sp));
    return sp;
}
#elif defined(ARCH_LOONGARCH64)
static inline uint64_t arch_get_sp(void) {
    uint64_t sp;
    asm volatile ("or %0, $sp, $zero" : "=r"(sp));
    return sp;
}
#endif

/* ================================================================
 * Cache flush
 * ================================================================ */
#if defined(ARCH_X86_64)
static inline void arch_cache_flush(void) {
    asm volatile ("wbinvd" ::: "memory");
}
#elif defined(ARCH_RISCV64)
static inline void arch_cache_flush(void) {
    asm volatile ("fence.i" ::: "memory");
}
#elif defined(ARCH_AARCH64)
static inline void arch_cache_flush(void) {
    asm volatile ("ic iallu; dsb ish; isb" ::: "memory");
}
#elif defined(ARCH_LOONGARCH64)
static inline void arch_cache_flush(void) {
    asm volatile ("dbar 0; ibar 0" ::: "memory");
}
#endif

/* ================================================================
 * TLB flush
 * // MULTIARCH (v4.2.6)
 * ================================================================ */
#if defined(ARCH_X86_64)
static inline void arch_tlb_flush(uint64_t va) {
    asm volatile ("invlpg (%0)" : : "r"(va) : "memory");
}
static inline void arch_tlb_flush_all(void) {
    uint64_t tmp;
    asm volatile ("mov %%cr3, %0; mov %0, %%cr3" : "=r"(tmp) : : "memory");
}
#elif defined(ARCH_RISCV64)
static inline void arch_tlb_flush(uint64_t va) {
    asm volatile ("sfence.vma %0, zero" : : "r"(va) : "memory");
}
static inline void arch_tlb_flush_all(void) {
    asm volatile ("sfence.vma zero, zero" ::: "memory");
}
#elif defined(ARCH_AARCH64)
static inline void arch_tlb_flush(uint64_t va) {
    asm volatile ("tlbi vae1, %0; dsb ish; isb" : : "r"(va >> 12) : "memory");
}
static inline void arch_tlb_flush_all(void) {
    asm volatile ("tlbi vmalle1; dsb ish; isb" ::: "memory");
}
#elif defined(ARCH_LOONGARCH64)
static inline void arch_tlb_flush(uint64_t va) {
    (void)va;
    asm volatile ("invtlb 0x6, $zero, %0" : : "r"(va) : "memory");
}
static inline void arch_tlb_flush_all(void) {
    asm volatile ("invtlb 0x7, $zero, $zero" ::: "memory");
}
#endif

/* ================================================================
 * CPU ID
 * ================================================================ */
#if defined(ARCH_X86_64)
static inline uint32_t arch_get_cpu_id(void) {
    uint32_t id;
    asm volatile ("movl %%gs:0, %0" : "=r"(id));
    return id;
}
#elif defined(ARCH_RISCV64)
static inline uint64_t arch_get_cpu_id(void) {
    uint64_t id;
    asm volatile ("csrr %0, mhartid" : "=r"(id));
    return id;
}
#elif defined(ARCH_AARCH64)
static inline uint64_t arch_get_cpu_id(void) {
    uint64_t id;
    asm volatile ("mrs %0, mpidr_el1" : "=r"(id));
    return id & 0xFF;
}
#elif defined(ARCH_LOONGARCH64)
static inline uint64_t arch_get_cpu_id(void) {
    (void)0; /* LoongArch64 is a bootstrap-only port (LIM-007): the boot
              * stub halts before SMP bring-up, so BSP id 0 is the only
              * observable value; single-core semantics assumed. */
    return 0;
}
#endif

/* ================================================================
 * Arch-specific function declarations (implemented in arch/xxx/arch_init.c)
 * ================================================================ */

/* Called once during early boot, before kmain().
 * Sets up console, MMU, and interrupt controller. */
void arch_early_init(void);

/* Enable the MMU for the current address space. */
void arch_setup_mmu(void);

/* Create a new page table root. Returns physical address of the root. */
uint64_t arch_page_table_create(void);

/* Map a virtual address to a physical address in the given page table.
 * Returns 0 on success, negative on error. */
int arch_page_table_map(uint64_t root_phys, uint64_t vaddr, uint64_t paddr,
                        uint64_t size, uint64_t flags);

/* Unmap a virtual address range. */
void arch_page_table_unmap(uint64_t root_phys, uint64_t vaddr, uint64_t size);

/* ================================================================
 * Convenience wrappers matching the naming convention
 * ================================================================ */
#define arch_irq_enable()    arch_enable_irq()
#define arch_irq_disable()   arch_disable_irq()
#define arch_memory_barrier() arch_mfence()

#endif /* KERNEL_ARCH_H */