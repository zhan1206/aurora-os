/*
 * gdt.c - GDT/TSS layout invariants (compile-time checks only)
 *
 * FIXED (v4.6.0): RPT-§8.3 (Low) — this file used to be empty.  The GDT
 * itself is built in arch/x86_64/gdt.S (descriptors) and tss.S (TSS body)
 * because it is consumed by lgdt/ltr before C is usable, but the selector
 * numbering is a cross-file contract shared with SYSRET (arch/x86_64/
 * syscall.S), the iretq user-entry path (arch/x86_64/enter_user.S), the
 * per-CPU GDT copies (kernel/smp.c) and the IDT selectors (kernel/irq.c).
 * The checks below make a layout regression fail at compile time instead
 * of as a #GP at the first return to ring 3.
 *
 * Layout invariants (arch/x86_64/gdt.S):
 *   entry 1 = 0x08 kernel code
 *   entry 2 = 0x10 kernel data
 *   entry 3 = 0x18 user DATA  -> selector 0x1B (SYSRET SS, iretq SS)
 *   entry 4 = 0x20 user CODE  -> selector 0x23 (SYSRET CS, iretq CS)
 *   entries 5/6 = TSS (16-byte descriptor) -> selector 0x28
 */
#include "include/gdt.h"

_Static_assert(GDT_KERNEL_CS == 0x08, "kernel code selector must be entry 1");
_Static_assert(GDT_KERNEL_DS == 0x10, "kernel data selector must be entry 2");

/* SYSRET loads SS = STAR[63:48] + 8 and CS = STAR[63:48] + 16, both | 3.
 * With STAR[63:48] = 0x10 the RPL-0 bases are 0x18 (SS) and 0x20 (CS), so
 * user DATA must sit 8 bytes BELOW user CODE in the GDT. */
_Static_assert(GDT_USER_DS == (0x18 | 3), "user data selector must be 0x1B");
_Static_assert(GDT_USER_CS == (0x20 | 3), "user code selector must be 0x23");
_Static_assert(GDT_USER_CS == GDT_USER_DS + 8,
               "SYSRET contract: user code entry must follow user data entry");

_Static_assert(GDT_TSS == 0x28, "TSS selector must be 5*8 for ltr in tss_init()");
_Static_assert(GDT_TSS + 8 == 0x30, "TSS descriptor occupies two 8-byte slots");
