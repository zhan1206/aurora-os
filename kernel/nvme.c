/*
 * nvme.c - NVMe Controller Driver Implementation
 *
 * Implements PCI enumeration, controller initialization, namespace
 * identification, I/O queue creation, and block read/write operations
 * using PRP lists. Integrates with the block device abstraction layer.
 */
#include "nvme.h"
#include "pci.h"
#include "block_dev.h"
#include "include/log.h"
#include "include/string.h"
#include "include/errno.h"
#include "mem.h"
#include "smp.h"
#include "pagetable.h"   /* FIXED (v4.11.0): P2-44 — KERNEL_PHYS_MAX */
#include <stdint.h>

/* Forward declarations for the wall-clock helpers used by the command gate
 * below; they are defined further down with the rest of the timeout code. */
static inline uint64_t nvme_rdtsc(void);
static uint32_t nvme_timeout_ms(struct nvme_controller *ctrl);
static int nvme_deadline_expired(uint64_t start_tsc, uint32_t timeout_ms);
/* FIXED (v4.14.0): P1-6 — timeout fence (defined after nvme_wait_csts()). */
static int nvme_controller_fence(struct nvme_controller *ctrl);

/* ================================================================
 * NVMe Device List
 * ================================================================ */
static struct nvme_controller *nvme_ctrl_list = NULL;

/* ================================================================
 * Command serialization gate
 *
 * FIXED (v4.11.0): P1-26 — the admin and I/O paths used to hold cmd_lock
 * with interrupts disabled across the whole submit/poll/free sequence, so a
 * slow or wedged controller blocked that CPU for up to 30 s with IF=0 (no
 * timer ticks, no keyboard) and made every other CPU spin on cmd_lock with
 * its own interrupts disabled.
 *
 * The queue pair still needs a single owner: the SQ tail/head bookkeeping
 * and the CID-matched completion reaping are not multi-consumer safe (two
 * waiters would consume and discard each other's completion entries).  That
 * ownership now lives in this small per-controller gate: cmd_lock protects
 * only the "busy" flag for a few instructions, and the submit/wait runs with
 * interrupts in their normal state, so the waiting caller is preemptible and
 * a timer tick can always run.  The failed-device discipline is unchanged:
 * on a command timeout the controller is marked dead and the DMA buffers are
 * leaked instead of freed.
 *
 * The table lives here (rather than as a struct nvme_controller field)
 * because nvme.h is frozen for this repair round; controllers are static
 * after probe, so a pointer-keyed slot is stable.
 * ================================================================ */
#define NVME_MAX_CONTROLLERS 8

struct nvme_cmd_gate {
    struct nvme_controller *ctrl;    /* NULL = free slot */
    spinlock_t              lock;    /* protects busy/owner (held briefly) */
    volatile int            busy;    /* 1 = a caller owns the command pair */
    void                   *owner;   /* execution context that owns it */
};

static struct nvme_cmd_gate nvme_cmd_gates[NVME_MAX_CONTROLLERS];
static spinlock_t nvme_cmd_gates_lock = {0};

static int nvme_cmd_gate_register(struct nvme_controller *ctrl) {
    uint64_t flags = spin_lock_irqsave_ex(&nvme_cmd_gates_lock);
    for (int i = 0; i < NVME_MAX_CONTROLLERS; i++) {
        if (!nvme_cmd_gates[i].ctrl) {
            spin_init(&nvme_cmd_gates[i].lock);
            nvme_cmd_gates[i].busy  = 0;
            nvme_cmd_gates[i].owner = NULL;
            nvme_cmd_gates[i].ctrl  = ctrl;
            spin_unlock_irqrestore_ex(&nvme_cmd_gates_lock, flags);
            return 0;
        }
    }
    spin_unlock_irqrestore_ex(&nvme_cmd_gates_lock, flags);
    return -ENOMEM;
}

static void nvme_cmd_gate_unregister(struct nvme_controller *ctrl) {
    if (!ctrl) return;
    uint64_t flags = spin_lock_irqsave_ex(&nvme_cmd_gates_lock);
    for (int i = 0; i < NVME_MAX_CONTROLLERS; i++) {
        if (nvme_cmd_gates[i].ctrl == ctrl) {
            nvme_cmd_gates[i].ctrl  = NULL;
            nvme_cmd_gates[i].busy  = 0;
            nvme_cmd_gates[i].owner = NULL;
            break;
        }
    }
    spin_unlock_irqrestore_ex(&nvme_cmd_gates_lock, flags);
}

static struct nvme_cmd_gate *nvme_cmd_gate_find(struct nvme_controller *ctrl) {
    for (int i = 0; i < NVME_MAX_CONTROLLERS; i++) {
        if (nvme_cmd_gates[i].ctrl == ctrl) return &nvme_cmd_gates[i];
    }
    return NULL;
}

/* Wait for exclusive ownership of the queue pair.  Unlike the old
 * cmd_lock hold, the wait has interrupts in their normal state, so a
 * preempted owner is guaranteed to run again.  The budget is twice the
 * controller's own command timeout, after which the caller fails instead
 * of wedging (the gate itself never marks the controller dead). */
static int nvme_cmd_gate_acquire(struct nvme_controller *ctrl,
                                 struct nvme_cmd_gate **gate_out) {
    struct nvme_cmd_gate *g = nvme_cmd_gate_find(ctrl);
    if (!g) return -EIO;
    if (gate_out) *gate_out = NULL;

    void *me = mcs_current_owner(mcs_lock_cpu_id());
    uint64_t start = nvme_rdtsc();
    uint32_t budget = nvme_timeout_ms(ctrl);
    budget = (budget > 0x7FFFFFFFU) ? 0xFFFFFFFFU : budget * 2U;

    for (;;) {
        uint64_t flags = spin_lock_irqsave_ex(&g->lock);
        if (!g->busy) {
            if (ctrl->dead) {
                spin_unlock_irqrestore_ex(&g->lock, flags);
                return -EIO;
            }
            g->busy  = 1;
            g->owner = me;
            spin_unlock_irqrestore_ex(&g->lock, flags);
            if (gate_out) *gate_out = g;
            return 0;
        }
        int reentrant = (me != NULL && g->owner == me);
        int dead = ctrl->dead;
        spin_unlock_irqrestore_ex(&g->lock, flags);

        if (reentrant) {
            /* The same context re-entered the driver while it owns the pair:
             * waiting here would self-deadlock with interrupts disabled in an
             * IRQ frame, so refuse instead. */
            log_printf(LOG_LEVEL_ERR,
                       "nvme: recursive command submission refused\n");
            return -EBUSY;
        }
        if (dead) return -EIO;
        if (nvme_deadline_expired(start, budget)) {
            log_printf(LOG_LEVEL_WARN,
                       "nvme: command gate wait timed out (owner is still waiting)\n");
            return -ETIMEDOUT;
        }
        asm volatile ("pause" ::: "memory");
    }
}

static void nvme_cmd_gate_release(struct nvme_cmd_gate *g) {
    if (!g) return;
    uint64_t flags = spin_lock_irqsave_ex(&g->lock);
    g->busy  = 0;
    g->owner = NULL;
    spin_unlock_irqrestore_ex(&g->lock, flags);
}

/*
 * FIXED (v4.11.0): P2-44 — DMA address discipline.
 *
 * This kernel's allocators only hand out memory from the 1 GiB identity
 * mapped window (alloc_pages() refuses anything at/above KERNEL_PHYS_MAX and
 * the slab heap is built from those pages), so a kernel virtual address
 * below KERNEL_PHYS_MAX is also its physical DMA address.  The drivers used
 * to cast pointers to DMA addresses unconditionally: a future high-half
 * mapping (vmap, slab growth beyond 1 GiB) would silently program the device
 * with a bogus physical address.  Validate the invariant at every
 * submission entry point and fail closed.
 * Returns 0 and sets *pa_out, or -EINVAL.
 */
static int nvme_dma_phys(const void *va, uint64_t *pa_out) {
    uintptr_t p = (uintptr_t)va;
    if (p >= KERNEL_PHYS_MAX) return -EINVAL;
    if (pa_out) *pa_out = (uint64_t)p;
    return 0;
}

/*
 * FIXED (v4.5.2): R-02 — real init outcome for the boot log.
 *
 * The boot log printed "driver: NVMe OK" unconditionally, even on a machine
 * with no NVMe controller (the driver's own log line right above it said
 * "nvme: 0 controller(s) initialized").  The driver now records what it
 * actually found so the caller can distinguish absent hardware from a
 * failed subsystem.  Values are stable ABI for main.c's DRIVER_INIT:
 *   0 = absent (no matching PCI device), 1 = ready, -1 = failed.
 */
#define NVME_DRV_ABSENT   0
#define NVME_DRV_READY    1
#define NVME_DRV_FAILED  (-1)

static int g_nvme_status = NVME_DRV_ABSENT;

int nvme_get_status(void) { return g_nvme_status; }

/* FIXED (v4.11.0): P2-53 — index for unique "nvme%d" block device names. */
static int nvme_next_bdev_index = 0;

/* ================================================================
 * MMIO Access Helpers
 * ================================================================ */

static inline uint32_t nvme_read32(volatile uint32_t *addr) {
    return *addr;
}

static inline uint64_t nvme_read64(volatile uint64_t *addr) {
    return *addr;
}

static inline void nvme_write32(volatile uint32_t *addr, uint32_t val) {
    *addr = val;
}

static inline void nvme_write64(volatile uint64_t *addr, uint64_t val) {
    *addr = val;
}

/* ================================================================
 * NVMe Queue Helpers
 * ================================================================ */

static void *nvme_alloc_queue_mem(size_t bytes, uint64_t *phys_out,
                                  uint32_t *order_out);

static void nvme_queue_init(struct nvme_queue *q, uint16_t qid,
                             uint16_t num_entries) {
    memset(q, 0, sizeof(*q));
    q->qid = qid;
    q->num_entries = num_entries;
    q->entry_size = sizeof(struct nvme_sqe);
    q->phase = 1;

    /*
     * Prevent integer overflow in multiplication. If num_entries exceeds
     * SIZE_MAX / sizeof(entry), the multiplication would wrap around and
     * allocate less memory than expected, leading to heap corruption.
     * Clamp num_entries to a safe maximum before multiplication.
     *
     * FIXED (v4.1.2): Check overflow BEFORE multiplication (NH8).
     */
    size_t max_sq_entries = SIZE_MAX / sizeof(struct nvme_sqe);
    size_t max_cq_entries = SIZE_MAX / sizeof(struct nvme_cqe);
    size_t safe_entries = (size_t)num_entries;
    if (safe_entries > max_sq_entries) safe_entries = max_sq_entries;
    if (safe_entries > max_cq_entries) safe_entries = max_cq_entries;

    /* Allocate Submission Queue (page-aligned, contiguous) */
    size_t sq_size = safe_entries * sizeof(struct nvme_sqe);
    q->sq = (struct nvme_sqe *)nvme_alloc_queue_mem(sq_size, &q->sq_phys,
                                                    &q->sq_order);

    /* Allocate Completion Queue (page-aligned, contiguous) */
    size_t cq_size = safe_entries * sizeof(struct nvme_cqe);
    q->cq = (struct nvme_cqe *)nvme_alloc_queue_mem(cq_size, &q->cq_phys,
                                                    &q->cq_order);

    q->sq_tail = 0;
    q->sq_head = 0;
    q->cq_head = 0;
}

/*
 * FIXED (v4.2.1): Free queue resources to prevent memory leaks
 * on initialization failure.  (BUG-DRV-H4)
 */
static void nvme_queue_free(struct nvme_queue *q) {
    if (!q) return;
    if (q->sq) { free_pages(q->sq, q->sq_order); q->sq = NULL; }
    if (q->cq) { free_pages(q->cq, q->cq_order); q->cq = NULL; }
}

/*
 * FIXED (v4.7.3): allocate a queue as page-aligned, physically contiguous
 * memory.  kmalloc() returns slab objects: the admin CQ landed at 0xffc0800
 * (2 KiB aligned, not 4 KiB), and the QEMU NVMe controller answered with
 * CSTS.CFS (controller fatal status) instead of RDY — the driver reported
 * "controller enable timeout" and the device stayed unusable (audit B-04
 * follow-up).  Returns NULL on failure.
 */
static void *nvme_alloc_queue_mem(size_t bytes, uint64_t *phys_out,
                                  uint32_t *order_out) {
    uint32_t order = 0;
    while ((size_t)(PAGE_SIZE << order) < bytes) order++;
    void *p = alloc_pages(order);
    if (!p) return NULL;
    memset(p, 0, (size_t)PAGE_SIZE << order);
    if (phys_out) *phys_out = (uint64_t)(uintptr_t)p;
    if (order_out) *order_out = order;
    return p;
}

/* ================================================================
 * Command identifiers
 *
 * FIXED (v4.2.5): BUG-NVME-CID — atomic CID allocation.  Moved up so the
 * admin path can allocate a CID too: every command is now matched to its
 * completion by CID (RPT-§11.1) instead of "first completion wins".
 * ================================================================ */
static uint16_t nvme_cid_counter = 1;

static uint16_t nvme_alloc_cid(void) {
    /* FIXED (v4.2.5): BUG-NVME-CID — atomic CID allocation.
     * On SMP systems, nvme_cid_counter++ is not atomic (read-modify-write
     * race).  Use __sync_fetch_and_add to guarantee unique CIDs. */
    uint16_t cid = (uint16_t)__sync_fetch_and_add(&nvme_cid_counter, 1);
    /* Skip CID 0 (reserved) on wrap */
    if (cid == 0) {
        /* cid == 0 means the counter was already 0 before the increment,
         * or it wrapped to 0 after increment.  Allocate CID 1 instead
         * and atomically advance the counter past 0 if needed. */
        if (__sync_bool_compare_and_swap(&nvme_cid_counter, 0, 1)) {
            /* Counter was 0, now set to 1 — use CID 1 */
            cid = 1;
        } else {
            /* Another thread already moved past 0, retry */
            cid = (uint16_t)__sync_fetch_and_add(&nvme_cid_counter, 1);
        }
    }
    return cid;
}

/* ================================================================
 * Wall-clock bounded command timeouts
 *
 * FIXED (v4.6.0): RPT-§4.19 — every command wait used a bare spin count
 * ("1000000 iterations"), which is not a time bound: at PAUSE/loop speed
 * that ranges from milliseconds to minutes.  Waits are now bounded by the
 * invariant TSC, which advances at a fixed real-time rate independent of
 * the CPU's execution speed.  The cycle budget assumes a TSC of at most
 * 4 GHz: a cycle count of timeout_ms * 4e6 therefore corresponds to at
 * least timeout_ms/4 of real time even on a 1 GHz TSC, and still only a
 * fraction below the nominal timeout on the fastest current parts.
 * CAP.TO (in 500 ms units) selects the bound where the controller
 * advertises one, falling back to 5 s.  A large last-resort iteration cap
 * keeps even a broken TSC from hanging the kernel forever.
 * ================================================================ */
#define NVME_DEFAULT_TIMEOUT_MS   5000U
#define NVME_MAX_TIMEOUT_MS      30000U
#define NVME_SPIN_MAX_ITER   200000000U
#define NVME_TSC_CYCLES_PER_MS  4000000ULL  /* upper bound on TSC frequency */

static inline uint64_t nvme_rdtsc(void) {
    uint32_t lo, hi;
    asm volatile ("rdtsc" : "=a"(lo), "=d"(hi) : : "memory");
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static uint32_t nvme_timeout_ms(struct nvme_controller *ctrl) {
    /* FIXED (v4.9.3): NVME-CAP-TO — CAP.TO is an 8-bit count of 500 ms
     * units.  Compute in 64 bits so the multiply can never overflow even if
     * cap_to is ever widened/bogus; values above the project cap still fall
     * back to the default as before. */
    uint32_t ms = 0U;
    if (ctrl) {
        uint64_t ms64 = (uint64_t)ctrl->cap_to * 500U;
        ms = (ms64 > 0xFFFFFFFFULL) ? 0xFFFFFFFFU : (uint32_t)ms64;
    }
    if (ms == 0U || ms > NVME_MAX_TIMEOUT_MS) ms = NVME_DEFAULT_TIMEOUT_MS;
    return ms;
}

/* `start_tsc` is an nvme_rdtsc() sample. */
static int nvme_deadline_expired(uint64_t start_tsc, uint32_t timeout_ms) {
    uint64_t budget = (uint64_t)timeout_ms * NVME_TSC_CYCLES_PER_MS;
    if (budget == 0U) budget = NVME_TSC_CYCLES_PER_MS;
    return (nvme_rdtsc() - start_tsc) >= budget;
}

/* ================================================================
 * PRP chain construction
 *
 * FIXED (v4.6.0): RPT-§4.18 — the old builder aligned the second page
 * and then added another 0x1000, so the device DMAed one page past every
 * buffer of >= 3 pages (kernel-heap corruption on reads, disk leak of
 * kernel memory on writes), and it silently ignored transfers that
 * needed more PRP-list entries than fit in one list page.  The builder
 * below covers any length exactly:
 *   - PRP1 is the buffer address including its in-page offset and covers
 *     the remainder of that first page;
 *   - one remaining page is passed directly in PRP2;
 *   - two or more remaining pages are described by a (chained) PRP list,
 *     each entry page-aligned, in ascending physical order, with the last
 *     entry of a non-final list page linking (bit 0) to the next list;
 *   - the number of list pages is bounded and over-long transfers are
 *     rejected instead of being silently truncated.
 * ================================================================ */
#define NVME_MAX_PRP_LIST_PAGES  32U

struct nvme_prp_chain {
    uint64_t prp1;
    uint64_t prp2;                              /* 0 unless PRP2 is used */
    void    *list_pages[NVME_MAX_PRP_LIST_PAGES];
    uint32_t n_list_pages;
    int      used_list;
};

static void nvme_prp_chain_free(struct nvme_prp_chain *chain) {
    if (!chain) return;
    for (uint32_t i = 0; i < chain->n_list_pages; i++) {
        if (chain->list_pages[i]) {
            free_page(chain->list_pages[i]);
            chain->list_pages[i] = NULL;
        }
    }
    chain->n_list_pages = 0;
}

/* Returns 0, -EINVAL (bad size) or -ENOMEM.  Does not free on failure. */
static int nvme_prp_chain_build(uint64_t buf_phys, uint64_t total_bytes,
                                struct nvme_prp_chain *chain) {
    memset(chain, 0, sizeof(*chain));
    if (total_bytes == 0) return -EINVAL;

    chain->prp1 = buf_phys;

    uint64_t page_mask = PAGE_SIZE - 1ULL;
    uint64_t page_off  = buf_phys & page_mask;
    uint64_t first_len = PAGE_SIZE - page_off;   /* bytes covered by PRP1 */

    if (total_bytes <= first_len) return 0;      /* PRP1 alone suffices */

    uint64_t remaining = total_bytes - first_len;
    uint64_t next_page = (buf_phys + first_len) & ~page_mask;
    uint64_t pages = (remaining + page_mask) / PAGE_SIZE;

    if (pages == 1) {
        chain->prp2 = next_page;                 /* single page: direct PRP2 */
        return 0;
    }

    /*
     * Capacity of n list pages: every list page holds NVME_PRP_ENTRIES
     * page addresses, except that a list page which is not the last one
     * gives its final slot to the link to the next list page.  So n list
     * pages describe at most (n-1)*511 + 512 pages.
     */
    uint64_t capacity = (uint64_t)(NVME_PRP_ENTRIES - 1) *
                        (uint64_t)(NVME_MAX_PRP_LIST_PAGES - 1)
                        + (uint64_t)NVME_PRP_ENTRIES;
    if (pages > capacity) return -EINVAL;

    void *prev = NULL;
    while (pages > 0) {
        if (chain->n_list_pages >= NVME_MAX_PRP_LIST_PAGES) {
            return -EINVAL;   /* caller frees what was built so far */
        }
        struct nvme_prp_list *list = (struct nvme_prp_list *)alloc_page();
        if (!list) return -ENOMEM;
        memset(list, 0, PAGE_SIZE);

        uint64_t list_phys = (uint64_t)(uintptr_t)list & ~page_mask;
        if (prev) {
            struct nvme_prp_list *pl = (struct nvme_prp_list *)prev;
            pl->entries[NVME_PRP_ENTRIES - 1] = list_phys | 1ULL;
        } else {
            chain->prp2 = list_phys;
        }
        chain->list_pages[chain->n_list_pages++] = list;

        uint32_t fill = (pages > NVME_PRP_ENTRIES)
                            ? (uint32_t)(NVME_PRP_ENTRIES - 1)
                            : (uint32_t)pages;
        for (uint32_t i = 0; i < fill; i++) {
            list->entries[i] = next_page;
            next_page += PAGE_SIZE;
        }
        pages -= fill;
        prev = list;
    }
    chain->used_list = 1;
    return 0;
}

static int nvme_submit_cmd(struct nvme_controller *ctrl,
                            struct nvme_queue *sq, struct nvme_queue *cq,
                            struct nvme_sqe *cmd) {
    /* cq: completion queue parameter kept for the API; submission
     * only touches the SQ doorbell (completions are polled by
     * nvme_wait_completion on the controller's queue pair). */
    (void)cq;
    uint32_t stride = ctrl->doorbell_stride;

    /* Copy command to SQ at tail */
    uint16_t tail = sq->sq_tail;
    memcpy(&sq->sq[tail], cmd, sizeof(struct nvme_sqe));

    /* Advance tail */
    sq->sq_tail = (uint16_t)((tail + 1) % sq->num_entries);

    /* Ring the doorbell */
    volatile uint32_t *doorbell =
        (volatile uint32_t *)((uintptr_t)ctrl->bar_addr +
                              NVME_SQ_TDBL(sq->qid, stride));
    /* FIXED (v4.2.5): BUG-NVME-BARRIER */
    __sync_synchronize();
    nvme_write32(doorbell, sq->sq_tail);

    return 0;
}

/* Pair a completion queue with its submission queue (same qid). */
static struct nvme_queue *nvme_sq_for_cq(struct nvme_controller *ctrl,
                                          struct nvme_queue *cq) {
    if (cq == &ctrl->admin_cq) return &ctrl->admin_sq;
    if (cq == &ctrl->io_cq)    return &ctrl->io_sq;
    return NULL;
}

/*
 * Consume one completion if the CQ phase tag marks it valid.
 * Returns 1 if an entry was consumed, 0 when nothing is ready.
 */
static int nvme_reap_one(struct nvme_controller *ctrl,
                         struct nvme_queue *cq, struct nvme_cqe *out) {
    if (!cq || !cq->cq || cq->num_entries == 0) return 0;

    uint16_t head = cq->cq_head;
    struct nvme_cqe *entry = &cq->cq[head];

    /* Phase tag is bit 0 of the status word. */
    uint8_t phase = (uint8_t)(entry->status & 0x0001);
    if (phase != cq->phase) return 0;

    if (out) memcpy(out, entry, sizeof(struct nvme_cqe));

    /*
     * FIXED (v4.6.0): RPT-§4.19 — recover SQHD from the completion.  The
     * controller-owned head pointer is the only authoritative source for
     * the SQ head; the old code never updated sq_head at all, so after
     * num_entries submissions the "queue full" path spun ~10^12 times and
     * wedged the block device (and the CPU) permanently.
     */
    struct nvme_queue *sq = nvme_sq_for_cq(ctrl, cq);
    if (sq && sq->num_entries) {
        sq->sq_head = (uint16_t)(entry->sq_head % sq->num_entries);
    }

    cq->cq_head = (uint16_t)((head + 1) % cq->num_entries);
    if (cq->cq_head == 0) cq->phase ^= 1;   /* toggle phase on wrap */

    /* Ring the CQ head doorbell to hand the slot back to the controller. */
    uint32_t stride = ctrl->doorbell_stride;
    volatile uint32_t *doorbell =
        (volatile uint32_t *)((uintptr_t)ctrl->bar_addr +
                              NVME_CQ_HDBL(cq->qid, stride));
    __sync_synchronize();
    nvme_write32(doorbell, cq->cq_head);
    return 1;
}

/*
 * Wait for the completion that belongs to `expect_cid`.
 *
 * FIXED (v4.6.0): RPT-§11.1 — completions are matched by CID.  A stale
 * completion (for a command whose waiter already gave up, or a duplicate)
 * is consumed and discarded so the ring keeps moving, but it is never
 * reported as the result of the current command.  The wait is bounded by
 * a real wall clock (see nvme_timeout_ms).
 */
static int nvme_wait_completion(struct nvme_controller *ctrl,
                                 struct nvme_queue *cq,
                                 uint16_t expect_cid,
                                 struct nvme_cqe *result) {
    uint32_t timeout_ms = nvme_timeout_ms(ctrl);
    uint64_t start_tsc = nvme_rdtsc();
    uint64_t spins = 0;
    struct nvme_cqe cqe;

    for (;;) {
        if (nvme_reap_one(ctrl, cq, &cqe)) {
            if (cqe.cid == expect_cid) {
                if (result) memcpy(result, &cqe, sizeof(cqe));
                return 0;
            }
            log_printf(LOG_LEVEL_DEBUG,
                       "nvme: discarding stale completion (cid=%u, waiting for %u)\n",
                       (unsigned)cqe.cid, (unsigned)expect_cid);
            continue;
        }
        if (nvme_deadline_expired(start_tsc, timeout_ms)) {
            log_printf(LOG_LEVEL_WARN,
                       "nvme: command timeout on queue %u after %u ms (cid=%u)\n",
                       (unsigned)cq->qid, (unsigned)timeout_ms,
                       (unsigned)expect_cid);
            return -ETIMEDOUT;
        }
        if (++spins > NVME_SPIN_MAX_ITER) {
            log_printf(LOG_LEVEL_WARN,
                       "nvme: command wait hard bound hit on queue %u\n",
                       (unsigned)cq->qid);
            return -ETIMEDOUT;
        }
        asm volatile ("pause" ::: "memory");
    }
}

/* ================================================================
 * Admin command path
 * ================================================================ */
static int nvme_admin_cmd(struct nvme_controller *ctrl,
                           struct nvme_sqe *cmd,
                           struct nvme_cqe *result) {
    if (!ctrl || !cmd) return -EINVAL;
    if (ctrl->dead) return -EIO;

    /*
     * FIXED (v4.11.0): P2-44 — every admin command that moves data carries
     * its PRP entries in the SQ entry (the identify path does not go through
     * nvme_io_submit), so the identity-mapped DMA invariant is validated
     * here as well before anything is handed to the controller.
     */
    if (cmd->prp1 != 0) {
        uint64_t pa;
        if (nvme_dma_phys((const void *)(uintptr_t)cmd->prp1, &pa) != 0) {
            log_printf(LOG_LEVEL_ERR,
                       "nvme: admin PRP1 0x%llx outside identity map\n",
                       (unsigned long long)cmd->prp1);
            return -EIO;
        }
    }
    if (cmd->prp2 != 0) {
        uint64_t pa;
        if (nvme_dma_phys((const void *)(uintptr_t)cmd->prp2, &pa) != 0) {
            log_printf(LOG_LEVEL_ERR,
                       "nvme: admin PRP2 0x%llx outside identity map\n",
                       (unsigned long long)cmd->prp2);
            return -EIO;
        }
    }

    cmd->cid = nvme_alloc_cid();
    uint16_t cid = cmd->cid;

    /*
     * FIXED (v4.11.0): P1-26 — take exclusive ownership of the queue pair,
     * submit, then wait with interrupts in their normal state.  The old code
     * held cmd_lock with IF=0 across the whole sequence, so a slow controller
     * froze this CPU for up to 30 s and every other CPU on the box spun on
     * the same lock with its own interrupts disabled.
     */
    struct nvme_cmd_gate *gate = NULL;
    int ret = nvme_cmd_gate_acquire(ctrl, &gate);
    if (ret < 0) return ret;

    if (ctrl->dead) {           /* re-check under ownership */
        ret = -EIO;
        goto out;
    }
    ret = nvme_submit_cmd(ctrl, &ctrl->admin_sq, &ctrl->admin_cq, cmd);
    if (ret == 0) {
        ret = nvme_wait_completion(ctrl, &ctrl->admin_cq, cid, result);
    }
out:
    if (ret == -ETIMEDOUT) {
        /*
         * FIXED (v4.6.0): RPT-§11.1 — on a timeout the controller may
         * still read/write the SQ/CQ and PRP memory.  Mark the controller
         * dead and never free those buffers (the caller leaks the data
         * buffer on this path too); a UAF DMA is worse than a leak.
         *
         * FIXED (v4.14.0): P1-6 — fence the controller as well: clear CC.EN
         * and wait for CSTS.RDY=0 so a late DMA stops targeting admin/PRP
         * memory.  The callers still leak their data page on -ETIMEDOUT; the
         * controller stays dead regardless of the fence outcome.
         */
        ctrl->dead = 1;
        int fenced = nvme_controller_fence(ctrl);
        log_printf(LOG_LEVEL_ERR,
                   "nvme: admin command timed out, controller marked dead%s\n",
                   fenced ? " (fenced: CC.EN=0, CSTS.RDY=0)"
                          : "; fence unconfirmed, controller may still DMA");
    }
    nvme_cmd_gate_release(gate);
    return ret;
}

/* ================================================================
 * Controller Initialization
 * ================================================================ */

/*
 * Wait until (CSTS & mask) == want.
 * FIXED (v4.6.0): RPT-§4.19 — bounded by the PIT wall clock (CAP.TO where
 * available) instead of a CPU-speed-dependent spin count.
 */
static int nvme_wait_csts(struct nvme_controller *ctrl,
                          uint32_t mask, uint32_t want) {
    uint32_t timeout_ms = nvme_timeout_ms(ctrl);
    uint64_t start_tsc = nvme_rdtsc();
    uint64_t spins = 0;
    volatile uint32_t *bar = ctrl->bar_addr;

    for (;;) {
        uint32_t csts = nvme_read32(&bar[NVME_REG_CSTS / 4]);
        if ((csts & mask) == want) return 0;
        if (nvme_deadline_expired(start_tsc, timeout_ms)) return -ETIMEDOUT;
        if (++spins > NVME_SPIN_MAX_ITER) return -ETIMEDOUT;
        asm volatile ("pause" ::: "memory");
    }
}

/*
 * FIXED (v4.14.0): P1-6 — timeout fence.
 *
 * Clears CC.EN and waits (wall-clock bounded by nvme_wait_csts()) for
 * CSTS.RDY to read 0.  Per the NVMe specification the controller is disabled
 * once CSTS.RDY=0 and must no longer fetch SQEs/CQEs or access PRP/bounce
 * memory.  Returns 1 when the controller acknowledged the disable, 0 when
 * quiescence could not be established within the budget.  This is a
 * best-effort stop for a late DMA; the timeout path keeps the controller
 * dead and leaks the request buffers regardless of the outcome.
 */
static int nvme_controller_fence(struct nvme_controller *ctrl) {
    if (!ctrl || !ctrl->bar_addr) return 0;
    volatile uint32_t *bar = ctrl->bar_addr;
    uint32_t cc = nvme_read32(&bar[NVME_REG_CC / 4]);
    cc &= ~NVME_CC_ENABLE;
    nvme_write32(&bar[NVME_REG_CC / 4], cc);
    __sync_synchronize();
    if (nvme_wait_csts(ctrl, NVME_CSTS_RDY, 0) != 0) return 0;
    __sync_synchronize();
    return 1;
}

static int nvme_controller_init(struct nvme_controller *ctrl) {
    if (!ctrl || !ctrl->pci_device || !ctrl->bar_addr) return -1;

    volatile uint32_t *bar = ctrl->bar_addr;

    /* Step 1: Disable controller by clearing CC.EN */
    uint32_t cc = nvme_read32(&bar[NVME_REG_CC / 4]);
    cc &= ~NVME_CC_ENABLE;
    nvme_write32(&bar[NVME_REG_CC / 4], cc);
    /* FIXED (v4.2.5): BUG-NVME-BARRIER */
    __sync_synchronize();

    /* Wait for CSTS.RDY to clear */
    /* FIXED (v4.2.5): BUG-NVME-BARRIER */
    __sync_synchronize();
    if (nvme_wait_csts(ctrl, NVME_CSTS_RDY, 0) != 0) {
        log_printf(LOG_LEVEL_WARN, "nvme: controller disable timeout\n");
        return -1;
    }

    /* Wait for CSTS.CFS (Controller Fatal Status) to be clear.
     * FIXED (v4.2.1): If CFS is set after timeout, the controller is in
     * a fatal state.  Return error instead of proceeding.  (BUG-DRV-M2) */
    /* FIXED (v4.2.5): BUG-NVME-BARRIER */
    __sync_synchronize();
    if (nvme_wait_csts(ctrl, NVME_CSTS_CFS, 0) != 0) {
        log_printf(LOG_LEVEL_WARN, "nvme: controller fatal status (CFS) set\n");
        return -1;
    }

    /* Step 2: Read controller capabilities */
    /* FIXED (v4.2.5): BUG-NVME-BARRIER */
    __sync_synchronize();
    uint64_t cap = nvme_read64((volatile uint64_t *)&bar[NVME_REG_CAP / 4]);
    uint16_t mqes = (uint16_t)(cap & NVME_CAP_MQES_MASK);
    uint32_t dstrd = (uint32_t)((cap & NVME_CAP_DSTRD_MASK) >> NVME_CAP_DSTRD_SHIFT);
    ctrl->doorbell_stride = (4U << dstrd);
    ctrl->mqes = mqes;
    /* CAP.TO is in 500 ms units (bits 31:24).
     * FIXED (v4.9.3): NVME-CAP-TO — the mask/shift were 0x00FF0000/16
     * (bits 23:16), so cap_to contained unrelated CAP bits and a real
     * controller was declared "enable timeout". */
    ctrl->cap_to = (uint32_t)((cap & NVME_CAP_TO) >> 24);

    log_printf(LOG_LEVEL_INFO, "nvme: MQES=%u, doorbell_stride=%u, timeout=%u ms\n",
               (unsigned)mqes, (unsigned)ctrl->doorbell_stride,
               (unsigned)nvme_timeout_ms(ctrl));

    /*
     * FIXED (v4.6.0): RPT-§11.1 — CAP.MQES is a 0-based count, so a
     * controller supports MQES+1 entries, not MQES.  Sizing the queues
     * from the raw field under-sized them by one entry and could also
     * produce a zero-entry queue for a degenerate (MQES=0) controller.
     */
    uint32_t max_entries = (uint32_t)mqes + 1U;
    if (max_entries < 2U) {
        log_printf(LOG_LEVEL_WARN, "nvme: controller advertises too few queue entries\n");
        return -1;
    }
    uint32_t admin_size = (max_entries < (uint32_t)NVME_ADMIN_QUEUE_SIZE)
                              ? max_entries
                              : (uint32_t)NVME_ADMIN_QUEUE_SIZE;

    /* Step 3: Configure Admin Queues */
    /* Set Admin Queue Attributes (AQA) */
    uint32_t aqa = (((uint32_t)admin_size - 1U) << NVME_AQA_ASQS_SHIFT) |
                   (((uint32_t)admin_size - 1U) << NVME_AQA_ACQS_SHIFT);
    nvme_write32(&bar[NVME_REG_AQA / 4], aqa);
    /* FIXED (v4.2.5): BUG-NVME-BARRIER */
    __sync_synchronize();

    /* Initialize admin queues */
    nvme_queue_init(&ctrl->admin_sq, NVME_QUEUE_ID, (uint16_t)admin_size);
    nvme_queue_init(&ctrl->admin_cq, NVME_QUEUE_ID, (uint16_t)admin_size);

    if (!ctrl->admin_sq.sq || !ctrl->admin_cq.cq) {
        /* FIXED (v4.2.5): BUG-NVME-LEAK — free partially allocated queues */
        log_printf(LOG_LEVEL_WARN, "nvme: failed to allocate admin queues\n");
        nvme_queue_free(&ctrl->admin_sq);
        nvme_queue_free(&ctrl->admin_cq);
        return -1;
    }

    /* Set Admin SQ Base Address */
    nvme_write64((volatile uint64_t *)&bar[NVME_REG_ASQ / 4], ctrl->admin_sq.sq_phys);
    /* FIXED (v4.2.5): BUG-NVME-BARRIER */
    __sync_synchronize();

    /* Set Admin CQ Base Address */
    nvme_write64((volatile uint64_t *)&bar[NVME_REG_ACQ / 4], ctrl->admin_cq.cq_phys);
    /* FIXED (v4.2.5): BUG-NVME-BARRIER */
    __sync_synchronize();

    /* Step 4: Configure Controller */
    uint32_t cc_new = NVME_CC_ENABLE;
    /* I/O Completion Queue Entry Size = 4 (16 bytes = 2^4) */
    cc_new |= (4U << NVME_CC_IOCQES_SHIFT);
    /* I/O Submission Queue Entry Size = 6 (64 bytes = 2^6) */
    cc_new |= (6U << NVME_CC_IOSQES_SHIFT);
    /* Round-Robin arbitration */
    cc_new |= NVME_CC_AMS_RR;

    nvme_write32(&bar[NVME_REG_CC / 4], cc_new);
    /* FIXED (v4.2.5): BUG-NVME-BARRIER */
    __sync_synchronize();

    /* Step 5: Wait for CSTS.RDY to become 1 */
    /* FIXED (v4.2.5): BUG-NVME-BARRIER */
    __sync_synchronize();
    if (nvme_wait_csts(ctrl, NVME_CSTS_RDY, NVME_CSTS_RDY) != 0) {
        /* FIXED (v4.7.3): say what the controller actually reports — without
         * this the only symptom was "enable timeout" (audit B-04 follow-up). */
        log_printf(LOG_LEVEL_WARN,
                   "nvme: controller enable timeout (CC=0x%x CSTS=0x%x AQA=0x%x "
                   "ASQ=0x%x ACQ=0x%x)\n",
                   (unsigned)nvme_read32(&bar[NVME_REG_CC / 4]),
                   (unsigned)nvme_read32(&bar[NVME_REG_CSTS / 4]),
                   (unsigned)nvme_read32(&bar[NVME_REG_AQA / 4]),
                   (unsigned)(ctrl->admin_sq.sq_phys & 0xFFFFFFFFu),
                   (unsigned)(ctrl->admin_cq.cq_phys & 0xFFFFFFFFu));
        /* FIXED (v4.2.1): Free admin queues on failure.  (BUG-DRV-H4)
         * FIXED (v4.15.0): P2-15 — but only after the controller is fenced.
         * CC.EN=1 was written just above and the enable timed out: the
         * controller may still be reading ASQ/ACQ.  Clear CC.EN and wait for
         * CSTS.RDY=0; if quiescence cannot be confirmed, mark the controller
         * dead and leak the queues instead of freeing memory the device may
         * still DMA into. */
        {
            int fenced = nvme_controller_fence(ctrl);
            if (!fenced) {
                log_printf(LOG_LEVEL_WARN,
                           "nvme: enable-timeout fence unconfirmed; leaking admin "
                           "queues (controller may still DMA)\n");
                ctrl->dead = 1;
            } else {
                nvme_queue_free(&ctrl->admin_sq);
                nvme_queue_free(&ctrl->admin_cq);
            }
        }
        return -1;
    }

    log_printf(LOG_LEVEL_INFO, "nvme: controller enabled (bus=%02x, dev=%02x, func=%d)\n",
               ctrl->pci_device->bus, ctrl->pci_device->device,
               ctrl->pci_device->function);

    return 0;
}

/* ================================================================
 * Identify Controller and Namespaces
 * ================================================================ */

static int nvme_identify(struct nvme_controller *ctrl) {
    if (!ctrl) return -1;

    /*
     * FIXED (v4.6.0): RPT-§11.1 — Identify payloads are exactly one 4 KiB
     * page (the controller DMAs 4096 bytes).  The old code DMAed 4096
     * bytes into a kmalloc'ed struct that was 2728 (controller) / 4208
     * (namespace) bytes and relied on the slab size class happening to be
     * page-sized.  Both payloads now use a page-aligned alloc_page()
     * buffer and are validated as one full page.
     */
    void *id_buf = alloc_page();
    if (!id_buf) return -ENOMEM;
    memset(id_buf, 0, PAGE_SIZE);
    struct nvme_identify_ctrl *id_ctrl = (struct nvme_identify_ctrl *)id_buf;

    struct nvme_sqe cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.opcode = NVME_ADMIN_IDENTIFY;
    cmd.nsid = 0;
    cmd.prp1 = (uint64_t)(uintptr_t)id_buf;
    cmd.cdw10 = NVME_IDENTIFY_CTRL;

    struct nvme_cqe result;
    memset(&result, 0, sizeof(result));
    int ret = nvme_admin_cmd(ctrl, &cmd, &result);
    if (ret == -ETIMEDOUT) {
        /* The controller may still be writing this page: leak it. */
        log_printf(LOG_LEVEL_ERR,
                   "nvme: identify controller timed out (buffer leaked)\n");
        return -ETIMEDOUT;
    }
    if (ret < 0 || (result.status & NVME_STATUS_SC_MASK) != NVME_STATUS_SC_SUCCESS) {
        log_printf(LOG_LEVEL_WARN, "nvme: identify controller failed (status=0x%04x)\n",
                   result.status);
        free_page(id_buf);
        return -1;
    }

    /* MDTS: max transfer = 2^mdts * MPSMIN-sized pages; 0 = unlimited. */
    ctrl->mdts = id_ctrl->mdts;

    /*
     * FIXED (v4.5.2): R-02 — the kernel formatter (log_vprintf) supports the
     * '0' flag and width but NOT "%.Ns" precision.  "%.40s"/"%.8s" were
     * printed literally and, consuming no arguments, shifted the following
     * values.  Print NUL-terminated copies of the fixed-width ID fields.
     */
    char model[41], fw[9];
    memcpy(model, id_ctrl->mn, 40);
    model[40] = '\0';
    memcpy(fw, id_ctrl->fr, 8);
    fw[8] = '\0';
    log_printf(LOG_LEVEL_INFO, "nvme: controller VID=0x%04x, model=%s, fw=%s\n",
               id_ctrl->vid, model, fw);

    free_page(id_buf);
    id_buf = NULL;

    /* Identify Namespace 1 */
    id_buf = alloc_page();
    if (!id_buf) return -ENOMEM;
    memset(id_buf, 0, PAGE_SIZE);
    struct nvme_identify_ns *id_ns = (struct nvme_identify_ns *)id_buf;

    memset(&cmd, 0, sizeof(cmd));
    cmd.opcode = NVME_ADMIN_IDENTIFY;
    cmd.nsid = 1;
    cmd.prp1 = (uint64_t)(uintptr_t)id_buf;
    cmd.cdw10 = NVME_IDENTIFY_NS;

    memset(&result, 0, sizeof(result));
    ret = nvme_admin_cmd(ctrl, &cmd, &result);
    if (ret == -ETIMEDOUT) {
        log_printf(LOG_LEVEL_ERR,
                   "nvme: identify namespace timed out (buffer leaked)\n");
        return -ETIMEDOUT;
    }
    if (ret < 0 || (result.status & NVME_STATUS_SC_MASK) != NVME_STATUS_SC_SUCCESS) {
        log_printf(LOG_LEVEL_WARN, "nvme: identify namespace 1 failed (status=0x%04x)\n",
                   result.status);
        free_page(id_buf);
        return -1;
    }

    /* Create namespace entry */
    struct nvme_namespace *ns = (struct nvme_namespace *)kmalloc(sizeof(*ns));
    if (ns) {
        memset(ns, 0, sizeof(*ns));
        ns->nsid = 1;
        ns->block_count = id_ns->nsze;

        /*
         * FIXED (v4.6.0): RPT-§11.1 — LBAF entries are 4 bytes (MS 15:0,
         * LBADS 23:16, RP 31:24); FLBAS bits 3:0 select one of NLBAF+1
         * formats.  Validate the index and the advertised LBADS instead of
         * shifting by an arbitrary byte out of a mis-laid-out struct.
         */
        uint8_t nlbaf  = id_ns->nlbaf;        /* highest supported index */
        uint8_t flbas  = id_ns->flbas & 0x0F; /* bits 3:0: LBA format index */
        uint32_t block_size = 512;
        if (flbas > nlbaf) {
            log_printf(LOG_LEVEL_WARN,
                       "nvme: FLBAS index %u out of range (NLBAF=%u), using 512-byte sectors\n",
                       (unsigned)flbas, (unsigned)nlbaf);
        } else {
            uint8_t lbads = id_ns->lbaf[flbas].ds;
            if (lbads >= 9 && lbads <= 12) {   /* 512 .. 4096 bytes */
                block_size = 1U << lbads;
            } else {
                log_printf(LOG_LEVEL_WARN,
                           "nvme: implausible LBA data size 2^%u, using 512-byte sectors\n",
                           (unsigned)lbads);
            }
            if (id_ns->lbaf[flbas].ms != 0) {
                log_printf(LOG_LEVEL_WARN,
                           "nvme: LBA format %u uses %u metadata bytes (not supported, ignored)\n",
                           (unsigned)flbas, (unsigned)id_ns->lbaf[flbas].ms);
            }
        }
        ns->block_size = block_size;

        if (ns->block_count == 0) {
            log_printf(LOG_LEVEL_WARN, "nvme: namespace 1 reports size 0\n");
        }

        ns->next = ctrl->namespaces;
        ctrl->namespaces = ns;

        log_printf(LOG_LEVEL_INFO,
                   "nvme: namespace %u: %llu blocks, block_size=%u\n",
                   (unsigned)ns->nsid,
                   (unsigned long long)ns->block_count,
                   (unsigned)ns->block_size);
    }

    free_page(id_buf);
    return 0;
}

/* ================================================================
 * Create I/O Queues
 * ================================================================ */

static int nvme_create_io_queues(struct nvme_controller *ctrl) {
    if (!ctrl) return -1;

    /*
     * FIXED (v4.6.0): RPT-§11.1 — the I/O queue size must respect CAP.MQES
     * (0-based) as well.  The old code always asked for 256 entries even
     * when the controller supported fewer, which made Create I/O CQ/SQ an
     * invalid command on such hardware.
     */
    uint32_t max_entries = (uint32_t)ctrl->mqes + 1U;
    uint16_t io_qsize;
    if (max_entries < 2U) return -1;
    if (max_entries < (uint32_t)NVME_IO_QUEUE_SIZE) {
        io_qsize = (uint16_t)max_entries;
    } else {
        io_qsize = (uint16_t)NVME_IO_QUEUE_SIZE;
    }
    uint16_t io_qid = NVME_IO_QUEUE_ID;

    /* Initialize I/O Completion Queue */
    nvme_queue_init(&ctrl->io_cq, io_qid, io_qsize);
    if (!ctrl->io_cq.cq) {
        log_printf(LOG_LEVEL_WARN, "nvme: failed to allocate I/O CQ\n");
        return -1;
    }

    /* Create I/O Completion Queue (Admin command) */
    struct nvme_sqe cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.opcode = NVME_ADMIN_CREATE_IOCQ;
    cmd.prp1 = ctrl->io_cq.cq_phys;
    cmd.cdw10 = ((uint32_t)(io_qsize - 1) << 16) | (uint32_t)io_qid;
    /* FIXED (v4.9.3): NVME-CREATE-CQ — for Create I/O Completion Queue the
     * cdw11 layout is bit 0 = PC (physically contiguous), bits 31:16 = IV
     * (interrupt vector).  The old code put the vector in the low bits and
     * clobbered PC.  The queues come from alloc_pages(), so PC is 1. */
    uint32_t pc = 1U;
    /*
     * FIXED (v4.9.3): NVME-CQ-IV — do not program IV while IEN stays 0.
     *
     * NVMe 2.0 §5.3.1 (Create I/O Completion Queue): "If Interrupts Enabled
     * (IEN) is cleared to 0, then Interrupt Vector (IV) shall be cleared to 0."
     * The v4.9.3 split into PC/IV set IV=1 (MSI-X is present) without setting
     * IEN, so the controller rejected the command:
     *
     *   nvme: create I/O CQ failed (status=0x8211)
     *   nvme: 1 controller(s) found, none initialized
     *   blkverify nvme0 -> no such block device      (M7 regression)
     *
     * This driver polls the phase bit, so interrupts stay disabled and IV
     * must be 0; the queue is physically contiguous, so PC = 1.
     */
    cmd.cdw11 = pc ? 1U : 0U;

    struct nvme_cqe result;
    int ret = nvme_admin_cmd(ctrl, &cmd, &result);
    if (ret < 0 || (result.status & NVME_STATUS_SC_MASK) != NVME_STATUS_SC_SUCCESS) {
        /* FIXED (v4.2.5): BUG-NVME-LEAK — free I/O CQ on create failure */
        log_printf(LOG_LEVEL_WARN, "nvme: create I/O CQ failed (status=0x%04x)\n",
                   result.status);
        nvme_queue_free(&ctrl->io_cq);
        return -1;
    }

    /* Initialize I/O Submission Queue */
    nvme_queue_init(&ctrl->io_sq, io_qid, io_qsize);
    if (!ctrl->io_sq.sq) {
        /* FIXED (v4.2.5): BUG-NVME-LEAK — free I/O CQ if SQ allocation fails */
        log_printf(LOG_LEVEL_WARN, "nvme: failed to allocate I/O SQ\n");
        nvme_queue_free(&ctrl->io_cq);
        return -1;
    }

    /* Create I/O Submission Queue (Admin command) */
    memset(&cmd, 0, sizeof(cmd));
    cmd.opcode = NVME_ADMIN_CREATE_IOSQ;
    cmd.prp1 = ctrl->io_sq.sq_phys;
    cmd.cdw10 = ((uint32_t)(io_qsize - 1) << 16) | (uint32_t)io_qid;
    /* FIXED (v4.9.3): NVME-CREATE-SQ — Create I/O Submission Queue cdw11
     * has bit 0 = PC (physically contiguous) and bits 31:16 = CQID of the
     * associated completion queue; QPRIO is bits 2:1 (0 = urgent).  The old
     * "| 1" happened to set PC but the comment claimed it was QPRIO, and the
     * CQ side above disagreed about the vector field. */
    cmd.cdw11 = ((uint32_t)io_qid << 16) | (pc ? 1U : 0U);

    ret = nvme_admin_cmd(ctrl, &cmd, &result);
    if (ret < 0 || (result.status & NVME_STATUS_SC_MASK) != NVME_STATUS_SC_SUCCESS) {
        /* FIXED (v4.2.5): BUG-NVME-LEAK — free both I/O queues on create failure */
        log_printf(LOG_LEVEL_WARN, "nvme: create I/O SQ failed (status=0x%04x)\n",
                   result.status);
        nvme_queue_free(&ctrl->io_sq);
        nvme_queue_free(&ctrl->io_cq);
        return -1;
    }

    log_printf(LOG_LEVEL_INFO, "nvme: I/O queues created (qid=%u, size=%u)\n",
               (unsigned)io_qid, (unsigned)io_qsize);

    return 0;
}

/* ================================================================
 * I/O Command Submission (PRP chains)
 * ================================================================ */

/*
 * FIXED (v4.14.0): P1-6 — maximum bytes per data command.  Every data
 * transfer is staged through a driver-owned bounce no larger than one page;
 * nvme_read()/nvme_write() split larger requests into chunks of this size.
 */
#define NVME_IO_BOUNCE_MAX_BYTES 4096U

static int nvme_io_submit(struct nvme_controller *ctrl,
                           uint8_t opcode, uint32_t nsid,
                           uint64_t lba, uint32_t num_blocks,
                           void *buf) {
    if (!ctrl || !buf || num_blocks == 0) return -EINVAL;
    if (ctrl->dead) return -EIO;

    struct nvme_namespace *ns = ctrl->namespaces;
    if (!ns || ns->block_size == 0) return -EIO;

    uint32_t block_size = ns->block_size;

    /* NLB in cdw12 is a 16-bit, 0-based block count. */
    if (num_blocks > 65536U) return -EINVAL;
    if (ns->block_count != 0) {
        if (lba >= ns->block_count ||
            (uint64_t)num_blocks > ns->block_count - lba) {
            log_printf(LOG_LEVEL_ERR,
                       "nvme: I/O outside namespace (lba=%llu, count=%u, size=%llu)\n",
                       (unsigned long long)lba, (unsigned)num_blocks,
                       (unsigned long long)ns->block_count);
            return -EINVAL;
        }
    }

    uint64_t total_bytes = (uint64_t)num_blocks * (uint64_t)block_size;
    if (total_bytes == 0) return -EINVAL;

    /*
     * MDTS: the controller accepts at most 2^MDTS * MPSMIN bytes per IO.
     *
     * FIXED (v4.11.0): P3 — MDTS is an exponent; "12 + mdts" is only a
     * defined shift while it stays below the 64-bit width.  A malicious or
     * broken identify payload reporting mdts=255 made the old
     * `1ULL << (12 + mdts)` undefined behaviour.  Treat any absurd exponent
     * as "no practical limit" and never shift out of range.
     */
    if (ctrl->mdts != 0) {
        uint64_t max_xfer;
        if ((uint32_t)ctrl->mdts > 51U) {
            max_xfer = UINT64_MAX;
        } else {
            max_xfer = 1ULL << (12U + (uint32_t)ctrl->mdts);
        }
        if (total_bytes > max_xfer) {
            log_printf(LOG_LEVEL_ERR,
                       "nvme: transfer of %llu bytes exceeds MDTS limit %llu\n",
                       (unsigned long long)total_bytes,
                       (unsigned long long)max_xfer);
            return -EINVAL;
        }
    }

    /*
     * FIXED (v4.14.0): P1-6 — the caller's buffer is no longer the DMA
     * target.  Every data request is staged through a driver-owned,
     * physically contiguous bounce block allocated with alloc_pages():
     *   - writes are copied into the bounce before submission;
     *   - reads are copied back to the caller only after the CID-matched
     *     completion reported success;
     *   - the bounce and the PRP chain are freed only after the completion
     *     has been reaped; on a timeout they are deliberately leaked.
     * The 4 KiB cap used by nvme_read()/nvme_write() (and the MDTS check
     * above) keeps the allocation order 0 in practice; the order computation
     * below still serves a larger direct caller.  Any caller address is now
     * safe (kernel stack, kmalloc, high-half), and a late DMA can never land
     * in a caller's stack frame.
     */
    uint32_t bounce_order = 0;
    while (((uint64_t)PAGE_SIZE << bounce_order) < total_bytes) bounce_order++;
    if (bounce_order > MAX_ORDER) {
        log_printf(LOG_LEVEL_ERR,
                   "nvme: I/O of %llu bytes cannot be bounced in one block\n",
                   (unsigned long long)total_bytes);
        return -EINVAL;
    }

    struct nvme_sqe cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.opcode = opcode;
    cmd.cid = nvme_alloc_cid();
    cmd.nsid = nsid;
    cmd.cdw10 = (uint32_t)(lba & 0xFFFFFFFFULL);
    cmd.cdw11 = (uint32_t)(lba >> 32);
    cmd.cdw12 = (uint32_t)(num_blocks - 1U);   /* NLB is 16 bits, 0-based */

    struct nvme_queue *sq = &ctrl->io_sq;
    uint16_t cid = cmd.cid;
    int ret = 0;

    /*
     * FIXED (v4.6.0): RPT-§11.1 — serialize the whole submit/wait/free
     * sequence against other CPUs.  Without this two CPUs could take the
     * same SQ slot, interleave doorbell writes, and reap each other's
     * completions.
     *
     * FIXED (v4.11.0): P1-26 — that serialization is now the command gate
     * (ownership without holding a spinlock across the device wait), so the
     * wait below runs with interrupts in their normal state.
     */
    struct nvme_cmd_gate *gate = NULL;
    ret = nvme_cmd_gate_acquire(ctrl, &gate);
    if (ret < 0) return ret;

    struct nvme_prp_chain prp;
    memset(&prp, 0, sizeof(prp));
    void *bounce = NULL;
    uint64_t bounce_phys = 0;

    if (ctrl->dead) { ret = -EIO; goto done; }
    if (!sq->sq || sq->num_entries == 0) { ret = -EIO; goto done; }

    bounce = alloc_pages(bounce_order);
    if (!bounce) { ret = -ENOMEM; goto done; }
    memset(bounce, 0, (size_t)PAGE_SIZE << bounce_order);
    if (opcode == NVME_NVM_WRITE) {
        memcpy(bounce, buf, (size_t)total_bytes);
    }
    if (nvme_dma_phys(bounce, &bounce_phys) != 0 ||
        (uint64_t)(uintptr_t)bounce + ((uint64_t)PAGE_SIZE << bounce_order) >
            KERNEL_PHYS_MAX) {
        log_printf(LOG_LEVEL_ERR,
                   "nvme: bounce buffer %p outside the identity-mapped DMA window\n",
                   bounce);
        ret = -EIO;
        goto done;
    }

    /*
     * FIXED (v4.6.0): RPT-§4.18 — build a PRP chain that covers exactly
     * total_bytes (PRP1 + optional PRP2 + a correctly chained PRP list).
     * FIXED (v4.14.0): P1-6 — the chain describes the driver-owned bounce,
     * never the caller's buffer.
     */
    ret = nvme_prp_chain_build(bounce_phys, total_bytes, &prp);
    if (ret < 0) {
        log_printf(LOG_LEVEL_ERR,
                   "nvme: cannot build PRP chain for %llu bytes (ret=%d)\n",
                   (unsigned long long)total_bytes, ret);
        goto done;
    }
    cmd.prp1 = prp.prp1;
    cmd.prp2 = prp.prp2;

    /*
     * Wait for a free submission slot.  The controller's SQHD (now reaped
     * from completions, RPT-§4.19) is the only thing that frees slots, so
     * reap completions while polling.  Bounded by the wall clock.
     */
    {
        uint32_t timeout_ms = nvme_timeout_ms(ctrl);
        uint64_t start_tsc = nvme_rdtsc();
        uint64_t spins = 0;
        for (;;) {
            uint16_t tail = sq->sq_tail;
            uint16_t next_tail = (uint16_t)((tail + 1U) % sq->num_entries);
            if (next_tail != sq->sq_head) {
                memcpy(&sq->sq[tail], &cmd, sizeof(struct nvme_sqe));
                sq->sq_tail = next_tail;
                break;
            }
            struct nvme_cqe discard;
            (void)nvme_reap_one(ctrl, &ctrl->io_cq, &discard);
            if (nvme_deadline_expired(start_tsc, timeout_ms) ||
                ++spins > NVME_SPIN_MAX_ITER) {
                log_printf(LOG_LEVEL_ERR,
                           "nvme: submission queue full (head=%u tail=%u)\n",
                           (unsigned)sq->sq_head, (unsigned)sq->sq_tail);
                /* The controller stopped consuming submissions. */
                ctrl->dead = 1;
                /* FIXED (v4.14.0): P1-6 — fence the wedged controller too.
                 * This command was never copied into the SQ, so its bounce
                 * and PRP chain are safe to free below regardless of the
                 * fence outcome. */
                (void)nvme_controller_fence(ctrl);
                ret = -ETIMEDOUT;
                goto done;   /* command was never submitted: chain is safe */
            }
            asm volatile ("pause" ::: "memory");
        }
    }

    /* Ring the SQ tail doorbell. */
    {
        uint32_t stride = ctrl->doorbell_stride;
        volatile uint32_t *doorbell =
            (volatile uint32_t *)((uintptr_t)ctrl->bar_addr +
                                  NVME_SQ_TDBL(sq->qid, stride));
        __sync_synchronize();
        nvme_write32(doorbell, sq->sq_tail);
    }
    __sync_synchronize();

    /* Wait for this command's completion (CID-matched). */
    struct nvme_cqe cqe;
    memset(&cqe, 0, sizeof(cqe));
    ret = nvme_wait_completion(ctrl, &ctrl->io_cq, cid, &cqe);
    if (ret == -ETIMEDOUT) {
        /*
         * FIXED (v4.6.0): RPT-§11.1 — the old driver freed the PRP chain
         * unconditionally on timeout even though the command is already in
         * the controller's hands and may still DMA it.  A UAF DMA into
         * freed pages would corrupt unrelated kernel memory.
         *
         * FIXED (v4.14.0): P1-6 — first fence the controller: clear CC.EN
         * and wait for CSTS.RDY=0 (best-effort stop for a late DMA).  The
         * controller is then marked dead for good and the PRP list and the
         * bounce are leaked unconditionally: even a device that ignores the
         * disable can only write into memory that is never freed or reused.
         * The call returns -ETIMEDOUT, never a fabricated success.
         */
        ctrl->dead = 1;
        int fenced = nvme_controller_fence(ctrl);
        log_printf(LOG_LEVEL_ERR,
                   "nvme: I/O timeout opcode=%u; controller dead, PRP chain and "
                   "bounce leaked (%s)\n",
                   (unsigned)opcode,
                   fenced ? "fenced: CC.EN=0, CSTS.RDY=0"
                          : "fence unconfirmed");
        nvme_cmd_gate_release(gate);   /* keep the leak + dead discipline */
        return -ETIMEDOUT;
    }
    if (ret < 0) goto done;

    if ((cqe.status & NVME_STATUS_SC_MASK) != NVME_STATUS_SC_SUCCESS) {
        log_printf(LOG_LEVEL_WARN, "nvme: I/O error opcode=%u status=0x%04x\n",
                   opcode, cqe.status);
        ret = -EIO;
        goto done;
    }
    /*
     * FIXED (v4.14.0): P1-6 — the CID-matched completion for a successful
     * read was posted after the controller finished writing the bounce.
     * Order that observation before copying the data to the caller.  The
     * driver is poll-only (no completion ISR), and the command gate is
     * still held here, so no other context can reap or resubmit while the
     * bounce is copied out and freed.
     */
    __sync_synchronize();
    if (opcode == NVME_NVM_READ) {
        memcpy(buf, bounce, (size_t)total_bytes);
    }
    ret = 0;

done:
    nvme_prp_chain_free(&prp);
    if (bounce) free_pages(bounce, bounce_order);
    nvme_cmd_gate_release(gate);
    return ret;
}

/* ================================================================
 * Block Device Operations
 * ================================================================ */

static int nvme_read(struct block_device *bdev, void *buf, uint64_t sector, int count) {
    struct nvme_controller *ctrl = (struct nvme_controller *)bdev->priv;
    if (!ctrl || !ctrl->namespaces || !buf || count <= 0) return -EINVAL;

    struct nvme_namespace *ns = ctrl->namespaces;
    if (ns->block_size == 0) return -EIO;

    /*
     * FIXED (v4.14.0): P1-6 — split the caller's transfer into chunks that
     * fit the driver's 4 KiB bounce block (one command per chunk).  This
     * keeps every DMA target small and driver-owned; it also stays inside
     * any MDTS limit because a single block is at most 4 KiB.
     */
    uint32_t max_blocks = NVME_IO_BOUNCE_MAX_BYTES / ns->block_size;
    if (max_blocks == 0) return -EINVAL;
    uint32_t nsid = ns->nsid;
    uint8_t *out = (uint8_t *)buf;
    while (count > 0) {
        uint32_t n = ((uint32_t)count > max_blocks) ? max_blocks
                                                    : (uint32_t)count;
        int rc = nvme_io_submit(ctrl, NVME_NVM_READ, nsid, sector, n, out);
        if (rc != 0) return rc;
        sector += n;
        out    += (size_t)n * (size_t)ns->block_size;
        count  -= (int)n;
    }
    return 0;
}

static int nvme_write(struct block_device *bdev, const void *buf, uint64_t sector, int count) {
    struct nvme_controller *ctrl = (struct nvme_controller *)bdev->priv;
    if (!ctrl || !ctrl->namespaces || !buf || count <= 0) return -EINVAL;

    struct nvme_namespace *ns = ctrl->namespaces;
    if (ns->block_size == 0) return -EIO;

    uint32_t max_blocks = NVME_IO_BOUNCE_MAX_BYTES / ns->block_size;
    if (max_blocks == 0) return -EINVAL;
    uint32_t nsid = ns->nsid;
    const uint8_t *in = (const uint8_t *)buf;
    while (count > 0) {
        uint32_t n = ((uint32_t)count > max_blocks) ? max_blocks
                                                    : (uint32_t)count;
        int rc = nvme_io_submit(ctrl, NVME_NVM_WRITE, nsid, sector, n,
                                (void *)in);
        if (rc != 0) return rc;
        sector += n;
        in     += (size_t)n * (size_t)ns->block_size;
        count  -= (int)n;
    }
    return 0;
}

/* ================================================================
 * Device Probing and Registration
 * ================================================================ */

static void nvme_free_namespaces(struct nvme_controller *ctrl) {
    struct nvme_namespace *ns = ctrl->namespaces;
    while (ns) {
        struct nvme_namespace *next = ns->next;
        kfree(ns);
        ns = next;
    }
    ctrl->namespaces = NULL;
}

/*
 * FIXED (v4.6.0): RPT-§11.1 — probe/teardown used to kfree() the controller
 * while its admin (and possibly I/O) queues stayed allocated.  This helper
 * releases every driver-owned DMA buffer.  When the controller was marked
 * dead it may still be reading those rings, so they are deliberately leaked
 * instead of being freed under the device.
 */
static void nvme_release_controller(struct nvme_controller *ctrl) {
    if (!ctrl) return;
    nvme_free_namespaces(ctrl);
    if (ctrl->dead) {
        log_printf(LOG_LEVEL_WARN,
                   "nvme: controller is dead; DMA queue memory intentionally leaked\n");
        return;
    }
    /*
     * FIXED (v4.15.0): P2-15 — probe failures after nvme_controller_init()
     * arrive here (identify / I/O-queue / block-device registration failed)
     * with CC.EN still 1.  Fence the controller (clear CC.EN, wait for
     * CSTS.RDY=0) before releasing its queues; when the fence cannot be
     * confirmed the device may still DMA into the rings, so treat it as
     * dead and leak them — the same policy the I/O timeout path uses.
     */
    if (ctrl->bar_addr) {
        int fenced = nvme_controller_fence(ctrl);
        if (!fenced) {
            log_printf(LOG_LEVEL_WARN,
                       "nvme: fence unconfirmed before teardown; leaking DMA queues\n");
            ctrl->dead = 1;
            return;
        }
    }
    nvme_queue_free(&ctrl->admin_sq);
    nvme_queue_free(&ctrl->admin_cq);
    nvme_queue_free(&ctrl->io_sq);
    nvme_queue_free(&ctrl->io_cq);
}

static void nvme_discard_controller(struct nvme_controller *ctrl) {
    if (!ctrl) return;
    /* FIXED (v4.11.0): P1-26 — drop the command-gate slot before the
     * controller memory can be freed; a dead controller keeps its slot
     * until then so that in-flight gate waiters observe ctrl->dead. */
    nvme_cmd_gate_unregister(ctrl);
    nvme_release_controller(ctrl);
    if (!ctrl->dead) kfree(ctrl);
}

static int nvme_probe_device(struct pci_device *pci) {
    struct nvme_controller *ctrl =
        (struct nvme_controller *)kmalloc(sizeof(*ctrl));
    if (!ctrl) return -1;

    memset(ctrl, 0, sizeof(*ctrl));
    spin_init(&ctrl->cmd_lock);
    ctrl->pci_device = pci;

    /* Enable bus mastering and memory space access */
    uint16_t cmd_reg = pci_read_config16(pci->bus, pci->device, pci->function,
                                         PCI_CONFIG_COMMAND);
    cmd_reg |= PCI_CMD_BUS_MASTER | PCI_CMD_MEMORY_SPACE;
    pci_write_config16(pci->bus, pci->device, pci->function,
                       PCI_CONFIG_COMMAND, cmd_reg);

    /* Get BAR0 (MMIO base).
     * FIXED (v4.2.1): bars[] is now uint64_t for 64-bit BAR support.  (BUG-DRV-H8) */
    uint64_t bar0 = pci->bars[0];
    if (!bar0 || (bar0 & PCI_BAR_IO)) {
        log_printf(LOG_LEVEL_WARN, "nvme: BAR0 is not a valid MMIO BAR\n");
        kfree(ctrl);
        return -1;
    }

    /* FIXED (v4.4.4): P2-11 — NVMe: use uint64_t mask for 64-bit BAR.
     * PCI_BAR_MEM_MASK (0xFFFFFFF0U) is 32-bit and would truncate the upper
     * 32 bits of a BAR above 4GB.  Use ~0xFULL to clear only the BAR type
     * bits (bits 0-3) while preserving the full 64-bit address. */
    /*
     * FIXED (v4.7.3): map the BAR instead of using the physical address.
     *
     * QEMU exposes the NVMe registers at 0xfebf0000, i.e. outside the 1 GiB
     * identity map.  The old cast made the very first register read fault at
     * CR2=BAR+0x14 and panic the boot (audit B-04 and the accompanying
     * nvme_panic log).  pci_map_bar_mmio() probes the BAR size and maps it
     * into the kernel high-half arena.
     */
    {
        uint64_t bar_size = 0;
        void *mapped = pci_map_bar_mmio(pci, 0, &bar_size);
        if (!mapped) {
            log_printf(LOG_LEVEL_ERR, "nvme: cannot map BAR0 (0x%llx)\n",
                       (unsigned long long)(bar0 & ~0xFULL));
            kfree(ctrl);
            return -1;
        }
        ctrl->bar_addr = (volatile uint32_t *)mapped;
        log_printf(LOG_LEVEL_INFO,
                   "nvme: BAR0 mapper ready (size=0x%llx)\n",
                   (unsigned long long)bar_size);
    }

    /* Check for MSI-X capability */
    uint8_t msix_cap = pci_find_capability(pci, PCI_CAP_ID_MSIX);
    if (msix_cap) {
        ctrl->msix_enabled = 1;
        log_printf(LOG_LEVEL_INFO, "nvme: MSI-X capability found\n");
    }

    /*
     * FIXED (v4.11.0): P1-26 — enroll the controller in the command-gate
     * table before the first admin command, so every submit/wait path uses
     * the gate from the very first identify.
     */
    if (nvme_cmd_gate_register(ctrl) != 0) {
        log_printf(LOG_LEVEL_ERR, "nvme: too many controllers for the command gate\n");
        kfree(ctrl);
        return -1;
    }

    /* Initialize controller */
    if (nvme_controller_init(ctrl) != 0) {
        log_printf(LOG_LEVEL_WARN, "nvme: controller init failed\n");
        nvme_discard_controller(ctrl);
        return -1;
    }

    /* Identify controller and namespaces */
    if (nvme_identify(ctrl) != 0) {
        log_printf(LOG_LEVEL_WARN, "nvme: identify failed\n");
        nvme_discard_controller(ctrl);
        return -1;
    }

    /* Create I/O queues */
    if (nvme_create_io_queues(ctrl) != 0) {
        log_printf(LOG_LEVEL_WARN, "nvme: I/O queue creation failed\n");
        nvme_discard_controller(ctrl);
        return -1;
    }

    /* Register block device */
    if (ctrl->namespaces) {
        struct nvme_namespace *ns = ctrl->namespaces;

        memset(&ctrl->bdev, 0, sizeof(ctrl->bdev));
        /*
         * FIXED (v4.11.0): P2-53 — unique names.  Every controller used to
         * be called "nvme0"; block_dev_register() rejects the duplicate, but
         * the return value was ignored and the controller was linked into
         * the driver list anyway, leaving a namespace that no /dev name
         * pointed at.  Use nvme%d, check the registration result and tear
         * the controller down on failure.
         */
        {
            int idx = nvme_next_bdev_index;
            char digits[12];
            int dn = 0;
            if (idx == 0) digits[dn++] = '0';
            while (idx > 0 && dn < (int)sizeof(digits)) {
                digits[dn++] = (char)('0' + (idx % 10));
                idx /= 10;
            }
            size_t pos = 0;
            const char *prefix = "nvme";
            while (prefix[pos] && pos + 1 < sizeof(ctrl->bdev.name)) {
                ctrl->bdev.name[pos] = prefix[pos];
                pos++;
            }
            for (int i = dn - 1; i >= 0 && pos + 1 < sizeof(ctrl->bdev.name); i--) {
                ctrl->bdev.name[pos++] = digits[i];
            }
            ctrl->bdev.name[pos] = '\0';
        }
        ctrl->bdev.block_size = ns->block_size;
        ctrl->bdev.total_sectors = ns->block_count;
        ctrl->bdev.read = nvme_read;
        ctrl->bdev.write = nvme_write;
        ctrl->bdev.ioctl = NULL;
        ctrl->bdev.priv = (void *)ctrl;  /* FIXED (v4.4.4): P2-12 — driver uses bdev->priv */

        int reg_ret = block_dev_register(&ctrl->bdev);
        if (reg_ret != 0) {
            log_printf(LOG_LEVEL_ERR,
                       "nvme: block device '%s' registration rejected (%d)\n",
                       ctrl->bdev.name, reg_ret);
            nvme_discard_controller(ctrl);
            return -1;
        }
        nvme_next_bdev_index++;

        log_printf(LOG_LEVEL_INFO, "nvme: block device '%s' registered\n",
                   ctrl->bdev.name);
    }

    /* Add to global list */
    ctrl->next = nvme_ctrl_list;
    nvme_ctrl_list = ctrl;

    return 0;
}

/* ================================================================
 * Driver Entry Point
 * ================================================================ */

void nvme_init(void) {
    log_printf(LOG_LEVEL_INFO, "nvme: probing for NVMe controllers...\n");

    struct pci_device *pci = pci_get_device_list();
    int found = 0;
    int matched = 0;   /* R-02: matching PCI devices, regardless of outcome */

    while (pci) {
        if (pci->class_code == NVME_PCI_CLASS &&
            pci->subclass == NVME_PCI_SUBCLASS &&
            pci->prog_if == NVME_PCI_PROG_IF) {
            log_printf(LOG_LEVEL_INFO,
                       "nvme: found device at %02x:%02x.%x [%04x:%04x]\n",
                       pci->bus, pci->device, pci->function,
                       pci->vendor_id, pci->device_id);

            matched++;
            if (nvme_probe_device(pci) == 0) {
                found++;
            }
        }
        pci = pci->next;
    }

    /* FIXED (v4.5.2): R-02 — record the real outcome (see g_nvme_status). */
    if (matched == 0) {
        g_nvme_status = NVME_DRV_ABSENT;
        log_printf(LOG_LEVEL_INFO,
                   "nvme: no NVMe controller present on the PCI bus\n");
    } else if (found == 0) {
        g_nvme_status = NVME_DRV_FAILED;
        log_printf(LOG_LEVEL_WARN,
                   "nvme: %d controller(s) found, none initialized (driver failure)\n",
                   matched);
    } else {
        g_nvme_status = NVME_DRV_READY;
    }

    log_printf(LOG_LEVEL_INFO, "nvme: %d controller(s) initialized\n", found);
}

/*
 * FIXED (v4.4.1): NVMe-001 — NVMe basic I/O verification test.
 * Reads controller identity data to verify the NVMe controller
 * is functional.  Skips silently if no controller is detected.
 */
void nvme_verify_test(void) {
    log_printf(LOG_LEVEL_INFO, "nvme: basic I/O verification test...\n");

    if (nvme_ctrl_list == NULL) {
        log_printf(LOG_LEVEL_INFO, "nvme: no controller detected, test skipped\n");
        return;
    }

    /* Use the first controller to verify I/O */
    struct nvme_controller *ctrl = nvme_ctrl_list;
    if (ctrl->dead) {
        log_printf(LOG_LEVEL_WARN, "nvme: controller is dead, verification skipped\n");
        return;
    }

    /*
     * FIXED (v4.6.0): RPT-§11.1 — the controller DMAs 4096 bytes, so the
     * Identify buffer must be a full page; a kmalloc'ed 2728-byte struct
     * only worked by slab-size luck.
     */
    void *id_buf = alloc_page();
    if (!id_buf) {
        log_printf(LOG_LEVEL_WARN, "nvme: verify test: allocation failed\n");
        return;
    }
    memset(id_buf, 0, PAGE_SIZE);
    struct nvme_identify_ctrl *id_ctrl = (struct nvme_identify_ctrl *)id_buf;

    struct nvme_sqe cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.opcode = NVME_ADMIN_IDENTIFY;
    cmd.nsid = 0;
    cmd.prp1 = (uint64_t)(uintptr_t)id_buf;
    cmd.cdw10 = NVME_IDENTIFY_CTRL;

    struct nvme_cqe result;
    memset(&result, 0, sizeof(result));
    int ret = nvme_admin_cmd(ctrl, &cmd, &result);
    if (ret == -ETIMEDOUT) {
        /* Device may still be writing this page: leak it on purpose. */
        log_printf(LOG_LEVEL_ERR, "nvme: identity read timed out\n");
        return;
    }
    if (ret == 0 && (result.status & NVME_STATUS_SC_MASK) == NVME_STATUS_SC_SUCCESS) {
        /* FIXED (v4.5.2): R-02 — no "%.Ns" precision in the formatter. */
        char model[41];
        memcpy(model, id_ctrl->mn, 40);
        model[40] = '\0';
        log_printf(LOG_LEVEL_INFO, "nvme: identity read OK, model=%s\n", model);
    } else {
        log_printf(LOG_LEVEL_WARN, "nvme: identity read failed (status=0x%04x)\n",
                   result.status);
    }

    free_page(id_buf);
}
