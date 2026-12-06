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
#include "../pci.h"
#include "../include/log.h"
#include "../include/string.h"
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
 */
static void xhci_release_slot(struct xhci_controller *hc, uint8_t slot_id) {
    if (!hc || slot_id == 0 || slot_id > hc->max_slots) return;

    struct xhci_device_slot *slot = &hc->slots[slot_id];
    if (!slot->enabled) return;

    struct xhci_trb cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.control = (uint32_t)(XHCI_TRB_DISABLE_SLOT << XHCI_TRB_TYPE_SHIFT)
                | ((uint32_t)slot_id << 24);
    (void)xhci_send_command(hc, &cmd);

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
 * controller pointer, then unlinks the device from the global list. */
void usb_device_remove(struct xhci_controller *hc, uint32_t port) {
    struct usb_device *prev = NULL;
    struct usb_device *dev = usb_dev_list;
    while (dev) {
        if (dev->hc == hc && dev->root_port == (uint8_t)(port + 1)) {
            if (prev) {
                prev->next = dev->next;
            } else {
                usb_dev_list = dev->next;
            }
            if (usb_dev_tail == dev) {
                usb_dev_tail = prev;
            }
            log_printf(LOG_LEVEL_INFO, "xHCI: device removed from port %d\n", port);
            xhci_release_slot(hc, dev->slot_id);
            kfree(dev);
            return;
        }
        prev = dev;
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

static struct xhci_trb *xhci_ring_enqueue(struct xhci_transfer_ring *ring);
static void xhci_event_dispatch(struct xhci_controller *hc);
static void xhci_event_pump(struct xhci_controller *hc);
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

    /* Link TRB at the end points back to the segment start.  TC tells the
     * controller to toggle its cycle state after following it. */
    struct xhci_trb *link = &ring->trbs[size - 1];
    link->parameter = ring->phys_addr;
    link->status = 0;
    link->control = (uint32_t)(XHCI_TRB_LINK << XHCI_TRB_TYPE_SHIFT)
                  | XHCI_TRB_TC;
}

static struct xhci_trb *xhci_ring_enqueue(struct xhci_transfer_ring *ring) {
    if (!ring || !ring->trbs || ring->size < 2) return NULL;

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
    return &ring->trbs[idx];
}

static uint64_t xhci_ring_enqueue_trb(struct xhci_transfer_ring *ring,
                                      struct xhci_trb *trb) {
    if (!ring || !trb) return 0;
    struct xhci_trb *dst = xhci_ring_enqueue(ring);
    if (!dst) return 0;
    /* The cycle bit of the *new* segment is the PCS after a possible wrap. */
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
static struct xhci_trb *xhci_event_ring_dequeue_raw(struct xhci_controller *hc) {
    if (!hc || !hc->event_ring) return NULL;

    uint64_t irq_flags = irq_save();
    spin_lock(&xhci_event_lock);

    uint32_t idx = hc->event_ring_dequeue;
    struct xhci_trb *evt = &hc->event_ring[idx];

    /* Check if the event is valid (cycle bit == consumer cycle state) */
    if ((evt->control & XHCI_TRB_C) != hc->event_ring_ccs) {
        spin_unlock(&xhci_event_lock);
        irq_restore(irq_flags);
        return NULL;
    }

    hc->event_ring_dequeue = (idx + 1) % XHCI_EVENT_RING_SIZE;
    if (hc->event_ring_dequeue == 0) {
        hc->event_ring_ccs ^= 1;
    }

    spin_unlock(&xhci_event_lock);
    irq_restore(irq_flags);
    return evt;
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
        idx = 0;   /* overflow: drop the oldest slot */
        log_printf(LOG_LEVEL_WARN, "xHCI: routed event queue full, dropping entry\n");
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

/* Consume the next event from the ring and route it. */
static void xhci_event_dispatch(struct xhci_controller *hc) {
    struct xhci_trb *ring_evt = xhci_event_ring_dequeue_raw(hc);
    if (!ring_evt) {
        return;
    }

    struct xhci_trb evt = *ring_evt;   /* copy before ERDP lets the HC reuse it */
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

/* Drain everything currently available from the event ring. */
static void xhci_event_pump(struct xhci_controller *hc) {
    for (int i = 0; i < XHCI_EVENT_RING_SIZE; i++) {
        struct xhci_trb *evt = &hc->event_ring[hc->event_ring_dequeue];
        if ((evt->control & XHCI_TRB_C) != hc->event_ring_ccs) break;
        xhci_event_dispatch(hc);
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
 * slot_filter == 0 skips slot matching (Enable Slot).
 */
static int xhci_command_execute(struct xhci_controller *hc,
                                struct xhci_trb *cmd_trb,
                                uint8_t slot_filter,
                                struct xhci_event_record *out) {
    if (!hc || !cmd_trb || !hc->cmd_ring.trbs) return -1;
    /* Completion matching is by command-TRB address; the slot hint is kept
     * for the callers' convenience and logging only. */
    (void)slot_filter;

    uint64_t flags = spin_lock_irqsave_ex(&hc->cmd_lock);

    uint64_t cmd_phys = xhci_ring_enqueue_trb(&hc->cmd_ring, cmd_trb);
    __sync_synchronize();
    xhci_write_doorbell(hc, 0, 0);
    __sync_synchronize();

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
            log_printf(LOG_LEVEL_WARN, "xHCI: command timed out\n");
            result = -1;
            break;
        }
        asm volatile ("pause" ::: "memory");
    }

    xhci_update_erdp(hc);
    xhci_clear_interrupt_pending(hc);
    spin_unlock_irqrestore_ex(&hc->cmd_lock, flags);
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
    if (!hc) return -1;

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
    if (!hc || slot_id == 0 || slot_id > hc->max_slots) return -1;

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

    /* Allocate transfer ring for EP0 */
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

    free_page(ictx);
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
    if (!hc || slot_id == 0 || slot_id > hc->max_slots) return -1;
    if (ep_id < 0 || ep_id > 31) return -1;

    struct xhci_device_slot *slot = &hc->slots[slot_id];
    if (!slot->enabled) return -1;

    /* FIXED (v4.2.7): BUG-XHCI-EPRING-LEAK - Free old TRB array before
     * overwriting the ep_ring.  Without this, re-configuring an endpoint
     * leaks the previously-allocated TRB array. */
    if (slot->ep_ring[ep_id].trbs) {
        free_page(slot->ep_ring[ep_id].trbs);   /* page-backed TRB ring */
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
    ep->ctx_0 = ((uint32_t)interval & 0xFFU) << 16;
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
    if (port_index >= hc->num_ports) return -1;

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

    /* Wait for reset to complete */
    int timeout = 1000000;
    while (timeout-- > 0) {
        portsc = xhci_read_port(hc, port_index);
        if (!(portsc & XHCI_PORTSC_PR)) break;
        for (volatile int i = 0; i < 1000; i++) {
            asm volatile ("pause" ::: "memory");
        }
    }

    if (timeout <= 0) {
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
     */
    for (volatile int i = 0; i < 2000000; i++) asm volatile ("pause" ::: "memory");

    return slot_id;
}

/* ================================================================
 * Transfer completion wait (routed events)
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
                return -1;
            }
            if (residual) *residual = rec.residual;
            return 0;
        }
        if (xhci_deadline_expired(start_tsc, timeout_ms) ||
            ++spins > XHCI_SPIN_MAX_ITER) {
            log_printf(LOG_LEVEL_WARN,
                       "xHCI: transfer timed out on slot %u ep %u\n",
                       (unsigned)slot_id, (unsigned)ep_id);
            xhci_update_erdp(hc);
            return -1;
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
    if (!hc || slot_id == 0 || slot_id > hc->max_slots) return -1;

    struct xhci_device_slot *slot = &hc->slots[slot_id];
    if (!slot->addressed || !slot->ep_ring[1].trbs) return -1;

    struct xhci_transfer_ring *ring = &slot->ep_ring[1];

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

    /* Enqueue setup + data + status */
    xhci_ring_enqueue_trb(ring, &setup_trb);
    xhci_ring_enqueue_trb(ring, &data_trb);
    xhci_ring_enqueue_trb(ring, &status_trb);

    /* Ring doorbell for EP0 */
    xhci_ring_doorbell(hc, slot_id, 1);

    /* Wait for this slot's EP0 transfer event. */
    uint32_t residual = 0;
    if (xhci_wait_transfer(hc, slot_id, 1, XHCI_TIMEOUT_MS, &residual) != 0) {
        log_printf(LOG_LEVEL_WARN, "xHCI: get descriptor timed out\n");
        xhci_dma_free(data_buf);
        return -1;
    }

    /* Copy the (possibly short) result back to the caller. */
    memcpy(buf, data_buf, len);
    xhci_dma_free(data_buf);

    /* NOTE: the endpoint transfer ring is circular and the controller keeps
     * its own dequeue pointer in the endpoint context; never reset the
     * software enqueue/cycle state between transfers. */

    return (int)len;
}

/* ================================================================
 * Set Configuration
 * ================================================================ */
int xhci_set_configuration(struct xhci_controller *hc, uint8_t slot_id,
                           uint8_t config_value) {
    if (!hc || slot_id == 0 || slot_id > hc->max_slots) return -1;

    struct xhci_device_slot *slot = &hc->slots[slot_id];
    if (!slot->addressed || !slot->ep_ring[1].trbs) return -1;

    struct xhci_transfer_ring *ring = &slot->ep_ring[1];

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

    xhci_ring_enqueue_trb(ring, &setup_trb);
    xhci_ring_enqueue_trb(ring, &status_trb);

    xhci_ring_doorbell(hc, slot_id, 1);

    uint32_t residual = 0;
    if (xhci_wait_transfer(hc, slot_id, 1, XHCI_TIMEOUT_MS, &residual) != 0) {
        log_printf(LOG_LEVEL_WARN, "xHCI: set configuration timed out\n");
        return -1;
    }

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

    /* Free the slot resources (Disable Slot + context/ring release) */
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
    if (!hc || port_id >= hc->num_ports) return;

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

                            /* L2: hot-plugged mass storage is attached right
                             * here, mirroring the boot-time probe. */
                            {
                                extern int usb_storage_probe(struct usb_device *);
                                (void)usb_storage_probe(udev);
                            }
                        }
                    }
                }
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
    if (!hc) return;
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

/* ================================================================
 * Interrupt Handler
 * ================================================================ */
void xhci_interrupt_handler(void *stack) {
    (void)stack;

    struct xhci_controller *hc = xhci_ctrl_list;
    while (hc) {
        /* Check USBSTS for interrupt status */
        uint32_t usbsts = xhci_read_op(hc, XHCI_REG_USBSTS);
        if (usbsts & XHCI_STS_EINT) {
            /*
             * FIXED (v4.6.0): RPT-§12.1 — route every pending event through
             * the single dispatcher.  Command/transfer completions are
             * queued for their waiters instead of being consumed and
             * dropped here; port-status-change events are handled in place.
             */
            xhci_event_pump(hc);
            xhci_update_erdp(hc);
            xhci_clear_interrupt_pending(hc);
            xhci_write_op(hc, XHCI_REG_USBSTS, XHCI_STS_EINT);
        }

        /* Clear port change bits */
        if (usbsts & XHCI_STS_PCD) {
            xhci_write_op(hc, XHCI_REG_USBSTS, XHCI_STS_PCD);
        }

        hc = hc->next;
    }
}

/* ================================================================
 * Controller Initialization
 * ================================================================ */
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
        kfree(hc);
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
            log_printf(LOG_LEVEL_ERR, "xHCI: cannot map BAR0 (phys 0x%llx)",
                       (unsigned long long)mmio_phys);
            log_printf(LOG_LEVEL_ERR, "\n");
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

    int timeout = 5000000;
    while (timeout-- > 0) {
        usbcmd = xhci_read_op(hc, XHCI_REG_USBCMD);
        uint32_t usbsts = xhci_read_op(hc, XHCI_REG_USBSTS);
        if (!(usbcmd & XHCI_CMD_HCRST) && !(usbsts & XHCI_STS_CNR)) break;
        for (volatile int i = 0; i < 1000; i++) {
            asm volatile ("pause" ::: "memory");
        }
    }
    if (timeout <= 0) {
        log_printf(LOG_LEVEL_ERR, "xHCI: controller reset timed out\n");
        kfree(hc);
        return -1;
    }
    log_printf(LOG_LEVEL_INFO, "xHCI: controller reset complete\n");

    /* ---- Allocate DCBAA (64-byte aligned: one page) ---- */
    hc->dcbaa = (uint64_t *)alloc_page();
    if (!hc->dcbaa) {
        kfree(hc);
        return -1;
    }
    hc->dcbaa_phys = (uint64_t)(uintptr_t)hc->dcbaa;

    /* Set DCBAAP */
    xhci_write_op64(hc, XHCI_REG_DCBAAP_LO, hc->dcbaa_phys);

    /* ---- Scratchpad buffers ---- */
    uint32_t hcsparams2 = xhci_read32((volatile uint32_t *)((uintptr_t)hc->mmio_base + XHCI_REG_HCSPARAMS2));
    uint32_t num_sp = (((hcsparams2 >> 21) & 0x1FU) << 5) | ((hcsparams2 >> 27) & 0x1FU);
    if (num_sp > XHCI_MAX_SCRATCHPAD_BUFFERS) num_sp = XHCI_MAX_SCRATCHPAD_BUFFERS;
    if (num_sp > 0) {
        hc->scratchpad_buf_array = (uint64_t *)alloc_page();
        if (!hc->scratchpad_buf_array) {
            free_page(hc->dcbaa);
            hc->dcbaa = NULL;
            kfree(hc);
            return -1;
        }
        hc->scratchpad_buf_array_phys = (uint64_t)(uintptr_t)hc->scratchpad_buf_array;
        for (uint32_t s = 0; s < num_sp; s++) {
            void *sp_page = alloc_page();
            if (!sp_page) {
                for (uint32_t j = 0; j < s; j++) {
                    free_page(hc->scratchpad_bufs[j]);
                    hc->scratchpad_bufs[j] = NULL;
                }
                free_page(hc->scratchpad_buf_array);
                hc->scratchpad_buf_array = NULL;
                free_page(hc->dcbaa);
                hc->dcbaa = NULL;
                kfree(hc);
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
        free_page(hc->dcbaa);
        hc->dcbaa = NULL;
        kfree(hc);
        return -1;
    }

    /* Set CRCR */
    uint64_t crcr = hc->cmd_ring.phys_addr | XHCI_CRCR_RCS;
    xhci_write_op64(hc, XHCI_REG_CRCR_LO, crcr);

    /* ---- Allocate Event Ring and ERST (both 64-byte aligned) ---- */
    hc->event_ring = (struct xhci_trb *)alloc_page();
    if (!hc->event_ring) {
        free_page(hc->cmd_ring.trbs);
        free_page(hc->dcbaa);
        hc->dcbaa = NULL;
        kfree(hc);
        return -1;
    }
    memset(hc->event_ring, 0, PAGE_SIZE);
    hc->event_ring_phys = (uint64_t)(uintptr_t)hc->event_ring;
    hc->event_ring_dequeue = 0;
    hc->event_ring_ccs = 1;

    hc->erst = (struct xhci_erst_entry *)alloc_page();
    if (!hc->erst) {
        free_page(hc->event_ring);
        hc->event_ring = NULL;
        free_page(hc->cmd_ring.trbs);
        free_page(hc->dcbaa);
        hc->dcbaa = NULL;
        kfree(hc);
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
     * This driver polls the event ring; the controller IRQ is not routed to
     * an interrupt handler yet, so INTE/IMAN.IE stay clear and the ISR does
     * the right thing (route events, clear IMAN.IP) if it is installed later.
     */
    xhci_write_runtime(hc, XHCI_IMAN(0), 0);
    xhci_write_runtime(hc, XHCI_IMOD(0), 0);  /* No moderation */

    /* ---- Set Max Slots ---- */
    xhci_write_op(hc, XHCI_REG_CONFIG, hc->max_slots & XHCI_CONFIG_MAX_SLOTS_MASK);

    /* ---- Start Controller ---- */
    usbcmd = xhci_read_op(hc, XHCI_REG_USBCMD);
    usbcmd |= XHCI_CMD_RS;
    xhci_write_op(hc, XHCI_REG_USBCMD, usbcmd);

    /* Wait for controller to be ready */
    timeout = 5000000;
    while (timeout-- > 0) {
        uint32_t usbsts = xhci_read_op(hc, XHCI_REG_USBSTS);
        if (!(usbsts & XHCI_STS_HCH)) break;
        for (volatile int i = 0; i < 1000; i++) {
            asm volatile ("pause" ::: "memory");
        }
    }
    if (timeout <= 0) {
        log_printf(LOG_LEVEL_ERR, "xHCI: controller failed to start\n");
        /* FIXED (v4.2.7): BUG-XHCI-INIT-LEAK — Free all allocated resources
         * on the error path (slots, contexts, endpoint rings, scratchpads,
         * event ring, command ring, DCBAA, ERST). */
        for (uint32_t s = 1; s <= hc->max_slots; s++) {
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
        for (uint32_t s = 0; s < hc->num_scratchpads; s++) {
            if (hc->scratchpad_bufs[s]) free_page(hc->scratchpad_bufs[s]);
        }
        if (hc->scratchpad_buf_array) free_page(hc->scratchpad_buf_array);
        if (hc->event_ring) free_page(hc->event_ring);
        if (hc->erst) free_page(hc->erst);
        if (hc->cmd_ring.trbs) free_page(hc->cmd_ring.trbs);
        if (hc->dcbaa) free_page(hc->dcbaa);
        kfree(hc);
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
                    }
                }
            }
        }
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

int xhci_interrupt_in_submit(struct xhci_controller *hc, uint8_t slot_id,
                             uint8_t ep_id, void *buf, uint16_t len) {
    if (!hc || !buf || len == 0 || slot_id == 0 || slot_id > hc->max_slots) return -1;
    if (ep_id == 0 || ep_id > 31) return -1;

    struct xhci_device_slot *slot = &hc->slots[slot_id];
    if (!slot->addressed) return -1;

    struct xhci_transfer_ring *ring = &slot->ep_ring[ep_id];
    if (!ring->trbs) return -1;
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

    if (xhci_ring_enqueue_trb(ring, &trb) == 0) {
        xhci_int_in_bounce_release(b);
        return -1;
    }
    ring->pending = 1;
    ring->pending_len = len;

    __sync_synchronize();
    xhci_ring_doorbell(hc, slot_id, ep_id);
    return 0;
}

int xhci_interrupt_in_poll(struct xhci_controller *hc, uint8_t slot_id,
                           uint8_t ep_id, uint32_t *transferred) {
    if (!hc || slot_id == 0 || slot_id > hc->max_slots) return -1;
    if (ep_id == 0 || ep_id > 31) return -1;

    struct xhci_transfer_ring *ring = &hc->slots[slot_id].ep_ring[ep_id];
    if (!ring->trbs || !ring->pending) return 0;

    xhci_event_dispatch(hc);

    struct xhci_event_record rec;
    if (!xhci_event_record_pop(hc, XHCI_EVT_TRANSFER, slot_id, ep_id, &rec)) {
        return 0;    /* still in flight */
    }

    xhci_update_erdp(hc);
    xhci_clear_interrupt_pending(hc);
    ring->pending = 0;

    /* FIXED (v4.9.3): XHCI-BOUNCE-IN — find and release the bounce entry
     * that _submit() parked for this endpoint. */
    struct xhci_int_in_bounce *b = xhci_int_in_bounce_find(hc, slot_id, ep_id);

    if (rec.cc != XHCI_CC_SUCCESS && rec.cc != XHCI_CC_SHORT_PACKET) {
        log_printf(LOG_LEVEL_WARN,
                   "xHCI: interrupt-IN failed on slot %u ep %u (cc=%u)\n",
                   (unsigned)slot_id, (unsigned)ep_id, (unsigned)rec.cc);
        xhci_int_in_bounce_release(b);
        return -1;
    }

    uint32_t residual = rec.residual;
    if (residual > ring->pending_len) residual = ring->pending_len;
    uint32_t moved = ring->pending_len - residual;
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
    if (!hc || slot_id == 0 || slot_id > hc->max_slots) return -1;
    if (ep_id == 0 || ep_id > 31) return -1;
    if (len && !buf) return -1;

    struct xhci_device_slot *slot = &hc->slots[slot_id];
    if (!slot->addressed) return -1;

    struct xhci_transfer_ring *ring = &slot->ep_ring[ep_id];
    if (!ring->trbs) return -1;
    if (ring->pending) return 0;          /* one TD in flight per endpoint */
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
        /* -1 (not -ENOMEM): this translation unit does not include errno.h and
         * every other error path in this function returns -1. */
        if (!dma_buf) return -1;
        if (!is_in) memcpy(dma_buf, buf, (size_t)len);
    }

    if (len) {
        struct xhci_trb trb;
        memset(&trb, 0, sizeof(trb));
        trb.parameter = dma_phys;
        trb.status = len & XHCI_TRB_LEN_MASK;
        trb.control = (uint32_t)(XHCI_TRB_TRANSFER_NORMAL << XHCI_TRB_TYPE_SHIFT)
                    | XHCI_TRB_IOC;
        xhci_ring_enqueue_trb(ring, &trb);
        ring->pending = 1;
        ring->pending_len = len;
        __sync_synchronize();
        xhci_ring_doorbell(hc, slot_id, ep_id);
    } else {
        /* Zero-length packet (BOT uses one for the CSW stage on some
         * devices); a NORMAL TRB with length 0 and IOC is enough. */
        struct xhci_trb trb;
        memset(&trb, 0, sizeof(trb));
        trb.parameter = 0;
        trb.status = 0;
        trb.control = (uint32_t)(XHCI_TRB_TRANSFER_NORMAL << XHCI_TRB_TYPE_SHIFT)
                    | XHCI_TRB_IOC;
        xhci_ring_enqueue_trb(ring, &trb);
        ring->pending = 1;
        ring->pending_len = 0;
        __sync_synchronize();
        xhci_ring_doorbell(hc, slot_id, ep_id);
    }

    uint32_t residual = 0;
    if (xhci_wait_transfer(hc, slot_id, ep_id,
                           timeout_ms ? timeout_ms : XHCI_TIMEOUT_MS,
                           &residual) != 0) {
        ring->pending = 0;
        if (dma_buf) xhci_dma_free(dma_buf);
        return -1;
    }
    ring->pending = 0;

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