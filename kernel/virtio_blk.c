/*
 * virtio_blk.c - VirtIO Block Device Driver (PCI transport)
 *
 * Implements a VirtIO 1.0 block device driver using the modern PCI transport.
 * Handles device initialization, virtqueue management, and block I/O.
 */
#include "virtio.h"
#include "pci.h"
#include "block_dev.h"
#include "include/portio.h"
#include "include/log.h"
#include "include/string.h"
#include "include/errno.h"
#include "mem.h"
#include <stdint.h>

/* ================================================================
 * VirtIO PCI Vendor/Device IDs
 * ================================================================ */
#define VIRTIO_PCI_VENDOR_ID  0x1AF4

/* Transitional device range: 0x1000 - 0x103F */
#define VIRTIO_PCI_DEVICE_BLK_MODERN   0x1042
#define VIRTIO_PCI_DEVICE_BLK_LEGACY   0x1001

/* VirtIO PCI capability vendor-specific CFG type */
#define VIRTIO_PCI_CAP_VENDOR_CFG      0x09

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
 * VirtIO Block Device Private Data
 * ================================================================ */
struct virtio_blk_dev {
    struct pci_device *pci;
    struct block_device bdev;

    /* Transport type */
    int is_legacy;

    /* Legacy (0.9.5 transitional) BAR0 I/O port base. */
    uint16_t legacy_io_base;

    /* MMIO base addresses for modern transport */
    volatile uint32_t *common_cfg;
    volatile uint32_t *notify_cfg;
    volatile uint32_t *isr_cfg;
    volatile uint8_t  *device_cfg;

    /* Notify offset multiplier */
    uint32_t notify_off_multiplier;

    /* Virtqueue */
    struct virtq vq;
    int vq_ready;

    /* FIXED (v4.6.0): RPT-§10.7 — set when an I/O timed out and the
     * device may still be DMAing from descriptors/buffers it was given.
     * Once dead the driver refuses all further requests and never frees
     * the outstanding buffers (they are intentionally leaked). */
    int dead;

    /* Serializes request submission + completion reaping. */
    spinlock_t io_lock;

    /*
     * FIXED (v4.11.0): P1-28 — the lock above used to be held across the
     * whole device poll (up to 5 s), so an unresponsive device froze the
     * submitting CPU (with interrupts disabled inside a caller's irqsave
     * section) and starved everything queued behind io_lock.  io_lock now
     * only protects the ownership flag below; the submit/poll runs with
     * interrupts in their normal state.
     */
    volatile int io_busy;   /* 1 = one caller owns the virtqueue */
    void        *io_owner;  /* execution context that owns it */

    /* Device configuration */
    uint64_t capacity;      /* in 512-byte sectors, per the VirtIO spec */
    uint32_t blk_size;      /* logical block size advertised to the OS */
    int read_only;

    /* Discovery */
    struct virtio_blk_dev *next;
};

static struct virtio_blk_dev *blk_dev_list = NULL;

/*
 * FIXED (v4.5.2): R-02 — real init outcome for the boot log.
 *   0 = absent (no matching PCI device), 1 = ready, -1 = failed.
 */
static int g_virtio_blk_status = 0;
static int g_virtio_blk_seen = 0;     /* matching PCI devices seen */
static int g_virtio_blk_ready = 0;    /* devices that finished init */

int virtio_blk_get_status(void) { return g_virtio_blk_status; }

/* ================================================================
 * MMIO Access Helpers
 * ================================================================ */

static inline uint8_t mmio_read8(volatile uint8_t *addr) {
    return *addr;
}

static inline uint16_t mmio_read16(volatile uint16_t *addr) {
    return *addr;
}

static inline uint32_t mmio_read32(volatile uint32_t *addr) {
    return *addr;
}

static inline uint64_t mmio_read64(volatile uint64_t *addr) {
    return *addr;
}

static inline void mmio_write8(volatile uint8_t *addr, uint8_t val) {
    *addr = val;
}

static inline void mmio_write16(volatile uint16_t *addr, uint16_t val) {
    *addr = val;
}

static inline void mmio_write32(volatile uint32_t *addr, uint32_t val) {
    *addr = val;
}

static inline void mmio_write64(volatile uint64_t *addr, uint64_t val) {
    *addr = val;
}

/* ================================================================
 * Virtqueue Management
 * ================================================================ */

/*
 * FIXED (v4.11.0): P2-44 — DMA address discipline.
 *
 * Virtio descriptors carry physical addresses.  This kernel's allocators
 * only hand out memory from the 1 GiB identity-mapped window
 * (alloc_pages() refuses anything at/above KERNEL_PHYS_MAX and the slab heap
 * is built from those pages), so a virtual address below KERNEL_PHYS_MAX is
 * also its DMA address.  The driver used to cast pointers unconditionally;
 * validate the invariant at every address that reaches the device and fail
 * closed instead of DMAing to a bogus physical address.
 * Returns 0 and sets *pa_out, or -EINVAL.
 */
static int virtio_blk_dma_phys(const void *va, uint64_t *pa_out) {
    uintptr_t p = (uintptr_t)va;
    if (p >= KERNEL_PHYS_MAX) return -EINVAL;
    if (pa_out) *pa_out = (uint64_t)p;
    return 0;
}

/*
 * FIXED (v4.11.0): P1-28 — acquire exclusive ownership of the request
 * virtqueue without holding a spinlock across the device wait.  io_lock is
 * taken with IRQs disabled only for the flag update (a few instructions);
 * the caller then submits and polls with interrupts enabled, so a timer tick
 * can preempt the waiter and no other CPU spins with IF=0 on io_lock.
 * Waits are wall-clock bounded (2x the device timeout) and a re-entrant
 * submission from the same execution context is refused instead of
 * self-deadlocking.
 */
#define VIRTIO_BLK_GATE_TIMEOUT_MS (2U * VIRTIO_TIMEOUT_MS)

static int virtio_blk_io_acquire(struct virtio_blk_dev *dev) {
    void *me = mcs_current_owner(mcs_lock_cpu_id());
    uint64_t start = virtio_rdtsc();

    for (;;) {
        uint64_t flags = spin_lock_irqsave_ex(&dev->io_lock);
        if (!dev->io_busy) {
            if (dev->dead) {
                spin_unlock_irqrestore_ex(&dev->io_lock, flags);
                return -EIO;
            }
            dev->io_busy  = 1;
            dev->io_owner = me;
            spin_unlock_irqrestore_ex(&dev->io_lock, flags);
            return 0;
        }
        int reentrant = (me != NULL && dev->io_owner == me);
        int dead = dev->dead;
        spin_unlock_irqrestore_ex(&dev->io_lock, flags);

        if (reentrant) {
            log_printf(LOG_LEVEL_ERR,
                       "virtio-blk: recursive I/O submission refused, device error\n");
            return -EBUSY;
        }
        if (dead) return -EIO;
        if (virtio_deadline_expired(start, VIRTIO_BLK_GATE_TIMEOUT_MS)) {
            log_printf(LOG_LEVEL_WARN,
                       "virtio-blk: I/O ownership wait timed out\n");
            return -ETIMEDOUT;
        }
        asm volatile ("pause" ::: "memory");
    }
}

static void virtio_blk_io_release(struct virtio_blk_dev *dev) {
    uint64_t flags = spin_lock_irqsave_ex(&dev->io_lock);
    dev->io_busy  = 0;
    dev->io_owner = NULL;
    spin_unlock_irqrestore_ex(&dev->io_lock, flags);
}

/*
 * FIXED (v4.11.0): P3 — parse_caps() records the ISR capability but the
 * polling driver never acknowledged it.  The virtio ISR status byte is
 * cleared by reading it; a device that raised its (level-triggered) INTx
 * line would otherwise hold it asserted forever if that line is ever routed.
 * The poll loops read (and thereby acknowledge) it while waiting.
 */
static void virtio_blk_ack_isr(struct virtio_blk_dev *dev) {
    if (!dev->isr_cfg) return;
    __sync_synchronize();
    (void)*(volatile uint8_t *)dev->isr_cfg;
    __sync_synchronize();
}

/*
 * FIXED (v4.6.0): RPT-§10.7 — the virtqueue rings are one contiguous,
 * page-aligned allocation instead of three independent kmalloc() blocks:
 *   - the legacy transport derives avail/used from the single descriptor
 *     address and requires a 4096-byte aligned used ring;
 *   - the modern transport requires 16-byte aligned descriptors, 2-byte
 *     aligned avail and 4-byte aligned used rings.
 * alloc_pages() gives physically contiguous (identity-mapped) memory, so
 * the addresses handed to the device are valid DMA addresses.
 * Returns 0, -EINVAL (bad size) or -ENOMEM.
 */
int virtq_init(struct virtq *vq, uint32_t queue_size) {
    if (!vq) return -EINVAL;

    memset(vq, 0, sizeof(*vq));
    if (queue_size < 2 || queue_size > VIRTIO_VQ_MAX_SIZE) return -EINVAL;

    vq->num = queue_size;
    spin_init(&vq->lock);

    size_t desc_size  = sizeof(struct virtq_desc) * (size_t)queue_size;
    size_t avail_size = 6 + 2 * (size_t)queue_size;  /* flags+idx+ring+used_event */
    size_t used_size  = 6 + 8 * (size_t)queue_size;  /* flags+idx+ring+avail_event */
    size_t avail_off  = (desc_size + 15) & ~(size_t)15;
    size_t used_off   = (avail_off + avail_size + 4095) & ~(size_t)4095;
    size_t total      = used_off + used_size;

    uint32_t order = 0;
    while (((size_t)PAGE_SIZE << order) < total && order < MAX_ORDER) order++;
    if (((size_t)PAGE_SIZE << order) < total) return -ENOMEM;

    void *mem = alloc_pages(order);
    if (!mem) return -ENOMEM;
    memset(mem, 0, (size_t)PAGE_SIZE << order);

    /* FIXED (v4.11.0): P2-44 — the device DMAs this ring by the physical
     * address we publish; validate the identity-map invariant before it is
     * handed over. */
    if ((uint64_t)(uintptr_t)mem + ((uint64_t)PAGE_SIZE << order) >
        KERNEL_PHYS_MAX) {
        log_printf(LOG_LEVEL_ERR,
                   "virtq_init: ring outside the identity-mapped DMA window\n");
        free_pages(mem, order);
        return -ENOMEM;
    }

    vq->ring_mem   = mem;
    vq->ring_order = order;
    vq->desc  = (struct virtq_desc *)mem;
    vq->avail = (struct virtq_avail *)((uint8_t *)mem + avail_off);
    vq->used  = (struct virtq_used  *)((uint8_t *)mem + used_off);

    /* Identity-mapped kernel memory: virtual == physical for DMA. */
    vq->desc_phys  = (uint64_t)(uintptr_t)mem;
    vq->avail_phys = vq->desc_phys + (uint64_t)avail_off;
    vq->used_phys  = vq->desc_phys + (uint64_t)used_off;

    /*
     * FIXED (v4.6.0): RPT-§10.7 — terminate the free list with the
     * sentinel value `num`, not 0.  Descriptor 0 is a perfectly valid
     * chain member, and the old "0 means end" convention made a fully
     * allocated pool wrap around and hand out descriptor 0 again,
     * silently corrupting a live chain and eventually exhausting the
     * queue for good.
     */
    for (uint32_t i = 0; i + 1 < queue_size; i++) {
        vq->desc[i].next = (uint16_t)(i + 1);
    }
    vq->desc[queue_size - 1].next = (uint16_t)queue_size;  /* end sentinel */
    vq->free_head = 0;
    vq->last_used_idx = 0;
    return 0;
}

void virtq_free(struct virtq *vq) {
    if (!vq) return;
    if (vq->ring_mem) {
        free_pages(vq->ring_mem, vq->ring_order);
    }
    memset(vq, 0, sizeof(*vq));
}

int virtq_add_descriptor(struct virtq *vq, uint64_t addr, uint32_t len,
                         uint16_t flags) {
    if (!vq || !vq->desc || vq->free_head >= vq->num) return -1;

    uint32_t idx = vq->free_head;
    vq->free_head = vq->desc[idx].next;

    vq->desc[idx].addr  = addr;
    vq->desc[idx].len   = len;
    vq->desc[idx].flags = flags;
    vq->desc[idx].next  = 0;

    return (int)idx;
}

int virtq_add_chain(struct virtq *vq, uint64_t *addrs, uint32_t *lens,
                    uint16_t *flags, uint32_t num) {
    if (!vq || !addrs || !lens || !flags || num == 0) return -1;

    int first = -1;
    uint16_t prev = 0;

    for (uint32_t i = 0; i < num; i++) {
        int idx = virtq_add_descriptor(vq, addrs[i], lens[i], flags[i]);
        if (idx < 0) {
            /*
             * FIXED (v4.6.0): RPT-§10.7 — roll the partial chain back by
             * following the NEXT links from the head.  The old code only
             * tracked 8 descriptors and then reset the wrong indices when
             * the free list was not sequential.
             */
            if (first >= 0) {
                uint16_t cur = (uint16_t)first;
                for (uint32_t j = 0; j < i; j++) {
                    struct virtq_desc *d = &vq->desc[cur];
                    uint16_t nxt = d->next;
                    d->flags = 0;
                    d->next  = (uint16_t)vq->free_head;
                    vq->free_head = cur;
                    cur = nxt;
                }
            }
            return -1;
        }
        if (first < 0) {
            first = idx;
        } else {
            vq->desc[prev].flags |= VIRTQ_DESC_F_NEXT;
            vq->desc[prev].next = (uint16_t)idx;
        }
        prev = (uint16_t)idx;
    }

    return first;
}

void virtq_kick(struct virtq *vq, uint16_t head) {
    if (!vq || !vq->avail || vq->num == 0) return;

    /* FIXED (v4.6.0): RPT-§10.7 — the descriptor chain and the avail ring
     * slot must be visible before the index update that publishes them;
     * the barrier also orders them against the subsequent MMIO notify. */
    asm volatile ("mfence" ::: "memory");

    uint16_t idx = vq->avail->idx;
    vq->avail->ring[idx % vq->num] = head;
    asm volatile ("mfence" ::: "memory");
    vq->avail->idx = (uint16_t)(idx + 1);
    asm volatile ("mfence" ::: "memory");
}

int virtq_get_buf(struct virtq *vq, uint32_t *len) {
    if (!vq || !vq->used || !vq->desc || vq->num == 0) return -1;

    uint16_t used_idx = vq->used->idx;
    if (used_idx == vq->last_used_idx) {
        return -1;  /* No buffer available */
    }
    /* A completion count that jumped by more than the ring size means the
     * device wrote a bogus index; refuse instead of walking wild memory. */
    if ((uint16_t)(used_idx - vq->last_used_idx) > (uint16_t)vq->num) {
        log_printf(LOG_LEVEL_ERR,
                   "virtq_get_buf: used idx jump (%u -> %u, num=%u)\n",
                   (unsigned)vq->last_used_idx, (unsigned)used_idx,
                   (unsigned)vq->num);
        return -1;
    }

    uint16_t slot = (uint16_t)(vq->last_used_idx % vq->num);
    struct virtq_used_elem *elem = &vq->used->ring[slot];

    /* Bounds check: elem->id must be within the descriptor table */
    if (elem->id >= vq->num) {
        log_printf(LOG_LEVEL_ERR, "virtq_get_buf: elem->id %u out of bounds (num=%u)\n",
                   elem->id, vq->num);
        return -1;
    }

    uint32_t head = elem->id;
    if (len) *len = elem->len;

    /*
     * FIXED (v4.6.0): RPT-§10.7 — descriptor 0 is a legal chain member, so
     * a chain ends only where VIRTQ_DESC_F_NEXT is clear.  The old
     * "next == 0" test stopped early and leaked the rest of the chain,
     * draining the pool and eventually failing every I/O.
     */
    {
        uint32_t current = head;
        uint32_t desc_count = 0;
        while (current < vq->num && desc_count < vq->num) {
            struct virtq_desc *desc = &vq->desc[current];
            uint16_t flags = desc->flags;
            uint16_t next  = desc->next;

            /* Return this descriptor to the free list */
            desc->flags = 0;
            desc->next  = (uint16_t)vq->free_head;
            vq->free_head = current;
            desc_count++;

            if (!(flags & VIRTQ_DESC_F_NEXT)) break;
            if (next >= vq->num) break;
            current = next;
        }
    }

    vq->last_used_idx = (uint16_t)(vq->last_used_idx + 1);
    return (int)head;
}

/* ================================================================
 * VirtIO PCI Transport Helpers
 * ================================================================ */

static uint8_t virtio_pci_read_device_status(struct virtio_blk_dev *dev) {
    if (dev->is_legacy) {
        return inb((uint16_t)(dev->legacy_io_base + VIRTIO_LEGACY_STATUS));
    }
    __sync_synchronize();
    return mmio_read8(&((volatile uint8_t *)dev->common_cfg)
                       [VIRTIO_PCI_COMMON_DEVICE_STATUS]);
}

static void virtio_pci_write_device_status(struct virtio_blk_dev *dev,
                                           uint8_t status) {
    if (dev->is_legacy) {
        outb((uint16_t)(dev->legacy_io_base + VIRTIO_LEGACY_STATUS), status);
        return;
    }
    mmio_write8(&((volatile uint8_t *)dev->common_cfg)
                [VIRTIO_PCI_COMMON_DEVICE_STATUS], status);
    __sync_synchronize();
}

static void virtio_pci_add_status(struct virtio_blk_dev *dev, uint8_t bit) {
    uint8_t status = virtio_pci_read_device_status(dev);
    status |= bit;
    virtio_pci_write_device_status(dev, status);
}

static uint64_t virtio_pci_read_device_features(struct virtio_blk_dev *dev) {
    uint64_t features = 0;
    if (dev->is_legacy) {
        features = inl((uint16_t)(dev->legacy_io_base + VIRTIO_LEGACY_DEV_FEATURES));
        return features;
    }
    /* Select feature page 0 */
    mmio_write32(&dev->common_cfg[VIRTIO_PCI_COMMON_DFSELECT / 4], 0);
    __sync_synchronize();
    features = mmio_read32(&dev->common_cfg[VIRTIO_PCI_COMMON_DF / 4]);
    /* Select feature page 1 */
    mmio_write32(&dev->common_cfg[VIRTIO_PCI_COMMON_DFSELECT / 4], 1);
    __sync_synchronize();
    features |= ((uint64_t)mmio_read32(&dev->common_cfg[VIRTIO_PCI_COMMON_DF / 4])) << 32;
    return features;
}

static void virtio_pci_write_driver_features(struct virtio_blk_dev *dev,
                                             uint64_t features) {
    if (dev->is_legacy) {
        outl((uint16_t)(dev->legacy_io_base + VIRTIO_LEGACY_GUEST_FEATURES),
             (uint32_t)features);
        return;
    }
    mmio_write32(&dev->common_cfg[VIRTIO_PCI_COMMON_GUEST_FEATURE_SEL / 4], 0);
    mmio_write32(&dev->common_cfg[VIRTIO_PCI_COMMON_GUEST_FEATURE / 4],
                 (uint32_t)(features & 0xFFFFFFFF));
    mmio_write32(&dev->common_cfg[VIRTIO_PCI_COMMON_GUEST_FEATURE_SEL / 4], 1);
    mmio_write32(&dev->common_cfg[VIRTIO_PCI_COMMON_GUEST_FEATURE / 4],
                 (uint32_t)(features >> 32));
    __sync_synchronize();
}

/*
 * Set up one virtqueue.  Returns 0 on success, negative on error.
 *
 * FIXED (v4.6.0): RPT-§11.2 — the old helper ignored virtq_init()'s
 * allocation failure and unconditionally set vq_ready=1, so the first I/O
 * dereferenced a NULL descriptor table.  It now reports failure and only
 * the caller flips the ready flag.  The modern notify offset is also read
 * from QUEUE_NOTIFY_OFF instead of assuming it equals the queue index.
 */
static int virtio_pci_setup_virtqueue(struct virtio_blk_dev *dev,
                                      uint16_t queue_idx) {
    uint32_t queue_size;

    if (dev->is_legacy) {
        outw((uint16_t)(dev->legacy_io_base + VIRTIO_LEGACY_QUEUE_SELECT),
             queue_idx);
        queue_size = inw((uint16_t)(dev->legacy_io_base + VIRTIO_LEGACY_QUEUE_NUM));
        /*
         * FIXED (v4.11.0): P1-33 — the driver clamps the queue depth to its
         * own ring arrays and used to leave the device believing it may use
         * the larger advertised size: a device that reported more than
         * VIRTIO_VQ_MAX_SIZE entries would keep writing used-ring entries
         * past the end of the array (heap corruption).  QueueNum is
         * read/write on the legacy transport, so write the size we actually
         * allocated before programming the queue address.  A report of 0/1
         * means the queue is unusable: refuse the device instead of
         * pretending a depth it did not offer.
         */
        if (queue_size < 2) {
            log_printf(LOG_LEVEL_WARN,
                       "virtio-blk: legacy queue %u unavailable (size=%u)\n",
                       (unsigned)queue_idx, (unsigned)queue_size);
            return -EINVAL;
        }
        if (queue_size > VIRTIO_VQ_MAX_SIZE) {
            log_printf(LOG_LEVEL_WARN,
                       "virtio-blk: legacy queue %u depth %u clamped to %u\n",
                       (unsigned)queue_idx, (unsigned)queue_size,
                       (unsigned)VIRTIO_VQ_MAX_SIZE);
            queue_size = VIRTIO_VQ_MAX_SIZE;
            outw((uint16_t)(dev->legacy_io_base + VIRTIO_LEGACY_QUEUE_NUM),
                 (uint16_t)queue_size);
        }

        if (virtq_init(&dev->vq, queue_size) != 0) return -ENOMEM;
        dev->vq.queue_index = queue_idx;
        dev->vq.notify_off  = queue_idx;   /* legacy: queue index itself */

        /* Legacy queue address: descriptor table physical address >> 12. */
        outl((uint16_t)(dev->legacy_io_base + VIRTIO_LEGACY_QUEUE_PFN),
             (uint32_t)(dev->vq.desc_phys >> 12));
        return 0;
    }

    /*
     * FIXED (v4.7.0): byte-offset access.  virtio's common configuration
     * has 16-bit fields at 2-byte aligned (not 4-byte aligned) offsets;
     * `common_cfg[0x16 / 4]` is byte 0x14, so queue_select was never
     * written and every queue setup programmed queue 0 (the same bug that
     * broke virtio-net's modern transport).  See virtio_net.c.
     */
    volatile uint8_t *cc = (volatile uint8_t *)dev->common_cfg;
    mmio_write16((volatile uint16_t *)(cc + VIRTIO_PCI_COMMON_QUEUE_SELECT), queue_idx);
    __sync_synchronize();

    queue_size = mmio_read16((volatile uint16_t *)(cc + VIRTIO_PCI_COMMON_QUEUE_SIZE));
    if (queue_size < 2) {
        log_printf(LOG_LEVEL_WARN, "virtio-blk: queue %u unavailable (size=%u)\n",
                   (unsigned)queue_idx, (unsigned)queue_size);
        return -EINVAL;
    }
    /*
     * FIXED (v4.11.0): P1-33 — write the depth the driver actually
     * allocated back into QUEUE_SIZE (the field is read/write per VirtIO
     * 1.0 §4.1.4.3.2).  Leaving the device with a larger advertised size
     * let it write used-ring entries past the end of the driver's ring
     * arrays.  Must happen before QUEUE_ENABLE.
     */
    if (queue_size > VIRTIO_VQ_MAX_SIZE) {
        log_printf(LOG_LEVEL_WARN,
                   "virtio-blk: queue %u depth %u clamped to %u\n",
                   (unsigned)queue_idx, (unsigned)queue_size,
                   (unsigned)VIRTIO_VQ_MAX_SIZE);
        queue_size = VIRTIO_VQ_MAX_SIZE;
        mmio_write16((volatile uint16_t *)(cc + VIRTIO_PCI_COMMON_QUEUE_SIZE),
                     (uint16_t)queue_size);
        __sync_synchronize();
    }

    if (virtq_init(&dev->vq, queue_size) != 0) return -ENOMEM;
    dev->vq.queue_index = queue_idx;
    dev->vq.notify_off =
        mmio_read16((volatile uint16_t *)(cc + VIRTIO_PCI_COMMON_QUEUE_NOTIFY_OFF));

    /* Set descriptor table address (separate 32-bit LO/HI registers) */
    mmio_write32((volatile uint32_t *)(cc + VIRTIO_PCI_COMMON_QUEUE_DESC),
                 (uint32_t)dev->vq.desc_phys);
    mmio_write32((volatile uint32_t *)(cc + VIRTIO_PCI_COMMON_QUEUE_DESC + 4),
                 (uint32_t)(dev->vq.desc_phys >> 32));
    mmio_write32((volatile uint32_t *)(cc + VIRTIO_PCI_COMMON_QUEUE_AVAIL),
                 (uint32_t)dev->vq.avail_phys);
    mmio_write32((volatile uint32_t *)(cc + VIRTIO_PCI_COMMON_QUEUE_AVAIL + 4),
                 (uint32_t)(dev->vq.avail_phys >> 32));
    mmio_write32((volatile uint32_t *)(cc + VIRTIO_PCI_COMMON_QUEUE_USED),
                 (uint32_t)dev->vq.used_phys);
    mmio_write32((volatile uint32_t *)(cc + VIRTIO_PCI_COMMON_QUEUE_USED + 4),
                 (uint32_t)(dev->vq.used_phys >> 32));
    __sync_synchronize();

    /* Enable the queue */
    mmio_write16((volatile uint16_t *)(cc + VIRTIO_PCI_COMMON_QUEUE_ENABLE), 1);
    __sync_synchronize();
    return 0;
}

static void virtio_pci_notify_queue(struct virtio_blk_dev *dev,
                                    uint16_t queue_idx) {
    if (dev->is_legacy) {
        outw((uint16_t)(dev->legacy_io_base + VIRTIO_LEGACY_QUEUE_NOTIFY),
             queue_idx);
        return;
    }
    if (!dev->notify_cfg) return;
    /*
     * FIXED (v4.6.0): RPT-§11.2 — the notify address is
     * notify_cfg + notify_off_multiplier * QUEUE_NOTIFY_OFF of the selected
     * queue (read at setup time), and the value written is the queue index.
     * The old code multiplied by the queue index, which only works when
     * every queue's notify offset happens to equal its index.
     */
    uint32_t off = dev->notify_off_multiplier * (uint32_t)dev->vq.notify_off;
    __sync_synchronize();
    mmio_write16((volatile uint16_t *)((uintptr_t)dev->notify_cfg + off),
                 dev->vq.queue_index);
}

/* ================================================================
 * VirtIO PCI Capability Parsing
 * ================================================================ */

static int virtio_pci_parse_caps(struct virtio_blk_dev *dev, int mmio_slot) {
    uint8_t cap_ptr = pci_find_capability(dev->pci, PCI_CAP_ID_VENDOR);
    if (!cap_ptr) {
        log_printf(LOG_LEVEL_DEBUG, "virtio-blk: no vendor capability found\n");
        return -1;
    }

    /* Bounded walk: a malformed capability chain must not hang the boot. */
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

        if (cap_vndr != VIRTIO_PCI_CAP_VENDOR_CFG) {
            cap_ptr = cap_next;
            continue;
        }

        /*
         * FIXED (v4.6.0): RPT-§11.2 — validate the BAR index and keep the
         * full 64-bit BAR address (the old 32-bit PCI_BAR_MEM_MASK
         * truncated BARs above 4 GiB and indexed bars[] blindly).
         */
        if (bar_idx >= PCI_MAX_BARS) {
            log_printf(LOG_LEVEL_WARN,
                       "virtio-blk: capability BAR index %u out of range\n",
                       (unsigned)bar_idx);
            cap_ptr = cap_next;
            continue;
        }
        uint64_t bar_val = dev->pci->bars[bar_idx];
        if (bar_val == 0 || (bar_val & PCI_BAR_IO)) {
            log_printf(LOG_LEVEL_WARN,
                       "virtio-blk: capability BAR %u is not configured\n",
                       (unsigned)bar_idx);
            cap_ptr = cap_next;
            continue;
        }
        /*
         * FIXED (v4.7.0): map the BAR into the kernel high-half window
         * instead of dereferencing the physical address.  The v4.6.0
         * claim that "virtio_blk got the same fix as virtio-net" was
         * false: this file still used the raw BAR value as a pointer, so
         * attaching a virtio-blk device page-faulted the boot at the
         * first register access.  virtio_map_bar_window() is shared with
         * virtio-net now (virtio.h), with slots 4-7 reserved for block
         * devices.
         */
        uint64_t bar_base = bar_val & ~0xFULL;
        uintptr_t mmio_base = (uintptr_t)virtio_map_bar_window(mmio_slot,
                                                               bar_idx,
                                                               bar_base,
                                                               offset, 64);
        if (!mmio_base) {
            log_printf(LOG_LEVEL_WARN,
                       "virtio-blk: cannot map capability BAR %u offset 0x%x\n",
                       (unsigned)bar_idx, (unsigned)offset);
            cap_ptr = cap_next;
            continue;
        }

        switch (cfg_type) {
        case VIRTIO_PCI_CAP_COMMON_CFG:
            dev->common_cfg = (volatile uint32_t *)mmio_base;
            break;
        case VIRTIO_PCI_CAP_NOTIFY_CFG:
            dev->notify_cfg = (volatile uint32_t *)mmio_base;
            /* notify_off_multiplier is the 4 bytes after the generic cap. */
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
        log_printf(LOG_LEVEL_DEBUG, "virtio-blk: common_cfg not found\n");
        return -1;
    }

    return 0;
}

/* ================================================================
 * VirtIO Device Initialization Sequence
 * ================================================================ */

static int virtio_device_init(struct virtio_blk_dev *dev) {
    /* Step 1: Reset the device */
    virtio_pci_write_device_status(dev, 0);
    /* Read back to ensure reset */
    (void)virtio_pci_read_device_status(dev);

    /* Step 2: Acknowledge the device */
    virtio_pci_add_status(dev, VIRTIO_STATUS_ACKNOWLEDGE);

    /* Step 3: Driver loaded */
    virtio_pci_add_status(dev, VIRTIO_STATUS_DRIVER);

    /* Step 4: Negotiate features */
    uint64_t device_features = virtio_pci_read_device_features(dev);
    uint64_t driver_features = 0;

    /* We accept VIRTIO_F_VERSION_1 for modern transport */
    if (!dev->is_legacy) {
        driver_features |= VIRTIO_F_VERSION_1;
    }

    if (device_features & VIRTIO_BLK_F_RO) {
        dev->read_only = 1;
    }

    if (device_features & VIRTIO_BLK_F_BLK_SIZE) {
        driver_features |= VIRTIO_BLK_F_BLK_SIZE;
    }

    /* Negotiate: only features supported by both sides */
    driver_features &= device_features;
    virtio_pci_write_driver_features(dev, driver_features);

    /* Step 5: Features OK */
    virtio_pci_add_status(dev, VIRTIO_STATUS_FEATURES_OK);

    /* Verify FEATURES_OK was accepted */
    uint8_t status = virtio_pci_read_device_status(dev);
    if (!(status & VIRTIO_STATUS_FEATURES_OK)) {
        log_printf(LOG_LEVEL_WARN,
                   "virtio-blk: device rejected features (status=0x%02x)\n",
                   status);
        return -1;
    }

    /* Step 6: Setup virtqueue 0 */
    if (virtio_pci_setup_virtqueue(dev, 0) != 0) {
        log_printf(LOG_LEVEL_WARN, "virtio-blk: virtqueue setup failed\n");
        return -1;
    }
    dev->vq_ready = 1;

    /* Step 7: DRIVER_OK */
    virtio_pci_add_status(dev, VIRTIO_STATUS_DRIVER_OK);

    /* Read device configuration */
    dev->blk_size = 512;
    if (dev->device_cfg) {
        struct virtio_blk_config *cfg = (struct virtio_blk_config *)dev->device_cfg;
        dev->capacity = cfg->capacity;
        if (driver_features & VIRTIO_BLK_F_BLK_SIZE) {
            uint32_t bs = cfg->blk_size;
            /* VirtIO 1.0: 512..4096, power of two. */
            if (bs >= 512 && bs <= 4096 && (bs & (bs - 1)) == 0) {
                dev->blk_size = bs;
            } else {
                log_printf(LOG_LEVEL_WARN,
                           "virtio-blk: implausible blk_size %u, using 512\n",
                           (unsigned)bs);
                dev->blk_size = 512;
            }
        }
    } else if (dev->is_legacy) {
        uint32_t cap_lo = inl((uint16_t)(dev->legacy_io_base + VIRTIO_LEGACY_CONFIG));
        uint32_t cap_hi = inl((uint16_t)(dev->legacy_io_base + VIRTIO_LEGACY_CONFIG + 4));
        dev->capacity = ((uint64_t)cap_hi << 32) | cap_lo;
        dev->blk_size = 512;
    }

    log_printf(LOG_LEVEL_INFO,
               "virtio-blk: capacity=%llu sectors, blk_size=%u, ro=%d\n",
               (unsigned long long)dev->capacity, dev->blk_size, dev->read_only);

    return 0;
}

/* ================================================================
 * Block I/O Operations
 * ================================================================ */

/*
 * FIXED (v4.14.0): P1-6 — block data no longer reaches the device straight
 * from the caller's buffer.  The data stage always targets a driver-owned,
 * physically contiguous bounce block allocated from the buddy allocator:
 *   - writes are copied into the bounce before submission;
 *   - reads are copied back to the caller only after the used-ring entry for
 *     this request has been observed and the device status byte is OK;
 *   - the block layer serializes callers (sleep mutex) and this driver holds
 *     the virtqueue ownership flag for the whole submit/wait cycle, so no
 *     second request can touch the bounce while the device owns it.
 * One request carries at most VIRTIO_BLK_BOUNCE_MAX_BYTES; the read/write
 * callbacks split larger transfers into such chunks, so the bounce is a
 * single page (order 0) regardless of what address the caller passed
 * (kernel stack, kmalloc, user staging page, ...).
 */
#define VIRTIO_BLK_BOUNCE_MAX_BYTES 4096U

/* Order needed to hold `bytes` in one physically contiguous allocation.
 * Returns MAX_ORDER + 1 when alloc_pages() cannot serve the size. */
static uint32_t virtio_blk_bounce_order(size_t bytes) {
    uint32_t order = 0;
    while (((size_t)PAGE_SIZE << order) < bytes) {
        if (order >= MAX_ORDER) return MAX_ORDER + 1;
        order++;
    }
    return order;
}

/*
 * FIXED (v4.14.0): P1-6 — timeout fence.
 *
 * Writing 0 to device_status resets the device.  VirtIO 1.x §4.1.4.3.1
 * requires that the device MUST NOT consume buffers or send used-buffer
 * notifications after that write, and the reset is complete once
 * device_status reads back 0.  Returns 1 when the reset was acknowledged
 * within the wall-clock budget, 0 otherwise.  This is a best-effort stop
 * for a late DMA; the timeout path leaks the request buffers regardless of
 * the outcome and never re-initialises the device.
 */
static int virtio_blk_fence_reset(struct virtio_blk_dev *dev) {
    virtio_pci_write_device_status(dev, 0);
    (void)virtio_pci_read_device_status(dev);
    uint64_t start_tsc = virtio_rdtsc();
    for (;;) {
        if (virtio_pci_read_device_status(dev) == 0) {
            __sync_synchronize();
            return 1;
        }
        if (virtio_deadline_expired(start_tsc, VIRTIO_TIMEOUT_MS)) return 0;
        asm volatile ("pause" ::: "memory");
    }
}

static int virtio_blk_do_io(struct virtio_blk_dev *dev, uint32_t type,
                            uint64_t sector, void *data, uint32_t count) {
    if (!dev || !dev->vq_ready || dev->dead) return -EIO;
    if (!data || count == 0) return -EINVAL;
    if (dev->read_only && type == VIRTIO_BLK_T_OUT) return -EIO;

    /* The protocol counts sectors in 512-byte units. */
    uint32_t sector_shift = 0;
    if (dev->blk_size > 512) {
        uint32_t units = dev->blk_size / 512;
        while ((1U << sector_shift) < units) sector_shift++;
    }

    uint64_t proto_sector = sector << sector_shift;
    uint64_t data_len_u64 = (uint64_t)count * (uint64_t)dev->blk_size;
    if (data_len_u64 == 0 || data_len_u64 > UINT32_MAX) return -EINVAL;
    uint32_t data_len = (uint32_t)data_len_u64;

    /* Capacity is in 512-byte sectors. */
    if (dev->capacity != 0) {
        uint64_t end = proto_sector + ((uint64_t)count << sector_shift);
        if (end > dev->capacity) {
            log_printf(LOG_LEVEL_ERR,
                       "virtio-blk: I/O beyond capacity (sector=%llu, count=%u)\n",
                       (unsigned long long)proto_sector, (unsigned)count);
            return -EINVAL;
        }
    }

    /*
     * FIXED (v4.14.0): P1-6 — the request header, the status byte and the
     * data bounce are all driver-owned DMA buffers while the request is
     * outstanding.  Nothing is freed until the device has either completed
     * the request or acknowledged a reset (see the timeout branch below).
     */
    uint32_t bounce_order = virtio_blk_bounce_order((size_t)data_len);
    if (bounce_order > MAX_ORDER) {
        log_printf(LOG_LEVEL_ERR,
                   "virtio-blk: request of %u bytes cannot be bounced in one block\n",
                   (unsigned)data_len);
        return -EINVAL;
    }

    struct virtio_blk_req_header *req =
        (struct virtio_blk_req_header *)kmalloc(sizeof(*req));
    uint8_t *status_byte = (uint8_t *)kmalloc(1);
    uint8_t *bounce = (uint8_t *)alloc_pages(bounce_order);
    if (!req || !status_byte || !bounce) {
        if (req) kfree(req);
        if (status_byte) kfree(status_byte);
        if (bounce) free_pages(bounce, bounce_order);
        return -ENOMEM;
    }
    memset(bounce, 0, (size_t)PAGE_SIZE << bounce_order);
    if (type == VIRTIO_BLK_T_OUT) {
        memcpy(bounce, data, (size_t)data_len);
    }

    req->type     = type;
    req->reserved = 0;
    req->sector   = proto_sector;
    *status_byte  = 0xFF;

    uint64_t addrs[3];
    uint32_t lens[3];
    uint16_t flags_to_use[3];
    uint64_t dma_pa;

    /*
     * FIXED (v4.11.0): P2-44 — every descriptor address is a physical
     * address handed to the device; validate the identity-map invariant for
     * all three request buffers before anything is published.  FIXED
     * (v4.14.0): P1-6 — the data descriptor now names the driver's bounce
     * block, never the caller's `data` pointer.
     */
    if (virtio_blk_dma_phys(req, &dma_pa) != 0 ||
        virtio_blk_dma_phys(bounce, &dma_pa) != 0 ||
        virtio_blk_dma_phys(status_byte, &dma_pa) != 0 ||
        (uint64_t)(uintptr_t)bounce + ((uint64_t)PAGE_SIZE << bounce_order) >
            KERNEL_PHYS_MAX) {
        log_printf(LOG_LEVEL_ERR,
                   "virtio-blk: request buffers outside the identity-mapped DMA window\n");
        free_pages(bounce, bounce_order);
        kfree(req);
        kfree(status_byte);
        return -EIO;
    }

    /* Descriptor 0: request header (device reads) */
    addrs[0] = (uint64_t)(uintptr_t)req;
    lens[0]  = (uint32_t)sizeof(*req);
    flags_to_use[0] = 0;
    /* Descriptor 1: driver-owned bounce data buffer */
    addrs[1] = (uint64_t)(uintptr_t)bounce;
    lens[1]  = data_len;
    flags_to_use[1] = (type == VIRTIO_BLK_T_IN) ? VIRTQ_DESC_F_WRITE : 0;
    /* Descriptor 2: status byte (device writes) */
    addrs[2] = (uint64_t)(uintptr_t)status_byte;
    lens[2]  = 1;
    flags_to_use[2] = VIRTQ_DESC_F_WRITE;

    /*
     * FIXED (v4.11.0): P1-28 — exclusive ownership of the virtqueue is
     * taken as a short irqsave-guarded flag update; the submit and the wait
     * below run with interrupts in their normal state, so a slow device no
     * longer freezes the CPU (and every other CPU queued on io_lock) for
     * the full timeout.
     */
    int ret = virtio_blk_io_acquire(dev);
    if (ret < 0) {
        free_pages(bounce, bounce_order);
        kfree(req);
        kfree(status_byte);
        return ret;
    }

    int head = virtq_add_chain(&dev->vq, addrs, lens, flags_to_use, 3);
    if (head < 0) {
        virtio_blk_io_release(dev);
        free_pages(bounce, bounce_order);
        kfree(req);
        kfree(status_byte);
        return -EIO;
    }

    virtq_kick(&dev->vq, (uint16_t)head);
    virtio_pci_notify_queue(dev, 0);

    /* Wait for this request's completion (matched by descriptor head). */
    uint64_t start_tsc = virtio_rdtsc();
    uint64_t spins = 0;
    int completed = 0;
    uint32_t used_len = 0;
    for (;;) {
        int done = virtq_get_buf(&dev->vq, &used_len);
        if (done >= 0) {
            if (done == head) {
                completed = 1;
                break;
            }
            /* A stale completion from an earlier request; discard it. */
            log_printf(LOG_LEVEL_WARN,
                       "virtio-blk: stale completion (got %d, want %d)\n",
                       done, head);
            continue;
        }
        if (virtio_deadline_expired(start_tsc, VIRTIO_TIMEOUT_MS) ||
            ++spins > VIRTIO_SPIN_MAX_ITER) {
            break;
        }
        virtio_blk_ack_isr(dev);
        asm volatile ("pause" ::: "memory");
    }

    if (!completed) {
        /*
         * FIXED (v4.14.0): P1-6 — the device may still DMA into req, status
         * and bounce.  Take it out of service first (so no new submission
         * can reach the queue), then fence it with a device reset
         * (device_status=0) and wait for the acknowledgement.  The fence is
         * a best-effort stop for a late DMA; the three buffers are leaked
         * unconditionally afterwards and the device is never re-initialised,
         * so even a device that ignores the reset can only write into memory
         * that is never freed or reused.  A late DMA write can therefore
         * never land in an allocator-recycled buffer or a caller's stack.
         */
        dev->dead = 1;
        dev->vq_ready = 0;
        int fenced = virtio_blk_fence_reset(dev);
        virtio_blk_io_release(dev);
        log_printf(LOG_LEVEL_ERR,
                   "virtio-blk: I/O timeout; device marked dead, request buffers "
                   "leaked (%s)\n",
                   fenced ? "reset acknowledged" : "reset not acknowledged");
        return -ETIMEDOUT;
    }

    /*
     * FIXED (v4.14.0): P1-6 — observing the used-ring entry hands the data
     * buffer back to the driver.  Order that observation before inspecting
     * the status byte or copying the bounce out.  There is no completion
     * ISR in this driver: the owner context is the only reaper, and it
     * still holds the virtqueue ownership flag here, so no other context
     * can submit or reap while the bounce is copied back and freed.
     */
    __sync_synchronize();
    int result = (*status_byte == VIRTIO_BLK_S_OK) ? 0 : -EIO;
    if (result != 0) {
        log_printf(LOG_LEVEL_WARN, "virtio-blk: device status 0x%02x\n",
                   (unsigned)*status_byte);
    } else if (type == VIRTIO_BLK_T_IN) {
        /* Only now, with the request complete, does caller data change. */
        memcpy(data, bounce, (size_t)data_len);
    }

    virtio_blk_io_release(dev);

    free_pages(bounce, bounce_order);
    kfree(req);
    kfree(status_byte);
    return result;
}

static int virtio_blk_read(struct block_device *bdev, void *buf, uint64_t sector, int count) {
    struct virtio_blk_dev *dev = (struct virtio_blk_dev *)bdev->priv;
    if (!dev || !buf || count <= 0) return -EINVAL;
    if (dev->blk_size == 0) return -EINVAL;

    /*
     * FIXED (v4.14.0): P1-6 — split the caller's transfer into chunks that
     * fit the driver's bounce block (one command per chunk).  This keeps the
     * DMA target small and driver-owned for every request size.
     */
    uint32_t max_blocks = VIRTIO_BLK_BOUNCE_MAX_BYTES / dev->blk_size;
    if (max_blocks == 0) return -EINVAL;
    uint8_t *out = (uint8_t *)buf;
    while (count > 0) {
        uint32_t n = ((uint32_t)count > max_blocks) ? max_blocks
                                                    : (uint32_t)count;
        int rc = virtio_blk_do_io(dev, VIRTIO_BLK_T_IN, sector, out, n);
        if (rc != 0) return rc;
        sector += n;
        out    += (size_t)n * (size_t)dev->blk_size;
        count  -= (int)n;
    }
    return 0;
}

static int virtio_blk_write(struct block_device *bdev, const void *buf, uint64_t sector, int count) {
    struct virtio_blk_dev *dev = (struct virtio_blk_dev *)bdev->priv;
    if (!dev || !buf || count <= 0) return -EINVAL;
    if (dev->blk_size == 0) return -EINVAL;

    uint32_t max_blocks = VIRTIO_BLK_BOUNCE_MAX_BYTES / dev->blk_size;
    if (max_blocks == 0) return -EINVAL;
    const uint8_t *in = (const uint8_t *)buf;
    while (count > 0) {
        uint32_t n = ((uint32_t)count > max_blocks) ? max_blocks
                                                    : (uint32_t)count;
        int rc = virtio_blk_do_io(dev, VIRTIO_BLK_T_OUT, sector,
                                  (void *)in, n);
        if (rc != 0) return rc;
        sector += n;
        in     += (size_t)n * (size_t)dev->blk_size;
        count  -= (int)n;
    }
    return 0;
}

int virtio_blk_get_capacity(struct virtio_blk_dev *dev) {
    if (!dev) return -1;
    if (dev->capacity > 0x7FFFFFFFULL) return 0x7FFFFFFF;
    return (int)dev->capacity;
}

/* ================================================================
 * Device Probing
 * ================================================================ */

static void virtio_blk_dev_cleanup(struct virtio_blk_dev *dev) {
    if (!dev) return;
    if (!dev->dead) {
        virtq_free(&dev->vq);
    }
    kfree(dev);
}

static int virtio_blk_probe_device(struct pci_device *pci) {
    /* FIXED (v4.7.0): block devices use MMIO slots 4-7 (see virtio.h). */
    /* FIXED (v4.7.2): linear slots 4-7 with a hard cap (see virtio_net.c). */
    static int blk_slot_next = 0;
    if (blk_slot_next >= 4) {
        log_printf(LOG_LEVEL_WARN,
                   "virtio-blk: more than 4 block devices; ignoring the rest\n");
        return -1;
    }
    int mmio_slot = 4 + blk_slot_next++;
    struct virtio_blk_dev *dev =
        (struct virtio_blk_dev *)kmalloc(sizeof(*dev));
    if (!dev) return -1;

    memset(dev, 0, sizeof(*dev));
    spin_init(&dev->io_lock);
    dev->pci = pci;
    dev->blk_size = 512;
    dev->is_legacy = 0;

    uint16_t dev_id = pci->device_id;
    int modern_capable = 0;

    /*
     * FIXED (v4.9.3): VIRTIO-BLK-TRANSPORT — mirror the probe order of
     * virtio_net.c: parse the modern PCI capabilities first and use them
     * whenever a common config capability exists, regardless of the device
     * id.  QEMU's default virtio-blk-pci is a TRANSITIONAL device: id 0x1001
     * (legacy range) with the full modern capability set.  The old code
     * classified it as legacy from the id alone and forced the QUEUE_PFN
     * path, so a modern-only device could never work.  Only a device with no
     * usable modern capability falls back to legacy I/O; a modern-only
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
                   "virtio-blk: unexpected device id 0x%04x, trying modern\n",
                   dev_id);
    }

    /* Enable bus mastering and memory space (needed before MMIO access) */
    uint16_t cmd = pci_read_config16(pci->bus, pci->device, pci->function,
                                     PCI_CONFIG_COMMAND);
    cmd |= PCI_CMD_BUS_MASTER | PCI_CMD_MEMORY_SPACE;
    pci_write_config16(pci->bus, pci->device, pci->function,
                       PCI_CONFIG_COMMAND, cmd);

    if (!dev->is_legacy) {
        if (virtio_pci_parse_caps(dev, mmio_slot) == 0) {
            log_printf(LOG_LEVEL_INFO,
                       "virtio-blk: using modern (PCI capability) transport\n");
        } else if (modern_capable) {
            log_printf(LOG_LEVEL_ERR,
                       "virtio-blk: modern-only device without usable capabilities\n");
            kfree(dev);
            return -1;
        } else {
            log_printf(LOG_LEVEL_WARN,
                       "virtio-blk: no modern capabilities, using legacy I/O\n");
            dev->is_legacy = 1;
        }
    }

    if (dev->is_legacy) {
        uint64_t bar0 = pci->bars[0];
        if (!(bar0 & PCI_BAR_IO)) {
            log_printf(LOG_LEVEL_WARN, "virtio-blk: legacy BAR0 is not an I/O BAR\n");
            kfree(dev);
            return -1;
        }
        dev->legacy_io_base = (uint16_t)(bar0 & PCI_BAR_IO_MASK);
        log_printf(LOG_LEVEL_INFO, "virtio-blk: legacy BAR0 io=0x%x\n",
                   dev->legacy_io_base);
    }

    if (virtio_device_init(dev) != 0) {
        log_printf(LOG_LEVEL_WARN, "virtio-blk: device init failed\n");
        kfree(dev);
        return -1;
    }

    /*
     * Setup block device.  FIXED (v4.6.0): RPT-§10.7 — unique names
     * (vda, vdb, ...): block_dev_register() now rejects duplicate names,
     * and the old code always used "vda".
     */
    dev->bdev.name[0] = '\0';
    {
        static int vd_index = 0;
        char name[8];
        name[0] = 'v';
        name[1] = 'd';
        if (vd_index < 26) {
            name[2] = (char)('a' + vd_index);
            name[3] = '\0';
        } else {
            name[2] = (char)('a' + (vd_index % 26));
            name[3] = (char)('0' + (vd_index / 26) % 10);
            name[4] = '\0';
        }
        vd_index++;
        size_t len = strlen(name);
        if (len < sizeof(dev->bdev.name)) {
            memcpy(dev->bdev.name, name, len + 1);
        }
    }
    /*
     * The block layer works in dev->blk_size units; VirtIO reports the
     * capacity in 512-byte sectors.
     */
    uint64_t total_blocks = dev->capacity;
    if (dev->blk_size > 512) {
        total_blocks = dev->capacity / (dev->blk_size / 512);
    }
    dev->bdev.block_size    = dev->blk_size;
    dev->bdev.total_sectors = total_blocks;
    dev->bdev.read          = virtio_blk_read;
    dev->bdev.write         = virtio_blk_write;
    dev->bdev.ioctl         = NULL;
    dev->bdev.priv          = (void *)dev;

    dev->bdev.next          = NULL;

    if (block_dev_register(&dev->bdev) != 0) {
        log_printf(LOG_LEVEL_WARN, "virtio-blk: block device registration failed\n");
        virtio_blk_dev_cleanup(dev);
        return -1;
    }

    dev->next = blk_dev_list;
    blk_dev_list = dev;

    log_printf(LOG_LEVEL_INFO, "virtio-blk: device '%s' registered\n",
               dev->bdev.name);
    return 0;
}

/* ================================================================
 * Driver Entry Point
 * ================================================================ */

void virtio_blk_probe(void) {
    struct pci_device *pci = pci_get_device_list();

    while (pci) {
        if (pci->vendor_id == VIRTIO_PCI_VENDOR_ID) {
            uint16_t dev_id = pci->device_id;
            if (dev_id == VIRTIO_PCI_DEVICE_BLK_MODERN ||
                dev_id == VIRTIO_PCI_DEVICE_BLK_LEGACY) {
                g_virtio_blk_seen++;
                if (virtio_blk_probe_device(pci) == 0) g_virtio_blk_ready++;
            }
        }
        pci = pci->next;
    }
}

void virtio_blk_init(void) {
    log_printf(LOG_LEVEL_INFO, "virtio-blk: probing for devices...\n");
    virtio_blk_probe();

    /* FIXED (v4.5.2): R-02 — record and log the real outcome. */
    if (g_virtio_blk_seen == 0) {
        g_virtio_blk_status = 0;
        log_printf(LOG_LEVEL_INFO,
                   "virtio-blk: no virtio block device present on the PCI bus\n");
    } else if (g_virtio_blk_ready == 0) {
        g_virtio_blk_status = -1;
        log_printf(LOG_LEVEL_WARN,
                   "virtio-blk: %d device(s) matched, none initialized "
                   "(driver failure)\n", g_virtio_blk_seen);
    } else {
        g_virtio_blk_status = 1;
    }
    log_printf(LOG_LEVEL_INFO, "virtio-blk: %d device(s) registered\n",
               g_virtio_blk_ready);
}
