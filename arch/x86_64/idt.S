/*
 * idt.S - Interrupt Descriptor Table storage and loader
 *
 * The table contents are filled at runtime by kernel/irq.c irq_init()
 * (idt_set_gate), so the array MUST live in a writable section.
 *
 * FIXED (v4.6.0): RPT-§8.3 (Low) — the 4 KiB IDT used to be emitted into
 * `.text`, which the linker script places in the read-execute part of the
 * image.  Today that page is still writable (no W^X yet), so the bug was
 * latent; the moment .text is mapped read-only the very first
 * idt_set_gate() would page-fault.  The table now lives in `.bss`
 * (writable, zero-filled at boot by entry.S, and not stored in the file)
 * while its descriptor stays in `.data` so the boot-time BSS clear cannot
 * erase it.
 */
    .section .text
    .global load_idt

load_idt:
    lidt idt_desc(%rip)
    ret

    .section .bss
    .align 16
    .global idt
idt:
    .space 256 * 16

    .section .data
    .align 4
idt_desc:
    .word 256 * 16 - 1
    .quad idt

    /* Mark stack as non-executable */
    .section .note.GNU-stack,"",@progbits
