/*
 * arch_entry.c - Common kernel entry point for non-x86_64 architectures
 *
 * This is the C entry point called from arch/<arch>/boot.S after
 * arch_early_init().
 *
 * HONEST STATUS (FIXED v4.6.0, RPT-§13.1): the riscv64, aarch64 and
 * loongarch64 ports are bootstrap skeletons.  They prove that the toolchain
 * can build a freestanding image, that the boot stub reaches C, and that the
 * early MMU/GIC/CSR programming is syntactically and structurally right.
 * They do NOT provide a runnable kernel: there is no scheduler integration,
 * no interrupt-controller driver layer, no timer subsystem, no device
 * discovery, no userspace and no syscall ABI for these architectures.  The
 * old banner printed "[INIT] Memory subsystem... / Scheduler... / booted
 * successfully" without executing a single line of it, which is exactly the
 * kind of cosmetic output this cleanup removes; kmain now reports what it
 * actually did and halts.
 *
 * For x86_64, kernel/main.c provides the native kernel_main() entry point.
 *
 * // MULTIARCH (v4.2.6)
 */
#include "include/arch.h"
#include "include/print.h"
#include "include/log.h"
#include "include/string.h"
#include "mem.h"

/* FIXED (v4.3.7): EMBED-001 — weak default for builds without an
 * embedded filesystem (the x86_64 build overrides it with the real
 * ramfs population). */
void __attribute__((weak)) embed_init(void) {
    /* No embedded filesystem */
}

/*
 * kmain — Common kernel entry for non-x86_64 architectures.
 *
 * @arg0: Architecture-specific argument (hartid on RISC-V, DTB on AArch64,
 *        firmware argument on LoongArch)
 * @arg1: Architecture-specific argument (usually 0 or DTB pointer)
 */
/* FIXED (v4.3.7): BUG-07 — Guard kmain with #ifndef __x86_64__ to prevent
 * conflict with kernel_main() in main.c on x86_64 builds. */
#ifndef __x86_64__
void kmain(uint64_t arg0, uint64_t arg1)
{
    (void)arg1;

    /*
     * FIXED (v4.6.0): RPT-§13.1 — arch_early_init() must NOT be called
     * here.  Every boot.S already calls it before branching to kmain()
     * (riscv64/boot.S, aarch64/boot.S, loongarch64/boot.S), and the
     * aarch64 implementation clears and rebuilds the live page tables:
     * calling it a second time from C wiped the tables the CPU was
     * currently executing on.
     */

    printk("\n");
    printk("========================================\n");
    printk("  AuroraOS - bootstrap skeleton\n");
    printk("========================================\n");

#if defined(ARCH_RISCV64)
    printk("  Architecture: RISC-V 64-bit (rv64gc)\n");
    printk("  Hart ID:      %d\n", (int)arg0);
    printk("  Early init:   SBI console, Sv39 identity map (1 GiB)\n");
#elif defined(ARCH_AARCH64)
    printk("  Architecture: AArch64 (ARMv8)\n");
    printk("  DTB:          0x%x\n", (unsigned int)arg0);
    printk("  Early init:   TTBR0 4 KiB granule, MMU on, GICv2 CPU iface\n");
#elif defined(ARCH_LOONGARCH64)
    printk("  Architecture: LoongArch 64-bit (LA64)\n");
    printk("  Firmware arg: 0x%x\n", (unsigned int)arg0);
    printk("  Early init:   direct-address mode, TLB invalidated (no paging)\n");
#endif

    printk("========================================\n");
    printk("  C entry point reached.  This port is NOT a runnable\n");
    printk("  kernel yet: no scheduler, no timer, no drivers, no\n");
    printk("  userspace.  It halts here by design.\n");
    printk("  Use the x86_64 build for a working system.\n");
    printk("========================================\n");

    /* Halt / idle loop */
    while (1) {
        arch_halt();
    }
}
#endif /* !__x86_64__ */
