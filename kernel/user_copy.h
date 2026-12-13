/*
 * user_copy.h - Exception-table protected user copy primitives
 *
 * FIXED (v4.11.0): P2-15 — the validate-then-copy pattern in userspace.h
 * could still race a concurrent munmap(): the page was present when
 * user_page_present() looked at it and gone when the copy instruction
 * executed, producing a KERNEL-mode not-present #PF and a panic (one racing
 * syscall took the machine down).  The copy primitives now live in
 * arch/x86_64/user_copy.S next to an exception table.  If the faulting RIP
 * is one of their memory accesses, the #PF entry (arch/x86_64/pf_handler.S)
 * asks user_copy_fault_fixup() for a fixup address, resumes at it and the
 * primitive returns -EFAULT instead of entering pf_handler_c()/pit.
 *
 * Layering contract (kept from userspace.h):
 *   - the public copy_from_user()/copy_to_user()/strncpy_from_user()
 *     wrappers in kernel/include/userspace.h perform the cheap canonical
 *     range + user-page validation first;
 *   - the ucopy_* entry points below validate the canonical user range and
 *     then run the protected primitive under STAC/CLAC;
 *   - they return 0 / a length on success and -1 (EFAULT) on a bad pointer
 *     or a mapping that vanished mid-copy.
 */
#ifndef KERNEL_USER_COPY_H
#define KERNEL_USER_COPY_H

#include <stdint.h>
#include <stddef.h>

/*
 * user_copy_fault_fixup - look up a #PF faulting RIP in the user-copy
 * exception table.
 *
 * @fault_rip:      RIP saved by the #PF entry stub.
 * @fixup_rip_out:  receives the resume address when 1 is returned.
 *
 * Returns 1 on a match (fixup_rip_out written), 0 if @fault_rip is not a
 * protected user-copy access.  Safe to call from the #PF gate with
 * interrupts disabled: it only scans a read-only, 8-byte-aligned table and
 * performs no allocation, locking or user access.
 *
 * The table stores 32-bit offsets relative to __ucopy_base because the
 * kernel is PIE + KASLR; the run-time base is added here.
 */
int user_copy_fault_fixup(uint64_t fault_rip, uint64_t *fixup_rip_out);

/*
 * Protected copies (the actual primitives are in arch/x86_64/user_copy.S).
 * @dst/@src follow the historical userspace.h direction:
 *   ucopy_from_user: dst = kernel, src = user
 *   ucopy_to_user:   dst = user,   src = kernel
 * Return 0 on success, -1 if the range is not canonical user space or the
 * copy faulted (mapping removed concurrently / not mapped).
 */
int ucopy_from_user(void *dst, const void *src, size_t n);
int ucopy_to_user(void *dst, const void *src, size_t n);

/*
 * ustrncpy_from_user - protected NUL-terminated string copy from user space.
 *
 * @dst: kernel buffer, @src: user string, @n: destination capacity including
 * the NUL (same convention as the old strncpy_from_user()).
 *
 * Returns the number of bytes written INCLUDING the NUL (the historical
 * userspace.h contract; at most @n), or -1 (EFAULT).  The string is always
 * NUL-terminated on success.
 */
long ustrncpy_from_user(char *dst, const char *src, size_t n);

/*
 * user_copy_fixup_selftest - boot-time regression test for the exception
 * table (registered through the weak hook table in kernel/selftest.c).
 * Injects a not-present fault through the copy primitives and verifies that
 * the #PF fixup turns it into -EFAULT instead of a kernel panic.  Returns 0
 * on success (selftest_check() records the single PASS/FAIL line).
 */
int user_copy_fixup_selftest(void);

#endif /* KERNEL_USER_COPY_H */
