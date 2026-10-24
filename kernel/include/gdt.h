#ifndef GDT_H
#define GDT_H

/*
 * gdt.h - Full GDT (with user segments + TSS) loader
 *
 * The boot GDT installed by entry.S only has null / kernel-code /
 * kernel-data entries.  User mode (iretq to ring 3) and the IST
 * stacks require the full GDT from arch/x86_64/gdt.S plus the TSS.
 * load_gdt() installs the full GDT, reloads the segment registers,
 * and calls tss_init() (IST stacks + LTR).
 *
 * Ring-3 selectors (FIXED v4.5.1 P0-SYSRET-SWAP): user DATA is 0x1B
 * (GDT entry 3) and user CODE is 0x23 (GDT entry 4), so SYSRET with
 * STAR[63:48]=0x10 loads CS=0x23 and SS=0x1B correctly.
 *
 * FIXED (v4.6.0): RPT-§8.3 (Low) — the selector values below are the
 * single source of truth for the layout in arch/x86_64/gdt.S; kernel/gdt.c
 * statically checks the ordering assumptions (user data below user code)
 * so a future GDT edit cannot silently reintroduce the SYSRET swap.
 */
#define GDT_KERNEL_CS   0x08    /* entry 1, DPL=0, 64-bit code */
#define GDT_KERNEL_DS   0x10    /* entry 2, DPL=0, data        */
#define GDT_USER_DS     0x1B    /* entry 3 (0x18|RPL3), data   */
#define GDT_USER_CS     0x23    /* entry 4 (0x20|RPL3), code   */
#define GDT_TSS         0x28    /* entries 5+6, 16-byte system */

void load_gdt(void);

#endif /* GDT_H */
