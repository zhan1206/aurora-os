/*
 * uefi_entry.c - UEFI handoff entry point (FIXED v4.5.0: P1-UEFI)
 *
 * The UEFI bootloader (boot/efi_main.c) loads kernel.elf and jumps to the
 * symbol "uefi_kernel_entry" found in the ELF symbol table.  The UEFI
 * firmware and efi_main.c use the Microsoft x64 calling convention
 * (ms_abi: rcx/rdx/r8/r9), while the rest of the kernel is SysV.  This
 * wrapper bridges the two ABIs and then hands off to kernel_main() with
 * the UEFI boot magic.
 *
 * Previously efi_main.c jumped to the ELF entry point (ehdr.e_entry =
 * `start` from linker.ld), which is 32-bit Multiboot code — executing it
 * from 64-bit UEFI long mode would immediately crash (audit finding).
 *
 * L1 (2026-11): the loader relocates the PIE image itself (randomized base,
 * segment copy, .rela.dyn), so the slide it used arrives as the third
 * ms_abi argument and is forwarded to kernel_main().
 */
#include <stdint.h>

extern void kernel_main(uint32_t magic, void *mb_info, uint64_t kaslr_slide,
                        uint64_t relocations_applied);

__attribute__((ms_abi))
void uefi_kernel_entry(uint32_t magic, void *boot_info, uint64_t kaslr_slide,
                       uint64_t relocations_applied) {
    kernel_main(magic, boot_info, kaslr_slide, relocations_applied);

    /* kernel_main must never return; hang if it does */
    for (;;) {
        asm volatile ("hlt");
    }
}
