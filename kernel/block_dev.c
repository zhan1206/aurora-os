/*
 * block_dev.c - Block device abstraction layer implementation
 */
#include "block_dev.h"
#include "mcs_lock.h"      /* spinlock_t primitives */
#include "sleep_mutex.h"     /* FIXED (v4.12.0): P1-20 / §8 #11 — blocking I/O slot */
#include "sched.h"         /* FIXED (v4.11.0): P1-20 — task_block_current */
#include "include/log.h"
#include "include/string.h"
#include "mem.h"
#include <stdint.h>

static struct block_device *block_dev_list = NULL;
/* NOTE: block_dev_list is only modified during boot-time device registration.
 * No runtime synchronization is needed since all block devices are registered
 * before the scheduler starts and no concurrent lookups occur during init. */

/*
 * FIXED (v4.6.0): RPT-§10.7 — request/complete paths had zero serialization:
 * drivers hand the request straight to the transport and busy-poll for the
 * completion in the caller's context, so two CPUs issuing I/O could race on
 * the virtqueue (avail->idx++) and consume each other's completions (wrong
 * data / descriptor corruption).  Serializing the wrapper layer makes one
 * device transaction atomic for every driver that does not implement its own
 * locking; the cost is one outstanding request per device, which this kernel
 * never exceeds anyway (single-request polled transports).
 *
 * FIXED (v4.11.0): P1-20 — that serialization was a SPINLOCK held across the
 * whole driver request/complete cycle.  The transport busy-polls (milliseconds
 * on a slow device, seconds in the driver timeout paths), so every other CPU
 * that needed block I/O burned its time spinning with the device transaction
 * outstanding.  It is now a BLOCKING mutex: a second I/O task parks in a wait
 * list, blocks in the scheduler (task_block_current/task_wakeup, the pipe.c
 * protocol) and is woken when the transaction completes.  This is the last
 * spinlock-over-I/O in the filesystem write path, so ext2's blocking
 * filesystem lock now really does keep the I/O off spinlocks.
 *
 * Callers must be in task context (they are: boot-time mount with no
 * contention, or syscall/kernel-task I/O); no caller holds a spinlock with
 * interrupts disabled across these wrappers.
 * ================================================================ */
/*
 * FIXED (v4.12.0): §8 #11 / P1-20 — the private blocking-mutex implementation
 * is gone; the device transaction slot is now a shared sleep_mutex_t
 * (kernel/sleep_mutex.h).  Two defects disappear with the copy:
 *
 *  1. FIFO starvation.  The old list was built by head insertion
 *     (w.next = block_dev_mutex_waiters) while its comment promised "wake the
 *     oldest waiter": a steady stream of arrivals pushed the veteran towards
 *     the tail of the chain, so under load a waiter could be overtaken
 *     indefinitely.  sleep_mutex_t enqueues at the tail and grants from the
 *     head.
 *  2. Spurious-wake accounting.  The old path re-queued a signalled waiter at
 *     the *head* on retry and could not distinguish "granted" from "already
 *     unlinked"; the shared implementation unlinks defensively and re-links
 *     in arrival order.
 *
 * The protocol itself (park in the list with task_block_current() while the
 * list lock is held, get ownership transferred by the unlocker through
 * task_wakeup()) is preserved exactly — it is what makes the wakeup
 * impossible to lose.
 */
static sleep_mutex_t block_dev_io_mutex = SLEEP_MUTEX_INIT("block_dev_io");

static inline void block_dev_io_lock(void) {
    sleep_mutex_lock(&block_dev_io_mutex);
}

static inline void block_dev_io_unlock(void) {
    sleep_mutex_unlock(&block_dev_io_mutex);
}

/*
 * FIXED (v4.6.0): RPT-§10.7 — validate the geometry a driver reports before
 * it enters the device list.  Previously any value (0, 3, 64K+1) was
 * accepted, so a driver or a corrupted probe could make the wrappers divide
 * by zero / truncate later.  We only accept power-of-two sector sizes in
 * [512, 65536] (the set every supported transport can produce) and a
 * non-zero capacity whose byte size is representable.
 */
static int bdev_geometry_valid(const struct block_device *bdev) {
    if (!bdev) return 0;
    uint32_t bs = bdev->block_size;
    if (bs < 512 || bs > 65536) return 0;
    if ((bs & (bs - 1)) != 0) return 0;
    if (bdev->total_sectors == 0) return 0;
    /* byte capacity must fit in 64 bits: total_sectors * block_size */
    if (bdev->total_sectors > UINT64_MAX / (uint64_t)bs) return 0;
    return 1;
}

int block_dev_register(struct block_device *bdev) {
    if (!bdev || !bdev->read) return -1;
    if (!bdev->name[0]) return -1;
    if (!bdev_geometry_valid(bdev)) {
        log_printf(LOG_LEVEL_ERR,
                   "block: refusing '%s': invalid geometry (block_size=%u sectors=%llu)\n",
                   bdev->name, bdev->block_size,
                   (unsigned long long)bdev->total_sectors);
        return -1;
    }

    /* FIXED (v4.6.0): RPT-§10.7 — reject duplicate registrations.  A second
     * device with an existing name would shadow the first in
     * block_dev_find() and leak/alias its storage. */
    for (struct block_device *it = block_dev_list; it; it = it->next) {
        if (strcmp(it->name, bdev->name) == 0) {
            log_printf(LOG_LEVEL_ERR,
                       "block: refusing duplicate device name '%s'\n", bdev->name);
            return -1;
        }
    }

    bdev->next = block_dev_list;
    block_dev_list = bdev;

    log_printf(LOG_LEVEL_INFO,
               "block: registered '%s' (%llu sectors of %u bytes)\n",
               bdev->name, (unsigned long long)bdev->total_sectors, bdev->block_size);
    return 0;
}

struct block_device *block_dev_find(const char *name) {
    if (!name) return NULL;
    struct block_device *bdev = block_dev_list;
    while (bdev) {
        if (strcmp(bdev->name, name) == 0) return bdev;
        bdev = bdev->next;
    }
    return NULL;
}

/*
 * FIXED (v4.6.0): RPT-§10.7 — shared argument validation for the wrapper
 * layer.  Returns 0 if the request is fully inside the device and the
 * caller-provided buffer is large enough, otherwise -1.  All arithmetic is
 * widened to 64 bits so that no caller-supplied product can wrap; this is
 * exactly the class of bug (§4.11/§10.5) that let a malformed image turn
 * count*block_size into a small number.
 */
static int bdev_check_request(struct block_device *bdev, const void *buf,
                              int has_cb, uint64_t sector, int count,
                              size_t len) {
    if (!bdev || !has_cb || !buf) return -1;
    if (!bdev_geometry_valid(bdev)) return -1;
    if (count <= 0) return -1;
    if (sector > bdev->total_sectors) return -1;
    uint64_t n = (uint64_t)count;
    if (n > bdev->total_sectors - sector) return -1;
    /* count * block_size must be representable in size_t */
    if (n > (uint64_t)(SIZE_MAX / (size_t)bdev->block_size)) return -1;
    size_t need = (size_t)n * (size_t)bdev->block_size;
    if (len < need) return -1;
    return 0;
}

int block_dev_read(struct block_device *bdev, void *buf, uint64_t sector,
                   int count, size_t len) {
    if (bdev_check_request(bdev, buf, bdev && bdev->read != NULL,
                           sector, count, len) < 0) return -1;
    /* FIXED (v4.4.4): P2-12 — pass bdev to driver callback */
    /* FIXED (v4.11.0): P1-20 — blocking mutex instead of a spinlock across
     * the polled device transaction (see the comment at the top). */
    block_dev_io_lock();
    int rc = bdev->read(bdev, buf, sector, count);
    block_dev_io_unlock();
    return rc;
}

int block_dev_write(struct block_device *bdev, const void *buf,
                    uint64_t sector, int count, size_t len) {
    if (bdev_check_request(bdev, buf, bdev && bdev->write != NULL,
                           sector, count, len) < 0) return -1;
    /* FIXED (v4.4.4): P2-12 — pass bdev to driver callback */
    /* FIXED (v4.11.0): P1-20 — see block_dev_read(). */
    block_dev_io_lock();
    int rc = bdev->write(bdev, buf, sector, count);
    block_dev_io_unlock();
    return rc;
}
