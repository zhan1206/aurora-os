/*
 * panic.c - Kernel panic with styled visual output
 *
 * Uses theme.h design tokens and layout.h utilities.
 * Follows AuroraOS Visual Aesthetics Design Specification:
 *   - Full red background (VGA_RED) with white text
 *   - ASCII art skull centered
 *   - Structured information hierarchy
 *
 * FIXED (v4.5.3): audit V-07 — the crash/register dump was rebuilt so it
 * can never take the kernel down itself:
 *   1. The complete fault context is now captured by the exception entry
 *      paths (kernel/exception.c, arch/x86_64/pf_handler.S) and published
 *      through panic_set_frame() BEFORE any output happens.  For non-CPU
 *      panics (asserts, lock panics) a panic-entry snapshot is used.
 *   2. The dump is emitted with serial_trace()/log_trace() only: it takes
 *      no console lock, touches no VFS state and cannot deadlock against
 *      an interrupted frame that still owns a kernel lock.
 *   3. The old dumper dereferenced RBP as if the kernel were built with
 *      frame pointers.  It is not (-O2 implies -fomit-frame-pointer), so
 *      that was wild: the observed failure printed only CR2/CR3 and then
 *      page-faulted at a stale user CR2.  The backtrace is now a bounded
 *      scan of the validated current kernel stack — every read is proven
 *      mapped before it happens.
 *   4. CR2 freshness is made explicit: the value sampled at exception
 *      entry is printed first and labelled; a #PF value is marked fresh,
 *      any other vector is marked possibly stale (only #PF updates CR2).
 */
#include "include/log.h"
#include "include/panic.h"
#include "include/theme.h"
#include "include/kstdio.h"
#include "include/print.h"
#include "include/portio.h"
#include "include/selftest.h"
#include "include/version.h"
#include "include/string.h"
#include "cmdline.h"
#include "vfs.h"
#include "fs.h"
#include "layout.h"
#include "console.h"
#include "sched.h"
#include "pagetable.h"
#include <stdarg.h>
#include <stdint.h>

/* Linker-provided bounds (linker.ld). */
extern char __rodata_start[];    /* end of .text, start of .rodata */
extern char __stack_bottom[];    /* boot stack (BSP, early boot) */
extern char __stack_top[];

/* ================================================================
 * Skull ASCII art
 * ================================================================ */
static const char *skull_alt[] = {
    "      .-''''''-.      ",
    "    .'          '.    ",
    "   /   O      O   \\   ",
    "  :           `    :  ",
    "  |                |  ",
    "  :    .------.    :  ",
    "   \\  '        '  /   ",
    "    '.          .'    ",
    "      '-......-'      ",
    NULL
};

/* ================================================================
 * V-07: fault-frame registration and panic-entry snapshot
 * ================================================================ */

struct panic_snapshot {
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp, rsp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t rip;          /* return address of panic()'s caller */
    uint64_t cs, rflags, cr0, cr2, cr3, cr4;
    int has_frame;
    struct panic_frame frame;
};

static struct panic_snapshot g_snapshot;
static int g_snapshot_valid = 0;

/* Frame published by the exception entry paths.  It is copied, so the
 * exception stack it came from may be destroyed at any time. */
static struct panic_frame g_fault_frame;
static volatile int g_fault_frame_valid = 0;

void panic_set_frame(const struct panic_frame *frame) {
    if (!frame) return;
    g_fault_frame = *frame;
    __sync_synchronize();
    g_fault_frame_valid = 1;
}

void panic_clear_frame(void) {
    g_fault_frame_valid = 0;
    __sync_synchronize();
}

/*
 * pf_register_panic_frame: called by arch/x86_64/pf_handler.S on #PF entry,
 * before pf_handler_c().  The raw save area layout is documented by that
 * file's prologue (10 pushes, then the CPU frame).
 */
void pf_register_panic_frame(uint64_t raw_rsp, uint64_t rbx, uint64_t r12,
                             uint64_t r13, uint64_t r14, uint64_t r15) {
    uint64_t *raw = (uint64_t *)(uintptr_t)raw_rsp;
    struct panic_frame f;

    if (!raw || (raw_rsp & 7) != 0) return;

    f.r11 = raw[0];
    f.r10 = raw[1];
    f.r9  = raw[2];
    f.r8  = raw[3];
    f.rdi = raw[4];
    f.rsi = raw[5];
    f.rdx = raw[6];
    f.rcx = raw[7];
    f.rax = raw[8];
    f.rbp = raw[9];

    /* Not spilled by the stub; passed in registers while they still hold
     * the fault-time values (they were preserved by pf_handler_c's
     * prologue up to the point the stub re-loaded the C arguments). */
    f.rbx = rbx;
    f.r12 = r12;
    f.r13 = r13;
    f.r14 = r14;
    f.r15 = r15;

    f.vector     = 14;
    f.error_code = raw[10];
    f.rip        = raw[11];
    f.cs         = raw[12];
    f.rflags     = raw[13];
    if ((f.cs & 3) == 3) {
        f.rsp = raw[14];
        f.ss  = raw[15];
    } else {
        /* Same-privilege #PF: only RIP/CS/RFLAGS were pushed.  The
         * fault-time RSP is the address just above RFLAGS. */
        f.rsp = (uint64_t)(uintptr_t)&raw[14];
        f.ss  = 0;
    }

    asm volatile ("mov %%cr2, %0" : "=r"(f.cr2));
    asm volatile ("mov %%cr3, %0" : "=r"(f.cr3));

    panic_set_frame(&f);
}

/*
 * panic_capture_snapshot: sample the panic-entry CPU state.  CR2 is read
 * first so that it is as close to the original fault as the dump can get;
 * once the dump itself starts touching memory, CR2 may be overwritten.
 */
static void __attribute__((noinline)) panic_capture_snapshot(uint64_t caller_rip) {
    struct panic_snapshot *s = &g_snapshot;

    asm volatile ("mov %%cr2, %0" : "=r"(s->cr2));
    asm volatile ("mov %%cr3, %0" : "=r"(s->cr3));
    asm volatile ("mov %%cr0, %0" : "=r"(s->cr0));
    asm volatile ("mov %%cr4, %0" : "=r"(s->cr4));

    asm volatile ("mov %%rax, %0" : "=r"(s->rax));
    asm volatile ("mov %%rbx, %0" : "=r"(s->rbx));
    asm volatile ("mov %%rcx, %0" : "=r"(s->rcx));
    asm volatile ("mov %%rdx, %0" : "=r"(s->rdx));
    asm volatile ("mov %%rsi, %0" : "=r"(s->rsi));
    asm volatile ("mov %%rdi, %0" : "=r"(s->rdi));
    asm volatile ("mov %%rbp, %0" : "=r"(s->rbp));
    asm volatile ("mov %%rsp, %0" : "=r"(s->rsp));
    asm volatile ("mov %%r8,  %0" : "=r"(s->r8));
    asm volatile ("mov %%r9,  %0" : "=r"(s->r9));
    asm volatile ("mov %%r10, %0" : "=r"(s->r10));
    asm volatile ("mov %%r11, %0" : "=r"(s->r11));
    asm volatile ("mov %%r12, %0" : "=r"(s->r12));
    asm volatile ("mov %%r13, %0" : "=r"(s->r13));
    asm volatile ("mov %%r14, %0" : "=r"(s->r14));
    asm volatile ("mov %%r15, %0" : "=r"(s->r15));

    uint16_t cs_val;
    asm volatile ("mov %%cs, %0" : "=r"(cs_val));
    s->cs = (uint64_t)cs_val;
    asm volatile ("pushfq\n\tpop %0" : "=r"(s->rflags));

    s->rip = caller_rip;
    s->has_frame = 0;
    if (g_fault_frame_valid) {
        s->frame = g_fault_frame;
        s->has_frame = 1;
    }
    g_snapshot_valid = 1;
}

/* ================================================================
 * V-07: lock-free serial line printer
 *
 * serial_trace() writes straight to COM1: no MCS lock, no console lock,
 * no VFS, no allocation.  Everything below builds a bounded line in a
 * static buffer and hands it to serial_trace() once.
 * ================================================================ */
#define PANIC_LINE_MAX 320
static char g_line[PANIC_LINE_MAX];
static int g_line_len = 0;

static void line_reset(void) { g_line_len = 0; }

static void line_ch(char c) {
    if (g_line_len < PANIC_LINE_MAX - 2) g_line[g_line_len++] = c;
}

static void line_str(const char *s) {
    if (!s) s = "(null)";
    while (*s) line_ch(*s++);
}

static void line_hex(uint64_t v) {
    static const char hexdig[] = "0123456789abcdef";
    line_ch('0');
    line_ch('x');
    for (int i = 15; i >= 0; --i)
        line_ch(hexdig[(v >> (i * 4)) & 0xF]);
}

static void line_dec(int v) {
    char tmp[12];
    int n = 0;
    unsigned int uv;
    if (v < 0) {
        line_ch('-');
        uv = (unsigned int)(-(v + 1)) + 1U;   /* safe for INT_MIN */
    } else {
        uv = (unsigned int)v;
    }
    if (uv == 0) tmp[n++] = '0';
    while (uv && n < (int)sizeof(tmp)) {
        tmp[n++] = (char)('0' + uv % 10);
        uv /= 10;
    }
    while (n > 0) line_ch(tmp[--n]);
}

static void line_end(void) {
    if (g_line_len < PANIC_LINE_MAX - 1) g_line[g_line_len++] = '\n';
    g_line[g_line_len] = '\0';
    serial_trace(g_line);
    g_line_len = 0;
}

/* ================================================================
 * V-07: validated kernel-stack scan
 *
 * The kernel is built -O2 without -fno-omit-frame-pointer, so there is no
 * RBP chain to walk (reading captured RBP as a frame pointer is exactly
 * what faulted in the V-07 report).  Instead scan the current kernel
 * stack for words that point into .text.  The stack window is derived
 * from the current task's kernel stack (or the boot stack) and every
 * address read is inside that validated, mapped window.
 * ================================================================ */
static int panic_stack_bounds(uint64_t *lo_out, uint64_t *hi_out) {
    uint64_t t = (uint64_t)(uintptr_t)current;

    /* Validate the task pointer before dereferencing it: aligned and in
     * the identity-mapped kernel region. */
    if (t >= 0x100000ULL && t < KERNEL_PHYS_MAX && (t & 7) == 0) {
        uint64_t base = (uint64_t)(uintptr_t)current->stack_phys;
        if (base >= 0x100000ULL && base < KERNEL_PHYS_MAX && (base & 7) == 0 &&
            base + KERNEL_STACK_SIZE > base &&
            base + KERNEL_STACK_SIZE <= KERNEL_PHYS_MAX) {
            *lo_out = base;
            *hi_out = base + KERNEL_STACK_SIZE;
            return 1;
        }
    }

    /* Boot stack: a linker-placed .stack section (with an unmapped guard
     * page below it, so only [bottom, top) is touched). */
    {
        uint64_t b  = (uint64_t)(uintptr_t)__stack_bottom;
        uint64_t tp = (uint64_t)(uintptr_t)__stack_top;
        if (tp > b && (tp - b) <= 0x100000ULL) {
            *lo_out = b;
            *hi_out = tp;
            return 1;
        }
    }
    return 0;
}

/*
 * panic_pte_nolock — read one leaf PTE of @cr3 without taking pt_lock.
 *
 * FIXED (v4.11.0): AUDIT-P2-4 — the stack scanner used pagetable_get_pte(),
 * which takes pt_lock.  panic() documents (and depends on) taking no locks:
 * if the faulting CPU died while holding pt_lock, the dump would spin
 * forever instead of printing.  This walk reads the page tables directly,
 * treating any physical address outside the identity-mapped window as
 * "not present" (fail-safe: the scanner only skips that page).
 */
static uint64_t panic_pte_nolock(uint64_t cr3, uint64_t vaddr) {
    uint64_t pa = cr3 & PTE_ADDR_MASK;
    uint64_t *pml4 = phys_to_virt(pa);
    if (!pml4) return 0;
    uint64_t e = pml4[(vaddr >> 39) & 0x1FF];
    if (!(e & PTE_PRESENT)) return 0;
    if (e & PTE_PS) return e;               /* 1 GiB leaf (not used, safe) */

    uint64_t *pdpt = phys_to_virt(e & PTE_ADDR_MASK);
    if (!pdpt) return 0;
    e = pdpt[(vaddr >> 30) & 0x1FF];
    if (!(e & PTE_PRESENT)) return 0;
    if (e & PTE_PS) return e;               /* 2 MiB leaf */

    uint64_t *pd = phys_to_virt(e & PTE_ADDR_MASK);
    if (!pd) return 0;
    e = pd[(vaddr >> 21) & 0x1FF];
    if (!(e & PTE_PRESENT)) return 0;
    if (e & PTE_PS) return e;

    uint64_t *pt = phys_to_virt(e & PTE_ADDR_MASK);
    if (!pt) return 0;
    return pt[(vaddr >> 12) & 0x1FF];
}

static int panic_scan_stack(uint64_t *out, int max_out,
                            uint64_t *lo_out, uint64_t *hi_out) {
    uint64_t lo = 0, hi = 0;
    int count = 0;
    uint64_t a, limit;
    uint64_t text_lo = 0x100000ULL;
    uint64_t text_hi = (uint64_t)(uintptr_t)__rodata_start;

    if (lo_out) *lo_out = 0;
    if (hi_out) *hi_out = 0;
    if (!panic_stack_bounds(&lo, &hi)) return 0;
    if (hi <= lo) return 0;
    if (text_hi <= text_lo) return 0;

    /* Start at the panic-entry RSP, clamped into the validated window. */
    a = g_snapshot.rsp;
    if (a < lo || a >= hi) a = lo;
    a = (a + 7) & ~7ULL;
    if (a < lo) a = lo;

    /* Bound the scan: enough for ~64 nested frames, small enough to stay
     * fast in a fault path. */
    limit = a + 4096;
    if (limit > hi) limit = hi;

    /*
     * FIXED (v4.7.3): never dereference an address that is not mapped.
     *
     * The 2026-10-30 audit caught a panic inside the panic handler: the NVMe
     * BAR fault was reported, then this scan walked a stack range whose
     * pages were not present and took a second #PF at CR2=0xffc8000 (which
     * then recursed).  A crash dump that crashes is worse than none: skip
     * to the next page when the current one is not present.
     */
    uint64_t scan_cr3;
    asm volatile ("mov %%cr3, %0" : "=r"(scan_cr3));
    for (; a + 8 <= limit && count < max_out; a += 8) {
        /* FIXED (v4.11.0): AUDIT-P2-4 — lock-free page walk. */
        uint64_t pte = panic_pte_nolock(scan_cr3, a & ~(uint64_t)0xFFF);
        if (!(pte & PTE_PRESENT)) {
            a = (a & ~(uint64_t)0xFFF) + 0xFF8;   /* jump to the next page */
            continue;
        }
        uint64_t v = *(volatile uint64_t *)(uintptr_t)a;
        if (v >= text_lo && v < text_hi) {
            out[count++] = v;
        }
    }
    if (lo_out) *lo_out = lo;
    if (hi_out) *hi_out = hi;
    return count;
}

/* ================================================================
 * V-07: serial panic dump
 * ================================================================ */
static void panic_dump_gpr_lines(uint64_t rax, uint64_t rbx, uint64_t rcx,
                                 uint64_t rdx, uint64_t rsi, uint64_t rdi,
                                 uint64_t rbp, uint64_t r8, uint64_t r9,
                                 uint64_t r10, uint64_t r11, uint64_t r12,
                                 uint64_t r13, uint64_t r14, uint64_t r15) {
    line_reset();
    line_str("RAX="); line_hex(rax);
    line_str(" RBX="); line_hex(rbx);
    line_str(" RCX="); line_hex(rcx);
    line_str(" RDX="); line_hex(rdx);
    line_end();
    line_reset();
    line_str("RSI="); line_hex(rsi);
    line_str(" RDI="); line_hex(rdi);
    line_str(" RBP="); line_hex(rbp);
    line_str(" R8 ="); line_hex(r8);
    line_end();
    line_reset();
    line_str("R9 ="); line_hex(r9);
    line_str(" R10="); line_hex(r10);
    line_str(" R11="); line_hex(r11);
    line_str(" R12="); line_hex(r12);
    line_end();
    line_reset();
    line_str("R13="); line_hex(r13);
    line_str(" R14="); line_hex(r14);
    line_str(" R15="); line_hex(r15);
    line_end();
}

static void panic_dump_serial(void) {
    struct panic_snapshot *s = &g_snapshot;

    line_reset();
    line_str("--- register dump (serial, lock-free) ---");
    line_end();

    if (s->has_frame) {
        struct panic_frame *f = &s->frame;

        line_reset();
        line_str("VEC="); line_dec((int)f->vector);
        line_str(" ERR="); line_hex(f->error_code);
        line_str(" CS="); line_hex(f->cs);
        line_str(" RFLAGS="); line_hex(f->rflags);
        line_end();

        line_reset();
        line_str("RIP="); line_hex(f->rip);
        line_str(" RSP="); line_hex(f->rsp);
        line_str(" SS="); line_hex(f->ss);
        line_end();

        panic_dump_gpr_lines(f->rax, f->rbx, f->rcx, f->rdx, f->rsi, f->rdi,
                             f->rbp, f->r8, f->r9, f->r10, f->r11, f->r12,
                             f->r13, f->r14, f->r15);

        line_reset();
        line_str("CR2="); line_hex(f->cr2);
        if (f->vector == 14) {
            line_str(" (fresh: sampled at #PF entry)");
        } else {
            line_str(" (possibly stale: only a #PF updates CR2)");
        }
        line_end();

        line_reset();
        line_str("CR3="); line_hex(f->cr3);
        line_end();
    } else {
        line_reset();
        line_str("NO CPU FAULT FRAME: panic-entry snapshot follows");
        line_end();

        line_reset();
        line_str("RIP(caller)="); line_hex(s->rip);
        line_str(" CS="); line_hex(s->cs);
        line_str(" RFLAGS="); line_hex(s->rflags);
        line_str(" RSP="); line_hex(s->rsp);
        line_end();

        panic_dump_gpr_lines(s->rax, s->rbx, s->rcx, s->rdx, s->rsi, s->rdi,
                             s->rbp, s->r8, s->r9, s->r10, s->r11, s->r12,
                             s->r13, s->r14, s->r15);

        line_reset();
        line_str("CR2="); line_hex(s->cr2);
        line_str(" (possibly stale: sampled at panic entry)");
        line_end();

        line_reset();
        line_str("CR3="); line_hex(s->cr3);
        line_end();
    }

    /* The panic entry state is always shown for comparison: it is what a
     * core inspector would see at the panic() call, not at the fault. */
    line_reset();
    line_str("PANIC-ENTRY: caller_rip="); line_hex(s->rip);
    line_str(" rsp="); line_hex(s->rsp);
    line_end();
    line_reset();
    line_str("PANIC-ENTRY: cr2="); line_hex(s->cr2);
    line_str(" cr3="); line_hex(s->cr3);
    line_end();
    line_reset();
    line_str("CR0="); line_hex(s->cr0);
    line_str(" CR4="); line_hex(s->cr4);
    line_end();
}

static void panic_dump_stack_serial(void) {
    uint64_t addrs[10];
    uint64_t lo = 0, hi = 0;
    int n = panic_scan_stack(addrs, (int)(sizeof(addrs) / sizeof(addrs[0])),
                             &lo, &hi);

    if (!lo) {
        line_reset();
        line_str("--- stack scan skipped: kernel stack bounds unknown ---");
        line_end();
        return;
    }

    line_reset();
    line_str("--- stack scan (candidate return addresses; RBP chain is not");
    line_end();
    line_reset();
    line_str("    available: the kernel is built -O2, i.e. -fomit-frame-pointer) ---");
    line_end();

    line_reset();
    line_str("stack window "); line_hex(lo);
    line_str(" .. "); line_hex(hi);
    line_end();

    for (int i = 0; i < n; ++i) {
        line_reset();
        line_str("  #"); line_dec(i);
        line_str(" "); line_hex(addrs[i]);
        line_end();
    }
    if (n == 0) {
        line_reset();
        line_str("  (no kernel .text addresses in the scanned window)");
        line_end();
    }
}

static void panic_crash_dump(const char *msg) {
    line_reset();
    line_str("========================================");
    line_end();
    line_reset();
    line_str("KERNEL PANIC: ");
    line_str(msg ? msg : "(no message)");
    line_end();
    line_reset();
    line_str("========================================");
    line_end();

    panic_dump_serial();
    panic_dump_stack_serial();

    line_reset();
    line_str("========================================");
    line_end();
    line_reset();
    line_str("System halted. Power cycle to reboot.");
    line_end();
    line_reset();
    line_str("========================================");
    line_end();
}

/* ================================================================
 * FIXED (v4.4.3): P2-2.3 — Crash dump persistence to /tmp/crash.dmp
 *
 * Opt-in only (AURORA_PANIC_DISK_DUMP): panic() must not touch the VFS,
 * because the VFS may be the thing that panicked.  The panic path calls
 * the lock-free serial dump unconditionally; this helper is available for
 * controlled debugging and only reads the frozen snapshot (never live CPU
 * state, never a captured pointer).
 * ================================================================ */
#define CRASH_DUMP_MAX_SIZE (64 * 1024)

static char g_crash_dump_buf[CRASH_DUMP_MAX_SIZE];
static int g_crash_dump_len = 0;

static void crash_dump_append(const char *str) {
    if (!str) return;
    int slen = (int)strlen(str);
    if (g_crash_dump_len + slen >= CRASH_DUMP_MAX_SIZE - 1) return;
    memcpy(g_crash_dump_buf + g_crash_dump_len, str, (size_t)slen);
    g_crash_dump_len += slen;
    g_crash_dump_buf[g_crash_dump_len] = '\0';
}

void crash_dump_write_to_disk(const char *reason) {
    struct panic_snapshot *s = &g_snapshot;
    char line[192];
    uint64_t addrs[10];
    uint64_t lo = 0, hi = 0;

    /* No panic has happened yet (e.g. called from another diagnostic
     * path): take a snapshot so the dump still carries real data. */
    if (!g_snapshot_valid) panic_capture_snapshot(0);

    g_crash_dump_len = 0;
    g_crash_dump_buf[0] = '\0';

    crash_dump_append("=== AURORAOS CRASH DUMP ===\n");
    snprintf(line, sizeof(line), "Reason: %s\n", reason ? reason : "(none)");
    crash_dump_append(line);
    snprintf(line, sizeof(line), "Version: %s\n", AURORAOS_VERSION);
    crash_dump_append(line);
    snprintf(line, sizeof(line), "Build: %s %s\n", BUILD_DATE, BUILD_TIME);
    crash_dump_append(line);
    crash_dump_append("\n");

    crash_dump_append("--- Registers (frozen at panic/fault entry) ---\n");
    if (s->has_frame) {
        struct panic_frame *f = &s->frame;
        snprintf(line, sizeof(line), "vector: 0x%llx  error: 0x%llx\n",
                 (unsigned long long)f->vector, (unsigned long long)f->error_code);
        crash_dump_append(line);
        snprintf(line, sizeof(line), "RIP: 0x%llx  CS: 0x%llx  RFLAGS: 0x%llx\n",
                 (unsigned long long)f->rip, (unsigned long long)f->cs,
                 (unsigned long long)f->rflags);
        crash_dump_append(line);
        snprintf(line, sizeof(line), "RSP: 0x%llx  SS: 0x%llx\n",
                 (unsigned long long)f->rsp, (unsigned long long)f->ss);
        crash_dump_append(line);
        snprintf(line, sizeof(line),
                 "RAX: 0x%llx RBX: 0x%llx RCX: 0x%llx RDX: 0x%llx\n",
                 (unsigned long long)f->rax, (unsigned long long)f->rbx,
                 (unsigned long long)f->rcx, (unsigned long long)f->rdx);
        crash_dump_append(line);
        snprintf(line, sizeof(line),
                 "RSI: 0x%llx RDI: 0x%llx RBP: 0x%llx R8:  0x%llx\n",
                 (unsigned long long)f->rsi, (unsigned long long)f->rdi,
                 (unsigned long long)f->rbp, (unsigned long long)f->r8);
        crash_dump_append(line);
        snprintf(line, sizeof(line),
                 "R9:  0x%llx R10: 0x%llx R11: 0x%llx R12: 0x%llx\n",
                 (unsigned long long)f->r9, (unsigned long long)f->r10,
                 (unsigned long long)f->r11, (unsigned long long)f->r12);
        crash_dump_append(line);
        snprintf(line, sizeof(line),
                 "R13: 0x%llx R14: 0x%llx R15: 0x%llx\n",
                 (unsigned long long)f->r13, (unsigned long long)f->r14,
                 (unsigned long long)f->r15);
        crash_dump_append(line);
        snprintf(line, sizeof(line), "CR2: 0x%llx (%s)\n",
                 (unsigned long long)f->cr2,
                 (f->vector == 14) ? "fresh, #PF fault address"
                                   : "possibly stale, vector is not #PF");
        crash_dump_append(line);
        snprintf(line, sizeof(line), "CR3: 0x%llx\n", (unsigned long long)f->cr3);
        crash_dump_append(line);
    } else {
        snprintf(line, sizeof(line), "RIP(caller): 0x%llx  CS: 0x%llx\n",
                 (unsigned long long)s->rip, (unsigned long long)s->cs);
        crash_dump_append(line);
        snprintf(line, sizeof(line), "RSP: 0x%llx  RFLAGS: 0x%llx\n",
                 (unsigned long long)s->rsp, (unsigned long long)s->rflags);
        crash_dump_append(line);
        snprintf(line, sizeof(line),
                 "RAX: 0x%llx RBX: 0x%llx RCX: 0x%llx RDX: 0x%llx\n",
                 (unsigned long long)s->rax, (unsigned long long)s->rbx,
                 (unsigned long long)s->rcx, (unsigned long long)s->rdx);
        crash_dump_append(line);
        snprintf(line, sizeof(line),
                 "RSI: 0x%llx RDI: 0x%llx RBP: 0x%llx R8:  0x%llx\n",
                 (unsigned long long)s->rsi, (unsigned long long)s->rdi,
                 (unsigned long long)s->rbp, (unsigned long long)s->r8);
        crash_dump_append(line);
        snprintf(line, sizeof(line),
                 "R9:  0x%llx R10: 0x%llx R11: 0x%llx R12: 0x%llx\n",
                 (unsigned long long)s->r9, (unsigned long long)s->r10,
                 (unsigned long long)s->r11, (unsigned long long)s->r12);
        crash_dump_append(line);
        snprintf(line, sizeof(line),
                 "R13: 0x%llx R14: 0x%llx R15: 0x%llx\n",
                 (unsigned long long)s->r13, (unsigned long long)s->r14,
                 (unsigned long long)s->r15);
        crash_dump_append(line);
        snprintf(line, sizeof(line), "CR2: 0x%llx (possibly stale, panic-entry sample)\n",
                 (unsigned long long)s->cr2);
        crash_dump_append(line);
        snprintf(line, sizeof(line), "CR3: 0x%llx\n", (unsigned long long)s->cr3);
        crash_dump_append(line);
    }

    /* Bounded, validated stack scan (same helper as the serial dump). */
    crash_dump_append("\n--- Stack Scan (candidate return addresses) ---\n");
    {
        int n = panic_scan_stack(addrs, (int)(sizeof(addrs) / sizeof(addrs[0])),
                                 &lo, &hi);
        if (lo) {
            snprintf(line, sizeof(line), "window: 0x%llx .. 0x%llx\n",
                     (unsigned long long)lo, (unsigned long long)hi);
            crash_dump_append(line);
            for (int i = 0; i < n; ++i) {
                snprintf(line, sizeof(line), "  #%d: 0x%llx\n", i,
                         (unsigned long long)addrs[i]);
                crash_dump_append(line);
            }
        } else {
            crash_dump_append("(kernel stack bounds unknown)\n");
        }
    }

    /* Selftest results (plain globals, safe to read) */
    crash_dump_append("\n--- Selftest Results ---\n");
    {
        int total, passed, failed;
        selftest_get_summary(&total, &passed, &failed);
        snprintf(line, sizeof(line), "Total: %d, Passed: %d, Failed: %d\n",
                 total, passed, failed);
        crash_dump_append(line);
    }

    crash_dump_append("\n=== END OF CRASH DUMP ===\n");

    /* Try to write to /tmp/crash.dmp.  Best effort: if the VFS is the
     * thing that panicked this may block, but the serial dump above has
     * already been emitted. */
    struct file *fd = vfs_open("/tmp/crash.dmp", O_CREAT | O_WRONLY | O_TRUNC);  /* FIXED (v4.13.0): P3 #3 — no trailing stale bytes */
    if (fd) {
        vfs_write(fd, g_crash_dump_buf, g_crash_dump_len);
        vfs_close(fd);
        log_trace("panic: crash dump written to /tmp/crash.dmp (%d bytes)\n",
                  g_crash_dump_len);
    } else {
        log_trace("panic: could not open /tmp/crash.dmp (serial dump above is complete)\n");
    }
}

/* ================================================================
 * Visual panic screen helpers
 * ================================================================ */
static void reg_line(const char *name, uint64_t val) {
    console_write_ansi(PANIC_LABEL_FG);
    console_write(PANIC_LABEL_PREFIX);
    console_write_ansi(FG_WHITE);
    console_write(name);
    console_write(": ");
    console_write_ansi(PANIC_VALUE_FG);
    console_write("0x");
    {
        char hex[17];
        uitoa_hex(val, hex, sizeof(hex));
        console_write(hex);
    }
}

/* ================================================================
 * panic() — Emergency display
 * ================================================================ */
/* FIXED (v4.3.0): NEW-22 PANIC-RECURSE — prevent infinite recursion
 * if panic() is called again from within a panic handler. */
static int panicking = 0;

/* ================================================================
 * FIXED (v4.6.0): RPT-§15.3 — persistent panic-loop breaker.
 *
 * The old counter lived in .bss, so every reboot reset it to zero: the
 * "halt after 3 panics" rule could never fire and a boot-time panic
 * produced an endless reboot loop.  The count now lives in CMOS RTC
 * NVRAM (bytes 0x50..0x52, which the RTC driver does not use), protected
 * by a magic value and an XOR checksum, so uninitialised or corrupted
 * NVRAM reads as "0 panics" rather than as a random huge value.  CMOS
 * NVRAM survives a CPU reset / power cycle while the RTC battery holds.
 *
 * Policy: the default is to HALT, exactly as the screen says.
 * `panic=reboot` on the kernel command line opts into automatic reboot;
 * even then the machine halts after PANIC_MAX_REBOOTS panics that were
 * not separated by a successful boot (panic_reset_boot_count()).
 * ================================================================ */
#define PANIC_CMOS_BASE     0x50
#define PANIC_CMOS_MAGIC    0x5A
#define PANIC_MAX_REBOOTS   3

static uint8_t cmos_read_byte(uint8_t reg) {
    outb(0x70, (uint8_t)(0x80 | reg));   /* NMI disabled while addressing */
    return inb(0x71);
}
static void cmos_write_byte(uint8_t reg, uint8_t val) {
    outb(0x70, (uint8_t)(0x80 | reg));
    outb(0x71, val);
}

static int panic_persistent_count(void) {
    uint8_t magic = cmos_read_byte(PANIC_CMOS_BASE);
    uint8_t count = cmos_read_byte(PANIC_CMOS_BASE + 1);
    uint8_t check = cmos_read_byte(PANIC_CMOS_BASE + 2);
    if (magic != PANIC_CMOS_MAGIC) return 0;
    if ((uint8_t)(magic ^ count ^ 0xA5) != check) return 0;
    return (int)count;
}

static void panic_set_persistent_count(int count) {
    if (count < 0) count = 0;
    if (count > 250) count = 250;
    cmos_write_byte(PANIC_CMOS_BASE, PANIC_CMOS_MAGIC);
    cmos_write_byte(PANIC_CMOS_BASE + 1, (uint8_t)count);
    cmos_write_byte(PANIC_CMOS_BASE + 2,
                   (uint8_t)(PANIC_CMOS_MAGIC ^ (uint8_t)count ^ 0xA5));
}

static int g_auto_reboot = 0;   /* set from the panic=reboot cmdline option */

int panic_get_boot_count(void) {
    return panic_persistent_count();
}

void panic_reset_boot_count(void) {
    /* Only clear a counter that is ours: do not scribble over NVRAM that
     * firmware or a user tool may own. */
    if (cmos_read_byte(PANIC_CMOS_BASE) == PANIC_CMOS_MAGIC) {
        panic_set_persistent_count(0);
    }
}

static int panic_auto_reboot_enabled(void) {
    const char *v = cmdline_get_option("panic");
    if (!v) return 0;
    static const char want[] = "reboot";
    for (int i = 0; want[i]; i++) {
        if (v[i] != want[i]) return 0;
    }
    return 1;
}

/* Wait (bounded) until the UART has shifted everything out, then keep the
 * machine alive long enough for a human or a logger to read the dump
 * before a reset.  Deliberately timer-free: the timer may be the thing
 * that crashed. */
static void panic_serial_drain_and_delay(void) {
    for (int i = 0; i < 1000000; i++) {
        if (inb(0x3F8 + 5) & 0x40) break;   /* TEMT: transmitter empty */
        asm volatile ("pause" ::: "memory");
    }
    for (volatile uint32_t i = 0; i < 50000000u; i++) asm volatile ("pause");
}

/* FIXED (v4.6.0): RPT-§15.3 — one formatter for both the serial dump and
 * the on-screen message.  The old code carried two ~60-line copies of the
 * loop that had already drifted apart.  Supports the conversions used by
 * panic()/assert() call sites: %s %c %d %i %u %x %X %p with optional
 * h/hh/l/ll/z modifiers; width/precision/flags are parsed and ignored so
 * va_arg never desyncs. */
static int panic_format(char *out, int cap, const char *fmt, va_list ap) {
    int n = 0;
    const char *p = fmt;
    while (*p && n < cap - 1) {
        if (*p != '%') { out[n++] = *p++; continue; }
        p++;
        if (*p == '%') { out[n++] = '%'; p++; continue; }
        while (*p == '-' || *p == '+' || *p == ' ' || *p == '#' || *p == '0')
            p++;
        while (*p >= '0' && *p <= '9') p++;
        if (*p == '.') { p++; while (*p >= '0' && *p <= '9') p++; }
        int long_mod = 0;
        while (*p == 'l' || *p == 'z') { long_mod++; p++; }
        if (long_mod > 2) long_mod = 2;
        if (*p == 'h') { p++; if (*p == 'h') p++; }
        char c = *p;
        if (c) p++;

        char tmp[24];
        int tn = 0;
        if (c == 's') {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            while (*s && n < cap - 1) out[n++] = *s++;
            continue;
        }
        if (c == 'c') { out[n++] = (char)va_arg(ap, int); continue; }
        if (c == 'd' || c == 'i') {
            int64_t v;
            if (long_mod == 2)      v = va_arg(ap, long long);
            else if (long_mod == 1) v = va_arg(ap, long);
            else                    v = va_arg(ap, int);
            uint64_t uv = (v < 0) ? (uint64_t)(-(v + 1)) + 1ULL : (uint64_t)v;
            if (v < 0 && n < cap - 1) out[n++] = '-';
            if (uv == 0) tmp[tn++] = '0';
            while (uv && tn < 22) { tmp[tn++] = (char)('0' + uv % 10); uv /= 10; }
            while (tn > 0 && n < cap - 1) out[n++] = tmp[--tn];
            continue;
        }
        if (c == 'u' || c == 'x' || c == 'X' || c == 'p') {
            uint64_t v;
            if (c == 'p') v = (uint64_t)(uintptr_t)va_arg(ap, void *);
            else if (long_mod == 2) v = va_arg(ap, unsigned long long);
            else if (long_mod == 1) v = va_arg(ap, unsigned long);
            else                    v = va_arg(ap, unsigned int);
            /* Historical panic() convention (relied on by exception.c):
             * %x and %p print their own "0x" prefix, so format strings
             * must not add one.  Keep that behaviour. */
            if ((c == 'p' || c == 'x' || c == 'X') && n < cap - 2) {
                out[n++] = '0';
                out[n++] = 'x';
            }
            if (v == 0) tmp[tn++] = '0';
            const char *hexd = (c == 'X') ? "0123456789ABCDEF"
                                          : "0123456789abcdef";
            while (v && tn < 22) {
                if (c == 'u') { tmp[tn++] = (char)('0' + v % 10); v /= 10; }
                else { tmp[tn++] = hexd[v & 0xF]; v >>= 4; }
            }
            while (tn > 0 && n < cap - 1) out[n++] = tmp[--tn];
            continue;
        }
        /* Unknown conversion: echo it literally. */
        if (n < cap - 2) { out[n++] = '%'; out[n++] = c; }
    }
    out[n] = '\0';
    return n;
}

/*
 * panic_raw_banner - lock-free COM1 writer used before any other output.
 *
 * A panic can happen while the console/serial path holds a lock or while the
 * interrupt controller is in an unknown state; the regular printer then
 * produces nothing useful (observed on an intermittent exception that left
 * only a partial register dump over serial).  This routine talks to the
 * 16550 directly with polled output: no locks, no formatting, no interrupts.
 */
void panic_raw_banner(const char *tag, uint64_t a, uint64_t b,
                      uint64_t c, uint64_t d) {
    static const char hexdig[] = "0123456789abcdef";
    uint64_t vals[4];
    vals[0] = a; vals[1] = b; vals[2] = c; vals[3] = d;

    /*
     * 串口忙等必须有界。
     *
     * 旧代码是 `while ((inb(0x3FD) & 0x20) == 0) { }` —— 没有任何超时。
     * 一旦 UART 不响应（或被前面的内存破坏波及），panic 的第一行输出就
     * 永久卡住：串口上一个字节都看不到，只剩后续的页表 dump，
     * 现场完全丢失。这里每个字符最多等 200000 次轮询，超时就放弃。
     */
    for (const char *p = tag; p && *p; p++) {
        int ready = 0;
        for (int spin = 0; spin < 200000; spin++) {
            if (inb(0x3FD) & 0x20) { ready = 1; break; }
        }
        if (!ready) return;          /* UART 不响应：放弃，别把 panic 变成死锁 */
        outb(0x3F8, (uint8_t)*p);
    }
    for (int i = 0; i < 4; i++) {
        char buf[20];
        buf[0] = ' ';
        buf[1] = '0';
        buf[2] = 'x';
        for (int k = 0; k < 16; k++) {
            buf[3 + k] = hexdig[(vals[i] >> (60 - 4 * k)) & 0xF];
        }
        buf[19] = '\n';
        for (int k = 0; k < 20; k++) {
            int ready = 0;
            for (int spin = 0; spin < 200000; spin++) {
                if (inb(0x3FD) & 0x20) { ready = 1; break; }
            }
            if (!ready) return;
            outb(0x3F8, (uint8_t)buf[k]);
        }
    }
}

void panic(const char *fmt, ...) {
    /* FIXED (v4.6.0): RPT-§15.3 — every panic increments the persistent
     * counter BEFORE any output, including nested panics.  A successful
     * boot clears it again (panic_reset_boot_count from main.c, after the
     * boot sequence completed). */
    int panic_count = panic_persistent_count() + 1;
    /* Raw banner first: survives any later deadlock in the output path. */
    panic_raw_banner("\n[[PANIC]] caller",
                     (uint64_t)(uintptr_t)__builtin_return_address(0), 0, 0, 0);
    panic_set_persistent_count(panic_count);
    g_auto_reboot = panic_auto_reboot_enabled();

    /* If already panicking, just halt to avoid infinite recursion. */
    if (__sync_fetch_and_add(&panicking, 1) > 0) {
        while (1) __asm__ volatile("cli; hlt");
    }

    asm volatile ("cli");

    /*
     * V-07 STEP 1: freeze the crash context and put the complete,
     * lock-free dump on the serial port BEFORE formatting/printing
     * anything that could take a lock, fault or touch the VFS.
     */
    {
        uint64_t caller_rip =
            (uint64_t)(uintptr_t)__builtin_extract_return_addr(
                __builtin_return_address(0));
        panic_capture_snapshot(caller_rip);
    }

    if (!fmt) fmt = "(null format)";

    /* FIXED (v4.6.0): RPT-§15.3 — single formatter shared by the serial
     * dump and the screen; see panic_format(). */
    char crash_msg[256];
    {
        va_list ap;
        va_start(ap, fmt);
        panic_format(crash_msg, (int)sizeof(crash_msg), fmt, ap);
        va_end(ap);
    }

    log_trace("panic: count=%d (CMOS NVRAM), auto_reboot=%d\n",
              panic_count, g_auto_reboot);

    /* V-07 STEP 2: the safe dump.  This is the only output that is
     * guaranteed to happen even if everything below deadlocks. */
    panic_crash_dump(crash_msg);

    /*
     * V-07 STEP 3: on-disk persistence is OPT-IN and disabled by default.
     *
     * panic_crash_dump() above has already printed everything through the
     * lock-free UART path.  Calling vfs_open()/vfs_write() from panic
     * context is exactly the kind of work V-07 warns about: the panic may
     * have happened inside the VFS (or while it held a lock), and a
     * synchronous VFS write can deadlock or fault, which used to make the
     * crash dump itself unreliable.  Define AURORA_PANIC_DISK_DUMP only
     * when debugging a code path known to panic outside the VFS.
     */
#ifdef AURORA_PANIC_DISK_DUMP
    crash_dump_write_to_disk(crash_msg);
#endif

    /* ---- Full red screen — emergency visual takeover ---- */
    console_set_bg(PANIC_BG);
    console_set_fg(PANIC_FG);
    console_clear();

    /* ---- Phase 1: Skull Art ---- */
    int skull_lines = 0;
    while (skull_alt[skull_lines]) skull_lines++;
    console_vcenter(skull_lines + 8);

    for (int i = 0; skull_alt[i]; ++i) {
        console_write_ansi(FG_WHITE);
        console_write_centered(skull_alt[i]);
        console_write_ansi(SGR_RESET);
        console_putc('\n');
    }

    /* ---- Phase 2: Title ---- */
    console_vpad(1);
    console_write_ansi(PANIC_TITLE_FG);
    console_write_centered("KERNEL PANIC");
    console_write_ansi(SGR_RESET);
    console_vpad(1);

    /* ---- Phase 3: Error Message ----
     * FIXED (v4.6.0): RPT-§15.3 — reuse the once-formatted crash message
     * instead of running a second, separately-drifted formatter over the
     * same va_list. */
    console_set_fg(PANIC_MSG_COLOR);
    console_write_centered(crash_msg);

    console_vpad(2);

    /* ---- Phase 4: Register Dump (4 columns) ----
     * Values come from the frozen fault frame when one was registered;
     * otherwise from the panic-entry snapshot.  No live CPU sampling here:
     * the serial dump above already carries the authoritative values. */
    {
        struct panic_frame disp;
        if (g_snapshot.has_frame) {
            disp = g_snapshot.frame;
        } else {
            disp.vector     = 0;
            disp.error_code = 0;
            disp.rip        = g_snapshot.rip;
            disp.cs         = g_snapshot.cs;
            disp.rflags     = g_snapshot.rflags;
            disp.rsp        = g_snapshot.rsp;
            disp.ss         = 0;
            disp.cr2        = g_snapshot.cr2;
            disp.cr3        = g_snapshot.cr3;
            disp.rax = g_snapshot.rax; disp.rbx = g_snapshot.rbx;
            disp.rcx = g_snapshot.rcx; disp.rdx = g_snapshot.rdx;
            disp.rsi = g_snapshot.rsi; disp.rdi = g_snapshot.rdi;
            disp.rbp = g_snapshot.rbp;
            disp.r8  = g_snapshot.r8;  disp.r9  = g_snapshot.r9;
            disp.r10 = g_snapshot.r10; disp.r11 = g_snapshot.r11;
            disp.r12 = g_snapshot.r12; disp.r13 = g_snapshot.r13;
            disp.r14 = g_snapshot.r14; disp.r15 = g_snapshot.r15;
        }

        console_set_fg(PANIC_FG);

        reg_line("RAX", disp.rax); console_write("  ");
        reg_line("RBX", disp.rbx); console_write("  ");
        reg_line("RCX", disp.rcx); console_write("  ");
        reg_line("RDX", disp.rdx); console_putc('\n');
        reg_line("RSI", disp.rsi); console_write("  ");
        reg_line("RDI", disp.rdi); console_write("  ");
        reg_line("RBP", disp.rbp); console_write("  ");
        reg_line("RSP", disp.rsp); console_putc('\n');
        reg_line("R8 ", disp.r8);  console_write("  ");
        reg_line("R9 ", disp.r9);  console_write("  ");
        reg_line("R10", disp.r10); console_write("  ");
        reg_line("R11", disp.r11); console_putc('\n');
        reg_line("R12", disp.r12); console_write("  ");
        reg_line("R13", disp.r13); console_write("  ");
        reg_line("R14", disp.r14); console_write("  ");
        reg_line("R15", disp.r15); console_putc('\n');
        reg_line("RIP", disp.rip); console_write("  ");
        reg_line("FLG", disp.rflags); console_write("  ");
        reg_line("CR2", disp.cr2); console_write("  ");
        reg_line("CR3", disp.cr3); console_putc('\n');
    }

    /* ---- Phase 4.5: Kernel Stack Trace ----
     * Bounded scan of the validated current kernel stack (see
     * panic_scan_stack).  Never dereferences a "frame pointer". */
    console_vpad(1);
    console_write_ansi(PANIC_TITLE_FG);
    console_write("     Stack Trace (candidate return addresses):");
    console_write_ansi(SGR_RESET);
    console_putc('\n');

    {
        uint64_t addrs[12];
        int n = panic_scan_stack(addrs, (int)(sizeof(addrs) / sizeof(addrs[0])),
                                 NULL, NULL);
        for (int i = 0; i < n; ++i) {
            console_write_ansi(PANIC_LABEL_FG);
            console_write("       #");
            {
                char dbuf[4];
                int dn = 0;
                int d = i;
                if (d == 0) { dbuf[0] = '0'; dn = 1; }
                else { while (d > 0 && dn < 3) { dbuf[dn++] = '0' + (d % 10); d /= 10; } }
                for (int k = dn - 1; k >= 0; --k) console_putc(dbuf[k]);
            }
            console_write("  ");
            console_write_ansi(PANIC_VALUE_FG);
            console_write("0x");
            {
                char hex[17];
                uitoa_hex(addrs[i], hex, sizeof(hex));
                console_write(hex);
            }
            console_write_ansi(SGR_RESET);
            console_putc('\n');
        }
        if (n == 0) {
            console_write("       (stack bounds unknown; scan skipped)\n");
        }
    }

    /* ---- Phase 5: Bottom Message ----
     * FIXED (v4.6.0): RPT-§15.3 — the text now describes what the kernel
     * will actually do.  The old screen always said "System halted" and
     * then reset the machine anyway (and its panic counter could never
     * reach the "3 panics" limit). */
    int cur_row;
    console_get_cursor(&cur_row, NULL);
    int remaining = console_get_rows() - cur_row - 2;
    for (int i = 0; i < remaining; ++i) console_putc('\n');

    int will_reboot = g_auto_reboot && (panic_count < PANIC_MAX_REBOOTS);
    console_write_ansi(PANIC_BOTTOM_FG);
    if (will_reboot) {
        console_write_centered("Rebooting (panic=reboot; reset #");
        console_write_itoa(panic_count);
        console_write("). Press Ctrl+Alt+Del to stop.");
    } else if (g_auto_reboot) {
        console_write_centered("Panic loop broken after 3 resets - system halted.");
    } else {
        console_write_centered("System halted. Press Ctrl+Alt+Del to restart.");
    }
    console_write_ansi(SGR_RESET);

    /* FIXED (v4.6.0): RPT-§15.3 — flush the UART and give the dump a
     * visible dwell time before any reset; the old 0.1-0.3 s pause could
     * truncate the serial output mid-line on QEMU TCG. */
    panic_serial_drain_and_delay();

    if (will_reboot) {
        log_trace("panic: rebooting (%d of %d consecutive panics)\n",
                  panic_count, PANIC_MAX_REBOOTS);
        /* Attempt ACPI reset (port 0x604), fallback to keyboard controller
         * reset (port 0x64), then triple fault as last resort. */
        outw(0x604, 0x2000);
        outb(0x64, 0xFE);
        asm volatile ("int $0");
    }

    /* FIXED (v4.3.5): BUG-NEW-02 — default HALT (or halt after the
     * reboot-loop limit).  The user can reset manually after reading the
     * dump. */
    log_trace("panic: halting (count=%d, auto_reboot=%d, max=%d)\n",
              panic_count, g_auto_reboot, PANIC_MAX_REBOOTS);
    for (;;) asm volatile ("cli; hlt");
}
