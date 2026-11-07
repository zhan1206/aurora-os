/*
 * kgdb.h - KGDB-style kernel debugger interface (v4.2.6)
 *
 * Provides a simple in-kernel debugger with breakpoints, single-step,
 * register dump, memory dump, stack backtrace, and symbol resolution.
 */
#ifndef KGDB_H
#define KGDB_H

#include <stdint.h>

/* KGDB (v4.2.6) */
#define KGDB_MAX_BREAKPOINTS 64

/* KGDB (v4.2.6) - Exception frame layout matching kgdb exc_common pushes.
 * Push order (bottom to top): rax, rcx, rdx, rsi, rdi, r8-r15, rbx, rbp */
struct kgdb_exc_frame {
    uint64_t rax, rcx, rdx, rsi, rdi;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t rbx, rbp;
    uint64_t vector;
    uint64_t error_code;
    /* CPU interrupt frame */
    uint64_t rip;
    uint64_t cs;
    uint64_t rflags;
    uint64_t rsp;
    uint64_t ss;
};

/* KGDB (v4.2.6) - Breakpoint entry */
struct kgdb_bp {
    uint64_t addr;
    uint8_t  saved_byte;
    int      active;
};

/* KGDB (v4.2.6) - Symbol table entry */
struct kgdb_sym {
    const char *name;
    uint64_t    addr;
};

/* KGDB (v4.2.6) - Debugger state */
struct kgdb_state {
    struct kgdb_bp bps[KGDB_MAX_BREAKPOINTS];
    int            bp_count;
    int            single_step;
    uint64_t       step_bp_addr;
    int            initialized;
    int            in_handler;          /* re-entrancy guard */
};

/* KGDB (v4.2.6) - Public API */
void kgdb_init(void);
int  kgdb_breakpoint_set(uint64_t addr);
int  kgdb_breakpoint_clear(uint64_t addr);
void kgdb_handle_exception(struct kgdb_exc_frame *frame);
void kgdb_handle_debug(struct kgdb_exc_frame *frame);
int  kgdb_is_initialized(void);

/* KGDB (v4.2.6) - Symbol resolution */
void kgdb_symbol_register(const char *name, uint64_t addr);
const char *kgdb_lookup_symbol(uint64_t addr, uint64_t *offset);

/* KGDB_RSP (v4.2.7) - GDB Remote Serial Protocol support */
/*
 * kgdb_handle_remote: Process a single byte from the GDB RSP serial stream.
 *
 * Implements a minimal GDB remote-serial-protocol target ("stub" is
 * GDB's own term for the target-side agent) supporting:
 *   ?  — Report signal
 *   g  — Read all registers
 *   G  — Write all registers
 *   m  — Read memory (addr,len)
 *   M  — Write memory (addr,len:data)
 *   s  — Single step
 *   c  — Continue
 *   Z0 — Set breakpoint (addr,kind)
 *   z0 — Remove breakpoint (addr,kind)
 *
 * @c: the incoming byte from the serial port.
 * Returns: 1 if the handler should continue polling, 0 if execution
 *          should resume (c / s command).
 */
int kgdb_handle_remote(char c);

/*
 * S2 (v4.8.0) - GDB RSP target wiring.
 *
 * The stub is armed by kgdb_init() when the kernel command line contains
 * `kgdb` or `kgdb=1`; it then speaks the RSP protocol on COM2 (0x2F8) and
 * forwards INT3/#DB stop frames to the host debugger.
 *
 * kgdb_poll: called from the idle loop.  Consumes COM2 RX bytes (ring
 * buffer filled by the IRQ3 handler, or direct polling) and enters a
 * stop context when the debugger has traffic to deliver (attach/break-in).
 * A no-op when the stub is not armed.
 *
 * kgdb_serial_irq: COM2 receive interrupt (IRQ3 -> vector 0x23) entry,
 * registered in irq.c; drains the 16550 FIFO into the stub's RX ring.
 */
void kgdb_poll(void);
void kgdb_serial_irq(void *frame);

#endif /* KGDB_H */