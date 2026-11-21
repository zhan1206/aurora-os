/*
 * print.h - Serial and VGA output interface
 */
#ifndef PRINT_H
#define PRINT_H

/* Initialize serial port (COM1 at 0x3F8, 115200 8N1) */
void serial_init(void);

/* Print a null-terminated string to serial (early boot) or console.
 * FIXED (v4.6.0): RPT-§15.2 — while the console is not up yet, newlines
 * are translated to CRLF for the serial terminal. */
void printk(const char *s);

/* Signal that the console is ready for VGA output */
void printk_console_ready(void);

/* FIXED (v4.5.1): P0-USHELL — non-blocking serial input byte (-1 = empty). */
int serial_getc(void);

/* P0-2 (1.0): route IRQ4 and enable the COM1 receive interrupt so console
 * input is accepted even while a task keeps the CPU busy.  Call once, after
 * irq_init() and smp_init(). */
void console_serial_irq_init(void);

#endif /* PRINT_H */
