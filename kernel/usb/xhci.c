/*
 * xhci.c - xHCI (eXtensible Host Controller Interface) driver
 *
 * Initializes USB 3.x host controllers, manages device slots, endpoints,
 * and transfer rings.  Provides low-level transport for USB control,
 * bulk, and interrupt transfers.
 *
 * // USB (v4.2.6)  — FIXED (v4.3.9): BUILD-04 — Fix nested comment
 */
#include "xhci.h"
#include "xhci_dma.h"  /* XHCI_DMA (v4.2.7) */
#include "usb.h"
#include "hid.h"       /* FIXED (v4.11.0): P0-10 — class-driver detach hooks */
#include "storage.h"   /* FIXED (v4.11.0): P0-10/P2-48 */
#include "../pci.h"
#include "../include/log.h"
#include "../include/string.h"
#include "../include/errno.h"   /* FIXED (v4.14.0): -EAGAIN for a busy transfer ring */
#include "../include/arch.h"
#include "../smp.h"
#include "../mem.h"
#include <stdint.h>

/* ================================================================
 * Global Lists
 * ================================================================ */
static struct xhci_controller *xhci_ctrl_list = NULL;
static struct usb_device      *usb_dev_list     = NULL;
static struct usb_device      *usb_dev_tail     = NULL;

/*
 * FIXED (v4.11.0): P0-10 — forward declarations for the teardown helpers.
 * usb_device_remove_dev() must detach the class drivers (HID, mass storage)
 * before the usb_device memory goes away, and xhci_release_slot() must drop
 * stale routed events / interrupt-IN bounce entries for the slot it releases.
 */
static void usb_device_remove_dev(struct usb_device *dev);
static void xhci_event_records_drop_slot(struct xhci_controller *hc,
                                         uint8_t slot_id);
static void xhci_int_in_bounce_drop_slot(struct xhci_controller *hc,
                                         uint8_t slot_id, int free_dma);

/*
 * FIXED (v4.5.2): R-02 — real init outcome for the boot log.
 * The boot log printed "driver: xHCI USB OK" even when xhci_init() had just
 * logged "no USB 3.0 controllers found".  Recorded by xhci_init():
 *   0 = absent (no matching PCI device), 1 = ready, -1 = failed.
 */
static int g_xhci_status = 0;

/*
 * FIXED (v4.4.4): P1-8 — xHCI event ring: protect with spinlock.
 * The event ring is consumed by both the interrupt handler and
 * command submission code.  Without synchronization, entries can
 * be consumed twice or missed.
 */
static spinlock_t xhci_event_lock = {0};

/*
 * Release one device slot.
 * FIXED (v4.6.0): RPT-§12.1 — removal freed the context/rings without
 * telling the controller (no Disable Slot command), leaving it with a
 * stale slot and the DCBAA entry pointing at freed memory.  Send the
 * command first, then clear DCBAA and free.
 *
 * FIXED (v4.11.0): P0-9 — a slot is only freed when the Disable Slot command
 * actually completed.  Without that completion the controller may still be
 * reading the device context and the endpoint rings; freeing them would hand
 * live DMA memory back to the allocator, and the device (or a malicious
 * USB device) could then DMA into unrelated kernel objects.  In that case the
 * controller is marked dead and the slot's DMA memory is leaked on purpose.
 */
static void xhci_release_slot(struct xhci_controller *hc, uint8_t slot_id) {
    if (!hc || slot_id == 0 || slot_id > hc->max_slots) return;

    struct xhci_device_slot *slot = &hc->slots[slot_id];
    if (!slot->enabled) return;

    struct xhci_trb cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.control = (uint32_t)(XHCI_TRB_DISABLE_SLOT << XHCI_TRB_TYPE_SHIFT)
                | ((uint32_t)slot_id << 24);
    int disabled = hc->dead ? -1 : xhci_send_command(hc, &cmd);

    if (disabled != 0) {
        hc->dead = 1;
        log_printf(LOG_LEVEL_ERR,
                   "xHCI: slot %u could not be disabled; controller marked dead,"
                   " slot DMA memory intentionally leaked\n", slot_id);
        /* Stop using the slot, but keep the pointers (the memory is leaked,
         * never freed).  memset()ing the slot would hide the leak and the
         * state from later diagnostics. */
        slot->enabled = 0;
        slot->addressed = 0;
        slot->configured = 0;
        /* Stale completions for this slot must never be matched by the next
         * device that happens to be assigned the same slot ID. */
        xhci_event_records_drop_slot(hc, slot_id);
        xhci_int_in_bounce_drop_slot(hc, slot_id, 0);
        return;
    }

    if (hc->dcbaa) hc->dcbaa[slot_id] = 0;
    if (slot->ctx) {
        free_page(slot->ctx);      /* L2: page-aligned device context */
        slot->ctx = NULL;
    }
    for (int ep = 0; ep < 32; ep++) {
        if (slot->ep_ring[ep].trbs) {
            free_page(slot->ep_ring[ep].trbs);
            slot->ep_ring[ep].trbs = NULL;
        }
    }
    /* The slot is disabled: the controller no longer owns this slot's rings
     * or the interrupt-IN bounce buffers it was DMAing into. */
    xhci_event_records_drop_slot(hc, slot_id);
    xhci_int_in_bounce_drop_slot(hc, slot_id, 1);
    memset(slot, 0, sizeof(*slot));
}

/* ================================================================
 * USB Device List Management
 * ================================================================ */
void usb_device_add(struct usb_device *dev) {
    if (!dev) return;
    if (usb_dev_tail) {
        usb_dev_tail->next = dev;
    } else {
        usb_dev_list = dev;
    }
    usb_dev_tail = dev;
    dev->next = NULL;
}

struct usb_device *usb_device_list(void) {
    return usb_dev_list;
}

/* FIXED (v4.2.7): BUG-XHCI-HOTPLUG — Remove a USB device from the tracking
 * list when it is physically disconnected.  Searches by root_port and
 * controller pointer, then unlinks the device from the global list.
 *
 * FIXED (v4.11.0): P0-10 — this exported entry point used to duplicate the
 * (broken) removal logic: it freed the usb_device without detaching the HID
 * and mass-storage class drivers that still pointed at it.  It now goes
 * through the one removal path, usb_device_remove_dev(). */
void usb_device_remove(struct xhci_controller *hc, uint32_t port) {
    struct usb_device *dev = usb_dev_list;
    while (dev) {
        if (dev->hc == hc && dev->root_port == (uint8_t)(port + 1)) {
            usb_device_remove_dev(dev);
            return;
        }
        dev = dev->next;
    }
}

struct usb_device *usb_find_by_class(uint8_t class_code) {
    struct usb_device *dev = usb_dev_list;
    while (dev) {
        if (dev->dev_desc.bDeviceClass == class_code) {
            return dev;
        }
        for (int i = 0; i < dev->num_interfaces; i++) {
            if (dev->interfaces[i].interface_class == class_code) {
                return dev;
            }
        }
        dev = dev->next;
    }
    return NULL;
}

/* FIXED (v4.9.3): XHCI-BOUNCE-IN/BULK — the old virt_to_phys(vaddr) macro
 * (a plain virtual-to-physical cast that only worked inside the 1 GiB
 * identity map) is gone: caller buffers now go through the xhci_dma_alloc()
 * bounce buffers used by the control-transfer path. */

/* ================================================================
 * Real-time wait bounds
 *
 * FIXED (v4.6.0): RPT-§12.1 — the "5000000 iterations" timeouts were not
 * time bounds.  The invariant TSC advances at a fixed real-time rate; the
 * budget assumes at most a 4 GHz TSC (see nvme.c for the reasoning).
 * ================================================================ */
#define XHCI_TIMEOUT_MS           5000U
#define XHCI_TSC_CYCLES_PER_MS    4000000ULL
#define XHCI_SPIN_MAX_ITER        200000000U
/* FIXED (v4.11.0): P2-51 — port reset waits used a fixed iteration count.
 * A real wall-clock bound means a slow CPU cannot turn the wait into tens of
 * seconds and a fast CPU cannot declare a valid reset dead early. */
#define XHCI_PORT_RESET_TIMEOUT_MS 1000U

/*
 * FIXED (v4.11.0): P0-9 / P1-31 — outcome of xhci_wait_transfer().  The
 * timeout case is distinct from a failed completion because only the former
 * may leave the controller owning the TD's DMA buffer.
 */
#define XHCI_XFER_OK        0
#define XHCI_XFER_ERROR    (-1)
#define XHCI_XFER_TIMEOUT  (-2)

static inline uint64_t xhci_rdtsc(void) {
    uint32_t lo, hi;
    asm volatile ("rdtsc" : "=a"(lo), "=d"(hi) : : "memory");
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static int xhci_deadline_expired(uint64_t start_tsc, uint32_t timeout_ms) {
    uint64_t budget = (uint64_t)timeout_ms * XHCI_TSC_CYCLES_PER_MS;
    if (budget == 0) budget = XHCI_TSC_CYCLES_PER_MS;
    return (xhci_rdtsc() - start_tsc) >= budget;
}

/* ================================================================
 * FIXED (v4.9.3): XHCI-SPEED-MAP — single Port Speed ID (PSI) mapping.
 *
 * Per xHCI 1.1 §4.19.1: 1 = Full Speed, 2 = Low Speed, 3 = High Speed,
 * 4 = SuperSpeed, 5 = SuperSpeedPlus.  The returned value is also the speed
 * code stored in the slot context (DW0 bits 23:20).  The cold-plug path and
 * the hot-plug path used two different copies of this table; the hot-plug
 * copy still said LOW=1/FULL=2, so a hot-plugged low-/full-speed device was
 * programmed with the wrong EP0 max packet size and Address Device failed.
 * Both sites now call this one helper so a third copy cannot drift.
 * ================================================================ */
static uint8_t xhci_port_speed_id_to_speed(uint32_t speed_id) {
    switch (speed_id) {
    case XHCI_PORT_SPEED_FULL:       return 1;
    case XHCI_PORT_SPEED_LOW:        return 2;
    case XHCI_PORT_SPEED_HIGH:       return 3;
    case XHCI_PORT_SPEED_SUPER:      return 4;
    case XHCI_PORT_SPEED_SUPER_PLUS: return 5;
    default:                         return 3;   /* assume high speed */
    }
}

static void xhci_event_dispatch(struct xhci_controller *hc);
static void xhci_update_erdp(struct xhci_controller *hc);
static void xhci_handle_port_status_change(struct xhci_controller *hc,
                                           uint32_t port_id);

/* ================================================================
 * MMIO Access Helpers
 * ================================================================ */
/* FIXED (v4.2.7): BUG-XHCI-6 - add MMIO ordering barriers for uncacheable memory */
static inline uint32_t xhci_read32(volatile uint32_t *addr) {
    __sync_synchronize();
    return *addr;
}

static inline uint64_t xhci_read64(volatile uint64_t *addr) {
    __sync_synchronize();
    return *addr;
}

static inline void xhci_write32(volatile uint32_t *addr, uint32_t val) {
    __sync_synchronize();
    *addr = val;
    __sync_synchronize();
}

static inline void xhci_write64(volatile uint64_t *addr, uint64_t val) {
    __sync_synchronize();
    *addr = val;
    __sync_synchronize();
}

static inline uint32_t xhci_read_op(struct xhci_controller *hc, uint32_t offset) {
    return xhci_read32((volatile uint32_t *)((uintptr_t)hc->operational + offset));
}

static inline void xhci_write_op(struct xhci_controller *hc, uint32_t offset, uint32_t val) {
    xhci_write32((volatile uint32_t *)((uintptr_t)hc->operational + offset), val);
}

static inline uint64_t xhci_read_op64(struct xhci_controller *hc, uint32_t offset) {
    uint64_t lo = xhci_read_op(hc, offset);
    uint64_t hi = hc->ac64 ? xhci_read_op(hc, offset + 4) : 0;
    return lo | (hi << 32);
}

static inline void xhci_write_op64(struct xhci_controller *hc, uint32_t offset, uint64_t val) {
    xhci_write_op(hc, offset, (uint32_t)(val & 0xFFFFFFFFU));
    xhci_write_op(hc, offset + 4, (uint32_t)(val >> 32));
}

static inline uint32_t xhci_read_runtime(struct xhci_controller *hc, uint32_t offset) {
    return xhci_read32((volatile uint32_t *)((uintptr_t)hc->runtime + offset));
}

static inline void xhci_write_runtime(struct xhci_controller *hc, uint32_t offset, uint32_t val) {
    xhci_write32((volatile uint32_t *)((uintptr_t)hc->runtime + offset), val);
}

static inline uint32_t xhci_read_doorbell(struct xhci_controller *hc, uint32_t offset) {
    return xhci_read32((volatile uint32_t *)((uintptr_t)hc->doorbell + offset));
}

static inline void xhci_write_doorbell(struct xhci_controller *hc, uint32_t offset, uint32_t val) {
    xhci_write32((volatile uint32_t *)((uintptr_t)hc->doorbell + offset), val);
}

static inline uint32_t xhci_read_port(struct xhci_controller *hc, uint32_t port_index) {
    /* FIXED (v4.2.7): BUG-XHCI-PORT-BOUNDS — Explicit bounds check on port
     * index before array access.  hc->num_ports may lag behind the actual
     * hardware port count in some corner cases. */
    if (port_index >= hc->num_ports || port_index >= XHCI_MAX_PORTS) return 0;
    return xhci_read32((volatile uint32_t *)((uintptr_t)hc->operational + hc->port_offsets[port_index]));
}

static inline void xhci_write_port(struct xhci_controller *hc, uint32_t port_index, uint32_t val) {
    /* FIXED (v4.2.7): BUG-XHCI-PORT-BOUNDS — Same bounds check as read. */
    if (port_index >= hc->num_ports || port_index >= XHCI_MAX_PORTS) return;
    xhci_write32((volatile uint32_t *)((uintptr_t)hc->operational + hc->port_offsets[port_index]), val);
}

/* ================================================================
 * Transfer Ring Helpers
 * ================================================================ */
/*
 * FIXED (v4.6.0): RPT-§12.1 — the transfer ring used to overwrite its own
 * link TRB and never checked the wrap point, so after `size` TRBs the
 * controller followed a data TRB instead of a link and ran off the segment
 * (EP0 broke after ~6 control transfers).  The last slot is now reserved
 * for a Link TRB with TC set; enqueue publishes that link (with the current
 * producer cycle state) when it reaches the end and then toggles the PCS
 * before reusing slot 0.
 */
static void xhci_ring_init(struct xhci_transfer_ring *ring, uint32_t size) {
    memset(ring, 0, sizeof(*ring));
    if (size < 2) return;
    /* L2: a TRB ring must be at least 16-byte aligned — the low four bits of
     * the TR Dequeue Pointer are the DCS flag, so an address that is only
     * 8-byte aligned makes the controller dequeue from the wrong place and
     * the TD is never executed (observed as "transfer timed out" on the
     * first GET_DESCRIPTOR).  kmalloc cannot guarantee that alignment, so
     * every ring is backed by a zeroed page (<= 256 TRBs). */
    if (size > 256) size = 256;
    ring->size = size;
    ring->trbs = (struct xhci_trb *)alloc_page();
    if (!ring->trbs) {
        ring->size = 0;
        return;
    }
    memset(ring->trbs, 0, PAGE_SIZE);
    ring->phys_addr = (uint64_t)(uintptr_t)ring->trbs;
    ring->pcs = 1;
    ring->enqueue = 0;
    ring->dequeue = 0;

    /* The last TRB of the segment is the Link TRB.  It is not valid until a
     * TD reservation wraps the ring (xhci_ring_reserve_td() publishes it with
     * the current producer cycle and toggles the PCS); a TD therefore never
     * straddles the segment boundary.  TC tells the controller to toggle its
     * cycle state after following it. */
    struct xhci_trb *link = &ring->trbs[size - 1];
    link->parameter = ring->phys_addr;
    link->status = 0;
    link->control = (uint32_t)(XHCI_TRB_LINK << XHCI_TRB_TYPE_SHIFT)
                  | XHCI_TRB_TC;
}

/*
 * FIXED (v4.11.0): P1-31 — the transfer rings had no producer/consumer
 * synchronisation.  ring->dequeue was updated by nobody and xhci_ring_enqueue()
 * wrapped around and overwrote TRBs the controller had not consumed yet: after
 * one timed-out TD (whose TRB stayed live in the ring) a few more TDs walked
 * over it and the controller fetched a mix of old and new cycle bits.  The
 * model is now explicit:
 *
 *   - at most one TD is in flight per endpoint (ring->pending);
 *   - a TD is enqueued only after xhci_ring_reserve_td() proved that the whole
 *     TD fits in the current segment (wrapping early via the Link TRB, so a TD
 *     never crosses the segment boundary);
 *   - the Transfer Event for the TD means the controller consumed *all* of
 *     its TRBs, so xhci_ring_td_complete() can advance dequeue to enqueue;
 *   - a timeout sets ring->dead and the endpoint is not enqueued again until
 *     the slot/endpoint is re-initialised.
 */
static int xhci_ring_reserve_td(struct xhci_transfer_ring *ring, uint32_t ntrbs) {
    if (!ring || !ring->trbs || ring->size < 2) return -1;
    if (ring->dead || ring->pending) return -1;

    uint32_t usable = ring->size - 1;      /* last slot is the Link TRB */
    if (ntrbs == 0 || ntrbs > usable) return -1;

    if (ring->enqueue + ntrbs > usable) {
        /*
         * Not enough room before the Link TRB: the TD must not straddle it.
         * Fill the remaining TRBs of this segment with No-Op TDs, publish the
         * link for the current cycle, toggle the producer cycle state and
         * start the TD at slot 0.  The No-Ops matter: the controller's dequeue
         * is at ring->enqueue (the previous TD completed), so it has to walk
         * *through* the gap to reach the link instead of seeing a cycle
         * mismatch and stopping.
         */
        for (uint32_t i = ring->enqueue; i < usable; i++) {
            struct xhci_trb *gap = &ring->trbs[i];
            gap->parameter = 0;
            gap->status = 0;
            gap->control = (uint32_t)(XHCI_TRB_NOOP << XHCI_TRB_TYPE_SHIFT)
                         | ring->pcs;
        }
        struct xhci_trb *link = &ring->trbs[usable];
        link->control = (link->control & ~XHCI_TRB_C) | ring->pcs;
        ring->pcs ^= 1;
        ring->enqueue = 0;
    }
    return 0;
}

/* Append one TRB to a TD previously reserved with xhci_ring_reserve_td(). */
static void xhci_ring_td_enqueue(struct xhci_transfer_ring *ring,
                                 const struct xhci_trb *trb) {
    if (!ring || !trb || !ring->trbs || ring->size < 2) return;
    if (ring->enqueue >= ring->size - 1) return;   /* reserved: never wrap here */
    struct xhci_trb *dst = &ring->trbs[ring->enqueue++];
    dst->parameter = trb->parameter;
    dst->status = trb->status;
    dst->control = (trb->control & ~XHCI_TRB_C) | ring->pcs;
}

/* The controller reported completion of the whole TD: every TRB that was
 * queued for it (and nothing else) has been consumed, so the ring is empty
 * again. */
static void xhci_ring_td_complete(struct xhci_transfer_ring *ring) {
    if (!ring) return;
    ring->dequeue = ring->enqueue;
    ring->pending = 0;
    ring->pending_len = 0;
}

/* Mark the endpoint unusable after the controller's ownership became
 * ambiguous (timeout) or it reported a transfer error (halted endpoint). */
static void xhci_ring_td_fail(struct xhci_transfer_ring *ring, int timed_out) {
    if (!ring) return;
    ring->dead = 1;
    if (!timed_out) {
        ring->dequeue = ring->enqueue;
        ring->pending = 0;
        ring->pending_len = 0;
    }
}

/*
 * FIXED (v4.11.0): P1-31 — prepare a transfer ring for re-initialisation
 * (endpoint (re)configuration / re-addressing).  A ring with a TD in flight
 * must not be replaced.  A ring whose endpoint was declared dead may still be
 * owned by the controller (that is what dead means), so its backing page is
 * leaked instead of freed; only a clean ring is returned to the allocator.
 * Returns 0 on success (ring may be xhci_ring_init()ed), -1 if the caller
 * must not proceed.
 */
static int xhci_ring_prepare_reinit(struct xhci_transfer_ring *ring) {
    if (!ring) return -1;
    if (ring->pending) return -1;
    if (!ring->trbs) return 0;
    if (ring->dead) return 1;           /* leak: the controller may still use it */
    free_page(ring->trbs);
    ring->trbs = NULL;
    ring->size = 0;
    return 0;
}

/*
 * Command ring producer.  FIXED (v4.11.0): P1-27 — kept separate from the
 * transfer-TD path: commands are single-TRBs that may be in flight
 * concurrently, so the wrap is handled exactly as before while
 * hc->cmd_outstanding (not ring->pending) bounds the number of live TRBs.
 */
static uint64_t xhci_cmd_ring_enqueue_trb(struct xhci_transfer_ring *ring,
                                          const struct xhci_trb *trb) {
    if (!ring || !trb || !ring->trbs || ring->size < 2) return 0;

    uint32_t idx = ring->enqueue;
    if (idx >= ring->size - 1) {
        /* About to wrap: publish the link TRB with the current cycle state,
         * then switch to the next cycle. */
        struct xhci_trb *link = &ring->trbs[ring->size - 1];
        link->control = (link->control & ~XHCI_TRB_C) | ring->pcs;
        ring->pcs ^= 1;
        idx = 0;
    }
    ring->enqueue = idx + 1;
    struct xhci_trb *dst = &ring->trbs[idx];
    dst->parameter = trb->parameter;
    dst->status = trb->status;
    dst->control = (trb->control & ~XHCI_TRB_C) | ring->pcs;
    /* Physical address of the TRB, used to match the completion event. */
    return ring->phys_addr + (uint64_t)((uintptr_t)dst - (uintptr_t)ring->trbs);
}

/* ================================================================
 * Event Ring: raw dequeue, routed queue, dispatch
 *
 * FIXED (v4.6.0): RPT-§12.1 — one consumer owns the event ring and every
 * event is routed by type/slot/endpoint into a small pending queue instead
 * of being dropped by whichever polling loop happened to run first.
 * ================================================================ */
/*
 * FIXED (v4.15.0): P2-11 — copy the TRB INTO @out while xhci_event_lock is
 * still held.  The old version returned a bare pointer into the ring and the
 * caller copied it after the unlock: with more than one consumer (BSP idle
 * polling plus another CPU waiting on a completion) the other consumer could
 * advance ERDP and the controller could reuse the slot before the copy,
 * yielding a mismatched event or a duplicate completion for an in-flight TD
 * (xhci_dma_free of a buffer still being DMA'd).  Returns 1 when an event was
 * consumed, 0 when the ring had none.
 */
static int xhci_event_ring_dequeue_raw(struct xhci_controller *hc,
                                       struct xhci_trb *out) {
    if (!hc || !hc->event_ring || !out) return 0;

    uint64_t irq_flags = irq_save();
    spin_lock(&xhci_event_lock);

    uint32_t idx = hc->event_ring_dequeue;
    struct xhci_trb *evt = &hc->event_ring[idx];

    /* Check if the event is valid (cycle bit == consumer cycle state) */
    if ((evt->control & XHCI_TRB_C) != hc->event_ring_ccs) {
        spin_unlock(&xhci_event_lock);
        irq_restore(irq_flags);
        return 0;
    }

    /* Copy all 16 bytes under the lock (parameter/status/control). */
    out->parameter = evt->parameter;
    out->status    = evt->status;
    out->control   = evt->control;

    hc->event_ring_dequeue = (idx + 1) % XHCI_EVENT_RING_SIZE;
    if (hc->event_ring_dequeue == 0) {
        hc->event_ring_ccs ^= 1;
    }

    spin_unlock(&xhci_event_lock);
    irq_restore(irq_flags);
    return 1;
}

static void xhci_event_record_push(struct xhci_controller *hc, uint8_t type,
                                   uint8_t slot, uint8_t ep, uint16_t cc,
                                   uint32_t residual, uint64_t param) {
    uint64_t irq_flags = irq_save();
    spin_lock(&xhci_event_lock);

    uint32_t idx = XHCI_PENDING_EVENTS;   /* sentinel: none free */
    for (uint32_t i = 0; i < XHCI_PENDING_EVENTS; i++) {
        if (!hc->pending[i].valid) { idx = i; break; }
    }
    if (idx == XHCI_PENDING_EVENTS) {
        /*
         * FIXED (v4.15.1): P3-28 — overflow overwrote slot 0 blindly.  If that
         * slot held the in-flight COMMAND COMPLETE the waiting command timed
         * out and the controller was declared dead.  Evict a non-command
         * completion (port-status/transfer) instead; if every slot holds a
         * pending command completion, drop the incoming event rather than
         * lose a command result.
         */
        for (uint32_t i = 0; i < XHCI_PENDING_EVENTS; i++) {
            if (hc->pending[i].type != XHCI_EVT_COMMAND_COMPLETE) { idx = i; break; }
        }
        if (idx == XHCI_PENDING_EVENTS) {
            log_printf(LOG_LEVEL_WARN,
                       "xHCI: routed event queue full of command completions, dropping incoming type=%u\n",
                       (unsigned)type);
            spin_unlock(&xhci_event_lock);
            irq_restore(irq_flags);
            return;
        }
        log_printf(LOG_LEVEL_WARN,
                   "xHCI: routed event queue full, evicting non-command entry %u\n",
                   (unsigned)idx);
    }

    hc->pending[idx].valid = 1;
    hc->pending[idx].type = type;
    hc->pending[idx].slot_id = slot;
    hc->pending[idx].ep_id = ep;
    hc->pending[idx].cc = cc;
    hc->pending[idx].residual = residual;
    hc->pending[idx].param = param;

    spin_unlock(&xhci_event_lock);
    irq_restore(irq_flags);
}

/* Pop the first pending event matching type/slot/ep (0xFF = wildcard). */
static int xhci_event_record_pop(struct xhci_controller *hc, uint8_t type,
                                 uint8_t slot, uint8_t ep,
                                 struct xhci_event_record *out) {
    int found = 0;
    uint64_t irq_flags = irq_save();
    spin_lock(&xhci_event_lock);

    for (uint32_t i = 0; i < XHCI_PENDING_EVENTS; i++) {
        struct xhci_event_record *r = &hc->pending[i];
        if (!r->valid) continue;
        if (r->type != type) continue;
        if (slot != 0xFF && r->slot_id != slot) continue;
        if (ep != 0xFF && r->ep_id != ep) continue;
        if (out) *out = *r;
        r->valid = 0;
        found = 1;
        break;
    }

    spin_unlock(&xhci_event_lock);
    irq_restore(irq_flags);
    return found;
}

/* Pop a command-completion record that belongs to the given command TRB. */
static int xhci_event_record_pop_cmd(struct xhci_controller *hc,
                                     uint64_t cmd_phys,
                                     struct xhci_event_record *out) {
    int found = 0;
    uint64_t irq_flags = irq_save();
    spin_lock(&xhci_event_lock);
    for (uint32_t i = 0; i < XHCI_PENDING_EVENTS; i++) {
        struct xhci_event_record *r = &hc->pending[i];
        if (!r->valid || r->type != XHCI_EVT_COMMAND_COMPLETE) continue;
        if (r->param != cmd_phys) continue;
        if (out) *out = *r;
        r->valid = 0;
        found = 1;
        break;
    }
    spin_unlock(&xhci_event_lock);
    irq_restore(irq_flags);
    return found;
}

/*
 * FIXED (v4.11.0): P0-10/P1-31 — drop every routed completion that belongs to
 * a slot which is being torn down.  Without this a late Transfer Event from
 * the removed device stayed queued, and the next device assigned the same
 * slot ID (or a retried enumeration) could consume it as its own completion.
 */
static void xhci_event_records_drop_slot(struct xhci_controller *hc,
                                         uint8_t slot_id) {
    if (!hc) return;
    uint64_t irq_flags = irq_save();
    spin_lock(&xhci_event_lock);
    for (uint32_t i = 0; i < XHCI_PENDING_EVENTS; i++) {
        struct xhci_event_record *r = &hc->pending[i];
        if (r->valid && r->slot_id == slot_id) r->valid = 0;
    }
    spin_unlock(&xhci_event_lock);
    irq_restore(irq_flags);
}

/* Consume the next event from the ring and route it. */
static void xhci_event_dispatch(struct xhci_controller *hc) {
    struct xhci_trb evt;
    if (!xhci_event_ring_dequeue_raw(hc, &evt)) {
        return;
    }
    uint32_t type = (evt.control & XHCI_TRB_TYPE_MASK) >> XHCI_TRB_TYPE_SHIFT;
    uint32_t slot = (evt.control >> 24) & 0xFF;
    uint32_t cc   = (evt.status & XHCI_TRB_CC_MASK) >> XHCI_TRB_CC_SHIFT;

    switch (type) {
    case XHCI_EVT_COMMAND_COMPLETE:
        xhci_event_record_push(hc, (uint8_t)type, (uint8_t)slot, 0,
                               (uint16_t)cc, 0, evt.parameter);
        break;
    case XHCI_EVT_TRANSFER: {
        uint32_t ep = (evt.control >> 16) & 0x1F;
        xhci_event_record_push(hc, (uint8_t)type, (uint8_t)slot, (uint8_t)ep,
                               (uint16_t)cc, evt.status & XHCI_TRB_LEN_MASK,
                               evt.parameter);
        break;
    }
    case XHCI_EVT_PORT_STATUS_CHANGE: {
        uint32_t port_id = (uint32_t)((evt.parameter >> 24) & 0xFF);
        if (port_id >= 1 && port_id <= hc->num_ports) {
            /* Latch only: see the comment on pending_port_change. */
            hc->pending_port_change[port_id - 1] = 1;
        }
        break;
    }
    default:
        log_printf(LOG_LEVEL_DEBUG, "xHCI: event type %u (cc=%u) ignored\n",
                   (unsigned)type, (unsigned)cc);
        break;
    }
}

/* Acknowledge the interrupter's pending bit (RW1C). */
static void xhci_clear_interrupt_pending(struct xhci_controller *hc) {
    xhci_write_runtime(hc, XHCI_IMAN(0), XHCI_IMAN_IP);
}

/* ================================================================
 * Ring the Doorbell
 * ================================================================ */
void xhci_ring_doorbell(struct xhci_controller *hc, uint8_t slot_id,
                        uint8_t ep_id) {
    /*
     * FIXED (v4.6.0): RPT-§12.1 — the doorbell value is the *target*
     * (endpoint ID in bits 7:0, 0 = command ring); the slot is selected by
     * the doorbell register offset.  The old code OR'ed slot_id into the
     * same byte, so any slot other than 1 rang the wrong target.
     */
    uint32_t val = (uint32_t)ep_id & XHCI_DB_TARGET_MASK;
    xhci_write_doorbell(hc, xhci_doorbell_offset(slot_id), val);
    __sync_synchronize();
}

/* ================================================================
 * FIXED (v4.4.5): P2-04 — xHCI: update ERDP in polling path
 * Without updating ERDP in the poll path, the controller never sees
 * dequeue pointer advances and may stop posting events.
 * ================================================================ */
static void xhci_update_erdp(struct xhci_controller *hc) {
    uint64_t erdp = (hc->event_ring_phys
                  + (uint64_t)hc->event_ring_dequeue * sizeof(struct xhci_trb))
                  | XHCI_ERDP_EHB;
    xhci_write_runtime(hc, XHCI_ERDP_LO(0), (uint32_t)(erdp & 0xFFFFFFFFU));
    xhci_write_runtime(hc, XHCI_ERDP_HI(0), (uint32_t)(erdp >> 32));
}

/* ================================================================
 * Send Command via Command Ring
 * ================================================================ */
/*
 * Execute one command TRB and wait for its completion event.
 *
 * FIXED (v4.6.0): RPT-§12.1 — the command ring is now serialized with a
 * lock, the wait has a real (TSC-based) deadline, and the completion is
 * matched by its slot/type through the routed-event queue instead of
 * "first event wins" (which could be somebody else's transfer event).
 *
 * FIXED (v4.11.0): P1-27 — the submit and the completion wait are now two
 * separate phases.  The old code held cmd_lock with interrupts disabled for
 * the whole wait: up to 5 s of lost timer ticks on this CPU, and every other
 * CPU trying to issue an xHCI command spun with IF=0 for the same window
 * (hotplug processing could do that 8 times in a row and freeze the box).
 * Reserving the command-ring slot and ringing the doorbell still happen
 * under cmd_lock, so the producer side stays serialized; the completion is
 * then polled with interrupts enabled and no lock held.  A timeout marks the
 * controller dead (the ring state is unknown from then on) instead of
 * trying again and again with a wedged controller.
 */
static int xhci_command_execute(struct xhci_controller *hc,
                                struct xhci_trb *cmd_trb,
                                uint8_t slot_filter,
                                struct xhci_event_record *out) {
    if (!hc || !cmd_trb || !hc->cmd_ring.trbs) return -1;
    if (hc->dead) return -1;
    /* Completion matching is by command-TRB address; the slot hint is kept
     * for the callers' convenience and logging only. */
    (void)slot_filter;

    uint64_t flags = spin_lock_irqsave_ex(&hc->cmd_lock);
    if (hc->dead) {                 /* re-check under the lock */
        spin_unlock_irqrestore_ex(&hc->cmd_lock, flags);
        return -1;
    }
    uint32_t usable = hc->cmd_ring.size > 1 ? hc->cmd_ring.size - 1 : 0;
    if (usable == 0 || hc->cmd_outstanding >= usable) {
        /* Producer-side space check: the outstanding commands must never
         * overlap the TRB slot we are about to write. */
        spin_unlock_irqrestore_ex(&hc->cmd_lock, flags);
        log_printf(LOG_LEVEL_ERR,
                   "xHCI: command ring exhausted (%u outstanding); controller marked dead\n",
                   (unsigned)hc->cmd_outstanding);
        hc->dead = 1;
        return -1;
    }
    uint64_t cmd_phys = xhci_cmd_ring_enqueue_trb(&hc->cmd_ring, cmd_trb);
    if (cmd_phys == 0) {
        spin_unlock_irqrestore_ex(&hc->cmd_lock, flags);
        return -1;
    }
    hc->cmd_outstanding++;
    __sync_synchronize();
    xhci_write_doorbell(hc, 0, 0);
    __sync_synchronize();
    spin_unlock_irqrestore_ex(&hc->cmd_lock, flags);

    uint64_t start_tsc = xhci_rdtsc();
    uint64_t spins = 0;
    struct xhci_event_record rec;
    int result = -1;

    for (;;) {
        xhci_event_dispatch(hc);
        /* A command completion carries the address of *its* command TRB.
         * Matching on it (instead of type+slot only) is what keeps a stale
         * completion from a previous command from being consumed here. */
        if (xhci_event_record_pop_cmd(hc, cmd_phys, &rec)) {
            /* The controller consumed the command TRB: one slot is free. */
            uint64_t lock_flags = spin_lock_irqsave_ex(&hc->cmd_lock);
            if (hc->cmd_outstanding) hc->cmd_outstanding--;
            spin_unlock_irqrestore_ex(&hc->cmd_lock, lock_flags);
            if (rec.cc == XHCI_CC_SUCCESS) {
                if (out) *out = rec;
                result = 0;
            } else {
                log_printf(LOG_LEVEL_WARN, "xHCI: command failed, cc=%u\n",
                           (unsigned)rec.cc);
                result = -1;
            }
            break;
        }
        if (xhci_deadline_expired(start_tsc, XHCI_TIMEOUT_MS) ||
            ++spins > XHCI_SPIN_MAX_ITER) {
            /*
             * FIXED (v4.11.0): P0-9/P1-27 — the command TRB is already in the
             * controller's hands and the ring state is unknowable when no
             * completion arrives.  Never assume it is finished: mark the
             * controller dead so nothing else is submitted and the DMA memory
             * its callers own is leaked instead of freed (see the callers).
             */
            log_printf(LOG_LEVEL_ERR,
                       "xHCI: command timed out; controller marked dead"
                       " (command ring state unknown)\n");
            hc->dead = 1;
            result = -1;
            break;
        }
        asm volatile ("pause" ::: "memory");
    }

    xhci_update_erdp(hc);
    xhci_clear_interrupt_pending(hc);
    return result;
}

int xhci_send_command(struct xhci_controller *hc, struct xhci_trb *cmd_trb) {
    if (!hc || !cmd_trb) return -1;
    uint8_t slot = (uint8_t)((cmd_trb->control >> 24) & 0xFF);
    return xhci_command_execute(hc, cmd_trb, slot, NULL);
}

/* ================================================================
 * Enable Slot
 * ================================================================ */
/* FIXED (v4.2.7): BUG-XHCI-SLOT-ID — Read the slot ID from the command
 * completion event TRB instead of scanning the slots array.  The slot ID
 * is in the upper 8 bits (bits 31:24) of the event TRB control field.
 * Scanning the array is fragile because the array may have stale entries
 * or the hardware may assign a slot ID other than the first free slot. */
int xhci_enable_slot(struct xhci_controller *hc) {
    if (!hc || hc->dead) return -1;

    struct xhci_trb cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.control = (uint32_t)(XHCI_TRB_ENABLE_SLOT << XHCI_TRB_TYPE_SHIFT);

    struct xhci_event_record rec;
    memset(&rec, 0, sizeof(rec));
    if (xhci_command_execute(hc, &cmd, 0, &rec) != 0) {
        log_printf(LOG_LEVEL_WARN, "xHCI: enable slot command failed\n");
        return -1;
    }

    int slot_id = (int)rec.slot_id;
    if (slot_id <= 0 || slot_id > (int)hc->max_slots) {
        log_printf(LOG_LEVEL_WARN, "xHCI: enable slot failed, slot_id=%d\n", slot_id);
        return -1;
    }

    /* Initialize the slot */
    hc->slots[slot_id].slot_id = (uint8_t)slot_id;
    hc->slots[slot_id].enabled = 1;

    /* Allocate device context (DMA-safe, zeroed) */
    /* L2: the device context must be 64-byte aligned (xHCI 6.1); kmalloc
     * only guarantees 8/16 bytes, which made Address Device fail. */
    hc->slots[slot_id].ctx = (struct xhci_device_context *)alloc_page();
    hc->slots[slot_id].ctx_phys = (uint64_t)(uintptr_t)hc->slots[slot_id].ctx;
    if (hc->slots[slot_id].ctx)
        memset(hc->slots[slot_id].ctx, 0, sizeof(struct xhci_device_context));
    if (!hc->slots[slot_id].ctx) {
        log_printf(LOG_LEVEL_WARN, "xHCI: no memory for slot %d context\n", slot_id);
        hc->slots[slot_id].enabled = 0;
        return -1;
    }
    /* Set DCBAA entry */
    hc->dcbaa[slot_id] = hc->slots[slot_id].ctx_phys;
    __sync_synchronize();

    return slot_id;
}

/* ================================================================
 * Address Device
 * ================================================================ */
int xhci_address_device(struct xhci_controller *hc, uint8_t slot_id,
                        uint8_t root_port, uint8_t speed) {
    if (!hc || hc->dead || slot_id == 0 || slot_id > hc->max_slots) return -1;

    struct xhci_device_slot *slot = &hc->slots[slot_id];
    if (!slot->enabled || !slot->ctx) return -1;

    /*
     * Build input context.
     * FIXED (v4.6.0): RPT-§12.1 — the input context is DMA memory for the
     * controller, and the maximum packet size for EP0 depends on the port
     * speed: high/super-speed control endpoints require 64/512 bytes (the
     * hard-coded 8 made every control transfer on those ports fail with a
     * babble/transaction error).  Low/full speed devices start at 8.
     */
    uint64_t ictx_phys = 0;
    struct xhci_input_context *ictx = (struct xhci_input_context *)alloc_page();
    if (!ictx) return -1;
    memset(ictx, 0, PAGE_SIZE);
    ictx_phys = (uint64_t)(uintptr_t)ictx;

    /* Set add flags: add slot context (bit 0) and EP0 context (bit 1) */
    ictx->add_flags = XHCI_INPUT_ADD_SLOT | XHCI_INPUT_ADD_EP1;

    /*
     * L2: xHCI 6.2.2 field placement.
     *   DW0: Route String[19:0], Speed[23:20], Context Entries[31:27]
     *   DW1: Max Exit Latency[15:0], Root Hub Port Number[23:16]
     * The root hub port used to be written into DW0[23:16] (inside the
     * speed/route fields) and DW1 stayed zero, so every Address Device
     * command failed with TRB Error.
     */
    ictx->slot.ctx_0 = ((uint32_t)speed << XHCI_SLOT_CTX_SPEED_SHIFT)
                     | (1U << XHCI_SLOT_CTX_ENTRIES_SHIFT);
    ictx->slot.ctx_1 = ((uint32_t)root_port & 0xFFU)
                     << XHCI_SLOT_CTX_RH_PORT_SHIFT;

    uint16_t ep0_mps = 8;
    if (speed == 3) {           /* High Speed */
        ep0_mps = 64;
    } else if (speed == 4 || speed == 5) {  /* SuperSpeed / SuperSpeedPlus */
        ep0_mps = 512;
    }

    /*
     * EP0 context.  Endpoint Context DW1: MaxPacketSize[31:16],
     * MaxBurstSize[15:8], EP Type[5:3], CErr[2:1].  The old code put the
     * packet size in bits 15:0 and the type at bit 27, which is why
     * Address Device rejected the input context (MPS read as 0).
     */
    struct xhci_ep_context *ep0 = (struct xhci_ep_context *)(ictx + 1);
    ep0->ctx_1 = ((uint32_t)ep0_mps << 16)
               | ((uint32_t)XHCI_EP_TYPE_CONTROL << 3)
               | (3U << 1);            /* CErr = 3 */

    /* Allocate transfer ring for EP0.
     * FIXED (v4.11.0): P1-31 — never free a ring that is in flight or dead:
     * xhci_ring_prepare_reinit() leaks it instead when the controller may
     * still own it. */
    {
        int rr = xhci_ring_prepare_reinit(&slot->ep_ring[1]);
        if (rr < 0) {
            free_page(ictx);
            return -1;
        }
        if (rr > 0) {
            log_printf(LOG_LEVEL_WARN,
                       "xHCI: re-addressing slot %u over a dead EP0 ring;"
                       " old ring DMA memory leaked\n", slot_id);
        }
    }
    xhci_ring_init(&slot->ep_ring[1], 16);
    if (!slot->ep_ring[1].trbs) {
        free_page(ictx);
        return -1;
    }
    ep0->ctx_2 = (uint32_t)(slot->ep_ring[1].phys_addr & 0xFFFFFFFFU)
               | XHCI_EP_CTX_DCS;
    ep0->ctx_3 = (uint32_t)(slot->ep_ring[1].phys_addr >> 32);

    /* Average TRB length = 8 */
    ep0->ctx_4 = 8;

    /* Send Address Device command */
    struct xhci_trb cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.parameter = ictx_phys;
    cmd.control = (XHCI_TRB_ADDRESS_DEVICE << XHCI_TRB_TYPE_SHIFT)
                | ((uint32_t)slot_id << 24);

    int result = xhci_send_command(hc, &cmd);

    if (result == 0) {
        slot->addressed = 1;
        slot->speed = speed;
        slot->root_port = root_port;
        /* Extract assigned address from slot context */
        slot->address = (uint8_t)(slot->ctx->slot.ctx_3 & XHCI_SLOT_CTX_ADDR_MASK);
    }

    /*
     * FIXED (v4.11.0): P0-9 — the input context is DMA memory the controller
     * may still be reading if the Address Device command never completed.
     * Leak it (and the EP0 ring) when the controller was declared dead rather
     * than freeing memory a live DMA engine can still write.
     */
    if (hc->dead) {
        log_printf(LOG_LEVEL_ERR,
                   "xHCI: address device failed with controller dead;"
                   " input context and EP0 ring intentionally leaked\n");
        return result;
    }
    free_page(ictx);
    if (result != 0) {
        /* The command completed (with an error): the controller is done with
         * both the input context and the freshly initialised EP0 ring. */
        free_page(slot->ep_ring[1].trbs);
        slot->ep_ring[1].trbs = NULL;
        slot->ep_ring[1].size = 0;
    }
    return result;
}

/* ================================================================
 * Configure Endpoint
 * ================================================================ */
int xhci_configure_endpoint(struct xhci_controller *hc, uint8_t slot_id,
                            int ep_id, int ep_type, uint16_t max_packet_size,
                            uint8_t interval) {
    /* FIXED (v4.7.0): MaxBurst is a real context field (DW1[23:16]);
     * interrupt and bulk endpoints use burst 0 on this driver's transfers. */
    uint32_t max_burst = 0;
    if (!hc || hc->dead || slot_id == 0 || slot_id > hc->max_slots) return -1;
    if (ep_id < 0 || ep_id > 31) return -1;

    struct xhci_device_slot *slot = &hc->slots[slot_id];
    if (!slot->enabled) return -1;

    /*
     * FIXED (v4.2.7): BUG-XHCI-EPRING-LEAK - Free the old TRB array before
     * overwriting the ep_ring, but never when it is active or dead (see
     * xhci_ring_prepare_reinit()): freeing a ring the controller still owns
     * is a DMA-into-freed-memory bug (P1-31).
     */
    {
        int rr = xhci_ring_prepare_reinit(&slot->ep_ring[ep_id]);
        if (rr < 0) {
            log_printf(LOG_LEVEL_WARN,
                       "xHCI: endpoint %d has a transfer in flight; cannot reconfigure\n",
                       ep_id);
            return -1;
        }
        if (rr > 0) {
            log_printf(LOG_LEVEL_WARN,
                       "xHCI: slot %u ep %d was dead; old ring DMA memory leaked\n",
                       slot_id, ep_id);
        }
    }
    /* Allocate transfer ring for this endpoint */
    xhci_ring_init(&slot->ep_ring[ep_id], 32);
    if (!slot->ep_ring[ep_id].trbs) return -1;

    /* Build input context (DMA memory) */
    uint64_t ictx_phys = 0;
    struct xhci_input_context *ictx = (struct xhci_input_context *)alloc_page();
    if (!ictx) return -1;
    memset(ictx, 0, PAGE_SIZE);
    ictx_phys = (uint64_t)(uintptr_t)ictx;

    /*
     * FIXED (v4.6.0): RPT-§12.1 — the add-flags bit for DCI N is bit N
     * (slot context = bit 0, EP0 = bit 1), not N+1; the off-by-one meant the
     * interrupt endpoint was never actually added to the device context.
     * The slot context must be included as well so Context Entries covers
     * the new endpoint.
     */
    ictx->add_flags = XHCI_INPUT_ADD_SLOT | (uint32_t)(1U << ep_id);
    ictx->slot.ctx_0 = ((uint32_t)slot->speed << XHCI_SLOT_CTX_SPEED_SHIFT)
                     | ((uint32_t)ep_id << XHCI_SLOT_CTX_ENTRIES_SHIFT);
    ictx->slot.ctx_1 = ((uint32_t)slot->root_port & 0xFFU)
                     << XHCI_SLOT_CTX_RH_PORT_SHIFT;

    /* Locate the EP context in the input context */
    struct xhci_ep_context *ep = (struct xhci_ep_context *)(ictx + 1);
    ep = &ep[ep_id - 1]; /* EP contexts are 1-indexed in the array */

    /*
     * FIXED (v4.7.0): three context fields were written into the wrong bits.
     *   - EP Type is DW1[29:27] (not [13:11]); the old shift made every
     *     non-control endpoint "Not Valid", so Configure Endpoint failed and
     *     no USB device ever enumerated.
     *   - Interval is a DW0[23:16] field; writing it into DW1[23:16] put it
     *     in Max Burst Size (and left the real interval at 0).
     *   - MaxBurst is DW1[23:16]; it is now set explicitly for the
     *     interrupt/bulk endpoints this driver uses.
     */
    /* FIXED (v4.13.0): AUDIT-P2-32 — bInterval is speed-dependent in USB:
     * High-Speed interrupt endpoints encode 2^(bInterval-1) microframes and
     * full/low-speed ones 2^(bInterval-1) frames (= 8 * that in 125us units);
     * SuperSpeed uses bInterval directly.  The raw bInterval was written to
     * the xHCI Interval field, making real devices poll far too slowly. */
    uint32_t xinterval = (uint32_t)interval;
    if (ep_type == XHCI_EP_TYPE_INTERRUPT_IN || ep_type == XHCI_EP_TYPE_INTERRUPT_OUT) {
        uint8_t b = (uint8_t)interval;
        if (b < 1) b = 1;
        if (slot->speed == 3) {                 /* High Speed */
            uint32_t v = (b > 1) ? (1u << (uint32_t)(b - 1)) : 1u;
            xinterval = (v > 16u) ? 16u : v;
        } else if (slot->speed >= 4) {          /* SuperSpeed / SuperSpeedPlus */
            xinterval = (uint32_t)b;
        } else {                                /* Full / Low Speed */
            uint32_t v = (b > 1) ? (8u << (uint32_t)(b - 1)) : 8u;
            xinterval = (v > 255u) ? 255u : v;
        }
    }
    ep->ctx_0 = (xinterval & 0xFFU) << 16;
    /* EP DW1: MPS[31:16], MaxBurst[15:8], EP Type[5:3], CErr[2:1]. */
    ep->ctx_1 = ((uint32_t)(max_packet_size & 0xFFFFU) << 16)
              | ((uint32_t)(max_burst & 0xFFU) << 8)
              | ((uint32_t)ep_type << 3)
              | (3U << 1);

    ep->ctx_2 = (uint32_t)(slot->ep_ring[ep_id].phys_addr & 0xFFFFFFFFU)
              | XHCI_EP_CTX_DCS;
    ep->ctx_3 = (uint32_t)(slot->ep_ring[ep_id].phys_addr >> 32);

    ep->ctx_4 = 8;                    /* Average TRB Length */

    /* Send Configure Endpoint command */
    struct xhci_trb cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.parameter = ictx_phys;
    cmd.control = (XHCI_TRB_CONFIGURE_EP << XHCI_TRB_TYPE_SHIFT)
                | ((uint32_t)slot_id << 24);

    int result = xhci_send_command(hc, &cmd);

    /*
     * FIXED (v4.11.0): P0-9 — never free the input context while a dead
     * controller might still be reading it.  On a normal error completion the
     * controller has consumed it and the caller's failure path can clean up.
     */
    if (hc->dead) {
        log_printf(LOG_LEVEL_ERR,
                   "xHCI: configure endpoint failed with controller dead;"
                   " input context intentionally leaked\n");
        return result;
    }
    free_page(ictx);
    return result;
}

/* ================================================================
 * Get Port Status
 * ================================================================ */
uint32_t xhci_get_port_status(struct xhci_controller *hc, uint32_t port_index) {
    return xhci_read_port(hc, port_index);
}

/* ================================================================
 * Reset Port
 * ================================================================ */
int xhci_reset_port(struct xhci_controller *hc, uint32_t port_index) {
    if (!hc || hc->dead || port_index >= hc->num_ports) return -1;

    uint32_t portsc = xhci_read_port(hc, port_index);

    /* Check if device is connected */
    if (!(portsc & XHCI_PORTSC_CCS)) {
        log_printf(LOG_LEVEL_DEBUG, "xHCI: port %d - no device connected\n", port_index);
        return -1;
    }

    /* Read port speed */
    uint32_t speed_id = (portsc & XHCI_PORTSC_SPEED_MASK) >> XHCI_PORTSC_SPEED_SHIFT;
    /* FIXED (v4.9.3): XHCI-SPEED-MAP — one shared PSI mapping. */
    uint8_t speed = xhci_port_speed_id_to_speed(speed_id);

    /* Issue port reset */
    portsc |= XHCI_PORTSC_PR;
    xhci_write_port(hc, port_index, portsc);

    /*
     * Wait for reset to complete.
     * FIXED (v4.11.0): P2-51 — the wait used a fixed iteration count
     * (1e6 * 1000 pauses), so a slow CPU could stall for tens of seconds and
     * a fast CPU could give up on a reset that was still in progress.  Bound
     * it by the invariant TSC wall clock instead, like the other waits.
     */
    uint64_t reset_start = xhci_rdtsc();
    int reset_done = 0;
    for (;;) {
        portsc = xhci_read_port(hc, port_index);
        if (!(portsc & XHCI_PORTSC_PR)) {
            reset_done = 1;
            break;
        }
        if (xhci_deadline_expired(reset_start, XHCI_PORT_RESET_TIMEOUT_MS)) break;
        asm volatile ("pause" ::: "memory");
    }

    if (!reset_done) {
        log_printf(LOG_LEVEL_WARN, "xHCI: port %d reset timed out\n", port_index);
        return -1;
    }

    /* Check if device is still connected after reset */
    if (!(portsc & XHCI_PORTSC_CCS)) {
        return -1;
    }

    log_printf(LOG_LEVEL_INFO, "xHCI: port %d reset complete, speed=%d\n",
               port_index, speed);

    /* Enable slot and address device */
    int slot_id = xhci_enable_slot(hc);
    if (slot_id < 0) {
        log_printf(LOG_LEVEL_WARN, "xHCI: failed to enable slot for port %d\n", port_index);
        return -1;
    }

    if (xhci_address_device(hc, (uint8_t)slot_id, (uint8_t)(port_index + 1), speed) < 0) {
        log_printf(LOG_LEVEL_WARN, "xHCI: failed to address device on slot %d\n", slot_id);
        /* L2: a failed enumeration must release the slot, otherwise the
         * device stays bound to it and every retry fails with TRB Error. */
        xhci_release_slot(hc, (uint8_t)slot_id);
        return -1;
    }

    /*
     * L2: give the device a moment after Address Device.  The first control
     * transfer right after the state transition is otherwise lost on this
     * controller (observed with usb-storage: the setup TD never completes).
     * FIXED (v4.15.1): P3-27 — the wait was an iteration-count busy loop
     * (2000000 pauses): milliseconds on a fast CPU, seconds on a slow/TCG
     * one.  Use the same TSC wall-clock deadline helper as the port-reset
     * wait (20 ms).
     */
    {
        uint64_t addr_wait_start = xhci_rdtsc();
        while (!xhci_deadline_expired(addr_wait_start, 20))
            asm volatile ("pause" ::: "memory");
    }

    return slot_id;
}

/* ================================================================
 * Transfer completion wait (routed events)
 *
 * FIXED (v4.11.0): P0-9/P1-31 — returns XHCI_XFER_TIMEOUT, not just -1, when
 * the deadline expired without a Transfer Event.  Only this outcome means the
 * controller may still own the TD and its DMA buffer; a completion with an
 * error code means the TD was consumed and the buffer can be freed.
 * ================================================================ */
static int xhci_wait_transfer(struct xhci_controller *hc, uint8_t slot_id,
                              uint8_t ep_id, uint32_t timeout_ms,
                              uint32_t *residual) {
    uint64_t start_tsc = xhci_rdtsc();
    uint64_t spins = 0;
    struct xhci_event_record rec;

    for (;;) {
        xhci_event_dispatch(hc);
        if (xhci_event_record_pop(hc, XHCI_EVT_TRANSFER, slot_id, ep_id, &rec)) {
            xhci_update_erdp(hc);
            if (rec.cc != XHCI_CC_SUCCESS && rec.cc != XHCI_CC_SHORT_PACKET) {
                log_printf(LOG_LEVEL_WARN,
                           "xHCI: transfer failed on slot %u ep %u (cc=%u)\n",
                           (unsigned)slot_id, (unsigned)ep_id, (unsigned)rec.cc);
                return XHCI_XFER_ERROR;
            }
            if (residual) *residual = rec.residual;
            return XHCI_XFER_OK;
        }
        if (xhci_deadline_expired(start_tsc, timeout_ms) ||
            ++spins > XHCI_SPIN_MAX_ITER) {
            log_printf(LOG_LEVEL_WARN,
                       "xHCI: transfer timed out on slot %u ep %u\n",
                       (unsigned)slot_id, (unsigned)ep_id);
            xhci_update_erdp(hc);
            return XHCI_XFER_TIMEOUT;
        }
        asm volatile ("pause" ::: "memory");
    }
}

/* ================================================================
 * Get Descriptor (Control Transfer on EP0)
 * ================================================================ */
int xhci_get_descriptor(struct xhci_controller *hc, uint8_t slot_id,
                        uint8_t type, uint8_t index, uint8_t lang_id_lo,
                        uint8_t lang_id_hi, void *buf, uint16_t len) {
    if (!hc || hc->dead || !buf || len == 0 || slot_id == 0 ||
        slot_id > hc->max_slots) return -1;

    struct xhci_device_slot *slot = &hc->slots[slot_id];
    if (!slot->addressed || !slot->ep_ring[1].trbs) return -1;

    struct xhci_transfer_ring *ring = &slot->ep_ring[1];
    if (ring->dead || ring->pending) return -1;

    /* Build Setup Stage TRB */
    struct xhci_trb setup_trb;
    memset(&setup_trb, 0, sizeof(setup_trb));

    struct usb_setup_packet setup;
    setup.bmRequestType = USB_REQ_DIR_DEVICE_TO_HOST | USB_REQ_TYPE_STANDARD
                        | USB_REQ_RECIP_DEVICE;
    setup.bRequest = USB_REQ_GET_DESCRIPTOR;
    setup.wValue = (uint16_t)(((uint16_t)type << 8) | (uint16_t)index);
    setup.wIndex = (uint16_t)(((uint16_t)lang_id_hi << 8) | (uint16_t)lang_id_lo);
    setup.wLength = len;

    /* Copy the packed 8-byte setup packet into the TRB parameter field
     * with memcpy (no unaligned-pointer cast; GCC 13 rejects the
     * void* detour). */
    uint64_t sp0;
    memcpy(&sp0, &setup, sizeof(sp0));
    setup_trb.parameter = sp0;
    setup_trb.status = (uint32_t)(8 & 0x1FFFF);  /* TRB Transfer Length = 8 */
    setup_trb.control = (XHCI_TRB_SETUP_STAGE << XHCI_TRB_TYPE_SHIFT)
                      | ((uint32_t)XHCI_TRT_IN_DATA << XHCI_TRB_TRT_SHIFT)
                      | XHCI_TRB_IDT;   /* setup packet is inline in parameter */

    /*
     * FIXED (v4.6.0): RPT-§12.1 — the data stage must target DMA memory;
     * the old code pointed the TRB at the caller's stack buffer.  Use a
     * bounce buffer and copy back on completion.
     */
    uint64_t data_phys = 0;
    void *data_buf = xhci_dma_alloc(len, &data_phys);
    if (!data_buf) return -1;

    /* Build Data Stage TRB */
    struct xhci_trb data_trb;
    memset(&data_trb, 0, sizeof(data_trb));
    data_trb.parameter = data_phys;
    data_trb.status = (uint32_t)(len & 0x1FFFF);
    data_trb.control = (XHCI_TRB_DATA_STAGE << XHCI_TRB_TYPE_SHIFT)
                     | XHCI_TRB_DIR_IN;

    /* Build Status Stage TRB.  IOC makes the controller post a Transfer
     * Event when the whole control TD completes. */
    struct xhci_trb status_trb;
    memset(&status_trb, 0, sizeof(status_trb));
    status_trb.control = (XHCI_TRB_STATUS_STAGE << XHCI_TRB_TYPE_SHIFT)
                       | XHCI_TRB_IOC;

    /* Enqueue setup + data + status as one TD.
     * FIXED (v4.11.0): P1-31 — reserve the whole TD first (and refuse to
     * queue when a previous TD is still in flight), so the producer can never
     * overwrite a TRB the controller has not consumed yet. */
    if (xhci_ring_reserve_td(ring, 3) != 0) {
        xhci_dma_free(data_buf);
        return -1;
    }
    xhci_ring_td_enqueue(ring, &setup_trb);
    xhci_ring_td_enqueue(ring, &data_trb);
    xhci_ring_td_enqueue(ring, &status_trb);
    ring->pending = 1;
    ring->pending_len = len;

    /* Ring doorbell for EP0 */
    __sync_synchronize();
    xhci_ring_doorbell(hc, slot_id, 1);

    /* Wait for this slot's EP0 transfer event. */
    uint32_t residual = 0;
    int wait_rc = xhci_wait_transfer(hc, slot_id, 1, XHCI_TIMEOUT_MS, &residual);
    if (wait_rc != XHCI_XFER_OK) {
        if (wait_rc == XHCI_XFER_TIMEOUT) {
            /*
             * FIXED (v4.11.0): P0-9 — no completion means the TD (and this
             * bounce buffer) may still be owned by the controller.  Leak the
             * buffer and take the endpoint/controller out of service: freeing
             * memory that a USB device can still DMA into would corrupt
             * whatever the slab hands out next.
             */
            xhci_ring_td_fail(ring, 1);
            log_printf(LOG_LEVEL_ERR,
                       "xHCI: get descriptor timed out on slot %u; bounce buffer"
                       " leaked and EP0 taken out of service\n", slot_id);
            return -1;
        }
        /* A failed completion means the controller consumed the TD: the
         * buffer is safe to free, but the halted endpoint stays out of
         * service (a later TD would only time out as well). */
        xhci_ring_td_fail(ring, 0);
        xhci_dma_free(data_buf);
        return -1;
    }
    xhci_ring_td_complete(ring);

    /*
     * FIXED (v4.11.0): P3 — honour the Transfer Event residual.  A short
     * packet is legal (the device may return fewer bytes than requested); the
     * old code ignored it and copied the whole buffer, exposing stale/unmapped
     * bounce contents to the caller.  Only the transferred bytes are copied
     * back and the rest of the caller's buffer is zeroed so a caller that
     * ignores the short return value still gets deterministic data.
     */
    if (residual > len) residual = len;
    uint32_t got = (uint32_t)len - residual;
    memset(buf, 0, len);
    if (got > 0) memcpy(buf, data_buf, (size_t)got);
    xhci_dma_free(data_buf);

    /* NOTE: the endpoint transfer ring is circular and the controller keeps
     * its own dequeue pointer in the endpoint context; xhci_ring_td_complete()
     * only advances the software consumer position after a completion, so the
     * producer/consumer pair stays consistent across transfers. */

    return (int)got;
}

/* ================================================================
 * Set Configuration
 * ================================================================ */
int xhci_set_configuration(struct xhci_controller *hc, uint8_t slot_id,
                           uint8_t config_value) {
    if (!hc || hc->dead || slot_id == 0 || slot_id > hc->max_slots) return -1;

    struct xhci_device_slot *slot = &hc->slots[slot_id];
    if (!slot->addressed || !slot->ep_ring[1].trbs) return -1;

    struct xhci_transfer_ring *ring = &slot->ep_ring[1];
    if (ring->dead || ring->pending) return -1;

    struct xhci_trb setup_trb;
    memset(&setup_trb, 0, sizeof(setup_trb));

    struct usb_setup_packet setup;
    setup.bmRequestType = USB_REQ_DIR_HOST_TO_DEVICE | USB_REQ_TYPE_STANDARD
                        | USB_REQ_RECIP_DEVICE;
    setup.bRequest = USB_REQ_SET_CONFIGURATION;
    setup.wValue = config_value;
    setup.wIndex = 0;
    setup.wLength = 0;

    uint64_t sp0;
    memcpy(&sp0, &setup, sizeof(sp0));
    setup_trb.parameter = sp0;
    setup_trb.status = 8;
    setup_trb.control = (XHCI_TRB_SETUP_STAGE << XHCI_TRB_TYPE_SHIFT)
                      | ((uint32_t)XHCI_TRT_NO_DATA << XHCI_TRB_TRT_SHIFT)
                      | XHCI_TRB_IDT;   /* setup packet is inline in parameter */

    /* Status Stage (IN direction for a no-data control transfer; IOC makes
     * the controller post a Transfer Event when the TD completes). */
    struct xhci_trb status_trb;
    memset(&status_trb, 0, sizeof(status_trb));
    status_trb.control = (XHCI_TRB_STATUS_STAGE << XHCI_TRB_TYPE_SHIFT)
                       | XHCI_TRB_DIR_IN
                       | XHCI_TRB_IOC;

    /* FIXED (v4.11.0): P1-31 — reserve the TD, then enqueue setup + status. */
    if (xhci_ring_reserve_td(ring, 2) != 0) return -1;
    xhci_ring_td_enqueue(ring, &setup_trb);
    xhci_ring_td_enqueue(ring, &status_trb);
    ring->pending = 1;
    ring->pending_len = 0;

    __sync_synchronize();
    xhci_ring_doorbell(hc, slot_id, 1);

    uint32_t residual = 0;
    int wait_rc = xhci_wait_transfer(hc, slot_id, 1, XHCI_TIMEOUT_MS, &residual);
    if (wait_rc != XHCI_XFER_OK) {
        xhci_ring_td_fail(ring, wait_rc == XHCI_XFER_TIMEOUT);
        log_printf(LOG_LEVEL_WARN, "xHCI: set configuration failed (timeout=%d)\n",
                   wait_rc == XHCI_XFER_TIMEOUT);
        return -1;
    }
    xhci_ring_td_complete(ring);

    slot->configured = 1;
    return 0;
}

/* ================================================================
 * XHCI_HOTPLUG (v4.2.7) - USB Device Removal
 *
 * Remove a USB device from the global device list and free its
 * associated resources (device context, endpoint rings, slot).
 * ================================================================ */
/* FIXED (v4.4.0): renamed from usb_device_remove to avoid duplicate definition */
static void usb_device_remove_dev(struct usb_device *dev) {
    if (!dev) return;

    /*
     * FIXED (v4.11.0): P0-10 — detach the class drivers *before* the
     * usb_device is freed.  hid_device_list and g_storage_list used to keep
     * pointers to the freed usb_device, so the next hid_poll() dereferenced
     * freed memory and issued transfers on the released slot (user unplugging
     * a keyboard was enough to trigger it); the storage side additionally
     * left its block device and FAT32 mount pointing at the reused slot.
     * Both hooks are idempotent and only touch their own lists.
     */
    hid_device_remove(dev);
    usb_storage_detach(dev);

    /* Remove from the global linked list */
    if (usb_dev_list == dev) {
        usb_dev_list = dev->next;
        if (usb_dev_tail == dev) usb_dev_tail = NULL;
    } else {
        struct usb_device *prev = usb_dev_list;
        while (prev && prev->next != dev) prev = prev->next;
        if (prev) {
            prev->next = dev->next;
            if (usb_dev_tail == dev) usb_dev_tail = prev;
        }
    }

    /* Free HID descriptor if any */
    if (dev->hid_desc) {
        kfree(dev->hid_desc);
        dev->hid_desc = NULL;
    }

    /* Free the slot resources (Disable Slot + context/ring release).  On a
     * dead controller this intentionally leaks the slot's DMA memory. */
    if (dev->hc && dev->slot_id > 0) {
        xhci_release_slot(dev->hc, dev->slot_id);
    }

    kfree(dev);
}

/* ================================================================
 * XHCI_HOTPLUG (v4.2.7) - Port Status Change Handler
 *
 * Proper state machine for USB port hotplug events:
 *   1. Clear the port change bits (CSC, PRC, PEC, etc.)
 *   2. Read current port status (CCS, speed)
 *   3. If device connected (CCS=1): reset port, wait for enable,
 *      enumerate the device (slot, descriptor, configuration).
 *   4. If device disconnected (CCS=0): find the device attached to
 *      this port, remove it from the device list, free resources.
 * ================================================================ */
static void xhci_handle_port_status_change(struct xhci_controller *hc, uint32_t port_id) {
    if (!hc || hc->dead || port_id >= hc->num_ports) return;

    /* Step 1: Read and clear port change bits */
    uint32_t portsc = xhci_read_port(hc, port_id);
    uint32_t change_bits = portsc & (XHCI_PORTSC_CSC | XHCI_PORTSC_PEC
                                   | XHCI_PORTSC_WRC | XHCI_PORTSC_OCC
                                   | XHCI_PORTSC_PRC | XHCI_PORTSC_PLC
                                   | XHCI_PORTSC_CEC);
    if (change_bits) {
        xhci_write_port(hc, port_id, portsc | change_bits);
    }

    /* Step 2: Check current connection status */
    if (portsc & XHCI_PORTSC_CCS) {
        /* Device connected */
        log_printf(LOG_LEVEL_INFO, "xHCI: port %d — device connected (hotplug)\n", port_id);

        /* L2: if a device is already tracked and working on this port, the
         * change event is a leftover of our own reset.  Re-enumerating would
         * allocate a second slot and reset the device under the driver that
         * is already using it, so acknowledge the change bits and return. */
        for (struct usb_device *live = usb_dev_list; live; live = live->next) {
            if (live->hc == hc && live->root_port == (uint8_t)(port_id + 1) &&
                live->configured) {
                uint32_t ps = xhci_read_port(hc, port_id);
                uint32_t cb = ps & (XHCI_PORTSC_CSC | XHCI_PORTSC_PRC |
                                    XHCI_PORTSC_PLC | XHCI_PORTSC_CEC);
                if (cb) xhci_write_port(hc, port_id, ps | cb);
                return;
            }
        }

        /* L2: if a stale device is tracked on this port (e.g. a retry after
         * a failed enumeration), release it first so the new slot can be
         * addressed. */
        {
            struct usb_device *stale = usb_dev_list;
            while (stale) {
                struct usb_device *next = stale->next;
                if (stale->hc == hc && stale->root_port == (uint8_t)(port_id + 1)) {
                    usb_device_remove_dev(stale);
                }
                stale = next;
            }
        }

        uint32_t speed_id = (portsc & XHCI_PORTSC_SPEED_MASK) >> XHCI_PORTSC_SPEED_SHIFT;
        /* FIXED (v4.9.3): XHCI-SPEED-MAP — use the one shared PSI mapping
         * (previously this copy had LOW=1/FULL=2). */
        uint8_t speed = xhci_port_speed_id_to_speed(speed_id);

        log_printf(LOG_LEVEL_INFO, "xHCI: port %d speed=%d, enumerating...\n", port_id, speed);

        /* Step 3: Reset port and enumerate */
        int slot_id = xhci_reset_port(hc, port_id);
        if (slot_id >= 0) {
            log_printf(LOG_LEVEL_INFO, "xHCI: hotplug device on port %d assigned slot %d\n",
                       port_id, slot_id);

            struct usb_device_descriptor dev_desc;
            if (xhci_get_descriptor(hc, (uint8_t)slot_id, USB_DESC_DEVICE, 0, 0, 0,
                                    &dev_desc, sizeof(dev_desc)) >= 0) {
                log_printf(LOG_LEVEL_INFO,
                           "xHCI: hotplug device vid=%04x pid=%04x class=%d\n",
                           dev_desc.idVendor, dev_desc.idProduct,
                           dev_desc.bDeviceClass);

                struct usb_device *udev = (struct usb_device *)kmalloc(sizeof(*udev));
                if (udev) {
                    memset(udev, 0, sizeof(*udev));
                    udev->slot_id = (uint8_t)slot_id;
                    udev->address = hc->slots[slot_id].address;
                    udev->root_port = hc->slots[slot_id].root_port;
                    udev->speed = hc->slots[slot_id].speed;
                    udev->hc = hc;
                    memcpy(&udev->dev_desc, &dev_desc, sizeof(dev_desc));
                    usb_device_add(udev);

                    /* Read configuration descriptor */
                    struct usb_config_descriptor cfg_desc;
                    if (xhci_get_descriptor(hc, (uint8_t)slot_id, USB_DESC_CONFIGURATION,
                                            0, 0, 0, &cfg_desc, sizeof(cfg_desc)) >= 0) {
                        udev->cfg_desc = cfg_desc;
                        uint16_t total_len = cfg_desc.wTotalLength;
                        if (total_len > 512) total_len = 512;
                        uint8_t *cfg_buf = (uint8_t *)kmalloc(total_len);
                        if (cfg_buf) {
                            if (xhci_get_descriptor(hc, (uint8_t)slot_id,
                                                    USB_DESC_CONFIGURATION, 0, 0, 0,
                                                    cfg_buf, total_len) >= 0) {
                                uint8_t *ptr = cfg_buf;
                                uint8_t *end = cfg_buf + total_len;
                                uint8_t iface_idx = 0;
                                while (ptr + 2 <= end) {
                                    uint8_t len2 = ptr[0];
                                    uint8_t dtype = ptr[1];
                                    if (len2 < 2 || ptr + len2 > end) break;
                                    if (dtype == USB_DESC_INTERFACE && len2 >= 9) {
                                        struct usb_interface_descriptor *ifd =
                                            (struct usb_interface_descriptor *)ptr;
                                        if (iface_idx < USB_MAX_INTERFACES) {
                                            struct usb_interface *iface =
                                                &udev->interfaces[iface_idx];
                                            iface->interface_number = ifd->bInterfaceNumber;
                                            iface->interface_class = ifd->bInterfaceClass;
                                            iface->interface_subclass = ifd->bInterfaceSubClass;
                                            iface->interface_protocol = ifd->bInterfaceProtocol;
                                            iface->num_endpoints = 0;
                                            iface_idx++;
                                        }
                                    } else if (dtype == USB_DESC_ENDPOINT && len2 >= 7) {
                                        struct usb_endpoint_descriptor *epd =
                                            (struct usb_endpoint_descriptor *)ptr;
                                        if (iface_idx > 0) {
                                            struct usb_interface *iface =
                                                &udev->interfaces[iface_idx - 1];
                                            if (iface->num_endpoints < USB_MAX_ENDPOINTS) {
                                                struct usb_endpoint *ep =
                                                    &iface->endpoints[iface->num_endpoints];
                                                ep->ep_address = epd->bEndpointAddress;
                                                ep->ep_type = epd->bmAttributes & 0x03;
                                                ep->ep_id = (epd->bEndpointAddress & 0x0F) * 2
                                                          + ((epd->bEndpointAddress & 0x80) ? 1 : 0);
                                                ep->max_packet_size = epd->wMaxPacketSize;
                                                ep->interval = epd->bInterval;
                                                ep->active = 1;
                                                iface->num_endpoints++;
                                            }
                                        }
                                    } else if (dtype == USB_DESC_HID) {
                                        udev->hid_desc = (struct usb_hid_descriptor *)kmalloc(len2);
                                        if (udev->hid_desc) {
                                            memcpy(udev->hid_desc, ptr, len2);
                                        }
                                    }
                                    ptr += len2;
                                }
                                udev->num_interfaces = iface_idx;
                            }
                            kfree(cfg_buf);

                            /*
                             * L2: hot-plugged mass storage is attached right
                             * here, mirroring the boot-time probe.
                             * FIXED (v4.11.0): P0-10 — the same is now true for
                             * HID: without this probe a hot-plugged keyboard or
                             * mouse never appeared in hid_device_list (so it did
                             * not work at all), and the unplug path had no entry
                             * to detach in a plug->unplug cycle.
                             */
                            hid_probe(udev);
                            (void)usb_storage_probe(udev);
                        }
                    }
                } else {
                    /*
                     * FIXED (v4.11.0): P1-31 — an enumeration that cannot
                     * allocate its tracking structure must not leave the
                     * enabled slot behind: every retry would allocate another
                     * slot and its context/rings until the controller runs
                     * out of slots.
                     */
                    log_printf(LOG_LEVEL_WARN,
                               "xHCI: no memory for device on slot %d; releasing slot\n",
                               slot_id);
                    xhci_release_slot(hc, (uint8_t)slot_id);
                }
            } else {
                /*
                 * FIXED (v4.11.0): P0-9 — a device whose descriptor cannot be
                 * read (e.g. its EP0 timed out and was taken out of service)
                 * must not keep its slot allocated; release it so the 8-retry
                 * hotplug budget cannot accumulate dead slots.
                 */
                log_printf(LOG_LEVEL_WARN,
                           "xHCI: device descriptor unreadable on slot %d; releasing slot\n",
                           slot_id);
                xhci_release_slot(hc, (uint8_t)slot_id);
            }
        } else {
            log_printf(LOG_LEVEL_WARN, "xHCI: hotplug port %d — reset failed\n", port_id);
        }
    } else {
        /* Device disconnected */
        log_printf(LOG_LEVEL_INFO, "xHCI: port %d — device disconnected (hotplug)\n", port_id);

        hc->port_retry[port_id] = 0;   /* L2: re-arm the retry budget */
        /* Find and remove the device attached to this port */
        struct usb_device *dev = usb_dev_list;
        while (dev) {
            struct usb_device *next = dev->next;
            if (dev->hc == hc && dev->root_port == (uint8_t)(port_id + 1)) {
                log_printf(LOG_LEVEL_INFO,
                           "xHCI: removing device vid=%04x pid=%04x from port %d\n",
                           dev->dev_desc.idVendor, dev->dev_desc.idProduct, port_id);
                usb_device_remove_dev(dev);
                break;
            }
            dev = next;
        }
    }
}

/* ================================================================
 * L2: deferred port-status-change processing
 *
 * The event dispatcher only latches which ports changed.  This routine runs
 * from task context with no command lock held and performs the actual
 * reset/enumerate work, which issues xHCI commands of its own.
 * ================================================================ */
void xhci_process_port_changes(struct xhci_controller *hc) {
    if (!hc || hc->dead) return;
    for (uint32_t port = 0; port < hc->num_ports && port < XHCI_MAX_PORTS; port++) {
        if (!hc->pending_port_change[port]) continue;
        hc->pending_port_change[port] = 0;
        /* L2: a port that keeps reporting a change without ever enumerating
         * (unsupported/babbling device) must not spin the idle loop.  After
         * 8 attempts the port is parked until it is unplugged. */
        if (hc->port_retry[port] >= 8) continue;
        hc->port_retry[port]++;
        xhci_handle_port_status_change(hc, port);
    }
}

/*
 * FIXED (v4.11.0): P2-52 — the xhci_interrupt_handler()/xhci_event_pump()
 * pair was dead code: no IDT vector was ever registered for the controller
 * (INTE/IMAN.IE are deliberately left clear; the driver polls the event ring
 * from the idle loop and from the transfer/command waiters).  Wiring it up
 * would introduce a second event-ring consumer next to the pollers without a
 * per-controller locking/EOI design, so it is deleted instead of left as a
 * trap.  If the controller IRQ is ever enabled, it must route events through
 * the existing locked dispatcher and take cmd_lock/event_lock ordering into
 * account - see the comment in xhci_init_controller() near INTE/IMAN.
 */

/* ================================================================
 * Controller Initialization
 * ================================================================ */

/*
 * FIXED (v4.11.0): P2-45/P2-46 — one complete teardown for every
 * xhci_init_controller() failure path.  The old paths freed only the
 * resources allocated so far (some forgot the BAR failure's hc, the
 * scratchpad array and the scratchpad buffers entirely), leaking a 65-slot
 * controller structure and up to 32 page-aligned scratchpad pages per
 * failed probe.  This function is only called while the controller has not
 * been published in xhci_ctrl_list, so it may free without command traffic.
 */
static void xhci_controller_cleanup(struct xhci_controller *hc) {
    if (!hc) return;

    for (uint32_t s = 1; s <= hc->max_slots && s <= XHCI_MAX_SLOTS; s++) {
        if (hc->slots[s].ctx) {
            free_page(hc->slots[s].ctx);
            hc->slots[s].ctx = NULL;
        }
        for (int ep = 0; ep < 32; ep++) {
            if (hc->slots[s].ep_ring[ep].trbs) {
                free_page(hc->slots[s].ep_ring[ep].trbs);
                hc->slots[s].ep_ring[ep].trbs = NULL;
            }
        }
    }
    if (hc->scratchpad_bufs) {
        for (uint32_t s = 0; s < hc->num_scratchpads; s++) {
            if (hc->scratchpad_bufs[s]) free_page(hc->scratchpad_bufs[s]);
        }
        kfree(hc->scratchpad_bufs);
        hc->scratchpad_bufs = NULL;
    }
    if (hc->scratchpad_buf_array) {
        free_pages(hc->scratchpad_buf_array, hc->scratchpad_array_order);
        hc->scratchpad_buf_array = NULL;
    }
    if (hc->event_ring) {
        free_page(hc->event_ring);
        hc->event_ring = NULL;
    }
    if (hc->erst) {
        free_page(hc->erst);
        hc->erst = NULL;
    }
    if (hc->cmd_ring.trbs) {
        free_page(hc->cmd_ring.trbs);
        hc->cmd_ring.trbs = NULL;
    }
    if (hc->dcbaa) {
        free_page(hc->dcbaa);
        hc->dcbaa = NULL;
    }
    /* NOTE: the MMIO BAR mapping has no unmap counterpart in the PCI layer;
     * it stays mapped (a virtual range, not DMA memory) - see P2-45. */
    kfree(hc);
}

static int xhci_init_controller(struct pci_device *pci_dev) {
    if (!pci_dev) return -1;

    /* Allocate controller structure */
    struct xhci_controller *hc = (struct xhci_controller *)kmalloc(sizeof(*hc));
    if (!hc) return -1;
    memset(hc, 0, sizeof(*hc));
    spin_init(&hc->event_lock);
    spin_init(&hc->cmd_lock);

    hc->pci_dev = pci_dev;

    /* Enable bus mastering and MMIO */
    pci_enable_bus_mastering(pci_dev);
    uint16_t cmd = pci_read_config16(pci_dev->bus, pci_dev->device,
                                     pci_dev->function, PCI_CONFIG_COMMAND);
    cmd |= PCI_CMD_MEMORY_SPACE;
    pci_write_config16(pci_dev->bus, pci_dev->device, pci_dev->function,
                       PCI_CONFIG_COMMAND, cmd);

    /* Read BAR0 for MMIO base */
    uint32_t bar0 = pci_read_config32(pci_dev->bus, pci_dev->device,
                                      pci_dev->function, PCI_CONFIG_BAR0);
    if (bar0 == 0 || (bar0 & PCI_BAR_IO)) {
        log_printf(LOG_LEVEL_WARN, "xHCI: BAR0 is not a valid MMIO BAR\n");
        xhci_controller_cleanup(hc);      /* FIXED (v4.11.0): P2-45 */
        return -1;
    }

    /* Check if 64-bit BAR */
    uint64_t mmio_phys = (uint64_t)(bar0 & PCI_BAR_MEM_MASK);
    if ((bar0 & PCI_BAR_TYPE_MASK) == PCI_BAR_TYPE_64) {
        uint32_t bar1 = pci_read_config32(pci_dev->bus, pci_dev->device,
                                          pci_dev->function, PCI_CONFIG_BAR1);
        mmio_phys |= ((uint64_t)bar1 << 32);
    }

    /* Use identity mapping: virtual = physical */
    /* FIXED (v4.2.7): BUG-XHCI-BAR-MAP — The PCI BAR may point to a physical
     * address above 1 GB (KERNEL_PHYS_MAX).  If the MMIO region is not
     * identity-mapped, accesses will page fault.  The kernel identity-maps
     * 0..KERNEL_PHYS_MAX (1 GB).  If the BAR is above this range, we need
     * to explicitly map the MMIO pages with map_page().  For now, assume
     * the BAR is within the identity-mapped range (common on QEMU and
     * most consumer hardware). */
    /*
     * FIXED (v4.7.6): map the BAR instead of assuming it is identity-mapped.
     *
     * PCI BARs live above the 1 GiB identity map on QEMU and on real
     * hardware (QEMU places xHCI at 0xFD000000+), so the first capability
     * register read faulted and panicked the boot.  Same defect class that
     * killed NVMe in v4.7.3; the fix reuses pci_map_bar_mmio().  The default
     * configuration has no xHCI device, which is why this was never hit
     * (audit v4.7.5 P1).
     */
    {
        uint64_t bar_size = 0;
        void *mapped = pci_map_bar_mmio(pci_dev, 0, &bar_size);
        if (!mapped) {
            /*
             * FIXED (v4.11.0): P2-45 — this path returned without freeing the
             * controller structure (65 slots plus port tables), leaking it for
             * every controller whose BAR cannot be mapped.
             */
            log_printf(LOG_LEVEL_ERR, "xHCI: cannot map BAR0 (phys 0x%llx)\n",
                       (unsigned long long)mmio_phys);
            xhci_controller_cleanup(hc);
            return -1;
        }
        hc->mmio_base = (volatile uint32_t *)mapped;
        log_printf(LOG_LEVEL_INFO,
                   "xHCI: MMIO base = 0x%llx (phys 0x%llx, bar size 0x%llx)",
                   (unsigned long long)(uintptr_t)mapped,
                   (unsigned long long)mmio_phys,
                   (unsigned long long)bar_size);
        log_printf(LOG_LEVEL_INFO, "\n");
    }

    /* Read capability registers */
    hc->cap_length = xhci_read32(hc->mmio_base) & 0xFF;
    uint32_t hcsparams1 = xhci_read32((volatile uint32_t *)((uintptr_t)hc->mmio_base + XHCI_REG_HCSPARAMS1));
    uint32_t hccparams1 = xhci_read32((volatile uint32_t *)((uintptr_t)hc->mmio_base + XHCI_REG_HCCPARAMS1));
    uint32_t pagesize   = xhci_read32((volatile uint32_t *)((uintptr_t)hc->mmio_base + hc->cap_length + XHCI_REG_PAGESIZE));
    /* xHCI mandates 4KB page support (bit 0 of PAGESIZE). */
    if (!(pagesize & 1U)) {
        log_printf(LOG_LEVEL_WARN,
                   "xHCI: 4KB page size not advertised (PAGESIZE=0x%x)\n",
                   pagesize);
    }

    hc->db_offset  = xhci_read32((volatile uint32_t *)((uintptr_t)hc->mmio_base + XHCI_REG_DBOFF)) & ~3U;
    hc->rts_offset = xhci_read32((volatile uint32_t *)((uintptr_t)hc->mmio_base + XHCI_REG_RTSOFF)) & ~31U;

    hc->max_slots  = (hcsparams1 & XHCI_HCSPARAMS1_MAX_SLOTS_MASK);
    hc->max_ports  = (hcsparams1 & XHCI_HCSPARAMS1_MAX_PORTS_MASK) >> XHCI_HCSPARAMS1_MAX_PORTS_SHIFT;
    hc->max_interrupters = (hcsparams1 & XHCI_HCSPARAMS1_MAX_INTR_MASK) >> XHCI_HCSPARAMS1_MAX_INTR_SHIFT;
    hc->csz        = (hccparams1 & XHCI_HCCPARAMS1_CSZ) ? 1 : 0;
    hc->ac64       = (hccparams1 & XHCI_HCCPARAMS1_AC64) ? 1 : 0;

    /* FIXED (v4.13.0): AUDIT-P2-30 — this driver's context structs are the
     * 32-byte (CSZ=0) layout.  With CSZ=1 (64-byte contexts) every offset
     * would be wrong; refuse the controller instead of driving it with
     * misaligned contexts.  (64-byte context support is recorded as a known
     * limitation.) */
    if (hc->csz) {
        log_printf(LOG_LEVEL_ERR,
                   "xHCI: CSZ=1 (64-byte contexts) unsupported by this driver; refusing controller\n");
        xhci_controller_cleanup(hc);
        return -1;
    }

    if (hc->max_slots > XHCI_MAX_SLOTS) hc->max_slots = XHCI_MAX_SLOTS;
    if (hc->max_ports > XHCI_MAX_PORTS) hc->max_ports = XHCI_MAX_PORTS;

    /* Set up derived pointers */
    hc->operational = (volatile uint32_t *)((uintptr_t)hc->mmio_base + hc->cap_length);
    hc->doorbell    = (volatile uint32_t *)((uintptr_t)hc->mmio_base + hc->db_offset);
    hc->runtime     = (volatile uint32_t *)((uintptr_t)hc->mmio_base + hc->rts_offset);

    /* Read IRQ line */
    hc->irq = pci_dev->irq_line;

    log_printf(LOG_LEVEL_INFO, "xHCI: slots=%d ports=%d intr=%d cap_len=%d db_off=%d rts_off=%d\n",
               hc->max_slots, hc->max_ports, hc->max_interrupters,
               hc->cap_length, hc->db_offset, hc->rts_offset);

    /* ---- Reset Controller ---- */
    uint32_t usbcmd = xhci_read_op(hc, XHCI_REG_USBCMD);
    usbcmd |= XHCI_CMD_HCRST;
    xhci_write_op(hc, XHCI_REG_USBCMD, usbcmd);

    /*
     * FIXED (v4.14.0): P2-18 — wall-clock bounded reset wait.  The old
     * nested iteration-count loop declared a healthy controller dead on a
     * fast CPU and could stall for tens of seconds on a slow one.  This uses
     * the same TSC-based deadline helper as the port-reset wait.
     */
    uint64_t reset_start = xhci_rdtsc();
    int reset_complete = 0;
    for (;;) {
        usbcmd = xhci_read_op(hc, XHCI_REG_USBCMD);
        uint32_t usbsts = xhci_read_op(hc, XHCI_REG_USBSTS);
        if (!(usbcmd & XHCI_CMD_HCRST) && !(usbsts & XHCI_STS_CNR)) {
            reset_complete = 1;
            break;
        }
        if (xhci_deadline_expired(reset_start, XHCI_TIMEOUT_MS)) break;
        asm volatile ("pause" ::: "memory");
    }
    if (!reset_complete) {
        log_printf(LOG_LEVEL_ERR, "xHCI: controller reset timed out\n");
        xhci_controller_cleanup(hc);
        return -1;
    }
    log_printf(LOG_LEVEL_INFO, "xHCI: controller reset complete\n");

    /* ---- Allocate DCBAA (64-byte aligned: one page) ---- */
    hc->dcbaa = (uint64_t *)alloc_page();
    if (!hc->dcbaa) {
        xhci_controller_cleanup(hc);
        return -1;
    }
    hc->dcbaa_phys = (uint64_t)(uintptr_t)hc->dcbaa;

    /* Set DCBAAP */
    xhci_write_op64(hc, XHCI_REG_DCBAAP_LO, hc->dcbaa_phys);

    /* ---- Scratchpad buffers ----
     * FIXED (v4.11.0): P2-46 — honour the controller's own count.  The old
     * code silently clamped it to 32 while the controller kept indexing the
     * buffer-pointer array past that point (DMA into whatever followed the
     * single page).  The array is 8 bytes per entry and must stay physically
     * contiguous for the controller, so it is allocated as one buddy block of
     * 1 << order zeroed pages and its order is recorded for the teardown. */
    uint32_t hcsparams2 = xhci_read32((volatile uint32_t *)((uintptr_t)hc->mmio_base + XHCI_REG_HCSPARAMS2));
    uint32_t num_sp = (((hcsparams2 >> 21) & 0x1FU) << 5) | ((hcsparams2 >> 27) & 0x1FU);
    if (num_sp > XHCI_MAX_SCRATCHPAD_BUFFERS) {
        /* Impossible with the two 5-bit fields, but never truncate silently. */
        log_printf(LOG_LEVEL_ERR,
                   "xHCI: controller requests %u scratchpad buffers (max %u)\n",
                   num_sp, (unsigned)XHCI_MAX_SCRATCHPAD_BUFFERS);
        xhci_controller_cleanup(hc);
        return -1;
    }
    if (num_sp > 0) {
        hc->scratchpad_bufs = (void **)kmalloc((size_t)num_sp * sizeof(void *));
        if (!hc->scratchpad_bufs) {
            xhci_controller_cleanup(hc);
            return -1;
        }
        memset(hc->scratchpad_bufs, 0, (size_t)num_sp * sizeof(void *));

        uint32_t array_pages = (uint32_t)(((size_t)num_sp * sizeof(uint64_t)
                                           + PAGE_SIZE - 1) / PAGE_SIZE);
        uint32_t order = 0;
        while ((1U << order) < array_pages) order++;
        hc->scratchpad_array_order = order;
        hc->scratchpad_buf_array = (uint64_t *)alloc_pages_zero(order);
        if (!hc->scratchpad_buf_array) {
            xhci_controller_cleanup(hc);
            return -1;
        }
        hc->scratchpad_buf_array_phys = (uint64_t)(uintptr_t)hc->scratchpad_buf_array;
        for (uint32_t s = 0; s < num_sp; s++) {
            void *sp_page = alloc_page();
            if (!sp_page) {
                xhci_controller_cleanup(hc);
                return -1;
            }
            hc->scratchpad_bufs[s] = sp_page;
            hc->scratchpad_buf_array[s] = (uint64_t)(uintptr_t)sp_page;
        }
        hc->num_scratchpads = num_sp;
        /*
         * FIXED (v4.6.0): RPT-§12.1 — DCBAA[0] must point to the scratchpad
         * buffer array whenever the controller requests scratchpad buffers.
         * The old driver never programmed either, so the controller had no
         * valid scratchpad memory and could not DMA to it.
         */
        hc->dcbaa[0] = hc->scratchpad_buf_array_phys;
    }

    /* ---- Allocate Command Ring ---- */
    xhci_ring_init(&hc->cmd_ring, XHCI_CMD_RING_SIZE);
    if (!hc->cmd_ring.trbs) {
        xhci_controller_cleanup(hc);
        return -1;
    }

    /* Set CRCR */
    uint64_t crcr = hc->cmd_ring.phys_addr | XHCI_CRCR_RCS;
    xhci_write_op64(hc, XHCI_REG_CRCR_LO, crcr);

    /* ---- Allocate Event Ring and ERST (both 64-byte aligned) ---- */
    hc->event_ring = (struct xhci_trb *)alloc_page();
    if (!hc->event_ring) {
        xhci_controller_cleanup(hc);
        return -1;
    }
    memset(hc->event_ring, 0, PAGE_SIZE);
    hc->event_ring_phys = (uint64_t)(uintptr_t)hc->event_ring;
    hc->event_ring_dequeue = 0;
    hc->event_ring_ccs = 1;

    hc->erst = (struct xhci_erst_entry *)alloc_page();
    if (!hc->erst) {
        xhci_controller_cleanup(hc);
        return -1;
    }
    memset(hc->erst, 0, PAGE_SIZE);
    hc->erst_phys = (uint64_t)(uintptr_t)hc->erst;
    hc->erst->ring_segment_base = hc->event_ring_phys;
    hc->erst->ring_segment_size = XHCI_EVENT_RING_SIZE;
    hc->erst->reserved = 0;

    /*
     * FIXED (v4.6.0): RPT-§12.1 — ERSTSZ holds the number of *segment
     * table entries* (1 here), not the number of TRBs in the segment.  The
     * old value (256) made the controller read 255 garbage ERST entries
     * and DMA event TRBs to arbitrary physical addresses.
     */
    xhci_write_runtime(hc, XHCI_ERSTSZ(0), 1);
    xhci_write_runtime(hc, XHCI_ERSTBA_LO(0), (uint32_t)(hc->erst_phys & 0xFFFFFFFFU));
    xhci_write_runtime(hc, XHCI_ERSTBA_HI(0), (uint32_t)(hc->erst_phys >> 32));

    /* Set ERDP (with EHB set to clear the busy flag) */
    uint64_t erdp = hc->event_ring_phys | XHCI_ERDP_EHB;
    xhci_write_runtime(hc, XHCI_ERDP_LO(0), (uint32_t)(erdp & 0xFFFFFFFFU));
    xhci_write_runtime(hc, XHCI_ERDP_HI(0), (uint32_t)(erdp >> 32));

    /*
     * ---- Interrupts ----
     * FIXED (v4.11.0): P2-52 — this driver is poll-only: INTE/IMAN.IE stay
     * clear and the event ring is drained by xhci_poll() from the idle loop
     * plus the transfer/command waiters.  The unregistered
     * xhci_interrupt_handler()/xhci_event_pump() pair was dead code (a second
     * unlocked event-ring consumer); it is deleted.  Enabling the interrupter
     * later requires a real IDT handler with EOI and the existing
     * event_lock/cmd_lock discipline.
     */
    xhci_write_runtime(hc, XHCI_IMAN(0), 0);
    xhci_write_runtime(hc, XHCI_IMOD(0), 0);  /* No moderation */

    /* ---- Set Max Slots ---- */
    xhci_write_op(hc, XHCI_REG_CONFIG, hc->max_slots & XHCI_CONFIG_MAX_SLOTS_MASK);

    /* ---- Start Controller ---- */
    usbcmd = xhci_read_op(hc, XHCI_REG_USBCMD);
    usbcmd |= XHCI_CMD_RS;
    xhci_write_op(hc, XHCI_REG_USBCMD, usbcmd);

    /*
     * Wait for controller to be ready.  FIXED (v4.14.0): P2-18 — a wall-clock
     * deadline (same helper as the reset/port-reset waits) replaces the
     * CPU-speed-dependent iteration count.
     */
    uint64_t start_tsc = xhci_rdtsc();
    int controller_started = 0;
    for (;;) {
        uint32_t usbsts = xhci_read_op(hc, XHCI_REG_USBSTS);
        if (!(usbsts & XHCI_STS_HCH)) {
            controller_started = 1;
            break;
        }
        if (xhci_deadline_expired(start_tsc, XHCI_TIMEOUT_MS)) break;
        asm volatile ("pause" ::: "memory");
    }
    if (!controller_started) {
        log_printf(LOG_LEVEL_ERR, "xHCI: controller failed to start\n");
        /* FIXED (v4.2.7): BUG-XHCI-INIT-LEAK — Free all allocated resources
         * on the error path (slots, contexts, endpoint rings, scratchpads,
         * event ring, command ring, DCBAA, ERST).  FIXED (v4.11.0): P2-45/
         * P2-46 — the shared cleanup also releases the dynamic scratchpad
         * buffer array/buffers and honours the buddy order. */
        xhci_controller_cleanup(hc);
        return -1;
    }
    log_printf(LOG_LEVEL_INFO, "xHCI: controller started\n");

    /* ---- Discover Ports ----
     * FIXED (v4.6.0): RPT-§12.1 — port status registers are at
     * operational + 0x400 + 0x10 * (port - 1).  The old code started at
     * 0x3F0 and advanced 4 bytes per port, so every access after the first
     * hit a reserved register. */
    hc->num_ports = 0;
    for (uint32_t i = 0; i < hc->max_ports && i < XHCI_MAX_PORTS; i++) {
        uint32_t port_offset = 0x400U + i * 16U;
        hc->port_offsets[i] = port_offset;
        hc->num_ports++;

        uint32_t portsc = xhci_read32((volatile uint32_t *)((uintptr_t)hc->operational + port_offset));

        /* Clear stale port change bits; leave the port powered. */
        uint32_t clear_mask = XHCI_PORTSC_CSC | XHCI_PORTSC_PEC
                            | XHCI_PORTSC_WRC | XHCI_PORTSC_OCC
                            | XHCI_PORTSC_PRC | XHCI_PORTSC_PLC
                            | XHCI_PORTSC_CEC;
        if (portsc & clear_mask) {
            xhci_write32((volatile uint32_t *)((uintptr_t)hc->operational + port_offset),
                         portsc | clear_mask);
        }
    }

    log_printf(LOG_LEVEL_INFO, "xHCI: %d ports discovered\n", hc->num_ports);

    /* ---- Probe connected devices ---- */
    for (uint32_t i = 0; i < hc->num_ports; i++) {
        uint32_t portsc = xhci_read_port(hc, i);
        if (portsc & XHCI_PORTSC_CCS) {
            uint32_t speed_id = (portsc & XHCI_PORTSC_SPEED_MASK) >> XHCI_PORTSC_SPEED_SHIFT;
            log_printf(LOG_LEVEL_INFO, "xHCI: port %d - device connected, speed=%d\n",
                       i, speed_id);

            int slot_id = xhci_reset_port(hc, i);
            if (slot_id >= 0) {
                log_printf(LOG_LEVEL_INFO, "xHCI: device on port %d assigned slot %d\n",
                           i, slot_id);

                /* Read device descriptor */
                struct usb_device_descriptor dev_desc;
                if (xhci_get_descriptor(hc, (uint8_t)slot_id, USB_DESC_DEVICE, 0, 0, 0,
                                        &dev_desc, sizeof(dev_desc)) >= 0) {
                    log_printf(LOG_LEVEL_INFO,
                               "xHCI: device vid=%04x pid=%04x class=%d sub=%d proto=%d\n",
                               dev_desc.idVendor, dev_desc.idProduct,
                               dev_desc.bDeviceClass, dev_desc.bDeviceSubClass,
                               dev_desc.bDeviceProtocol);

                    /* Create USB device tracking */
                    struct usb_device *udev = (struct usb_device *)kmalloc(sizeof(*udev));
                    if (udev) {
                        memset(udev, 0, sizeof(*udev));
                        udev->slot_id = (uint8_t)slot_id;
                        udev->address = hc->slots[slot_id].address;
                        udev->root_port = hc->slots[slot_id].root_port;
                        udev->speed = hc->slots[slot_id].speed;
                        udev->hc = hc;
                        memcpy(&udev->dev_desc, &dev_desc, sizeof(dev_desc));
                        usb_device_add(udev);

                        /* Read configuration descriptor */
                        struct usb_config_descriptor cfg_desc;
                        if (xhci_get_descriptor(hc, (uint8_t)slot_id, USB_DESC_CONFIGURATION,
                                                0, 0, 0, &cfg_desc, sizeof(cfg_desc)) >= 0) {
                            udev->cfg_desc = cfg_desc;

                            /* Read full configuration (all descriptors) */
                            uint16_t total_len = cfg_desc.wTotalLength;
                            if (total_len > 512) total_len = 512;
                            uint8_t *cfg_buf = (uint8_t *)kmalloc(total_len);
                            if (cfg_buf) {
                                if (xhci_get_descriptor(hc, (uint8_t)slot_id,
                                                        USB_DESC_CONFIGURATION, 0, 0, 0,
                                                        cfg_buf, total_len) >= 0) {
                                    /* Parse interface and endpoint descriptors */
                                    uint8_t *ptr = cfg_buf;
                                    uint8_t *end = cfg_buf + total_len;
                                    uint8_t iface_idx = 0;
                                    while (ptr + 2 <= end) {
                                        uint8_t len = ptr[0];
                                        uint8_t dtype = ptr[1];
                                        if (len < 2 || ptr + len > end) break;

                                        if (dtype == USB_DESC_INTERFACE && len >= 9) {
                                            struct usb_interface_descriptor *ifd =
                                                (struct usb_interface_descriptor *)ptr;
                                            if (iface_idx < USB_MAX_INTERFACES) {
                                                struct usb_interface *iface =
                                                    &udev->interfaces[iface_idx];
                                                iface->interface_number = ifd->bInterfaceNumber;
                                                iface->interface_class = ifd->bInterfaceClass;
                                                iface->interface_subclass = ifd->bInterfaceSubClass;
                                                iface->interface_protocol = ifd->bInterfaceProtocol;
                                                iface->num_endpoints = 0;
                                                iface_idx++;
                                            }
                                        } else if (dtype == USB_DESC_ENDPOINT && len >= 7) {
                                            struct usb_endpoint_descriptor *epd =
                                                (struct usb_endpoint_descriptor *)ptr;
                                            if (iface_idx > 0) {
                                                struct usb_interface *iface =
                                                    &udev->interfaces[iface_idx - 1];
                                                if (iface->num_endpoints < USB_MAX_ENDPOINTS) {
                                                    struct usb_endpoint *ep =
                                                        &iface->endpoints[iface->num_endpoints];
                                                    ep->ep_address = epd->bEndpointAddress;
                                                    ep->ep_type = epd->bmAttributes & 0x03;
                                                    ep->ep_id = (epd->bEndpointAddress & 0x0F) * 2
                                                              + ((epd->bEndpointAddress & 0x80) ? 1 : 0);
                                                    ep->max_packet_size = epd->wMaxPacketSize;
                                                    ep->interval = epd->bInterval;
                                                    ep->active = 1;
                                                    iface->num_endpoints++;
                                                }
                                            }
                                        } else if (dtype == USB_DESC_HID) {
                                            udev->hid_desc = (struct usb_hid_descriptor *)kmalloc(len);
                                            if (udev->hid_desc) {
                                                memcpy(udev->hid_desc, ptr, len);
                                            }
                                        }

                                        ptr += len;
                                    }
                                    udev->num_interfaces = iface_idx;
                                }
                                kfree(cfg_buf);
                            }
                        }
                    } else {
                        /* FIXED (v4.11.0): P1-31 — no tracking structure means
                         * no slot owner: release it instead of leaking an
                         * enabled slot and its context/rings. */
                        log_printf(LOG_LEVEL_WARN,
                                   "xHCI: no memory for device on slot %d; releasing slot\n",
                                   slot_id);
                        xhci_release_slot(hc, (uint8_t)slot_id);
                    }
                } else {
                    /* FIXED (v4.11.0): P0-9 — descriptor read failed (possibly
                     * a timed-out EP0): release the slot instead of leaving it
                     * allocated and unusable. */
                    log_printf(LOG_LEVEL_WARN,
                               "xHCI: device descriptor unreadable on slot %d; releasing slot\n",
                               slot_id);
                    xhci_release_slot(hc, (uint8_t)slot_id);
                }
            }
        }
    }

    /*
     * FIXED (v4.11.0): P0-9 — if a command timed out while probing the
     * attached devices the controller is already marked dead.  Do not publish
     * it as a working controller (the boot log would say "xHCI USB OK" while
     * every transfer fails) and do not free anything: the controller may still
     * own the rings/contexts, so they are leaked on purpose.  The half-created
     * usb_device entries keep a valid pointer to the leaked controller and all
     * their transfers fail cleanly through the dead flag.
     */
    if (hc->dead) {
        log_printf(LOG_LEVEL_ERR,
                   "xHCI: controller died during device enumeration; leaving it"
                   " out of service (DMA memory intentionally leaked)\n");
        return -1;
    }

    hc->initialized = 1;

    /* Add to global list */
    hc->next = xhci_ctrl_list;
    xhci_ctrl_list = hc;

    return 0;
}

/* ================================================================
 * Interrupt-IN transfers (used by the HID driver)
 *
 * FIXED (v4.6.0): RPT-§12.1 — an interrupt IN endpoint produces no data
 * unless the host keeps a NORMAL TRB queued and rings the endpoint
 * doorbell.  The old HID poll loop only peeked at the event ring, so the
 * USB keyboard/mouse could never deliver a report.
 * ================================================================ */

/*
 * FIXED (v4.9.3): XHCI-BOUNCE-IN — interrupt-IN transfers used
 * virt_to_phys(buf) on the caller's buffer, so the controller DMAed into it
 * as if the virtual address were physical.  Only kernel heap inside the
 * 1 GiB identity map is safe there.  As in get_descriptor(), the transfer
 * now targets a bounce buffer from xhci_dma_alloc() and the completed bytes
 * are copied back into the caller's buffer by _poll().  The TRB lives in the
 * controller-owned ring between submit and poll, so the bounce buffer has to
 * outlive _submit(): a small static table tracks the in-flight entry per
 * (controller, slot, endpoint).  Only one transfer is in flight per endpoint
 * (ring->pending), and the HID poll path is single-threaded.
 */
#define XHCI_INT_IN_BOUNCE_MAX 32

struct xhci_int_in_bounce {
    struct xhci_controller *hc;
    uint8_t  slot_id;
    uint8_t  ep_id;
    uint16_t len;
    void    *user_buf;
    void    *dma_buf;
    int      used;
};

static struct xhci_int_in_bounce int_in_bounce[XHCI_INT_IN_BOUNCE_MAX];

static struct xhci_int_in_bounce *xhci_int_in_bounce_find(
    struct xhci_controller *hc, uint8_t slot_id, uint8_t ep_id) {
    for (int i = 0; i < XHCI_INT_IN_BOUNCE_MAX; i++) {
        if (int_in_bounce[i].used && int_in_bounce[i].hc == hc &&
            int_in_bounce[i].slot_id == slot_id &&
            int_in_bounce[i].ep_id == ep_id) {
            return &int_in_bounce[i];
        }
    }
    return NULL;
}

static struct xhci_int_in_bounce *xhci_int_in_bounce_alloc(
    struct xhci_controller *hc, uint8_t slot_id, uint8_t ep_id) {
    for (int i = 0; i < XHCI_INT_IN_BOUNCE_MAX; i++) {
        if (!int_in_bounce[i].used) {
            memset(&int_in_bounce[i], 0, sizeof(int_in_bounce[i]));
            int_in_bounce[i].used = 1;
            int_in_bounce[i].hc = hc;
            int_in_bounce[i].slot_id = slot_id;
            int_in_bounce[i].ep_id = ep_id;
            return &int_in_bounce[i];
        }
    }
    return NULL;
}

static void xhci_int_in_bounce_release(struct xhci_int_in_bounce *b) {
    if (!b) return;
    if (b->dma_buf) xhci_dma_free(b->dma_buf);
    memset(b, 0, sizeof(*b));
}

/*
 * FIXED (v4.11.0): P0-10 — forget every interrupt-IN bounce entry of a slot
 * that is being released.  The caller decides whether the DMA buffers may be
 * freed: with free_dma != 0 the Disable Slot command completed and the
 * controller no longer owns them; with free_dma == 0 the controller is dead
 * and the buffers are intentionally leaked (the bounce table entry is still
 * invalidated so no stale user_buf pointer survives).
 */
static void xhci_int_in_bounce_drop_slot(struct xhci_controller *hc,
                                         uint8_t slot_id, int free_dma) {
    if (!hc) return;
    for (int i = 0; i < XHCI_INT_IN_BOUNCE_MAX; i++) {
        struct xhci_int_in_bounce *b = &int_in_bounce[i];
        if (!b->used || b->hc != hc || b->slot_id != slot_id) continue;
        if (free_dma) {
            xhci_int_in_bounce_release(b);
        } else {
            if (b->dma_buf) {
                log_printf(LOG_LEVEL_WARN,
                           "xHCI: interrupt-IN bounce buffer for slot %u leaked"
                           " (controller may still DMA it)\n", slot_id);
            }
            memset(b, 0, sizeof(*b));   /* forget user_buf, keep the leak */
        }
    }
}

int xhci_interrupt_in_submit(struct xhci_controller *hc, uint8_t slot_id,
                             uint8_t ep_id, void *buf, uint16_t len) {
    if (!hc || hc->dead || !buf || len == 0 || slot_id == 0 ||
        slot_id > hc->max_slots) return -1;
    if (ep_id == 0 || ep_id > 31) return -1;

    struct xhci_device_slot *slot = &hc->slots[slot_id];
    if (!slot->addressed) return -1;

    struct xhci_transfer_ring *ring = &slot->ep_ring[ep_id];
    if (!ring->trbs || ring->dead) return -1;
    if (ring->pending) return 0;    /* one transfer in flight per endpoint */

    /* FIXED (v4.9.3): XHCI-BOUNCE-IN — DMA-safe bounce buffer instead of
     * handing the controller the caller's virtual address. */
    struct xhci_int_in_bounce *b = xhci_int_in_bounce_find(hc, slot_id, ep_id);
    if (b) xhci_int_in_bounce_release(b);   /* stale, completion never polled */
    b = xhci_int_in_bounce_alloc(hc, slot_id, ep_id);
    if (!b) {
        log_printf(LOG_LEVEL_WARN, "xHCI: no bounce slot for interrupt-IN\n");
        return -1;
    }
    uint64_t dma_phys = 0;
    void *dma_buf = xhci_dma_alloc(len, &dma_phys);
    if (!dma_buf) {
        xhci_int_in_bounce_release(b);
        return -1;
    }
    b->user_buf = buf;
    b->len = len;
    b->dma_buf = dma_buf;

    struct xhci_trb trb;
    memset(&trb, 0, sizeof(trb));
    trb.parameter = dma_phys;
    trb.status = (uint32_t)len & XHCI_TRB_LEN_MASK;
    trb.control = (uint32_t)(XHCI_TRB_TRANSFER_NORMAL << XHCI_TRB_TYPE_SHIFT)
                | XHCI_TRB_IOC;

    /* FIXED (v4.11.0): P1-31 — reserve the TD before writing it. */
    if (xhci_ring_reserve_td(ring, 1) != 0) {
        xhci_int_in_bounce_release(b);
        return -1;
    }
    xhci_ring_td_enqueue(ring, &trb);
    ring->pending = 1;
    ring->pending_len = len;

    __sync_synchronize();
    xhci_ring_doorbell(hc, slot_id, ep_id);
    return 0;
}

int xhci_interrupt_in_poll(struct xhci_controller *hc, uint8_t slot_id,
                           uint8_t ep_id, uint32_t *transferred) {
    if (!hc || hc->dead || slot_id == 0 || slot_id > hc->max_slots) return -1;
    if (ep_id == 0 || ep_id > 31) return -1;

    struct xhci_transfer_ring *ring = &hc->slots[slot_id].ep_ring[ep_id];
    if (!ring->trbs || !ring->pending) return 0;

    /* The completion length is bookkeeping of the TD being reaped: save it
     * before xhci_ring_td_complete() resets the field. */
    uint32_t pending_len = ring->pending_len;

    xhci_event_dispatch(hc);

    struct xhci_event_record rec;
    if (!xhci_event_record_pop(hc, XHCI_EVT_TRANSFER, slot_id, ep_id, &rec)) {
        return 0;    /* still in flight */
    }

    xhci_update_erdp(hc);
    xhci_clear_interrupt_pending(hc);
    /* FIXED (v4.11.0): P1-31 — completion means the controller consumed the
     * whole TD, so the producer/consumer positions can be reconciled. */
    xhci_ring_td_complete(ring);

    /* FIXED (v4.9.3): XHCI-BOUNCE-IN — find and release the bounce entry
     * that _submit() parked for this endpoint. */
    struct xhci_int_in_bounce *b = xhci_int_in_bounce_find(hc, slot_id, ep_id);

    if (rec.cc != XHCI_CC_SUCCESS && rec.cc != XHCI_CC_SHORT_PACKET) {
        log_printf(LOG_LEVEL_WARN,
                   "xHCI: interrupt-IN failed on slot %u ep %u (cc=%u)\n",
                   (unsigned)slot_id, (unsigned)ep_id, (unsigned)rec.cc);
        xhci_int_in_bounce_release(b);
        xhci_ring_td_fail(ring, 0);   /* halted endpoint: stop re-arming it */
        return -1;
    }

    uint32_t residual = rec.residual;
    if (residual > pending_len) residual = pending_len;
    uint32_t moved = pending_len - residual;
    if (b) {
        if (moved > (uint32_t)b->len) moved = (uint32_t)b->len;
        if (moved > 0 && b->user_buf && b->dma_buf) {
            memcpy(b->user_buf, b->dma_buf, (size_t)moved);
        }
        xhci_int_in_bounce_release(b);
    }
    if (transferred) *transferred = moved;
    return 1;
}

/* ================================================================
 * Bulk transfers (used by the USB mass-storage BOT driver)
 *
 * A bulk endpoint moves one NORMAL TRB per call with IOC set; the caller
 * gets the number of bytes the device actually transferred, which is what
 * BOT needs to validate the CSW residue.  The direction is encoded in the
 * endpoint id (odd = IN), exactly like the interrupt path.
 * ================================================================ */
int xhci_bulk_transfer(struct xhci_controller *hc, uint8_t slot_id,
                       uint8_t ep_id, void *buf, uint32_t len,
                       uint32_t timeout_ms, uint32_t *transferred) {
    if (!hc || hc->dead || slot_id == 0 || slot_id > hc->max_slots) return -1;
    if (ep_id == 0 || ep_id > 31) return -1;
    if (len && !buf) return -1;

    struct xhci_device_slot *slot = &hc->slots[slot_id];
    if (!slot->addressed) return -1;

    struct xhci_transfer_ring *ring = &slot->ep_ring[ep_id];
    if (!ring->trbs || ring->dead) return -1;
    /*
     * FIXED (v4.14.0): P1 — a TD is already in flight on this endpoint.
     * Returning 0 here claimed success for a transfer that was never
     * submitted: the BOT caller then advanced to the next stage while the
     * previous TD still owned its bounce buffer, desynchronising the
     * CBW/data/CSW sequence.  -EAGAIN is an honest "not submitted, try
     * again"; every caller (usb/storage.c bot_transfer) treats any non-zero
     * result as a failed transport stage instead of continuing.
     */
    if (ring->pending) return -EAGAIN;
    if (len > XHCI_TRB_LEN_MASK) return -1;

    /*
     * FIXED (v4.9.3): XHCI-BOUNCE-BULK — the TRB used virt_to_phys(buf), a
     * plain cast: the controller DMAs the caller's buffer as if it were a
     * physical address.  That is only valid inside the 1 GiB identity map
     * (kernel heap), so a user/kernel-high-half buffer made the controller
     * write arbitrary physical memory.  Use the same DMA bounce buffer as the
     * get_descriptor control path: copy in for OUT, copy back for IN, free on
     * every path.  Endpoint id is odd for IN, even for OUT.
     */
    int is_in = (ep_id & 1) != 0;
    uint64_t dma_phys = 0;
    void *dma_buf = NULL;
    if (len) {
        dma_buf = xhci_dma_alloc(len, &dma_phys);
        /* -1: every other error path in this function returns -1 and all
         * callers only test for a non-zero result. */
        if (!dma_buf) return -1;
        if (!is_in) memcpy(dma_buf, buf, (size_t)len);
    }

    struct xhci_trb trb;
    memset(&trb, 0, sizeof(trb));
    trb.parameter = dma_phys;
    trb.status = len & XHCI_TRB_LEN_MASK;
    trb.control = (uint32_t)(XHCI_TRB_TRANSFER_NORMAL << XHCI_TRB_TYPE_SHIFT)
                | XHCI_TRB_IOC;

    /* FIXED (v4.11.0): P1-31 — reserve the TD before writing it. */
    if (xhci_ring_reserve_td(ring, 1) != 0) {
        if (dma_buf) xhci_dma_free(dma_buf);
        return -1;
    }
    xhci_ring_td_enqueue(ring, &trb);
    ring->pending = 1;
    ring->pending_len = len;
    __sync_synchronize();
    xhci_ring_doorbell(hc, slot_id, ep_id);

    uint32_t residual = 0;
    int wait_rc = xhci_wait_transfer(hc, slot_id, ep_id,
                                     timeout_ms ? timeout_ms : XHCI_TIMEOUT_MS,
                                     &residual);
    if (wait_rc != XHCI_XFER_OK) {
        if (wait_rc == XHCI_XFER_TIMEOUT) {
            /*
             * FIXED (v4.11.0): P0-9 — the TD is still in the controller's
             * hands.  Never free its bounce buffer on this path: leak it and
             * take the endpoint out of service, otherwise a late DMA write
             * lands in whatever the allocator handed out next.
             */
            xhci_ring_td_fail(ring, 1);
            log_printf(LOG_LEVEL_ERR,
                       "xHCI: bulk transfer timed out on slot %u ep %u;"
                       " bounce buffer leaked and endpoint taken out of service\n",
                       (unsigned)slot_id, (unsigned)ep_id);
            return -1;
        }
        /* Failed completion: the controller consumed the TD, so the buffer is
         * safe to free, but the endpoint is halted and is not re-armed. */
        xhci_ring_td_fail(ring, 0);
        if (dma_buf) xhci_dma_free(dma_buf);
        return -1;
    }
    xhci_ring_td_complete(ring);

    if (residual > len) residual = len;
    uint32_t moved = len - residual;
    if (is_in && dma_buf && moved > 0) {
        memcpy(buf, dma_buf, (size_t)moved);
    }
    if (dma_buf) xhci_dma_free(dma_buf);
    if (transferred) *transferred = moved;
    return 0;
}

/* ================================================================
 * Initialize xHCI subsystem
 * ================================================================ */
void xhci_poll(void) {
    for (struct xhci_controller *hc = xhci_ctrl_list; hc; hc = hc->next) {
        /* FIXED (v4.11.0): P1-27/P0-9 — a dead controller accepts no more
         * commands; draining its event ring and re-running port changes would
         * only spin the idle loop. */
        if (hc->dead) continue;
        xhci_event_dispatch(hc);
        xhci_process_port_changes(hc);
    }
}

void xhci_init(void) {
    log_printf(LOG_LEVEL_INFO, "xHCI: scanning for USB controllers...\n");

    /* Find xHCI controllers via PCI */
    struct pci_device *pci = pci_get_device_list();
    int found = 0;
    int matched = 0;   /* R-02: matching PCI devices, regardless of outcome */

    while (pci) {
        if (pci->class_code == XHCI_PCI_CLASS &&
            pci->subclass   == XHCI_PCI_SUBCLASS &&
            pci->prog_if    == XHCI_PCI_PROG_IF) {
            log_printf(LOG_LEVEL_INFO,
                       "xHCI: found controller at %02x:%02x.%x [%04x:%04x]\n",
                       pci->bus, pci->device, pci->function,
                       pci->vendor_id, pci->device_id);
            matched++;
            if (xhci_init_controller(pci) == 0) {
                found++;
            }
        }
        pci = pci->next;
    }

    /*
     * FIXED (v4.5.2): R-02 — record the real outcome for the boot log.
     * The boot log printed "driver: xHCI USB OK" even when this function
     * had just logged "no USB 3.0 controllers found".
     *   0 = absent (no matching PCI device), 1 = ready, -1 = failed.
     */
    if (matched == 0) {
        g_xhci_status = 0;
    } else if (found == 0) {
        g_xhci_status = -1;
    } else {
        g_xhci_status = 1;
    }

    if (found == 0) {
        log_printf(LOG_LEVEL_INFO, "xHCI: no USB 3.0 controllers found\n");
    } else {
        log_printf(LOG_LEVEL_INFO, "xHCI: initialized %d controller(s)\n", found);
    }
}

/* FIXED (v4.5.2): R-02 — see the status comment in xhci_init(). */
int xhci_get_status(void) { return g_xhci_status; }

/* ================================================================
 * Get the first controller
 * ================================================================ */
struct xhci_controller *xhci_get_controller(void) {
    return xhci_ctrl_list;
}
