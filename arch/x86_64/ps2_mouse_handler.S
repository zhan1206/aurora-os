/*
 * ps2_mouse_handler.S - IRQ12 (PS/2 auxiliary mouse) entry/exit wrapper
 *
 * S1 (1.0 backlog): companion stub for kernel/ps2_mouse.c.  Follows the
 * IRQ1 keyboard stub's discipline exactly (see keyboard_handler.S): save all
 * 15 GPRs, call the C handler, send the EOIs BEFORE restoring the registers
 * (restoring first and then writing %al clobbers the interrupted context's
 * %rax — the v4.5.0 P0-IRQ-RAX defect class), then iretq.
 *
 * IRQ12 is delivered by the I/O APIC after ACPI setup (LAPIC EOI) or by the
 * slave 8259 on the PIC fallback path (slave EOI, then master cascade EOI).
 * Both are issued; the PIC write is a harmless no-op while the PIC is
 * masked, and the LAPIC write is skipped when no LAPIC was mapped.
 */
    .text
    .global irq12_handler
    .type irq12_handler,@function

    .extern ps2_mouse_c_handler
    .extern g_lapic_vbase

irq12_handler:
    /* FIXED (v4.13.0): AUDIT-P1-2 — kernel entries must clear DF: a
     * user task that ran `std` would otherwise make every kernel string
     * primitive (rep movsb/movsq, memcpy) run backwards on this path. */
    cld
    push %rax
    push %rbx
    push %rcx
    push %rdx
    push %rsi
    push %rdi
    push %rbp
    push %r8
    push %r9
    push %r10
    push %r11
    push %r12
    push %r13
    push %r14
    push %r15

    /* Call the C handler (decodes one PS/2 packet byte). */
    mov %rsp, %rdi
    call ps2_mouse_c_handler

    /* LAPIC EOI (IOAPIC delivery path). */
    mov g_lapic_vbase(%rip), %rax
    test %rax, %rax
    je 1f
    movl $0, 0xB0(%rax)      /* LAPIC EOI register */
1:
    /* 8259 EOI (PIC fallback path): IRQ12 is on the slave, which is
     * cascaded through master IRQ2, so the slave is acknowledged first. */
    mov $0x20, %al
    outb %al, $0xA0
    outb %al, $0x20

    /* Restore registers (true interrupted-context values). */
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %r11
    pop %r10
    pop %r9
    pop %r8
    pop %rbp
    pop %rdi
    pop %rsi
    pop %rdx
    pop %rcx
    pop %rbx
    pop %rax

    iretq

    /* Mark stack as non-executable */
    .section .note.GNU-stack,"",@progbits
