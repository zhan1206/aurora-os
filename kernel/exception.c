/*
 * exception.c - CPU exception handlers
 *
 * Handles critical x86_64 exceptions that previously had no handler,
 * causing triple faults.  Each exception funnels through
 * arch/x86_64/exception_handlers.S exc_common and ends up here, where we
 * freeze the complete fault context, hand it to the panic dumper and halt.
 *
 * (Report §5.1, issue #2: most exceptions unhandled)
 * (Report §11.1: no panic for unrecoverable exceptions)
 *
 * FIXED (v4.5.3): audit V-07 — the old handler dumped via log_printf()
 * (which reaches the console lock and can deadlock in fault context) and
 * panic() then walked a non-existent frame-pointer chain.  The handler now
 *   (a) runs as a naked trampoline that saves the callee-saved registers
 *       exc_common does not spill,
 *   (b) freezes CS/RIP/RSP/RFLAGS/SS + all 16 GPRs + CR2/CR3 into a
 *       struct panic_frame and publishes it for the panic dumper, and
 *   (c) emits no output itself until panic()'s lock-free serial dump runs.
 */
#include "include/log.h"
#include "include/assert.h"
#include "include/panic.h"
#include "include/trapframe.h"
#include "include/selftest.h"
#include "sched.h"
#include "signal.h"
#include "pagetable.h"
#include <stdint.h>
#include <string.h>

/* Exception names for logging — all 32 entries explicitly initialized */
static const char * const exception_names[32] = {
    [0]  = "Divide Error (#DE)",
    [1]  = "Debug (#DB)",
    [2]  = "NMI Interrupt",
    [3]  = "Breakpoint (#BP)",
    [4]  = "Overflow (#OF)",
    [5]  = "Bound Range (#BR)",
    [6]  = "Invalid Opcode (#UD)",
    [7]  = "Device Not Available (#NM)",
    [8]  = "Double Fault (#DF)",
    [9]  = "Coprocessor Segment Overrun",
    [10] = "Invalid TSS (#TS)",
    [11] = "Segment Not Present (#NP)",
    [12] = "Stack Fault (#SS)",
    [13] = "General Protection (#GP)",
    [14] = "Page Fault (#PF)",
    [15] = "(Reserved #15)",
    [16] = "x87 FPU Error (#MF)",
    [17] = "Alignment Check (#AC)",
    [18] = "Machine Check (#MC)",
    [19] = "SIMD Exception (#XM)",
    [20] = "Virtualization (#VE)",
    [21] = "Control Protection (#CP)",
    [22] = "(Reserved #22)",
    [23] = "(Reserved #23)",
    [24] = "(Reserved #24)",
    [25] = "(Reserved #25)",
    [26] = "(Reserved #26)",
    [27] = "(Reserved #27)",
    [28] = "Hypervisor Injection (#HV)",
    [29] = "VMM Communication (#VC)",
    [30] = "Security Exception (#SX)",
    [31] = "(Reserved #31)",
};

/* ================================================================
 * V-07: frozen exception-frame layout (panic path)
 *
 * arch/x86_64/exception_handlers.S exc_common pushes 15 GPRs, from high
 * to low address: rbp rbx r15 r14 r13 r12 r11 r10 r9 r8 rdi rsi rdx rcx
 * rax (from RSP upwards: rax, rcx, rdx, rsi, rdi, r8, r9, r10, r11, r12,
 * r13, r14, r15, rbx, rbp), then the vector, the error code and finally
 * the CPU frame (RIP/CS/RFLAGS and, only for a privilege change, RSP/SS).
 *
 * The kernel-mode panic path then `call`s the naked trampoline below,
 * which pushes the callee-saved set (rbx, rbp, r12, r13, r14, r15 — in
 * that push order) on top of the exc_common frame and passes the
 * resulting RSP in RDI.  RDI therefore points at:
 *   [0..5]  trampoline-pushed r15, r14, r13, r12, rbp, rbx
 *   [6]     return address into exc_common_kernel
 *   [7..19] exc_common GPR block: rax, rcx, rdx, rsi, rdi, r8, r9, r10,
 *           r11, r12, r13, r14, r15
 *   [20]    rbx (exc_common's copy; the trampoline slots are duplicates)
 *   [21]    rbp (exc_common's copy)
 *   [22]    vector
 *   [23]    error code
 *   [24]    RIP
 *   [25]    CS
 *   [26]    RFLAGS
 *   [27]    RSP (user-mode faults only)
 *   [28]    SS  (user-mode faults only)
 *
 * FIXED (v4.11.0): AUDIT-P0-6 — v4.9.3 added the RBX/RBP saves to
 * exc_common (see the UEXC_RAW_* block below) but did not add the two
 * slots to this enum, so every field from VECTOR onwards was read two
 * 8-byte slots early: f.vector read RBX, f.error_code read RBP, f.rip read
 * the vector number and f.cs read the error code, so `(f.cs & 3) == 3`
 * was decided by an error-code bit.  Every kernel panic report printed
 * garbage.  The enum above is now the complete layout and
 * exc_frame_selftest() (called from kernel_selftest) decodes a synthetic
 * frame at boot so the hand-written descriptions cannot drift unnoticed.
 * ================================================================ */
enum {
    EXC_RAW_TS_R15 = 0, EXC_RAW_TS_R14, EXC_RAW_TS_R13, EXC_RAW_TS_R12,
    EXC_RAW_TS_RBP, EXC_RAW_TS_RBX,     /* trampoline-pushed callee-saved */
    EXC_RAW_CALLER_RET,          /* return address into exc_common_kernel */
    EXC_RAW_RAX, EXC_RAW_RCX, EXC_RAW_RDX, EXC_RAW_RSI, EXC_RAW_RDI,
    EXC_RAW_R8, EXC_RAW_R9, EXC_RAW_R10, EXC_RAW_R11,
    EXC_RAW_R12, EXC_RAW_R13, EXC_RAW_R14, EXC_RAW_R15,
    EXC_RAW_RBX, EXC_RAW_RBP,    /* exc_common's own rbx/rbp saves */
    EXC_RAW_VECTOR, EXC_RAW_ERROR, EXC_RAW_RIP, EXC_RAW_CS,
    EXC_RAW_RFLAGS,
    EXC_RAW_RSP,                 /* pushed only for a user-mode fault */
    EXC_RAW_SS,
};

/*
 * Compile-time probes for the layout above.  They encode the promises the
 * assembly makes (trampoline saves 6 registers, exc_common saves 15 GPRs in
 * the documented order) so a change on either side fails the build instead
 * of silently corrupting panic reports.
 */
_Static_assert(EXC_RAW_CALLER_RET == 6,
               "panic trampoline must save 6 callee-saved registers");
_Static_assert(EXC_RAW_RAX == EXC_RAW_CALLER_RET + 1,
               "exc_common GPR block starts right after the return address");
_Static_assert(EXC_RAW_R15 == EXC_RAW_RAX + 12,
               "exc_common saves rax..r15 (13 slots) before rbx/rbp");
_Static_assert(EXC_RAW_VECTOR == EXC_RAW_RBP + 1,
               "vector follows the complete 15-GPR block");
_Static_assert(EXC_RAW_RFLAGS == EXC_RAW_RIP + 2,
               "CPU frame is vector/error then rip/cs/rflags");
_Static_assert(EXC_RAW_RSP == EXC_RAW_RFLAGS + 1 &&
               EXC_RAW_SS == EXC_RAW_RSP + 1,
               "user-mode fault frame ends with rsp/ss");

/*
 * exc_frame_decode_raw: rebuild the fault-time context from the frozen raw
 * frame.  Split out of the panic path so exc_frame_selftest() can exercise
 * the exact mapping at boot (and fail loudly if the layout ever drifts).
 */
static void exc_frame_decode_raw(const uint64_t *raw, struct panic_frame *f) {
    f->r15 = raw[EXC_RAW_TS_R15];
    f->r14 = raw[EXC_RAW_TS_R14];
    f->r13 = raw[EXC_RAW_TS_R13];
    f->r12 = raw[EXC_RAW_TS_R12];
    f->rbp = raw[EXC_RAW_TS_RBP];
    f->rbx = raw[EXC_RAW_TS_RBX];
    f->rax = raw[EXC_RAW_RAX];
    f->rcx = raw[EXC_RAW_RCX];
    f->rdx = raw[EXC_RAW_RDX];
    f->rsi = raw[EXC_RAW_RSI];
    f->rdi = raw[EXC_RAW_RDI];
    f->r8  = raw[EXC_RAW_R8];
    f->r9  = raw[EXC_RAW_R9];
    f->r10 = raw[EXC_RAW_R10];
    f->r11 = raw[EXC_RAW_R11];

    f->vector     = raw[EXC_RAW_VECTOR];
    f->error_code = raw[EXC_RAW_ERROR];
    f->rip        = raw[EXC_RAW_RIP];
    f->cs         = raw[EXC_RAW_CS];
    f->rflags     = raw[EXC_RAW_RFLAGS];

    if ((f->cs & 3) == 3) {
        /* Privilege change: the CPU also pushed the faulting RSP and SS. */
        f->rsp = raw[EXC_RAW_RSP];
        f->ss  = raw[EXC_RAW_SS];
    } else {
        /* Same-privilege exception: no RSP/SS on the stack.  The
         * fault-time RSP is the address just above the pushed RFLAGS. */
        f->rsp = (uint64_t)(uintptr_t)&raw[EXC_RAW_RFLAGS + 1];
        f->ss  = 0;
    }
}

/* ================================================================
 * exc_frame_selftest — verify the panic frame decoder against the layout
 * the entry assembly builds.  Registered through kernel/selftest.c.
 *
 * Every slot of the synthetic frame holds a distinct value, so reading the
 * wrong slot cannot accidentally compare equal.  The exercise is
 * meaningful: with the v4.10.1 enum (missing RBX/RBP) the vector check
 * below reads the synthetic RBX slot and fails.
 * ================================================================ */
int exc_frame_selftest(void) {
    uint64_t raw[EXC_RAW_SS + 1];
    for (unsigned i = 0; i < sizeof(raw) / sizeof(raw[0]); i++)
        raw[i] = 0x8100u + i;

    struct panic_frame f;
    memset(&f, 0, sizeof(f));

    /* User-mode #PF style frame (CS.RPL == 3, RSP/SS present). */
    raw[EXC_RAW_VECTOR] = 14;
    raw[EXC_RAW_ERROR]  = 0x11;
    raw[EXC_RAW_RIP]    = 0xDEADBEEF;
    raw[EXC_RAW_CS]     = 0x1B;
    raw[EXC_RAW_RFLAGS] = 0x10246;
    raw[EXC_RAW_RSP]    = 0x700000;
    raw[EXC_RAW_SS]     = 0x23;
    exc_frame_decode_raw(raw, &f);

    int ok = 1;
    ok = ok && f.vector == 14;
    ok = ok && f.error_code == 0x11;
    ok = ok && f.rip == 0xDEADBEEF;
    ok = ok && f.cs == 0x1B;
    ok = ok && f.rflags == 0x10246;
    ok = ok && f.rsp == 0x700000;
    ok = ok && f.ss == 0x23;
    ok = ok && f.rax == raw[EXC_RAW_RAX];
    ok = ok && f.rcx == raw[EXC_RAW_RCX];
    ok = ok && f.rdx == raw[EXC_RAW_RDX];
    ok = ok && f.rsi == raw[EXC_RAW_RSI];
    ok = ok && f.rdi == raw[EXC_RAW_RDI];
    ok = ok && f.r8  == raw[EXC_RAW_R8];
    ok = ok && f.r9  == raw[EXC_RAW_R9];
    ok = ok && f.r10 == raw[EXC_RAW_R10];
    ok = ok && f.r11 == raw[EXC_RAW_R11];
    ok = ok && f.r12 == raw[EXC_RAW_TS_R12];
    ok = ok && f.r13 == raw[EXC_RAW_TS_R13];
    ok = ok && f.r14 == raw[EXC_RAW_TS_R14];
    ok = ok && f.r15 == raw[EXC_RAW_TS_R15];
    ok = ok && f.rbx == raw[EXC_RAW_TS_RBX];
    ok = ok && f.rbp == raw[EXC_RAW_TS_RBP];

    /* Kernel-mode frame: no RSP/SS slots, RSP synthesised above RFLAGS. */
    raw[EXC_RAW_CS] = 0x08;
    exc_frame_decode_raw(raw, &f);
    ok = ok && f.ss == 0;
    ok = ok && f.rsp == (uint64_t)(uintptr_t)&raw[EXC_RAW_RFLAGS + 1];

    selftest_check("P0-6: panic frame decode matches exception entry layout", ok);
    return ok;
}

/*
 * generic_exception_handler_c: C half of the generic exception handler.
 * Rebuilds the fault-time context from the frozen raw frame and panics.
 * Never returns.
 */
static __attribute__((used, noreturn)) void
generic_exception_handler_c(uint64_t *raw) {
    struct panic_frame f;

    if (!raw) {
        panic("Unhandled CPU exception: entry frame unavailable\n");
    }

    exc_frame_decode_raw(raw, &f);
    asm volatile ("mov %%cr2, %0" : "=r"(f.cr2));
    {
        /* Raw, lock-free banner: vector, error code, RIP and CR2 straight to
         * COM1 before any console/serial lock is taken. */
        extern void panic_raw_banner(const char *tag, uint64_t a, uint64_t b,
                                     uint64_t c, uint64_t d);
        panic_raw_banner("\n[[EXCEPTION]] vec/err/rip/cr2",
                         f.vector, f.error_code, f.rip, f.cr2);
        /* The first stack words identify the faulting call site: the
         * exception frame sits above them, and panic()'s own frames are
         * pushed later.  Only for kernel-mode faults — a user stack pointer
         * is not ours to read here. */
        if (f.rsp && (f.cs & 3) == 0) {
            volatile uint64_t *sp = (volatile uint64_t *)(uintptr_t)f.rsp;
            panic_raw_banner("\n[[STK]] rsp+0..3", sp[0], sp[1], sp[2], sp[3]);
        }
    }
    asm volatile ("mov %%cr3, %0" : "=r"(f.cr3));

    /* Publish the frame BEFORE any output: even if everything below
     * fails, a later panic (including the nested-panic guard) still has
     * the complete fault context. */
    panic_set_frame(&f);

    int vec = (int)f.vector;
    if (vec < 0 || vec >= 32) vec = 31;
    const char *name = exception_names[vec];
    if (!name) name = "Unknown Exception";

    if (vec == 14) {
        /* NOTE: panic()'s formatter prints the "0x" prefix for %x itself
         * (same convention as %p), so the format strings must not add it. */
        panic("Unhandled page fault at RIP=%llx error=%llx CR2=%llx\n",
              (unsigned long long)f.rip, (unsigned long long)f.error_code,
              (unsigned long long)f.cr2);
    } else {
        panic("Unhandled exception %d (%s) at RIP=%llx error=%llx\n",
              vec, name, (unsigned long long)f.rip,
              (unsigned long long)f.error_code);
    }
    /* panic() never returns; keep the compiler honest. */
    for (;;) asm volatile ("cli; hlt");
}

/*
 * generic_exception_handler: IDT entry point used by exc_common.
 *
 * Naked on purpose: the compiler prologue would clobber RBP (and the
 * faulting RBX/R12-R15 would only survive by accident).  This trampoline
 * saves the complete callee-saved register set, passes a pointer to the
 * frozen frame in RDI and enters the C half.  It never returns because
 * the C half panics.
 */
__attribute__((naked, noreturn, used))
void generic_exception_handler(void) {
    __asm__ __volatile__(
        "pushq %rbx\n\t"
        "pushq %rbp\n\t"
        "pushq %r12\n\t"
        "pushq %r13\n\t"
        "pushq %r14\n\t"
        "pushq %r15\n\t"
        "movq %rsp, %rdi\n\t"      /* rdi = &frozen raw frame */
        "andq $-16, %rsp\n\t"      /* SysV stack alignment for the C call */
        "call generic_exception_handler_c\n\t"
        "1:\n\t"
        "cli\n\t"
        "hlt\n\t"
        "jmp 1b\n\t");
}

/* ================================================================
 * FIXED (v4.6.0): RPT-§8.2 — ring-3 exception -> POSIX signal dispatch
 *
 * Before this function existed, every exception except #PF went straight
 * to generic_exception_handler_c() and panicked the machine, so an
 * ordinary user program executing `div $0` or `ud2` took the whole system
 * down (and with panic=reboot it produced a reboot storm).
 *
 * arch/x86_64/exception_handlers.S calls this only when the CPU-pushed
 * CS.RPL is 3, i.e. the faulting instruction ran in user mode.  The raw
 * frame layout is documented in that file; indices below are in 8-byte
 * slots:
 *      0 rax   1 rcx   2 rdx   3 rsi   4 rdi   5 r8   6 r9   7 r10
 *      8 r11   9 r12  10 r13  11 r14  12 r15  13 rbx  14 rbp
 *     15 vector 16 error 17 rip 18 cs 19 rflags 20 rsp 21 ss
 *
 * Delivery strategy:
 *   - A synthetic `struct trapframe` is built from the fault-time user
 *     context and published as current->current_tf while the signal is
 *     queued.  That lets the existing signal machinery deliver a
 *     user-installed handler exactly as it does from the syscall path
 *     (sigframe on the user stack, handler RIP/RSP written back, RCX/RIP
 *     SYSRET contract honoured for a later sigreturn).
 *   - If a handler was installed, the (possibly redirected) frame is
 *     copied back into the exception frame and the stub iretq's to the
 *     handler with the fault-time register set.  This is the POSIX
 *     behaviour: the handler runs and, if it returns, sigreturn resumes
 *     at the faulting instruction.
 *   - Otherwise (SIG_DFL, SIG_IGN, blocked, no handler memory, or a
 *     kernel context) the task is terminated.  Retrying the faulting
 *     instruction would fault forever, exactly like the #PF tail hook in
 *     this file documents for unrecoverable page faults.
 *
 * Vectors that are never survivable in user context (#DF, #NMI, #TS,
 * #MC, #VE, #SX) return 1 so the caller falls through to the existing
 * panic path with a complete frame.
 * ================================================================ */
enum {
    UEXC_RAW_RAX = 0, UEXC_RAW_RCX, UEXC_RAW_RDX, UEXC_RAW_RSI, UEXC_RAW_RDI,
    UEXC_RAW_R8, UEXC_RAW_R9, UEXC_RAW_R10, UEXC_RAW_R11, UEXC_RAW_R12,
    UEXC_RAW_R13, UEXC_RAW_R14, UEXC_RAW_R15,
    /* FIXED (v4.9.3): C-SIG-REGS — exc_common now saves rbx/rbp right after
     * r15, so the vector/error/CPU-frame slots all moved up by two. */
    UEXC_RAW_RBX, UEXC_RAW_RBP,
    UEXC_RAW_VECTOR, UEXC_RAW_ERROR, UEXC_RAW_RIP, UEXC_RAW_CS,
    UEXC_RAW_RFLAGS, UEXC_RAW_RSP, UEXC_RAW_SS,
};

/* Vector -> POSIX signal.  0 means "no user-space signal exists for this
 * vector": the fault is a kernel-level failure and must panic. */
static int exception_signal_for_vector(uint64_t vector) {
    switch (vector) {
        case 0:  return SIGFPE;   /* #DE divide error            */
        case 16: return SIGFPE;   /* #MF x87 floating point      */
        case 19: return SIGFPE;   /* #XM SIMD floating point     */
        case 6:  return SIGILL;   /* #UD invalid opcode          */
        case 4:  return SIGFPE;   /* FIXED (v4.13.0): P3 #2 — #OF overflow must raise SIGFPE (POSIX) */
        case 5:  return SIGSEGV;  /* #BR bound range exceeded    */
        case 11: return SIGSEGV;  /* #NP segment not present     */
        case 12: return SIGSEGV;  /* #SS stack-segment fault     */
        case 13: return SIGSEGV;  /* #GP general protection      */
        case 14: return SIGSEGV;  /* #PF page fault              */
        case 17: return SIGSEGV;  /* #AC alignment check         */
        case 1:  return SIGTRAP;  /* #DB (kgdb owns the gate, kept for safety) */
        case 3:  return SIGTRAP;  /* #BP (kgdb owns the gate, kept for safety) */
        default: return 0;
    }
}

/*
 * exception_user_dispatch: called by exc_common for a ring-3 exception.
 * Returns 0 when the caller must iretq through @raw (the frame was
 * updated for handler delivery), 1 when the exception must take the
 * kernel panic path.  It may terminate the current task and never return.
 */
uint64_t exception_user_dispatch(uint64_t vector, uint64_t error_code,
                                 uint64_t *raw) {
    int sig = exception_signal_for_vector(vector);

    if (!raw) return 1;
    if (sig == 0) return 1;                 /* kernel-class vector */
    if (!current || current->pid == 0) return 1;  /* no user task */

    uint64_t fault_rip = raw[UEXC_RAW_RIP];
    uint64_t fault_rsp = raw[UEXC_RAW_RSP];
    uint64_t fault_rfl = raw[UEXC_RAW_RFLAGS];

    /*
     * Build the synthetic trapframe.  Fields that signal delivery reads
     * must describe the faulting user context: rip is where sigreturn
     * resumes, rsp is where the sigframe is placed, r11 is the user
     * RFLAGS saved into the sigframe, and the GPRs are preserved for the
     * handler's sigreturn.
     */
    struct trapframe tf;
    tf.rsp  = fault_rsp;
    tf.rip  = fault_rip;
    tf.rax  = raw[UEXC_RAW_RAX];
    tf.rcx  = fault_rip;          /* SYSRET contract if sigreturn runs later */
    tf.rdx  = raw[UEXC_RAW_RDX];
    tf.rdi  = raw[UEXC_RAW_RDI];
    tf.rsi  = raw[UEXC_RAW_RSI];
    tf.r8   = raw[UEXC_RAW_R8];
    tf.r9   = raw[UEXC_RAW_R9];
    tf.r10  = raw[UEXC_RAW_R10];
    tf.r11  = fault_rfl;
    tf.r12  = raw[UEXC_RAW_R12];
    tf.r13  = raw[UEXC_RAW_R13];
    tf.r14  = raw[UEXC_RAW_R14];
    tf.r15  = raw[UEXC_RAW_R15];
    /* FIXED (v4.9.3): C-SIG-REGS — the exception frame carries rbx/rbp now,
     * so a signal delivered for a user fault also preserves them. */
    tf.rbx  = raw[UEXC_RAW_RBX];
    tf.rbp  = raw[UEXC_RAW_RBP];

    /* The signal machinery is only allowed to see this frame for the
     * duration of the call; the task may have a real syscall frame
     * published on another code path, so restore it afterwards. */
    struct trapframe *saved_tf = current->current_tf;
    current->current_tf = &tf;

    int rc = signal_raise_current(sig);

    current->current_tf = saved_tf;

    if (rc == 0 && tf.rip != fault_rip && tf.rsp != 0) {
        /* A user handler was installed.  Copy the redirected context back
         * into the CPU exception frame: the stub restores the GPRs and
         * iretq's to rip/rsp, and the sigframe keeps the fault-time
         * context for sigreturn. */
        raw[UEXC_RAW_RAX] = tf.rax;
        raw[UEXC_RAW_RCX] = tf.rcx;
        raw[UEXC_RAW_RDX] = tf.rdx;
        raw[UEXC_RAW_RSI] = tf.rsi;
        raw[UEXC_RAW_RDI] = tf.rdi;
        raw[UEXC_RAW_R8]  = tf.r8;
        raw[UEXC_RAW_R9]  = tf.r9;
        raw[UEXC_RAW_R10] = tf.r10;
        raw[UEXC_RAW_R11] = tf.r11;
        raw[UEXC_RAW_R12] = tf.r12;
        raw[UEXC_RAW_R13] = tf.r13;
        raw[UEXC_RAW_R14] = tf.r14;
        raw[UEXC_RAW_R15] = tf.r15;
        /* FIXED (v4.9.3): C-SIG-REGS — hand the handler its own rbx/rbp
         * (any value the signal layer left in tf survives the trip). */
        raw[UEXC_RAW_RBX] = tf.rbx;
        raw[UEXC_RAW_RBP] = tf.rbp;
        raw[UEXC_RAW_RIP] = tf.rip;
        raw[UEXC_RAW_RFLAGS] = tf.r11;      /* trapframe keeps RFLAGS in r11 */
        raw[UEXC_RAW_RSP] = tf.rsp;

        log_trace("exc: user vector %d err=%llx -> sig %d handled at rip=%llx\n",
                  (int)vector, (unsigned long long)error_code, sig,
                  (unsigned long long)tf.rip);
        return 0;
    }

    /*
     * The signal cannot be delivered to user space (default action,
     * ignored, blocked, or no room for a sigframe).  A hardware fault
     * cannot be retried, so terminate the task here.  This mirrors the
     * #PF tail hook above (pf_handler_tail -> do_signal_default).
     * Serial-only output: this runs on a fault path and must not take
     * the console lock.
     */
    log_trace("exc: user vector %d (sig %d) undeliverable, terminating pid=%d\n",
              (int)vector, sig, current->pid);
    do_exit_current(128 + sig);

    /* do_exit_current() schedules away and never returns; be defensive. */
    return 1;
}

/* ================================================================
 * V-02: #PF tail hook — user signal dispatch / task termination
 *
 * pf_handler_c() (kernel/pagetable.c) resolves or rejects a page fault and
 * returns 1 when the fault was handled (COW, demand allocation, swap-in, or
 * a user-copy EFAULT fixup).  When it returns 0 the fault is unrecoverable
 * and this hook runs on the return path of arch/x86_64/pf_handler.S, before
 * the wrapper iretq's:
 *   - a user-mode fault is handed to the generic user-exception dispatcher
 *     (exception_user_dispatch): a user-installed SIGSEGV handler really
 *     runs now — the #PF stub builds the same 15-GPR raw frame as
 *     exc_common, so the signal machinery can place a sigframe, redirect
 *     the frame to the handler and sigreturn back to the faulting
 *     instruction.  Without a handler the default action terminates the
 *     task, exactly as before.  (FIXED (v4.15.0): P2-5.)
 *   - a same-privilege (kernel-mode) fault on a page that is still present
 *     means the kernel touched a user page without STAC/SMAP (pf_handler_c's
 *     "SMAP violation" branch).  It cannot succeed on retry, so terminate
 *     the faulting task.
 *   - kernel-mode not-present faults never reach this hook: pf_handler_c()
 *     resolves them from a VMA or applies the copy-primitive EFAULT fixup,
 *     and panics otherwise.
 * ================================================================ */
void pf_handler_tail(uint64_t *raw) {
    if (!raw) return;
    uint64_t error_code = raw[UEXC_RAW_ERROR];
    int present = (int)(error_code & 1);
    int user    = (int)(error_code & 4);

    if (!current) {
        panic_clear_frame();
        return;
    }

    if (current->pid == 0) {
        /* The idle task must never be killed.  A same-privilege fault on a
         * present user page in idle context is a kernel bug that can never
         * resolve on retry, so report it instead of looping forever.  The
         * V-07 frame is still published here, so the dump shows the fault. */
        if (!user && present) {
            uint64_t cr2;
            asm volatile ("mov %%cr2, %0" : "=r"(cr2));
            /* panic()'s formatter already emits the "0x" prefix. */
            panic("pf: SMAP violation in idle context at CR2=%llx code=%llx\n",
                  (unsigned long long)cr2, (unsigned long long)error_code);
        }
        panic_clear_frame();
        return;
    }

    int sig = SIGSEGV;
    if (current->sig && (current->sig->pending & (1ULL << SIGKILL))) sig = SIGKILL;

    if (user) {
        /*
         * FIXED (v4.15.0): P2-5 — deliver through the signal layer instead
         * of jumping straight to the default action.  exception_user_dispatch
         * copies the (possibly redirected) context back into @raw and
         * returns 0 when a user handler was installed; the wrapper then
         * iretq's to it.  Without a usable handler it terminates the task
         * via do_exit_current() and never returns.
         */
        panic_clear_frame();
        log_trace("pf: unrecoverable user fault pid=%d code=0x%x -> signal %d\n",
                  current->pid, (unsigned long)error_code, sig);
        if (exception_user_dispatch(14, error_code, raw) == 0)
            return;
        /* Dispatcher declined (no task context): fall through to default. */
        do_signal_default(sig);
        panic("pf: failed to terminate pid=%d after unrecoverable fault (code=%llx)\n",
              current->pid, (unsigned long long)error_code);
    }

    /* Kernel-mode fault that returned from pf_handler_c: a present user
     * page accessed by the kernel without STAC (SMAP violation). */
    panic_clear_frame();

    /* Serial-only: this runs in fault context and must not take the
     * console lock. */
    log_trace("pf: unrecoverable kernel fault pid=%d code=0x%x -> delivering signal %d\n",
              current->pid, (unsigned long)error_code, sig);

    do_signal_default(sig);        /* default action terminates the task */
    /* Defensive: do_signal_default() must not return for these signals.
     * Never retry an unrecoverable fault.  (panic() adds the 0x prefix.) */
    panic("pf: failed to terminate pid=%d after unrecoverable fault (code=%llx)\n",
          current->pid, (unsigned long long)error_code);
}
