/*
 * virtio_net.c - VirtIO Network Device Driver (PCI transport)
 *
 * Implements a basic VirtIO 1.0 network device driver.
 * Supports packet send/receive and device registration.
 */
#include "virtio.h"
#include "pci.h"
#include "netdev.h"
#include "include/portio.h"
#include "include/log.h"
#include "include/string.h"
#include "include/errno.h"
#include "mem.h"
#include "pagetable.h"      /* FIXED (v4.7.0): MMIO BAR mapping */
#include <stdint.h>

/* ================================================================
 * VirtIO PCI Vendor/Device IDs for Network
 * ================================================================ */
#define VIRTIO_PCI_VENDOR_ID       0x1AF4
#define VIRTIO_PCI_DEVICE_NET_MODERN 0x1041
#define VIRTIO_PCI_DEVICE_NET_LEGACY 0x1000

#define VIRTIO_NET_RX_QUEUE        0
#define VIRTIO_NET_TX_QUEUE        1
/*
 * FIXED (v4.15.0): P2-12 — RX/TX bounce buffers are sized for a VLAN-tagged
 * full-MTU frame (1514 + one 4-byte 802.1Q tag; 1522 allows QinQ as well).
 * The old 1514-byte buffer could not hold a tagged full-MTU frame, and the
 * device silently dropped those frames (no 0x8100 demux either).
 */
#define VIRTIO_NET_MAX_PACKET      1522
/* FIXED (v4.7.0): the header size depends on the transport.
 *
 * Legacy (virtio 0.9.5): 10 bytes (num_buffers exists only with
 * VIRTIO_NET_F_MRG_RXBUF, which this driver never negotiates).
 * Modern (VIRTIO_F_VERSION_1): 12 bytes — the num_buffers field is part
 * of the header unconditionally.  Using 10 on a modern device shifted
 * every received frame by two bytes (the Ethernet header began with the
 * num_buffers field, so all MAC checks failed and DHCP never saw an
 * OFFER) and shifted every transmitted frame the same way. */
#define VIRTIO_NET_HDR_LEN_LEGACY  10
#define VIRTIO_NET_HDR_LEN_MODERN  12

/* VirtIO PCI capability vendor-specific CFG type */
#define VIRTIO_PCI_CAP_VENDOR_CFG  0x09

/* Legacy BAR0 register offsets (I/O port space) */
#define VIRTIO_LEGACY_DEV_FEATURES     0x00
#define VIRTIO_LEGACY_GUEST_FEATURES   0x04
#define VIRTIO_LEGACY_QUEUE_PFN        0x08
#define VIRTIO_LEGACY_QUEUE_NUM        0x0C
#define VIRTIO_LEGACY_QUEUE_SELECT     0x0E
#define VIRTIO_LEGACY_QUEUE_NOTIFY     0x10
#define VIRTIO_LEGACY_STATUS           0x12
#define VIRTIO_LEGACY_CONFIG           0x14

/* ================================================================
 * VirtIO Network Device Private Data
 * ================================================================ */
struct virtio_net_dev {
    struct pci_device *pci;
    struct net_device netdev;

    int is_legacy;

    /* Legacy (0.9.5 transitional) BAR0 I/O port range. */
    uint16_t legacy_io_base;

    /* MMIO base addresses */
    volatile uint32_t *common_cfg;
    volatile uint32_t *notify_cfg;
    volatile uint32_t *isr_cfg;
    volatile uint8_t  *device_cfg;

    uint32_t notify_off_multiplier;

    /* Virtqueues */
    struct virtq rx_vq;
    struct virtq tx_vq;
    int rx_ready;
    int tx_ready;

    /* FIXED (v4.6.0): RPT-§10.7 — negotiated feature bits (MTU/MAC are
     * only valid in the device config space when their feature bit was
     * accepted) and per-queue serialization locks. */
    uint64_t features;
    uint32_t hdr_len;          /* 10 (legacy) or 12 (modern) */
    int have_mac;
    int have_mtu;
    spinlock_t tx_lock;
    spinlock_t rx_lock;
    /*
     * FIXED (v4.11.0): P1-28 / P2-55 — tx_lock only protects the ownership
     * flag below now instead of serialising the whole submit + device poll
     * (which held a spinlock for up to 5 s and, because it was a plain
     * spin_lock, relied on MCS same-task recursion semantics if the send
     * path was ever reached from IRQ context).  The flag sections use
     * irqsave, and a re-entrant submission from the same execution context
     * is detected and refused.
     */
    volatile int tx_busy;   /* 1 = one caller owns the TX virtqueue */
    void        *tx_owner;  /* execution context that owns it */
    int dead;

    /* Receive buffers, indexed by the descriptor id currently holding
     * them.  FIXED (v4.6.0): RPT-§10.7 — the old code assumed the
     * re-submitted descriptor reused the same index, so after the first
     * completion the mapping pointed at the wrong buffer. */
    void *rx_buffers[VIRTIO_VQ_MAX_SIZE];

    struct virtio_net_dev *next;
};

static struct virtio_net_dev *net_dev_list = NULL;

/* ================================================================
 * MMIO Access Helpers
 *
 * VirtIO MMIO registers must be accessed in program order.
 * ================================================================ */
#define mmio_mb() asm volatile ("mfence" ::: "memory")

static inline uint8_t mmio_read8(volatile uint8_t *addr) {
    uint8_t v = *addr;
    mmio_mb();
    return v;
}

static inline uint16_t mmio_read16(volatile uint16_t *addr) {
    uint16_t v = *addr;
    mmio_mb();
    return v;
}

static inline uint32_t mmio_read32(volatile uint32_t *addr) {
    uint32_t v = *addr;
    mmio_mb();
    return v;
}

static inline void mmio_write8(volatile uint8_t *addr, uint8_t val) {
    mmio_mb();
    *addr = val;
}

static inline void mmio_write16(volatile uint16_t *addr, uint16_t val) {
    mmio_mb();
    *addr = val;
}

static inline void mmio_write32(volatile uint32_t *addr, uint32_t val) {
    mmio_mb();
    *addr = val;
}

static inline void mmio_write64(volatile uint64_t *addr, uint64_t val) {
    mmio_mb();
    *addr = val;
}

/*
 * FIXED (v4.7.0): byte-offset accessors for the modern common
 * configuration.
 *
 * Half of the virtio common-cfg fields are 16-bit and live at 2-byte
 * aligned, but NOT 4-byte aligned, offsets (queue_select at 0x16,
 * queue_msix_vector at 0x1A, queue_notify_off at 0x1E).  The driver
 * addressed everything as `common_cfg[offset / 4]`, which truncates:
 * `[0x16 / 4]` is `[5]` = byte 0x14, so `queue_select` was never written.
 * Every queue setup therefore programmed QUEUE 0: the RX queue ended up
 * with the TX ring addresses (no buffers -> QEMU: "receive queue contains
 * no in buffers") and TX queue 1 was never enabled (every send failed).
 * All accesses now go through explicit byte offsets.
 */
static inline uint8_t cfg_read8(struct virtio_net_dev *d, uint32_t off) {
    return *(volatile uint8_t *)((uint8_t *)d->common_cfg + off);
}
static inline void cfg_write8(struct virtio_net_dev *d, uint32_t off, uint8_t v) {
    mmio_mb();
    *(volatile uint8_t *)((uint8_t *)d->common_cfg + off) = v;
}
static inline uint16_t cfg_read16(struct virtio_net_dev *d, uint32_t off) {
    return *(volatile uint16_t *)((uint8_t *)d->common_cfg + off);
}
static inline void cfg_write16(struct virtio_net_dev *d, uint32_t off, uint16_t v) {
    mmio_mb();
    *(volatile uint16_t *)((uint8_t *)d->common_cfg + off) = v;
}
static inline uint32_t cfg_read32(struct virtio_net_dev *d, uint32_t off) {
    return *(volatile uint32_t *)((uint8_t *)d->common_cfg + off);
}
static inline void cfg_write32(struct virtio_net_dev *d, uint32_t off, uint32_t v) {
    mmio_mb();
    *(volatile uint32_t *)((uint8_t *)d->common_cfg + off) = v;
}

/* ================================================================
 * DMA address discipline (P2-44, v4.11.0)
 *
 * Descriptors carry physical addresses.  Every kernel allocation comes from
 * the 1 GiB identity-mapped window (alloc_pages() refuses memory at/above
 * KERNEL_PHYS_MAX and the slab heap is built from those pages), so VA==PA
 * below KERNEL_PHYS_MAX.  Validate that invariant at every descriptor
 * address and fail closed instead of programming a bogus DMA address.
 * Returns 0 and sets *pa_out, or -EINVAL.
 * ================================================================ */
static int virtio_net_dma_phys(const void *va, uint64_t *pa_out) {
    uintptr_t p = (uintptr_t)va;
    if (p >= KERNEL_PHYS_MAX) return -EINVAL;
    if (pa_out) *pa_out = (uint64_t)p;
    return 0;
}

/*
 * FIXED (v4.11.0): P1-28 / P2-55 — acquire exclusive ownership of the TX
 * virtqueue with a short irqsave-guarded flag update instead of holding
 * tx_lock across the device poll.  The wait up to the device timeout now
 * runs with interrupts enabled, so a timer tick can preempt the sender and
 * no other CPU spins with IF=0 competing for the same lock.  Same-context
 * re-entry is refused rather than self-deadlocking (the old plain
 * spin_lock relied on MCS task-recursion to "pass", which would have put two
 * contexts into the same queue bookkeeping).
 */
#define VIRTIO_NET_GATE_TIMEOUT_MS (2U * VIRTIO_TIMEOUT_MS)

static int virtio_net_tx_acquire(struct virtio_net_dev *dev) {
    void *me = mcs_current_owner(mcs_lock_cpu_id());
    uint64_t start = virtio_rdtsc();

    for (;;) {
        uint64_t flags = spin_lock_irqsave_ex(&dev->tx_lock);
        if (!dev->tx_busy) {
            if (dev->dead) {
                spin_unlock_irqrestore_ex(&dev->tx_lock, flags);
                return -EIO;
            }
            dev->tx_busy  = 1;
            dev->tx_owner = me;
            spin_unlock_irqrestore_ex(&dev->tx_lock, flags);
            return 0;
        }
        int reentrant = (me != NULL && dev->tx_owner == me);
        int dead = dev->dead;
        spin_unlock_irqrestore_ex(&dev->tx_lock, flags);

        if (reentrant) {
            log_printf(LOG_LEVEL_ERR,
                       "virtio-net: recursive TX submission refused\n");
            return -EBUSY;
        }
        if (dead) return -EIO;
        if (virtio_deadline_expired(start, VIRTIO_NET_GATE_TIMEOUT_MS)) {
            log_printf(LOG_LEVEL_WARN,
                       "virtio-net: TX ownership wait timed out\n");
            return -ETIMEDOUT;
        }
        asm volatile ("pause" ::: "memory");
    }
}

static void virtio_net_tx_release(struct virtio_net_dev *dev) {
    uint64_t flags = spin_lock_irqsave_ex(&dev->tx_lock);
    dev->tx_busy  = 0;
    dev->tx_owner = NULL;
    spin_unlock_irqrestore_ex(&dev->tx_lock, flags);
}

/*
 * FIXED (v4.11.0): P3 — parse_caps() records the ISR capability but the
 * polling driver never acknowledged it.  Reading the virtio ISR status byte
 * clears the pending interrupt; without it a device that asserted its
 * level-triggered INTx line would hold it forever.  Called from the poll
 * loops.
 */
static void virtio_net_ack_isr(struct virtio_net_dev *dev) {
    if (!dev->isr_cfg) return;
    __sync_synchronize();
    (void)*(volatile uint8_t *)dev->isr_cfg;
    __sync_synchronize();
}

/* ================================================================
 * VirtIO PCI Transport Helpers
 * ================================================================ */

static uint8_t virtio_pci_read_device_status(struct virtio_net_dev *dev) {
    if (dev->is_legacy) {
        return inb((uint16_t)(dev->legacy_io_base + VIRTIO_LEGACY_STATUS));
    }
    return cfg_read8(dev, VIRTIO_PCI_COMMON_DEVICE_STATUS);
}

static void virtio_pci_write_device_status(struct virtio_net_dev *dev,
                                           uint8_t status) {
    if (dev->is_legacy) {
        outb((uint16_t)(dev->legacy_io_base + VIRTIO_LEGACY_STATUS), status);
        return;
    }
    cfg_write8(dev, VIRTIO_PCI_COMMON_DEVICE_STATUS, status);
}

static void virtio_pci_add_status(struct virtio_net_dev *dev, uint8_t bit) {
    uint8_t status = virtio_pci_read_device_status(dev);
    status |= bit;
    virtio_pci_write_device_status(dev, status);
}

static uint64_t virtio_pci_read_device_features(struct virtio_net_dev *dev) {
    uint64_t features = 0;
    if (dev->is_legacy) {
        features = inl((uint16_t)(dev->legacy_io_base + VIRTIO_LEGACY_DEV_FEATURES));
        return features;
    }
    cfg_write32(dev, VIRTIO_PCI_COMMON_DFSELECT, 0);
    features = cfg_read32(dev, VIRTIO_PCI_COMMON_DF);
    cfg_write32(dev, VIRTIO_PCI_COMMON_DFSELECT, 1);
    features |= ((uint64_t)cfg_read32(dev, VIRTIO_PCI_COMMON_DF)) << 32;
    return features;
}

static void virtio_pci_write_driver_features(struct virtio_net_dev *dev,
                                             uint64_t features) {
    if (dev->is_legacy) {
        outl((uint16_t)(dev->legacy_io_base + VIRTIO_LEGACY_GUEST_FEATURES),
             (uint32_t)features);
        return;
    }
    cfg_write32(dev, VIRTIO_PCI_COMMON_GUEST_FEATURE_SEL, 0);
    cfg_write32(dev, VIRTIO_PCI_COMMON_GUEST_FEATURE,
                (uint32_t)(features & 0xFFFFFFFF));
    cfg_write32(dev, VIRTIO_PCI_COMMON_GUEST_FEATURE_SEL, 1);
    cfg_write32(dev, VIRTIO_PCI_COMMON_GUEST_FEATURE,
                (uint32_t)(features >> 32));
}

/*
 * Set up one virtqueue.  Returns 0 on success, negative on error.
 * FIXED (v4.6.0): RPT-§11.2 — reports virtq_init() failure instead of
 * setting the queue ready on a half-initialized queue, and reads the
 * queue's notify offset from the common configuration.
 */
static int virtio_pci_setup_virtqueue(struct virtio_net_dev *dev,
                                      uint16_t queue_idx, struct virtq *vq) {
    uint32_t queue_size;

    if (dev->is_legacy) {
        outw((uint16_t)(dev->legacy_io_base + VIRTIO_LEGACY_QUEUE_SELECT),
             queue_idx);
        queue_size = inw((uint16_t)(dev->legacy_io_base + VIRTIO_LEGACY_QUEUE_NUM));
        /*
         * FIXED (v4.11.0): P1-33 — clamp the ring depth to the driver's own
         * array size AND write the chosen depth back to the device; leaving
         * a larger advertised size let the device write used-ring entries
         * past the end of the driver's arrays (heap corruption).  QueueNum
         * is read/write on the legacy transport.  A device that reports
         * 0/1 offers no usable queue: reject it.
         */
        if (queue_size < 2) {
            log_printf(LOG_LEVEL_WARN,
                       "virtio-net: legacy queue %u unavailable (size=%u)\n",
                       (unsigned)queue_idx, (unsigned)queue_size);
            return -EINVAL;
        }
        if (queue_size > VIRTIO_VQ_MAX_SIZE) {
            log_printf(LOG_LEVEL_WARN,
                       "virtio-net: legacy queue %u depth %u clamped to %u\n",
                       (unsigned)queue_idx, (unsigned)queue_size,
                       (unsigned)VIRTIO_VQ_MAX_SIZE);
            queue_size = VIRTIO_VQ_MAX_SIZE;
            outw((uint16_t)(dev->legacy_io_base + VIRTIO_LEGACY_QUEUE_NUM),
                 (uint16_t)queue_size);
        }

        if (virtq_init(vq, queue_size) != 0) return -ENOMEM;
        vq->queue_index = queue_idx;
        vq->notify_off  = queue_idx;

        outl((uint16_t)(dev->legacy_io_base + VIRTIO_LEGACY_QUEUE_PFN),
             (uint32_t)(vq->desc_phys >> 12));
        return 0;
    }

    cfg_write16(dev, VIRTIO_PCI_COMMON_QUEUE_SELECT, queue_idx);

    queue_size = cfg_read16(dev, VIRTIO_PCI_COMMON_QUEUE_SIZE);
    if (queue_size < 2) {
        log_printf(LOG_LEVEL_WARN, "virtio-net: queue %u unavailable (size=%u)\n",
                   (unsigned)queue_idx, (unsigned)queue_size);
        return -EINVAL;
    }
    /*
     * FIXED (v4.11.0): P1-33 — write the depth the driver actually
     * allocated back into QUEUE_SIZE (read/write per VirtIO 1.0
     * §4.1.4.3.2).  Leaving a larger advertised size let the device write
     * used-ring entries past the end of the driver's arrays.  Must happen
     * before QUEUE_ENABLE.
     */
    if (queue_size > VIRTIO_VQ_MAX_SIZE) {
        log_printf(LOG_LEVEL_WARN,
                   "virtio-net: queue %u depth %u clamped to %u\n",
                   (unsigned)queue_idx, (unsigned)queue_size,
                   (unsigned)VIRTIO_VQ_MAX_SIZE);
        queue_size = VIRTIO_VQ_MAX_SIZE;
        cfg_write16(dev, VIRTIO_PCI_COMMON_QUEUE_SIZE, (uint16_t)queue_size);
    }

    if (virtq_init(vq, queue_size) != 0) return -ENOMEM;
    vq->queue_index = queue_idx;
    vq->notify_off = cfg_read16(dev, VIRTIO_PCI_COMMON_QUEUE_NOTIFY_OFF);

    /* FIXED (v4.6.0): RPT-§11.2 — the virtio spec defines the queue address
     * registers as separate 32-bit LO/HI fields.  The old code issued one
     * unaligned 64-bit MMIO store; on real devices that can be split into
     * two accesses in the wrong order. */
    cfg_write32(dev, VIRTIO_PCI_COMMON_QUEUE_DESC, (uint32_t)vq->desc_phys);
    cfg_write32(dev, VIRTIO_PCI_COMMON_QUEUE_DESC + 4,
                (uint32_t)(vq->desc_phys >> 32));
    cfg_write32(dev, VIRTIO_PCI_COMMON_QUEUE_AVAIL, (uint32_t)vq->avail_phys);
    cfg_write32(dev, VIRTIO_PCI_COMMON_QUEUE_AVAIL + 4,
                (uint32_t)(vq->avail_phys >> 32));
    cfg_write32(dev, VIRTIO_PCI_COMMON_QUEUE_USED, (uint32_t)vq->used_phys);
    cfg_write32(dev, VIRTIO_PCI_COMMON_QUEUE_USED + 4,
                (uint32_t)(vq->used_phys >> 32));

    cfg_write16(dev, VIRTIO_PCI_COMMON_QUEUE_ENABLE, 1);
    {
        uint16_t en = cfg_read16(dev, VIRTIO_PCI_COMMON_QUEUE_ENABLE);
        log_printf(LOG_LEVEL_INFO,
                   "virtio-net: q%u size=%u en=%u desc=0x%llx avail=0x%llx used=0x%llx notify_off=%u mult=%u\n",
                   (unsigned)queue_idx, (unsigned)queue_size, (unsigned)en,
                   (unsigned long long)vq->desc_phys,
                   (unsigned long long)vq->avail_phys,
                   (unsigned long long)vq->used_phys,
                   (unsigned)vq->notify_off,
                   (unsigned)dev->notify_off_multiplier);
    }
    return 0;
}

static void virtio_pci_notify_queue(struct virtio_net_dev *dev,
                                    struct virtq *vq) {
    if (dev->is_legacy) {
        outw((uint16_t)(dev->legacy_io_base + VIRTIO_LEGACY_QUEUE_NOTIFY),
             vq->queue_index);
        return;
    }
    if (!dev->notify_cfg) return;
    /* FIXED (v4.6.0): RPT-§11.2 — address from QUEUE_NOTIFY_OFF, not the
     * queue index; the written value is the queue index. */
    uint32_t off = dev->notify_off_multiplier * (uint32_t)vq->notify_off;
    mmio_write16((volatile uint16_t *)((uintptr_t)dev->notify_cfg + off),
                 vq->queue_index);
}

/* ================================================================
 * VirtIO PCI Capability Parsing
 *
 * FIXED (v4.7.0): PCI MMIO BARs are NOT inside the 1 GiB identity map.
 * QEMU places the modern virtio BAR around 0xFE000000 (or in 64-bit
 * space), and the driver used to dereference the raw BAR value as a
 * pointer: the first register write took a kernel #PF at CR2=0xfe000014
 * and panicked the boot.  virtio_map_bar_window() (virtio.h) maps the
 * capability pages into a per-device window in the kernel high half; the
 * slot number keeps two virtio devices from sharing a window.
 * ================================================================ */
static int virtio_net_parse_caps(struct virtio_net_dev *dev, int slot) {
    uint8_t cap_ptr = pci_find_capability(dev->pci, PCI_CAP_ID_VENDOR);
    if (!cap_ptr) {
        log_printf(LOG_LEVEL_DEBUG, "virtio-net: no vendor capability found\n");
        return -1;
    }

    for (int guard = 0; cap_ptr && guard < 64; guard++) {
        uint8_t cap_vndr = pci_read_config8(dev->pci->bus, dev->pci->device,
                                            dev->pci->function, cap_ptr);
        uint8_t cap_next = pci_read_config8(dev->pci->bus, dev->pci->device,
                                            dev->pci->function, (uint8_t)(cap_ptr + 1));
        uint8_t cfg_type = pci_read_config8(dev->pci->bus, dev->pci->device,
                                            dev->pci->function, (uint8_t)(cap_ptr + 3));
        uint8_t bar_idx  = pci_read_config8(dev->pci->bus, dev->pci->device,
                                            dev->pci->function, (uint8_t)(cap_ptr + 4));
        uint32_t offset  = pci_read_config32(dev->pci->bus, dev->pci->device,
                                             dev->pci->function, (uint8_t)(cap_ptr + 8));
        uint32_t length  = pci_read_config32(dev->pci->bus, dev->pci->device,
                                             dev->pci->function, (uint8_t)(cap_ptr + 12));

        if (cap_vndr != VIRTIO_PCI_CAP_VENDOR_CFG) {
            cap_ptr = cap_next;
            continue;
        }

        /*
         * FIXED (v4.6.0): RPT-§11.2 — validate the BAR index and use the
         * full 64-bit BAR base.
         */
        if (bar_idx >= PCI_MAX_BARS) {
            log_printf(LOG_LEVEL_WARN,
                       "virtio-net: capability BAR index %u out of range\n",
                       (unsigned)bar_idx);
            cap_ptr = cap_next;
            continue;
        }
        uint64_t bar_val = dev->pci->bars[bar_idx];
        if (bar_val == 0 || (bar_val & PCI_BAR_IO)) {
            log_printf(LOG_LEVEL_WARN,
                       "virtio-net: capability BAR %u is not configured\n",
                       (unsigned)bar_idx);
            cap_ptr = cap_next;
            continue;
        }
        uint64_t bar_base = bar_val & ~0xFULL;
        void *mmio_base = virtio_map_bar_window(slot, bar_idx, bar_base, offset, length);
        if (!mmio_base) {
            cap_ptr = cap_next;
            continue;
        }

        switch (cfg_type) {
        case VIRTIO_PCI_CAP_COMMON_CFG:
            dev->common_cfg = (volatile uint32_t *)mmio_base;
            break;
        case VIRTIO_PCI_CAP_NOTIFY_CFG:
            dev->notify_cfg = (volatile uint32_t *)mmio_base;
            dev->notify_off_multiplier = pci_read_config32(dev->pci->bus,
                dev->pci->device, dev->pci->function, (uint8_t)(cap_ptr + 16));
            break;
        case VIRTIO_PCI_CAP_ISR_CFG:
            dev->isr_cfg = (volatile uint32_t *)mmio_base;
            break;
        case VIRTIO_PCI_CAP_DEVICE_CFG:
            dev->device_cfg = (volatile uint8_t *)mmio_base;
            break;
        default:
            break;
        }

        if (cap_next == cap_ptr) break;   /* corrupt chain */
        cap_ptr = cap_next;
    }

    if (!dev->common_cfg) {
        log_printf(LOG_LEVEL_DEBUG, "virtio-net: common_cfg not found\n");
        return -1;
    }

    return 0;
}

/* ================================================================
 * VirtIO Device Initialization Sequence
 * ================================================================ */

static int virtio_net_device_init(struct virtio_net_dev *dev) {
    /* FIXED (v4.7.0): pick the wire header size for this transport before
     * any ring is sized or any frame is framed (see the constants above). */
    dev->hdr_len = dev->is_legacy ? VIRTIO_NET_HDR_LEN_LEGACY
                                  : VIRTIO_NET_HDR_LEN_MODERN;

    /* Step 1: Reset */
    virtio_pci_write_device_status(dev, 0);
    (void)virtio_pci_read_device_status(dev);

    /* Step 2: Acknowledge */
    virtio_pci_add_status(dev, VIRTIO_STATUS_ACKNOWLEDGE);

    /* Step 3: Driver loaded */
    virtio_pci_add_status(dev, VIRTIO_STATUS_DRIVER);

    /* Step 4: Negotiate features */
    uint64_t device_features = virtio_pci_read_device_features(dev);
    uint64_t driver_features = 0;

    if (!dev->is_legacy) {
        driver_features |= VIRTIO_F_VERSION_1;
    }
    if (device_features & VIRTIO_NET_F_MAC) {
        driver_features |= VIRTIO_NET_F_MAC;
    }
    if (device_features & VIRTIO_NET_F_MTU) {
        driver_features |= VIRTIO_NET_F_MTU;
    }

    driver_features &= device_features;
    dev->features = driver_features;
    dev->have_mac = (driver_features & VIRTIO_NET_F_MAC) != 0;
    dev->have_mtu = (driver_features & VIRTIO_NET_F_MTU) != 0;

    virtio_pci_write_driver_features(dev, driver_features);

    /* Step 5: Features OK */
    virtio_pci_add_status(dev, VIRTIO_STATUS_FEATURES_OK);

    uint8_t status = virtio_pci_read_device_status(dev);
    if (!(status & VIRTIO_STATUS_FEATURES_OK)) {
        log_printf(LOG_LEVEL_WARN,
                   "virtio-net: device rejected features (status=0x%02x)\n",
                   status);
        return -1;
    }

    /* Step 6: Setup virtqueues; a queue that failed to initialize must
     * not be advertised as ready. */
    if (virtio_pci_setup_virtqueue(dev, VIRTIO_NET_RX_QUEUE, &dev->rx_vq) != 0) {
        log_printf(LOG_LEVEL_WARN, "virtio-net: RX queue setup failed\n");
        return -1;
    }
    dev->rx_ready = 1;

    if (virtio_pci_setup_virtqueue(dev, VIRTIO_NET_TX_QUEUE, &dev->tx_vq) != 0) {
        log_printf(LOG_LEVEL_WARN, "virtio-net: TX queue setup failed\n");
        virtq_free(&dev->rx_vq);
        dev->rx_ready = 0;
        return -1;
    }
    dev->tx_ready = 1;

    /* Step 7: DRIVER_OK */
    virtio_pci_add_status(dev, VIRTIO_STATUS_DRIVER_OK);

    /* Read configuration: MAC and MTU are only valid if negotiated. */
    memset(dev->netdev.mac, 0, sizeof(dev->netdev.mac));
    if (dev->have_mac && dev->device_cfg) {
        struct virtio_net_config *cfg = (struct virtio_net_config *)dev->device_cfg;
        memcpy(dev->netdev.mac, cfg->mac, 6);
    } else if (dev->is_legacy) {
        for (int i = 0; i < 6; i++) {
            dev->netdev.mac[i] = inb((uint16_t)(dev->legacy_io_base + VIRTIO_LEGACY_CONFIG + i));
        }
    } else if (!dev->have_mac) {
        /* Locally administered MAC when the device offers none. */
        dev->netdev.mac[0] = 0x52;
        dev->netdev.mac[1] = 0x54;
        dev->netdev.mac[2] = 0x00;
        dev->netdev.mac[3] = 0x12;
        dev->netdev.mac[4] = 0x34;
        dev->netdev.mac[5] = 0x56;
    }

    dev->netdev.mtu = 1500;
    if (dev->have_mtu && dev->device_cfg) {
        struct virtio_net_config *cfg = (struct virtio_net_config *)dev->device_cfg;
        uint16_t mtu = cfg->mtu;
        if (mtu >= 68 && mtu >= (dev->hdr_len + 60)) {
            dev->netdev.mtu = mtu;
        }
    }

    /* Allocate receive buffers.  Each RX descriptor is an independent
     * buffer submitted on its own (the driver does not negotiate
     * VIRTIO_NET_F_MRG_RXBUF). */
    for (uint32_t i = 0; i < dev->rx_vq.num && i < VIRTIO_VQ_MAX_SIZE; i++) {
        void *buf = kmalloc(dev->hdr_len + VIRTIO_NET_MAX_PACKET);
        if (!buf) break;

        /* FIXED (v4.11.0): P2-44 — descriptor addresses are physical. */
        uint64_t dma_pa;
        if (virtio_net_dma_phys(buf, &dma_pa) != 0) {
            log_printf(LOG_LEVEL_ERR,
                       "virtio-net: RX buffer outside the identity-mapped DMA window\n");
            kfree(buf);
            break;
        }

        int idx = virtq_add_descriptor(&dev->rx_vq,
                                       (uint64_t)(uintptr_t)buf,
                                       dev->hdr_len + VIRTIO_NET_MAX_PACKET,
                                       VIRTQ_DESC_F_WRITE);
        if (idx < 0) {
            kfree(buf);
            break;
        }
        dev->rx_buffers[idx] = buf;
        virtq_kick(&dev->rx_vq, (uint16_t)idx);
    }
    virtio_pci_notify_queue(dev, &dev->rx_vq);

    log_printf(LOG_LEVEL_INFO,
               "virtio-net: mac=%02x:%02x:%02x:%02x:%02x:%02x mtu=%d\n",
               dev->netdev.mac[0], dev->netdev.mac[1],
               dev->netdev.mac[2], dev->netdev.mac[3],
               dev->netdev.mac[4], dev->netdev.mac[5],
               dev->netdev.mtu);

    return 0;
}

/* ================================================================
 * Network Operations
 * ================================================================ */

static int virtio_net_send(struct net_device *netdev, const void *data,
                           int len) {
    struct virtio_net_dev *dev = (struct virtio_net_dev *)netdev->priv;
    if (!dev || !dev->tx_ready || dev->dead) return -EIO;
    if (!data || len <= 0 || len > VIRTIO_NET_MAX_PACKET) return -EINVAL;

    /* Allocate a copy of the packet, prefixed with the virtio-net
     * header the device expects on every TX descriptor. */
    size_t total = dev->hdr_len + (size_t)len;
    void *pkt_buf = kmalloc(total);
    if (!pkt_buf) return -ENOMEM;
    memset(pkt_buf, 0, dev->hdr_len);
    memcpy((uint8_t *)pkt_buf + dev->hdr_len, data, (size_t)len);

    /* FIXED (v4.11.0): P2-44 — the descriptor address is programmed as a
     * physical address; validate the identity-map invariant before use. */
    {
        uint64_t dma_pa;
        if (virtio_net_dma_phys(pkt_buf, &dma_pa) != 0) {
            log_printf(LOG_LEVEL_ERR,
                       "virtio-net: TX buffer outside the identity-mapped DMA window\n");
            kfree(pkt_buf);
            return -EIO;
        }
    }

    /*
     * FIXED (v4.6.0): RPT-§10.7 — serialize submit/poll, and wait for the
     * completion whose descriptor head is ours.  The old code accepted any
     * completion and freed its own (still device-owned) buffer if another
     * sender's request completed first.
     *
     * FIXED (v4.11.0): P1-28 / P2-55 — ownership is now a separately tracked
     * gate (short irqsave sections) and the device poll runs outside the
     * spinlock with interrupts enabled instead of holding tx_lock for up to
     * 5 s.
     */
    int ret = virtio_net_tx_acquire(dev);
    if (ret < 0) {
        kfree(pkt_buf);
        return ret;
    }

    int idx = virtq_add_descriptor(&dev->tx_vq,
                                   (uint64_t)(uintptr_t)pkt_buf,
                                   (uint32_t)total, 0);
    if (idx < 0) {
        virtio_net_tx_release(dev);
        kfree(pkt_buf);
        return -EIO;
    }

    virtq_kick(&dev->tx_vq, (uint16_t)idx);
    virtio_pci_notify_queue(dev, &dev->tx_vq);

    uint64_t start_tsc = virtio_rdtsc();
    uint64_t spins = 0;
    int completed = 0;
    for (;;) {
        uint32_t used_len = 0;
        int done = virtq_get_buf(&dev->tx_vq, &used_len);
        if (done >= 0) {
            if (done == idx) {
                completed = 1;
                break;
            }
            /* Stale completion from an older request: discard. */
            continue;
        }
        if (virtio_deadline_expired(start_tsc, VIRTIO_TIMEOUT_MS) ||
            ++spins > VIRTIO_SPIN_MAX_ITER) {
            break;
        }
        virtio_net_ack_isr(dev);
        asm volatile ("pause" ::: "memory");
    }

    if (!completed) {
        /*
         * FIXED (v4.6.0): RPT-§10.7 — the device still owns the descriptor
         * and buffer; leak them (freeing would be a UAF DMA) and stop
         * using the device.
         */
        dev->dead = 1;
        dev->tx_ready = 0;
        virtio_net_tx_release(dev);
        log_printf(LOG_LEVEL_ERR,
                   "virtio_net: tx timeout; device marked dead, buffer leaked\n");
        return -ETIMEDOUT;
    }

    virtio_net_tx_release(dev);
    kfree(pkt_buf);
    return 0;
}

static int virtio_net_recv(struct net_device *netdev, void *buf, int max_len) {
    struct virtio_net_dev *dev = (struct virtio_net_dev *)netdev->priv;
    if (!dev || !dev->rx_ready || dev->dead) return -EIO;
    if (!buf || max_len <= 0) return -EINVAL;

    spin_lock(&dev->rx_lock);

    uint32_t used_len = 0;
    int used_idx = virtq_get_buf(&dev->rx_vq, &used_len);
    if (used_idx < 0) {
        spin_unlock(&dev->rx_lock);
        virtio_net_ack_isr(dev);   /* FIXED (v4.11.0): P3 — clear pending ISR */
        return 0;  /* No data available */
    }

    void *rx_buf = dev->rx_buffers[used_idx];
    if (!rx_buf) {
        spin_unlock(&dev->rx_lock);
        log_printf(LOG_LEVEL_ERR,
                   "virtio_net: RX completion for unknown descriptor %d\n", used_idx);
        return -EIO;
    }
    dev->rx_buffers[used_idx] = NULL;

    /*
     * FIXED (v4.6.0): RPT-§11.2 — validate used_len before trusting it:
     * the device must have written at least the virtio-net header and no
     * more than the buffer we provided.  The old code subtracted the
     * header unconditionally and could read past the buffer (or copy a
     * bogus length) on a malformed completion.
     */
    if (used_len < dev->hdr_len ||
        used_len > dev->hdr_len + (uint32_t)VIRTIO_NET_MAX_PACKET) {
        log_printf(LOG_LEVEL_ERR,
                   "virtio_net: implausible RX length %u\n", (unsigned)used_len);
        used_len = dev->hdr_len;
    }

    const uint8_t *frame = (const uint8_t *)rx_buf + dev->hdr_len;
    int frame_len = (int)used_len - (int)dev->hdr_len;
    int copy_len = frame_len;
    if (copy_len > max_len) copy_len = max_len;
    if (copy_len > 0) {
        memcpy(buf, frame, (size_t)copy_len);
    }

    /* Re-submit the buffer for future receives, and re-point the mapping
     * at the new descriptor id. */
    int new_idx = virtq_add_descriptor(&dev->rx_vq,
                                       (uint64_t)(uintptr_t)rx_buf,
                                       dev->hdr_len + VIRTIO_NET_MAX_PACKET,
                                       VIRTQ_DESC_F_WRITE);
    if (new_idx >= 0) {
        dev->rx_buffers[new_idx] = rx_buf;
        virtq_kick(&dev->rx_vq, (uint16_t)new_idx);
        virtio_pci_notify_queue(dev, &dev->rx_vq);
    } else {
        /*
         * FIXED (v4.6.0): RPT-§11.2 — no free descriptor for the
         * re-submission: keep the buffer accounted for (it is freed when
         * the device is torn down) instead of silently forgetting it, and
         * let the queue drain on the next receive.
         */
        dev->rx_buffers[used_idx] = rx_buf;
        log_printf(LOG_LEVEL_WARN,
                   "virtio_net: RX re-submission failed (queue full)\n");
    }

    spin_unlock(&dev->rx_lock);
    return copy_len;
}

static int virtio_net_up(struct net_device *netdev) {
    struct virtio_net_dev *dev = (struct virtio_net_dev *)netdev->priv;
    if (!dev) return -EIO;
    dev->netdev.flags |= NETDEV_FLAG_UP;
    log_printf(LOG_LEVEL_INFO, "virtio-net: interface up\n");
    return 0;
}

static int virtio_net_down(struct net_device *netdev) {
    struct virtio_net_dev *dev = (struct virtio_net_dev *)netdev->priv;
    if (!dev) return -EIO;
    dev->netdev.flags &= ~NETDEV_FLAG_UP;
    log_printf(LOG_LEVEL_INFO, "virtio-net: interface down\n");
    return 0;
}

/* ================================================================
 * Device Probing
 * ================================================================ */

static int virtio_net_probe_device(struct pci_device *pci) {
    struct virtio_net_dev *dev =
        (struct virtio_net_dev *)kmalloc(sizeof(*dev));
    if (!dev) return -1;

    /* FIXED (v4.7.0): per-device MMIO slot (0-3) so a second NIC cannot
     * share the first one's BAR window. */
    /* FIXED (v4.7.2): linear slot allocation with a hard cap.  `& 3`
     * wrapped a fifth NIC onto slot 0, where map_page() silently rewrote the
     * first device's windows (two devices aliasing the same registers, and
     * the old BAR pages possibly reclaimed) — audit S-C5. */
    static int net_slot_next = 0;
    if (net_slot_next >= 4) {
        log_printf(LOG_LEVEL_WARN,
                   "virtio-net: more than 4 NICs; ignoring the rest\n");
        return -1;
    }
    int mmio_slot = net_slot_next++;

    memset(dev, 0, sizeof(*dev));
    spin_init(&dev->tx_lock);
    spin_init(&dev->rx_lock);
    dev->pci = pci;
    dev->is_legacy = 0;

    uint16_t dev_id = pci->device_id;
    int modern_capable = 0;

    /*
     * FIXED (v4.7.0): do not decide the transport from the device id alone.
     *
     * QEMU's default virtio-net-pci is a TRANSITIONAL device: device id
     * 0x1000 (legacy range) but with the full modern PCI capability set.
     * The v4.6.0 "legacy fallback" classified it as legacy from the id and
     * switched the whole driver to the QUEUE_PFN path, which QEMU 10 no
     * longer services the way the driver assumed: the very first DHCP
     * DISCOVER timed out, the device was marked dead, and DHCP/TCP/UDP
     * were all dead ("network works" was never true on that build).
     *
     * Policy: parse the modern capabilities first.  If a common config
     * capability exists, use the modern transport regardless of the id
     * (this is what the spec's "transitional" means).  Only a device with
     * no usable modern capability falls back to legacy I/O; a modern-only
     * device (id >= 0x1040) that fails capability parsing is an error
     * instead of a bogus legacy attempt.
     */
    if (dev_id >= 0x1040) {
        dev->is_legacy = 0;
        modern_capable = 1;   /* must succeed, no legacy fallback */
    } else if (dev_id >= 0x1000 && dev_id <= 0x103F) {
        dev->is_legacy = 0;   /* try modern first */
    } else {
        log_printf(LOG_LEVEL_WARN,
                   "virtio-net: unexpected device id 0x%04x, trying modern\n",
                   dev_id);
    }

    if (!dev->is_legacy) {
        if (virtio_net_parse_caps(dev, mmio_slot) == 0) {
            log_printf(LOG_LEVEL_INFO, "virtio-net: using modern (PCI capability) transport\n");
        } else if (modern_capable) {
            log_printf(LOG_LEVEL_ERR,
                       "virtio-net: modern-only device without usable capabilities\n");
            kfree(dev);
            return -1;
        } else {
            log_printf(LOG_LEVEL_WARN,
                       "virtio-net: no modern capabilities, using legacy I/O\n");
            dev->is_legacy = 1;
        }
    }

    if (dev->is_legacy) {
        uint64_t bar0 = pci->bars[0];
        if (!(bar0 & PCI_BAR_IO)) {
            log_printf(LOG_LEVEL_WARN, "virtio-net: legacy BAR0 is not an I/O BAR\n");
            kfree(dev);
            return -1;
        }
        dev->legacy_io_base = (uint16_t)(bar0 & PCI_BAR_IO_MASK);
        log_printf(LOG_LEVEL_INFO, "virtio-net: legacy BAR0 io=0x%x\n",
                   dev->legacy_io_base);
    }

    /* Enable bus mastering and memory space */
    uint16_t cmd = pci_read_config16(pci->bus, pci->device, pci->function,
                                     PCI_CONFIG_COMMAND);
    cmd |= PCI_CMD_BUS_MASTER | PCI_CMD_MEMORY_SPACE;
    pci_write_config16(pci->bus, pci->device, pci->function,
                       PCI_CONFIG_COMMAND, cmd);

    /* Transport selection and capability parsing already happened above. */

    if (virtio_net_device_init(dev) != 0) {
        log_printf(LOG_LEVEL_WARN, "virtio-net: device init failed\n");
        if (!dev->dead) {
            if (dev->tx_ready) virtq_free(&dev->tx_vq);
            if (dev->rx_ready) virtq_free(&dev->rx_vq);
        }
        kfree(dev);
        return -1;
    }

    /* Setup network device: unique interface name. */
    {
        static int eth_counter = 0;
        char name[16];
        name[0] = 'e'; name[1] = 't'; name[2] = 'h';
        int n = eth_counter++;
        int pos = 3;
        if (n == 0) {
            name[pos++] = '0';
        } else {
            char tmp[8];
            int tpos = 0;
            while (n > 0 && tpos < 7) {
                tmp[tpos++] = (char)('0' + (n % 10));
                n /= 10;
            }
            while (tpos > 0 && pos < (int)sizeof(name) - 1) {
                name[pos++] = tmp[--tpos];
            }
        }
        name[pos] = '\0';
        if ((size_t)pos < sizeof(dev->netdev.name)) {
            memcpy(dev->netdev.name, name, (size_t)pos + 1);
        } else {
            memcpy(dev->netdev.name, "eth0", 5);
        }
    }
    dev->netdev.send  = virtio_net_send;
    dev->netdev.recv  = virtio_net_recv;
    dev->netdev.up    = virtio_net_up;
    dev->netdev.down  = virtio_net_down;
    dev->netdev.priv  = dev;
    dev->netdev.next  = NULL;
    dev->netdev.flags = 0;

    netdev_register(&dev->netdev);

    dev->next = net_dev_list;
    net_dev_list = dev;

    log_printf(LOG_LEVEL_INFO, "virtio-net: device '%s' registered\n",
               dev->netdev.name);
    return 0;
}

/* ================================================================
 * Driver Entry Point
 * ================================================================ */

static void virtio_net_probe(void) {
    struct pci_device *pci = pci_get_device_list();

    while (pci) {
        if (pci->vendor_id == VIRTIO_PCI_VENDOR_ID) {
            uint16_t dev_id = pci->device_id;
            if (dev_id == VIRTIO_PCI_DEVICE_NET_MODERN ||
                dev_id == VIRTIO_PCI_DEVICE_NET_LEGACY) {
                virtio_net_probe_device(pci);
            }
        }
        pci = pci->next;
    }
}

void virtio_net_init(void) {
    log_printf(LOG_LEVEL_INFO, "virtio-net: probing for devices...\n");
    virtio_net_probe();
}
