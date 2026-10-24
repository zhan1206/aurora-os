/*
 * panic.h - Kernel panic interface and fault-context capture (audit V-07)
 *
 * FIXED (v4.5.3): V-07 — the panic dumper used to sample the panic
 * handler's own registers and walk an RBP chain as if the kernel were
 * built with frame pointers.  It is not (the Makefile builds with -O2,
 * which implies -fomit-frame-pointer), so RBP is an ordinary register:
 * the very first "frame" dereference could fault, taking the dumper down
 * before it printed the general-purpose registers.  Reported symptom:
 * only CR2/CR3 were printed, followed by a secondary page fault with a
 * stale CR2.
 *
 * The architecture-specific exception entry paths now freeze the complete
 * fault context into a struct panic_frame and register it here before any
 * output happens.  panic() prints that frame through the lock-free serial
 * trace path, then falls back to a panic-entry snapshot for panics that
 * are not CPU faults (asserts, lock panics, ...).  All values are plain
 * data: the dumper never dereferences a captured pointer.
 */
#ifndef PANIC_H
#define PANIC_H

#include <stdint.h>

/*
 * struct panic_frame: complete CPU context frozen at the moment a CPU
 * exception was taken.  Filled by the exception entry paths (see
 * kernel/exception.c and arch/x86_64/pf_handler.S).
 *
 * SS is 0 when the exception was taken in kernel mode (the CPU does not
 * push SS/RSP for a same-privilege exception, so the entry path computes
 * RSP from the position of the pushed RFLAGS word).
 */
struct panic_frame {
    /* Fault identification */
    uint64_t vector;        /* exception vector, 0..31 */
    uint64_t error_code;    /* CPU error code, 0 if the vector pushes none */
    uint64_t rip;           /* faulting instruction pointer */
    uint64_t cs;            /* code segment at the fault (RPL = privilege) */
    uint64_t rflags;        /* RFLAGS at the fault */
    uint64_t rsp;           /* stack pointer at the fault */
    uint64_t ss;            /* stack segment at the fault (0 = kernel mode) */
    uint64_t cr2;           /* CR2 sampled on entry; FRESH ONLY FOR #PF */
    uint64_t cr3;           /* CR3 sampled on entry */

    /* Full general-purpose register set at the fault */
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
};

/*
 * panic_set_frame: publish the fault frame a subsequent panic() should
 * dump.  The structure is copied; the caller's memory may disappear.
 * Safe from any exception context: no locks, no allocation, no output.
 */
void panic_set_frame(const struct panic_frame *frame);

/*
 * panic_clear_frame: drop a previously published frame when the fault
 * turned out to be recoverable (e.g. a COW page fault that was resolved).
 */
void panic_clear_frame(void);

/*
 * pf_register_panic_frame: helper called by arch/x86_64/pf_handler.S
 * before pf_handler_c().  Interprets the raw register save area pushed by
 * the #PF entry stub, fills a struct panic_frame and publishes it.
 *
 * @raw_rsp: pointer to the saved r11 slot (see pf_handler.S layout)
 * @rbx/@r12..@r15: callee-saved registers at the fault (the stub does not
 *                  spill them; they are passed in registers instead)
 */
void pf_register_panic_frame(uint64_t raw_rsp, uint64_t rbx, uint64_t r12,
                             uint64_t r13, uint64_t r14, uint64_t r15);

/*
 * panic: print the fault context through the lock-free serial trace path,
 * then take over the screen and halt/reboot.  Never returns.
 *
 * FIXED (v4.6.0): RPT-§15.3 — the default action is HALT, matching the
 * on-screen text ("System halted...").  Automatic reboot is opt-in via
 * the kernel command line option `panic=reboot`; even then the reboot
 * loop breaker halts after PANIC_MAX_REBOOTS consecutive panics without
 * an intervening successful boot (panic_reset_boot_count()).
 */
__attribute__((noreturn)) void panic(const char *fmt, ...);

/* Number of consecutive panics recorded in the persistent (CMOS NVRAM)
 * counter.  Valid after any panic() has run; 0 on a clean boot. */
int panic_get_boot_count(void);

/* Clear the persistent panic counter after a fully successful boot, so a
 * crash loop has to re-accumulate PANIC_MAX_REBOOTS panics in a row. */
void panic_reset_boot_count(void);

#endif /* PANIC_H */
