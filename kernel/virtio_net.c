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
#include "mem.h"
#include <stdint.h>

/* ================================================================
 * VirtIO PCI Vendor/Device IDs for Network
 * ================================================================ */
#define VIRTIO_PCI_VENDOR_ID       0x1AF4
#define VIRTIO_PCI_DEVICE_NET_MODERN 0x1041
#define VIRTIO_PCI_DEVICE_NET_LEGACY 0x1000

#define VIRTIO_NET_RX_QUEUE        0
#define VIRTIO_NET_TX_QUEUE        1
#define VIRTIO_NET_MAX_PACKET      1514
/* virtio-net header is 10 bytes without VIRTIO_NET_F_MRG_RXBUF
 * (which this driver does not negotiate).  struct virtio_net_hdr in
 * virtio.h has a trailing num_buffers field for mergeable RX, so its
 * sizeof is 12; the wire format here is 10. */
#define VIRTIO_NET_HDR_LEN         10

/* VirtIO PCI capability vendor-specific CFG type */
#define VIRTIO_PCI_CAP_VENDOR_CFG  0x09

/* ================================================================
 * VirtIO PCI Capability Structure (in PCI config space)
 * ================================================================ */
struct virtio_pci_cap {
    uint8_t  cap_vndr;
    uint8_t  cap_next;
    uint8_t  cap_len;
    uint8_t  cfg_type;
    uint8_t  bar;
    uint8_t  id;
    uint8_t  padding[2];
    uint32_t offset;
    uint32_t length;
};

/* ================================================================
 * VirtIO Network Device Private Data
 * ================================================================ */
struct virtio_net_dev {
    struct pci_device *pci;
    struct net_device netdev;

    int is_legacy;

    /* Legacy (0.9.5 transitional) BAR0 is an I/O port range.  Its
     * device_features/guest_features/status/queue_* live at I/O
     * offsets 0x00/0x04/0x12/0x0C..0x10, accessed via in/out. */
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

    /* Receive buffers */
    void *rx_buffers[VIRTIO_VQ_MAX_SIZE];
    int   rx_buffer_count;

    struct virtio_net_dev *next;
};

static struct virtio_net_dev *net_dev_list = NULL;

/* ================================================================
 * MMIO Access Helpers
 * ================================================================ */

/*
 * FIXED (v4.2.0): Added memory barriers (mb()) to MMIO accessors.
 * VirtIO MMIO registers must be accessed in program order; without
 * barriers, the compiler or CPU could reorder reads/writes, causing
 * device state inconsistency (e.g., writing QUEUE_SELECT before
 * reading QUEUE_SIZE could be reordered by the compiler).
 * (Top 10 #8)
 */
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

static inline uint64_t mmio_read64(volatile uint64_t *addr) {
    uint64_t v = *addr;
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

/* ================================================================
 * VirtIO PCI Transport Helpers
 * ================================================================ */

static uint8_t virtio_pci_read_device_status(struct virtio_net_dev *dev) {
    if (dev->is_legacy) {
        /* Legacy status is an I/O port at BAR0 + 0x12. */
        return inb((uint16_t)(dev->legacy_io_base + 0x12));
    }
    return mmio_read8(&((volatile uint8_t *)dev->common_cfg)
                       [VIRTIO_PCI_COMMON_DEVICE_STATUS]);
}

static void virtio_pci_write_device_status(struct virtio_net_dev *dev,
                                           uint8_t status) {
    if (dev->is_legacy) {
        outb((uint16_t)(dev->legacy_io_base + 0x12), status);
        return;
    }
    mmio_write8(&((volatile uint8_t *)dev->common_cfg)
                [VIRTIO_PCI_COMMON_DEVICE_STATUS], status);
}

static void virtio_pci_add_status(struct virtio_net_dev *dev, uint8_t bit) {
    uint8_t status = virtio_pci_read_device_status(dev);
    status |= bit;
    virtio_pci_write_device_status(dev, status);
}

static uint64_t virtio_pci_read_device_features(struct virtio_net_dev *dev) {
    uint64_t features = 0;
    if (dev->is_legacy) {
        /* Legacy device_features is an I/O port at BAR0 + 0x00. */
        features = inl((uint16_t)(dev->legacy_io_base + 0x00));
        return features;
    }
    mmio_write32(&dev->common_cfg[VIRTIO_PCI_COMMON_DFSELECT / 4], 0);
    features = mmio_read32(&dev->common_cfg[VIRTIO_PCI_COMMON_DF / 4]);
    mmio_write32(&dev->common_cfg[VIRTIO_PCI_COMMON_DFSELECT / 4], 1);
    features |= ((uint64_t)mmio_read32(&dev->common_cfg[VIRTIO_PCI_COMMON_DF / 4])) << 32;
    return features;
}

static void virtio_pci_write_driver_features(struct virtio_net_dev *dev,
                                             uint64_t features) {
    if (dev->is_legacy) {
        /* Legacy guest_features is an I/O port at BAR0 + 0x04. */
        outl((uint16_t)(dev->legacy_io_base + 0x04), (uint32_t)features);
        return;
    }
    mmio_write32(&dev->common_cfg[VIRTIO_PCI_COMMON_GUEST_FEATURE_SEL / 4], 0);
    mmio_write32(&dev->common_cfg[VIRTIO_PCI_COMMON_GUEST_FEATURE / 4],
                 (uint32_t)(features & 0xFFFFFFFF));
    mmio_write32(&dev->common_cfg[VIRTIO_PCI_COMMON_GUEST_FEATURE_SEL / 4], 1);
    mmio_write32(&dev->common_cfg[VIRTIO_PCI_COMMON_GUEST_FEATURE / 4],
                 (uint32_t)(features >> 32));
}

static void virtio_pci_setup_virtqueue(struct virtio_net_dev *dev,
                                       uint16_t queue_idx, struct virtq *vq) {
    if (dev->is_legacy) {
        /* Legacy (0.9.5) virtqueue: queue_select + queue_size +
         * queue_address at BAR0 + 0x0E / 0x0C / 0x08.  Crucially, the
         * legacy transport only takes a single descriptor-table address
         * and derives the available/used rings from it, so the three
         * regions must be CONTIGUOUS.  virtq_init() kmalloc's them
         * separately (fine for modern MMIO, wrong for legacy), so build
         * one contiguous block here. */
        outw((uint16_t)(dev->legacy_io_base + 0x0E), queue_idx);
        uint16_t queue_size = inw((uint16_t)(dev->legacy_io_base + 0x0C));
        if (queue_size > VIRTIO_VQ_MAX_SIZE) queue_size = VIRTIO_VQ_MAX_SIZE;
        if (queue_size == 0) queue_size = VIRTIO_VQ_MAX_SIZE;

        size_t desc_size  = sizeof(struct virtq_desc) * queue_size;   /* 16*q */
        size_t avail_size = 6 + 2 * (size_t)queue_size;   /* flags+idx+ring[q]+used_event */
        size_t used_size  = 6 + 8 * (size_t)queue_size;   /* flags+idx+ring[q]+avail_event */
        size_t avail_off  = desc_size;                                /* already 2-aligned */
        /* Legacy requires the used ring to be 4096-byte aligned. */
        size_t used_off   = (avail_off + avail_size + 4095) & ~4095ULL;
        size_t total      = used_off + used_size;

        uint8_t *base = kmalloc(total);
        if (!base) return;
        memset(base, 0, total);

        vq->num = queue_size;
        vq->free_head = 0;
        vq->last_used_idx = 0;
        vq->queue_index = queue_idx;
        vq->desc  = (struct virtq_desc *)base;
        vq->avail = (struct virtq_avail *)(base + avail_off);
        vq->used  = (struct virtq_used *)(base + used_off);
        vq->desc_phys  = (uint64_t)(uintptr_t)base;
        vq->avail_phys = vq->desc_phys + avail_off;
        vq->used_phys  = vq->desc_phys + used_off;

        for (uint32_t i = 0; i + 1 < queue_size; i++)
            vq->desc[i].next = (uint16_t)(i + 1);
        vq->desc[queue_size - 1].next = 0;

        /* queue_address is the descriptor-table physical address >> 12. */
        outl((uint16_t)(dev->legacy_io_base + 0x08),
             (uint32_t)(vq->desc_phys >> 12));
        return;
    }

    mmio_write16((volatile uint16_t *)&dev->common_cfg[VIRTIO_PCI_COMMON_QUEUE_SELECT / 4],
                 queue_idx);

    uint16_t queue_size = mmio_read16((volatile uint16_t *)&dev->common_cfg[VIRTIO_PCI_COMMON_QUEUE_SIZE / 4]);
    if (queue_size > VIRTIO_VQ_MAX_SIZE) queue_size = VIRTIO_VQ_MAX_SIZE;

    virtq_init(vq, queue_size);
    vq->queue_index = queue_idx;

    mmio_write64((volatile uint64_t *)&dev->common_cfg[VIRTIO_PCI_COMMON_QUEUE_DESC / 4],
                 vq->desc_phys);
    mmio_write64((volatile uint64_t *)&dev->common_cfg[VIRTIO_PCI_COMMON_QUEUE_AVAIL / 4],
                 vq->avail_phys);
    mmio_write64((volatile uint64_t *)&dev->common_cfg[VIRTIO_PCI_COMMON_QUEUE_USED / 4],
                 vq->used_phys);

    mmio_write16((volatile uint16_t *)&dev->common_cfg[VIRTIO_PCI_COMMON_QUEUE_ENABLE / 4], 1);
}

static void virtio_pci_notify_queue(struct virtio_net_dev *dev,
                                    uint16_t queue_idx) {
    if (dev->is_legacy) {
        /* FIXED (v4.5.1): P2-VIRTIO-NOTIFY — queue_notify is a 16-bit
         * register (outw); outb wrote only the low byte. */
        outw((uint16_t)(dev->pci->bars[0] & PCI_BAR_IO_MASK) + 0x10, queue_idx);
        return;
    }
    uint32_t off = dev->notify_off_multiplier * queue_idx;
    mmio_write16((volatile uint16_t *)((uintptr_t)dev->notify_cfg + off), queue_idx);
}

/* ================================================================
 * VirtIO PCI Capability Parsing
 * ================================================================ */

static int virtio_net_parse_caps(struct virtio_net_dev *dev) {
    uint8_t cap_ptr = pci_find_capability(dev->pci, PCI_CAP_ID_VENDOR);
    if (!cap_ptr) {
        log_printf(LOG_LEVEL_DEBUG, "virtio-net: no vendor capability found\n");
        return -1;
    }

    while (cap_ptr) {
        uint8_t cap_vndr = pci_read_config8(dev->pci->bus, dev->pci->device,
                                            dev->pci->function, cap_ptr);
        uint8_t cap_next = pci_read_config8(dev->pci->bus, dev->pci->device,
                                            dev->pci->function, cap_ptr + 1);
        uint8_t cfg_type = pci_read_config8(dev->pci->bus, dev->pci->device,
                                            dev->pci->function, cap_ptr + 3);
        uint8_t bar_idx  = pci_read_config8(dev->pci->bus, dev->pci->device,
                                            dev->pci->function, cap_ptr + 4);
        uint32_t offset  = pci_read_config32(dev->pci->bus, dev->pci->device,
                                             dev->pci->function, cap_ptr + 8);

        if (cap_vndr != VIRTIO_PCI_CAP_VENDOR_CFG) {
            cap_ptr = cap_next;
            continue;
        }

        uint32_t bar_base = dev->pci->bars[bar_idx] & PCI_BAR_MEM_MASK;
        uintptr_t mmio_base = (uintptr_t)bar_base + offset;

        switch (cfg_type) {
        case VIRTIO_PCI_CAP_COMMON_CFG:
            dev->common_cfg = (volatile uint32_t *)mmio_base;
            break;
        case VIRTIO_PCI_CAP_NOTIFY_CFG:
            dev->notify_cfg = (volatile uint32_t *)mmio_base;
            dev->notify_off_multiplier = pci_read_config32(dev->pci->bus,
                dev->pci->device, dev->pci->function, cap_ptr + 16);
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

    driver_features &= device_features;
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

    /* Step 6: Setup virtqueues */
    virtio_pci_setup_virtqueue(dev, VIRTIO_NET_RX_QUEUE, &dev->rx_vq);
    dev->rx_ready = 1;

    virtio_pci_setup_virtqueue(dev, VIRTIO_NET_TX_QUEUE, &dev->tx_vq);
    dev->tx_ready = 1;

    /* Step 7: DRIVER_OK */
    virtio_pci_add_status(dev, VIRTIO_STATUS_DRIVER_OK);

    /* Read MAC address from device config */
    if (dev->is_legacy) {
        /* Legacy device config (MAC) is at I/O BAR0 + 0x14, byte-wise. */
        for (int i = 0; i < 6; i++) {
            dev->netdev.mac[i] = inb((uint16_t)(dev->legacy_io_base + 0x14 + i));
        }
        dev->netdev.mtu = 1500;
    } else if (dev->device_cfg) {
        struct virtio_net_config *cfg = (struct virtio_net_config *)dev->device_cfg;
        if (sizeof(*cfg) >= 6) {
            memcpy(dev->netdev.mac, cfg->mac, 6);
        }
        dev->netdev.mtu = cfg->mtu;
        if (dev->netdev.mtu == 0) dev->netdev.mtu = 1500;
    } else {
        dev->netdev.mtu = 1500;
    }

    /* Allocate receive buffers and chain them into a single descriptor chain.
     * Bug #6: The device can only see the head descriptor of a chain.
     * We chain all RX descriptors together using vq->desc[idx].next links
     * so the device can use all buffers for receiving packets. */
    dev->rx_buffer_count = 0;
    int first_rx_idx = -1;
    int prev_idx = -1;
    for (uint32_t i = 0; i < dev->rx_vq.num && i < VIRTIO_VQ_MAX_SIZE; i++) {
        void *buf = kmalloc(VIRTIO_NET_HDR_LEN + VIRTIO_NET_MAX_PACKET);
        if (!buf) break;
        dev->rx_buffers[i] = buf;

        /* Add descriptor with write-only flag (device writes to it).
         * The device prepends a virtio_net_hdr to every RX frame. */
        int idx = virtq_add_descriptor(&dev->rx_vq,
                                       (uint64_t)(uintptr_t)buf,
                                       VIRTIO_NET_HDR_LEN + VIRTIO_NET_MAX_PACKET,
                                       VIRTQ_DESC_F_WRITE);
        if (idx < 0) {
            kfree(buf);
            break;
        }
        if (first_rx_idx < 0) first_rx_idx = idx;
        if (prev_idx >= 0) {
            /* Chain previous descriptor to this one */
            dev->rx_vq.desc[prev_idx].flags |= VIRTQ_DESC_F_NEXT;
            dev->rx_vq.desc[prev_idx].next = (uint16_t)idx;
        }
        prev_idx = idx;
        dev->rx_buffer_count++;
    }

    /* Submit the descriptor chain */
    if (dev->rx_buffer_count > 0) {
        virtq_kick(&dev->rx_vq, (uint16_t)first_rx_idx);
        virtio_pci_notify_queue(dev, VIRTIO_NET_RX_QUEUE);
    }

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
    if (!dev || !dev->tx_ready) return -1;
    if (len <= 0 || len > VIRTIO_NET_MAX_PACKET) return -1;

    /* Allocate a copy of the packet, prefixed with the virtio-net
     * header the device expects on every TX descriptor. */
    size_t total = VIRTIO_NET_HDR_LEN + (size_t)len;
    void *pkt_buf = kmalloc(total);
    if (!pkt_buf) return -1;
    memset(pkt_buf, 0, VIRTIO_NET_HDR_LEN);
    memcpy((uint8_t *)pkt_buf + VIRTIO_NET_HDR_LEN, data, (size_t)len);

    /* Build descriptor: device reads from this buffer */
    int idx = virtq_add_descriptor(&dev->tx_vq,
                                   (uint64_t)(uintptr_t)pkt_buf,
                                   (uint32_t)total, 0);
    if (idx < 0) {
        kfree(pkt_buf);
        return -1;
    }

    /* Submit */
    virtq_kick(&dev->tx_vq, (uint16_t)idx);
    virtio_pci_notify_queue(dev, VIRTIO_NET_TX_QUEUE);

    /* Wait for completion */
    int timeout = 100000;
    int result = -1;
    while (timeout > 0) {
        uint32_t used_len;
        int used_idx = virtq_get_buf(&dev->tx_vq, &used_len);
        if (used_idx >= 0) {
            result = 0;
            break;
        }
        timeout--;
        asm volatile ("pause" ::: "memory");
    }

    /*
     * FIXED (v4.1.8): Only free pkt_buf when the device has completed
     * the descriptor. On timeout, the device may still hold a reference
     * to the buffer via the VirtIO descriptor. Freeing it prematurely
     * would cause a use-after-free if the device later DMA's to it.
     * Instead, we leak the buffer on timeout and log a warning.
     * (C-2: timeout kfree while device still holds descriptor)
     */
    if (result == 0) {
        kfree(pkt_buf);
    } else {
        /* Timeout: buffer is still held by device, cannot free safely.
         * This is a permanent leak of one packet buffer per timeout. */
        log_printf(LOG_LEVEL_WARN, "virtio_net: tx timeout, buffer leaked (%d bytes)\n", len);
    }
    return result;
}

static int virtio_net_recv(struct net_device *netdev, void *buf, int max_len) {
    struct virtio_net_dev *dev = (struct virtio_net_dev *)netdev->priv;
    if (!dev || !dev->rx_ready) return -1;

    /* Check if any buffer is available */
    uint32_t used_len;
    int used_idx = virtq_get_buf(&dev->rx_vq, &used_len);
    if (used_idx < 0) return 0;  /* No data available */

    /* Find the buffer */
    void *rx_buf = dev->rx_buffers[used_idx];
    if (!rx_buf) return -1;

    /* Skip the virtio-net header the device prepends to every frame. */
    const uint8_t *frame = (const uint8_t *)rx_buf + VIRTIO_NET_HDR_LEN;
    int frame_len = (int)used_len - (int)VIRTIO_NET_HDR_LEN;
    if (frame_len < 0) frame_len = 0;

    int copy_len = frame_len;
    if (copy_len > max_len) copy_len = max_len;
    if (copy_len > 0) {
        memcpy(buf, frame, (size_t)copy_len);
    }

    /* Re-submit the buffer for future receives */
    int new_idx = virtq_add_descriptor(&dev->rx_vq,
                                       (uint64_t)(uintptr_t)rx_buf,
                                       VIRTIO_NET_HDR_LEN + VIRTIO_NET_MAX_PACKET,
                                       VIRTQ_DESC_F_WRITE);
    if (new_idx >= 0) {
        virtq_kick(&dev->rx_vq, (uint16_t)new_idx);
        virtio_pci_notify_queue(dev, VIRTIO_NET_RX_QUEUE);
    }

    return copy_len;
}

static int virtio_net_up(struct net_device *netdev) {
    struct virtio_net_dev *dev = (struct virtio_net_dev *)netdev->priv;
    if (!dev) return -1;
    dev->netdev.flags |= NETDEV_FLAG_UP;
    log_printf(LOG_LEVEL_INFO, "virtio-net: interface up\n");
    return 0;
}

static int virtio_net_down(struct net_device *netdev) {
    struct virtio_net_dev *dev = (struct virtio_net_dev *)netdev->priv;
    if (!dev) return -1;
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

    memset(dev, 0, sizeof(*dev));
    dev->pci = pci;
    dev->is_legacy = 0;

    uint16_t dev_id = pci->device_id;
    if (dev_id >= 0x1000 && dev_id <= 0x103F) {
        dev->is_legacy = 1;
        log_printf(LOG_LEVEL_INFO, "virtio-net: legacy device detected\n");
    }

    /* FIXED (v4.5.1): P2-VIRTIO-LEGACY — legacy (0.9.5 transitional)
     * devices expose their whole interface in BAR0 MMIO.  Map it so the
     * status/feature/queue helpers can reach it (they previously read
     * PCI config space, which returned garbage). */
    if (dev->is_legacy) {
        dev->legacy_io_base = (uint16_t)(pci->bars[0] & PCI_BAR_IO_MASK);
        log_printf(LOG_LEVEL_INFO, "virtio-net: legacy BAR0 io=0x%x\n",
                   dev->legacy_io_base);
    }

    /* Enable bus mastering and memory space */
    uint16_t cmd = pci_read_config16(pci->bus, pci->device, pci->function,
                                     PCI_CONFIG_COMMAND);
    cmd |= PCI_CMD_BUS_MASTER | PCI_CMD_MEMORY_SPACE;
    pci_write_config16(pci->bus, pci->device, pci->function,
                       PCI_CONFIG_COMMAND, cmd);

    if (!dev->is_legacy) {
        if (virtio_net_parse_caps(dev) != 0) {
            log_printf(LOG_LEVEL_DEBUG,
                       "virtio-net: failed to parse PCI caps, trying legacy\n");
            dev->is_legacy = 1;
        }
    }

    if (virtio_net_device_init(dev) != 0) {
        log_printf(LOG_LEVEL_WARN, "virtio-net: device init failed\n");
        kfree(dev);
        return -1;
    }

    /* Setup network device */
    {
        /*
         * FIXED (v4.1.8): Use a counter to generate unique interface
         * names (eth0, eth1, ...).  Previously hardcoded "eth0" for
         * all devices, causing name collisions.  (L-15)
         */
        static int eth_counter = 0;
        char name[16];
        /* Simple name generation without snprintf dependency */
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
            while (tpos > 0) name[pos++] = tmp[--tpos];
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