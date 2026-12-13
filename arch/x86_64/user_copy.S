/*
 * user_copy.S - Exception-table protected user copy primitives
 *
 * FIXED (v4.11.0): P2-15 — userspace.h validated a user range page by page
 * and then memcpy()d each chunk; a concurrent munmap() of the page being
 * copied made the kernel access an unmapped page, which is a KERNEL-mode
 * not-present #PF.  pf_handler_c() treats that as a kernel bug and panics,
 * so one racing syscall could take the whole machine down (the same failure
 * class as P0-3/P0-4).  These primitives are the Linux-style exception table
 * answer: every instruction that can fault on a user address has a fixup
 * address recorded in __ex_table; the #PF entry rewrites RIP to the fixup
 * and the primitive returns -1 (EFAULT) instead of panicking.
 *
 * The kernel is PIE + KASLR (linker.ld: ET_DYN, entry.S applies .rela.dyn and
 * records the random slide), so table entries MUST NOT contain absolute
 * addresses: they are 32-bit offsets relative to __ucopy_base (same .text
 * input section, so the assembler resolves them to constants) and
 * kernel/user_copy.c rebases them at run time.
 *
 * SMAP: the C callers wrap the call in stac()/clac() (userspace.h did the
 * same around its memcpy), so AC is set for the user access and cleared
 * again by the caller even when a fixup fired.
 *
 * Layout contract (checked by user_copy_fixup_selftest):
 *   __ucopy_base        first byte of this file's .text block
 *   __ucopy_end         first byte after it (fixups must land inside)
 *   __ex_table_start    array of { int32 fault_off; int32 fixup_off; }
 *   __ex_table_end      one past the last entry
 *
 * Calling convention (SysV x86-64): rdi = dst, rsi = src, rdx = n.
 *   __ucopy_from_user_asm    int  (0 on success, -1 EFAULT)
 *   __ucopy_to_user_asm      int  (0 on success, -1 EFAULT)
 *   __ustrncpy_from_user_asm long (bytes before the NUL, -1 EFAULT)
 *
 * ARCHITECTURAL note on rep movsb: if the #PF is taken in the middle of a
 * repeated string move, RIP points at the rep instruction itself (the
 * instruction is restartable), so one table entry covers the whole copy.
 * Partially copied bytes before the fault are allowed: the C callers return
 * -EFAULT for the whole operation, exactly like the old page-by-page code
 * that failed the current chunk.
 */

    .text

/*
 * All faulting instructions and their __ex_table entries are relative to
 * this label, so it MUST stay in the same .text input section and before
 * every primitive below.
 */
    .balign 16
    .global __ucopy_base
__ucopy_base:

/* ------------------------------------------------------------------
 * int __ucopy_from_user_asm(void *dst, const void *src, size_t n)
 *   rdi = kernel dst, rsi = user src, rdx = length
 * ------------------------------------------------------------------ */
    .balign 16
    .global __ucopy_from_user_asm
    .type __ucopy_from_user_asm, @function
__ucopy_from_user_asm:
    testq %rdx, %rdx
    jz .Luc_fu_zero
    movq %rdx, %rcx
.Lfault_uc_fu:
    rep movsb
    xorl %eax, %eax
    ret
.Luc_fu_zero:
    xorl %eax, %eax
    ret
    .size __ucopy_from_user_asm, .-__ucopy_from_user_asm

/* ------------------------------------------------------------------
 * int __ucopy_to_user_asm(void *dst, const void *src, size_t n)
 *   rdi = user dst, rsi = kernel src, rdx = length
 * ------------------------------------------------------------------ */
    .balign 16
    .global __ucopy_to_user_asm
    .type __ucopy_to_user_asm, @function
__ucopy_to_user_asm:
    testq %rdx, %rdx
    jz .Luc_tu_zero
    movq %rdx, %rcx
.Lfault_uc_tu:
    rep movsb
    xorl %eax, %eax
    ret
.Luc_tu_zero:
    xorl %eax, %eax
    ret
    .size __ucopy_to_user_asm, .-__ucopy_to_user_asm

/* ------------------------------------------------------------------
 * long __ustrncpy_from_user_asm(char *dst, const char *src, size_t n)
 *
 * Copies at most n-1 bytes of a NUL-terminated user string into the kernel
 * buffer and always NUL-terminates it, matching the historical
 * strncpy_from_user() semantics in userspace.h ("n" includes the NUL).
 * Returns the number of bytes copied BEFORE the NUL (the C wrapper adds the
 * NUL to preserve the old "length including NUL" return contract), or -1 on
 * a fault.  At most n-1 loads are emitted, so the old truncation behaviour
 * (no read of src[n-1]) is preserved exactly.
 * ------------------------------------------------------------------ */
    .balign 16
    .global __ustrncpy_from_user_asm
    .type __ustrncpy_from_user_asm, @function
__ustrncpy_from_user_asm:
    xorl %eax, %eax                 /* copied count */
    testq %rdx, %rdx
    jz .Luc_str_invalid             /* n == 0: caller error -> EFAULT */
    decq %rdx                       /* max chars = n - 1 */
    testq %rdx, %rdx
    jz .Luc_str_truncate            /* n == 1: only the NUL fits */
.Luc_str_loop:
    cmpq %rdx, %rax
    jae .Luc_str_truncate
.Lfault_uc_str:
    movzbl (%rsi,%rax), %r8d        /* the only potentially-faulting access */
    movb %r8b, (%rdi,%rax)          /* kernel destination, cannot fault */
    testb %r8b, %r8b
    jz .Luc_str_done
    incq %rax
    jmp .Luc_str_loop
.Luc_str_done:
    movb $0, (%rdi,%rax)
    ret
.Luc_str_truncate:
    movb $0, (%rdi,%rax)
    ret
.Luc_str_invalid:
    /* 64-bit write: __ustrncpy_from_user_asm returns "long", and a 32-bit
     * "movl $-1,%eax" would zero-extend to 0x00000000FFFFFFFF (+4294967295),
     * which the C wrapper's "copied < 0" test does NOT see as -EFAULT. */
    movq $-1, %rax
    ret
    .size __ustrncpy_from_user_asm, .-__ustrncpy_from_user_asm

/* ------------------------------------------------------------------
 * Shared fixup target for every table entry above.
 *
 * The #PF entry wrapper (arch/x86_64/pf_handler.S) rewrites the saved RIP to
 * the fixup address recorded for the faulting instruction and sets the saved
 * RAX to -1, then iretq's here.  RSP at that point is the fault-time RSP,
 * i.e. it still holds the return address pushed by the C caller's call, so a
 * plain "ret" continues in the C wrapper with RAX = -1 (EFAULT).
 *
 * The -1 is written 64-bit on purpose: the string primitive returns "long",
 * so the 32-bit form would zero-extend to +4294967295 instead of -1 (the
 * int-returning byte/block copies tolerate it, the long-returning string
 * copy does not).
 * ------------------------------------------------------------------ */
    .balign 16
.Luc_copy_efault:
    movq $-1, %rax
    ret

    .global __ucopy_end
__ucopy_end:

/* ------------------------------------------------------------------
 * Exception table.  "a" = SHF_ALLOC, PROGBITS (read-only, never executed);
 * 8-byte aligned entries of two 32-bit offsets relative to __ucopy_base.
 * ------------------------------------------------------------------ */
    .section __ex_table, "a", @progbits
    .balign 8
    .global __ex_table_start
__ex_table_start:
    .long .Lfault_uc_fu  - __ucopy_base
    .long .Luc_copy_efault - __ucopy_base
    .long .Lfault_uc_tu  - __ucopy_base
    .long .Luc_copy_efault - __ucopy_base
    .long .Lfault_uc_str - __ucopy_base
    .long .Luc_copy_efault - __ucopy_base
    .global __ex_table_end
__ex_table_end:
    .balign 8

/* Mark stack as non-executable */
    .section .note.GNU-stack, "", @progbits
