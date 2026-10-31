/*
 * pci.c - PCI bus enumeration and configuration space access
 *
 * Implements PCI device discovery using CAM (Configuration Access Mechanism)
 * via I/O ports 0xCF8 (address) and 0xCFC (data).
 */
#include "pci.h"
#include "include/portio.h"
#include "include/log.h"
#include "mem.h"
#include "smp.h"
#include "include/string.h"
#include "pagetable.h"
#include <stdint.h>

/* PCI configuration address/data ports */
#define PCI_CONFIG_ADDR     0xCF8
#define PCI_CONFIG_DATA     0xCFC

/*
 * FIXED (v4.4.4): P1-7 — PCI config space access must be atomic.
 * The 0xCF8/0xCFC port pair is a shared resource.  Concurrent access
 * (e.g., from an ISR and a kernel thread) can corrupt the address
 * register at 0xCF8, causing reads/writes to target the wrong
 * configuration register.
 */
static spinlock_t pci_config_lock = {0};

/* Linked list of discovered PCI devices */
static struct pci_device *pci_device_list = NULL;
static struct pci_device *pci_device_tail = NULL;
static int pci_initialized = 0;

/* Bus numbers already scanned (prevents loops behind misprogrammed
 * bridges).  FIXED (v4.6.0): RPT-§11.3. */
static uint8_t pci_bus_visited[256];

/* ================================================================
 * PCI Configuration Space Access
 * ================================================================ */

static inline uint32_t pci_make_addr(uint8_t bus, uint8_t device,
                                     uint8_t function, uint8_t offset) {
    return (uint32_t)(0x80000000U
           | ((uint32_t)bus << 16)
           | ((uint32_t)(device & 0x1F) << 11)
           | ((uint32_t)(function & 0x07) << 8)
           | (uint32_t)(offset & 0xFC));
}

/* ================================================================
 * PCI BAR MMIO mapping (see pci.h)
 *
 * Arena layout: one 64 MiB window at 0xFFFF8000E8000000, bump-allocated per
 * BAR.  Distinct from the virtio per-device windows at 0xFFFF8000E0000000.
 * ================================================================ */
#define PCI_MMIO_ARENA_BASE   0xFFFF8000E8000000ULL
#define PCI_MMIO_ARENA_SIZE   (64ULL * 1024 * 1024)
static uint64_t pci_mmio_arena_next = 0;

/* Standard BAR size probe: write all ones, read back the writable bits. */
static uint64_t pci_probe_bar_size(uint8_t bus, uint8_t dev, uint8_t fn,
                                   int bar_idx, int is_io,
                                   uint32_t orig_lo, uint32_t orig_hi) {
    uint8_t off = (uint8_t)(0x10 + bar_idx * 4);
    pci_write_config32(bus, dev, fn, off, 0xFFFFFFFFu);
    uint32_t lo = pci_read_config32(bus, dev, fn, off);
    uint32_t mask_lo = lo & (is_io ? 0xFFFFFFFCu : 0xFFFFFFF0u);

    uint64_t mask64 = (uint64_t)mask_lo;
    if (!is_io && ((orig_lo & 0x6) == 0x4) && bar_idx + 1 < PCI_MAX_BARS) {
        /* 64-bit BAR: the upper half is probed the same way. */
        pci_write_config32(bus, dev, fn, (uint8_t)(off + 4), 0xFFFFFFFFu);
        uint32_t hi = pci_read_config32(bus, dev, fn, (uint8_t)(off + 4));
        mask64 |= ((uint64_t)hi << 32);
        pci_write_config32(bus, dev, fn, (uint8_t)(off + 4), orig_hi);
    }
    uint64_t size = ~mask64 + 1;

    pci_write_config32(bus, dev, fn, off, orig_lo);   /* restore */
    if (size == 0 || size > (1ULL << 30)) return 0;   /* implausible */
    return size;
}

void *pci_map_bar_mmio(struct pci_device *dev, int bar_idx, uint64_t *size_out) {
    if (!dev || bar_idx < 0 || bar_idx >= PCI_MAX_BARS) return (void *)0;
    if (size_out) *size_out = 0;

    uint64_t bar = dev->bars[bar_idx];
    if (bar == 0 || (bar & PCI_BAR_IO)) return (void *)0;

    uint8_t off = (uint8_t)(0x10 + bar_idx * 4);
    uint32_t orig_lo = pci_read_config32(dev->bus, dev->device, dev->function, off);
    uint32_t orig_hi = 0;
    if ((orig_lo & 0x6) == 0x4 && bar_idx + 1 < PCI_MAX_BARS) {
        orig_hi = pci_read_config32(dev->bus, dev->device, dev->function,
                                    (uint8_t)(off + 4));
    }

    uint64_t size = pci_probe_bar_size(dev->bus, dev->device, dev->function,
                                       bar_idx, 0, orig_lo, orig_hi);
    if (size == 0) size = 0x4000;            /* fall back to the NVMe minimum */
    if (size < 0x1000) size = 0x1000;

    uint64_t bar_base = bar & ~0xFULL;
    uint64_t need = (size + 0xFFF) & ~0xFFFULL;

    if (pci_mmio_arena_next == 0) pci_mmio_arena_next = PCI_MMIO_ARENA_BASE;
    if (pci_mmio_arena_next + need > PCI_MMIO_ARENA_BASE + PCI_MMIO_ARENA_SIZE) {
        log_printf(LOG_LEVEL_ERR, "pci: MMIO arena exhausted (%llu bytes)\n",
                   (unsigned long long)need);
        return (void *)0;
    }

    uint64_t win = pci_mmio_arena_next;
    pci_mmio_arena_next += need;

    for (uint64_t o = 0; o < need; o += 0x1000) {
        if (map_page(get_kernel_cr3(), win + o, bar_base + o,
                     PTE_PRESENT | PTE_RW | PTE_NX | PTE_PCD | PTE_PWT) != 0) {
            log_printf(LOG_LEVEL_ERR, "pci: cannot map BAR%d page 0x%llx\n",
                       bar_idx, (unsigned long long)(bar_base + o));
            return (void *)0;
        }
    }

    log_printf(LOG_LEVEL_INFO,
               "pci: BAR%d mapped phys=0x%llx size=0x%llx -> 0x%llx\n",
               bar_idx, (unsigned long long)bar_base,
               (unsigned long long)size, (unsigned long long)win);
    if (size_out) *size_out = size;
    return (void *)(uintptr_t)win;
}

uint32_t pci_read_config32(uint8_t bus, uint8_t device, uint8_t function,
                           uint8_t offset) {
    uint32_t addr = pci_make_addr(bus, device, function, offset);
    spin_lock(&pci_config_lock);
    /* FIXED (v4.5.1): P2-PCI-32BIT — 0xCF8/0xCFC are 32-bit I/O ports and
     * must be accessed with outl/inl.  The previous outb/inb byte-wise
     * access returned a fixed garbage vendor:device (0x1111:0x3331), so
     * PCI enumeration never saw virtio-net/virtio-blk. */
    outl(PCI_CONFIG_ADDR, addr);
    uint32_t lo = inl(PCI_CONFIG_DATA);
    spin_unlock(&pci_config_lock);
    return lo;
}

uint16_t pci_read_config16(uint8_t bus, uint8_t device, uint8_t function,
                           uint8_t offset) {
    uint32_t val = pci_read_config32(bus, device, function, offset & 0xFC);
    return (uint16_t)((val >> ((offset & 0x02) * 8)) & 0xFFFF);
}

uint8_t pci_read_config8(uint8_t bus, uint8_t device, uint8_t function,
                         uint8_t offset) {
    uint32_t val = pci_read_config32(bus, device, function, offset & 0xFC);
    return (uint8_t)((val >> ((offset & 0x03) * 8)) & 0xFF);
}

void pci_write_config32(uint8_t bus, uint8_t device, uint8_t function,
                        uint8_t offset, uint32_t value) {
    uint32_t addr = pci_make_addr(bus, device, function, offset);
    spin_lock(&pci_config_lock);
    outl(PCI_CONFIG_ADDR, addr);
    outl(PCI_CONFIG_DATA, value);
    spin_unlock(&pci_config_lock);
}

void pci_write_config16(uint8_t bus, uint8_t device, uint8_t function,
                        uint8_t offset, uint16_t value) {
    uint32_t cur = pci_read_config32(bus, device, function, offset & 0xFC);
    int shift = (offset & 0x02) * 8;
    cur = (cur & ~(0xFFFFU << shift)) | ((uint32_t)value << shift);
    pci_write_config32(bus, device, function, offset & 0xFC, cur);
}

void pci_write_config8(uint8_t bus, uint8_t device, uint8_t function,
                       uint8_t offset, uint8_t value) {
    uint32_t cur = pci_read_config32(bus, device, function, offset & 0xFC);
    int shift = (offset & 0x03) * 8;
    cur = (cur & ~(0xFFU << shift)) | ((uint32_t)value << shift);
    pci_write_config32(bus, device, function, offset & 0xFC, cur);
}

/* ================================================================
 * BAR Size Probing
 * ================================================================ */

uint32_t pci_bar_size(uint8_t bus, uint8_t device, uint8_t function,
                      uint8_t offset) {
    uint32_t orig = pci_read_config32(bus, device, function, offset);
    pci_write_config32(bus, device, function, offset, 0xFFFFFFFFU);
    uint32_t result = pci_read_config32(bus, device, function, offset);
    pci_write_config32(bus, device, function, offset, orig);

    if (result == 0 || result == 0xFFFFFFFFU) return 0;

    /* IO BAR */
    if (orig & PCI_BAR_IO) {
        return (~(result & PCI_BAR_IO_MASK) + 1) & PCI_BAR_IO_MASK;
    }

    /* Memory BAR */
    return (~(result & PCI_BAR_MEM_MASK) + 1) & PCI_BAR_MEM_MASK;
}

void pci_get_bar(struct pci_device *dev, int bar_idx,
                 struct pci_bar_info *info) {
    if (bar_idx < 0 || bar_idx >= PCI_MAX_BARS || !dev || !info) return;

    /* FIXED (v4.6.0): RPT-§11.3 — keep the full 64-bit BAR value; the old
     * code truncated dev->bars[] (uint64_t) into a uint32_t. */
    uint64_t bar = dev->bars[bar_idx];
    memset(info, 0, sizeof(*info));

    if (bar == 0) return;

    info->base = bar;
    info->size = dev->bar_sizes[bar_idx];

    if (bar & PCI_BAR_IO) {
        info->is_io = 1;
        info->base = bar & PCI_BAR_IO_MASK;
    } else {
        info->is_io = 0;
        info->is_64bit = ((bar & PCI_BAR_TYPE_MASK) == PCI_BAR_TYPE_64);
        info->is_prefetchable = ((bar & PCI_BAR_PREFETCHABLE) != 0);
        info->base = bar & ~0xFULL;
    }
}

/* ================================================================
 * PCI Bus Scanning
 * ================================================================ */

#define PCI_MAX_BUS_DEPTH   8

static void pci_scan_bus(uint8_t bus, int depth);

static void pci_add_device(struct pci_device *dev) {
    if (pci_device_tail) {
        pci_device_tail->next = dev;
    } else {
        pci_device_list = dev;
    }
    pci_device_tail = dev;
    dev->next = NULL;
}

static void pci_scan_function(uint8_t bus, uint8_t device, uint8_t function,
                              int depth) {
    uint16_t vendor_id = pci_read_config16(bus, device, function,
                                           PCI_CONFIG_VENDOR_ID);
    if (vendor_id == 0xFFFF) return;

    struct pci_device *dev = (struct pci_device *)kmalloc(sizeof(*dev));
    if (!dev) return;

    dev->vendor_id = vendor_id;
    dev->device_id = pci_read_config16(bus, device, function,
                                       PCI_CONFIG_DEVICE_ID);
    dev->class_code = pci_read_config8(bus, device, function,
                                       PCI_CONFIG_CLASS_CODE);
    dev->subclass   = pci_read_config8(bus, device, function,
                                       PCI_CONFIG_SUBCLASS);
    dev->prog_if    = pci_read_config8(bus, device, function,
                                       PCI_CONFIG_PROG_IF);
    dev->revision   = pci_read_config8(bus, device, function,
                                       PCI_CONFIG_REVISION_ID);
    dev->header_type = pci_read_config8(bus, device, function,
                                        PCI_CONFIG_HEADER_TYPE);
    dev->bus        = bus;
    dev->device     = device;
    dev->function   = function;
    dev->irq_line   = pci_read_config8(bus, device, function,
                                       PCI_CONFIG_IRQ_LINE);
    dev->irq_pin    = pci_read_config8(bus, device, function,
                                       PCI_CONFIG_IRQ_PIN);

    dev->subsystem_vendor = pci_read_config16(bus, device, function,
                                              PCI_CONFIG_SUBSYS_VENDOR);
    dev->subsystem_id     = pci_read_config16(bus, device, function,
                                              PCI_CONFIG_SUBSYS_ID);

    /*
     * FIXED (v4.6.0): RPT-§11.3 — only probe as many BARs as the header
     * type actually has.  On a type-1 (bridge) header the dwords at 0x18
     * and above are bus numbers / memory windows, and the size probe
     * (which writes 0xFFFFFFFF) would corrupt them.
     */
    uint8_t header = dev->header_type & 0x7F;
    int max_bars;
    switch (header) {
    case 0x00: max_bars = PCI_MAX_BARS; break;   /* normal device */
    case 0x01: max_bars = 2; break;              /* PCI-to-PCI bridge */
    case 0x02: max_bars = 1; break;              /* CardBus bridge */
    default:   max_bars = 0; break;
    }

    for (int i = 0; i < PCI_MAX_BARS; i++) {
        dev->bars[i] = 0;
        dev->bar_sizes[i] = 0;
        if (i >= max_bars) continue;

        uint8_t bar_offset = (uint8_t)(PCI_CONFIG_BAR0 + i * 4);
        uint32_t bar_low = pci_read_config32(bus, device, function, bar_offset);
        dev->bars[i] = bar_low;
        dev->bar_sizes[i] = pci_bar_size(bus, device, function, bar_offset);

        /* Check if this is a 64-bit memory BAR */
        if ((bar_low & 0x6) == 0x4 && i + 1 < max_bars) {
            /* 64-bit BAR: read upper 32 bits from next register */
            uint32_t bar_high = pci_read_config32(bus, device, function,
                                                  (uint8_t)(bar_offset + 4));
            dev->bars[i] |= ((uint64_t)bar_high << 32);
            /* Mark the next slot as consumed */
            i++;
            dev->bars[i] = 0;
            dev->bar_sizes[i] = 0;
        }
    }

    pci_add_device(dev);

    log_printf(LOG_LEVEL_INFO,
               "PCI: %02x:%02x.%x [%04x:%04x] class=%02x.%02x irq=%d\n",
               bus, device, function, dev->vendor_id, dev->device_id,
               dev->class_code, dev->subclass, dev->irq_line);

    /*
     * FIXED (v4.6.0): RPT-§11.3 — walk behind PCI-to-PCI bridges instead
     * of treating the bridge function numbers as bus numbers.  The old
     * code scanned buses 0..7 when the host controller was multifunction,
     * which is not what the PCI bridge architecture means.  Buses are
     * visited at most once and the recursion depth is bounded.
     */
    if (header == 0x01 && depth < PCI_MAX_BUS_DEPTH) {
        uint8_t secondary = pci_read_config8(bus, device, function,
                                             PCI_CONFIG_SECONDARY_BUS);
        uint8_t subordinate = pci_read_config8(bus, device, function,
                                               PCI_CONFIG_SUBORDINATE_BUS);
        if (secondary != bus && secondary != 0 &&
            pci_bus_visited[secondary] == 0 && secondary <= subordinate) {
            pci_bus_visited[secondary] = 1;
            pci_scan_bus(secondary, depth + 1);
        }
    }
}

static void pci_scan_device(uint8_t bus, uint8_t device, int depth) {
    uint16_t vendor = pci_read_config16(bus, device, 0, PCI_CONFIG_VENDOR_ID);
    if (vendor == 0xFFFF) return;

    pci_scan_function(bus, device, 0, depth);

    uint8_t header_type = pci_read_config8(bus, device, 0,
                                           PCI_CONFIG_HEADER_TYPE);
    if ((header_type & 0x80) != 0) {
        for (uint8_t func = 1; func < 8; func++) {
            uint16_t v = pci_read_config16(bus, device, func,
                                           PCI_CONFIG_VENDOR_ID);
            if (v != 0xFFFF) {
                pci_scan_function(bus, device, func, depth);
            }
        }
    }
}

static void pci_scan_bus(uint8_t bus, int depth) {
    for (uint8_t dev = 0; dev < 32; dev++) {
        pci_scan_device(bus, dev, depth);
    }
}

void pci_scan(void) {
    memset(pci_bus_visited, 0, sizeof(pci_bus_visited));
    pci_bus_visited[0] = 1;   /* bus 0 is always the root bus */
    pci_scan_bus(0, 0);

    log_printf(LOG_LEVEL_INFO, "PCI: scan complete\n");
}

void pci_init(void) {
    if (pci_initialized) return;
    pci_initialized = 1;

    log_printf(LOG_LEVEL_INFO, "PCI: initializing bus...\n");
    pci_scan();
}

/* ================================================================
 * Device Lookup
 * ================================================================ */

struct pci_device *pci_find_device(uint16_t vendor, uint16_t device) {
    struct pci_device *dev = pci_device_list;
    while (dev) {
        if (dev->vendor_id == vendor && dev->device_id == device) {
            return dev;
        }
        dev = dev->next;
    }
    return NULL;
}

struct pci_device *pci_find_by_class(uint8_t class_code, uint8_t subclass) {
    struct pci_device *dev = pci_device_list;
    while (dev) {
        if (dev->class_code == class_code && dev->subclass == subclass) {
            return dev;
        }
        dev = dev->next;
    }
    return NULL;
}

struct pci_device *pci_get_device_list(void) {
    return pci_device_list;
}

/* ================================================================
 * Device Control
 * ================================================================ */

void pci_enable_bus_mastering(struct pci_device *dev) {
    if (!dev) return;
    uint16_t cmd = pci_read_config16(dev->bus, dev->device, dev->function,
                                     PCI_CONFIG_COMMAND);
    cmd |= PCI_CMD_BUS_MASTER;
    pci_write_config16(dev->bus, dev->device, dev->function,
                       PCI_CONFIG_COMMAND, cmd);
    log_printf(LOG_LEVEL_DEBUG,
               "PCI: bus mastering enabled for %02x:%02x.%x\n",
               dev->bus, dev->device, dev->function);
}

/* ================================================================
 * Capability List
 * ================================================================ */

uint8_t pci_find_capability(struct pci_device *dev, uint8_t cap_id) {
    if (!dev) return 0;

    uint16_t status = pci_read_config16(dev->bus, dev->device, dev->function,
                                        PCI_CONFIG_STATUS);
    if (!(status & 0x0010)) return 0;  /* No capabilities list */

    uint8_t ptr = pci_read_config8(dev->bus, dev->device, dev->function,
                                   PCI_CONFIG_CAP_PTR);
    ptr &= 0xFC;

    int count = 0;
    while (ptr && count < 48) {
        uint8_t id = pci_read_config8(dev->bus, dev->device, dev->function,
                                      ptr);
        if (id == cap_id) return ptr;
        ptr = pci_read_config8(dev->bus, dev->device, dev->function,
                               ptr + 1);
        ptr &= 0xFC;
        count++;
    }

    return 0;
}

uint32_t pci_read_capability(struct pci_device *dev, uint8_t cap_offset,
                             uint8_t reg_offset) {
    if (!dev || !cap_offset) return 0;
    return pci_read_config32(dev->bus, dev->device, dev->function,
                             cap_offset + reg_offset);
}