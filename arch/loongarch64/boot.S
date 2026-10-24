/*
 * arch/loongarch64/boot.S - LoongArch 64-bit boot entry point
 *
 * LoongArch is a RISC-like 64-bit architecture developed by Loongson.
 * Uses the LA64 instruction set.
 *
 * On entry:
 *   a0 = firmware argument (usually ACPI/DTB pointer)
 *   a1 = boot argument (usually 0)
 *
 * Bootstrap-only port (see kernel/arch_entry.c for the honest status).
 */
    .section .text.boot
    .global _start
    .type _start, @function

_start:
    /*
     * Disable interrupts *without* destroying CRMD.
     *
     * FIXED (v4.6.0): RPT-§13.1 — the old code was `csrwr zero, 0x0`,
     * which writes an all-zero word into CRMD: it clears PLV, IE, DA, PG,
     * DATF and DATM.  Clearing DA on a CPU that is running in direct
     * address mode leaves translation in an architecturally undefined
     * state and the next instruction fetch is already fatal — the port
     * could never execute its second instruction.  Clear only IE
     * (bit 2) with csrxchg and an explicit mask; DA/PG/PLV are preserved.
     */
    li.w $t0, 0x4               /* CRMD.IE */
    csrxchg $zero, $t0, 0x0

    /* Set up stack pointer */
    la.abs $sp, _stack_top

    /* Clear BSS */
    la.abs $t0, _bss_start
    la.abs $t1, _bss_end
1:  bgeu $t0, $t1, 2f
    st.d $zero, $t0, 0
    addi.d $t0, $t0, 8
    b 1b
2:

    /*
     * Make sure direct address translation is on (DA=1, PG=0) and keep
     * interrupts disabled: CRMD is read first, so no bit other than the
     * ones named here is ever cleared.
     * FIXED (v4.6.0): RPT-§13.1 — replaced the read-modify-write with an
     * explicit mask through csrxchg so a future edit cannot zero the
     * register by accident.
     */
    li.w $t0, 0x6               /* CRMD.DA | CRMD.IE */
    li.w $t1, 0x2               /* DA */
    csrxchg $t1, $t0, 0x0       /* CRMD = (CRMD & ~0x6) | 0x2 */

    /* Call arch_early_init() for CSR setup and TLB invalidation */
    /* MULTIARCH (v4.2.6) */
    bl arch_early_init

    /* Jump to kmain */
    /* a0 = firmware argument, a1 = boot argument */
    bl kmain

    /* If kmain returns, halt */
halt:
    idle 0
    b halt

    .section .note.GNU-stack,"",@progbits
