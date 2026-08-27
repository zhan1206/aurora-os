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
 */
#include <stdint.h>

extern void kernel_main(uint32_t magic, void *mb_info);

__attribute__((ms_abi))
void uefi_kernel_entry(uint32_t magic, void *boot_info) {
    kernel_main(magic, boot_info);

    /* kernel_main must never return; hang if it does */
    for (;;) {
        asm volatile ("hlt");
    }
}
