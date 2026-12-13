/*
 * seccomp.c - System call filtering implementation
 *
 * Provides a syscall filter for per-task access control.  Supports
 * two modes:
 *   1. Bitmap mode: 256-bit bitmap for fast syscall number filtering.
 *   2. BPF mode: Classic BPF program with argument-level filtering.
 *
 * FIXED (v4.0.6):
 *   - Added seccomp_lock spinlock to prevent UAF race between
 *     seccomp_set_filter() and seccomp_check() on SMP systems.
 *
 * FIXED (v4.1.9):
 *   - Added BPF interpreter (seccomp_run_bpf) for argument-level
 *     syscall filtering.  Previously only bitmap-based syscall number
 *     filtering was supported, which could not restrict specific
 *     argument values (e.g., only allow SYS_write to fd=1).  (H-29)
 *   - Modified seccomp_check() to accept syscall arguments for BPF
 *     validation.  Backward compatible: args may be NULL for bitmap-only.
 *
 * FIXED (v4.5.0): P1 — The userspace entry point (SYS_PRCTL /
 * PR_SET_SECCOMP) now calls seccomp_set_filter_prctl() from seccomp.h.
 * Previously syscall.c called a stale 1-arg seccomp_set_filter() that
 * no longer existed (the 2-arg per-task API replaced it), and the unit
 * would not compile or link.  Note: the prctl inline currently accepts
 * all filters (single-user OS policy); the engine below is live and
 * used by seccomp_check() for any task that has a filter installed.
 */

#include "seccomp.h"
#include "sched.h"
#include "smp.h"
#include "mem.h"
#include "include/log.h"
#include "include/errno.h"
#include "include/userspace.h"   /* FIXED (v4.5.0): BUILD — user_addr_range_ok/copy_from_user */
#include "include/user_access.h"
#include <stdint.h>
#include <string.h>

/*
 * FIXED (v4.11.0): P2-20 — exact-size filter allocation / duplication.
 * See the layout note in seccomp.h: a filter is ONE kmalloc block sized for
 * the program it actually carries, so small filters cost a few dozen bytes
 * instead of 32 KiB and the install path no longer copies the struct twice.
 */
struct seccomp_filter *seccomp_alloc_filter(uint16_t bpf_len) {
    if (bpf_len > SECCOMP_MAX_BPF_LEN) return NULL;
    size_t bytes = sizeof(struct seccomp_filter) +
                   (size_t)bpf_len * sizeof(struct sock_filter);
    struct seccomp_filter *f = (struct seccomp_filter *)kmalloc(bytes);
    if (!f) return NULL;
    memset(f, 0, bytes);
    /* BPF is the authority in BPF mode: allow everything at bitmap level. */
    for (int i = 0; i < SECCOMP_BITMAP_WORDS; i++) f->syscall_mask[i] = ~0ULL;
    f->bpf_len = bpf_len;
    return f;
}

struct seccomp_filter *seccomp_dup(const struct seccomp_filter *src) {
    if (!src) return NULL;
    struct seccomp_filter *f = seccomp_alloc_filter(src->bpf_len);
    if (!f) return NULL;
    for (int i = 0; i < SECCOMP_BITMAP_WORDS; i++) {
        f->syscall_mask[i] = src->syscall_mask[i];
    }
    if (src->bpf_len > 0) {
        memcpy(f->bpf_prog, src->bpf_prog,
               (size_t)src->bpf_len * sizeof(struct sock_filter));
    }
    f->bpf_len = src->bpf_len;
    return f;
}

/*
 * FIXED (v4.5.0): SEC-SECCOMP — seccomp_set_filter_prctl
 *
 * Real PR_SET_SECCOMP implementation.  Copies the userspace sock_fprog,
 * validates its length, installs a bitmap+BPF filter into current via
 * the one-way-door seccomp_set_filter().  With a filter installed,
 * seccomp_check() (called from handle_syscall with the real arguments)
 * is the live gatekeeper.
 *
 * FIXED (v4.11.0): P2-20 — one exact-size allocation, copied directly from
 * userspace into the filter body; seccomp_set_filter() takes ownership.
 */
int seccomp_set_filter_prctl(struct sock_fprog *uprog) {
    if (!uprog) { current->t_errno = EFAULT; return -1; }

    struct sock_fprog prog;
    if (copy_from_user(&prog, uprog, sizeof(prog)) != 0) {
        current->t_errno = EFAULT; return -1;
    }

    /* FIXED (v4.6.0): RPT-§9.3 — a zero-length program used to return
     * success WITHOUT installing any filter, so the caller believed it
     * had entered a sandbox while nothing was armed.  Reject it instead
     * (fail closed, like Linux's EINVAL for len==0). */
    if (prog.len == 0) { current->t_errno = EINVAL; return -1; }
    if (prog.len > SECCOMP_MAX_BPF_LEN) { current->t_errno = E2BIG; return -1; }

    size_t prog_bytes = (size_t)prog.len * sizeof(struct sock_filter);
    if (!user_addr_range_ok(prog.filter, prog_bytes)) {
        current->t_errno = EFAULT; return -1;
    }

    struct seccomp_filter *f = seccomp_alloc_filter(prog.len);
    if (!f) { current->t_errno = ENOMEM; return -1; }

    if (copy_from_user(f->bpf_prog, prog.filter, prog_bytes) != 0) {
        kfree(f);
        current->t_errno = EFAULT;
        return -1;
    }

    if (seccomp_set_filter(current, f) != 0) {
        /* Ownership was not transferred on rejection. */
        kfree(f);
        current->t_errno = EPERM;
        return -1;
    }

    log_printf(LOG_LEVEL_INFO, "seccomp: pid=%d installed %u-instruction BPF filter\n",
               current->pid, prog.len);
    return 0;
}

/* ================================================================
 * seccomp_set_filter
 *
 * Atomically installs or removes a seccomp filter for the given
 * task. Uses seccomp_lock to prevent races with seccomp_check().
 * ================================================================ */

int seccomp_set_filter(struct task_struct *task, struct seccomp_filter *filter) {
    if (!task) return -1;

    spin_lock((spinlock_t*)&task->seccomp_lock);

    /*
     * FIXED (v4.1.4): Reject NULL filter removal once a filter is
     * installed.  seccomp is a one-way door: once a process installs
     * a filter, it can only be replaced with a more restrictive one
     * (or the same), never removed.  Passing NULL to remove the filter
     * would completely bypass the security model.  (BUG 3.8)
     */
    if (!filter) {
        /* If a filter is already installed, reject the removal */
        if (task->seccomp) {
            spin_unlock((spinlock_t*)&task->seccomp_lock);
            log_printf(LOG_LEVEL_WARN, "seccomp: pid=%d attempted to remove filter\n",
                       task->pid);
            return -1;
        }
        /* No filter installed, nothing to remove — OK */
        spin_unlock((spinlock_t*)&task->seccomp_lock);
        return 0;
    }

    /*
     * FIXED (v4.2.5): BUG-SECCOMP-REPLACE — Reject filter replacement
     * once a filter is already installed.  seccomp is a one-way door:
     * after the first filter is installed, it cannot be replaced with
     * a more permissive one.  This prevents an attacker from replacing
     * a strict filter with a weaker one.
     */
    if (task->seccomp) {
        spin_unlock((spinlock_t*)&task->seccomp_lock);
        log_printf(LOG_LEVEL_WARN, "seccomp: pid=%d attempted to replace filter\n",
                   task->pid);
        return -EACCES;
    }

    /*
     * FIXED (v4.11.0): P2-20 — install the caller's exact-size allocation
     * directly.  It is already kernel memory (seccomp_set_filter_prctl()
     * copied the program from userspace into it) and its size was validated
     * by seccomp_alloc_filter(); deep-copying the whole struct here was a
     * second 32 KiB-scale allocation per install.  Ownership transfers to
     * the task on success; on any rejection the caller still owns it.
     */
    if (filter->bpf_len > SECCOMP_MAX_BPF_LEN) {
        spin_unlock((spinlock_t*)&task->seccomp_lock);
        log_printf(LOG_LEVEL_ERR, "seccomp: pid=%d BPF program too long (%u > %u)\n",
                   task->pid, filter->bpf_len, SECCOMP_MAX_BPF_LEN);
        return -1;
    }

    struct seccomp_filter *old = task->seccomp;
    task->seccomp = filter;
    spin_unlock((spinlock_t*)&task->seccomp_lock);

    /* Cannot happen today (replacement is rejected above); kept as a
     * defensive release in case the one-way-door rule ever relaxes. */
    if (old) kfree(old);

    log_printf(LOG_LEVEL_INFO, "seccomp: filter installed for pid=%d (bpf_len=%u)\n",
               task->pid, filter->bpf_len);

    return 0;
}

/* ================================================================
 * seccomp_run_bpf - Classic BPF interpreter
 *
 * Executes a BPF program against the given seccomp_data.  The BPF
 * virtual machine has two 32-bit registers (A and X) and a simple
 * instruction set supporting loads, arithmetic, jumps, and returns.
 *
 * The BPF program reads from seccomp_data via BPF_ABS offsets.
 *
 * Return value: 0 = allow, -1 = deny.  FIXED (v4.6.0): RPT-§9.3 —
 * the old comments claimed every rejection performed SECCOMP_RET_KILL
 * (process termination) while the syscall layer in fact returned
 * -EPERM.  The engine now documents its real policy: a rejected
 * syscall fails with EPERM (SECCOMP_RET_ERRNO-like, fail-closed); no
 * signal is raised and the task keeps running.  See handle_syscall().
 * ================================================================ */

int seccomp_run_bpf(const struct sock_filter *prog, uint16_t len,
                     const struct seccomp_data *data) {
    if (!prog || len == 0) return 0;  /* empty program = allow */
    if (!data) return -1;              /* no data = deny */

    uint32_t A = 0;  /* accumulator */
    uint32_t X = 0;  /* index register */
    uint32_t pc = 0; /* program counter */

    /*
     * FIXED (v4.2.3): BPF instruction execution limit to prevent
     * infinite loops.  Classic BPF supports backward jumps (JMP with
     * negative offset), which could create infinite loops.  Linux
     * kernel uses BPF_MAXINSNS=4096.  We limit to 4096 instructions
     * per evaluation; exceeding this denies the syscall (fail closed).
     */
    #define BPF_MAX_EXEC_INSNS 4096
    uint32_t insn_count = 0;

    /*
     * FIXED (v4.2.3): BPF scratch memory (M[0..15]).
     * Classic BPF programs use scratch memory for temporary storage
     * via LDX/ST/STX instructions.  Previously, LDX|BPF_MEM returned
     * X=0 and ST/STX were silently ignored, effectively bypassing
     * any filter that uses scratch memory.  (BUG-SEC-01)
     */
    #define BPF_SCRATCH_SIZE 16
    uint32_t scratch[BPF_SCRATCH_SIZE];
    memset(scratch, 0, sizeof(scratch));

    while (pc < len) {
        /*
         * FIXED (v4.5.0): P0-16 — Enforce the BPF execution limit that
         * v4.2.3 documented but never implemented.  insn_count was
         * declared but never incremented, so a program with a backward
         * jump (e.g. BPF_JA 0 self-loop) made this interpreter loop
         * forever, hanging whichever syscall ran the filter on that
         * task (kernel livelock / DoS).  Exceeding the limit now denies
         * the syscall (fail closed).
         */
        if (++insn_count > BPF_MAX_EXEC_INSNS) return -1;
        const struct sock_filter *insn = &prog[pc];
        uint16_t code = insn->code;
        uint32_t k   = insn->k;

        switch (code) {
        /* ================================================
         * BPF_LD: Load into A
         * ================================================ */
        case BPF_LD | BPF_W | BPF_ABS:
            /*
             * Load 32-bit word from seccomp_data at offset k.
             * The seccomp_data structure is laid out as:
             *   [0]  nr (int, 4 bytes)
             *   [4]  arch (uint32_t, 4 bytes)
             *   [8]  instruction_pointer (uint64_t, 8 bytes)
             *   [16] args[0] (uint64_t)
             *   [24] args[1] (uint64_t)
             *   ...
             * We read a 32-bit value at offset k.
             */
            {
                const uint8_t *base = (const uint8_t *)data;
                /* FIXED (v4.6.0): RPT-§4.20 — k is uint32_t, so k + 4
                 * wrapped at k >= 0xFFFFFFFC (e.g. 0xFFFFFFFD + 4 == 1)
                 * and the check passed, then a 4-byte load happened ~4GB
                 * past seccomp_data.  Compare in 64-bit arithmetic and
                 * keep an explicit lower bound (k is unsigned, so the
                 * only wrap risk was the addition). */
                if ((uint64_t)k + 4 > sizeof(struct seccomp_data)) return -1;
                A = *(const uint32_t *)(base + k);
            }
            break;

        case BPF_LD | BPF_W | BPF_LEN:
            /* Packet length = sizeof(seccomp_data) */
            A = (uint32_t)sizeof(struct seccomp_data);
            break;

        case BPF_LD | BPF_W | BPF_IMM:
            A = k;
            break;

        case BPF_LD | BPF_H | BPF_ABS:
            /* Load 16-bit halfword */
            {
                const uint8_t *base = (const uint8_t *)data;
                /* FIXED (v4.6.0): RPT-§4.20 — 64-bit bounds check (32-bit
                 * k+2 wrapped for k >= 0xFFFFFFFE). */
                if ((uint64_t)k + 2 > sizeof(struct seccomp_data)) return -1;
                A = *(const uint16_t *)(base + k);
            }
            break;

        case BPF_LD | BPF_B | BPF_ABS:
            /* Load 8-bit byte */
            {
                const uint8_t *base = (const uint8_t *)data;
                /* FIXED (v4.6.0): RPT-§4.20 — 64-bit bounds check (32-bit
                 * k+1 wrapped for k == 0xFFFFFFFF). */
                if ((uint64_t)k + 1 > sizeof(struct seccomp_data)) return -1;
                A = *(const uint8_t *)(base + k);
            }
            break;

        case BPF_LD | BPF_W | BPF_IND:
            /*
             * Indirect load: X + k is the offset into seccomp_data.
             * Read 4 bytes at that offset.
             *
             * FIXED (v4.2.1): Check for integer overflow in X + k.
             * If X + k wraps around, the subsequent bounds check would
             * be bypassed, allowing arbitrary 4-byte reads from kernel
             * memory.  (BUG-SEC-H2)
             */
            {
                uint32_t offset;
                if (X > UINT32_MAX - k) return -1;  /* overflow check */
                offset = X + k;
                const uint8_t *base = (const uint8_t *)data;
                /* FIXED (v4.6.0): RPT-§4.20 — check the addition in
                 * 64-bit arithmetic: (uint32_t)offset + 4 wraps to a
                 * small value for offset >= 0xFFFFFFFC, passing the old
                 * check and reading up to ~4GB past the buffer. */
                if ((uint64_t)offset + 4 > sizeof(struct seccomp_data)) return -1;
                A = *(const uint32_t *)(base + offset);
            }
            break;

        /* ================================================
         * BPF_LDX: Load into X
         * ================================================ */
        case BPF_LDX | BPF_W | BPF_IMM:
            X = k;
            break;

        case BPF_LDX | BPF_W | BPF_MEM:
            /* Load from scratch memory M[k].
             * FIXED (v4.2.3): Implemented scratch memory.  Previously
             * always returned 0, bypassing filters that use scratch.
             * FIXED (v4.2.7): BUG-SECCOMP-SCRATCH-BOUNDS — bounds-check
             * k before accessing scratch[k] to prevent out-of-bounds
             * memory access.  (BUG-SEC-01) */
            {
                if (k >= BPF_SCRATCH_SIZE) { return -1; } /* FIXED (v4.2.7): BUG-SECCOMP-SCRATCH-BOUNDS */
                uint32_t idx = k & (BPF_SCRATCH_SIZE - 1);
                X = scratch[idx];
            }
            break;

        case BPF_LDX | BPF_W | BPF_LEN:
            X = (uint32_t)sizeof(struct seccomp_data);
            break;

        case BPF_LDX | BPF_B | BPF_MSH:
            /*
             * Load 4 * (lower nibble of byte at offset k in data).
             * Used for IP header length calculation in network BPF;
             * for seccomp, offset k is in seccomp_data.
             */
            {
                const uint8_t *base = (const uint8_t *)data;
                /* FIXED (v4.6.0): RPT-§4.20 — 64-bit bounds check (same
                 * 32-bit wrap as the other BPF_ABS loads). */
                if ((uint64_t)k + 1 > sizeof(struct seccomp_data)) return -1;
                X = 4 * (base[k] & 0x0F);
            }
            break;

        /* ================================================
         * BPF_ALU: Arithmetic on A
         * ================================================ */
        case BPF_ALU | BPF_ADD | BPF_K:  A += k; break;
        case BPF_ALU | BPF_SUB | BPF_K:  A -= k; break;
        case BPF_ALU | BPF_MUL | BPF_K:  A *= k; break;
        case BPF_ALU | BPF_DIV | BPF_K:
            if (k != 0) A /= k; else A = 0;
            break;
        case BPF_ALU | BPF_OR  | BPF_K:  A |= k; break;
        case BPF_ALU | BPF_AND | BPF_K:  A &= k; break;
        case BPF_ALU | BPF_LSH | BPF_K:
            /* FIXED (v4.2.5): BUG-BPF-SHIFT — shift >= 32 is UB in C */
            A = (k < 32) ? (A << k) : 0;
            break;
        case BPF_ALU | BPF_RSH | BPF_K:
            /* FIXED (v4.2.5): BUG-BPF-SHIFT */
            A = (k < 32) ? (A >> k) : 0;
            break;
        case BPF_ALU | BPF_MOD | BPF_K:
            if (k != 0) A %= k; else A = 0;
            break;
        case BPF_ALU | BPF_XOR | BPF_K:  A ^= k; break;
        case BPF_ALU | BPF_NEG:           A = (uint32_t)(-(int32_t)A); break;

        case BPF_ALU | BPF_ADD | BPF_X:  A += X; break;
        case BPF_ALU | BPF_SUB | BPF_X:  A -= X; break;
        case BPF_ALU | BPF_MUL | BPF_X:  A *= X; break;
        case BPF_ALU | BPF_DIV | BPF_X:
            if (X != 0) A /= X; else A = 0;
            break;
        case BPF_ALU | BPF_OR  | BPF_X:  A |= X; break;
        case BPF_ALU | BPF_AND | BPF_X:  A &= X; break;
        case BPF_ALU | BPF_LSH | BPF_X:
            /* FIXED (v4.2.5): BUG-BPF-SHIFT — shift >= 32 is UB in C */
            A = (X < 32) ? (A << X) : 0;
            break;
        case BPF_ALU | BPF_RSH | BPF_X:
            /* FIXED (v4.2.5): BUG-BPF-SHIFT */
            A = (X < 32) ? (A >> X) : 0;
            break;
        case BPF_ALU | BPF_MOD | BPF_X:
            if (X != 0) A %= X; else A = 0;
            break;
        case BPF_ALU | BPF_XOR | BPF_X:  A ^= X; break;

        /* ================================================
         * BPF_JMP: Conditional jumps
         * ================================================ */
        case BPF_JMP | BPF_JA:
            /* Unconditional jump — classic BPF displacements are
             * relative to the NEXT instruction, so a jump that falls
             * through executes pc+1.  FIXED (v4.5.0): P0-17 —
             * previously `pc += insn->k` was relative to the jump
             * itself, making k=0 a self-loop that hit the exec limit
             * and returned KILL for every normal fall-through.
             * FIXED (v4.9.3): E-SECCOMP-JA — do the addition in 64 bits.
             * `(uint32_t)insn->k + 1` wrapped for k = 0xFFFFFFFF and the
             * result landed back inside the program: a "forward-only" jump
             * could therefore jump backwards (the 4096-instruction budget was
             * the only thing that stopped it). */
            {
                uint64_t target = (uint64_t)pc + (uint64_t)insn->k + 1;
                if (target >= (uint64_t)len) return -1;  /* bounds check */
                pc = (uint32_t)target;
            }
            continue;  /* skip pc++ at end of loop */

        case BPF_JMP | BPF_JEQ | BPF_K:
            if (A == k) pc += (uint32_t)insn->jt + 1; else pc += (uint32_t)insn->jf + 1;
            if (pc >= len) return -1;
            continue;

        case BPF_JMP | BPF_JGT | BPF_K:
            if (A > k) pc += (uint32_t)insn->jt + 1; else pc += (uint32_t)insn->jf + 1;
            if (pc >= len) return -1;
            continue;

        case BPF_JMP | BPF_JGE | BPF_K:
            if (A >= k) pc += (uint32_t)insn->jt + 1; else pc += (uint32_t)insn->jf + 1;
            if (pc >= len) return -1;
            continue;

        case BPF_JMP | BPF_JSET | BPF_K:
            if (A & k) pc += (uint32_t)insn->jt + 1; else pc += (uint32_t)insn->jf + 1;
            if (pc >= len) return -1;
            continue;

        case BPF_JMP | BPF_JEQ | BPF_X:
            if (A == X) pc += (uint32_t)insn->jt + 1; else pc += (uint32_t)insn->jf + 1;
            if (pc >= len) return -1;
            continue;

        case BPF_JMP | BPF_JGT | BPF_X:
            if (A > X) pc += (uint32_t)insn->jt + 1; else pc += (uint32_t)insn->jf + 1;
            if (pc >= len) return -1;
            continue;

        case BPF_JMP | BPF_JGE | BPF_X:
            if (A >= X) pc += (uint32_t)insn->jt + 1; else pc += (uint32_t)insn->jf + 1;
            if (pc >= len) return -1;
            continue;

        case BPF_JMP | BPF_JSET | BPF_X:
            if (A & X) pc += (uint32_t)insn->jt + 1; else pc += (uint32_t)insn->jf + 1;
            if (pc >= len) return -1;
            continue;

        /* ================================================
         * BPF_RET: Return
         * ================================================ */
        case BPF_RET | BPF_K:
            /*
             * FIXED (v4.6.0): RPT-§9.3 — truthful verdict mapping.
             * SECCOMP_RET_ALLOW (0x7FFF0000) → allow (0); every other
             * return value → deny (-1), which the syscall layer turns
             * into -EPERM.  This is a documented fail-closed policy,
             * NOT SECCOMP_RET_KILL (the old comment said "kill").
             */
            if (k == SECCOMP_RET_ALLOW) return 0;
            return -1;

        case BPF_RET | BPF_A:
            /*
             * FIXED (v4.2.1): BPF_RET | BPF_A returns the value in
             * register A, not the immediate k.  Previously, both
             * BPF_RET | BPF_K and BPF_RET | BPF_A used k, which
             * ignored the computed A register value.  (BUG-SEC-M1)
             * FIXED (v4.6.0): RPT-§9.3 — same truthful verdict mapping
             * as BPF_RET | BPF_K: only ALLOW allows, everything else
             * fails closed (-1 → EPERM), not SIGKILL.
             */
            if (A == SECCOMP_RET_ALLOW) return 0;
            return -1;

        /* ================================================
         * BPF_MISC: Miscellaneous
         * ================================================ */
        case BPF_MISC | BPF_TAX:
            /* Transfer A to X */
            X = A;
            break;

        case BPF_MISC | BPF_TXA:
            /* Transfer X to A */
            A = X;
            break;

        /* ================================================
         * BPF_ST / BPF_STX: Store to scratch memory
         * FIXED (v4.2.3): Implemented scratch memory store
         * instructions.  (BUG-SEC-01)
         * ================================================ */
        case BPF_ST:
            /* M[k] = A
             * FIXED (v4.2.7): BUG-SECCOMP-SCRATCH-BOUNDS */
            {
                if (k >= BPF_SCRATCH_SIZE) { return -1; } /* FIXED (v4.2.7): BUG-SECCOMP-SCRATCH-BOUNDS */
                uint32_t idx = k & (BPF_SCRATCH_SIZE - 1);
                scratch[idx] = A;
            }
            break;

        case BPF_STX:
            /* M[k] = X
             * FIXED (v4.2.7): BUG-SECCOMP-SCRATCH-BOUNDS */
            {
                if (k >= BPF_SCRATCH_SIZE) { return -1; } /* FIXED (v4.2.7): BUG-SECCOMP-SCRATCH-BOUNDS */
                uint32_t idx = k & (BPF_SCRATCH_SIZE - 1);
                scratch[idx] = X;
            }
            break;

        /* ================================================
         * Default: unknown instruction → deny
         * ================================================ */
        default:
            log_printf(LOG_LEVEL_WARN, "seccomp: unknown BPF instruction "
                       "0x%04x at pc=%u\n", code, pc);
            return -1;
        }

        pc++;
    }

    /* Program ended without explicit RET: deny */
    return -1;
}

/* ================================================================
 * seccomp_check
 *
 * Check if a syscall is allowed by the task's seccomp filter.
 * Two-phase check:
 *   1. Bitmap fast-path: reject immediately if syscall number is denied.
 *   2. BPF program: if installed, run BPF against syscall arguments.
 *
 * Holds seccomp_lock while dereferencing the filter pointer
 * to prevent UAF with concurrent seccomp_set_filter(NULL).
 *
 * FIXED (v4.1.9): Added BPF argument validation via @args parameter.
 * When @args is non-NULL, the BPF program is executed against the
 * full seccomp_data (syscall number + arguments).  (H-29)
 * ================================================================ */

int seccomp_check(struct task_struct *task, int syscall_num, uint64_t args[6]) {
    if (!task) return 0;  /* safety: allow if no task context */

    /*
     * Fast path (lock-free): tasks that never installed a filter must
     * not pay for a spin_lock + cache-line ownership change on EVERY
     * syscall.  This is safe because seccomp_set_filter() is a
     * one-way door (FIXED v4.1.4/v4.2.5): a filter can only ever be
     * installed, never removed or freed.  A NULL read therefore can
     * never race with a free, and a non-NULL read (torn reads are
     * impossible for aligned pointers on x86) simply takes the locked
     * path which re-reads the pointer under the lock.
     */
    struct seccomp_filter *filter = task->seccomp;
    asm volatile ("" ::: "memory");  /* single volatile-style read: the
                                        compiler must not hoist or elide
                                        this load */
    if (!filter) return 0;  /* no filter installed: all syscalls allowed */

    spin_lock((spinlock_t*)&task->seccomp_lock);

    filter = task->seccomp;
    if (!filter) {
        spin_unlock((spinlock_t*)&task->seccomp_lock);
        return 0;
    }

    /* FIXED (v4.5.0): SEC-SECCOMP-HIBITS — bitmap covers 0..383 now,
     * matching SYS_MAX_NUM, so custom high-numbered syscalls are no
     * longer unconditionally denied when a filter is installed. */
    if (syscall_num < 0 || syscall_num >= SECCOMP_BITMAP_WORDS * 64) {
        spin_unlock((spinlock_t*)&task->seccomp_lock);
        return -1;
    }

    /*
     * Phase 1: Bitmap fast-path check.
     * Each uint64_t covers 64 syscalls:
     *   syscall_mask[0] covers syscalls 0..63
     *   syscall_mask[1] covers syscalls 64..127
     *   syscall_mask[2] covers syscalls 128..191
     *   syscall_mask[3] covers syscalls 192..255
     *   syscall_mask[4] covers syscalls 256..319
     *   syscall_mask[5] covers syscalls 320..383
     */
    int word_idx = syscall_num / 64;
    int bit_idx  = syscall_num % 64;
    uint64_t mask = 1ULL << bit_idx;

    if (!(filter->syscall_mask[word_idx] & mask)) {
        spin_unlock((spinlock_t*)&task->seccomp_lock);
        return -1;  /* syscall number denied by bitmap */
    }

    /*
     * Phase 2: BPF argument validation (if BPF program is installed
     * and arguments are provided).
     *
     * FIXED (v4.1.9): Run BPF program to validate syscall arguments.
     * This allows fine-grained filtering such as "only allow write to
     * fd=1 (stdout)" or "only allow mmap with PROT_READ|PROT_WRITE".
     * (H-29: seccomp BPF argument verification)
     */
    if (filter->bpf_len > 0 && args) {
        struct seccomp_data data;
        memset(&data, 0, sizeof(data));
        data.nr   = syscall_num;
        data.arch = AUDIT_ARCH_X86_64;
        data.instruction_pointer = 0;  /* not available at this point */
        data.args[0] = args[0];
        data.args[1] = args[1];
        data.args[2] = args[2];
        data.args[3] = args[3];
        data.args[4] = args[4];
        data.args[5] = args[5];

        int bpf_result = seccomp_run_bpf(filter->bpf_prog,
                                          filter->bpf_len, &data);
        if (bpf_result != 0) {
            spin_unlock((spinlock_t*)&task->seccomp_lock);
            return -1;  /* BPF program denied */
        }
    }

    spin_unlock((spinlock_t*)&task->seccomp_lock);
    return 0;  /* allowed */
}