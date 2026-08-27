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
 */
void load_gdt(void);

#endif /* GDT_H */
