/*
 * kgdb.c - KGDB-style kernel debugger implementation (v4.2.6)
 *
 * Features:
 *   - Breakpoint engine (INT3, save/restore original byte)
 *   - Single-step via RFLAGS.TF
 *   - Register dump, memory hex dump, stack backtrace
 *   - Symbol resolution for function names
 *   - Interactive command parser
 */
#include "kgdb.h"
#include "console.h"
#include "include/kstdio.h"
#include "include/log.h"
#include "include/portio.h"
#include "mem.h"           /* FIXED (v4.5.0): P0-22 — kmalloc/kfree() */
#include "cmdline.h"       /* S2 (v4.8.0): `kgdb` boot option */
#include "pagetable.h"     /* S2: KERNEL_PHYS_MAX for safe RSP memory access */
#include "apic.h"          /* S2: I/O APIC route for the COM2 RX interrupt */
#include "include/selftest.h"  /* S2: kgdb_selftest() records checks */
#include <stdint.h>
#include <string.h>

/* KGDB (v4.6.0): non-blocking serial RX (print.c) for the IRQ-disabled
 * polled input path below. */
extern int serial_getc(void);

/* KGDB (v4.2.6) - Global debugger state */
static struct kgdb_state g_kgdb;

/* FIXED (v4.6.0): RPT-§15.5 — the exception frame of the stopped task.
 * The GDB RSP 'g'/'G'/'s' commands used to read/write the *stub's own*
 * registers (or nothing at all); they now operate on this frozen frame
 * while the debugger owns the CPU.  NULL when no exception context is
 * active (e.g. a software breakpoint request from the shell). */
static struct kgdb_exc_frame *g_active_frame = NULL;

/*
 * FIXED (v4.8.0): the #DB gate has IST=0, so a ring-0 #DB frame does not
 * contain the CPU-pushed RSP/SS slots (struct kgdb_exc_frame offsets 160/
 * 168).  Those words are live stack of the interrupted context — writing
 * them (as the old "normalise the frame" code did) corrupts the saved
 * return address and crashes the kernel when the interrupted function
 * returns.  The true interrupted RSP (and the ring-0 SS) are therefore
 * kept here and substituted by the register accessors instead.
 */
static uint64_t g_rsp_rsp_override = 0;
static uint64_t g_rsp_ss_override = 0;
static int      g_rsp_override_valid = 0;

/*
 * S2 (v4.8.0): the GDB RSP target lives at the end of this file.  It is
 * armed from kgdb_init() when the bootloader command line contains
 * `kgdb` / `kgdb=1`.
 */
static void kgdb_rsp_init_from_cmdline(void);

/* KGDB (v4.2.6) - Symbol table (simple static array) */
#define KGDB_MAX_SYMBOLS 256
static struct kgdb_sym g_symbols[KGDB_MAX_SYMBOLS];
static int g_symbol_count = 0;

/* KGDB (v4.2.6) - Stack bounds for backtrace termination */
static uint64_t g_stack_bottom = 0;
static uint64_t g_stack_top = 0;

/* ================================================================
 * KGDB (v4.2.6) - Initialization
 * ================================================================ */
void kgdb_init(void) {
    g_kgdb.bp_count = 0;
    g_kgdb.single_step = 0;
    g_kgdb.step_bp_addr = 0;
    g_kgdb.initialized = 1;
    g_kgdb.in_handler = 0;

    for (int i = 0; i < KGDB_MAX_BREAKPOINTS; i++) {
        g_kgdb.bps[i].active = 0;
        g_kgdb.bps[i].addr = 0;
        g_kgdb.bps[i].saved_byte = 0;
    }

    g_symbol_count = 0;

    /* KGDB (v4.2.6) - Estimate stack bounds from current RSP */
    uint64_t rsp_val;
    asm volatile ("mov %%rsp, %0" : "=r"(rsp_val));
    g_stack_bottom = rsp_val & ~0xFFFULL;        /* page-align down */
    g_stack_top = g_stack_bottom + 0x8000;        /* 32 KiB stack */

    console_write("\n[KGDB] Kernel debugger initialized\n");

    /*
     * S2 (v4.8.0): arm the GDB RSP stub when the bootloader command line
     * asks for it (`kgdb` / `kgdb=1`).  main.c calls kgdb_init() after
     * irq_init(), i.e. the IDT/PIC (and later the LAPIC/IOAPIC) are ready
     * and interrupts are enabled: the boot rendezvous polls the debug
     * UART, and after gdb continues, the rest of the boot runs with the
     * debugger armed (COM2 RX interrupt enabled).
     *
     * Without the cmdline option this is a no-op and the serial console
     * path is untouched.
     */
    kgdb_rsp_init_from_cmdline();
}

int kgdb_is_initialized(void) {
    return g_kgdb.initialized;
}

/* ================================================================
 * KGDB (v4.2.6) - Symbol table
 * ================================================================ */
void kgdb_symbol_register(const char *name, uint64_t addr) {
    /* FIXED (v4.2.7): BUG-KGDB-SYMBOL-FULL — When the symbol table is full,
     * log a warning instead of silently returning.  This helps diagnose
     * boot-time symbol registration issues. */
    if (g_symbol_count >= KGDB_MAX_SYMBOLS) {
        log_printf(LOG_LEVEL_WARN, "kgdb: symbol table full, cannot register %s\n", name);
        return;
    }
    g_symbols[g_symbol_count].name = name;
    g_symbols[g_symbol_count].addr = addr;
    g_symbol_count++;
}

/* FIXED (v4.2.7): BUG-KGDB-SYMBOL-LOOKUP — Linear search over up to
 * KGDB_MAX_SYMBOLS (256) entries.  This is O(n) per lookup, which is
 * acceptable for the current symbol table size.  If the symbol count
 * grows significantly, a hash table or binary search on a sorted
 * array should be added. */
const char *kgdb_lookup_symbol(uint64_t addr, uint64_t *offset) {
    const char *best_name = NULL;
    uint64_t best_addr = 0;

    for (int i = 0; i < g_symbol_count; i++) {
        if (g_symbols[i].addr <= addr && g_symbols[i].addr > best_addr) {
            best_addr = g_symbols[i].addr;
            best_name = g_symbols[i].name;
        }
    }

    if (best_name && offset) {
        *offset = addr - best_addr;
    }
    return best_name;
}

/* ================================================================
 * KGDB (v4.2.6) - Breakpoint engine
 * ================================================================ */
int kgdb_breakpoint_set(uint64_t addr) {
    /* FIXED (v4.13.0): AUDIT-P2-35 — breakpoints patch a byte at @addr; an
     * unvalidated address (typo'd console command, forged Z0 packet) caused
     * a ring-0 #PF -> whole-machine panic.  Only the identity-mapped kernel
     * image window is writable via this path (mirrors kgdb_rsp_addr_ok). */
    if (addr < 0x1000ULL || addr >= KERNEL_PHYS_MAX) return -1;

    if (g_kgdb.bp_count >= KGDB_MAX_BREAKPOINTS) return -1;

    /* Check for duplicate */
    for (int i = 0; i < KGDB_MAX_BREAKPOINTS; i++) {
        if (g_kgdb.bps[i].active && g_kgdb.bps[i].addr == addr) return 0;
    }

    /* Find empty slot */
    int slot = -1;
    for (int i = 0; i < KGDB_MAX_BREAKPOINTS; i++) {
        if (!g_kgdb.bps[i].active) { slot = i; break; }
    }
    if (slot < 0) return -1;

    /* FIXED (v4.2.7): BUG-KGDB-SMP-BP - SMP protection for breakpoint
     * modification.  Other CPUs may be executing the same address.
     * __sync_synchronize() provides a full memory barrier before and
     * after code modification.  bp_count is updated atomically.
     * NOTE: Full SMP safety requires pausing other CPUs (IPI) before
     * modifying code bytes; this is a best-effort fix for single-CPU
     * or cooperative multi-CPU environments. */
    uint8_t *ptr = (uint8_t *)addr;
    __sync_synchronize();
    g_kgdb.bps[slot].saved_byte = *ptr;
    *ptr = 0xCC;
    __sync_synchronize();

    g_kgdb.bps[slot].addr = addr;
    g_kgdb.bps[slot].active = 1;
    __sync_fetch_and_add(&g_kgdb.bp_count, 1);

    return 0;
}

int kgdb_breakpoint_clear(uint64_t addr) {
    /* FIXED (v4.13.0): AUDIT-P2-35 — reject out-of-window addresses. */
    if (addr < 0x1000ULL || addr >= KERNEL_PHYS_MAX) return -1;

    for (int i = 0; i < KGDB_MAX_BREAKPOINTS; i++) {
        if (g_kgdb.bps[i].active && g_kgdb.bps[i].addr == addr) {
            /* FIXED (v4.2.7): BUG-KGDB-SMP-BP - Restore original byte with
             * SMP protection.  See kgdb_breakpoint_set for details. */
            uint8_t *ptr = (uint8_t *)addr;
            __sync_synchronize();
            *ptr = g_kgdb.bps[i].saved_byte;
            __sync_synchronize();

            g_kgdb.bps[i].active = 0;
            g_kgdb.bps[i].addr = 0;
            g_kgdb.bps[i].saved_byte = 0;
            __sync_fetch_and_sub(&g_kgdb.bp_count, 1);
            return 0;
        }
    }
    return -1;
}

/* KGDB (v4.2.6) - Find breakpoint at address */
static int kgdb_find_bp(uint64_t addr) {
    for (int i = 0; i < KGDB_MAX_BREAKPOINTS; i++) {
        if (g_kgdb.bps[i].active && g_kgdb.bps[i].addr == addr) return i;
    }
    return -1;
}

/* ================================================================
 * KGDB (v4.2.6) - Single-step support
 * ================================================================ */
void kgdb_single_step_enable(void) {
    g_kgdb.single_step = 1;
}

void kgdb_single_step_disable(void) {
    g_kgdb.single_step = 0;
}

/* KGDB (v4.2.6) - Set TF bit in saved RFLAGS on the stack */
static void kgdb_set_tf(struct kgdb_exc_frame *frame) {
    frame->rflags |= (1ULL << 8);  /* TF = bit 8 */
}

/* KGDB (v4.2.6) - Clear TF bit in saved RFLAGS on the stack */
static void kgdb_clear_tf(struct kgdb_exc_frame *frame) {
    frame->rflags &= ~(1ULL << 8);
}

/* ================================================================
 * KGDB (v4.2.6) - Register dump
 * ================================================================ */
static void kgdb_print_regs(struct kgdb_exc_frame *frame) {
    console_write("\n--- Register Dump ---\n");

    char buf[32];
    const char *hex;

    #define KGDB_REG(name, val) do { \
        console_write("  " name ": 0x"); \
        hex = uitoa_hex(val, buf, sizeof(buf)); \
        console_write(hex); \
        console_write("\n"); \
    } while(0)

    KGDB_REG("RAX", frame->rax);
    KGDB_REG("RBX", frame->rbx);
    KGDB_REG("RCX", frame->rcx);
    KGDB_REG("RDX", frame->rdx);
    KGDB_REG("RSI", frame->rsi);
    KGDB_REG("RDI", frame->rdi);
    KGDB_REG("RBP", frame->rbp);
    KGDB_REG("RSP", frame->rsp);
    KGDB_REG("R8 ", frame->r8);
    KGDB_REG("R9 ", frame->r9);
    KGDB_REG("R10", frame->r10);
    KGDB_REG("R11", frame->r11);
    KGDB_REG("R12", frame->r12);
    KGDB_REG("R13", frame->r13);
    KGDB_REG("R14", frame->r14);
    KGDB_REG("R15", frame->r15);
    KGDB_REG("RIP", frame->rip);
    KGDB_REG("RFL", frame->rflags);
    KGDB_REG("CS ", frame->cs);
    KGDB_REG("SS ", frame->ss);

    #undef KGDB_REG

    /* KGDB (v4.2.6) - Show symbol for RIP */
    uint64_t offset;
    const char *sym = kgdb_lookup_symbol(frame->rip, &offset);
    if (sym) {
        console_write("  RIP is in ");
        console_write(sym);
        console_write("+0x");
        hex = uitoa_hex(offset, buf, sizeof(buf));
        console_write(hex);
        console_write("\n");
    }
}

/* ================================================================
 * KGDB (v4.2.6) - Code dump at RIP
 * ================================================================ */
/*
 * FIXED (v4.15.0): P3-15 — the text commands (m/hexdump, print_code,
 * backtrace) dereference addresses typed at the KGDB console without any
 * validation; a typo or a stale symbol address faulted inside ring 0 and
 * killed the debugger session (same missing check the RSP m/M handler
 * already had via kgdb_rsp_addr_ok).  Text commands are limited to the
 * identity-mapped kernel window [0x1000, KERNEL_PHYS_MAX).
 */
static int kgdb_rsp_addr_ok(uint64_t addr, uint64_t len);

static void kgdb_print_code(uint64_t rip) {
    console_write("\n--- Code at RIP ---\n  ");
    if (!kgdb_rsp_addr_ok(rip, 16)) {
        console_write("(address outside the mapped kernel window)\n");
        return;
    }
    char buf[16];
    for (int i = 0; i < 16; i++) {
        uint8_t byte = *((volatile uint8_t *)(rip + i));
        /* Convert byte to hex chars */
        uint8_t hi = (byte >> 4) & 0xF;
        uint8_t lo = byte & 0xF;
        buf[0] = (char)(hi < 10 ? '0' + hi : 'a' + hi - 10);
        buf[1] = (char)(lo < 10 ? '0' + lo : 'a' + lo - 10);
        buf[2] = ' ';
        buf[3] = '\0';
        console_write(buf);
        if (i == 7) {
            console_write(" ");
        }
    }
    console_write("\n");
}

/* ================================================================
 * KGDB (v4.2.6) - Memory hex dump
 * ================================================================ */
static void kgdb_hexdump(uint64_t addr, int count) {
    if (count <= 0 || count > 256) count = 256;
    if (!kgdb_rsp_addr_ok(addr, (uint64_t)count)) {
        console_write("  (address outside the mapped kernel window)\n");
        return;
    }

    char buf[32];
    const char *hex;

    for (int row = 0; row < count; row += 16) {
        /* Address */
        hex = uitoa_hex(addr + row, buf, sizeof(buf));
        console_write("  ");
        console_write(hex);
        console_write("  ");

        /* Hex bytes */
        for (int col = 0; col < 16 && (row + col) < count; col++) {
            if (col == 8) console_write(" ");
            uint8_t byte = *((volatile uint8_t *)(addr + row + col));
            uint8_t hi = (byte >> 4) & 0xF;
            uint8_t lo = byte & 0xF;
            buf[0] = (char)(hi < 10 ? '0' + hi : 'a' + hi - 10);
            buf[1] = (char)(lo < 10 ? '0' + lo : 'a' + lo - 10);
            buf[2] = ' ';
            buf[3] = '\0';
            console_write(buf);
        }

        /* ASCII */
        console_write(" |");
        for (int col = 0; col < 16 && (row + col) < count; col++) {
            uint8_t byte = *((volatile uint8_t *)(addr + row + col));
            char c = (byte >= 32 && byte < 127) ? (char)byte : '.';
            console_putc(c);
        }
        console_write("|\n");
    }
}

/* ================================================================
 * KGDB (v4.2.6) - Stack backtrace (walk RBP chain)
 * ================================================================ */
static void kgdb_backtrace(struct kgdb_exc_frame *frame) {
    console_write("\n--- Stack Backtrace ---\n");

    uint64_t rbp = frame->rbp;
    int depth = 0;
    const int max_depth = 32;

    char buf[32];
    const char *hex;

    while (rbp != 0 && depth < max_depth) {
        /* Check if RBP is within stack bounds.  FIXED (v4.15.0): P3-15 —
         * the frame reads [RBP] and [RBP+8], so require both words to be
         * inside the stack window (rbp < top alone let rbp+8 touch the
         * guard page above it). */
        if (rbp < g_stack_bottom || rbp + 16 > g_stack_top || (rbp & 7) != 0) {
            console_write("  (RBP out of stack range)\n");
            break;
        }

        /* Frame layout: [RBP] = previous RBP, [RBP+8] = return address */
        uint64_t prev_rbp = *((volatile uint64_t *)rbp);
        uint64_t ret_addr = *((volatile uint64_t *)(rbp + 8));

        if (ret_addr == 0) break;

        /* Print frame */
        hex = uitoa_hex(ret_addr, buf, sizeof(buf));
        console_write("  #");
        {
            char dbuf[8];
            itoa(depth, dbuf, sizeof(dbuf));
            console_write(dbuf);
        }
        console_write("  0x");
        console_write(hex);

        /* Symbol lookup */
        uint64_t offset;
        const char *sym = kgdb_lookup_symbol(ret_addr, &offset);
        if (sym) {
            console_write("  in ");
            console_write(sym);
            console_write("+0x");
            hex = uitoa_hex(offset, buf, sizeof(buf));
            console_write(hex);
        }

        console_write("\n");

        /* Validate next RBP */
        if (prev_rbp <= rbp) {
            console_write("  (RBP did not advance, stopping)\n");
            break;
        }

        rbp = prev_rbp;
        depth++;
    }

    if (depth == 0) {
        console_write("  (no frame chain found)\n");
    }
}

/* ================================================================
 * KGDB (v4.2.6) - Simple command-line input (polling with IRQ safety)
 *
 * FIXED (v4.2.7): BUG-KGDB-CLI-INPUT - Now enables interrupts (sti)
 * during polling so the keyboard IRQ handler can deliver keystrokes.
 * After input is received, cli() is called to return to the debugger's
 * interrupt-disabled context.
 * ================================================================ */
/* ================================================================
 * FIXED (v4.6.0): RPT-§15.5 — IRQ-disabled debugger input.
 *
 * The old kgdb_readline() executed `sti` and spun until the keyboard IRQ
 * had delivered a line.  When the breakpoint was hit inside a critical
 * section (or the fault path), enabling interrupts let every IRQ handler
 * run against locks the stopped frame still owns — an immediate
 * deadlock, i.e. the debugger made the crash unrecoverable.  Input is now
 * polled directly (16550 RX register + 8042 output buffer) with
 * interrupts disabled, which is the only safe thing to do in a stopped
 * exception context.  Shift is not tracked: the command grammar and hex
 * addresses are lowercase.
 * ================================================================ */
static int kgdb_scancode_to_ascii(uint8_t sc) {
    static const char row1[] = "1234567890-=\b";   /* 0x02..0x0E */
    static const char row2[] = "qwertyuiop[]\n";   /* 0x10..0x1C */
    static const char row3[] = "asdfghjkl;'`";     /* 0x1E..0x29 */
    static const char row4[] = "\\zxcvbnm,./";     /* 0x2B..0x35 */

    if (sc >= 0x02 && sc <= 0x0E) return (unsigned char)row1[sc - 0x02];
    if (sc >= 0x10 && sc <= 0x1C) return (unsigned char)row2[sc - 0x10];
    if (sc >= 0x1E && sc <= 0x29) return (unsigned char)row3[sc - 0x1E];
    if (sc >= 0x2B && sc <= 0x35) return (unsigned char)row4[sc - 0x2B];
    if (sc == 0x39) return ' ';
    return -2;   /* consumed, no printable character */
}

static int kgdb_poll_char(void) {
    int c = serial_getc();
    if (c >= 0) return c;
    if (inb(0x64) & 0x01) {           /* 8042 output buffer full */
        uint8_t sc = inb(0x60);
        if (sc & 0x80) return -2;     /* break code */
        return kgdb_scancode_to_ascii(sc);
    }
    return -1;                        /* no input pending */
}

static int kgdb_readline(char *buf, size_t bufsz) {
    if (!buf || bufsz == 0) return 0;
    console_write("\nkgdb> ");

    size_t len = 0;
    for (;;) {
        /* A line already assembled by the console editor (fed by the
         * idle loop before the exception happened) wins. */
        int got = console_getline(buf, bufsz);
        if (got > 0) return got;

        int c = kgdb_poll_char();
        if (c >= 0) {
            if (c == '\r') c = '\n';
            if (c == '\n') {
                buf[len] = '\0';
                console_putc('\n');
                return (int)len;
            }
            if (c == '\b' || c == 127) {
                if (len > 0) {
                    len--;
                    console_putc('\b');
                    console_putc(' ');
                    console_putc('\b');
                }
            } else if (c >= 32 && c < 127 && len + 1 < bufsz) {
                buf[len++] = (char)c;
                console_putc((char)c);
            }
        }
        /* Bounded delay: nothing else to do while interrupts are off. */
        for (volatile int i = 0; i < 20000; i++) {
            asm volatile ("" ::: "memory");
        }
    }
}

/* ================================================================
 * KGDB (v4.2.6) - Command parser
 * ================================================================ */
static int kgdb_parse_command(struct kgdb_exc_frame *frame, const char *cmd) {
    /* Skip leading whitespace */
    while (*cmd == ' ' || *cmd == '\t') cmd++;
    if (*cmd == '\0') return 0;  /* empty line, stay in debugger */

    /* KGDB (v4.2.6) - Help */
    if (cmd[0] == 'h' && (cmd[1] == ' ' || cmd[1] == '\0' ||
        (cmd[0] == 'h' && cmd[1] == 'e' && cmd[2] == 'l' && cmd[3] == 'p'))) {
        console_write("\nKGDB Commands:\n");
        console_write("  c / continue     - Resume execution\n");
        console_write("  s / step         - Single step (execute one instruction)\n");
        console_write("  r / regs         - Print all registers\n");
        console_write("  m <addr> [cnt]   - Hex dump memory (default 16 bytes)\n");
        console_write("  b <addr>         - Set breakpoint\n");
        console_write("  d <addr>         - Delete breakpoint\n");
        console_write("  bt / backtrace   - Stack backtrace (RBP chain)\n");
        console_write("  q / quit         - Resume execution\n");
        console_write("  h / help         - Show this help\n");
        return 0;
    }

    /* KGDB (v4.2.6) - Continue / Quit */
    if ((cmd[0] == 'c' && (cmd[1] == ' ' || cmd[1] == '\0')) ||
        (cmd[0] == 'q' && (cmd[1] == ' ' || cmd[1] == '\0'))) {
        return 1;  /* exit debugger, resume */
    }

    /* KGDB (v4.2.6) - Step */
    if (cmd[0] == 's' && (cmd[1] == ' ' || cmd[1] == '\0')) {
        kgdb_set_tf(frame);
        kgdb_single_step_enable();
        return 1;  /* exit debugger, single-step */
    }

    /* KGDB (v4.2.6) - Registers */
    if (cmd[0] == 'r' && (cmd[1] == ' ' || cmd[1] == '\0')) {
        kgdb_print_regs(frame);
        return 0;
    }

    /* KGDB (v4.2.6) - Backtrace */
    if (cmd[0] == 'b' && cmd[1] == 't' && (cmd[2] == ' ' || cmd[2] == '\0')) {
        kgdb_backtrace(frame);
        return 0;
    }

    /* KGDB (v4.2.6) - Memory dump */
    if (cmd[0] == 'm') {
        const char *p = cmd + 1;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\0') {
            /* Default: dump at RIP */
            kgdb_hexdump(frame->rip, 16);
            return 0;
        }
        /* Parse address */
        uint64_t addr = 0;
        while (*p && *p != ' ' && *p != '\t') {
            char c = *p;
            uint8_t nib = 0;
            if (c >= '0' && c <= '9') nib = (uint8_t)(c - '0');
            else if (c >= 'a' && c <= 'f') nib = (uint8_t)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') nib = (uint8_t)(c - 'A' + 10);
            else break;
            addr = (addr << 4) | nib;
            p++;
        }
        /* Parse count */
        while (*p == ' ' || *p == '\t') p++;
        int count = 16;
        if (*p) {
            count = 0;
            while (*p >= '0' && *p <= '9') {
                count = count * 10 + (int)(*p - '0');
                p++;
            }
            if (count <= 0) count = 16;
        }
        kgdb_hexdump(addr, count);
        return 0;
    }

    /* KGDB (v4.2.6) - Set breakpoint */
    if (cmd[0] == 'b' && cmd[1] != 't') {
        const char *p = cmd + 1;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\0') {
            console_write("  Usage: b <addr>\n");
            return 0;
        }
        uint64_t addr = 0;
        while (*p && *p != ' ' && *p != '\t') {
            char c = *p;
            uint8_t nib = 0;
            if (c >= '0' && c <= '9') nib = (uint8_t)(c - '0');
            else if (c >= 'a' && c <= 'f') nib = (uint8_t)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') nib = (uint8_t)(c - 'A' + 10);
            else break;
            addr = (addr << 4) | nib;
            p++;
        }
        if (kgdb_breakpoint_set(addr) == 0) {
            console_write("  Breakpoint set at 0x");
            char buf[32];
            console_write(uitoa_hex(addr, buf, sizeof(buf)));
            console_write("\n");
        } else {
            console_write("  Failed to set breakpoint\n");
        }
        return 0;
    }

    /* KGDB (v4.2.6) - Delete breakpoint */
    if (cmd[0] == 'd') {
        const char *p = cmd + 1;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\0') {
            console_write("  Usage: d <addr>\n");
            return 0;
        }
        uint64_t addr = 0;
        while (*p && *p != ' ' && *p != '\t') {
            char c = *p;
            uint8_t nib = 0;
            if (c >= '0' && c <= '9') nib = (uint8_t)(c - '0');
            else if (c >= 'a' && c <= 'f') nib = (uint8_t)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') nib = (uint8_t)(c - 'A' + 10);
            else break;
            addr = (addr << 4) | nib;
            p++;
        }
        if (kgdb_breakpoint_clear(addr) == 0) {
            console_write("  Breakpoint deleted at 0x");
            char buf[32];
            console_write(uitoa_hex(addr, buf, sizeof(buf)));
            console_write("\n");
        } else {
            console_write("  No breakpoint at that address\n");
        }
        return 0;
    }

    /* Unknown command */
    console_write("  Unknown command: ");
    console_write(cmd);
    console_write("\n  Type 'h' for help.\n");
    return 0;
}

/* ================================================================
 * KGDB (v4.2.6) - Command loop
 * ================================================================ */
static void kgdb_command_loop(struct kgdb_exc_frame *frame) {
    char buf[256];

    while (1) {
        int len = kgdb_readline(buf, sizeof(buf));
        if (len <= 0) continue;

        int exit_loop = kgdb_parse_command(frame, buf);
        if (exit_loop) break;
    }

    /* KGDB (v4.2.6) - iretq will restore RFLAGS (including IF) from the
     * saved frame, so we don't need to explicitly cli here. */
}

/* ================================================================
 * S2 (v4.8.0) — KGDB_RSP: real GDB Remote Serial Protocol target
 *
 * v4.2.7 shipped a complete-looking RSP state machine in this file
 * (kgdb_rsp_process_command / kgdb_handle_remote) that had ZERO callers:
 * no serial byte ever reached it, so a host gdb could not attach.  This
 * section wires it up for real.
 *
 * Transport
 *   The console mirror owns COM1 (0x3F8) and is polled by
 *   console_poll_serial().  RSP on the same wire would interleave console
 *   text into the protocol stream ('-' is the RSP NAK character, '$' starts
 *   a packet, so boot-log separators and prompts would corrupt the
 *   handshake), and it would force the console input path to be gated.
 *   The debugger therefore uses a dedicated 16550 at COM2 (0x2F8,
 *   115200 8N1) served by QEMU's second -serial chardev.  gdb talks to
 *   `-serial tcp:127.0.0.1:PORT,server=on,wait=off`; the console stays on
 *   the first -serial untouched.
 *
 * Attach flow (`kgdb` kernel cmdline option)
 *   kgdb_init() -> kgdb_rsp_init_from_cmdline(): probe COM2, print a
 *   "stub ready" line on the console, then poll COM2 for up to 10 s for
 *   gdb.  gdb's first bytes ($qSupported...) are answered from this
 *   polled rendezvous; the boot resumes when gdb sends 'c'/'s' (continue)
 *   or 'D' (detach).  If no gdb shows up in time the kernel prints a
 *   warning and continues booting with the stub armed, so gdb can attach
 *   later (Ctrl-C / any RSP packet breaks in at the next idle point).
 *
 * Running with the debugger armed
 *   COM2 RX interrupt (IRQ3 -> vector 0x23) drains the 16550 FIFO into a
 *   small ring buffer, so debugger bytes survive while the CPU is busy.
 *   kgdb_poll() (called from the idle loop) consumes that ring / polls the
 *   UART and enters a stop context on the current register state; this is
 *   what makes a late `target remote` and Ctrl-C break-in work.
 *
 * Stops
 *   INT3 (#BP, IST gate) and single-step (#DB) hand their frozen exception
 *   frame (struct kgdb_exc_frame) to the RSP stop loop.  gdb reads the
 *   frame with 'g'/'p', may write it with 'G'/'P', sets breakpoints with
 *   Z0/z0, single-steps with 's' and resumes with 'c'.  The stub
 *   implements the software-breakpoint step-over: on a Z0 hit the original
 *   byte is restored and the stop PC is the breakpoint address; 'c' then
 *   sets TF, re-executes the original instruction and silently re-inserts
 *   0xCC before continuing.  's' from a breakpoint stop does the same but
 *   reports the resulting #DB / S05 stop.  'D'/'k' restore every breakpoint
 *   byte and resume the interrupted frame (the kernel cannot be "killed").
 *
 * Register layout for the x86_64 `g` packet
 *   GDB's legacy (no target-description XML) amd64 register file is
 *   24 registers in this order:
 *     rax,rbx,rcx,rdx,rsi,rdi,rbp,rsp,r8..r15  (8 bytes each)
 *     rip (8), eflags (4), cs,ss,ds,es,fs,gs    (4 bytes each)
 *   totalling 164 bytes / 328 hex digits.  The old code packed 24 x 8
 *   bytes (192 bytes, wrong sizes), which GDB rejects; that is fixed here.
 * ================================================================ */

#define KGDB_UART_BASE          0x2F8   /* COM2 data port */
#define KGDB_UART_IRQ_VEC       0x23    /* master-PIC IRQ3 after remap */
#define KGDB_RSP_BUF_SIZE       1024
#define KGDB_RSP_NREGS          24      /* legacy amd64 register file */
#define KGDB_RSP_MAX_MEM        512     /* cap for one m/M packet body */
#define KGDB_RSP_PACKET_SIZE    400     /* advertised qSupported PacketSize */
#define KGDB_RX_RING_SIZE       512

/*
 * No-byte watchdog for a stop context.  rdtsc is used because a stop loop
 * runs with interrupts disabled (the timer cannot advance perf.uptime_ticks
 * there).  3e11 ticks is ~120 s at 2.5 GHz and ~300 s at 1 GHz: long enough
 * for a human at a gdb prompt, short enough that a debugger killed mid
 * session cannot wedge a bare-metal boot forever.
 */
#define KGDB_STOP_TIMEOUT_TSC   300000000000ULL

/* Runtime GDB-stub state. */
static int g_kgdb_armed = 0;          /* `kgdb` cmdline: stub enabled */
static int g_kgdb_uart_ready = 0;     /* COM2 initialised */
static int g_kgdb_attached = 0;       /* gdb has sent us RSP traffic */
static volatile int g_kgdb_in_stop = 0;

enum kgdb_resume_mode {
    KGDB_RESUME_NONE = 0,
    KGDB_RESUME_CONTINUE,
    KGDB_RESUME_STEP
};
static int g_rsp_resume_mode = KGDB_RESUME_NONE;

/* ================================================================
 * COM2 (16550) transport: polled TX/RX; the console stays on COM1.
 * ================================================================ */
static void kgdb_uart_putc(char c) {
    int timeout = 100000;
    while (!(inb(KGDB_UART_BASE + 5) & 0x20) && --timeout > 0) {
        asm volatile ("pause" ::: "memory");
    }
    if (timeout > 0) outb(KGDB_UART_BASE, (uint8_t)c);
}

static int kgdb_uart_getc(void) {
    if (inb(KGDB_UART_BASE + 5) & 0x01) {    /* LSR: data ready */
        return (int)inb(KGDB_UART_BASE);
    }
    return -1;
}

/* Initialise COM2 and probe it with the 16550 scratch register. */
static int kgdb_uart_init(void) {
    outb(KGDB_UART_BASE + 1, 0x00);   /* no interrupts yet */
    outb(KGDB_UART_BASE + 3, 0x80);   /* DLAB on */
    outb(KGDB_UART_BASE + 0, 0x01);   /* divisor 1 -> 115200 baud */
    outb(KGDB_UART_BASE + 1, 0x00);
    outb(KGDB_UART_BASE + 3, 0x03);   /* 8N1 */
    outb(KGDB_UART_BASE + 2, 0xC7);   /* FIFO enable + clear, 14-byte trigger */
    outb(KGDB_UART_BASE + 4, 0x0B);   /* DTR, RTS, OUT2 */

    outb(KGDB_UART_BASE + 7, 0xAA);   /* scratch register probe */
    if (inb(KGDB_UART_BASE + 7) != 0xAA) {
        outb(KGDB_UART_BASE + 7, 0x55);
        if (inb(KGDB_UART_BASE + 7) != 0x55) return 0;
    }
    return 1;
}

/* ================================================================
 * RX ring: producer = COM2 RX IRQ handler, consumer = kgdb_poll() /
 * stop loop.  Single producer/consumer, 32-bit index updates only.
 * ================================================================ */
static volatile unsigned int g_rx_head = 0;
static volatile unsigned int g_rx_tail = 0;
static volatile unsigned char g_rx_ring[KGDB_RX_RING_SIZE];
static volatile uint64_t g_rx_irq_bytes = 0;

/*
 * FIXED (v4.15.0): P3-14 — both indices are free-running counters; every
 * comparison must be modulo KGDB_RX_RING_SIZE.  g_rx_head was stored in
 * modulo form while g_rx_tail only grew: after 512 consumed bytes the
 * "tail == head" empty test and the "next == tail" full test compared
 * unrelated numbers, so the full check could never match again and the
 * producer overran the consumer's slot (and early on, a wrap could report
 * a non-empty ring as empty).
 */
static int kgdb_rx_ring_pop(unsigned char *out) {
    unsigned int tail = g_rx_tail;
    if ((tail % KGDB_RX_RING_SIZE) == g_rx_head) return 0;
    *out = g_rx_ring[tail % KGDB_RX_RING_SIZE];
    g_rx_tail = tail + 1;
    return 1;
}

static void kgdb_rx_ring_push(unsigned char c) {
    unsigned int head = g_rx_head;
    unsigned int next = (head + 1) % KGDB_RX_RING_SIZE;
    if (next == (g_rx_tail % KGDB_RX_RING_SIZE))
        return;                            /* full: drop (gdb retransmits) */
    g_rx_ring[head] = c;
    g_rx_head = next;
    g_rx_irq_bytes++;
}

/*
 * COM2 RX interrupt (IRQ3 -> vector 0x23).  Drains the FIFO into the ring
 * so debugger bytes are not lost while the CPU is executing a task; the
 * idle-loop kgdb_poll() consumes them.  Registered from irq.c; when the
 * stub is not armed the UART interrupt is disabled and this is never
 * entered, but the guard keeps it safe anyway.
 */
__attribute__((interrupt))
void kgdb_serial_irq(void *frame) {
    (void)frame;
    if (g_kgdb_armed && g_kgdb_uart_ready) {
        for (int i = 0; i < 64; i++) {
            int c = kgdb_uart_getc();
            if (c < 0) break;
            kgdb_rx_ring_push((unsigned char)c);
        }
    }
    lapic_eoi();
    outb(0x20, 0x20);       /* master-PIC EOI (harmless while masked) */
}

/* ================================================================
 * RSP output.  Normally bytes go to COM2.  kgdb_selftest() switches the
 * sink to a capture buffer so the RSP state machine can be exercised
 * offline (no wire traffic, no gdb connection needed).
 * ================================================================ */
#define KGDB_RSP_CAPTURE_SIZE   2048
static char g_rsp_capture[KGDB_RSP_CAPTURE_SIZE];
static int g_rsp_capture_len = 0;
static int g_rsp_capture_on = 0;

static void kgdb_rsp_out(char c) {
    if (g_rsp_capture_on) {
        if (g_rsp_capture_len < KGDB_RSP_CAPTURE_SIZE - 1) {
            g_rsp_capture[g_rsp_capture_len++] = c;
            g_rsp_capture[g_rsp_capture_len] = '\0';
        }
        return;
    }
    if (g_kgdb_uart_ready) kgdb_uart_putc(c);
}

/* ================================================================
 * Framing: nibble helpers, checksum, packet emit.
 * ================================================================ */
static char kgdb_rsp_nib_to_hex(uint8_t nib) {
    return (char)(nib < 10 ? '0' + nib : 'a' + (nib - 10));
}

static int kgdb_rsp_hex_to_nib(char c) {
    if (c >= '0' && c <= '9') return (int)(c - '0');
    if (c >= 'a' && c <= 'f') return (int)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (int)(c - 'A' + 10);
    return -1;
}

static uint8_t kgdb_rsp_checksum(const char *data, int len) {
    uint8_t sum = 0;
    for (int i = 0; i < len; i++) sum += (uint8_t)data[i];
    return sum;
}

static void kgdb_rsp_send(const char *data) {
    uint8_t csum = 0;
    kgdb_rsp_out('$');
    for (int i = 0; data[i] != '\0'; i++) {
        kgdb_rsp_out(data[i]);
        csum += (uint8_t)data[i];
    }
    kgdb_rsp_out('#');
    kgdb_rsp_out(kgdb_rsp_nib_to_hex((uint8_t)((csum >> 4) & 0xF)));
    kgdb_rsp_out(kgdb_rsp_nib_to_hex((uint8_t)(csum & 0xF)));
}

static void kgdb_rsp_send_ok(void) {
    kgdb_rsp_send("OK");
}

static void kgdb_rsp_send_error(uint8_t err) {
    char buf[4];
    buf[0] = 'E';
    buf[1] = kgdb_rsp_nib_to_hex((uint8_t)((err >> 4) & 0xF));
    buf[2] = kgdb_rsp_nib_to_hex((uint8_t)(err & 0xF));
    buf[3] = '\0';
    kgdb_rsp_send(buf);
}

/* ================================================================
 * Register file access (legacy amd64 numbering, see the layout note).
 * ================================================================ */
static void kgdb_capture_live_frame(struct kgdb_exc_frame *f) {
    memset(f, 0, sizeof(*f));
    asm volatile (
        "mov %%rax, %0\n"
        "mov %%rbx, %1\n"
        "mov %%rcx, %2\n"
        "mov %%rdx, %3\n"
        "mov %%rsi, %4\n"
        "mov %%rdi, %5\n"
        "mov %%rbp, %6\n"
        "mov %%rsp, %7\n"
        "mov %%r8,  %8\n"
        "mov %%r9,  %9\n"
        "mov %%r10, %10\n"
        "mov %%r11, %11\n"
        "mov %%r12, %12\n"
        "mov %%r13, %13\n"
        "mov %%r14, %14\n"
        "mov %%r15, %15\n"
        : "=m"(f->rax), "=m"(f->rbx), "=m"(f->rcx), "=m"(f->rdx),
          "=m"(f->rsi), "=m"(f->rdi), "=m"(f->rbp), "=m"(f->rsp),
          "=m"(f->r8),  "=m"(f->r9),  "=m"(f->r10), "=m"(f->r11),
          "=m"(f->r12), "=m"(f->r13), "=m"(f->r14), "=m"(f->r15)
        :
        : "memory"
    );
    asm volatile ("lea (%%rip), %0" : "=r"(f->rip));
    asm volatile ("pushfq\n\tpop %0" : "=r"(f->rflags) :: "memory");
    f->cs = 0x08;
    f->ss = 0x10;
}

static int kgdb_rsp_reg_bytes(int idx) {
    if (idx < 0 || idx >= KGDB_RSP_NREGS) return 0;
    if (idx <= 16) return 8;    /* 16 GPRs + RIP */
    return 4;                   /* EFLAGS + CS/SS/DS/ES/FS/GS selectors */
}

static uint64_t kgdb_rsp_reg_value(int idx) {
    struct kgdb_exc_frame live;
    const struct kgdb_exc_frame *f = g_active_frame;

    if (!f) {
        kgdb_capture_live_frame(&live);
        f = &live;
    }

    switch (idx) {    case 0:  return f->rax;
    case 1:  return f->rbx;
    case 2:  return f->rcx;
    case 3:  return f->rdx;
    case 4:  return f->rsi;
    case 5:  return f->rdi;
    case 6:  return f->rbp;
    case 7:
        return g_rsp_override_valid ? g_rsp_rsp_override : f->rsp;
    case 8:  return f->r8;
    case 9:  return f->r9;
    case 10: return f->r10;
    case 11: return f->r11;
    case 12: return f->r12;
    case 13: return f->r13;
    case 14: return f->r14;
    case 15: return f->r15;
    case 16: return f->rip;
    case 17: return f->rflags;
    case 18: return f->cs ? f->cs : 0x08;
    case 19:
        return g_rsp_override_valid ? g_rsp_ss_override
                                    : (f->ss ? f->ss : 0x10);
    case 20: case 21: case 22: case 23: return 0x10;  /* ds/es/fs/gs */
    default: return 0;
    }
}

static void kgdb_rsp_set_reg_value(int idx, uint64_t val) {
    struct kgdb_exc_frame *f = g_active_frame;
    if (!f) return;

    switch (idx) {
    case 0:  f->rax = val; break;
    case 1:  f->rbx = val; break;
    case 2:  f->rcx = val; break;
    case 3:  f->rdx = val; break;
    case 4:  f->rsi = val; break;
    case 5:  f->rdi = val; break;
    case 6:  f->rbp = val; break;
    case 7:
        if (g_rsp_override_valid) g_rsp_rsp_override = val;
        else f->rsp = val;
        break;
    case 8:  f->r8  = val; break;
    case 9:  f->r9  = val; break;
    case 10: f->r10 = val; break;
    case 11: f->r11 = val; break;
    case 12: f->r12 = val; break;
    case 13: f->r13 = val; break;
    case 14: f->r14 = val; break;
    case 15: f->r15 = val; break;
    case 16: f->rip = val; break;
    case 17: f->rflags = val; break;
    case 18: f->cs = val; break;
    case 19: f->ss = val; break;
    default: break;   /* ds/es/fs/gs are synthetic in this stub */
    }
}

static void kgdb_rsp_read_regs(char *out, int out_sz) {
    int pos = 0;
    for (int i = 0; i < KGDB_RSP_NREGS && pos < out_sz - 20; i++) {
        uint64_t val = kgdb_rsp_reg_value(i);
        int nb = kgdb_rsp_reg_bytes(i);
        for (int b = 0; b < nb; b++) {
            uint8_t byte = (uint8_t)(val & 0xFF);
            out[pos++] = kgdb_rsp_nib_to_hex((uint8_t)((byte >> 4) & 0xF));
            out[pos++] = kgdb_rsp_nib_to_hex((uint8_t)(byte & 0xF));
            val >>= 8;
        }
    }
    out[pos] = '\0';
}

static int kgdb_rsp_write_regs(const char *hex) {
    if (!g_active_frame || !hex) return -1;

    /*
     * FIXED (v4.11.0): AUDIT-§6.B — a 'G' body is the fixed-size legacy
     * amd64 register file (24 registers / 164 bytes / 328 hex digits).  The
     * old loop decoded the 24 registers without ever looking at the packet
     * length: on a short packet it read `hex[1]` past the NUL terminator
     * (picking up whatever the previous, longer packet had left in the
     * static receive buffer) and — worse — it wrote every register it had
     * already decoded into the stopped frame before returning E16, so the
     * reply said "invalid" while the frame had been partially overwritten.
     *
     * The whole wire length is now validated first; only then are the values
     * decoded into a local array and applied, so a short/malformed packet is
     * rejected atomically (the stopped frame is untouched) and no byte past
     * the terminator is ever interpreted.  Extra trailing body bytes are
     * ignored exactly as before, which keeps a peer that sends a longer
     * register file working (its extra registers are simply not modelled).
     */
    int total_bytes = 0;
    for (int i = 0; i < KGDB_RSP_NREGS; i++)
        total_bytes += kgdb_rsp_reg_bytes(i);

    for (int n = 0; n < total_bytes * 2; n++) {
        if (kgdb_rsp_hex_to_nib(hex[n]) < 0) return -1;   /* short/invalid */
    }

    uint64_t vals[KGDB_RSP_NREGS];
    const char *p = hex;
    for (int i = 0; i < KGDB_RSP_NREGS; i++) {
        int nb = kgdb_rsp_reg_bytes(i);
        uint64_t val = 0;
        for (int b = 0; b < nb; b++) {
            int hi = kgdb_rsp_hex_to_nib(p[0]);
            int lo = kgdb_rsp_hex_to_nib(p[1]);
            val |= (uint64_t)((hi << 4) | lo) << (8 * b);
            p += 2;
        }
        vals[i] = val;
    }
    for (int i = 0; i < KGDB_RSP_NREGS; i++)
        kgdb_rsp_set_reg_value(i, vals[i]);
    return 0;
}

/* ================================================================
 * Memory access (m/M).  Only the identity-mapped kernel window
 * 0..KERNEL_PHYS_MAX is safe to touch from a stop context: a bad address
 * must be reported as E01 instead of faulting the kernel.
 * ================================================================ */
static int kgdb_rsp_addr_ok(uint64_t addr, uint64_t len) {
    if (len == 0 || len > KGDB_RSP_MAX_MEM) return 0;
    if (addr >= KERNEL_PHYS_MAX) return 0;
    if (len > KERNEL_PHYS_MAX - addr) return 0;
    return 1;
}

static void kgdb_rsp_read_mem(uint64_t addr, uint32_t len, char *out, int out_sz) {
    int pos = 0;
    for (uint32_t i = 0; i < len && pos < out_sz - 3; i++) {
        uint8_t byte = *((volatile uint8_t *)(uintptr_t)(addr + i));
        out[pos++] = kgdb_rsp_nib_to_hex((uint8_t)((byte >> 4) & 0xF));
        out[pos++] = kgdb_rsp_nib_to_hex((uint8_t)(byte & 0xF));
    }
    out[pos] = '\0';
}

static int kgdb_rsp_write_mem(uint64_t addr, uint32_t len, const char *hex) {
    for (uint32_t i = 0; i < len; i++) {
        int hi = kgdb_rsp_hex_to_nib(hex[i * 2]);
        int lo = kgdb_rsp_hex_to_nib(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return -1;
        *((volatile uint8_t *)(uintptr_t)(addr + i)) = (uint8_t)((hi << 4) | lo);
    }
    return 0;
}

static int kgdb_rsp_parse_hex(const char **p, uint64_t *val) {
    *val = 0;
    int count = 0;
    while (**p) {
        int nib = kgdb_rsp_hex_to_nib(**p);
        if (nib < 0) break;
        *val = (*val << 4) | (uint64_t)nib;
        (*p)++;
        count++;
    }
    return count;
}

/* ================================================================
 * Breakpoint housekeeping shared with the text debugger.
 * ================================================================ */
static void kgdb_breakpoint_clear_all(void) {
    for (int i = 0; i < KGDB_MAX_BREAKPOINTS; i++) {
        if (g_kgdb.bps[i].active) {
            *((volatile uint8_t *)(uintptr_t)g_kgdb.bps[i].addr) =
                g_kgdb.bps[i].saved_byte;
            g_kgdb.bps[i].active = 0;
            g_kgdb.bps[i].addr = 0;
            g_kgdb.bps[i].saved_byte = 0;
        }
    }
    g_kgdb.bp_count = 0;
}

/* ================================================================
 * Command processing.  Returns 1 when the stub must resume execution
 * (gdb sent c/C/s/S with a stopped frame, or D/k), 0 to keep stopped.
 * ================================================================ */
static int kgdb_rsp_process_command(const char *cmd) {
    char tx[1200];

    switch (cmd[0]) {
    case '?':
        /* Stop reason: SIGTRAP for breakpoint/single-step stops, SIGINT is
         * also reported as S05 by many stubs; S05 is what gdb expects to
         * map onto the breakpoint location it just reported. */
        kgdb_rsp_send("S05");
        return 0;

    case 'g': {
        kgdb_rsp_read_regs(tx, (int)sizeof(tx));
        kgdb_rsp_send(tx);
        return 0;
    }

    case 'G':
        if (kgdb_rsp_write_regs(cmd + 1) == 0) kgdb_rsp_send_ok();
        else kgdb_rsp_send_error(0x16);           /* EINVAL */
        return 0;

    case 'p': {
        const char *p = cmd + 1;
        uint64_t regno = 0;
        if (kgdb_rsp_parse_hex(&p, &regno) == 0 || regno >= KGDB_RSP_NREGS) {
            kgdb_rsp_send_error(0x01);
            return 0;
        }
        int nb = kgdb_rsp_reg_bytes((int)regno);
        uint64_t val = kgdb_rsp_reg_value((int)regno);
        int pos = 0;
        for (int b = 0; b < nb; b++) {
            uint8_t byte = (uint8_t)(val & 0xFF);
            tx[pos++] = kgdb_rsp_nib_to_hex((uint8_t)((byte >> 4) & 0xF));
            tx[pos++] = kgdb_rsp_nib_to_hex((uint8_t)(byte & 0xF));
            val >>= 8;
        }
        tx[pos] = '\0';
        kgdb_rsp_send(tx);
        return 0;
    }

    case 'P': {
        const char *p = cmd + 1;
        uint64_t regno = 0;
        if (kgdb_rsp_parse_hex(&p, &regno) == 0 || regno >= KGDB_RSP_NREGS ||
            !g_active_frame) {
            kgdb_rsp_send_error(0x01);
            return 0;
        }
        if (*p == '=') p++;
        int nb = kgdb_rsp_reg_bytes((int)regno);
        /* FIXED (v4.11.0): AUDIT-§6.B — same short-body class as 'G':
         * validate the whole value width before decoding it, so a truncated
         * 'P' body is rejected without reading past the packet terminator.
         * (The value was already applied atomically, so no partial register
         * write was possible here — only the out-of-string read.) */
        for (int b = 0; b < nb * 2; b++) {
            if (kgdb_rsp_hex_to_nib(p[b]) < 0) {
                kgdb_rsp_send_error(0x16);
                return 0;
            }
        }
        uint64_t val = 0;
        for (int b = 0; b < nb; b++) {
            int hi = kgdb_rsp_hex_to_nib(p[0]);
            int lo = kgdb_rsp_hex_to_nib(p[1]);
            val |= (uint64_t)((hi << 4) | lo) << (8 * b);
            p += 2;
        }
        kgdb_rsp_set_reg_value((int)regno, val);
        kgdb_rsp_send_ok();
        return 0;
    }

    case 'm': {
        const char *p = cmd + 1;
        uint64_t addr = 0, len = 0;
        if (kgdb_rsp_parse_hex(&p, &addr) == 0) { kgdb_rsp_send_error(0x22); return 0; }
        if (*p == ',') p++;
        if (kgdb_rsp_parse_hex(&p, &len) == 0) { kgdb_rsp_send_error(0x22); return 0; }
        if (!kgdb_rsp_addr_ok(addr, len)) { kgdb_rsp_send_error(0x01); return 0; }
        kgdb_rsp_read_mem(addr, (uint32_t)len, tx, (int)sizeof(tx));
        kgdb_rsp_send(tx);
        return 0;
    }

    case 'M': {
        const char *p = cmd + 1;
        uint64_t addr = 0, len = 0;
        if (kgdb_rsp_parse_hex(&p, &addr) == 0) { kgdb_rsp_send_error(0x22); return 0; }
        if (*p == ',') p++;
        if (kgdb_rsp_parse_hex(&p, &len) == 0) { kgdb_rsp_send_error(0x22); return 0; }
        if (*p == ':') p++;
        if (!kgdb_rsp_addr_ok(addr, len)) { kgdb_rsp_send_error(0x01); return 0; }
        if (kgdb_rsp_write_mem(addr, (uint32_t)len, p) == 0) kgdb_rsp_send_ok();
        else kgdb_rsp_send_error(0x0E);
        return 0;
    }

    case 's':
    case 'S':
        if (!g_active_frame) {
            /* Attach/rendezvous context: there is no stopped instruction
             * stream to step.  Report a stop so gdb is not left waiting
             * for a reply, and stay in the polling/stop context. */
            kgdb_rsp_send("S05");
            return 0;
        }
        g_active_frame->rflags |= (1ULL << 8);     /* TF */
        g_kgdb.single_step = 1;
        g_rsp_resume_mode = KGDB_RESUME_STEP;
        return 1;

    case 'c':
    case 'C':
        /* Resume.  If we stopped on one of our INT3 breakpoints the
         * original byte is already restored and step_bp_addr remembers it:
         * re-execute that instruction under TF, re-insert 0xCC in the #DB
         * handler, then continue without reporting a stop. */
        g_rsp_resume_mode = KGDB_RESUME_CONTINUE;
        if (g_active_frame && g_kgdb.step_bp_addr != 0) {
            g_active_frame->rflags |= (1ULL << 8); /* TF */
            g_kgdb.single_step = 1;
        }
        return 1;

    case 'D':       /* detach: restore breakpoints and continue */
    case 'k':       /* kill: a kernel cannot die; detach semantics */
        kgdb_rsp_send_ok();
        kgdb_breakpoint_clear_all();
        g_kgdb.step_bp_addr = 0;
        g_kgdb.single_step = 0;
        g_rsp_resume_mode = KGDB_RESUME_CONTINUE;
        return 1;

    case 'Z': {
        if (cmd[1] == '0' && cmd[2] == ',') {
            const char *p = cmd + 3;
            uint64_t addr = 0;
            if (kgdb_rsp_parse_hex(&p, &addr) > 0) {
                if (kgdb_breakpoint_set(addr) == 0) kgdb_rsp_send_ok();
                else kgdb_rsp_send_error(0x0C);
            } else {
                kgdb_rsp_send_error(0x22);
            }
        } else {
            kgdb_rsp_send("");      /* watchpoints / hw breakpoints: unsupported */
        }
        return 0;
    }

    case 'z': {
        if (cmd[1] == '0' && cmd[2] == ',') {
            const char *p = cmd + 3;
            uint64_t addr = 0;
            if (kgdb_rsp_parse_hex(&p, &addr) > 0) {
                if (kgdb_breakpoint_clear(addr) == 0) kgdb_rsp_send_ok();
                else kgdb_rsp_send_error(0x22);
            } else {
                kgdb_rsp_send_error(0x22);
            }
        } else {
            kgdb_rsp_send("");
        }
        return 0;
    }

    case 'q':
        if (strncmp(cmd, "qSupported", 10) == 0) {
            /* Honest minimal feature set: no XML target description (the
             * legacy amd64 register file above is used instead), no
             * multiprocess, no non-stop mode, no vCont.  PacketSize bounds
             * the largest packet this stub accepts. */
            kgdb_rsp_send("PacketSize=400");
        } else if (strncmp(cmd, "qAttached", 9) == 0) {
            kgdb_rsp_send("1");             /* attached to a running program */
        } else if (strcmp(cmd, "qC") == 0) {
            kgdb_rsp_send("QC1");
        } else if (strcmp(cmd, "qfThreadInfo") == 0) {
            kgdb_rsp_send("m1");
        } else if (strcmp(cmd, "qsThreadInfo") == 0) {
            kgdb_rsp_send("l");
        } else if (strncmp(cmd, "qOffsets", 8) == 0) {
            kgdb_rsp_send("Text=0;Data=0;Bss=0");   /* ELF runs at link VA */
        } else {
            kgdb_rsp_send("");              /* qTStatus/qSymbol/...: unsupported */
        }
        return 0;

    case 'v':       /* vCont?/vMustReplyEmpty/...: unsupported -> legacy c/s */
        kgdb_rsp_send("");
        return 0;

    case 'Q':       /* QStartNoAckMode etc: stay in ack mode */
        kgdb_rsp_send("");
        return 0;

    case 'H':       /* thread select */
    case 'T':       /* thread alive */
        kgdb_rsp_send_ok();
        return 0;

    default:
        kgdb_rsp_send("");
        return 0;
    }
}

/* ================================================================
 * Byte-level RSP state machine (called for every byte received from the
 * debug UART).  Returns 1 to keep polling, 0 when execution must resume.
 * ================================================================ */
static char    kgdb_rsp_buf[KGDB_RSP_BUF_SIZE];
static int     kgdb_rsp_len = 0;
static int     kgdb_rsp_in_packet = 0;
static int     kgdb_rsp_escape = 0;
static int     kgdb_rsp_in_checksum = 0;
static int     kgdb_rsp_checksum_count = 0;
static uint8_t kgdb_rsp_checksum_rx = 0;

static void kgdb_rsp_parser_reset(void) {
    kgdb_rsp_len = 0;
    kgdb_rsp_in_packet = 0;
    kgdb_rsp_escape = 0;
    kgdb_rsp_in_checksum = 0;
    kgdb_rsp_checksum_count = 0;
    kgdb_rsp_checksum_rx = 0;
}

int kgdb_handle_remote(char c) {
    /* GDB in-band interrupt: report SIGINT and stay in control. */
    if (c == 0x03) {
        kgdb_rsp_send("S02");
        return 1;
    }

    if (!kgdb_rsp_in_packet) {
        if (c == '$') {
            kgdb_rsp_parser_reset();
            kgdb_rsp_in_packet = 1;
        }
        /* '+' (gdb ACK) and '-' (gdb NAK) of our responses are ignored:
         * every packet in this stub is answered exactly once. */
        return 1;
    }

    if (kgdb_rsp_in_checksum) {
        int nib = kgdb_rsp_hex_to_nib(c);
        if (nib < 0) {
            kgdb_rsp_parser_reset();
            kgdb_rsp_out('-');
            return 1;
        }
        kgdb_rsp_checksum_rx = (uint8_t)((kgdb_rsp_checksum_rx << 4) | nib);
        if (++kgdb_rsp_checksum_count == 2) {
            uint8_t want = kgdb_rsp_checksum(kgdb_rsp_buf, kgdb_rsp_len);
            kgdb_rsp_in_packet = 0;
            kgdb_rsp_in_checksum = 0;
            if (kgdb_rsp_checksum_rx != want) {
                kgdb_rsp_out('-');          /* NAK: gdb retransmits */
                kgdb_rsp_parser_reset();
                return 1;
            }
            kgdb_rsp_buf[kgdb_rsp_len] = '\0';
            kgdb_rsp_out('+');              /* ACK the received packet */
            if (g_kgdb_in_stop) {
                char dbg[24];
                int dn = 0;
                const char *pfx = "[KGDB] rx: ";
                while (pfx[dn] != '\0') { dbg[dn] = pfx[dn]; dn++; }
                dbg[dn++] = kgdb_rsp_buf[0] ? kgdb_rsp_buf[0] : '?';
                dbg[dn++] = '\n';
                dbg[dn] = '\0';
                serial_trace(dbg);
            }
            return kgdb_rsp_process_command(kgdb_rsp_buf) ? 0 : 1;
        }
        return 1;
    }

    if (kgdb_rsp_escape) {
        kgdb_rsp_escape = 0;
        c = (char)((uint8_t)c ^ 0x20);
    } else if (c == '}') {
        kgdb_rsp_escape = 1;
        return 1;
    } else if (c == '#') {
        kgdb_rsp_in_checksum = 1;
        kgdb_rsp_checksum_count = 0;
        kgdb_rsp_checksum_rx = 0;
        return 1;
    }

    if (kgdb_rsp_len < KGDB_RSP_BUF_SIZE - 1) {
        kgdb_rsp_buf[kgdb_rsp_len++] = c;
    }
    return 1;
}

/* ================================================================
 * Stop / rendezvous loops.
 * ================================================================ */
static inline uint64_t kgdb_rdtsc(void) {
    uint32_t lo, hi;
    asm volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static int kgdb_rsp_next_byte(void) {
    unsigned char c;
    if (kgdb_rx_ring_pop(&c)) return (int)c;
    return kgdb_uart_getc();
}

/*
 * Serve the debugger until it asks to resume.  Runs with interrupts
 * disabled (always, from a stop context) and polls COM2 directly.
 * @send_stop: send the S05 stop reply first (we are stopping because of a
 *             breakpoint/single-step); 0 when gdb initiated the stop itself
 *             (Ctrl-C handler already sent S02, or a fresh attach is
 *             discovering the stop reason with '?').
 */
static void kgdb_rsp_wait_commands(int send_stop) {
    uint64_t last = kgdb_rdtsc();

    if (send_stop) kgdb_rsp_send("S05");
    serial_trace("[KGDB] stop reply sent; waiting for gdb\n");

    for (;;) {
        int c = kgdb_rsp_next_byte();
        if (c >= 0) {
            last = kgdb_rdtsc();
            if (kgdb_handle_remote((char)c) == 0) break;
        } else if ((kgdb_rdtsc() - last) > KGDB_STOP_TIMEOUT_TSC) {
            /* Safety net: a debugger that vanished mid-session must not
             * wedge the kernel.  Drop its breakpoints (otherwise the very
             * next tick would re-enter this stop) and resume boot. */
            serial_trace("[KGDB] stop timeout: no gdb traffic; breakpoints cleared, resuming\n");
            kgdb_breakpoint_clear_all();
            g_kgdb.step_bp_addr = 0;
            g_kgdb.single_step = 0;
            g_rsp_resume_mode = KGDB_RESUME_CONTINUE;
            break;
        }
    }
}

/*
 * Boot rendezvous.  Runs with interrupts disabled on purpose: with the IDT
 * live, the 100 Hz timer would deliver interrupts while we are waiting,
 * and a breakpoint gdb has already installed would fire *inside* the
 * rendezvous, producing nested stop replies and protocol desynchronisation.
 * The deadline therefore comes from rdtsc (the tick counter cannot advance
 * while IF=0).
 *
 * Timeout: the rendezvous window is ~12-30 s depending on the TSC rate
 * (KGDB_RENDEZVOUS_TIMEOUT_TSC); once a debugger is connected the window is
 * refreshed on every received byte with the generous stop timeout, so a
 * human can read the gdb prompt before typing `continue`.
 */
#define KGDB_RENDEZVOUS_TIMEOUT_TSC 30000000000ULL   /* ~12-30 s */

static void kgdb_rsp_rendezvous(void) {
    uint64_t last = kgdb_rdtsc();
    uint64_t limit = KGDB_RENDEZVOUS_TIMEOUT_TSC;
    int connected = 0;

    uint64_t flags;
    asm volatile ("pushfq\n\tpop %0\n\tcli" : "=r"(flags) :: "memory");

    for (;;) {
        int c = kgdb_uart_getc();
        uint64_t now = kgdb_rdtsc();
        if (c >= 0) {
            connected = 1;
            g_kgdb_attached = 1;
            last = now;
            limit = KGDB_STOP_TIMEOUT_TSC;   /* once attached: generous */
            if (kgdb_handle_remote((char)c) == 0) break;   /* c/s/D/k */
        } else if ((now - last) > limit) {
            break;
        } else {
            asm volatile ("pause" ::: "memory");
        }
    }

    /*
     * Report before re-enabling interrupts: a timer interrupt taken right
     * after STI can immediately hit a breakpoint gdb installed and run a
     * complete stop/continue cycle, so printing afterwards would make the
     * console log show this line after the debugger session it introduces.
     */
    if (!connected) {
        console_write("[KGDB] no gdb within the rendezvous window; continuing "
                      "boot with stub armed (attach later and send Ctrl-C)\n");
    } else {
        console_write("[KGDB] gdb session left the boot rendezvous\n");
    }

    if (flags & 0x200ULL) asm volatile ("sti" ::: "memory");
}
/*
 * Send the COM2 RX interrupt down whichever delivery path exists on this
 * machine.  After smp_init() the 8259 is normally masked and ISA IRQs are
 * routed through the I/O APIC; if no LAPIC/IOAPIC exists the PIC path is
 * unmasked instead.  Polling in kgdb_poll() remains as a fallback either
 * way, so a debugger is never lost because of a routing detail.
 */
static void kgdb_uart_enable_rx_irq(void) {
    if (lapic_get_cached_id() >= 0) {
        ioapic_route(3, KGDB_UART_IRQ_VEC, (int)lapic_get_cached_id());
        console_write("[KGDB] COM2 RX interrupt IRQ3 routed via I/O APIC\n");
    } else {
        outb(0xA1, (uint8_t)(inb(0xA1) & ~0x08));
        outb(0x21, (uint8_t)(inb(0x21) & ~0x08));
        console_write("[KGDB] COM2 RX interrupt IRQ3 enabled on the 8259 PIC\n");
    }
    outb(KGDB_UART_BASE + 1, 0x01);       /* IER bit0: RX data available */
}

/* kgdb_init() tail: arm the stub when the `kgdb` cmdline option is set. */
static void kgdb_rsp_init_from_cmdline(void) {
    const char *opt = cmdline_get_option("kgdb");
    int want = cmdline_has_flag("kgdb") ||
               (opt && opt[0] != '\0' && !(opt[0] == '0' && opt[1] == '\0'));

    if (!want) return;

    if (!kgdb_uart_init()) {
        console_write("[KGDB] debug UART (COM2 0x2F8) not present; "
                      "GDB RSP stub disabled\n");
        return;
    }

    g_kgdb_armed = 1;
    g_kgdb_uart_ready = 1;
    console_write("[KGDB] GDB RSP stub armed: COM2 0x2F8, 115200 8N1\n");
    console_write("[KGDB] stub ready: waiting for host gdb on the debug UART "
                  "(QEMU -serial tcp:...,server=on,wait=off); boot continues "
                  "if none attaches\n");

    kgdb_rsp_rendezvous();

    if (g_kgdb_attached) {
        console_write("[KGDB] boot resuming with debugger support armed "
                      "(gdb attached at the rendezvous)\n");
    } else {
        console_write("[KGDB] boot resuming with debugger support armed "
                      "(gdb may attach later)\n");
    }
    kgdb_uart_enable_rx_irq();
}

/*
 * Called from the idle loop.  When the stub is armed and the debugger has
 * sent anything (attach handshake, Ctrl-C break-in, ...), freeze the
 * current register state and enter a stop context.  This is what makes a
 * late `target remote` work after the boot rendezvous timed out.
 */
void kgdb_poll(void) {
    if (!g_kgdb_armed || !g_kgdb_uart_ready || g_kgdb_in_stop) return;

    unsigned char c0;
    int first = -1;
    /*
     * Only a packet start ('$') or an in-band interrupt (0x03) begins a
     * debugger interaction.  Anything else is line noise to ignore here:
     * in particular the '+' acknowledgement gdb sends for our final OK
     * reply and then closes the connection — treating that as "debugger
     * wants to talk" used to enter a stop context with no debugger on the
     * other end.  A TCP disconnect can also surface as a 0-byte break.
     */
    for (int drain = 0; drain < 64; drain++) {
        if (kgdb_rx_ring_pop(&c0)) first = (int)c0;
        else {
            first = kgdb_uart_getc();
            if (first < 0) return;
        }
        if (first == '$' || first == 0x03) break;
        first = -1;
    }
    if (first < 0) return;

    /* Freeze the current context so gdb has a coherent register view.  A
     * running-context stop cannot restore arbitrary register edits later
     * (documented limitation), but breakpoints, memory and unwinding are
     * all real. */
    struct kgdb_exc_frame f;
    kgdb_capture_live_frame(&f);

    unsigned long flags;
    asm volatile ("pushfq\n\tpop %0\n\tcli" : "=r"(flags) :: "memory");
    g_active_frame = &f;
    g_kgdb_in_stop = 1;

    serial_trace("[KGDB] debugger traffic while running: stopping\n");
    if (kgdb_handle_remote((char)first) != 0) {
        kgdb_rsp_wait_commands(0);
    }

    g_kgdb_in_stop = 0;
    g_active_frame = NULL;
    if (flags & 0x200UL) asm volatile ("sti" ::: "memory");
}

/* ================================================================
 * Exception glue.  INT3 (#BP, IST=3 gate) and #DB report their frozen
 * frames to the RSP stub when the debugger is armed; otherwise the
 * historical in-kernel text debugger runs unchanged.
 * ================================================================ */
void kgdb_handle_exception(struct kgdb_exc_frame *frame) {
    if (!g_kgdb.initialized || !frame) return;
    if (g_kgdb.in_handler) return;           /* recursive INT3: ignore */

    /*
     * FIXED (v4.9.3): E-BP-RPL — #BP is an unprivileged instruction and the
     * IDT gate has DPL=3 (so a user `int3` does not #GP), but this handler is
     * reached for ring-3 faults too.  Without this check any user task could
     * execute `int3` and park the whole kernel in the KGDB command loop (or in
     * the serial RSP wait) — an unprivileged denial of service and a debugger
     * hijack.  A ring-3 #BP is a POSIX SIGTRAP, nothing else: hand it to the
     * signal dispatcher, which either runs the user handler or terminates the
     * task, and then let the stub iretq with the (possibly redirected) frame.
     *
     * struct kgdb_exc_frame and exc_common's raw frame have the same layout
     * (15 GPRs, vector, error code, CPU frame), so the frame pointer can be
     * passed to exception_user_dispatch() unchanged.
     */
    if ((frame->cs & 3) == 3) {
        extern uint64_t exception_user_dispatch(uint64_t vector,
                                                uint64_t error_code,
                                                uint64_t *raw);
        (void)exception_user_dispatch(frame->vector, frame->error_code,
                                      (uint64_t *)frame);
        return;                              /* iretq through the frame */
    }

    /* FIXED (v4.8.0): #BP is delivered through an IST=3 gate (irq.c), so
     * the CPU always pushed a full frame including RSP/SS, even from ring 0.
     * The old "same privilege => no RSP/SS" normalisation overwrote the
     * real interrupted RSP with the debugger's own stack address, which
     * broke GDB stack unwinding.  Trust the frame as pushed. */
    uint64_t int3_addr = frame->rip - 1;
    int bp_idx = kgdb_find_bp(int3_addr);

    if (g_kgdb_armed && g_kgdb_uart_ready) {
        g_kgdb.in_handler = 1;
        if (bp_idx >= 0) {
            /* Restore the original instruction: gdb must see the
             * breakpoint address as the stop PC and the real instruction
             * when it reads text memory. */
            *((volatile uint8_t *)(uintptr_t)int3_addr) =
                g_kgdb.bps[bp_idx].saved_byte;
            g_kgdb.step_bp_addr = int3_addr;  /* re-insert on resume */
            frame->rip = int3_addr;
        }
        g_kgdb.single_step = 0;
        g_rsp_resume_mode = KGDB_RESUME_NONE;
        g_active_frame = frame;
        serial_trace("[KGDB] breakpoint stop: frame handed to gdb\n");
        kgdb_rsp_wait_commands(1);
        serial_trace("[KGDB] breakpoint resume: returning to frame\n");
        g_active_frame = NULL;
        g_kgdb.in_handler = 0;
        return;
    }

    /* ---- in-kernel text debugger (pre-S2 behaviour) ---- */
    g_kgdb.in_handler = 1;
    g_active_frame = frame;

    if (bp_idx >= 0) {
        *((volatile uint8_t *)(uintptr_t)int3_addr) =
            g_kgdb.bps[bp_idx].saved_byte;
        frame->rip = int3_addr;
        kgdb_set_tf(frame);
        g_kgdb.single_step = 1;
        g_kgdb.step_bp_addr = int3_addr;

        g_active_frame = NULL;
        g_kgdb.in_handler = 0;
        return;
    }

    console_write("\n");
    console_write("--- KGDB Breakpoint Hit ---\n");
    {
        char buf[32];
        const char *hex = uitoa_hex(int3_addr, buf, sizeof(buf));
        console_write("  Address: 0x");
        console_write(hex);
        console_write(" (manual INT3)\n");
        uint64_t offset;
        const char *sym = kgdb_lookup_symbol(int3_addr, &offset);
        if (sym) {
            console_write("  Symbol:  ");
            console_write(sym);
            console_write("+0x");
            hex = uitoa_hex(offset, buf, sizeof(buf));
            console_write(hex);
            console_write("\n");
        }
    }
    kgdb_print_regs(frame);
    kgdb_print_code(int3_addr);
    kgdb_backtrace(frame);

    kgdb_command_loop(frame);

    g_active_frame = NULL;
    g_kgdb.in_handler = 0;
}

void kgdb_handle_debug(struct kgdb_exc_frame *frame) {
    if (!g_kgdb.initialized || !frame) return;

    /*
     * FIXED (v4.9.3): E-DB-RPL — a ring-3 #DB (the user set TF, or a hardware
     * breakpoint fired) must become SIGTRAP.  The old code returned without
     * touching the frame, so the stub iretq'd back to user mode with TF still
     * set: the very next instruction raised #DB again and the CPU spun in an
     * unkillable loop.  Clear TF and let the signal layer decide.
     */
    if ((frame->cs & 3) == 3) {
        extern uint64_t exception_user_dispatch(uint64_t vector,
                                                uint64_t error_code,
                                                uint64_t *raw);
        frame->rflags &= ~0x100ULL;          /* clear TF */
        (void)exception_user_dispatch(frame->vector, frame->error_code,
                                      (uint64_t *)frame);
        return;
    }

    /*
     * FIXED (v4.8.0): the #DB gate has IST=0 (irq.c), so a ring-0 #DB does
     * not push RSP/SS: offsets 160/168 of struct kgdb_exc_frame are live
     * stack of the interrupted context.  Publishing the interrupted RSP
     * through them corrupts the return address the interrupted function
     * will pop.  Report the saved RSP/SS through the override slot the
     * register accessors consult instead (and leave the frame memory
     * untouched).
     */
    if ((frame->cs & 3) != 3) {
        /* FIXED (v4.9.3): E-DB-RSP — the #DB gate has IST=0, so a ring-0 #DB
         * leaves the CPU-pushed frame as just RIP, CS, RFLAGS (no RSP/SS
         * slots).  The interrupted RSP is therefore the address of the RIP
         * slot plus those three qwords (= &frame->rsp, which is live stack
         * and must not be read).  The old code published the RIP slot's own
         * address as the RSP, so gdb saw $rsp 24 bytes too low and every
         * backtrace was off by three frames. */
        g_rsp_rsp_override = (uint64_t)(uintptr_t)&frame->rip + 24;
        g_rsp_ss_override = 0x10;
        g_rsp_override_valid = 1;
    }

    if (!g_kgdb.single_step || g_kgdb.in_handler) {
        g_rsp_override_valid = 0;
        return;                              /* not a debugger stop */
    }

    g_kgdb.in_handler = 1;
    g_active_frame = frame;

    /* Re-insert the 0xCC byte we stepped over, if any. */
    if (g_kgdb.step_bp_addr != 0) {
        int bp_idx = kgdb_find_bp(g_kgdb.step_bp_addr);
        if (bp_idx >= 0) {
            *((volatile uint8_t *)(uintptr_t)g_kgdb.step_bp_addr) = 0xCC;
        }
        g_kgdb.step_bp_addr = 0;
    }
    kgdb_clear_tf(frame);
    kgdb_single_step_disable();

    if (g_kgdb_armed && g_kgdb_uart_ready) {
        if (g_rsp_resume_mode == KGDB_RESUME_STEP) {
            g_rsp_resume_mode = KGDB_RESUME_NONE;
            serial_trace("[KGDB] single-step stop: frame handed to gdb\n");
            kgdb_rsp_wait_commands(1);
        }
        /* KGDB_RESUME_CONTINUE: the #DB was just the silent step over a
         * software breakpoint before a continue; resume immediately. */
        g_active_frame = NULL;
        g_kgdb.in_handler = 0;
        g_rsp_override_valid = 0;
        return;
    }

    /* ---- in-kernel text debugger single-step (pre-S2 behaviour) ---- */
    console_write("\n--- KGDB Single-Step Complete ---\n");
    {
        char buf[32];
        const char *hex = uitoa_hex(frame->rip, buf, sizeof(buf));
        console_write("  RIP: 0x");
        console_write(hex);
        console_write("\n");
    }
    kgdb_print_regs(frame);
    kgdb_print_code(frame->rip);

    kgdb_command_loop(frame);
    g_active_frame = NULL;
    g_kgdb.in_handler = 0;
    g_rsp_override_valid = 0;
}

/* ================================================================
 * S2 self-test hook (called from kernel_selftest(); never blocks, never
 * touches the wire).  It exercises the real RSP framing, checksum, hex,
 * register pack/unpack and breakpoint-table code paths through the same
 * functions gdb drives at run time.
 * ================================================================ */
static volatile unsigned char g_kgdb_test_scratch[16];

static void kgdb_test_capture_begin(void) {
    g_rsp_capture_on = 1;
    g_rsp_capture_len = 0;
    g_rsp_capture[0] = '\0';
    kgdb_rsp_parser_reset();
}

static const char *kgdb_test_capture_end(void) {
    g_rsp_capture_on = 0;
    g_rsp_capture[g_rsp_capture_len] = '\0';
    return g_rsp_capture;
}

static void kgdb_test_feed_packet(const char *payload) {
    char pkt[KGDB_RSP_BUF_SIZE + 16];
    int n = 0;
    uint8_t csum = 0;

    pkt[n++] = '$';
    for (int i = 0; payload[i] != '\0' && n < (int)sizeof(pkt) - 5; i++) {
        pkt[n++] = payload[i];
        csum += (uint8_t)payload[i];
    }
    pkt[n++] = '#';
    pkt[n++] = kgdb_rsp_nib_to_hex((uint8_t)((csum >> 4) & 0xF));
    pkt[n++] = kgdb_rsp_nib_to_hex((uint8_t)(csum & 0xF));
    pkt[n] = '\0';

    for (int i = 0; i < n; i++) (void)kgdb_handle_remote(pkt[i]);
}

int kgdb_selftest(void) {
    struct kgdb_exc_frame *saved_frame = g_active_frame;
    struct kgdb_exc_frame f1, f2;
    const char *cap;

    /* ---- 1. RSP checksum of known packets ---- */
    selftest_check("kgdb: RSP checksum (OK=0x9a, S05=0xb8)",
                   kgdb_rsp_checksum("OK", 2) == 0x9A &&
                   kgdb_rsp_checksum("S05", 3) == 0xB8);

    /* ---- 2. hex nibble round-trip ---- */
    {
        int ok = 1;
        for (int i = 0; i < 16; i++) {
            char h = kgdb_rsp_nib_to_hex((uint8_t)i);
            if (kgdb_rsp_hex_to_nib(h) != i) ok = 0;
        }
        if (kgdb_rsp_hex_to_nib('A') != 10) ok = 0;
        if (kgdb_rsp_hex_to_nib('F') != 15) ok = 0;
        if (kgdb_rsp_hex_to_nib('z') != -1) ok = 0;
        selftest_check("kgdb: RSP hex nibble encode/decode", ok);
    }

    /* ---- 3. '?' packet framing: ACK + S05 with correct checksum ---- */
    g_active_frame = NULL;
    kgdb_test_capture_begin();
    kgdb_test_feed_packet("?");
    cap = kgdb_test_capture_end();
    selftest_check("kgdb: RSP '?' reply is +$S05#b8",
                   strcmp(cap, "+$S05#b8") == 0);

    /* ---- 4. corrupt checksum is NAKed, packet not executed ---- */
    {
        const char bad[] = "$?#00";
        kgdb_test_capture_begin();
        for (int i = 0; bad[i] != '\0'; i++) (void)kgdb_handle_remote(bad[i]);
        cap = kgdb_test_capture_end();
        selftest_check("kgdb: RSP bad checksum NAKed", strcmp(cap, "-") == 0);
    }

    /* ---- 5. 'g' packet: legacy amd64 layout, 24 regs / 164 bytes ---- */
    memset(&f1, 0, sizeof(f1));
    f1.rax = 0x1122334455667788ULL;
    f1.rbx = 0x0102030405060708ULL;
    f1.rcx = 0x0F0E0D0C0B0A0908ULL;
    f1.rdx = 0xA1B2C3D4E5F60718ULL;
    f1.rbp = 0x7FFF0000DEADBEEFULL;
    f1.rsp = 0xFFFFFF8000001000ULL;
    f1.r12 = 0x1200000012000000ULL;
    f1.rip = 0x0200000000012345ULL;
    f1.rflags = 0x246ULL;
    f1.cs = 0x08;
    f1.ss = 0x10;
    g_active_frame = &f1;
    kgdb_test_capture_begin();
    kgdb_test_feed_packet("g");
    cap = kgdb_test_capture_end();
    {
        int ok = 1;
        /* '+' '$' <328 hex> '#' <2 hex> */
        if (strlen(cap) != 1 + 1 + 328 + 1 + 2) ok = 0;
        if (cap[0] != '+' || cap[1] != '$') ok = 0;
        if (strncmp(cap + 2, "8877665544332211", 16) != 0) ok = 0;  /* rax LE */
        if (strncmp(cap + 2 + 16, "0807060504030201", 16) != 0) ok = 0; /* rbx */
        /* rip is register 16 -> hex offset 16*16 */
        if (strncmp(cap + 2 + 16 * 16, "4523010000000002", 16) != 0) ok = 0;
        /* eflags is register 17, 4 bytes: 0x00000246 -> "46020000" */
        if (strncmp(cap + 2 + 16 * 16 + 16, "46020000", 8) != 0) ok = 0;
        /* cs is register 18 (4 bytes): 08 00 00 00 */
        if (strncmp(cap + 2 + 16 * 16 + 16 + 8, "08000000", 8) != 0) ok = 0;
        selftest_check("kgdb: RSP 'g' = 24-reg legacy amd64 packet (164 bytes)", ok);
    }

    /* ---- 6. 'G' register write round-trip through the same wire format ---- */
    {
        char payload[KGDB_RSP_BUF_SIZE];
        int n = 0;
        payload[n++] = 'G';
        for (int i = 0; i < 328; i++) payload[n++] = cap[2 + i];
        payload[n] = '\0';
        memset(&f2, 0, sizeof(f2));
        g_active_frame = &f2;
        kgdb_test_capture_begin();
        kgdb_test_feed_packet(payload);
        cap = kgdb_test_capture_end();
        int ok = (strcmp(cap, "+$OK#9a") == 0) &&
                 f2.rax == f1.rax && f2.rbx == f1.rbx &&
                 f2.rcx == f1.rcx && f2.rdx == f1.rdx &&
                 f2.rbp == f1.rbp && f2.rsp == f1.rsp &&
                 f2.r12 == f1.r12 && f2.rip == f1.rip &&
                 f2.rflags == f1.rflags &&
                 f2.cs == 0x08 && f2.ss == 0x10;
        selftest_check("kgdb: RSP 'G' round-trips the register file", ok);
    }

    /* ---- 6b. short 'G' packet: rejected atomically, frame untouched ----
     * FIXED (v4.11.0): AUDIT-§6.B — the decoder used to read the fixed
     * 328-character body without a length check: a short packet was decoded
     * past its NUL terminator and every register already decoded was written
     * into the stopped frame before E16 was returned.  The reply must be
     * E16 and the frame must be byte-for-byte unchanged. */
    {
        struct kgdb_exc_frame before_short, after_short;

        memset(&f2, 0, sizeof(f2));
        f2.rax = 0x0102030405060708ULL;
        f2.rbx = 0x1112131415161718ULL;
        f2.rip = 0x0000000000401234ULL;
        before_short = f2;
        g_active_frame = &f2;
        kgdb_test_capture_begin();
        kgdb_test_feed_packet("G00");     /* one decoded byte, then the end */
        cap = kgdb_test_capture_end();
        after_short = f2;
        selftest_check("kgdb: RSP short 'G' packet rejected without writes",
                       strcmp(cap, "+$E16#ac") == 0 &&
                       memcmp(&before_short, &after_short, sizeof(f2)) == 0);
    }

    /* ---- 7. 'p' single-register read ---- */
    {
        g_active_frame = &f1;
        kgdb_test_capture_begin();
        kgdb_test_feed_packet("p0");
        cap = kgdb_test_capture_end();
        int ok = (strncmp(cap, "+$8877665544332211#", 19) == 0);
        kgdb_test_capture_begin();
        kgdb_test_feed_packet("p10");        /* 0x10 = RIP */
        cap = kgdb_test_capture_end();
        if (strncmp(cap, "+$4523010000000002#", 19) != 0) ok = 0;
        selftest_check("kgdb: RSP 'p' single-register read", ok);
    }

    /* ---- 8. Z0/z0 set and clear a breakpoint on a scratch buffer ---- */
    {
        uint64_t addr = (uint64_t)(uintptr_t)&g_kgdb_test_scratch[0];
        char hexaddr[24];
        char payload[64];
        int ok = 1;

        g_kgdb_test_scratch[0] = 0x11;
        g_kgdb_test_scratch[1] = 0x22;
        uitoa_hex(addr, hexaddr, sizeof(hexaddr));

        g_active_frame = NULL;
        snprintf(payload, sizeof(payload), "Z0,%s,1", hexaddr);
        kgdb_test_capture_begin();
        kgdb_test_feed_packet(payload);
        cap = kgdb_test_capture_end();
        if (strcmp(cap, "+$OK#9a") != 0) ok = 0;
        if (g_kgdb_test_scratch[0] != 0xCC) ok = 0;

        snprintf(payload, sizeof(payload), "z0,%s,1", hexaddr);
        kgdb_test_capture_begin();
        kgdb_test_feed_packet(payload);
        cap = kgdb_test_capture_end();
        if (strcmp(cap, "+$OK#9a") != 0) ok = 0;
        if (g_kgdb_test_scratch[0] != 0x11) ok = 0;
        if (g_kgdb.bp_count != 0) ok = 0;
        selftest_check("kgdb: RSP 'Z0'/'z0' write+restore INT3", ok);
    }

    /* ---- 9. qSupported advertises the packet limit we implement ---- */
    kgdb_test_capture_begin();
    kgdb_test_feed_packet("qSupported:multiprocess+");
    cap = kgdb_test_capture_end();
    selftest_check("kgdb: RSP qSupported reports PacketSize",
                   strncmp(cap, "+$PacketSize=400#", 17) == 0);

    /* Leave no debugger state behind for the rest of the boot. */
    kgdb_breakpoint_clear_all();
    g_rsp_resume_mode = KGDB_RESUME_NONE;
    g_rsp_capture_on = 0;
    g_active_frame = saved_frame;
    kgdb_rsp_parser_reset();

    return 0;
}
