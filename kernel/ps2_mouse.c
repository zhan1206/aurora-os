/*
 * ps2_mouse.c - PS/2 auxiliary-port (i8042) mouse driver
 *
 * S1 (1.0 backlog): the compositor's input entry points
 * drm_input_handle_mouse_move() / drm_input_handle_mouse_button() in drm.c
 * were fully implemented but had ZERO callers, and the kernel had no pointing
 * device driver at all: keyboard.c only handles IRQ1.  This driver brings up
 * the i8042 auxiliary port, decodes the standard 3-byte PS/2 mouse packet
 * (9-bit signed deltas + button bits) and feeds the compositor.
 *
 * Interrupt discipline:
 *   - the IRQ12 stub (arch/x86_64/ps2_mouse_handler.S) saves the GPRs, calls
 *     ps2_mouse_c_handler() and sends the LAPIC + 8259 EOIs;
 *   - the C handler only reads the controller data port and updates the
 *     cursor position (pure arithmetic: no logging, no allocation);
 *   - button PRESS transitions are latched for the task-context poll
 *     (gui_input.c).  The click handler calls log_printf() on a focus change
 *     and must never run inside an ISR where it could deadlock on the log
 *     lock held by the interrupted context.
 *
 * The controller probe is bounded (no infinite waits): a machine without an
 * auxiliary device (or without an i8042 at all) logs one honest WARN line and
 * leaves the cursor at the compositor's initial position.
 */

#include "include/log.h"
#include "include/portio.h"
#include "apic.h"
#include "drm.h"
#include "smp.h"      /* irq_save / irq_restore for the button latch */
#include <stdint.h>

/* ================================================================
 * i8042 controller registers / commands
 * ================================================================ */
#define I8042_DATA_PORT    0x60
#define I8042_STATUS_PORT  0x64
#define I8042_CMD_PORT     0x64

#define I8042_STATUS_OBF       0x01   /* output buffer full */
#define I8042_STATUS_IBF       0x02   /* input buffer full */
#define I8042_STATUS_AUX_DATA  0x20   /* byte came from the auxiliary port */

#define I8042_CMD_READ_CFG     0x20
#define I8042_CMD_WRITE_CFG    0x60
#define I8042_CMD_DISABLE_AUX  0xA7
#define I8042_CMD_ENABLE_AUX   0xA8
#define I8042_CMD_DISABLE_KBD  0xAD
#define I8042_CMD_ENABLE_KBD   0xAE
#define I8042_CMD_SEND_TO_AUX  0xD4

#define PS2_MOUSE_SET_DEFAULTS     0xF6   /* 3-byte packets, 100 Hz, 4 cnt/mm */
#define PS2_MOUSE_ENABLE_REPORT    0xF4
#define PS2_MOUSE_ACK              0xFA
#define PS2_MOUSE_RESEND           0xFE

/* One bounded spin per controller handshake step.  The i8042 answers in a
 * few microseconds; 100k port reads are ~1 ms even under TCG. */
#define I8042_TIMEOUT 100000

/* IRQ12 is delivered to vector 0x2C (44) - see irq_init(). */
#define PS2_MOUSE_VECTOR 0x2C

/* ================================================================
 * State
 * ================================================================ */
#define PS2_STATE_UNPROBED 0
#define PS2_STATE_READY    1
#define PS2_STATE_ABSENT  (-1)

static int g_ps2_state = PS2_STATE_UNPROBED;
static uint8_t g_packet[3];
static int g_packet_len;
static uint8_t g_buttons;

/* Latched button presses (bit0=left, bit1=right, bit2=middle).  Written by
 * the IRQ handler, consumed by ps2_mouse_take_buttons() in task context. */
static volatile uint8_t g_button_presses;

/* FIXED (v4.11.0): P0-8 — pending relative motion.  IRQ12 must not walk the
 * compositor's window list or touch a client event queue (both are protected
 * by the GUI lock and may be mid-update in task context); it only accumulates
 * deltas here.  ps2_mouse_take_motion() is the task-context consumer. */
static volatile int g_pending_dx;
static volatile int g_pending_dy;
#define PS2_MOUSE_MAX_PENDING 100000   /* saturate absurd accumulations */

/* ================================================================
 * i8042 primitives
 * ================================================================ */

/* Wait until the controller accepts a byte for the input buffer. */
static int i8042_wait_write(void) {
    for (int i = 0; i < I8042_TIMEOUT; i++) {
        if (!(inb(I8042_STATUS_PORT) & I8042_STATUS_IBF)) return 0;
    }
    return -1;
}

/* Wait until a byte is available in the output buffer. */
static int i8042_wait_read(void) {
    for (int i = 0; i < I8042_TIMEOUT; i++) {
        if (inb(I8042_STATUS_PORT) & I8042_STATUS_OBF) return 0;
    }
    return -1;
}

/* Discard whatever the controller still holds (stale OVMF/boot bytes). */
static void i8042_flush(void) {
    for (int i = 0; i < 64; i++) {
        if (!(inb(I8042_STATUS_PORT) & I8042_STATUS_OBF)) break;
        (void)inb(I8042_DATA_PORT);
    }
}

static int i8042_write_cmd(uint8_t cmd) {
    if (i8042_wait_write() < 0) return -1;
    outb(I8042_CMD_PORT, cmd);
    return 0;
}

static int i8042_write_data(uint8_t data) {
    if (i8042_wait_write() < 0) return -1;
    outb(I8042_DATA_PORT, data);
    return 0;
}

/*
 * Read one output-buffer byte.  @want_aux selects the source the caller
 * expects: the status register bit 5 tells whether the byte came from the
 * auxiliary port (mouse) or the keyboard.  A byte from the other source is
 * left in place for its own IRQ handler.
 */
static int i8042_read_data(uint8_t *out, int want_aux) {
    if (!out) return -1;
    if (i8042_wait_read() < 0) return -1;
    uint8_t status = inb(I8042_STATUS_PORT);
    int is_aux = (status & I8042_STATUS_AUX_DATA) != 0;
    if (want_aux ? !is_aux : is_aux) return -1;
    *out = inb(I8042_DATA_PORT);
    return 0;
}

/*
 * Send one command byte to the auxiliary device and wait for its ACK.
 *
 * The auxiliary interrupt is still masked in the controller config byte at
 * this point, so the ACK has to be polled; enabling IRQ12 before the
 * handshake would make the IRQ handler steal the ACK bytes as packet data.
 */
static int ps2_mouse_command(uint8_t cmd) {
    if (i8042_write_cmd(I8042_CMD_SEND_TO_AUX) < 0) return -1;
    if (i8042_write_data(cmd) < 0) return -1;
    for (int attempt = 0; attempt < 3; attempt++) {
        uint8_t reply;
        if (i8042_read_data(&reply, 1) < 0) return -1;
        if (reply == PS2_MOUSE_ACK) return 0;
        if (reply != PS2_MOUSE_RESEND) return -1;
        /* 0xFE = resend: write the command byte again. */
        if (i8042_write_data(cmd) < 0) return -1;
    }
    return -1;
}

/* ================================================================
 * Packet decode (called from IRQ12 context)
 * ================================================================ */
static void ps2_mouse_packet_byte(uint8_t b) {
    if (g_packet_len == 0) {
        /* The first packet byte always has bit 3 set; anything else is
         * residual noise (e.g. a late ACK) and must not shift the stream. */
        if (!(b & 0x08)) return;
    }
    g_packet[g_packet_len++] = b;
    if (g_packet_len < 3) return;
    g_packet_len = 0;

    uint8_t flags = g_packet[0];
    /* 9-bit two's-complement deltas: bit 4/5 of the flag byte is the sign
     * extension bit for x/y. */
    int dx = (int)g_packet[1] - ((flags & 0x10) ? 256 : 0);
    int dy = (int)g_packet[2] - ((flags & 0x20) ? 256 : 0);

    if (dx || dy) {
        /* PS/2 reports +y upwards; the compositor's screen y grows downwards.
         * FIXED (v4.11.0): P0-8 — latch instead of calling the compositor
         * from IRQ context. */
        int ndx = g_pending_dx + dx;
        int ndy = g_pending_dy - dy;
        if (ndx > PS2_MOUSE_MAX_PENDING) ndx = PS2_MOUSE_MAX_PENDING;
        if (ndx < -PS2_MOUSE_MAX_PENDING) ndx = -PS2_MOUSE_MAX_PENDING;
        if (ndy > PS2_MOUSE_MAX_PENDING) ndy = PS2_MOUSE_MAX_PENDING;
        if (ndy < -PS2_MOUSE_MAX_PENDING) ndy = -PS2_MOUSE_MAX_PENDING;
        g_pending_dx = ndx;
        g_pending_dy = ndy;
    }

    uint8_t buttons = flags & 0x07;   /* bit0=left, bit1=right, bit2=middle */
    uint8_t pressed = (uint8_t)(buttons & ~g_buttons);
    g_buttons = buttons;
    if (pressed) {
        /* IRQ handler already runs with interrupts disabled. */
        g_button_presses |= pressed;
    }
}

/*
 * IRQ12 C entry point.  Called by the assembly stub with a pointer to the
 * saved register frame.
 */
void ps2_mouse_c_handler(void *stack) {
    (void)stack;
    if (g_ps2_state != PS2_STATE_READY) return;

    /* Drain bytes that belong to the auxiliary port.  A byte flagged as
     * keyboard data is left for IRQ1 (keyboard_c_handler owns it). */
    for (int i = 0; i < 8; i++) {
        uint8_t status = inb(I8042_STATUS_PORT);
        if (!(status & I8042_STATUS_OBF)) break;
        if (!(status & I8042_STATUS_AUX_DATA)) break;
        ps2_mouse_packet_byte(inb(I8042_DATA_PORT));
    }
}

/* ================================================================
 * Public API
 * ================================================================ */

/*
 * Probe and initialise the PS/2 auxiliary device.
 *
 * Returns 0 when the mouse is ready and IRQ12 is routed, -1 when there is no
 * auxiliary device (already logged) or the controller did not answer.
 */
int ps2_mouse_init(void) {
    if (g_ps2_state != PS2_STATE_UNPROBED) {
        return g_ps2_state == PS2_STATE_READY ? 0 : -1;
    }
    g_ps2_state = PS2_STATE_ABSENT;   /* assume absent until the probe passes */

    i8042_flush();

    /* Quiesce both devices while the controller is reconfigured. */
    if (i8042_write_cmd(I8042_CMD_DISABLE_KBD) < 0 ||
        i8042_write_cmd(I8042_CMD_DISABLE_AUX) < 0) {
        log_printf(LOG_LEVEL_WARN,
                   "ps2: i8042 controller not responding; no PS/2 mouse\n");
        return -1;
    }
    i8042_flush();

    /* Read the configuration byte so the keyboard settings are preserved. */
    uint8_t config = 0;
    if (i8042_write_cmd(I8042_CMD_READ_CFG) < 0 ||
        i8042_read_data(&config, 0) < 0) {
        log_printf(LOG_LEVEL_WARN,
                   "ps2: cannot read i8042 configuration; no PS/2 mouse\n");
        (void)i8042_write_cmd(I8042_CMD_ENABLE_KBD);
        return -1;
    }

    /* Enable the auxiliary port, then probe the device with defaults +
     * data reporting.  No ACK means no mouse (or a dead port). */
    int probe_ok = (i8042_write_cmd(I8042_CMD_ENABLE_AUX) == 0) &&
                   (ps2_mouse_command(PS2_MOUSE_SET_DEFAULTS) == 0) &&
                   (ps2_mouse_command(PS2_MOUSE_ENABLE_REPORT) == 0);

    if (!probe_ok) {
        log_printf(LOG_LEVEL_WARN,
                   "ps2: no PS/2 auxiliary mouse answered (probe ACK timeout)\n");
        i8042_flush();
        (void)i8042_write_cmd(I8042_CMD_ENABLE_KBD);
        return -1;
    }

    /* IRQ12 on: set the auxiliary interrupt bit, clear both clock-disable
     * bits, keep the keyboard bit and the translation bit as the firmware
     * left them.  Any bytes a mouse packet left in the output buffer while
     * the probe ran are dropped first, so the IRQ handler starts on a packet
     * boundary. */
    config |= 0x03;
    config &= (uint8_t)~0x30;
    i8042_flush();
    if (i8042_write_cmd(I8042_CMD_WRITE_CFG) < 0 ||
        i8042_write_data(config) < 0) {
        log_printf(LOG_LEVEL_WARN, "ps2: cannot enable IRQ12 in i8042 config\n");
        i8042_flush();
        (void)i8042_write_cmd(I8042_CMD_ENABLE_KBD);
        return -1;
    }

    /* Re-enable the keyboard interface (it was only disabled for the probe). */
    (void)i8042_write_cmd(I8042_CMD_ENABLE_KBD);

    /*
     * Route IRQ12 to vector 0x2C.  After ACPI setup the line is delivered by
     * the IOAPIC (the 8259 is masked); ioapic_route() is a no-op when no
     * IOAPIC exists, so also unmask IRQ12 on the slave 8259 for the PIC
     * fallback path.  Both EOIs are issued by the IRQ stub, exactly like the
     * IRQ1 keyboard path does.
     */
    ioapic_route(12, PS2_MOUSE_VECTOR, lapic_get_cached_id());
    outb(0xA1, (uint8_t)(inb(0xA1) & (uint8_t)~0x10));

    g_packet_len = 0;
    g_buttons = 0;
    g_button_presses = 0;
    g_pending_dx = 0;
    g_pending_dy = 0;
    g_ps2_state = PS2_STATE_READY;
    log_printf(LOG_LEVEL_INFO,
               "ps2: mouse ready (IRQ12 -> vector 0x%x, 3-byte packets)\n",
               PS2_MOUSE_VECTOR);
    return 0;
}

/*
 * Take (and clear) the latched button presses.  Task-context only: the
 * caller converts the bits into drm_input_handle_mouse_button() calls, which
 * may log a focus change.
 *
 * Returns a bitmask: bit0=left, bit1=right, bit2=middle.
 */
uint8_t ps2_mouse_take_buttons(void) {
    uint64_t flags = irq_save();
    uint8_t pressed = g_button_presses;
    g_button_presses = 0;
    irq_restore(flags);
    return pressed;
}

/*
 * FIXED (v4.11.0): P0-8 — take (and clear) the accumulated relative motion.
 *
 * Task-context only: the compositor cursor/event delivery runs here, not in
 * IRQ12.  Returns 1 when there was any motion; the deltas are already in
 * screen orientation (y grows downwards).
 */
int ps2_mouse_take_motion(int *dx, int *dy) {
    uint64_t flags = irq_save();
    int ddx = g_pending_dx;
    int ddy = g_pending_dy;
    g_pending_dx = 0;
    g_pending_dy = 0;
    irq_restore(flags);

    if (dx) *dx = ddx;
    if (dy) *dy = ddy;
    return (ddx != 0 || ddy != 0) ? 1 : 0;
}
