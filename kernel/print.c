/*
 * print.c - Serial port and VGA output primitives
 */
#include "include/print.h"
#include "include/portio.h"
#include "console.h"
#include "apic.h"
#include "log.h"
#include "perf.h"
#include "mcs_lock.h"   /* FIXED (v4.11.0): P1-32 — current_cpu_id/MAX_CPUS */
#include <stdint.h>

/*
 * FIXED (v4.11.0): P1-32 — per-CPU "inside the COM1 RX interrupt" depth.
 *
 * com1_serial_irq() must not spend seconds polling the UART transmitter:
 * console_poll_serial() echoes every received byte back through
 * console_putc() -> serial_echo() -> serial_putc(), and each serial_putc()
 * used to wait up to SERIAL_TIMEOUT LSR polls.  With a 64-byte RX drain that
 * is tens of millions of cycles with interrupts disabled, delaying every
 * other interrupt on the CPU.
 *
 * The flag lets the TX path tell IRQ context from task/boot context.  In IRQ
 * context the transmitter wait is cut to a tiny budget (only whatever the
 * 16-byte FIFO can accept right now; a byte that cannot be queued is dropped
 * rather than stalling the interrupt) and the echo-bus guard spin is
 * likewise bounded.  Task-context output keeps the generous timeout, so
 * boot logs and the serial console remain usable.
 */
static volatile int serial_irq_ctx[MAX_CPUS];

static inline int serial_in_irq_ctx(void) {
    int cpu = current_cpu_id();
    if (cpu < 0 || cpu >= MAX_CPUS) cpu = 0;
    return serial_irq_ctx[cpu] != 0;
}

void serial_init(void) {
    outb(0x3F8 + 1, 0x00);   /* Disable interrupts */
    outb(0x3F8 + 3, 0x80);   /* Enable DLAB (divisor latch access) */
    /*
     * Baud rate = 115200 / divisor.
     * Divisor 1 → 115200 baud (fast, works well with QEMU -serial stdio).
     * For 38400: divisor = 3; for 9600: divisor = 12.
     */
    outb(0x3F8 + 0, 0x01);   /* Divisor low (115200 baud) */
    outb(0x3F8 + 1, 0x00);   /* Divisor high */
    outb(0x3F8 + 3, 0x03);   /* 8N1, no parity, 1 stop bit */
    outb(0x3F8 + 2, 0xC7);   /* Enable FIFO, clear, 14-byte threshold */
    outb(0x3F8 + 4, 0x0B);   /* DTR, RTS, OUT2 (enable IRQ if needed) */
}

static int serial_is_transmit_empty(void) {
    return inb(0x3F8 + 5) & 0x20;
}

/* Serial putc with timeout to prevent infinite hang on hardware failure.
 * FIXED (v4.11.0): P1-32 — the budget is tiny in IRQ context (see the
 * serial_irq_ctx comment above); a byte that cannot be queued before the
 * budget expires is dropped instead of holding the interrupt for seconds. */
#define SERIAL_TIMEOUT       100000
#define SERIAL_IRQ_TX_LIMIT  4096

static void serial_putc(char c) {
    int irq_ctx = serial_in_irq_ctx();
    int timeout = irq_ctx ? SERIAL_IRQ_TX_LIMIT : SERIAL_TIMEOUT;
    while (!serial_is_transmit_empty() && --timeout > 0) {
        asm volatile ("pause" ::: "memory");
    }
    if (timeout > 0) {
        outb(0x3F8, (uint8_t)c);
    }
}

/* FIXED (v4.5.1): P0-SERIAL-MIRROR — public mirror entry used by
 * console_putc() to echo console output to COM1.
 *
 * FIXED (v4.6.0): RPT-§15.2 — the mirror path had no bus guard, so two
 * CPUs (or a task and an IRQ) echoing characters could interleave bytes
 * mid-character on the wire.  A bounded test-and-set guard serialises
 * each character; when it cannot be taken the byte is still written —
 * garbled output is better than a lost console under a stuck guard. */
static volatile int serial_echo_busy = 0;

void serial_echo(char c) {
    int got = 0;
    /* FIXED (v4.11.0): P1-32 — bounded guard wait in IRQ context; the old
     * 100000-iteration scan could itself stall the interrupt for a long
     * time.  Losing the guard just interleaves bytes (see the comment
     * above); dropping a character is better than stalling the CPU. */
    int limit = serial_in_irq_ctx() ? 256 : 100000;
    for (int spin = 0; spin < limit; spin++) {
        if (__sync_bool_compare_and_swap(&serial_echo_busy, 0, 1)) {
            got = 1;
            break;
        }
        asm volatile ("pause" ::: "memory");
    }
    serial_putc(c);
    if (got) __sync_lock_release(&serial_echo_busy);
}

/* serial_trace: raw COM1 output that takes no MCS/console lock and
 * touches no global console state.
 *
 * printk() routes through console_putc() once the console is ready, and
 * console_putc() takes console_out_lock.  Any diagnostic that may run
 * while a lock is held — in particular a spinlock's own panic handler —
 * therefore cannot use printk(): the interrupted frame still owns
 * console_out_lock, so the diagnostic deadlocks trying to report the
 * very problem it was called to describe.  This path writes straight to
 * the UART instead.
 *
 * Concurrency: with more than one CPU, two traces can interleave byte by
 * byte and produce unreadable output (audit finding V-08: lines like
 * "apic: step4c iteration=1 d1 cr3=0xe").  A tiny test-and-set guard
 * serialises whole messages.  It is deliberately NOT an MCS spinlock:
 * this function is called from lock-panic paths, so it must not depend on
 * per-CPU lock bookkeeping.  If the guard cannot be taken quickly we
 * write anyway — a slightly interleaved message beats a lost one. */
static volatile int serial_trace_busy = 0;

void serial_trace(const char *s) {
    if (!s) return;
    int got = 0;
    for (int spin = 0; spin < 200000; spin++) {
        if (__sync_bool_compare_and_swap(&serial_trace_busy, 0, 1)) { got = 1; break; }
        asm volatile ("pause" ::: "memory");
    }
    for (int i = 0; s[i]; ++i) {
        if (s[i] == '\n') serial_putc('\r');
        serial_putc(s[i]);
    }
    if (got) __sync_lock_release(&serial_trace_busy);
}

/* Flag: set to 1 after console_init() is called */
static int console_ready = 0;

/* FIXED (v4.5.1): P0-SERIAL-MIRROR — when set, console_putc() echoes
 * every character to COM1 as well as the VGA/framebuffer.  Without it
 * the whole kernel shell was invisible under QEMU -nographic (the
 * console wrote only to 0xB8000 while only printk reached serial). */
int console_serial_mirror = 1;

void printk_console_ready(void) {
    console_ready = 1;
}

void printk(const char *s) {
    if (!s) return;
    if (console_ready) {
        /* FIXED (v4.7.0): one console_write() call per message instead of
         * one console_putc() per byte.  console_putc() only serialises the
         * individual cell write, so two CPUs printing at the same time
         * interleaved inside a line (SMP boot logs came out as
         * "smp: onsmp: CPU 1 (Lline-wait done...").  console_write()
         * holds console_write_lock (IRQs off) across the whole string, so
         * a log line is now atomic with respect to other printk users. */
        console_write(s);
        return;
    }
    for (int i = 0; s[i]; ++i) {
        /* FIXED (v4.6.0): RPT-§15.2 — raw serial output before the
         * console exists needs CRLF; a bare LF left the cursor at
         * the start of the next line only on Unix-style terminals. */
        if (s[i] == '\n') serial_putc('\r');
        serial_putc(s[i]);
    }
}

/* FIXED (v4.5.1): P0-USHELL — non-blocking serial input.  Returns the
 * next received byte or -1 when the receive FIFO is empty.  Wired into
 * the console via console_poll_serial() so a serial terminal (QEMU
 * -nographic / a real COM1) can drive the shell — previously serial RX
 * was never read at all. */
int serial_getc(void) {
    if (inb(0x3F8 + 5) & 0x01) {   /* LSR bit 0: Data Ready */
        return (int)inb(0x3F8);
    }
    return -1;
}

/* ================================================================
 * Console RX interrupt (P0-2, 1.0)
 *
 * The console line editor is fed from two places: the PS/2 keyboard IRQ
 * (IRQ1) and the COM1 receive path.  Until 1.0 the COM1 path was *only*
 * polled from the idle loop (console_poll_serial()), i.e. terminal input
 * was serviced only while no task was runnable.  Any task that keeps the
 * CPU busy (in-guest echo server busy loop, a CPU-bound program) therefore
 * froze terminal input completely: the userspace shell blocked in
 * read(0), the line it waited for was never read out of the UART, and on a
 * single-CPU machine there was no second idle task to poll it (the S10
 * acceptance failure: `-smp 1` accepted no input, `-smp 2` worked because
 * the AP's idle loop did the polling).
 *
 * Fixing this in the scheduler alone would only make the symptom rarer —
 * input must not depend on scheduling at all.  The 16550 can raise an
 * interrupt when a byte arrives (IER bit 0); the handler drains the FIFO
 * straight into the same line editor the keyboard uses, so a keystroke is
 * accepted while any task is running.  Polling stays as a fallback (see
 * console_poll_serial()) for the window before the IRQ is routed and for
 * machines whose IRQ4 line is unavailable.
 *
 * IRQ4 -> vector 0x24 (the 8259 remap in irq.c puts IRQ4 at 0x24); the gate
 * is installed by irq_init() and the delivery path (I/O APIC pin or 8259
 * mask) is programmed here once the APIC is up.
 * ================================================================ */
#define COM1_IRQ_VECTOR  0x24

__attribute__((interrupt))
void com1_serial_irq(void *frame) {
    (void)frame;
    /* P0-2 evidence: count real deliveries so /proc/interrupts shows whether
     * terminal input is interrupt-driven or still only polled. */
    perf_irq_inc(COM1_IRQ_VECTOR, "serial");
    /*
     * FIXED (v4.11.0): P1-32 — mark this CPU's IRQ context for the TX path
     * so the per-character echo cannot spin for seconds inside the
     * interrupt.  An interrupt gate has interrupts disabled here, so the
     * flag cannot nest on this CPU; it is still per-CPU because two CPUs
     * can be in the handler at the same time.
     */
    int cpu = current_cpu_id();
    if (cpu < 0 || cpu >= MAX_CPUS) cpu = 0;
    serial_irq_ctx[cpu]++;
    /* Drain every received byte into the line editor.  console_poll_serial()
     * reads until the FIFO is empty, translates '\r' to '\n' (a terminal's
     * Return key) and takes the input lock with interrupts disabled, so it
     * is safe from IRQ context.  The echo inside is bounded by the flag
     * above instead of polling the transmitter to completion. */
    console_poll_serial();
    serial_irq_ctx[cpu]--;
    lapic_eoi();
    outb(0x20, 0x20);        /* master-PIC EOI (harmless while masked) */
}

/*
 * Route IRQ4 and enable the UART's receive interrupt.
 *
 * Called from kernel_main() after smp_init() so the I/O APIC (when one
 * exists) is already programmed: afterwards the legacy 8259 lines are
 * masked and an unmask here alone would deliver nothing.
 */
void console_serial_irq_init(void) {
    int lapic_id = lapic_get_cached_id();

    if (lapic_id >= 0) {
        ioapic_route(4, COM1_IRQ_VECTOR, lapic_id);
        log_printf(LOG_LEVEL_INFO,
                   "console: COM1 RX interrupt IRQ4 routed via I/O APIC "
                   "(vector 0x%x)\n", COM1_IRQ_VECTOR);
    } else {
        outb(0xA1, (uint8_t)(inb(0xA1) & ~0x10));
        outb(0x21, (uint8_t)(inb(0x21) & ~0x10));
        log_printf(LOG_LEVEL_INFO,
                   "console: COM1 RX interrupt IRQ4 enabled on the 8259 PIC "
                   "(vector 0x%x)\n", COM1_IRQ_VECTOR);
    }

    /* Discard anything already buffered so it is delivered in order by the
     * next poll instead of raising the line as soon as IER is written. */
    while (inb(0x3F8 + 5) & 0x01) (void)inb(0x3F8);
    outb(0x3F8 + 1, 0x01);       /* IER bit0: received data available */
}
