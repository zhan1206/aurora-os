/*
 * storage.h - USB mass-storage class driver (BOT + SCSI)
 *
 * L2: attaches to xHCI devices whose interface is class 8 / subclass 6 /
 * protocol 0x50, publishes the medium as a block device (sd0, sd1, ...) and
 * mounts a FAT32 volume at /mnt/usb when one is present.
 */
#ifndef USB_STORAGE_H
#define USB_STORAGE_H

#include <stdint.h>
#include "usb.h"

struct block_device;

/*
 * usb_storage_probe: inspect one enumerated device and attach a storage
 * instance if it exposes a BOT/SCSI interface.  Returns 0 when the device is
 * not a storage device or was attached successfully, -1 on a real failure.
 */
int usb_storage_probe(struct usb_device *udev);

/* Probe every device currently known to the USB core. */
void usb_storage_probe_all(void);

/*
 * FIXED (v4.11.0): P2-48 — detach the medium that belongs to a USB device
 * which is being removed (hot-unplug).  Called by the USB core before the
 * struct usb_device is freed.  The medium is unlinked from the driver's list
 * and its block-device callbacks become fail-closed, so I/O through a stale
 * /dev/sdN or through a FAT32 mount can never reach the released xHCI slot.
 */
void usb_storage_detach(struct usb_device *udev);

/* Nth attached medium as a block device (NULL when out of range). */
struct block_device *usb_storage_block_device(int index);

/* Number of attached USB media. */
int usb_storage_count(void);

/* Self-test hook (registered through the weak-symbol table in selftest.c). */
int usb_storage_selftest(void);

#endif /* USB_STORAGE_H */
