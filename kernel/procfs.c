/*
 * procfs.c - /proc filesystem implementation for AuroraOS
 *
 * Provides virtual files that expose kernel information:
 *   /proc/cpuinfo    - CPU vendor and feature info (CPUID)
 *   /proc/meminfo    - Memory usage statistics
 *   /proc/uptime     - System uptime in seconds
 *   /proc/version    - Kernel version string
 *   /proc/mounts     - List of mounted filesystems
 *   /proc/self/stat  - Current process PID, state, and perf counters
 *   /proc/self/maps  - Current process memory map (CoolPotOS-inspired)
 *   /proc/self/cmdline - Current process command line (CoolPotOS-inspired)
 *   /proc/interrupts - IRQ vector counts per CPU (CoolPotOS-inspired)
 *   /proc/filesystems- Supported filesystem types
 *   /proc/cmdline    - Kernel command line
 *   /proc/kmsg       - Kernel log ring buffer (CoolPotOS-inspired)
 *   /proc/efi        - UEFI Runtime Services handoff state (S9: mode,
 *                      region count, SetVirtualAddressMap status, table
 *                      address/revision)
 *
 * Each file is backed by a function that generates its content on read.
 * Uses the existing VFS infrastructure (struct file_ops, struct inode,
 * struct super_block, struct dentry).
 *
 * FIXED (v4.6.0): RPT-§4.9 / RPT-§10.3 —
 *   - every lookup-created inode starts with refcount == 1, a real mode,
 *     a real (dev,ino) identity and a heap-owned name; the dentry binding
 *     takes that creation reference over, so close/dentry eviction no
 *     longer frees an inode that is still cached (the v4.5.0 heap_allocated
 *     shortcut did exactly that: `cat /proc/version` twice / a dentry
 *     eviction after close was a UAF);
 *   - partial reads resume at *offset instead of discarding the rest of the
 *     generated content;
 *   - /proc and /proc/self implement getdents;
 *   - /proc/self/maps hides the <1 GiB kernel identity map and walks the
 *     page table with preemption disabled;
 *   - /proc/interrupts reports truncation instead of silently stopping.
 */

#include "procfs.h"
#include "fs.h"
#include "vfs.h"
#include "sched.h"
#include "perf.h"
#include "mem.h"
/* FIXED (v4.11.0): P2-30 — pagetable.h was only needed by the old
 * page-table walk in read_self_maps(); maps is now rendered from the VMA
 * list, so the include is gone. */
#include "cmdline.h"
#include "efi_runtime.h"      /* S9: /proc/efi runtime-services status */
#include "include/log.h"
#include "include/kstdio.h"
#include "include/version.h"
#include "include/errno.h"   /* FIXED (v4.5.0): P0-22 — ENOMEM etc. */
#include "include/selftest.h"  /* FIXED (v4.4.3): P2-2.2 — /proc/selftest */
#include <string.h>
#include <stdint.h>

/* ================================================================
 * Procfs inode private data
 * ================================================================ */
#define PROC_INODE_FILE    0
#define PROC_INODE_ROOT    1
#define PROC_INODE_SELF    2

/* Device id for procfs instances (diagnostics / *at paths). */
#define PROCFS_DEV_ID      0x00000300u

/* Kernel identity map (0..1 GiB) is never shown to userspace. */
#define PROCFS_HIDDEN_LIMIT  0x40000000ULL

struct procfs_inode_data {
    struct procfs_entry *entry;  /* pointer to the procfs entry */
    int type;                    /* PROC_INODE_* */
    int is_dir;                  /* 1 for the /proc/self directory */
};

/* ================================================================
 * Forward declarations
 * ================================================================ */
static struct file_ops procfs_file_ops;
static struct file_ops procfs_dir_ops;
static int procfs_lookup(struct inode *dir, struct dentry *dentry);
static int procfs_self_lookup(struct inode *dir, struct dentry *dentry);
static int read_self_maps(char *buf, size_t size);
static int read_self_stat(char *buf, size_t size);
static int read_self_cmdline(char *buf, size_t size);
static int read_ps(char *buf, size_t size);   /* 1.0 backlog S10 */
static int output_region(char *buf, size_t size, uint64_t start, uint64_t end, int flags);
static int u64toa_hex_append(char *buf, size_t size, uint64_t val);

/* Synthetic inode numbers for diagnostics (one counter, never reused) */
static uint32_t procfs_next_ino = 1;

/* ================================================================
 * Inode construction (v4.6.0 reference protocol)
 * ================================================================ */

/* Allocate a procfs inode with a heap-owned name (the VFS generic release
 * frees name/symlink_target/priv/inode).  Returns with refcount == 1: the
 * dentry binding takes that creation reference over. */
static struct inode *procfs_alloc_inode(const char *name, int type, int is_dir,
                                        struct procfs_entry *entry) {
    struct inode *inode = (struct inode *)kmalloc(sizeof(*inode));
    if (!inode) return NULL;
    memset(inode, 0, sizeof(*inode));
    /* FIXED (v4.7.0): mark the inode as heap-owned so vfs_iput() actually
     * releases it (and its priv/name) at the last reference.  Without this
     * flag every lookup-created inode in this pseudo-filesystem leaked
     * forever — a busy /proc walk exhausted the slab. */
    inode->heap_allocated = 1;

    struct procfs_inode_data *data =
        (struct procfs_inode_data *)kmalloc(sizeof(*data));
    if (!data) { kfree(inode); return NULL; }
    memset(data, 0, sizeof(*data));

    char *name_copy = NULL;
    if (name) {
        size_t nlen = strlen(name);
        name_copy = (char *)kmalloc(nlen + 1);
        if (!name_copy) { kfree(data); kfree(inode); return NULL; }
        memcpy(name_copy, name, nlen + 1);
    }

    data->entry  = entry;
    data->type   = type;
    data->is_dir = is_dir;

    inode->name     = name_copy;
    inode->priv     = data;
    inode->is_dir   = is_dir;
    inode->ops      = is_dir ? &procfs_dir_ops : &procfs_file_ops;
    /* FIXED (v4.13.0): AUDIT-P2-20 — /proc/kmsg exposes the raw kernel log
     * (including %p pointer values); keep it root-only instead of 0444. */
    inode->mode     = is_dir ? 0555 : 0444;
    if (!is_dir && name && strcmp(name, "kmsg") == 0) inode->mode = 0400;
    inode->nlink    = is_dir ? 2 : 1;
    inode->refcount = 1;                 /* creation reference */
    inode->dev      = PROCFS_DEV_ID;
    inode->ino      = procfs_next_ino++;
    return inode;
}

/* ================================================================
 * Helper: append functions for building strings
 * ================================================================ */

static int append_str(char *buf, size_t size, const char *s) {
    int n = 0;
    for (const char *p = s; *p && n < (int)size - 1; p++, n++)
        buf[n] = *p;
    return n;
}

static int u64toa_append(char *buf, size_t size, uint64_t val) {
    char tmp[21];
    int tn = 0;
    if (val == 0) tmp[tn++] = '0';
    while (val > 0 && tn < 20) { tmp[tn++] = '0' + (int)(val % 10); val /= 10; }
    int n = 0;
    for (int i = tn - 1; i >= 0 && n < (int)size - 1; i--)
        buf[n++] = tmp[i];
    return n;
}

static int itoa_append(char *buf, size_t size, int val) {
    int n = 0;
    if (val < 0) {
        if (n < (int)size - 1) buf[n++] = '-';
        unsigned int uv = (unsigned int)(-(val + 1)) + 1U;
        n += u64toa_append(buf + n, size - (size_t)n, uv);
    } else {
        n += u64toa_append(buf + n, size - (size_t)n, (uint64_t)val);
    }
    return n;
}

/* ================================================================
 * Read functions for each /proc file
 * ================================================================ */

/*
 * read_cpuinfo: Returns CPU vendor string and feature info from CPUID.
 */
static int read_cpuinfo(char *buf, size_t size) {
    if (size < 256) return -1;
    int len = 0;

#ifdef __x86_64__
    /* FIXED (v4.2.9): BUG-CPUID-NONX86 — Architecture guard: cpuid
     * instruction is only available on x86.  Non-x86 targets return
     * generic CPU info. */

    /* Read CPUID leaf 0: vendor string in EBX:EDX:ECX */
    uint32_t ebx, ecx, edx;
    uint32_t max_leaf;

    asm volatile ("cpuid"
        : "=a"(max_leaf), "=b"(ebx), "=c"(ecx), "=d"(edx)
        : "a"(0));

    char vendor[13];
    ((uint32_t *)vendor)[0] = ebx;
    ((uint32_t *)vendor)[1] = edx;
    ((uint32_t *)vendor)[2] = ecx;
    vendor[12] = '\0';

    len += append_str(buf + len, size - (size_t)len, "vendor_id       : ");
    len += append_str(buf + len, size - (size_t)len, vendor);
    len += append_str(buf + len, size - (size_t)len, "\n");

    /* CPUID leaf 1: feature info */
    if (max_leaf >= 1) {
        uint32_t eax;
        asm volatile ("cpuid"
            : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
            : "a"(1), "c"(0));

        uint32_t family = (eax >> 8) & 0xF;
        uint32_t model  = (eax >> 4) & 0xF;
        if (family == 0xF) family += (eax >> 20) & 0xFF;
        if (family == 0x6 || family == 0xF) model |= ((eax >> 16) & 0xF) << 4;

        len += append_str(buf + len, size - (size_t)len, "cpu family      : ");
        len += itoa_append(buf + len, size - (size_t)len, (int)family);
        len += append_str(buf + len, size - (size_t)len, "\n");
        len += append_str(buf + len, size - (size_t)len, "model           : ");
        len += itoa_append(buf + len, size - (size_t)len, (int)model);
        len += append_str(buf + len, size - (size_t)len, "\n");

        /* Feature flags */
        len += append_str(buf + len, size - (size_t)len, "flags           :");
        if (edx & (1 << 0))  len += append_str(buf + len, size - (size_t)len, " fpu");
        if (edx & (1 << 4))  len += append_str(buf + len, size - (size_t)len, " tsc");
        if (edx & (1 << 5))  len += append_str(buf + len, size - (size_t)len, " msr");
        if (edx & (1 << 8))  len += append_str(buf + len, size - (size_t)len, " cx8");
        if (edx & (1 << 11)) len += append_str(buf + len, size - (size_t)len, " sep");
        if (edx & (1 << 23)) len += append_str(buf + len, size - (size_t)len, " mmx");
        if (edx & (1 << 25)) len += append_str(buf + len, size - (size_t)len, " sse");
        if (edx & (1 << 26)) len += append_str(buf + len, size - (size_t)len, " sse2");
        if (ecx & (1 << 0))  len += append_str(buf + len, size - (size_t)len, " sse3");
        if (ecx & (1 << 9))  len += append_str(buf + len, size - (size_t)len, " ssse3");
        if (ecx & (1 << 19)) len += append_str(buf + len, size - (size_t)len, " sse4.1");
        if (ecx & (1 << 20)) len += append_str(buf + len, size - (size_t)len, " sse4.2");
        if (ecx & (1 << 28)) len += append_str(buf + len, size - (size_t)len, " avx");
        if (edx & (1 << 28)) len += append_str(buf + len, size - (size_t)len, " htt");
        if (edx & (1 << 29)) len += append_str(buf + len, size - (size_t)len, " tm");
        if (ecx & (1 << 30)) len += append_str(buf + len, size - (size_t)len, " rdrand");
        len += append_str(buf + len, size - (size_t)len, "\n");
    }

    if (len >= (int)size) len = (int)size - 1;
    buf[len] = '\0';
    return len;

#else
    /* FIXED (v4.2.9): BUG-CPUID-NONX86 — Non-x86: return generic CPU info */
    len += append_str(buf + len, size - (size_t)len, "vendor_id       : generic\n");
    len += append_str(buf + len, size - (size_t)len, "cpu family      : 0\n");
    len += append_str(buf + len, size - (size_t)len, "model           : 0\n");
    if (len >= (int)size) len = (int)size - 1;
    buf[len] = '\0';
    return len;
#endif
}

/*
 * read_meminfo: Returns memory usage statistics.
 */
static int read_meminfo(char *buf, size_t size) {
    if (size < 256) return -1;
    uint64_t total, fre, used;
    mem_get_stats(&total, &fre, &used);

    int len = 0;
    len += append_str(buf + len, size - (size_t)len, "MemTotal:        ");
    len += u64toa_append(buf + len, size - (size_t)len, total / 1024);
    len += append_str(buf + len, size - (size_t)len, " kB\n");
    len += append_str(buf + len, size - (size_t)len, "MemFree:         ");
    len += u64toa_append(buf + len, size - (size_t)len, fre / 1024);
    len += append_str(buf + len, size - (size_t)len, " kB\n");
    len += append_str(buf + len, size - (size_t)len, "MemUsed:         ");
    len += u64toa_append(buf + len, size - (size_t)len, used / 1024);
    len += append_str(buf + len, size - (size_t)len, " kB\n");

    if (len >= (int)size) len = (int)size - 1;
    buf[len] = '\0';
    return len;
}

/*
 * read_uptime: Returns system uptime in seconds.
 */
static int read_uptime(char *buf, size_t size) {
    if (size < 32) return -1;
    uint64_t ticks = perf_get_ticks();
    uint64_t ns = perf_ticks_to_ns(ticks);
    uint64_t sec = ns / 1000000000ULL;

    int len = 0;
    len += u64toa_append(buf + len, size - (size_t)len, sec);
    len += append_str(buf + len, size - (size_t)len, ".00\n");

    if (len >= (int)size) len = (int)size - 1;
    buf[len] = '\0';
    return len;
}

/*
 * read_version: Returns kernel version string.
 */
static int read_version(char *buf, size_t size) {
    /* FIXED (v4.2.3): Use actual version from version.h instead of hardcoded "v3.0.2" */
    const char *version = AURORAOS_VERSION "\n";
    int len = 0;
    for (const char *p = version; *p && len < (int)size - 1; p++)
        buf[len++] = *p;
    buf[len] = '\0';
    return len;
}

/*
 * read_mounts: Returns list of mounted filesystems.
 */
static int read_mounts(char *buf, size_t size) {
    if (!buf || size < 64) return -1;
    /*
     * FIXED (v4.7.3): was two hard-coded lines ("ramfs /", "proc /proc").
     * The audit saw a system with /dev, /sys and /tmp mounted while
     * /proc/mounts listed neither (B-07).  The VFS now records every mount
     * and this function renders that registry.
     */
    int n = vfs_list_mounts(buf, size);
    if (n < 0) return -1;
    return n;
}

/*
 * read_self_cmdline: Returns the command line of the current process.
 * Inspired by CoolPotOS's /proc/<pid>/cmdline.
 */
static int read_self_cmdline(char *buf, size_t size) {
    if (size < 64) return -1;
    if (!current) return -1;

    int len = 0;
    /* Use the process name as the command line for now.
     * In a full implementation, this would return the argv array
     * passed to execve(). */
    for (char *p = current->name; *p && len < (int)size - 1; p++)
        buf[len++] = *p;
    if (len < (int)size - 1) buf[len++] = '\n';

    if (len >= (int)size) len = (int)size - 1;
    buf[len] = '\0';
    return len;
}

/* Emit one maps line unless the region belongs to the kernel identity map.
 * FIXED (v4.6.0): RPT-§10.3 — the old walk printed the 0..1 GiB kernel
 * layout to userspace (KASLR is decorative here, so that was the true
 * kernel layout). */
static int maps_emit(char *buf, size_t size, uint64_t start, uint64_t end,
                     int flags) {
    if (start < PROCFS_HIDDEN_LIMIT) return 0;   /* hide kernel identity map */
    return output_region(buf, size, start, end, flags);
}

/*
 * read_self_maps: Returns the memory map of the current process.
 *
 * FIXED (v4.11.0): P2-30 — rendered from the task's VMA list instead of the
 * old page-table walk.
 *
 * The previous implementation stepped through the full 128 TiB user address
 * space 4 KiB at a time (with 512 GiB / 1 GiB / 2 MiB skips for empty
 * levels) while preemption was disabled, and regenerated the whole file on
 * every read.  A process with a large populated address space (or merely
 * many page-table pages) made every /proc/self/maps read an O(address
 * space) walk with the CPU unable to reschedule; the walk also raced with
 * concurrent munmap (freed page tables) and reported whatever the PTEs
 * happened to say rather than the regions the process actually owns.
 *
 * The VMA list (task->vm_areas) is the authoritative description of the
 * user regions and carries the same VM_READ/VM_WRITE/VM_EXEC flags that
 * were used to build the PTEs, so the file is rendered in O(#VMAs) with no
 * page-table walking at all.  The list is modified by mmap/munmap/brk/fork
 * of other threads sharing this address space, so both the traversal and
 * the output stay inside vma_lock: emitting a maps line is plain string
 * formatting (no I/O, no allocation), so the critical section is short and
 * VMA nodes cannot be freed under us (UAF).
 *
 * Output is address-ordered like Linux: among the not-yet-emitted VMAs we
 * repeatedly pick the smallest vm_start greater than the last one emitted
 * (selection sort, bounded by PROCFS_MAPS_MAX_VMAS).  Empty/degenerate
 * region entries are skipped.  The kernel identity map is still filtered by
 * maps_emit().
 */
#define PROCFS_MAPS_MAX_VMAS 64

static int read_self_maps(char *buf, size_t size) {
    if (size < 512) return -1;
    if (!current) return -1;

    int len = 0;
    int truncated = 0;
    uint64_t last_start = 0;
    int emitted = 0;

    spin_lock(&current->vma_lock);

    while (emitted < PROCFS_MAPS_MAX_VMAS) {
        struct vm_area *best = NULL;
        for (struct vm_area *v = current->vm_areas; v; v = v->next) {
            if (v->vm_end <= v->vm_start) continue;
            if (emitted > 0 && v->vm_start <= last_start) continue;
            if (!best || v->vm_start < best->vm_start) best = v;
        }
        if (!best) break;

        last_start = best->vm_start;
        emitted++;

        int flags = 0;
        if (best->vm_flags & VM_READ)  flags |= 4;   /* r-- */
        if (best->vm_flags & VM_WRITE) flags |= 2;   /* -w- */
        if (best->vm_flags & VM_EXEC)  flags |= 1;   /* --x */

        len += maps_emit(buf + len, size - (size_t)len,
                         best->vm_start, best->vm_end, flags);
        if (len >= (int)size - 1) {
            truncated = 1;
            break;
        }
    }

    /* More VMAs than the rendering budget: say so instead of pretending the
     * list ended here. */
    if (!truncated && emitted >= PROCFS_MAPS_MAX_VMAS) {
        struct vm_area *v = current->vm_areas;
        int total = 0;
        for (; v; v = v->next) {
            if (v->vm_end > v->vm_start) total++;
        }
        if (total > PROCFS_MAPS_MAX_VMAS) truncated = 1;
    }

    spin_unlock(&current->vma_lock);

    if (truncated && len < (int)size - 1) {
        len += append_str(buf + len, size - (size_t)len, "[truncated]\n");
    }
    if (len >= (int)size) len = (int)size - 1;
    buf[len] = '\0';
    return len;
}

/*
 * Helper: Output a single memory region line in /proc/self/maps format.
 * Format: "start-end flags offset dev inode path"
 */
static int output_region(char *buf, size_t size,
                         uint64_t start, uint64_t end, int flags) {
    if (size < 96) return 0;
    int len = 0;

    /* Start address */
    len += u64toa_hex_append(buf + len, size - (size_t)len, start);
    len += append_str(buf + len, size - (size_t)len, "-");
    /* End address */
    len += u64toa_hex_append(buf + len, size - (size_t)len, end);
    len += append_str(buf + len, size - (size_t)len, " ");

    /* Permissions: rwxp */
    buf[len++] = (flags & 4) ? 'r' : '-';
    buf[len++] = (flags & 2) ? 'w' : '-';
    buf[len++] = (flags & 1) ? 'x' : '-';
    buf[len++] = 'p';
    len += append_str(buf + len, size - (size_t)len, " 00000000 00:00 0");

    /* Path hint */
    if (start >= 0x7FFF00000000ULL) {
        len += append_str(buf + len, size - (size_t)len, "          [stack]");
    } else if (start >= 0x60000000ULL && start < 0x70000000ULL) {
        len += append_str(buf + len, size - (size_t)len, "          [heap]");
    } else if (start < 0x200000ULL) {
        len += append_str(buf + len, size - (size_t)len, "          [text]");
    }

    if (len < (int)size - 1) buf[len++] = '\n';
    return len;
}

/*
 * Helper: Convert uint64_t to hex string and append to buffer.
 */
static int u64toa_hex_append(char *buf, size_t size, uint64_t val) {
    char tmp[17];
    int tn = 0;
    if (val == 0) tmp[tn++] = '0';
    while (val > 0 && tn < 16) {
        int d = (int)(val & 0xF);
        tmp[tn++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        val >>= 4;
    }
    /* Pad to 16 hex digits */
    int n = 0;
    while (tn < 16 && n < (int)size - 1) { buf[n++] = '0'; tn++; }
    for (int i = tn - 1; i >= 0 && n < (int)size - 1; i--)
        buf[n++] = tmp[i];
    return n;
}

/*
 * read_self_stat: Returns current process PID and state.
 */
static int read_self_stat(char *buf, size_t size) {
    if (size < 256) return -1;
    int len = 0;

    if (current) {
        len += itoa_append(buf + len, size - (size_t)len, current->pid);
        len += append_str(buf + len, size - (size_t)len, " (");
        /* Process name */
        for (char *p = current->name; *p && len < (int)size - 1; p++)
            buf[len++] = *p;
        len += append_str(buf + len, size - (size_t)len, ") ");

        /* State */
        char state_char = 'R';
        switch (current->state) {
            case TASK_RUNNING: state_char = 'R'; break;
            case TASK_READY:   state_char = 'R'; break;
            case TASK_BLOCKED: state_char = 'S'; break;
            case TASK_ZOMBIE:  state_char = 'Z'; break;
            case TASK_DEAD:    state_char = 'X'; break;
        }
        /* FIXED (v4.6.0): RPT-§10.3 — SIGSTOP is represented by
         * task_struct.stopped (the task stays TASK_BLOCKED), so report the
         * POSIX 'T' state here rather than relying on a task_state_t value. */
        if (current->stopped && current->state == TASK_BLOCKED) state_char = 'T';
        if (len < (int)size - 1) buf[len++] = state_char;
        if (len < (int)size - 1) buf[len++] = '\n';

        /* Per-process performance counters */
        len += append_str(buf + len, size - (size_t)len, "syscall_count: ");
        len += u64toa_append(buf + len, size - (size_t)len, current->syscall_count);
        len += append_str(buf + len, size - (size_t)len, "\n");

        len += append_str(buf + len, size - (size_t)len, "page_faults: ");
        len += u64toa_append(buf + len, size - (size_t)len, current->page_fault_count);
        len += append_str(buf + len, size - (size_t)len, "\n");

        len += append_str(buf + len, size - (size_t)len, "cpu_ticks: ");
        len += u64toa_append(buf + len, size - (size_t)len, current->cpu_ticks);
        len += append_str(buf + len, size - (size_t)len, "\n");

        len += append_str(buf + len, size - (size_t)len, "cswitch: ");
        len += u64toa_append(buf + len, size - (size_t)len, current->cswitch_count);
        len += append_str(buf + len, size - (size_t)len, "\n");
    }

    if (len >= (int)size) len = (int)size - 1;
    buf[len] = '\0';
    return len;
}

/*
 * read_interrupts: Returns IRQ counts per CPU (CoolPotOS-inspired).
 *
 * FIXED (v4.6.0): RPT-§10.3 — the counters live in struct perf_stats and
 * are 64-bit aligned fields written from IRQ context (atomic single loads
 * on x86-64); a spinlock here would deadlock against the IRQ handler that
 * updates them.  Instead the output explicitly reports truncation instead
 * of silently ending mid-table.
 */
static int read_interrupts(char *buf, size_t size) {
    if (size < 512) return -1;
    int len = 0;
    int truncated = 0;

    len += append_str(buf + len, size - (size_t)len, "           CPU0       \n");

    for (int i = 0; i < 256; i++) {
        if (perf.irq_counts[i].count > 0 || perf.irq_counts[i].name) {
            if (len >= (int)size - 80) { truncated = 1; break; }
            /* Vector number */
            len += append_str(buf + len, size - (size_t)len, "  ");
            len += itoa_append(buf + len, size - (size_t)len, i);
            len += append_str(buf + len, size - (size_t)len, ": ");

            /* IRQ name */
            const char *irq_name = perf.irq_counts[i].name;
            if (irq_name) {
                len += append_str(buf + len, size - (size_t)len, irq_name);
            } else {
                len += append_str(buf + len, size - (size_t)len, "unknown");
            }

            /* Padding */
            int name_len = 0;
            if (irq_name) for (const char *p = irq_name; *p; p++) name_len++;
            else name_len = 7;
            for (int j = name_len; j < 16; j++)
                if (len < (int)size - 1) buf[len++] = ' ';

            /* Count */
            len += u64toa_append(buf + len, size - (size_t)len, perf.irq_counts[i].count);
            if (len < (int)size - 1) buf[len++] = '\n';
        }
    }

    if (truncated && len < (int)size - 1) {
        len += append_str(buf + len, size - (size_t)len, "[truncated]\n");
    }

    if (len >= (int)size) len = (int)size - 1;
    buf[len] = '\0';
    return len;
}

/*
 * read_filesystems: Returns supported filesystem types.
 */
static int read_filesystems(char *buf, size_t size) {
    if (size < 128) return -1;
    int len = 0;

    /* FIXED (v4.7.3): list every filesystem this kernel actually carries.
     * devtmpfs/fat32/squashfs were missing although they are mounted or
     * readable (audit B-07). */
    len += append_str(buf + len, size - (size_t)len, "nodev   proc\n");
    len += append_str(buf + len, size - (size_t)len, "nodev   sysfs\n");
    len += append_str(buf + len, size - (size_t)len, "nodev   devtmpfs\n");
    len += append_str(buf + len, size - (size_t)len, "nodev   tmpfs\n");
    len += append_str(buf + len, size - (size_t)len, "        ramfs\n");
    len += append_str(buf + len, size - (size_t)len, "        ext2\n");
    len += append_str(buf + len, size - (size_t)len, "        fat32\n");
    len += append_str(buf + len, size - (size_t)len, "        squashfs\n");

    if (len >= (int)size) len = (int)size - 1;
    buf[len] = '\0';
    return len;
}

/*
 * read_cmdline: Returns kernel command line (CoolPotOS-inspired).
 */
static int read_cmdline(char *buf, size_t size) {
    if (size < 64) return -1;
    const char *cmdline = cmdline_get();
    int len = 0;
    for (const char *p = cmdline; *p && len < (int)size - 1; p++)
        buf[len++] = *p;
    if (len < (int)size - 1) buf[len++] = '\n';
    buf[len] = '\0';
    return len;
}

/*
 * read_kmsg: Returns kernel log ring buffer (CoolPotOS-inspired).
 */
static int read_kmsg(char *buf, size_t size) {
    if (size < 256) return -1;
    return log_ring_read(buf, size);
}

/*
 * read_efi: UEFI Runtime Services handoff state (S9).
 *
 * Before S9 this state was only visible in the boot log / self-test output;
 * user space had no way to ask whether the kernel adopted the runtime table,
 * in which addressing mode, how many runtime code/data ranges the loader
 * published, or whether SetVirtualAddressMap() succeeded.  The file is a
 * plain read-only procfs node rendered from ONE efi_runtime snapshot so all
 * lines describe the same boot-time state.
 *
 * Stable line format (parsed by scripts/verify_s9_proc_efi.sh and by
 * `make doc-check`):
 *   mode=virtual | mode=physical | mode=off
 *   regions=<n>
 *   set_virtual=0x<EFI_STATUS>
 *   table=0x<address> revision=<major>.<minor>
 */
static int read_efi(char *buf, size_t size) {
    if (!buf || size < 96) return -1;

    struct efi_runtime_status st;
    efi_runtime_get_status(&st);

    const char *mode = "off";
    if (st.mode == EFI_RUNTIME_MODE_VIRTUAL)       mode = "virtual";
    else if (st.mode == EFI_RUNTIME_MODE_PHYSICAL) mode = "physical";

    /*
     * FIXED (v4.15.1): P3-6 — the runtime-services table address is a
     * firmware physical pointer; expose it only to root (fsuid 0).  Other
     * readers see table=0x0, keeping the line format but not the address.
     */
    uint64_t table_show = st.table_address;
    if (current && current->fsuid != 0) table_show = 0;
    int len = snprintf(buf, size,
                       "mode=%s\n"
                       "regions=%u\n"
                       "set_virtual=0x%llx\n"
                       "table=0x%llx revision=%u.%u\n",
                       mode,
                       (unsigned)st.region_count,
                       (unsigned long long)st.set_virtual_status,
                       (unsigned long long)table_show,
                       (unsigned)(st.table_revision >> 16),
                       (unsigned)(st.table_revision & 0xFFFFu));
    if (len < 0) return -1;
    if (len >= (int)size) len = (int)size - 1;
    buf[len] = '\0';
    return len;
}

/* ================================================================
 * S9 self-test: read /proc/efi through the VFS and check that its lines
 * agree with the efi_runtime state and with the boot path.
 *
 * The requirements the test encodes:
 *   - the node is reachable/readable through the standard VFS path
 *     (exactly what user space uses), not a kernel-only shortcut;
 *   - exactly ONE mode= line exists (no duplicated/ambiguous status);
 *   - regions= / set_virtual= / table= are present and their values match
 *     the snapshot published by efi_runtime_get_status();
 *   - the mode matches the boot path: BIOS/Multiboot => off; a UEFI loader
 *     handoff => virtual with at least one runtime region (QEMU OVMF with
 *     the v3 loader handoff always publishes virtual).
 * ================================================================ */

/* Count non-overlapping occurrences of `needle` in `hay`. */
static int proc_efi_count(const char *hay, const char *needle) {
    int n = 0;
    size_t nlen = strlen(needle);
    if (nlen == 0) return 0;
    while (*hay) {
        if (strncmp(hay, needle, nlen) == 0) {
            n++;
            hay += nlen;
        } else {
            hay++;
        }
    }
    return n;
}

/*
 * Find the value that follows `key` when `key` starts a line; returns a
 * pointer to the character right after the key (the value), or NULL.
 */
static const char *proc_efi_line_value(const char *buf, const char *key) {
    size_t klen = strlen(key);
    const char *line = buf;
    while (*line) {
        if (strncmp(line, key, klen) == 0) return line + klen;
        /* advance to the next line */
        while (*line && *line != '\n') line++;
        if (*line == '\n') line++;
    }
    return NULL;
}

/*
 * Parse an unsigned integer at the start of `s`.  base 10 or 16 (the latter
 * accepts the 0x prefix).  Returns 1 on success, 0 when no digit was found.
 */
static int proc_efi_parse_uint(const char *s, int base, uint64_t *out) {
    if (!s || !out) return 0;
    if (base == 16 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    uint64_t v = 0;
    int digits = 0;
    for (;; s++) {
        int d;
        char c = *s;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (base == 16 && c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (base == 16 && c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else break;
        v = v * (uint64_t)base + (uint64_t)d;
        digits++;
        if (digits > 18) return 0;   /* absurd magnitude: corrupt content */
    }
    if (digits == 0) return 0;
    *out = v;
    return 1;
}

/* Does the value at `val` equal `want` as a whole token (ends at EOL)? */
static int proc_efi_value_is(const char *val, const char *want) {
    if (!val || !want) return 0;
    size_t wlen = strlen(want);
    if (strncmp(val, want, wlen) != 0) return 0;
    return val[wlen] == '\0' || val[wlen] == '\n' || val[wlen] == '\r';
}

int proc_efi_selftest(void) {
    int failures = 0;

    struct efi_runtime_status st;
    efi_runtime_get_status(&st);

    /* 1) The node must be readable through the same VFS path user space
     *    uses (vfs_open/vfs_read). */
    char buf[512];
    int len = -1;
    struct file *f = vfs_open("/proc/efi", O_RDONLY);
    if (f) {
        ssize_t n = vfs_read(f, buf, sizeof(buf) - 1);
        vfs_close(f);
        if (n > 0 && n < (ssize_t)sizeof(buf)) {
            len = (int)n;
            buf[len] = '\0';
        }
    }
    failures += !selftest_check("proc-efi: /proc/efi readable through the VFS",
                                len > 0);
    if (len <= 0) return failures;

    /* 2) Exactly one mode= line: /proc/efi must not report an ambiguous
     *    state (the file is generated fresh on every read). */
    int mode_lines = proc_efi_count(buf, "mode=");
    failures += !selftest_check("proc-efi: exactly one mode= line",
                                mode_lines == 1);

    /* 3) mode= agrees with the runtime-services snapshot. */
    const char *mode_val = proc_efi_line_value(buf, "mode=");
    const char *want_mode = "off";
    if (st.mode == EFI_RUNTIME_MODE_VIRTUAL)       want_mode = "virtual";
    else if (st.mode == EFI_RUNTIME_MODE_PHYSICAL) want_mode = "physical";
    failures += !selftest_check("proc-efi: mode= agrees with efi_runtime state",
                                proc_efi_value_is(mode_val, want_mode));

    /* 4) regions= / set_virtual= / table= lines carry the real values. */
    {
        const char *reg = proc_efi_line_value(buf, "regions=");
        const char *sv  = proc_efi_line_value(buf, "set_virtual=");
        const char *tab = proc_efi_line_value(buf, "table=");
        uint64_t regions = 0, set_virtual = 0, table = 0;
        int lines_ok = (reg && sv && tab);
        /*
         * FIXED (v4.15.1): P3-6 — a non-root reader (this selftest runs
         * after the identity test lowered current's fsuid) sees table=0x0
         * instead of the kernel physical pointer; root still sees the real
         * value.  Expect the same projection the file applies.
         */
        uint64_t show_table = (current && current->fsuid != 0)
                                  ? 0 : st.table_address;
        int values_ok = lines_ok &&
                        proc_efi_parse_uint(reg, 10, &regions) &&
                        proc_efi_parse_uint(sv, 16, &set_virtual) &&
                        proc_efi_parse_uint(tab, 16, &table) &&
                        regions == st.region_count &&
                        set_virtual == st.set_virtual_status &&
                        table == show_table;
        if (lines_ok && !values_ok) {
            log_printf(LOG_LEVEL_ERR,
                       "proc-efi: content mismatch (regions=%llu want %u, "
                       "set_virtual=0x%llx want 0x%llx, table=0x%llx want 0x%llx)\n",
                       (unsigned long long)regions, (unsigned)st.region_count,
                       (unsigned long long)set_virtual,
                       (unsigned long long)st.set_virtual_status,
                       (unsigned long long)table,
                       (unsigned long long)st.table_address);
        }
        failures += !selftest_check(
            "proc-efi: regions/set_virtual/table match runtime state",
            values_ok);
    }

    /* 5) Boot-path expectation: off on BIOS/Multiboot; virtual with a
     *    non-empty region list when the UEFI loader handed the table over. */
    {
        int path_ok;
        if (st.mode == EFI_RUNTIME_MODE_OFF) {
            path_ok = proc_efi_value_is(mode_val, "off") &&
                      st.region_count == 0;
        } else {
            path_ok = proc_efi_value_is(mode_val, "virtual") &&
                      st.region_count > 0;
        }
        failures += !selftest_check(
            "proc-efi: mode matches the boot path (off on BIOS, virtual on UEFI)",
            path_ok);
    }

    return failures;
}

/* FIXED (v4.4.3): P2-2.2 — /proc/selftest node */
/*
 * FIXED (v4.5.2): R-01 — /proc/selftest used to disagree with the boot log.
 * The selftest result cache was capped at 128 entries, so this node printed
 * "Total: 128" (a truncated record) while the console printed 196 PASS lines,
 * and it still claimed "Status: ALL PASSED".  Three fixes:
 *
 *   1. the executed count and the recorded (stored) count are both printed,
 *      so a truncation is visible as "Executed: N / Recorded: M" with M < N;
 *   2. "ALL PASSED" is only printed when the record is complete (no
 *      truncation), nothing failed, and at least one test actually ran —
 *      an incomplete record is reported as INCOMPLETE instead;
 *   3. the per-test listing, which does not fit the procfs output buffer for
 *      ~200 tests, now ends with an explicit "listing truncated" notice
 *      instead of silently stopping mid-list.
 *
 * The helper below clamps the running length after every snprintf, because
 * snprintf returns the length it WOULD have written; without the clamp a
 * full buffer makes (size - len) underflow and would corrupt memory.
 */
#define SELFTEST_APPEND(...) do { \
    if ((size_t)len < size) { \
        len += snprintf(buf + len, size - (size_t)len, __VA_ARGS__); \
        if ((size_t)len > size - 1) len = (int)size - 1; \
    } \
} while (0)

static int read_selftest(char *buf, size_t size) {
    if (size < 512) return -1;

    int executed = 0, passed = 0, failed = 0;
    selftest_get_summary(&executed, &passed, &failed);
    int recorded = selftest_get_result_count();
    int lost = executed - recorded;
    if (lost < 0) lost = 0;   /* defensive: never report a negative loss */

    int len = 0;
    SELFTEST_APPEND("AuroraOS Selftest Results\n"
                    "========================\n"
                    "Executed: %d\n"
                    "Recorded: %d\n"
                    "Passed:   %d\n"
                    "Failed:   %d\n"
                    "Status:   ", executed, recorded, passed, failed);

    if (executed == 0) {
        SELFTEST_APPEND("NOT RUN (selftest has not executed yet)\n\n");
    } else if (lost > 0) {
        SELFTEST_APPEND("INCOMPLETE (%d of %d results not stored: "
                        "result cache full)\n\n", lost, executed);
    } else if (failed > 0) {
        SELFTEST_APPEND("SOME FAILED\n\n");
    } else {
        SELFTEST_APPEND("ALL PASSED (record complete: %d/%d)\n\n",
                        recorded, executed);
    }

    SELFTEST_APPEND("Test Name                                       Result\n"
                    "----------------------------------------        ------\n");

    /* Reserve room so the truncation notice below always fits. */
    const size_t reserve = 160;
    int listed = 0;

    for (int i = 0; i < recorded; i++) {
        const struct selftest_result *r = selftest_get_result(i);
        if (!r) continue;
        /* 48 (name pad) + 8 (" [PASS]\n") is the worst case per entry. */
        if ((size_t)len + 56 + reserve > size) break;

        int name_len = strlen(r->name);
        SELFTEST_APPEND("%s", r->name);
        for (int p = name_len; p < 48 && (size_t)len + reserve < size - 1; p++)
            buf[len++] = ' ';
        SELFTEST_APPEND(" %s\n", r->passed ? "[PASS]" : "[FAIL]");
        listed++;
    }

    if (listed < recorded) {
        SELFTEST_APPEND("\n[listing truncated: %d of %d recorded results shown; "
                        "procfs output buffer is %d bytes]\n",
                        listed, recorded, (int)size);
    }

    if ((size_t)len > size - 1) len = (int)size - 1;
    buf[len] = '\0';
    return len;
}
#undef SELFTEST_APPEND

/* ================================================================
 * Procfs entry table
 * ================================================================ */
/*
 * 1.0 backlog S10: /proc/ps — the real system-wide process list.
 *
 * The userspace shell's `ps` command reads this node; before it existed
 * userspace had no way to enumerate processes at all (only /proc/self).
 * The renderer lives in sched.c because the PID table is private to the
 * scheduler.
 */
static int read_ps(char *buf, size_t size) {
    return sched_render_task_list(buf, size);
}

/*
 * FIXED (v4.12.0): §8 #16 — /proc/tlb exposes the deferred TLB-release
 * bookkeeping (pagetable.c).  The v4.11.0 repair ledger claimed those counters
 * were "readable in /proc" but no consumer existed, so the deliberate-leak
 * safety valve could not be observed on a running system.
 */
static int read_tlb(char *buf, size_t size) {
    extern void pagetable_tlb_defer_stats(uint64_t *leaked, uint64_t *released,
                                          int *pending, int *capacity);
    uint64_t leaked = 0, released = 0;
    int pending = 0, cap = 0;
    pagetable_tlb_defer_stats(&leaked, &released, &pending, &cap);
    int n = 0;
    n += snprintf(buf + n, size - (size_t)n,
                  "deferred_pending:  %d\n"
                  "deferred_capacity: %d\n"
                  "deferred_released: %llu\n"
                  "deferred_leaked:   %llu\n",
                  pending, cap,
                  (unsigned long long)released,
                  (unsigned long long)leaked);
    if (n > (int)size) n = (int)size;
    return n;
}

static struct procfs_entry procfs_entries[] = {
    { "cpuinfo",     read_cpuinfo,     0 },
    { "meminfo",     read_meminfo,     0 },
    { "uptime",      read_uptime,      0 },
    { "version",     read_version,     0 },
    { "mounts",      read_mounts,      0 },
    { "interrupts",  read_interrupts,  0 },
    { "filesystems", read_filesystems, 0 },
    { "cmdline",     read_cmdline,     0 },
    { "kmsg",        read_kmsg,        0 },
    { "efi",         read_efi,         0 },  /* S9: runtime services state */
    { "selftest",    read_selftest,    0 },  /* FIXED (v4.4.3): P2-2.2 */
    { "ps",          read_ps,          0 },  /* 1.0 backlog S10 */
    { "tlb",         read_tlb,         0 },  /* FIXED (v4.12.0): §8 #16 */
    { "self",        NULL,             1 },  /* directory for /proc/self */
    { NULL,          NULL,             0 },  /* sentinel */
};

/* Entries of /proc/self (a virtual directory). */
static const char *procfs_self_entries[] = {
    "stat", "maps", "cmdline", NULL
};

/* ================================================================
 * Procfs file operations
 * ================================================================ */

/* FIXED (v4.13.0): AUDIT-P2-19 — generate a snapshot once per open so
 * multi-page reads of dynamic files (/proc/interrupts, /proc/ps, ...) see
 * one consistent image, and raise the buffer to 64 KiB (the old 4 KiB cap
 * truncated /proc/interrupts at 256 vectors). */
struct procfs_snapshot {
    char *buf;
    int   len;
};

static int procfs_open(struct inode *inode, struct file *filp) {
    (void)inode;
    if (filp) filp->private_data = NULL;
    return 0;
}

/*
 * FIXED (v4.6.0): RPT-§10.3 — the old reader generated the content and only
 * delivered count bytes from offset 0; `if (*offset > 0) return 0` made
 * everything past the first read count disappear forever (e.g. a 3000-byte
 * /proc/interrupts read with a 512-byte buffer truncated the file).  The
 * content is regenerated deterministically and the read resumes at *offset.
 */
static ssize_t procfs_read(struct file *filp, void *buf, size_t count,
                           off_t *offset) {
    if (!filp || !filp->inode || !buf || !offset) return -1;
    if (*offset < 0) return -1;

    struct procfs_inode_data *data =
        (struct procfs_inode_data *)filp->inode->priv;
    if (!data) return -1;

    #define PROCFS_TMP_BUF_SIZE 65536
    struct procfs_snapshot *snap = (struct procfs_snapshot *)filp->private_data;
    if (!snap) {
        snap = (struct procfs_snapshot *)kmalloc(sizeof(*snap));
        if (!snap) return -ENOMEM;
        snap->buf = (char *)kmalloc(PROCFS_TMP_BUF_SIZE);
        snap->len = 0;
        if (!snap->buf) { kfree(snap); return -ENOMEM; }
        int len = 0;
        if (data->type == PROC_INODE_FILE && data->entry && data->entry->read_func) {
            len = data->entry->read_func(snap->buf, PROCFS_TMP_BUF_SIZE);
        } else if (data->type == PROC_INODE_SELF && !filp->inode->is_dir) {
            if (filp->inode->name && strcmp(filp->inode->name, "maps") == 0) {
                len = read_self_maps(snap->buf, PROCFS_TMP_BUF_SIZE);
            } else if (filp->inode->name && strcmp(filp->inode->name, "cmdline") == 0) {
                len = read_self_cmdline(snap->buf, PROCFS_TMP_BUF_SIZE);
            } else {
                len = read_self_stat(snap->buf, PROCFS_TMP_BUF_SIZE);
            }
        } else {
            kfree(snap->buf); kfree(snap);
            return 0;
        }
        if (len < 0) { kfree(snap->buf); kfree(snap); return -1; }
        if (len > PROCFS_TMP_BUF_SIZE) len = PROCFS_TMP_BUF_SIZE;
        snap->len = len;
        filp->private_data = snap;
    }
    int len = snap->len;
    if (len == 0) return 0;
    if (*offset >= (off_t)len) return 0;
    size_t to_copy = (size_t)len - (size_t)(*offset);
    if (to_copy > count) to_copy = count;
    memcpy(buf, snap->buf + (*offset), to_copy);
    *offset += (off_t)to_copy;
    return (ssize_t)to_copy;
}

static int procfs_close(struct inode *inode, struct file *filp) {
    (void)inode;
    if (filp && filp->private_data) {
        struct procfs_snapshot *snap = (struct procfs_snapshot *)filp->private_data;
        kfree(snap->buf);
        kfree(snap);
        filp->private_data = NULL;
    }
    return 0;
}

/* ================================================================
 * Directory reads (getdents support)
 *
 * FIXED (v4.6.0): RPT-§10.3 — /proc and /proc/self had dir_ops.read == NULL,
 * so userspace getdents64()/ls failed on them (the same defect that was
 * fixed for ramfs/tmpfs in v4.5.1).  Render ext2_dir_entry records.
 * ================================================================ */
static int procfs_emit_dirent(uint8_t *out, size_t *used, size_t count,
                              off_t *stream_pos, off_t offset,
                              const char *name, size_t name_len,
                              uint8_t file_type) {
    size_t rec_len = (8 + name_len + 3) & ~3UL;
    off_t start = *stream_pos;
    if (start < offset) {                   /* already consumed */
        *stream_pos = start + (off_t)rec_len;
        return 0;
    }
    if (*used + rec_len > count) return 1;  /* no room — do not consume */

    uint8_t *p = out + *used;
    p[0] = p[1] = p[2] = p[3] = 0;
    p[4] = (uint8_t)(rec_len & 0xFF);
    p[5] = (uint8_t)((rec_len >> 8) & 0xFF);
    p[6] = (uint8_t)name_len;
    p[7] = file_type;
    memcpy(p + 8, name, name_len);
    *used += rec_len;
    *stream_pos = start + (off_t)rec_len;
    return 0;
}

static ssize_t procfs_dir_read(struct file *filp, void *buf, size_t count,
                               off_t *offset) {
    if (!filp || !filp->inode || !buf || !offset) return -1;
    if (!filp->inode->is_dir) return -1;
    /* FIXED (v4.11.0): P2-36 — a buffer that cannot hold one record must
     * fail with EINVAL; returning 0 was indistinguishable from EOF and
     * silently hid the rest of the directory. */
    if (count < 16) return -EINVAL;

    struct procfs_inode_data *data =
        (struct procfs_inode_data *)filp->inode->priv;
    if (!data) return -1;

    uint8_t *out = (uint8_t *)buf;
    size_t used = 0;
    off_t stream_pos = 0;
    int stop = 0;

    if (procfs_emit_dirent(out, &used, count, &stream_pos, *offset, ".", 1, 2))
        stop = 1;
    if (!stop &&
        procfs_emit_dirent(out, &used, count, &stream_pos, *offset, "..", 2, 2))
        stop = 1;

    if (!stop && data->type == PROC_INODE_SELF) {
        for (int i = 0; procfs_self_entries[i] && !stop; i++) {
            const char *nm = procfs_self_entries[i];
            if (procfs_emit_dirent(out, &used, count, &stream_pos, *offset,
                                   nm, strlen(nm), 1))
                stop = 1;
        }
    } else if (!stop && data->type == PROC_INODE_ROOT) {
        for (int i = 0; procfs_entries[i].name && !stop; i++) {
            const char *nm = procfs_entries[i].name;
            if (procfs_emit_dirent(out, &used, count, &stream_pos, *offset,
                                   nm, strlen(nm),
                                   procfs_entries[i].is_dir ? 2 : 1))
                stop = 1;
        }
    }

    *offset = stream_pos;
    /* FIXED (v4.11.0): P2-36 — nothing fit but entries remain: -EINVAL. */
    if (used == 0 && stop) return -EINVAL;
    return (ssize_t)used;
}

/* ================================================================
 * File operations tables (must be defined before lookup functions)
 * ================================================================ */

static struct file_ops procfs_file_ops = {
    .open   = procfs_open,
    .read   = procfs_read,
    .write  = NULL,
    .close  = procfs_close,
    .lookup = NULL,
};

static struct file_ops procfs_dir_ops = {
    .open   = procfs_open,
    .read   = procfs_dir_read,   /* FIXED (v4.6.0): RPT-§10.3 getdents */
    .write  = NULL,
    .close  = procfs_close,
    .lookup = procfs_lookup,
};

/* ================================================================
 * lookup: Resolve a name within the procfs root directory
 * ================================================================ */

static int procfs_lookup(struct inode *dir, struct dentry *dentry) {
    if (!dir || !dentry || !dentry->name) return -1;

    struct procfs_inode_data *dir_data =
        (struct procfs_inode_data *)dir->priv;

    /* If we're in the "self" directory, use its own lookup */
    if (dir_data && dir_data->type == PROC_INODE_SELF && dir_data->is_dir) {
        return procfs_self_lookup(dir, dentry);
    }

    /* Search the procfs entry table */
    for (int i = 0; procfs_entries[i].name != NULL; i++) {
        struct procfs_entry *e = &procfs_entries[i];
        if (strcmp(e->name, dentry->name) == 0) {
            int is_dir = e->is_dir ? 1 : 0;
            int type = is_dir ? PROC_INODE_SELF : PROC_INODE_FILE;
            /* FIXED (v4.6.0): RPT-§4.9 — refcount == 1 and a heap-owned
             * name; the dentry binding inherits the creation reference. */
            struct inode *inode = procfs_alloc_inode(e->name, type, is_dir, e);
            if (!inode) return -1;
            inode->dentry = dentry;
            dentry->inode = inode;
            return 0;
        }
    }

    /* Not found in procfs entries */
    return -1;
}

/*
 * procfs_self_lookup: Resolve entries within /proc/self
 */
static int procfs_self_lookup(struct inode *dir, struct dentry *dentry) {
    (void)dir;
    if (!dentry || !dentry->name) return -1;

    for (int i = 0; procfs_self_entries[i]; i++) {
        if (strcmp(dentry->name, procfs_self_entries[i]) == 0) {
            struct inode *inode = procfs_alloc_inode(procfs_self_entries[i],
                                                     PROC_INODE_SELF, 0, NULL);
            if (!inode) return -1;
            inode->dentry = dentry;
            dentry->inode = inode;
            return 0;
        }
    }
    return -1;
}

/* ================================================================
 * procfs_create: Create the procfs filesystem super block
 * ================================================================ */

struct super_block *procfs_create(void) {
    /* Root inode: heap-owned name ("") is the static literal and is never
     * freed (the mount dentry keeps the root alive forever). */
    struct inode *root_inode = procfs_alloc_inode("", PROC_INODE_ROOT, 1, NULL);
    if (!root_inode) return NULL;

    /* The root name copy above is a real kmalloc allocation, so the generic
     * release path stays uniform if it ever gets destroyed. */

    struct super_block *sb = (struct super_block *)kmalloc(sizeof(*sb));
    if (!sb) {
        struct procfs_inode_data *d = (struct procfs_inode_data *)root_inode->priv;
        if (root_inode->name) kfree((void *)root_inode->name);
        if (d) kfree(d);
        kfree(root_inode);
        return NULL;
    }
    memset(sb, 0, sizeof(*sb));

    sb->fs_name = "proc";
    sb->root = root_inode;
    sb->sb_data = NULL;

    return sb;
}

/* ================================================================
 * procfs_init: Create procfs and mount it at /proc
 * ================================================================ */

void procfs_init(void) {
    struct super_block *proc_sb = procfs_create();
    if (!proc_sb) {
        log_printf(LOG_LEVEL_ERR, "procfs: failed to create super block\n");
        return;
    }

    if (vfs_mount("/proc", proc_sb) < 0) {
        /* FIXED (v4.6.0): RPT-§10.2 — release the root inode/priv instead of
         * leaking them when the mount fails. */
        log_printf(LOG_LEVEL_ERR, "procfs: failed to mount at /proc\n");
        struct inode *root = proc_sb->root;
        if (root) {
            struct procfs_inode_data *d = (struct procfs_inode_data *)root->priv;
            if (root->name) kfree((void *)root->name);
            if (d) kfree(d);
            kfree(root);
        }
        kfree(proc_sb);
        return;
    }

    log_printf(LOG_LEVEL_INFO, "procfs: mounted at /proc\n");
}
