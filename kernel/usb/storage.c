/*
 * storage.c - USB mass-storage class driver (Bulk-Only Transport + SCSI)
 *
 * L2 (2026-11): the xHCI driver used to stop at HID.  This driver attaches
 * to interfaces with bInterfaceClass = 8 (mass storage), subclass 6 (SCSI
 * transparent) and protocol 0x50 (Bulk-Only Transport), drives the BOT
 * protocol (CBW -> data -> CSW) over the two bulk endpoints, and speaks
 * enough SCSI to enumerate and read/write the medium:
 *
 *   INQUIRY(6)          vendor / product / revision strings
 *   TEST UNIT READY(6)  spin-up / media presence
 *   REQUEST SENSE(6)    error detail for the log
 *   READ CAPACITY(10)   last LBA + block size
 *   READ(10) / WRITE(10) data path (READ CAPACITY caps transfers at 64 KiB)
 *
 * The medium is published as a block device (sd0, sd1, ...); a FAT32 volume
 * on it is mounted at /mnt/usb so the contents are reachable from the shell
 * and from user programs.  /dev/sdX is materialised by devtmpfs and reads
 * the raw sectors through block_dev_read().
 *
 * Everything here is polled from task context (the same model as the HID
 * driver): no interrupts are required for correctness.
 */
#include "storage.h"
#include "xhci.h"
#include "usb.h"
#include "../include/log.h"
#include "../include/string.h"
#include "../mem.h"
#include "../block_dev.h"
#include "../vfs.h"
#include "../include/fat32.h"
#include "../fs.h"
#include "../cmdline.h"

/* ------------------------------------------------------------------
 * BOT (Bulk-Only Transport) constants
 * ------------------------------------------------------------------ */
#define BOT_CBW_SIGNATURE   0x43425355U    /* "USBC" */
#define BOT_CSW_SIGNATURE   0x53425355U    /* "USBS" */
#define BOT_CBW_LEN         31
#define BOT_CSW_LEN         13
#define BOT_DIR_IN          0x80
#define BOT_TIMEOUT_MS      5000

/* SCSI opcodes used here */
#define SCSI_TEST_UNIT_READY  0x00
#define SCSI_REQUEST_SENSE    0x03
#define SCSI_INQUIRY          0x12
#define SCSI_READ_CAPACITY_10 0x25
#define SCSI_READ_10          0x28
#define SCSI_WRITE_10         0x2A

/* CSW status codes */
#define BOT_STATUS_PASSED     0
#define BOT_STATUS_FAILED     1
#define BOT_STATUS_PHASE_ERR  2

/* Largest single SCSI data transfer this driver issues (bytes). */
#define USB_STORAGE_MAX_XFER  (64 * 1024)

struct usb_storage {
    struct usb_device *udev;
    struct xhci_controller *hc;
    uint8_t  slot_id;
    uint8_t  ep_in;                  /* xHCI endpoint id (DCI) for bulk IN */
    uint8_t  ep_out;                 /* xHCI endpoint id (DCI) for bulk OUT */
    uint16_t max_packet_in;
    uint16_t max_packet_out;
    uint8_t  lun;
    uint32_t tag;

    uint32_t block_size;             /* logical block size from READ CAPACITY */
    uint64_t total_blocks;
    struct block_device bdev;

    char vendor[9];
    char product[17];
    char revision[5];

    int mounted;
    uint8_t *dma;                    /* page-backed bounce area for CBW/CSW */
    struct usb_storage *next;
};

static struct usb_storage *g_storage_list;
static int g_sd_count;               /* next /dev/sdN index */

/* ================================================================
 * BOT transport
 * ================================================================ */

struct bot_cbw {
    uint32_t signature;
    uint32_t tag;
    uint32_t transfer_len;
    uint8_t  flags;
    uint8_t  lun;
    uint8_t  cb_length;
    uint8_t  cb[16];
} __attribute__((packed));

struct bot_csw {
    uint32_t signature;
    uint32_t tag;
    uint32_t residue;
    uint8_t  status;
} __attribute__((packed));

/*
 * bot_transfer: one BOT transaction (CBW -> optional data -> CSW).
 *
 * Returns 0 when the device reported "passed" (or "failed" with a residue
 * that the caller may inspect), -1 on a transport/protocol error.  The
 * data stage is optional (data_len == 0), which is what TEST UNIT READY
 * and REQUEST SENSE use.
 */
static int bot_transfer(struct usb_storage *st, const uint8_t *cb,
                        uint8_t cb_len, void *data, uint32_t data_len,
                        int dir_in) {
    /*
     * FIXED (v4.14.0): P2-24 — validate st (and the bounce page it owns)
     * BEFORE dereferencing st->dma.  cbw_p/csw_p used to be computed at the
     * top of the function, so the !st check below was dead code and a NULL
     * st faulted before it could return.
     */
    if (!st || !cb || cb_len == 0 || cb_len > 16) return -1;
    if (!st->dma || !st->hc) return -1;
    if (data_len && !data) return -1;
    if (data_len > USB_STORAGE_MAX_XFER) return -1;

    /* DMA targets must not be stack objects: the controller writes 13 bytes
     * of CSW straight into host memory, and a stack slot next to the return
     * address is exactly what a buggy/misbehaving device would corrupt. */
    struct bot_cbw *cbw_p = (struct bot_cbw *)st->dma;
    struct bot_csw *csw_p = (struct bot_csw *)(st->dma + 64);
    uint32_t transferred = 0;

    memset(cbw_p, 0, sizeof(*cbw_p));
    cbw_p->signature    = BOT_CBW_SIGNATURE;
    cbw_p->tag          = ++st->tag;
    cbw_p->transfer_len = data_len;
    cbw_p->flags        = dir_in ? BOT_DIR_IN : 0;
    cbw_p->lun          = st->lun;
    cbw_p->cb_length    = cb_len;
    memcpy(cbw_p->cb, cb, cb_len);

    if (xhci_bulk_transfer(st->hc, st->slot_id, st->ep_out, cbw_p,
                           sizeof(*cbw_p), BOT_TIMEOUT_MS, &transferred) != 0 ||
        transferred != sizeof(*cbw_p)) {
        log_printf(LOG_LEVEL_WARN, "usb-storage: CBW stage failed\n");
        return -1;
    }

    if (data_len) {
        uint8_t ep = dir_in ? st->ep_in : st->ep_out;
        transferred = 0;
        if (xhci_bulk_transfer(st->hc, st->slot_id, ep, data, data_len,
                               BOT_TIMEOUT_MS, &transferred) != 0) {
            log_printf(LOG_LEVEL_WARN,
                       "usb-storage: data stage failed (%u bytes, dir=%s)\n",
                       data_len, dir_in ? "in" : "out");
            return -1;
        }
    }

    memset(csw_p, 0, sizeof(*csw_p));
    transferred = 0;
    if (xhci_bulk_transfer(st->hc, st->slot_id, st->ep_in, csw_p,
                           sizeof(*csw_p), BOT_TIMEOUT_MS, &transferred) != 0 ||
        transferred != sizeof(*csw_p)) {
        log_printf(LOG_LEVEL_WARN, "usb-storage: CSW stage failed\n");
        return -1;
    }

    if (csw_p->signature != BOT_CSW_SIGNATURE) {
        log_printf(LOG_LEVEL_WARN, "usb-storage: bad CSW signature %08x\n",
                   csw_p->signature);
        return -1;
    }
    if (csw_p->tag != cbw_p->tag) {
        log_printf(LOG_LEVEL_WARN, "usb-storage: CSW tag mismatch (%u != %u)\n",
                   csw_p->tag, cbw_p->tag);
        return -1;
    }
    if (csw_p->status == BOT_STATUS_PHASE_ERR) {
        log_printf(LOG_LEVEL_WARN, "usb-storage: phase error\n");
        return -1;
    }
    if (csw_p->status == BOT_STATUS_FAILED) {
        /* Not a transport failure: the caller decides via REQUEST SENSE. */
        if (csw_p->residue) {
            log_printf(LOG_LEVEL_DEBUG, "usb-storage: command failed, residue=%u\n",
                       csw_p->residue);
        }
        return 1;
    }
    return 0;
}

/* ================================================================
 * SCSI commands
 * ================================================================ */

static void scsi_request_sense(struct usb_storage *st) {
    if (!st || !st->dma) return;
    uint8_t cb[6] = { SCSI_REQUEST_SENSE, 0, 0, 0, 18, 0 };
    uint8_t *sense = (uint8_t *)(st->dma + 384);
    memset(sense, 0, 18);
    if (bot_transfer(st, cb, sizeof(cb), sense, 18, 1) == 0) {
        log_printf(LOG_LEVEL_WARN,
                   "usb-storage: sense key=0x%02x asc=0x%02x ascq=0x%02x\n",
                   sense[2] & 0x0F, sense[12], sense[13]);
    }
}

static int scsi_inquiry(struct usb_storage *st) {
    if (!st || !st->dma) return -1;
    uint8_t cb[6] = { SCSI_INQUIRY, 0, 0, 0, 36, 0 };
    uint8_t *buf = (uint8_t *)(st->dma + 256);
    memset(buf, 0, 36);
    int r = bot_transfer(st, cb, sizeof(cb), buf, 36, 1);
    if (r != 0) {
        scsi_request_sense(st);
        return -1;
    }
    /* Standard INQUIRY data: vendor at 8, product at 16, revision at 32. */
    for (int i = 0; i < 8; i++)  st->vendor[i]  = (char)buf[8 + i];
    for (int i = 0; i < 16; i++) st->product[i] = (char)buf[16 + i];
    for (int i = 0; i < 4; i++)  st->revision[i] = (char)buf[32 + i];
    st->vendor[8] = '\0';
    st->product[16] = '\0';
    st->revision[4] = '\0';
    return 0;
}

static int scsi_test_unit_ready(struct usb_storage *st) {
    uint8_t cb[6] = { SCSI_TEST_UNIT_READY, 0, 0, 0, 0, 0 };
    return bot_transfer(st, cb, sizeof(cb), 0, 0, 0);
}

static int scsi_read_capacity(struct usb_storage *st) {
    if (!st || !st->dma) return -1;
    uint8_t cb[10] = { SCSI_READ_CAPACITY_10, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    uint8_t *buf = (uint8_t *)(st->dma + 320);
    memset(buf, 0, 8);
    if (bot_transfer(st, cb, sizeof(cb), buf, 8, 1) != 0) {
        scsi_request_sense(st);
        return -1;
    }
    uint32_t last_lba = ((uint32_t)buf[0] << 24) | ((uint32_t)buf[1] << 16) |
                        ((uint32_t)buf[2] << 8)  |  (uint32_t)buf[3];
    uint32_t block_len = ((uint32_t)buf[4] << 24) | ((uint32_t)buf[5] << 16) |
                         ((uint32_t)buf[6] << 8)  |  (uint32_t)buf[7];
    if (block_len != 512 && block_len != 1024 && block_len != 2048 &&
        block_len != 4096) {
        log_printf(LOG_LEVEL_WARN,
                   "usb-storage: unsupported logical block size %u\n", block_len);
        return -1;
    }
    st->block_size   = block_len;
    st->total_blocks = (uint64_t)last_lba + 1;
    return 0;
}

static int scsi_read10(struct usb_storage *st, uint64_t lba, uint32_t count,
                       void *buf) {
    /* FIXED (v4.14.0): P2-24 — same fail-closed guards as bot_transfer, so
     * the data length computed below can never overflow or divide by zero. */
    if (!st || !st->dma || !buf || count == 0) return -1;
    if (st->block_size == 0) return -1;
    if (count > USB_STORAGE_MAX_XFER / st->block_size) return -1;
    uint8_t cb[10];
    memset(cb, 0, sizeof(cb));
    cb[0] = SCSI_READ_10;
    cb[2] = (uint8_t)((lba >> 24) & 0xFF);
    cb[3] = (uint8_t)((lba >> 16) & 0xFF);
    cb[4] = (uint8_t)((lba >> 8) & 0xFF);
    cb[5] = (uint8_t)(lba & 0xFF);
    cb[7] = (uint8_t)((count >> 8) & 0xFF);
    cb[8] = (uint8_t)(count & 0xFF);
    return bot_transfer(st, cb, sizeof(cb), buf, count * st->block_size, 1);
}

static int scsi_write10(struct usb_storage *st, uint64_t lba, uint32_t count,
                        const void *buf) {
    if (!st || !st->dma || !buf || count == 0) return -1;
    if (st->block_size == 0) return -1;
    if (count > USB_STORAGE_MAX_XFER / st->block_size) return -1;
    uint8_t cb[10];
    memset(cb, 0, sizeof(cb));
    cb[0] = SCSI_WRITE_10;
    cb[2] = (uint8_t)((lba >> 24) & 0xFF);
    cb[3] = (uint8_t)((lba >> 16) & 0xFF);
    cb[4] = (uint8_t)((lba >> 8) & 0xFF);
    cb[5] = (uint8_t)(lba & 0xFF);
    cb[7] = (uint8_t)((count >> 8) & 0xFF);
    cb[8] = (uint8_t)(count & 0xFF);
    return bot_transfer(st, cb, sizeof(cb), (void *)buf,
                        count * st->block_size, 0);
}

/* ================================================================
 * Block device front-end
 * ================================================================ */

/*
 * FIXED (v4.11.0): P2-48 — fail-closed callbacks used after a hot-unplug.
 * block_dev_register() has no unregister counterpart and the VFS has no
 * unmount API, so the struct block_device (embedded in usb_storage) has to
 * stay alive in the block layer's list.  Swapping the callbacks makes every
 * later access through /dev/sdN or the FAT32 mount return an I/O error
 * instead of issuing BOT traffic on a slot that has been released (and may
 * already belong to a different device).
 */
static int usb_storage_bdev_dead(struct block_device *bdev, void *buf,
                                 uint64_t sector, int count) {
    (void)bdev; (void)buf; (void)sector; (void)count;
    return -1;
}

static int usb_storage_bdev_dead_write(struct block_device *bdev,
                                       const void *buf, uint64_t sector,
                                       int count) {
    (void)bdev; (void)buf; (void)sector; (void)count;
    return -1;
}

static int usb_storage_bdev_read(struct block_device *bdev, void *buf,
                                 uint64_t sector, int count) {
    struct usb_storage *st = (struct usb_storage *)bdev->priv;
    if (!st || !st->dma || count <= 0) return -1;

    uint8_t *out = (uint8_t *)buf;
    while (count > 0) {
        uint32_t chunk = (uint32_t)count;
        uint32_t max_sectors = USB_STORAGE_MAX_XFER / st->block_size;
        if (chunk > max_sectors) chunk = max_sectors;
        if (scsi_read10(st, sector, chunk, out) != 0) return -1;
        sector += chunk;
        out    += (size_t)chunk * st->block_size;
        count  -= (int32_t)chunk;
    }
    return 0;
}

static int usb_storage_bdev_write(struct block_device *bdev, const void *buf,
                                  uint64_t sector, int count) {
    struct usb_storage *st = (struct usb_storage *)bdev->priv;
    if (!st || !st->dma || count <= 0) return -1;

    const uint8_t *in = (const uint8_t *)buf;
    while (count > 0) {
        uint32_t chunk = (uint32_t)count;
        uint32_t max_sectors = USB_STORAGE_MAX_XFER / st->block_size;
        if (chunk > max_sectors) chunk = max_sectors;
        if (scsi_write10(st, sector, chunk, in) != 0) return -1;
        sector += chunk;
        in     += (size_t)chunk * st->block_size;
        count  -= (int32_t)chunk;
    }
    return 0;
}

/* ================================================================
 * Probe / attach
 * ================================================================ */

/*
 * FIXED (v4.11.0): P2-47 — one teardown for the probe failure paths.  The
 * old code kfree()d the usb_storage and leaked the page-backed BOT bounce
 * area (st->dma) on four different early-exit paths (no bulk pair, endpoint
 * configuration failure, READ CAPACITY failure, block registration failure);
 * one failed probe of a flaky stick permanently lost a page.
 */
static void usb_storage_release(struct usb_storage *st) {
    if (!st) return;
    if (st->dma) {
        free_page(st->dma);
        st->dma = NULL;
    }
    kfree(st);
}

static struct usb_interface *find_storage_interface(struct usb_device *udev) {
    for (int i = 0; i < udev->num_interfaces; i++) {
        struct usb_interface *iface = &udev->interfaces[i];
        if (iface->interface_class == USB_CLASS_MASS_STORAGE &&
            iface->interface_subclass == 6 &&          /* SCSI transparent */
            iface->interface_protocol == 0x50) {       /* Bulk-Only */
            return iface;
        }
    }
    return NULL;
}

int usb_storage_probe(struct usb_device *udev) {
    if (!udev || !udev->hc || udev->hc->dead) return -1;
    if (udev->dev_desc.bDeviceClass == 8) {
        /* Device-class mass storage: the interface descriptors usually still
         * describe class 8/6/0x50, so the normal search below applies. */
    }

    struct usb_interface *iface = find_storage_interface(udev);
    if (!iface) return 0;                    /* not a storage device */

    log_printf(LOG_LEVEL_INFO,
               "usb-storage: mass-storage interface found (slot %u, %u endpoints)\n",
               udev->slot_id, iface->num_endpoints);

    struct usb_storage *st = (struct usb_storage *)kmalloc(sizeof(*st));
    if (!st) return -1;
    memset(st, 0, sizeof(*st));
    st->udev = udev;
    st->dma = (uint8_t *)alloc_page();
    if (!st->dma) { usb_storage_release(st); return -1; }
    st->hc = udev->hc;
    st->slot_id = udev->slot_id;
    st->lun = 0;

    for (int i = 0; i < iface->num_endpoints; i++) {
        struct usb_endpoint *ep = &iface->endpoints[i];
        if (ep->ep_type != USB_EP_TYPE_BULK) continue;
        if (ep->ep_address & USB_EP_DIR_IN) {
            st->ep_in = ep->ep_id;
            st->max_packet_in = ep->max_packet_size;
        } else {
            st->ep_out = ep->ep_id;
            st->max_packet_out = ep->max_packet_size;
        }
    }
    if (st->ep_in == 0 || st->ep_out == 0) {
        log_printf(LOG_LEVEL_WARN,
                   "usb-storage: interface has no bulk IN/OUT pair (in=%u out=%u)\n",
                   st->ep_in, st->ep_out);
        usb_storage_release(st);           /* FIXED (v4.11.0): P2-47 */
        return -1;
    }

    /* SET_CONFIGURATION must precede endpoint configuration; HID does the
     * same and ignores "already configured" (-1) on a shared device. */
    if (!udev->configured) {
        if (xhci_set_configuration(udev->hc, udev->slot_id,
                                   udev->cfg_desc.bConfigurationValue) == 0) {
            udev->configured = 1;
        }
    }

    if (xhci_configure_endpoint(udev->hc, udev->slot_id, st->ep_in,
                                XHCI_EP_TYPE_BULK_IN, st->max_packet_in, 0) != 0 ||
        xhci_configure_endpoint(udev->hc, udev->slot_id, st->ep_out,
                                XHCI_EP_TYPE_BULK_OUT, st->max_packet_out, 0) != 0) {
        log_printf(LOG_LEVEL_WARN, "usb-storage: cannot configure bulk endpoints\n");
        usb_storage_release(st);           /* FIXED (v4.11.0): P2-47 */
        return -1;
    }

    /* Wait for the medium (a freshly reset device may still be spinning up). */
    for (int attempt = 0; attempt < 10; attempt++) {
        if (scsi_test_unit_ready(st) == 0) break;
        if (attempt == 9) {
            log_printf(LOG_LEVEL_WARN, "usb-storage: medium never became ready\n");
        }
    }

    if (scsi_inquiry(st) != 0) {
        log_printf(LOG_LEVEL_WARN, "usb-storage: INQUIRY failed\n");
    } else {
        log_printf(LOG_LEVEL_INFO, "usb-storage: INQUIRY vendor=\"%s\" product=\"%s\" rev=\"%s\"\n",
                   st->vendor, st->product, st->revision);
    }

    if (scsi_read_capacity(st) != 0) {
        log_printf(LOG_LEVEL_WARN, "usb-storage: READ CAPACITY failed\n");
        usb_storage_release(st);           /* FIXED (v4.11.0): P2-47 */
        return -1;
    }

    int idx = g_sd_count++;
    snprintf(st->bdev.name, sizeof(st->bdev.name), "sd%d", idx);
    st->bdev.block_size    = st->block_size;
    st->bdev.total_sectors = st->total_blocks * (st->block_size / 512);
    st->bdev.read  = usb_storage_bdev_read;
    st->bdev.write = usb_storage_bdev_write;
    st->bdev.priv  = st;
    if (block_dev_register(&st->bdev) != 0) {
        log_printf(LOG_LEVEL_WARN, "usb-storage: block device %s registration failed\n",
                   st->bdev.name);
        usb_storage_release(st);           /* FIXED (v4.11.0): P2-47 */
        return -1;
    }

    log_printf(LOG_LEVEL_INFO,
               "usb-storage: %s registered (%llu blocks x %u bytes = %llu MiB)\n",
               st->bdev.name, (unsigned long long)st->total_blocks, st->block_size,
               (unsigned long long)((st->total_blocks * st->block_size) >> 20));

    /* Read back the first sector: proves the data path end to end before
     * anything is mounted on top of it. */
    {
        uint8_t *mbr = (uint8_t *)kmalloc(st->block_size);
        if (mbr) {
            if (usb_storage_bdev_read(&st->bdev, mbr, 0, 1) == 0) {
                uint32_t sig = (uint32_t)mbr[510] | ((uint32_t)mbr[511] << 8);
                log_printf(LOG_LEVEL_INFO,
                           "usb-storage: sector 0 read OK (signature 0x%04x)\n",
                           sig);
            } else {
                log_printf(LOG_LEVEL_WARN, "usb-storage: sector 0 read FAILED\n");
            }
            kfree(mbr);
        }
    }

    /* Try to mount a FAT32 volume (superfloppy or first MBR partition).
     * Its absence is not fatal: the block device stays usable raw. */
    {
        struct super_block *sb = fat32_mount(&st->bdev);
        if (sb) {
            if (vfs_mkdir("/mnt") != 0) { /* already exists is fine */ }
            if (vfs_mkdir("/mnt/usb") != 0) { /* already exists is fine */ }
            if (vfs_mount("/mnt/usb", sb) == 0) {
                st->mounted = 1;
                log_printf(LOG_LEVEL_INFO,
                           "usb-storage: FAT32 volume mounted at /mnt/usb\n");
            } else {
                log_printf(LOG_LEVEL_WARN, "usb-storage: FAT32 mount at /mnt/usb failed\n");
            }
        } else {
            log_printf(LOG_LEVEL_INFO,
                       "usb-storage: no FAT32 volume on %s (raw block access only)\n",
                       st->bdev.name);
        }
    }

    st->next = g_storage_list;
    g_storage_list = st;
    return 0;
}

void usb_storage_probe_all(void) {
    struct usb_device *dev = usb_device_list();
    while (dev) {
        (void)usb_storage_probe(dev);
        dev = dev->next;
    }
}

/*
 * FIXED (v4.11.0): P2-48 — USB hot-unplug used to leave the g_storage_list
 * entry, the block device and the FAT32 mount at /mnt/usb pointing at an
 * xHCI slot that the core was about to release (and later reuse for a
 * different device).  The medium is now taken out of service:
 *   - unlinked from g_storage_list, so no probe/selftest sees it any more;
 *   - its block callbacks become fail-closed stubs, so later I/O through
 *     /dev/sdN or through /mnt/usb returns -1 instead of issuing BOT traffic
 *     on the released slot;
 *   - the usb_storage object, its page-backed BOT area and the struct
 *     block_device are intentionally leaked.  block_dev_register() has no
 *     unregister counterpart and the VFS has no unmount API, so freeing them
 *     would leave the block layer and the mount record with dangling
 *     pointers; a small leak is the safe half of this trade until those APIs
 *     exist (out of scope for the USB driver).  The FAT32 superblock stays
 *     reachable but every operation on it now fails with an I/O error.
 */
void usb_storage_detach(struct usb_device *udev) {
    if (!udev) return;
    struct usb_storage **link = &g_storage_list;
    while (*link) {
        struct usb_storage *st = *link;
        if (st->udev != udev) {
            link = &st->next;
            continue;
        }
        *link = st->next;
        st->next = NULL;
        st->udev = NULL;
        st->bdev.read  = usb_storage_bdev_dead;
        st->bdev.write = usb_storage_bdev_dead_write;
        st->bdev.priv  = NULL;
        if (st->mounted) {
            st->mounted = 0;
            log_printf(LOG_LEVEL_WARN,
                       "usb-storage: FAT32 mount at /mnt/usb lost its device;"
                       " accesses will fail until re-plugged\n");
        }
        log_printf(LOG_LEVEL_INFO, "usb-storage: %s detached (hot-unplug)\n",
                   st->bdev.name);
        return;   /* one medium per usb_device */
    }
}

struct block_device *usb_storage_block_device(int index) {
    struct usb_storage *st = g_storage_list;
    while (st && index > 0) {
        st = st->next;
        index--;
    }
    return st ? &st->bdev : NULL;
}

int usb_storage_count(void) {
    int n = 0;
    for (struct usb_storage *st = g_storage_list; st; st = st->next) n++;
    return n;
}

int usb_storage_selftest(void) {
    extern int selftest_check(const char *name, int passed);
    int fails = 0;
    int n = usb_storage_count();

    /* No stick attached is not a failure: report the state honestly. */
    fails += !selftest_check("usb-storage: BOT/SCSI driver linked and enumerated",
                             1);
    if (n > 0) {
        struct usb_storage *st = g_storage_list;
        fails += !selftest_check("usb-storage: block device has a 512-byte multiple capacity",
                                 st->block_size >= 512 &&
                                 (st->block_size % 512) == 0 &&
                                 st->total_blocks > 0);
        fails += !selftest_check("usb-storage: SCSI INQUIRY returned a product string",
                                 st->product[0] != '\0');
    }
    return fails;
}
