/* LDSO (v4.2.6) */
/*
 * ld-so.c - AuroraOS user-space dynamic linker (ld.so)
 *
 * Self-contained ELF dynamic linker that loads shared libraries,
 * resolves symbols, and performs relocations.  The kernel loads
 * ld.so as the "interpreter" (PT_INTERP) and jumps to _start().
 *
 * Stack layout at _start() entry (from kernel):
 *   [highest]  envp strings / argv strings
 *              auxv[] (Elf64_auxv_t, AT_NULL-terminated)
 *              envp[] (NULL-terminated)
 *              argv[] (NULL-terminated)
 *              argc    (uint64_t)
 *   [lowest]   <- RSP
 *
 * This file is 100% self-developed — no external library dependencies.
 * All syscalls use inline assembly, all memory is self-managed.
 */

#include "ld-so.h"

/* ================================================================
 * Internal constants
 * ================================================================ */
#define PAGE_SIZE          4096
#define LD_HEAP_MIN        0x70000000ULL  /* kernel brk floor (sys_brk) */
#define LD_HEAP_MAX_SIZE   (4UL * 1024 * 1024)  /* 4 MB safety cap */
#define LD_LIB_BASE        0x7F100000ULL  /* where to start mapping libs */
#define LD_LIB_STRIDE      0x00200000ULL  /* 2 MB slot granularity */
/* FIXED (v4.11.0): P1-41 — the reserved library window is LD_MAX_LIBS slots of
 * LD_LIB_STRIDE each.  It has to be named so the allocator can reject an image
 * that would run past the end of the reserved range instead of mapping over
 * whatever lives after it. */
#define LD_LIB_WINDOW_SIZE ((uint64_t)LD_MAX_LIBS * LD_LIB_STRIDE)
#define LD_MAP_MAX_SIZE    (64UL * 1024 * 1024)  /* sanity cap per image */

/* FIXED (v4.11.0): P1-41 — bound the walks over the kernel-provided initial
 * stack.  argc/envc are attacker-influenced only through execve() argument
 * limits, but a malformed stack must never make ld.so scan unbounded memory
 * (ld_parse_auxv() already caps auxv at 64 entries the same way). */
#define LD_STACK_MAX_ARGS  4096
#define LD_STACK_MAX_ENVS  4096

/* ================================================================
 * Syscall numbers (matching kernel/syscall.h)
 * ================================================================ */
#define SYS_READ    0
#define SYS_WRITE   1
#define SYS_OPEN    2
#define SYS_CLOSE   3
#define SYS_LSEEK   8
#define SYS_MMAP    9
#define SYS_MUNMAP  11
#define SYS_BRK     12
#define SYS_EXIT    60

/* lseek(2) whence */
#define SEEK_SET 0

/* ================================================================
 * mmap constants
 * ================================================================ */
#define PROT_READ        0x1
#define PROT_WRITE       0x2
#define PROT_EXEC        0x4
#define MAP_PRIVATE      0x02
#define MAP_ANONYMOUS    0x20
#define MAP_FIXED        0x10

/* open flags */
#define O_RDONLY         0

/* ================================================================
 * Bump allocator — brk()-based, no free() needed for ld.so.
 * FIXED (v4.5.1): P0-LDSO-HEAP — the old allocator bumped from a FIXED
 * address (0x7F800000) that nothing ever mapped: the very first
 * ld_alloc() faulted ("not in any VMA" → SIGSEGV).  A real dynamic
 * linker takes its heap from brk(); the kernel's sys_brk registers a
 * lazily-mapped VM_READ|VM_WRITE VMA for the grown region, so bumping
 * into fresh pages is demand-paged by the PF handler.  The heap is
 * shared with the main binary's libc (same brk), which is exactly how
 * glibc behaves.
 * ================================================================ */
static long ld_syscall1(long num, long a1);  /* defined with the wrappers below */
static char *ld_brk = NULL;        /* current bump position */
static char *ld_heap_end = NULL;   /* mapped brk limit */

static int ld_heap_init(void) {
    long cur = ld_syscall1(SYS_BRK, 0);
    if (cur < 0) return -1;
    if ((unsigned long)cur < LD_HEAP_MIN) {
        /* Fresh task: raise brk to the kernel's heap floor. */
        if (ld_syscall1(SYS_BRK, LD_HEAP_MIN) < 0) return -1;
        cur = LD_HEAP_MIN;
    }
    ld_brk = (char *)(uintptr_t)cur;
    ld_heap_end = (char *)(uintptr_t)cur;
    return 0;
}

static void *ld_alloc(unsigned long size) {
    /* align to 16 bytes */
    size = (size + 15) & ~15UL;
    if (ld_brk == NULL && ld_heap_init() != 0) return NULL;
    if ((unsigned long)(ld_brk - (char *)LD_HEAP_MIN) + size >
        LD_HEAP_MAX_SIZE) return NULL;
    if (ld_brk + size > ld_heap_end) {
        /* Grow the heap through brk(); the kernel demand-pages it. */
        if (ld_syscall1(SYS_BRK, (long)(uintptr_t)(ld_brk + size)) < 0)
            return NULL;
        ld_heap_end = ld_brk + size;
    }
    void *ptr = ld_brk;
    ld_brk += size;
    return ptr;
}

/* ================================================================
 * Basic string functions (no libc)
 * ================================================================ */
static unsigned long ld_strlen(const char *s) {
    unsigned long n = 0;
    while (s[n]) ++n;
    return n;
}

static int ld_strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *(unsigned char *)a - *(unsigned char *)b;
}

static void ld_memcpy(void *dst, const void *src, unsigned long n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    while (n--) *d++ = *s++;
}

static void ld_memset(void *s, int c, unsigned long n) {
    unsigned char *p = (unsigned char *)s;
    while (n--) *p++ = (unsigned char)c;
}

static char *ld_strcpy(char *dst, const char *src) {
    char *d = dst;
    while (*src) *d++ = *src++;
    *d = '\0';
    return dst;
}

/* ================================================================
 * Syscall wrappers
 * ================================================================ */

/* 1-argument syscall: rax=num, rdi=a1.
 *
 * FIXED (v4.6.0): RPT-S14.2 - the old wrappers moved inputs into the ABI
 * registers with "r" operands, so the compiler was free to place two inputs
 * in the same register and the mov sequence could destroy an argument before
 * it was copied.  Use explicit register constraints. */
static long ld_syscall1(long num, long a1) {
    long ret;
    __asm__ volatile ("syscall"
                      : "=a"(ret)
                      : "a"(num), "D"(a1)
                      : "rcx", "r11", "memory");
    return ret;
}

/* 3-argument syscall: rax=num, rdi=a1, rsi=a2, rdx=a3 */
static long ld_syscall3(long num, long a1, long a2, long a3) {
    long ret;
    __asm__ volatile ("syscall"
                      : "=a"(ret)
                      : "a"(num), "D"(a1), "S"(a2), "d"(a3)
                      : "rcx", "r11", "memory");
    return ret;
}

/* 6-argument syscall for mmap:
 *   rax=num, rdi=a1, rsi=a2, rdx=a3, r10=a4, r8=a5, r9=a6 */
static long ld_syscall6(long num, long a1, long a2, long a3,
                         long a4, long a5, long a6) {
    register long r10 __asm__("r10") = a4;
    register long r8  __asm__("r8")  = a5;
    register long r9  __asm__("r9")  = a6;
    long ret;
    __asm__ volatile ("syscall"
                      : "=a"(ret)
                      : "a"(num), "D"(a1), "S"(a2), "d"(a3),
                        "r"(r10), "r"(r8), "r"(r9)
                      : "rcx", "r11", "memory");
    return ret;
}

static int ld_open(const char *path) {
    return (int)ld_syscall3(SYS_OPEN, (long)path, O_RDONLY, 0);
}

static long ld_read(int fd, void *buf, unsigned long count) {
    return ld_syscall3(SYS_READ, fd, (long)buf, (long)count);
}

/* lseek(fd, offset, whence): returns the new offset, or -errno-ish <0 */
static long ld_lseek(int fd, long offset, int whence) {
    return ld_syscall3(SYS_LSEEK, fd, offset, whence);
}

static int ld_close(int fd) {
    return (int)ld_syscall3(SYS_CLOSE, fd, 0, 0);
}

static void *ld_mmap(void *addr, unsigned long length, int prot,
                      int flags, int fd, long offset) {
    long ret = ld_syscall6(SYS_MMAP, (long)addr, (long)length,
                            (long)prot, (long)flags, (long)fd, offset);
    if (ret < 0) return NULL;
    return (void *)ret;
}

static void ld_exit(int code) __attribute__((noreturn));
static void ld_exit(int code) {
    ld_syscall3(SYS_EXIT, code, 0, 0);
    /* exit(2) must not return; do not burn the CPU with a tight loop. */
    for (;;) __asm__ volatile ("pause");
}

/* Debug output (uses write syscall) */
static void ld_debug(const char *msg) {
    ld_syscall3(SYS_WRITE, 1, (long)msg, (long)ld_strlen(msg));
}

/*
 * FIXED (v4.6.0): RPT-S14.2 - dynamic-linker failures used to be silent
 * (a partially loaded library or an unresolved symbol was executed anyway,
 * ending in an unexplained SIGSEGV).  Every fatal path now prints a
 * diagnostic and exits non-zero: a dynamic linker must never run an image
 * it did not fully relocate.
 */
static void ld_error(const char *msg) {
    ld_syscall3(SYS_WRITE, 2, (long)"ld.so: ", 7);
    ld_syscall3(SYS_WRITE, 2, (long)msg, (long)ld_strlen(msg));
}

static void ld_puthex(uint64_t v) {
    char buf[19];
    int i = 18;
    buf[i] = '\0';
    do {
        unsigned d = (unsigned)(v & 0xF);
        buf[--i] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        v >>= 4;
    } while (v && i > 0);
    buf[--i] = '0';
    buf[--i] = 'x';
    ld_syscall3(SYS_WRITE, 2, (long)(buf + i), (long)(18 - i));
}

static void ld_fatal(const char *msg) __attribute__((noreturn));
static void ld_fatal(const char *msg) {
    ld_error(msg);
    ld_syscall3(SYS_WRITE, 2, (long)"\n", 1);
    ld_exit(127);
}

static void ld_fatal_hex(const char *msg, uint64_t v) __attribute__((noreturn));
static void ld_fatal_hex(const char *msg, uint64_t v) {
    ld_error(msg);
    ld_puthex(v);
    ld_syscall3(SYS_WRITE, 2, (long)"\n", 1);
    ld_exit(127);
}

static int ld_munmap(void *addr, unsigned long len) {
    return (int)ld_syscall3(SYS_MUNMAP, (long)addr, (long)len, 0);
}

/* ================================================================
 * ld_resolve_path: Search for a library in standard paths.
 * Tries: /lib/<name>, /usr/lib/<name>, then /<name>.
 * The final "/" fallback covers the flat ramfs layout used by the
 * kernel's embedded-file mechanism (embed_binary.py registers files
 * at their basename under the root, so an embedded lib lands at
 * /libdyn.so, not /lib/libdyn.so).
 * Returns 0 on success, -1 on failure.
 * ================================================================ */
int ld_resolve_path(const char *name, char *out, int outsz) {
    if (!name || !out || outsz <= 0) return -1;

    /* absolute path — use as-is */
    if (name[0] == '/') {
        unsigned long len = ld_strlen(name);
        if (len + 1 > (unsigned long)outsz) return -1;
        ld_strcpy(out, name);
        return 0;
    }

    /* Try /lib/<name>, /usr/lib/<name>, /<name> */
    const char *paths[] = { "/lib/", "/usr/lib/", "/", NULL };
    for (int i = 0; paths[i]; ++i) {
        unsigned long plen = ld_strlen(paths[i]);
        unsigned long nlen = ld_strlen(name);
        if (plen + nlen + 1 > (unsigned long)outsz) continue;
        ld_strcpy(out, paths[i]);
        ld_strcpy(out + plen, name);
        int fd = ld_open(out);
        if (fd >= 0) {
            ld_close(fd);
            return 0;
        }
    }
    return -1;
}

/* ================================================================
 * ld_map_library: Map a shared library (.so) into memory.
 *
 * Reads the ELF header and program headers, allocates memory
 * via mmap, copies segments, and sets up the ld_library struct.
 * Returns the library struct on success, NULL on failure.
 * ================================================================ */
/* FIXED (v4.7.2): declared before use — the validation below runs while
 * mapping a library, and ld_lib_contains is defined further down. */
static int ld_lib_contains(struct ld_library *lib, uint64_t addr, uint64_t len);

/* ================================================================
 * Library slot allocation.
 *
 * FIXED (v4.11.0): P1-41 — libraries are mapped into the reserved window
 * [LD_LIB_BASE, LD_LIB_BASE + LD_LIB_WINDOW_SIZE).  v4.6.0 advanced exactly
 * one slot per library no matter how large the image was, so any library
 * whose mapping exceeded LD_LIB_STRIDE used MAP_FIXED to write straight over
 * the pages of the previous library (silent corruption, random SIGSEGV), and
 * the tail of the last slot could run past the reserved window.  An image now
 * consumes ceil(map_size / LD_LIB_STRIDE) slots and the cursor advances only
 * after the image has been mapped AND validated, so the error paths no longer
 * leak library slots either (P3: dynamic-table validation failures used to
 * abandon a fully mapped image without unmapping it or releasing its slot).
 * ================================================================ */
static uint64_t ld_lib_cursor = 0;   /* next free byte in the window; 0=unset */

/* Round a mapping size up to the slot granularity.  Returns 0 for a size the
 * linker refuses outright (empty or above the per-image sanity cap). */
static uint64_t ld_slot_span(uint64_t map_size) {
    if (map_size == 0 || map_size > LD_MAP_MAX_SIZE) return 0;
    return (map_size + LD_LIB_STRIDE - 1) & ~(LD_LIB_STRIDE - 1);
}

/* Reserve a slot range for @map_size bytes.  On success stores the slot base
 * in @base_out; the caller commits it with ld_slot_commit() only after the
 * image is fully loaded.  Returns 0 on success, -1 when the image is too large
 * or the window is exhausted (the ld.so equivalent of ENOMEM / ELIBBAD). */
static int ld_slot_reserve(uint64_t map_size, uint64_t *base_out) {
    uint64_t span = ld_slot_span(map_size);
    uint64_t window_end = LD_LIB_BASE + LD_LIB_WINDOW_SIZE;
    if (span == 0 || !base_out) return -1;
    if (ld_lib_cursor == 0) ld_lib_cursor = LD_LIB_BASE;
    if (ld_lib_cursor > window_end || span > window_end - ld_lib_cursor)
        return -1;
    *base_out = ld_lib_cursor;
    return 0;
}

static void ld_slot_commit(uint64_t slot_base, uint64_t map_size) {
    uint64_t span = ld_slot_span(map_size);
    if (span == 0) return;
    if (ld_lib_cursor == 0) ld_lib_cursor = LD_LIB_BASE;
    ld_lib_cursor = slot_base + span;
}

struct ld_library *ld_map_library(const char *path) {
    int fd = ld_open(path);
    if (fd < 0) return NULL;

    /* Read ELF header */
    Elf64_Ehdr ehdr;
    long r = ld_read(fd, &ehdr, sizeof(ehdr));
    if (r != (long)sizeof(ehdr) ||
        ehdr.e_ident[0] != 0x7f || ehdr.e_ident[1] != 'E' ||
        ehdr.e_ident[2] != 'L' || ehdr.e_ident[3] != 'F' ||
        ehdr.e_ident[4] != 2 /* ELFCLASS64 */ ||
        ehdr.e_machine != 0x3E || ehdr.e_type != ET_DYN) {
        ld_error("not a usable x86-64 shared object: ");
        ld_error(path);
        ld_close(fd);
        return NULL;
    }

    if (ehdr.e_phnum == 0 || ehdr.e_phnum > 128 ||
        ehdr.e_phentsize != sizeof(Elf64_Phdr)) {
        ld_error("invalid program header table in ");
        ld_error(path);
        ld_close(fd);
        return NULL;
    }

    /*
     * FIXED (v4.6.0): RPT-S14.2 - the old code allocated phdrs, issued an
     * unchecked read at the wrong file offset, then closed the fd and
     * re-opened + allocated the header table AGAIN (leaking the first
     * allocation and ignoring the first read).  Read the table once, with
     * lseek to e_phoff, and require every byte to arrive.
     */
    unsigned long phdr_size = (unsigned long)ehdr.e_phnum * sizeof(Elf64_Phdr);
    Elf64_Phdr *phdrs = (Elf64_Phdr *)ld_alloc(phdr_size);
    if (!phdrs) {
        ld_error("out of memory for program headers of ");
        ld_error(path);
        ld_close(fd);
        return NULL;
    }
    if (ld_lseek(fd, (long)ehdr.e_phoff, SEEK_SET) < 0) {
        ld_error("cannot seek to program headers of ");
        ld_error(path);
        ld_close(fd);
        return NULL;
    }
    {
        unsigned long done = 0;
        while (done < phdr_size) {
            long n = ld_read(fd, (char *)phdrs + done, phdr_size - done);
            if (n <= 0) {
                ld_error("short read of program headers of ");
                ld_error(path);
                ld_close(fd);
                return NULL;
            }
            done += (unsigned long)n;
        }
    }

    /* Find the loadable segment bounds */
    uint64_t min_vaddr = (uint64_t)-1;
    uint64_t max_vaddr = 0;
    for (int i = 0; i < ehdr.e_phnum; ++i) {
        if (phdrs[i].p_type != PT_LOAD) continue;
        uint64_t s = phdrs[i].p_vaddr;
        uint64_t e = s + phdrs[i].p_memsz;
        if (phdrs[i].p_filesz > phdrs[i].p_memsz || e < s) {
            ld_error("invalid PT_LOAD size in ");
            ld_error(path);
            ld_close(fd);
            return NULL;
        }
        if (s < min_vaddr) min_vaddr = s;
        if (e > max_vaddr) max_vaddr = e;
    }
    if (min_vaddr == (uint64_t)-1 || max_vaddr <= min_vaddr) {
        ld_error("no loadable segments in ");
        ld_error(path);
        ld_close(fd);
        return NULL;
    }

    /* Align min to page, max to page */
    min_vaddr &= ~(uint64_t)(PAGE_SIZE - 1);
    max_vaddr = (max_vaddr + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);

    /* Reserve an address range for this library.
     * FIXED (v4.11.0): P1-41 — see ld_slot_span()/ld_slot_reserve() above.
     * The reservation is only committed once the image is fully mapped and
     * validated, and it covers the real mapping size instead of a fixed
     * 2 MiB slot. */
    uint64_t map_size = max_vaddr - min_vaddr;
    if (map_size == 0 || map_size > LD_MAP_MAX_SIZE) {
        ld_error("library mapping too large: ");
        ld_error(path);
        ld_close(fd);
        return NULL;
    }
    uint64_t slot_base = 0;
    if (ld_slot_reserve(map_size, &slot_base) != 0) {
        ld_error("out of shared-library address space (window=");
        ld_puthex((uint64_t)LD_LIB_WINDOW_SIZE);
        ld_error(") for ");
        ld_error(path);
        ld_close(fd);
        return NULL;
    }

    /* Map the full range. */
    uint64_t map_base = slot_base;
    int slot_used = 0;   /* the reserved slot really backs this mapping */
    void *base = ld_mmap((void *)(uintptr_t)(map_base + min_vaddr),
                         (unsigned long)map_size,
                         PROT_READ | PROT_WRITE | PROT_EXEC,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (!base || base == (void *)-1) {
        /* The fixed slot was refused (e.g. it collided with a pre-existing
         * mapping).  Fall back to an address chosen by the kernel, but ONLY
         * if the result cannot land inside the reserved library window: a
         * later library maps there with MAP_FIXED and would silently
         * overwrite this image (the other half of P1-41). */
        base = ld_mmap(NULL, (unsigned long)map_size,
                        PROT_READ | PROT_WRITE | PROT_EXEC,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (!base || base == (void *)-1) {
            ld_error("mmap failed for ");
            ld_error(path);
            ld_close(fd);
            return NULL;
        }
        uint64_t fb = (uint64_t)(uintptr_t)base;
        uint64_t window_end = LD_LIB_BASE + LD_LIB_WINDOW_SIZE;
        if (fb < min_vaddr || fb + map_size > fb /* overflow */ ||
            (fb < window_end && fb + map_size > LD_LIB_BASE)) {
            ld_error("fallback mapping for ");
            ld_error(path);
            ld_error(" overlaps the library window\n");
            ld_munmap(base, (unsigned long)map_size);
            ld_close(fd);
            return NULL;
        }
        map_base = fb - min_vaddr;
    } else {
        /* The MAP_FIXED mapping landed at the reserved slot.  The cursor is
         * committed only after every validation below has passed: a failure
         * unwinds the mapping through fail_unmap, and a slot committed for an
         * image that was then rejected would leak address-window space (the
         * v4.11.0 P1-41 repair exists precisely to stop that leak class).
         * The fallback branch maps outside the window, so it uses no slot. */
        slot_used = 1;
    }

    uint64_t actual_base = map_base;
    void *map_user = (void *)(uintptr_t)(map_base + min_vaddr);

    /* Load each PT_LOAD segment.
     * FIXED (v4.6.0): RPT-S14.2 - a failed segment read used to be ignored
     * (`break` out of the read loop and keep going), so a truncated .so was
     * executed as if fully mapped.  Any short read is now fatal: unmap the
     * partial image, report, and fail the load. */
    for (int i = 0; i < ehdr.e_phnum; ++i) {
        if (phdrs[i].p_type != PT_LOAD) continue;
        uint64_t dst_va = actual_base + phdrs[i].p_vaddr;
        unsigned long filesz = (unsigned long)phdrs[i].p_filesz;
        unsigned long memsz  = (unsigned long)phdrs[i].p_memsz;

        if (filesz > 0) {
            if (ld_lseek(fd, (long)phdrs[i].p_offset, SEEK_SET) < 0) {
                ld_error("cannot seek to segment in ");
                ld_error(path);
                ld_munmap(map_user, (unsigned long)map_size);
                ld_close(fd);
                return NULL;
            }
            unsigned long done = 0;
            while (done < filesz) {
                long n = ld_read(fd, (char *)(uintptr_t)dst_va + done,
                                 filesz - done);
                if (n <= 0) {
                    ld_error("short segment read in ");
                    ld_error(path);
                    ld_munmap(map_user, (unsigned long)map_size);
                    ld_close(fd);
                    return NULL;
                }
                done += (unsigned long)n;
            }
        }
        /* Zero the BSS (memsz > filesz) */
        if (memsz > filesz) {
            ld_memset((void *)(uintptr_t)(dst_va + filesz), 0, memsz - filesz);
        }
    }

    ld_close(fd);

    /* Allocate and populate ld_library struct */
    struct ld_library *lib = (struct ld_library *)ld_alloc(sizeof(struct ld_library));
    if (!lib) goto fail_unmap;
    ld_memset(lib, 0, sizeof(*lib));

    /* Extract the base name */
    {
        const char *name = path;
        const char *slash = path;
        while (*name) {
            if (*name == '/') slash = name + 1;
            ++name;
        }
        unsigned long nlen = ld_strlen(slash);
        if (nlen > 127) nlen = 127;
        for (unsigned long j = 0; j < nlen; ++j) lib->name[j] = slash[j];
        lib->name[nlen] = '\0';
    }

    lib->base = actual_base;
    lib->entry = actual_base + ehdr.e_entry;
    lib->ehdr = ehdr;
    /* Map the program-header FILE offset to its virtual address through the
     * PT_LOAD that contains it (e_phoff is a file offset, not a vaddr). */
    {
        uint64_t phdr_va = 0;
        for (int i = 0; i < ehdr.e_phnum; ++i) {
            if (phdrs[i].p_type != PT_LOAD) continue;
            if (ehdr.e_phoff >= phdrs[i].p_offset &&
                ehdr.e_phoff + phdr_size <=
                    phdrs[i].p_offset + phdrs[i].p_filesz) {
                phdr_va = actual_base + phdrs[i].p_vaddr +
                          (ehdr.e_phoff - phdrs[i].p_offset);
                break;
            }
        }
        if (phdr_va == 0) {
            ld_error("program headers not backed by a PT_LOAD in ");
            ld_error(path);
            goto fail_unmap;
        }
        lib->phdr = (Elf64_Phdr *)(uintptr_t)phdr_va;
    }
    lib->phnum = ehdr.e_phnum;

    /* Parse .dynamic section */
    Elf64_Dyn *dyn = NULL;
    uint64_t dyn_addr = 0;
    for (int i = 0; i < ehdr.e_phnum; ++i) {
        if (phdrs[i].p_type == PT_DYNAMIC) {
            dyn_addr = actual_base + phdrs[i].p_vaddr;
            dyn = (Elf64_Dyn *)(uintptr_t)dyn_addr;
            lib->dyn_count = (int)(phdrs[i].p_filesz / sizeof(Elf64_Dyn));
            break;
        }
    }
    lib->dynamic = dyn;

    /* Parse dynamic entries */
    uint64_t hash_nchain = 0;
    uint64_t hash_va = 0;   /* FIXED (v4.13.0): AUDIT-P2-40 — validate BEFORE deref */
    if (dyn) {
        for (int i = 0; i < lib->dyn_count; ++i) {
            switch (dyn[i].d_tag) {
            case DT_SYMTAB:
                lib->symtab = (Elf64_Sym *)(uintptr_t)(actual_base + dyn[i].d_val);
                break;
            case DT_STRTAB:
                lib->strtab = (char *)(uintptr_t)(actual_base + dyn[i].d_val);
                break;
            case DT_STRSZ:
                lib->strsz = dyn[i].d_val;
                break;
            case DT_JMPREL:
                lib->jmprel = (Elf64_Rela *)(uintptr_t)(actual_base + dyn[i].d_val);
                break;
            case DT_PLTRELSZ:
                lib->pltrelsz = dyn[i].d_val;
                break;
            case DT_RELA:
                lib->rela = (Elf64_Rela *)(uintptr_t)(actual_base + dyn[i].d_val);
                break;
            case DT_RELASZ:
                lib->relasz = dyn[i].d_val;
                break;
            case DT_PLTGOT:
                lib->got = (uint64_t *)(uintptr_t)(actual_base + dyn[i].d_val);
                break;
            case DT_HASH:
                /* FIXED (v4.6.0): RPT-S14.2 - use the real DT_HASH nchain
                 * as the symbol count instead of guessing from the
                 * strtab-symtab distance.  FIXED (v4.13.0): AUDIT-P2-40 —
                 * remember the address; hash[1] is read only after the
                 * in-image validation below (it used to be dereferenced
                 * straight from an untrusted d_val). */
                hash_va = actual_base + dyn[i].d_val;
                break;
            default:
                break;
            }
        }

        /*
         * FIXED (v4.7.2): every table pointer read from .dynamic must lie
         * inside one of the image's PT_LOAD segments, and its declared size
         * must fit there too.  Previously they were trusted blindly: a
         * corrupt DT_SYMTAB/DT_RELA could make the linker read (and, for
         * COPY, write) arbitrary user memory (audit S-D12).
         *
         * FIXED (v4.11.0): P3 — these six validation failures used to return
         * NULL directly, leaking the whole mapping and its slot.  They all
         * share the fail_unmap unwind now.
         */
        if (lib->symtab && !ld_lib_contains(lib, (uint64_t)(uintptr_t)lib->symtab,
                                            sizeof(Elf64_Sym))) {
            ld_error("DT_SYMTAB outside image in ");
            ld_error(lib->name);
            goto fail_unmap;
        }
        if (lib->strtab && !ld_lib_contains(lib, (uint64_t)(uintptr_t)lib->strtab, 1)) {
            ld_error("DT_STRTAB outside image in ");
            ld_error(lib->name);
            goto fail_unmap;
        }
        if (lib->strtab && lib->strsz > 0 &&
            !ld_lib_contains(lib, (uint64_t)(uintptr_t)lib->strtab, lib->strsz)) {
            ld_error("DT_STRTAB/DT_STRSZ outside image in ");
            ld_error(lib->name);
            goto fail_unmap;
        }
        if (lib->rela && lib->relasz > 0 &&
            !ld_lib_contains(lib, (uint64_t)(uintptr_t)lib->rela, lib->relasz)) {
            ld_error("DT_RELA outside image in ");
            ld_error(lib->name);
            goto fail_unmap;
        }
        if (lib->jmprel && lib->pltrelsz > 0 &&
            !ld_lib_contains(lib, (uint64_t)(uintptr_t)lib->jmprel, lib->pltrelsz)) {
            ld_error("DT_JMPREL outside image in ");
            ld_error(lib->name);
            goto fail_unmap;
        }
        if (lib->got && !ld_lib_contains(lib, (uint64_t)(uintptr_t)lib->got, 8)) {
            ld_error("DT_PLTGOT outside image in ");
            ld_error(lib->name);
            goto fail_unmap;
        }
        if (hash_va) {
            if (!ld_lib_contains(lib, hash_va, 8)) {
                ld_error("DT_HASH outside image in ");
                ld_error(lib->name);
                goto fail_unmap;
            }
            hash_nchain = ((const uint32_t *)(uintptr_t)hash_va)[1];
        }

        if (lib->strsz > LD_STRSZ_MAX) {
            ld_error("string table too large in ");
            ld_error(path);
            goto fail_unmap;
        }

        /* FIXED (v4.14.0): P2-16 — a DT_STRTAB without DT_STRSZ has no
         * known length.  ld_str_ok() used to fall back to a fixed
         * LD_STRSZ_MAX window in that case, which can extend past the end
         * of the image.  Fail closed: the standard linker always emits
         * DT_STRSZ alongside DT_STRTAB (verified for dynhello, libdyn.so
         * and ld.so). */
        if (lib->strtab && lib->strsz == 0) {
            ld_error("DT_STRSZ missing or zero in ");
            ld_error(lib->name);
            goto fail_unmap;
        }

        if (hash_nchain != 0) {
            lib->sym_count = hash_nchain;
        } else if (lib->symtab && lib->strtab) {
            /* Fallback for GNU-hash-only images: dynsym and dynstr are
             * adjacent in every image the AuroraOS toolchain emits. */
            /* FIXED (v4.14.0): P2-16 — reject dynstr before dynsym: the
             * unsigned subtraction used to wrap and produce a huge count. */
            if ((uint64_t)(uintptr_t)lib->strtab <=
                (uint64_t)(uintptr_t)lib->symtab) {
                ld_error("invalid dynsym/dynstr order in ");
                ld_error(path);
                goto fail_unmap;
            }
            uint64_t diff = (uint64_t)(uintptr_t)lib->strtab -
                            (uint64_t)(uintptr_t)lib->symtab;
            lib->sym_count = diff / sizeof(Elf64_Sym);
        }
        /* FIXED (v4.14.0): P2-16 — the LD_SYMTAB_MAX cap was skipped when
         * DT_STRSZ was absent ("lib->strtab && lib->strsz && ..."), which
         * let the wrapped fallback count through unchecked.  Apply it
         * unconditionally. */
        if (lib->sym_count > LD_SYMTAB_MAX) {
            ld_error("symbol table too large in ");
            ld_error(path);
            goto fail_unmap;
        }
        /* FIXED (v4.14.0): P2-16 — reading dynsym[i] is only safe when the
         * WHOLE symbol table lies inside one PT_LOAD.  nchain is supplied
         * by the image and was previously bounded only by LD_SYMTAB_MAX, so
         * a forged DT_HASH let symbol lookups walk up to ~1.5 MiB past the
         * mapped image.  Guard the size multiplication as well. */
        if (lib->symtab &&
            (lib->sym_count > UINT64_MAX / sizeof(Elf64_Sym) ||
             !ld_lib_contains(lib, (uint64_t)(uintptr_t)lib->symtab,
                              lib->sym_count * sizeof(Elf64_Sym)))) {
            ld_error("DT_SYMTAB table outside image in ");
            ld_error(lib->name);
            goto fail_unmap;
        }
        if (lib->symtab && lib->strtab && lib->sym_count == 0) {
            ld_error("empty dynamic symbol table in ");
            ld_error(path);
            goto fail_unmap;
        }
    }

    /* The image is fully mapped and validated: consume its reserved slot now. */
    if (slot_used) ld_slot_commit(slot_base, map_size);
    return lib;

fail_unmap:
    /* Single unwind for every failure after the image was mapped: the mapping
     * must not leak.  The reserved slot was never committed (slot_used is
     * applied only on the success path above), so the address window is not
     * consumed by a rejected image either. */
    ld_munmap(map_user, (unsigned long)map_size);
    return NULL;
}

/* ================================================================
 * ld_parse_auxv: Parse the auxiliary vector from the stack.
 * ================================================================ */
void ld_parse_auxv(Elf64_auxv_t *auxv, struct ld_auxv *parsed) {
    ld_memset(parsed, 0, sizeof(*parsed));
    if (!auxv) return;

    /* Bound the walk: a corrupt/forged initial stack must not make the
     * dynamic linker read forever. */
    for (int i = 0; i < 64; ++i) {
        if (auxv[i].a_type == AT_NULL) break;
        switch (auxv[i].a_type) {
        case AT_PHDR:   parsed->at_phdr   = auxv[i].a_val; break;
        case AT_PHENT:  parsed->at_phent  = auxv[i].a_val; break;
        case AT_PHNUM:  parsed->at_phnum  = auxv[i].a_val; break;
        case AT_PAGESZ: parsed->at_pagesz = auxv[i].a_val; break;
        case AT_ENTRY:  parsed->at_entry  = auxv[i].a_val; break;
        case AT_BASE:   parsed->at_base   = auxv[i].a_val; break;
        /* FIXED (v4.5.1): P0-6-LDSO-PIE — load base of the main binary */
        case AT_AURORA_MAIN_BASE: parsed->at_main_base = auxv[i].a_val; break;
        default: break;
        }
    }
}

/* ================================================================
 * ld_find_symbol: Look up a symbol in all loaded libraries.
 *
 * Searches the main binary first, then dependency libraries.
 * Returns 0 on success, -1 if not found.
 * ================================================================ */
/*
 * FIXED (v4.6.0): RPT-S14.2 - symbol lookups used to read st_name strings
 * without checking them against DT_STRSZ, so a malformed .so could make the
 * dynamic linker walk past the mapped string table.  All name accesses now
 * go through these helpers.
 */
static int ld_str_ok(const char *strtab, uint64_t strsz, uint64_t off) {
    /* FIXED (v4.14.0): P2-16 — fail closed when DT_STRSZ is missing.  The
     * old LD_STRSZ_MAX fallback below scanned a fixed 1 MiB window whether
     * or not the image was that large. */
    if (!strtab || strsz == 0) return 0;
    uint64_t limit = strsz;
    if (off >= limit) return 0;
    for (uint64_t i = off; i < limit; i++)
        if (strtab[i] == '\0') return 1;
    return 0;
}

static int ld_sym_ok(struct ld_library *lib, uint32_t sym) {
    if (!lib || !lib->symtab || sym >= lib->sym_count) return 0;
    return ld_str_ok(lib->strtab, lib->strsz, lib->symtab[sym].st_name);
}

static const char *ld_sym_name(struct ld_library *lib, uint32_t sym) {
    return lib->strtab + lib->symtab[sym].st_name;
}

/* Is [addr, addr+len) inside one of the image's PT_LOAD segments?  Used to
 * validate relocation targets and IRELATIVE resolver addresses before
 * writing/calling them (an attacker-controlled .so must not redirect a
 * relocation into the dynamic linker's own data or the stack). */
static int ld_lib_contains(struct ld_library *lib, uint64_t addr, uint64_t len) {
    if (!lib || !lib->phdr) return 0;
    for (int i = 0; i < lib->phnum; ++i) {
        if (lib->phdr[i].p_type != PT_LOAD) continue;
        /* FIXED (v4.14.0): P2-16 — reject a PT_LOAD whose base or end would
         * wrap instead of trusting the wrapped arithmetic. */
        if (lib->phdr[i].p_vaddr > UINT64_MAX - lib->base) continue;
        uint64_t s = lib->base + lib->phdr[i].p_vaddr;
        if (lib->phdr[i].p_memsz > UINT64_MAX - s) continue;
        uint64_t e = s + lib->phdr[i].p_memsz;
        if (addr >= s && addr <= e && len <= e - addr) return 1;
    }
    return 0;
}

int ld_find_symbol(struct ld_library *head, const char *name,
                    struct ld_library **found_lib, Elf64_Sym **found_sym) {
    if (!head || !name || !found_lib || !found_sym) return -1;

    for (struct ld_library *lib = head; lib; lib = lib->next) {
        if (!lib->symtab || !lib->strtab || lib->sym_count == 0) continue;

        for (uint64_t i = 0; i < lib->sym_count; ++i) {
            uint32_t bind = ELF64_ST_BIND(lib->symtab[i].st_info);
            if (bind != STB_GLOBAL && bind != STB_WEAK) continue;
            if (lib->symtab[i].st_shndx == 0) continue; /* undefined */
            if (lib->symtab[i].st_value == 0) continue;
            if (ELF64_ST_VISIBILITY(lib->symtab[i].st_other) != STV_DEFAULT)
                continue;                            /* hidden/internal */
            if (!ld_sym_ok(lib, (uint32_t)i)) continue;

            const char *sym_name = ld_sym_name(lib, (uint32_t)i);
            if (ld_strcmp(sym_name, name) == 0) {
                *found_lib = lib;
                *found_sym = &lib->symtab[i];
                return 0;
            }
        }
    }
    return -1;
}

/* Resolve relocation symbol @sym of @lib.  Undefined weak symbols resolve
 * to zero (ELF semantics); undefined strong symbols are a hard error. */
static int ld_resolve_reloc_sym(struct ld_library *lib, struct ld_library *head,
                                uint32_t sym, uint64_t *value, uint64_t *size) {
    if (!ld_sym_ok(lib, sym)) {
        ld_error("relocation references a bad symbol index in ");
        ld_error(lib->name);
        ld_fatal("");
    }
    Elf64_Sym *s = &lib->symtab[sym];
    if (s->st_shndx != 0) {
        /* Defined in this image. */
        *value = lib->base + s->st_value;
        *size  = s->st_size;
        return 0;
    }
    int bind = ELF64_ST_BIND(s->st_info);
    struct ld_library *flib = NULL;
    Elf64_Sym *fsym = NULL;
    if (ld_find_symbol(head, ld_sym_name(lib, sym), &flib, &fsym) == 0) {
        *value = flib->base + fsym->st_value;
        *size  = fsym->st_size;
        return 0;
    }
    if (bind == STB_WEAK) {
        *value = 0;
        *size  = 0;
        return 0;
    }
    ld_error("undefined symbol '");
    ld_error(ld_sym_name(lib, sym));
    ld_error("' referenced by ");
    ld_error(lib->name);
    ld_fatal("");
}

static int ld_bind_now(struct ld_library *lib) {
    if (!lib->dynamic) return 0;
    for (int d = 0; d < lib->dyn_count; ++d) {
        if (lib->dynamic[d].d_tag == DT_FLAGS_1 &&
            (lib->dynamic[d].d_val & DF_1_NOW))
            return 1;
        if (lib->dynamic[d].d_tag == DT_BIND_NOW)
            return 1;
    }
    return 0;
}

/* ================================================================
 * ld_relocate: Process all relocation entries for a library.
 *
 * Applies:
 *   - R_X86_64_RELATIVE: base + addend
 *   - R_X86_64_GLOB_DAT: symbol value + addend
 *   - R_X86_64_JUMP_SLOT: NOW-bound eagerly, otherwise deferred to PLT0
 *   - R_X86_64_64: symbol value + addend
 *   - R_X86_64_COPY: copy symbol value from another library
 *   - R_X86_64_IRELATIVE: call the user-space ifunc resolver (ring 3)
 *
 * FIXED (v4.6.0): RPT-S14.2/S4.14 - an unknown relocation type used to be
 * silently skipped, leaving a bogus pointer in the GOT; every unsupported
 * type is now a hard error.  IRELATIVE is resolved HERE, in user space,
 * because the kernel must never execute file-provided code in ring 0.
 * ================================================================ */
int ld_relocate(struct ld_library *lib, struct ld_library *head) {
    if (!lib || !head) return -1;

    /* Process RELA (.rela.dyn) */
    if (lib->rela && lib->relasz > 0) {
        uint64_t count = lib->relasz / sizeof(Elf64_Rela);
        for (uint64_t i = 0; i < count; ++i) {
            uint64_t r_offset = lib->rela[i].r_offset;
            uint64_t r_info   = lib->rela[i].r_info;
            int64_t  r_addend = lib->rela[i].r_addend;
            uint32_t r_type   = ELF64_R_TYPE(r_info);
            uint32_t r_sym    = ELF64_R_SYM(r_info);
            uint64_t target   = lib->base + r_offset;

            if (!ld_lib_contains(lib, target, 8)) {
                ld_error("relocation target outside image in ");
                ld_error(lib->name);
                ld_fatal_hex(" at ", target);
            }

            switch (r_type) {
            case R_X86_64_NONE:
                break;

            case R_X86_64_RELATIVE:
                *(uint64_t *)(uintptr_t)target = lib->base + (uint64_t)r_addend;
                break;

            case R_X86_64_GLOB_DAT:
            case R_X86_64_64:
            case R_X86_64_JUMP_SLOT: {
                uint64_t value = 0, size = 0;
                ld_resolve_reloc_sym(lib, head, r_sym, &value, &size);
                if (r_type == R_X86_64_JUMP_SLOT) {
                    if (!ld_bind_now(lib)) break;  /* lazy: PLT0 binds later */
                    *(uint64_t *)(uintptr_t)target = value;
                } else {
                    *(uint64_t *)(uintptr_t)target =
                        value + (uint64_t)r_addend;
                }
                break;
            }

            case R_X86_64_COPY: {
                uint64_t value = 0, size = 0;
                ld_resolve_reloc_sym(lib, head, r_sym, &value, &size);
                struct ld_library *flib = NULL;
                Elf64_Sym *fsym = NULL;
                if (ld_find_symbol(head, ld_sym_name(lib, r_sym),
                                   &flib, &fsym) != 0 || value == 0) {
                    ld_error("COPY relocation without definition in ");
                    ld_error(lib->name);
                    ld_fatal("");
                }
                if (size == 0) size = fsym->st_size;
                if (size == 0 || !ld_lib_contains(flib, value, size)) {
                    ld_error("COPY relocation source outside image in ");
                    ld_error(lib->name);
                    ld_fatal("");
                }
                /*
                 * FIXED (v4.7.2): validate the DESTINATION too.  The source
                 * was checked, but a forged rela entry could point r_offset
                 * anywhere, turning COPY into an arbitrary write of up to
                 * st_size bytes (audit S-D12).
                 */
                if (!ld_lib_contains(lib, target, size)) {
                    ld_error("COPY relocation target outside image in ");
                    ld_error(lib->name);
                    ld_fatal("");
                }
                ld_memcpy((void *)(uintptr_t)target,
                          (void *)(uintptr_t)value, (unsigned long)size);
                break;
            }

            case R_X86_64_IRELATIVE: {
                /* ifunc: addend points at a resolver function inside this
                 * image.  Calling it here is safe (ring 3); the kernel must
                 * never do this (RPT-S4.14). */
                uint64_t resolver_addr = lib->base + (uint64_t)r_addend;
                if (!ld_lib_contains(lib, resolver_addr, 1)) {
                    ld_error("IRELATIVE resolver outside image in ");
                    ld_error(lib->name);
                    ld_fatal_hex(" at ", resolver_addr);
                }
                uint64_t (*resolver)(void) =
                    (uint64_t (*)(void))(uintptr_t)resolver_addr;
                uint64_t resolved = resolver();
                *(uint64_t *)(uintptr_t)target = resolved;
                break;
            }

            default:
                ld_error("unsupported relocation type in ");
                ld_error(lib->name);
                ld_fatal_hex(": type ", r_type);
            }
        }
    }

    /* Process PLT relocations (JMPREL) - only if BIND_NOW */
    if (lib->jmprel && lib->pltrelsz > 0) {
        uint64_t count = lib->pltrelsz / sizeof(Elf64_Rela);
        int bind_now = ld_bind_now(lib);
        for (uint64_t i = 0; i < count; ++i) {
            uint64_t r_offset = lib->jmprel[i].r_offset;
            uint64_t r_info   = lib->jmprel[i].r_info;
            uint32_t r_type   = ELF64_R_TYPE(r_info);
            uint32_t r_sym    = ELF64_R_SYM(r_info);
            uint64_t target   = lib->base + r_offset;

            if (r_type == R_X86_64_NONE) continue;
            if (r_type != R_X86_64_JUMP_SLOT) {
                ld_error("unsupported PLT relocation type in ");
                ld_error(lib->name);
                ld_fatal_hex(": type ", r_type);
            }
            if (!ld_lib_contains(lib, target, 8)) {
                ld_error("PLT relocation target outside image in ");
                ld_error(lib->name);
                ld_fatal("");
            }
            if (!bind_now) continue;

            uint64_t value = 0, size = 0;
            ld_resolve_reloc_sym(lib, head, r_sym, &value, &size);
            *(uint64_t *)(uintptr_t)target = value;
        }
    }

    return 0;
}

/* ================================================================
 * ld_bind_plt: lazy PLT binding - called by PLT0 on first use.
 *
 * The PLT stub pushes the relocation index and jumps here.  This function
 * looks up the symbol, patches the GOT entry and returns the resolved
 * address.  It NEVER returns 0 for a resolvable call: an unresolved symbol
 * is a fatal dynamic-link error (previously the trampoline jumped to 0).
 * ================================================================ */
uint64_t ld_bind_plt(struct ld_library *lib, int reloc_idx) {
    if (!lib || !lib->jmprel || reloc_idx < 0) {
        ld_error("PLT resolver called with an invalid library/index\n");
        ld_exit(127);
    }

    uint64_t plt_count = lib->pltrelsz / sizeof(Elf64_Rela);
    if ((uint64_t)reloc_idx >= plt_count) {
        ld_error("PLT resolver index out of range for ");
        ld_error(lib->name);
        ld_fatal("");
    }

    Elf64_Rela *rel = &lib->jmprel[reloc_idx];
    uint32_t r_type = ELF64_R_TYPE(rel->r_info);
    uint32_t r_sym  = ELF64_R_SYM(rel->r_info);
    if (r_type != R_X86_64_JUMP_SLOT) {
        ld_error("PLT slot is not a JUMP_SLOT in ");
        ld_error(lib->name);
        ld_fatal("");
    }

    extern struct ld_library *ld_lib_head;
    uint64_t resolved = 0, size = 0;
    ld_resolve_reloc_sym(lib, ld_lib_head, r_sym, &resolved, &size);

    uint64_t target = lib->base + rel->r_offset;
    if (!ld_lib_contains(lib, target, 8)) {
        ld_error("PLT GOT slot outside image in ");
        ld_error(lib->name);
        ld_fatal("");
    }
    *(uint64_t *)(uintptr_t)target = resolved;
    return resolved;
}

/* ================================================================
 * ld_resolve_plt: x86-64 PLT0 resolver trampoline.
 *
 * Stack at entry (standard x86-64 lazy-PLT protocol):
 *   [rsp + 0]  link_map       (pushed by PLT0 from GOT[1])
 *   [rsp + 8]  reloc index    (pushed by the unresolved PLT slot)
 *   [rsp + 16] original return address of the real caller
 *
 * The resolver is called as a C function, so every caller-saved GP
 * register that may carry a function argument must survive the call:
 * rax (varargs vector count), rcx, rdx, rsi, rdi, r8, r9, r10, r11.
 * The old trampoline only popped rdi/rsi, which is exactly why
 * dyn_version(&ver) passed a garbage out-pointer (RPT-S14.2 High).
 *
 * XMM registers are deliberately NOT saved: every user-space object in
 * AuroraOS is built with -mno-sse -mgeneral-regs-only (the kernel's
 * USER_CFLAGS), so no XMM register can carry an argument and the C resolver
 * cannot clobber XMM state either.  If that build contract ever changes,
 * this trampoline must also save xmm0-xmm7.
 *
 * 9 pushes keep RSP 16-byte aligned before `call` (8 - 72 = 0 mod 16).
 * ================================================================ */
__attribute__((naked, used)) static void ld_resolve_plt(void) {
    __asm__ volatile (
        "push %rax\n\t"
        "push %rcx\n\t"
        "push %rdx\n\t"
        "push %rsi\n\t"
        "push %rdi\n\t"
        "push %r8\n\t"
        "push %r9\n\t"
        "push %r10\n\t"
        "push %r11\n\t"
        /* FIXED (v4.7.0): the 9 saved registers occupy exactly 72 bytes,
         * so link_map sits at rsp+72 and the relocation index at rsp+80.
         * The v4.6.0 rewrite read 80/88 — one slot too far — passing the
         * relocation index as the link_map pointer and the real return
         * address as the index to ld_bind_plt().  Lazy PLT binding then
         * jumped to a garbage address (observed CR2/RIP=0x1026). */
        "mov 72(%rsp), %rdi\n\t"   /* link_map = old [rsp] */
        "mov 80(%rsp), %rsi\n\t"   /* reloc index = old [rsp+8] */
        "call ld_bind_plt\n\t"
        "mov %rax, 64(%rsp)\n\t"   /* stash resolved address in saved rax */
        "pop %r11\n\t"
        "pop %r10\n\t"
        "pop %r9\n\t"
        "pop %r8\n\t"
        "pop %rdi\n\t"
        "pop %rsi\n\t"
        "pop %rdx\n\t"
        "pop %rcx\n\t"
        "pop %rax\n\t"             /* rax = resolved function address */
        "add $16, %rsp\n\t"        /* drop link_map + reloc index */
        "jmp *%rax\n\t"
    );
}

/* ================================================================
 * ld_needed_name_ok: validate a DT_NEEDED string.
 *
 * FIXED (v4.11.0): P3 — the search-path join accepts a relative name and
 * tries "/<name>" as its flat-ramfs fallback, so a malformed .so that put
 * "../../etc/passwd" (or any path with a slash) into DT_NEEDED could steer
 * the loader at an arbitrary file: the "/" fallback was equivalent to
 * allowing an arbitrary path.  A DT_NEEDED entry must be a plain library file
 * name: non-empty, no '/', not "." or "..".
 * ================================================================ */
static int ld_needed_name_ok(const char *name) {
    if (!name || !name[0]) return 0;
    if (ld_strlen(name) >= LD_MAX_PATH) return 0;
    if (ld_strcmp(name, ".") == 0 || ld_strcmp(name, "..") == 0) return 0;
    for (const char *p = name; *p; ++p)
        if (*p == '/') return 0;
    return 1;
}

/* ================================================================
 * ld_load_dependencies: Load all DT_NEEDED shared libraries for a lib.
 *
 * Walks the .dynamic section, finds DT_NEEDED entries, resolves
 * paths, maps each library, and appends to the linked list.
 * Returns 0 on success, -1 on failure.
 * ================================================================ */
int ld_load_dependencies(struct ld_library *lib, struct ld_library **head) {
    if (!lib || !lib->dynamic || !head) return -1;

    /* FIXED (v4.6.0): RPT-S14.2 - a DT_NEEDED that could not be resolved
     * or mapped was skipped silently, so the main program ran with
     * unresolved symbols.  Every needed library is now mandatory: report
     * the name and exit (the PLT/GOT must be fully resolvable). */
    static int depth = 0;
    if (depth > 16) {
        ld_error("DT_NEEDED chain too deep at ");
        ld_error(lib->name);
        ld_fatal("");
    }
    depth++;

    for (int i = 0; i < lib->dyn_count; ++i) {
        if (lib->dynamic[i].d_tag != DT_NEEDED) continue;

        uint64_t name_off = lib->dynamic[i].d_val;
        if (!ld_str_ok(lib->strtab, lib->strsz, name_off)) {
            ld_error("DT_NEEDED name outside string table in ");
            ld_error(lib->name);
            ld_fatal("");
        }
        const char *needed = lib->strtab + name_off;
        if (!ld_needed_name_ok(needed)) {
            ld_error("DT_NEEDED is not a plain library name in ");
            ld_error(lib->name);
            ld_fatal("");
        }
        char path[LD_MAX_PATH];

        if (ld_resolve_path(needed, path, sizeof(path)) != 0) {
            ld_error("cannot find needed library '");
            ld_error(needed);
            ld_error("' (required by ");
            ld_error(lib->name);
            ld_error(")\n");
            ld_fatal("");
        }

        /* Check if already loaded */
        struct ld_library *cur = *head;
        int already_loaded = 0;
        while (cur) {
            if (ld_strcmp(cur->name, needed) == 0) {
                already_loaded = 1;
                break;
            }
            cur = cur->next;
        }
        if (already_loaded) continue;

        struct ld_library *dep = ld_map_library(path);
        if (!dep) {
            ld_error("failed to map needed library ");
            ld_error(path);
            ld_fatal("");
        }

        /* Append to linked list */
        dep->next = NULL;
        if (!*head) {
            *head = dep;
        } else {
            struct ld_library *tail = *head;
            while (tail->next) tail = tail->next;
            tail->next = dep;
        }

        /* Recursively load dependencies of this library */
        if (ld_load_dependencies(dep, head) != 0) {
            depth--;
            return -1;
        }
    }
    depth--;
    return 0;
}

/* ================================================================
 * _start: Entry point called by the kernel.
 *
 * Stack layout:
 *   [RSP]      = argc
 *   [RSP + 8]  = argv[0]
 *   [RSP + 8*(argc+1)] = NULL (argv terminator)
 *   [RSP + 8*(argc+2)] = envp[0] ...
 *   ... until NULL terminator
 *   [after envp NULL] = auxv[0], auxv[1], ..., AT_NULL
 *
 * Steps:
 *   1. Parse argc, argv, envp, auxv from the stack
 *   2. Parse auxv to find AT_PHDR, AT_ENTRY, AT_BASE, AT_PHNUM, AT_PHENT
 *   3. Create ld_library for the main executable
 *   4. Parse main binary's .dynamic for DT_NEEDED
 *   5. Load all dependencies
 *   6. Relocate all libraries
 *   7. Call init functions
 *   8. Jump to main binary's entry point
 * ================================================================ */

/* Global linked list head for PLT binding */
struct ld_library *ld_lib_head = NULL;

/* The main binary's entry point */
static void (*main_entry)(void) = NULL;

/* ld_start is referenced only from the naked asm trampoline at the END
 * of this file; keep the compiler from flagging it as unused.  NOTE: the
 * trampoline is deliberately placed AFTER this function in the file —
 * GAS must see the ld_start definition first so `call ld_start` assembles
 * to a direct PC-relative call instead of a PLT32 (a PLT32 would add a
 * JUMP_SLOT relocation whose link-time GOT value is 0x1010 — a
 * supervisor page). */
__attribute__((used)) static void ld_start(uint64_t *sp) {
    /* Step 1: Parse argc */
    int argc = (int)*sp;
    /* FIXED (v4.11.0): P3 — the walks below trusted the kernel-provided stack
     * word.  A malformed/truncated initial stack made ld.so scan unbounded
     * user memory (and compute auxv past the mapped pages).  argc/envc are
     * attacker-influenced only through execve() limits today, but the loader
     * must fail closed rather than trust them. */
    if (argc < 0 || argc > LD_STACK_MAX_ARGS) {
        ld_debug("ld.so: argc out of range\n");
        ld_exit(1);
    }
    char **argv = (char **)(sp + 1);
    char **envp = argv + argc + 1;

    /* Find envp terminator (bounded) */
    int envc = 0;
    while (envc < LD_STACK_MAX_ENVS && envp[envc]) ++envc;
    if (envc >= LD_STACK_MAX_ENVS) {
        ld_debug("ld.so: envp not terminated within limit\n");
        ld_exit(1);
    }

    /* Auxv starts after the envp NULL terminator */
    Elf64_auxv_t *auxv = (Elf64_auxv_t *)(envp + envc + 1);

    /* Step 2: Parse auxv */
    struct ld_auxv parsed;
    ld_parse_auxv(auxv, &parsed);

    if (parsed.at_entry == 0) {
        ld_debug("ld.so: no AT_ENTRY in auxv\n");
        ld_exit(1);
    }

    /* Step 3: Set up the main executable as a library */
    struct ld_library *main_lib = (struct ld_library *)ld_alloc(sizeof(struct ld_library));
    if (!main_lib) {
        ld_debug("ld.so: out of memory\n");
        ld_exit(1);
    }
    ld_memset(main_lib, 0, sizeof(*main_lib));

    main_lib->is_main = 1;
    /* FIXED (v4.5.1): P0-6-LDSO-PIE — the main binary may be a PIE
     * (ET_DYN) loaded at a nonzero base; every d_val-based pointer in
     * its dynamic section (symtab, strtab, rela, jmprel, PLTGOT) is
     * base-relative.  The kernel passes the base explicitly via the
     * private AT_AURORA_MAIN_BASE auxv entry; ET_EXEC mains get 0. */
    main_lib->base    = parsed.at_main_base;
    main_lib->entry   = parsed.at_entry;
    main_lib->phnum   = (uint16_t)parsed.at_phnum;
    main_lib->phdr    = (Elf64_Phdr *)(uintptr_t)parsed.at_phdr;

    ld_strcpy(main_lib->name, "main");

    /* Find PT_DYNAMIC for the main binary.
     * FIXED (v4.13.0): AUDIT-P2-40 — the main executable's dynamic section
     * and every table it names used to be trusted blindly (the .so path had
     * in-image validation since v4.7.2, the main path had none): a crafted
     * main binary made ld.so read arbitrary user memory.  Validate the
     * dynamic section and all table pointers against the main's PT_LOADs,
     * and never dereference DT_HASH before that check. */
    for (int i = 0; i < main_lib->phnum; ++i) {
        if (main_lib->phdr[i].p_type == PT_DYNAMIC) {
            uint64_t dyn_va = main_lib->base + main_lib->phdr[i].p_vaddr;
            if (!ld_lib_contains(main_lib, dyn_va, main_lib->phdr[i].p_filesz) ||
                main_lib->phdr[i].p_filesz < sizeof(Elf64_Dyn)) {
                ld_error("main PT_DYNAMIC outside image\n");
                ld_exit(127);
            }
            main_lib->dynamic = (Elf64_Dyn *)(uintptr_t)dyn_va;
            main_lib->dyn_count = (int)(main_lib->phdr[i].p_filesz / sizeof(Elf64_Dyn));
            break;
        }
    }

    /* Parse dynamic entries for the main binary */
    uint64_t main_hash_nchain = 0;
    uint64_t main_hash_va = 0;
    if (main_lib->dynamic) {
        for (int i = 0; i < main_lib->dyn_count; ++i) {
            Elf64_Dyn *d = &main_lib->dynamic[i];
            switch (d->d_tag) {
            case DT_SYMTAB:
                main_lib->symtab = (Elf64_Sym *)(uintptr_t)(main_lib->base + d->d_val);
                break;
            case DT_STRTAB:
                main_lib->strtab = (char *)(uintptr_t)(main_lib->base + d->d_val);
                break;
            case DT_STRSZ:
                main_lib->strsz = d->d_val;
                break;
            case DT_JMPREL:
                main_lib->jmprel = (Elf64_Rela *)(uintptr_t)(main_lib->base + d->d_val);
                break;
            case DT_PLTRELSZ:
                main_lib->pltrelsz = d->d_val;
                break;
            case DT_RELA:
                main_lib->rela = (Elf64_Rela *)(uintptr_t)(main_lib->base + d->d_val);
                break;
            case DT_RELASZ:
                main_lib->relasz = d->d_val;
                break;
            case DT_PLTGOT:
                main_lib->got = (uint64_t *)(uintptr_t)(main_lib->base + d->d_val);
                break;
            case DT_HASH:
                main_hash_va = main_lib->base + d->d_val;
                break;
            default:
                break;
            }
        }
        /* Same in-image validation the library path applies. */
        if (main_lib->symtab && !ld_lib_contains(main_lib, (uint64_t)(uintptr_t)main_lib->symtab, sizeof(Elf64_Sym))) {
            ld_error("main DT_SYMTAB outside image\n"); ld_exit(127);
        }
        /* FIXED (v4.14.0): P2-16 — DT_STRSZ is mandatory once DT_STRTAB is
         * present; without it ld_str_ok()'s old fallback scanned a fixed
         * LD_STRSZ_MAX window that might run past the image. */
        if (main_lib->strtab && (main_lib->strsz == 0 ||
            main_lib->strsz > LD_STRSZ_MAX ||
            !ld_lib_contains(main_lib, (uint64_t)(uintptr_t)main_lib->strtab, 1) ||
            !ld_lib_contains(main_lib, (uint64_t)(uintptr_t)main_lib->strtab, main_lib->strsz))) {
            ld_error("main DT_STRTAB outside image\n"); ld_exit(127);
        }
        if (main_lib->rela && main_lib->relasz > 0 &&
            !ld_lib_contains(main_lib, (uint64_t)(uintptr_t)main_lib->rela, main_lib->relasz)) {
            ld_error("main DT_RELA outside image\n"); ld_exit(127);
        }
        if (main_lib->jmprel && main_lib->pltrelsz > 0 &&
            !ld_lib_contains(main_lib, (uint64_t)(uintptr_t)main_lib->jmprel, main_lib->pltrelsz)) {
            ld_error("main DT_JMPREL outside image\n"); ld_exit(127);
        }
        if (main_lib->got && !ld_lib_contains(main_lib, (uint64_t)(uintptr_t)main_lib->got, 8)) {
            ld_error("main DT_PLTGOT outside image\n"); ld_exit(127);
        }
        if (main_hash_va) {
            if (!ld_lib_contains(main_lib, main_hash_va, 8)) {
                ld_error("main DT_HASH outside image\n"); ld_exit(127);
            }
            main_hash_nchain = ((const uint32_t *)(uintptr_t)main_hash_va)[1];
        }
        /* Symbol count: DT_HASH nchain when present, else the
         * dynsym/dynstr adjacency estimate (same rule as ld_map_library). */
        if (main_hash_nchain != 0) {
            main_lib->sym_count = main_hash_nchain;
        } else if (main_lib->symtab && main_lib->strtab) {
            /* FIXED (v4.14.0): P2-16 — same dynsym/dynstr order check as the
             * shared-library path; the old unsigned subtraction wrapped. */
            if ((uint64_t)(uintptr_t)main_lib->strtab <=
                (uint64_t)(uintptr_t)main_lib->symtab) {
                ld_error("main dynsym/dynstr order invalid\n"); ld_exit(127);
            }
            uint64_t diff = (uint64_t)(uintptr_t)main_lib->strtab -
                            (uint64_t)(uintptr_t)main_lib->symtab;
            main_lib->sym_count = diff / sizeof(Elf64_Sym);
        }
        if (main_lib->sym_count > LD_SYMTAB_MAX) {
            ld_error("main binary symbol table too large\n");
            ld_exit(127);
        }
        /* FIXED (v4.14.0): P2-16 — the main executable's whole dynsym array
         * must fit in one PT_LOAD too (previously only the first entry was
         * validated, while symbol lookups walked nchain entries). */
        if (main_lib->symtab &&
            (main_lib->sym_count > UINT64_MAX / sizeof(Elf64_Sym) ||
             !ld_lib_contains(main_lib, (uint64_t)(uintptr_t)main_lib->symtab,
                              main_lib->sym_count * sizeof(Elf64_Sym)))) {
            ld_error("main DT_SYMTAB table outside image\n"); ld_exit(127);
        }
    }

    /* Add main to the global list */
    ld_lib_head = main_lib;

    /* Step 4: Load dependencies.
     * FIXED (v4.6.0): RPT-S14.2 - the return value was ignored, so a
     * missing library left the program running with unresolved symbols. */
    if (ld_load_dependencies(main_lib, &ld_lib_head) != 0) {
        ld_error("failed to load dependencies\n");
        ld_exit(127);
    }

    /* Step 5: Relocate all libraries (main first, then dependencies) */
    if (ld_relocate(main_lib, ld_lib_head) != 0) {
        ld_error("failed to relocate main binary\n");
        ld_exit(127);
    }
    for (struct ld_library *lib = main_lib->next; lib; lib = lib->next) {
        if (ld_relocate(lib, ld_lib_head) != 0) {
            ld_error("failed to relocate ");
            ld_error(lib->name);
            ld_fatal("");
        }
    }

    /* FIXED (v4.5.1): P0-6-LDSO-PLT — install the lazy-binding resolver.
     * The x86-64 PLT calls through GOT[1] (link_map) and GOT[2]
     * (resolver); without this the first PLT call of every image jumps
     * into an uninitialized GOT slot.  Images linked BIND_NOW need no
     * resolver (their JUMP_SLOT entries were resolved eagerly), but
     * installing it is harmless in that case. */
    for (struct ld_library *lib = ld_lib_head; lib; lib = lib->next) {
        if (lib->got && lib->jmprel && lib->pltrelsz > 0) {
            if (!ld_lib_contains(lib, (uint64_t)(uintptr_t)lib->got, 24)) {
                ld_error("DT_PLTGOT outside image in ");
                ld_error(lib->name);
                ld_fatal("");
            }
            lib->got[1] = (uint64_t)(uintptr_t)lib;
            lib->got[2] = (uint64_t)(uintptr_t)&ld_resolve_plt;
        }
    }

    /* Step 6: Call init functions (DT_INIT, DT_INIT_ARRAY) for each library */
    for (struct ld_library *lib = ld_lib_head; lib; lib = lib->next) {
        if (!lib->dynamic) continue;
        for (int i = 0; i < lib->dyn_count; ++i) {
            if (lib->dynamic[i].d_tag == DT_INIT) {
                uint64_t init_addr = lib->base + lib->dynamic[i].d_val;
                if (!ld_lib_contains(lib, init_addr, 1)) {
                    ld_error("DT_INIT outside image in ");
                    ld_error(lib->name);
                    ld_fatal("");
                }
                void (*init_func)(void) = (void (*)(void))(uintptr_t)init_addr;
                init_func();
            }
        }
        /* DT_INIT_ARRAY */
        uint64_t init_array = 0, init_arraysz = 0;
        for (int i = 0; i < lib->dyn_count; ++i) {
            if (lib->dynamic[i].d_tag == DT_INIT_ARRAY)
                init_array = lib->dynamic[i].d_val;
            if (lib->dynamic[i].d_tag == DT_INIT_ARRAYSZ)
                init_arraysz = lib->dynamic[i].d_val;
        }
        if (init_array && init_arraysz) {
            uint64_t arr_addr = lib->base + init_array;
            if (!ld_lib_contains(lib, arr_addr, init_arraysz)) {
                ld_error("DT_INIT_ARRAY outside image in ");
                ld_error(lib->name);
                ld_fatal("");
            }
            uint64_t *arr = (uint64_t *)(uintptr_t)arr_addr;
            uint64_t count = init_arraysz / sizeof(uint64_t);
            for (uint64_t j = 0; j < count; ++j) {
                void (*init_func)(void) = (void (*)(void))(uintptr_t)arr[j];
                if (init_func) init_func();
            }
        }
    }

    /* Step 7: Jump to the main binary's entry point.
     *
     * FIXED (v4.6.0): RPT-S14.1/S14.2 - the previous hand-off set
     * rdi/rsi/rdx but left RSP inside ld_start's own frame.  The CRT
     * _start ABI (and every ELF interpreter) requires the main program to
     * start with RSP pointing at argc on the ORIGINAL initial stack.  We
     * saved that pointer as `sp`; restore it here (the main _start is naked
     * and reads [rsp]/[rsp+8]), while still passing argc/argv/envp in the
     * SysV argument registers for entry points that prefer them. */
    main_entry = (void (*)(void))(uintptr_t)parsed.at_entry;
    if (!ld_lib_contains(main_lib, parsed.at_entry, 1)) {
        ld_error("AT_ENTRY outside the main image\n");
        ld_exit(127);
    }

    asm volatile (
        "mov %4, %%rsp\n\t"   /* restore the kernel-provided initial stack */
        "mov %0, %%rdi\n\t"   /* rdi = argc */
        "mov %1, %%rsi\n\t"   /* rsi = argv */
        "mov %2, %%rdx\n\t"   /* rdx = envp */
        "xor %%rbp, %%rbp\n\t" /* clear frame pointer */
        "jmp *%3\n\t"
        :
        : "r"((uint64_t)argc), "r"(argv), "r"(envp), "r"(main_entry),
          "r"(sp)
        : "rdi", "rsi", "rdx", "rbp", "memory"
    );

    /* Never reached */
    ld_exit(0);
}

/* FIXED (v4.5.1): P0-LDSO-NAKED-START — the old _start was compiled as a
 * NORMAL C function: the compiler emitted a prologue (6 pushes + sub
 * $0x58 = 0x88 bytes) BEFORE the `mov %rsp, %0` executed, so `sp` pointed
 * 0x88 below the true initial stack (verified in QEMU: kernel wrote argc
 * at 0x7fffffffef68, ld.so read 0x7fffffffeed0) and the auxv parsed as
 * all-zeros → "no AT_ENTRY".  The entry point must be naked so the first
 * instruction sees the kernel-provided RSP; hand the raw pointer to the
 * C body.
 * Placed AFTER ld_start (P0-LDSO-PLT-CALL): GAS then emits a direct
 * PC-relative `call ld_start` (no PLT32 / JUMP_SLOT). */
__attribute__((naked)) void _start(void) {
    asm volatile(
        "mov %rsp, %rdi\n\t"    /* rdi = initial stack (argc slot) */
        "and $-16, %rsp\n\t"    /* SysV ABI: 16-byte align before call */
        "call ld_start\n\t"     /* never returns */
        "ud2\n");
}
