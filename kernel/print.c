/*
 * print.c - Serial port and VGA output primitives
 */
#include "include/print.h"
#include "include/portio.h"
#include "console.h"
#include <stdint.h>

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

/* Serial putc with timeout to prevent infinite hang on hardware failure */
#define SERIAL_TIMEOUT 100000
static void serial_putc(char c) {
    int timeout = SERIAL_TIMEOUT;
    while (!serial_is_transmit_empty() && --timeout > 0) {
        asm volatile ("pause" ::: "memory");
    }
    if (timeout > 0) {
        outb(0x3F8, (uint8_t)c);
    }
}

/* FIXED (v4.5.1): P0-SERIAL-MIRROR — public mirror entry used by
 * console_putc() to echo console output to COM1. */
void serial_echo(char c) {
    serial_putc(c);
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
    for (int i = 0; s[i]; ++i) {
        if (console_ready) {
            /* console_putc() also mirrors to serial when mirroring is
             * on — do not emit the byte twice. */
            console_putc(s[i]);
        } else {
            serial_putc(s[i]);
        }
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
