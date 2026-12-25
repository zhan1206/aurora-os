/*
 * module.c - Kernel module loader
 *
 * Loads relocatable ELF object files (.ko) into the kernel address
 * space, resolves symbols against the kernel export table, applies
 * x86_64 relocations, and calls the module's init function.
 *
 * The kernel is identity-mapped, so physical addresses returned by
 * kmalloc() are directly usable as virtual addresses.
 */
#include "module.h"
#include "elf.h"
#include "vfs.h"
#include "include/errno.h"  /* FIXED (v4.4.2): BUILD-03 — for EBUSY */
#include "mem.h"
#include "mcs_lock.h"     /* FIXED (v4.11.0): P1-24 — spinlock_t module_lock */
#include "pagetable.h"    /* FIXED (v4.9.1): mark module text executable */
#include "include/log.h"
#include "include/kstdio.h"
#include "include/print.h"
#include "include/version.h"
#include "console.h"
#include "fs.h"
#include <string.h>

/* FIXED (v4.5.0): SEC-MODULE-DEV — MODULE_DEV_MODE was hardcoded to 1,
 * which compiled out the entire ECDSA signature verification block
 * (audit finding: every build accepted unsigned modules).  Set to 0.
 * FIXED (v4.15.0): P3-6 — verification is unconditional since v4.9.3
 * (module_sign_is_enabled()), independent of any macro; development builds
 * can still opt out explicitly with -DMODULE_DEV_MODE=1 or
 * -DMODULE_SIGN_SKIP. */
#ifndef MODULE_DEV_MODE
#define MODULE_DEV_MODE 0  /* 1 = skip signature verification (dev only) */
#endif

/* ================================================================
 * Kernel symbol table (linked list)
 * ================================================================ */
static struct module_symbol *kernel_syms = NULL;

/* ================================================================
 * Module list (linked list)
 * ================================================================ */
static struct kernel_module *module_head = NULL;

/* ================================================================
 * FIXED (v4.11.0): P1-24 — module subsystem locking.
 *
 * module_head and kernel_syms were plain global linked lists with NO
 * synchronization at all: two concurrent `mod load`s could cycle or lose
 * nodes, module_lookup_symbol() could walk a list another CPU was
 * inserting into, and unload could unlink/free a descriptor a loader was
 * still traversing.  One lock now covers every list access: symbol
 * registration and lookup, list/iterators, load insertion and unload
 * removal, and the dependency walks.
 *
 * Discipline: module_lock protects LIST STRUCTURE only.  It is never held
 * across signature verification, file I/O, ELF parsing/relocation, or a
 * module's init()/exit() — those are long (and init/exit run arbitrary
 * module code that may call exported helpers).  A load therefore parses
 * everything with the lock dropped and takes it only to publish/remove the
 * descriptor, and unload marks the descriptor MODULE_UNLOADING under the
 * lock before doing the slow teardown, so lookups already ignore it.
 * ================================================================ */
static spinlock_t module_lock = {0};

/* Remove @mod from module_head.  Caller holds module_lock.  Works no matter
 * where the node currently sits (a concurrent load may have inserted ahead
 * of ours), which is why the old `module_head = mod->next` error rollbacks
 * are replaced by this helper. */
static void module_list_remove_locked(struct kernel_module *mod) {
    if (!mod) return;
    if (module_head == mod) {
        module_head = mod->next;
        mod->next = NULL;
        return;
    }
    for (struct kernel_module *m = module_head; m; m = m->next) {
        if (m->next == mod) {
            m->next = mod->next;
            mod->next = NULL;
            return;
        }
    }
}

/* Locked variant used by the load error paths. */
static void module_list_remove(struct kernel_module *mod) {
    spin_lock(&module_lock);
    module_list_remove_locked(mod);
    spin_unlock(&module_lock);
}

/* ================================================================
 * Internal helpers
 * ================================================================ */

/* Round up to alignment */
static inline size_t align_up(size_t val, size_t align) {
    if (align == 0) return val;
    return (val + align - 1) & ~(align - 1);
}

/* Write a string to the console (thin wrapper) */
static void con_write(const char *s) {
    console_write(s);
}

/* Write an unsigned integer to the console */
static void con_write_uint(uint64_t val) {
    char buf[24];
    uitoa(val, buf, sizeof(buf));
    console_write(buf);
}

/* ================================================================
 * Symbol table management
 * ================================================================ */

int module_register_symbol(const char *name, void *addr) {
    if (!name || !addr) return -1;

    struct module_symbol *sym = (struct module_symbol *)kmalloc(sizeof(*sym));
    if (!sym) return -1;
    sym->name = name;
    sym->addr = addr;
    sym->next = NULL;
    /* FIXED (v4.11.0): P1-24 — publish under the module lock. */
    spin_lock(&module_lock);
    sym->next = kernel_syms;
    kernel_syms = sym;
    spin_unlock(&module_lock);
    return 0;
}

void *module_lookup_symbol(const char *name) {
    if (!name) return NULL;

    /* FIXED (v4.11.0): P1-24 — both lists are walked under module_lock so a
     * concurrent load/unload can neither corrupt nor free nodes mid-walk. */
    spin_lock(&module_lock);

    /* Search kernel symbol table */
    for (struct module_symbol *s = kernel_syms; s; s = s->next) {
        if (strcmp(s->name, name) == 0) {
            void *addr = s->addr;
            spin_unlock(&module_lock);
            return addr;
        }
    }

    /* Search module-local symbol tables.
     * FIXED (v4.6.0): RPT-§9.4 — m->syms is a linked list (one kmalloc'd
     * node per exported symbol, with the name appended after the node);
     * the old `m->syms[i]` indexing walked past the first node into
     * adjacent heap memory and then strcmp'd a wild pointer.  Traverse
     * the list instead. */
    void *found = NULL;
    for (struct kernel_module *m = module_head; m && !found; m = m->next) {
        if (m->state != MODULE_LIVE) continue;
        for (struct module_symbol *s = m->syms; s; s = s->next) {
            if (strcmp(s->name, name) == 0) { found = s->addr; break; }
        }
    }

    spin_unlock(&module_lock);
    return found;
}

/* FIXED (v4.6.0): RPT-§9.4 — release a module export list (one allocation
 * per node: the name is embedded right after the struct). */
static void module_free_symbol_list(struct module_symbol *syms) {
    while (syms) {
        struct module_symbol *next = syms->next;
        kfree(syms);
        syms = next;
    }
}

/* ================================================================
 * Module reference counting
 * FIXED (v4.11.0): P1-24 — atomic, because module_get/put may run on
 * different CPUs for the same descriptor.
 * ================================================================ */

void module_get(struct kernel_module *mod) {
    if (mod) __sync_fetch_and_add(&mod->refcount, 1);
}

void module_put(struct kernel_module *mod) {
    if (mod && mod->refcount > 0) __sync_fetch_and_sub(&mod->refcount, 1);
}

/* ================================================================
 * Module list management
 * ================================================================ */

struct kernel_module *module_find(const char *name) {
    if (!name) return NULL;
    spin_lock(&module_lock);
    struct kernel_module *found = NULL;
    for (struct kernel_module *m = module_head; m; m = m->next) {
        if (strcmp(m->name, name) == 0) { found = m; break; }
    }
    spin_unlock(&module_lock);
    return found;
}

/* One snapshot row per module for module_list(): the console output is slow
 * (polled UART) and must not run under module_lock. */
struct module_snap {
    char   name[64];
    int    state;
    void  *base;
    size_t size;
};

void module_list(void) {
    /* FIXED (v4.11.0): P1-24 — copy the list under module_lock, print after
     * unlocking.  Counting first keeps the snapshot allocation out of the
     * lock. */
    int count = 0;
    spin_lock(&module_lock);
    for (struct kernel_module *m = module_head; m; m = m->next) count++;
    spin_unlock(&module_lock);

    if (count == 0) {
        console_write_ansi("\x1b[90m");
        console_write("  No modules loaded.\n");
        console_write_ansi("\x1b[0m");
        return;
    }

    struct module_snap *snap =
        (struct module_snap *)kmalloc((size_t)count * sizeof(*snap));
    if (!snap) {
        console_write("  module_list: out of memory\n");
        return;
    }
    int n = 0;
    spin_lock(&module_lock);
    for (struct kernel_module *m = module_head; m && n < count; m = m->next) {
        size_t i = 0;
        for (; i < sizeof(snap[n].name) - 1 && m->name[i]; i++)
            snap[n].name[i] = m->name[i];
        snap[n].name[i] = '\0';
        snap[n].state = m->state;
        snap[n].base  = m->base;
        snap[n].size  = m->size;
        n++;
    }
    spin_unlock(&module_lock);

    console_write_ansi("\x1b[90m");
    console_write("  Name                    State       Base        Size\n");
    console_write_ansi("\x1b[0m");

    for (int i = 0; i < n; i++) {
        console_write("  ");
        console_write(snap[i].name);
        /* pad name to 24 chars */
        int nlen = 0;
        for (const char *p = snap[i].name; *p; p++) nlen++;
        for (int j = nlen; j < 24; j++) console_putc(' ');

        const char *state_str;
        const char *state_color;
        switch (snap[i].state) {
            case MODULE_LIVE:      state_str = "LIVE";   state_color = "\x1b[32m"; break;
            case MODULE_LOADING:   state_str = "LOADING"; state_color = "\x1b[33m"; break;
            case MODULE_UNLOADING: state_str = "UNLOAD";  state_color = "\x1b[33m"; break;
            default:               state_str = "DEAD";    state_color = "\x1b[31m"; break;
        }
        console_write_ansi(state_color);
        console_write(state_str);
        console_write_ansi("\x1b[0m");
        console_write("  ");

        char hex[24];
        con_write("0x");
        uitoa_hex((uint64_t)(uintptr_t)snap[i].base, hex, sizeof(hex));
        console_write(hex);
        console_write("  ");
        con_write_uint(snap[i].size);
        console_putc('\n');
    }

    kfree(snap);
}

/* ================================================================
 * Section layout helper
 * ================================================================ */

struct section_info {
    uint64_t addr;       /* assigned virtual address */
    uint64_t size;
    uint64_t file_offset;
    uint64_t align;
    uint32_t type;
    uint32_t shndx;      /* FIXED (v4.6.0): RPT-§9.4 — original section
                          * index, so RELA/symbol lookups map a section
                          * index to the loaded copy unambiguously instead
                          * of matching on (size, file_offset). */
    int      alloc;      /* SHF_ALLOC */
    /* FIXED (v4.11.0): P1-23b — final page permissions come from the ELF
     * section flags: EXECINSTR pages become RO+X, WRITE pages RW+NX,
     * everything else RO+NX. */
    int      exec;       /* SHF_EXECINSTR */
    int      write;      /* SHF_WRITE */
};

/* ================================================================
 * FIXED (v4.11.0): P1-23b — module page permissions (W^X).
 *
 * Restore the kernel identity-map default for the module's page run: RW and
 * non-executable.  Must run before the pages are returned to the buddy
 * allocator, because alloc_pages() memsets a freshly allocated block through
 * the identity map — a page left read-only (module .text) would fault.
 * ================================================================ */
static void module_restore_identity_pages(void *base, size_t span) {
    if (!base || span == 0) return;
    uint64_t start = (uint64_t)(uintptr_t)base & ~0xFFFULL;
    uint64_t end   = ((uint64_t)(uintptr_t)base + (uint64_t)span + 0xFFFULL)
                     & ~0xFFFULL;
    for (uint64_t a = start; a < end; a += PAGE_SIZE)
        (void)map_page(get_kernel_cr3(), a, a, PTE_PRESENT | PTE_RW | PTE_NX);
}

/* Apply the final W^X permissions to one module section's page range:
 * executable sections become read-only+executable, writable sections
 * read-write+non-executable, everything else read-only+non-executable.
 * Returns 0 on success, -1 if a mapping could not be updated. */
static int module_set_section_perms(const struct section_info *sec) {
    uint64_t start = sec->addr & ~0xFFFULL;
    uint64_t end   = (sec->addr + sec->size + 0xFFFULL) & ~0xFFFULL;

    uint64_t flags;
    if (sec->exec) {
        flags = PTE_PRESENT;                       /* RO + executable */
    } else if (sec->write) {
        flags = PTE_PRESENT | PTE_RW | PTE_NX;     /* RW + NX */
    } else {
        flags = PTE_PRESENT | PTE_NX;              /* RO + NX */
    }

    for (uint64_t a = start; a < end; a += PAGE_SIZE) {
        if (map_page(get_kernel_cr3(), a, a, flags) != 0) return -1;
    }
    return 0;
}

/* ================================================================
 * module_load: Load a relocatable ELF from VFS
 * ================================================================ */

/* ================================================================
 * FIXED (v4.6.0): RPT-§4.10/§9.4 — the whole module image is read into
 * kernel memory ONCE, signature-verified there, and then every ELF
 * structure is parsed from that immutable copy.  The old loader verified
 * one read of the file and then re-read the ELF header, section headers
 * and every section through vfs_read(), so a concurrent writer could
 * replace the file contents between verification and parsing (TOCTOU),
 * and each read raced with the file offset.  All bounds checks below are
 * against the in-memory image size.
 * ================================================================ */

#define MODULE_MAX_IMAGE_SIZE  (4u * 1024u * 1024u)

/* Bounded strlen for untrusted string tables (no NUL => returns max). */
static size_t module_strnlen(const char *s, size_t max) {
    size_t n = 0;
    while (n < max && s[n] != '\0') n++;
    return n;
}

/* Copy @size bytes at @off out of the module image.  0 on success. */
static int module_image_read(const uint8_t *image, size_t image_size,
                             uint64_t off, size_t size, void *dst) {
    if (off > image_size) return -1;
    if (size > image_size - (size_t)off) return -1;
    memcpy(dst, image + (size_t)off, size);
    return 0;
}

/* Section name with a guaranteed NUL inside the string table, or NULL. */
static const char *module_section_name(const char *shstrtab,
                                       size_t shstrtab_size,
                                       uint32_t name_off) {
    if (!shstrtab || name_off >= shstrtab_size) return NULL;
    size_t avail = shstrtab_size - name_off;
    if (module_strnlen(shstrtab + name_off, avail) >= avail) return NULL;
    return shstrtab + name_off;
}

/* Symbol name with a guaranteed NUL inside the string table, or NULL. */
static const char *module_symbol_name(const char *strtab, size_t strtab_size,
                                      uint32_t name_off) {
    if (!strtab || name_off >= strtab_size) return NULL;
    size_t avail = strtab_size - name_off;
    if (module_strnlen(strtab + name_off, avail) >= avail) return NULL;
    return strtab + name_off;
}

/* FIXED (v4.5.1): P1-MOD-DEPS/META — read a named section into a heap
 * buffer (NUL-terminated).  Returns NULL when the section is absent or
 * out of bounds. */
static char *module_read_section(const uint8_t *image, size_t image_size,
                                 const Elf64_Shdr *shdrs, uint16_t shnum,
                                 const char *shstrtab, size_t shstrtab_size,
                                 const char *want, size_t *out_len) {
    for (uint16_t i = 0; i < shnum; i++) {
        const char *sname = module_section_name(shstrtab, shstrtab_size,
                                                shdrs[i].sh_name);
        if (!sname || strcmp(sname, want) != 0) continue;
        if (shdrs[i].sh_size == 0 || shdrs[i].sh_size > 4096) return NULL;
        if (shdrs[i].sh_offset > image_size ||
            shdrs[i].sh_size > image_size - (size_t)shdrs[i].sh_offset)
            return NULL;
        char *buf = (char *)kmalloc(shdrs[i].sh_size + 1);
        if (!buf) return NULL;
        memcpy(buf, image + shdrs[i].sh_offset, shdrs[i].sh_size);
        buf[shdrs[i].sh_size] = '\0';
        if (out_len) *out_len = shdrs[i].sh_size;
        return buf;
    }
    return NULL;
}

/*
 * FIXED (v4.9.3): E-MOD-CYCLE — dependency auto-loading used to recurse
 * straight back into module_load(), so a dependency cycle (A depends on B,
 * B depends on A — constructible with perfectly valid signatures) recursed
 * until the kernel stack overflowed and panicked.  Every load is now tracked
 * with a depth counter; past the limit the load is refused with a clear
 * error instead of taking the machine down.
 */
#define MODULE_MAX_DEP_DEPTH 8
static int module_load_internal(const char *path, int depth);

int module_load(const char *path) {
    return module_load_internal(path, 0);
}

static int module_load_internal(const char *path, int depth) {
    if (!path) return -1;
    if (depth > MODULE_MAX_DEP_DEPTH) {
        log_printf(LOG_LEVEL_ERR,
                   "module_load: dependency chain too deep at '%s' "
                   "(cycle? limit %d)\n", path, MODULE_MAX_DEP_DEPTH);
        return -1;
    }

    /* FIXED (v4.5.1): P1-MOD-DEPS/META — metadata and dependency state
     * collected from the ELF's .modinfo.* / .aurora_deps sections and
     * transferred to the module descriptor after loading. */
    struct module_version meta_ver = { 0, 0, 0 };
    char  *meta_author = NULL;
    char  *meta_desc   = NULL;
    char  *meta_license = NULL;
    char **dep_names   = NULL;
    int    num_deps    = 0;
    struct module_symbol *export_list = NULL;   /* temp: exported globals */
    int    num_exports = 0;

    /* ================================================================
     * FIXED (v4.6.0): RPT-§4.10 — read the module image ONCE into kernel
     * memory, verify that copy, then parse ELF from the same copy.
     * Previously the signature check read the file, freed the buffer, and
     * the loader re-read every ELF structure through vfs_read(), leaving a
     * TOCTOU window in which a concurrent writer could swap the file
     * between verification and loading.
     * ================================================================ */
    struct file *f = vfs_open(path, 0);
    if (!f) {
        log_printf(LOG_LEVEL_ERR, "module_load: cannot open %s\n", path);
        return -1;
    }

    size_t image_size = (f->inode ? f->inode->size : 0);
    if (image_size == 0 || image_size > MODULE_MAX_IMAGE_SIZE) {
        log_printf(LOG_LEVEL_ERR, "module_load: %s bad size %zu\n", path, image_size);
        vfs_close(f);
        return -1;
    }

    uint8_t *image = (uint8_t *)kmalloc(image_size);
    if (!image) {
        log_printf(LOG_LEVEL_ERR, "module_load: OOM reading %s\n", path);
        vfs_close(f);
        return -1;
    }
    f->offset = 0;
    if (vfs_read(f, image, image_size) != (ssize_t)image_size) {
        log_printf(LOG_LEVEL_ERR, "module_load: read failed for %s\n", path);
        kfree(image);
        vfs_close(f);
        return -1;
    }
    vfs_close(f);
    f = NULL;

    /* ================================================================
     * FIXED (v4.2.8, v4.5.0): SEC-MODULE — Module signature verification.
     *
     * Module signatures are real ECDSA P-256 (secp256r1) over SHA-256
     * (kernel/module_sign.c: finite-field arithmetic, scalar mult,
     * SHA-256, ECDSA verify; offline signing via tools/module_sign.py).
     * Verification is compiled in by default and FAILS CLOSED: with the
     * unprovisioned development key every module without a valid signature is
     * rejected.  Provision a real key pair with `make gen-key` (injects
     * build/pubkey.h via -include).
     * FIXED (v4.9.3): E-MOD-FAILOPEN — "by default" is now literal: the check
     * no longer depends on -DMODULE_SIGN_CHECK being present (see
     * module_sign_is_enabled()).
     * ================================================================ */
#if MODULE_DEV_MODE
    /* FIXED (v4.3.3): MOD-003 — Dev mode: skip signature check */
    log_printf(LOG_LEVEL_WARN, "mod: DEV MODE — skipping signature verification\n");
#else
    if (module_sign_is_enabled()) {
        if (image_size < MODULE_SIGN_HEADER_MIN_SIZE) {
            log_printf(LOG_LEVEL_ERR,
                "module_load: %s too small for signature (%zu bytes)\n",
                path, image_size);
            kfree(image);
            return -1;
        }
        if (module_sign_verify(image, image_size) != 0) {
            log_printf(LOG_LEVEL_ERR,
                "module_load: %s signature verification failed\n", path);
            kfree(image);
            return -1;
        }
        log_printf(LOG_LEVEL_INFO, "module_load: %s signature verified\n", path);
    } else {
        /* FIXED (v4.9.3): E-MOD-FAILOPEN — say it out loud when the build
         * deliberately opted out of signature verification. */
        log_printf(LOG_LEVEL_WARN,
                   "module_load: signature verification DISABLED at build time "
                   "(MODULE_SIGN_SKIP) — loading %s unverified\n", path);
    }
#endif /* FIXED (v4.3.3): MOD-003 */

    /* Read ELF header from the verified image */
    Elf64_Ehdr ehdr;
    if (module_image_read(image, image_size, 0, sizeof(ehdr), &ehdr) != 0) {
        log_printf(LOG_LEVEL_ERR, "module_load: read ehdr failed\n");
        kfree(image);
        return -1;
    }

    if (ehdr.e_ident[0] != 0x7f || ehdr.e_ident[1] != 'E' ||
        ehdr.e_ident[2] != 'L' || ehdr.e_ident[3] != 'F') {
        log_printf(LOG_LEVEL_ERR, "module_load: bad ELF magic\n");
        kfree(image);
        return -1;
    }

    if (ehdr.e_machine != 0x3E) {
        log_printf(LOG_LEVEL_ERR, "module_load: not x86-64\n");
        kfree(image);
        return -1;
    }

    /* Must be a relocatable object (ET_REL = 1) */
    if (ehdr.e_type != 1) {
        log_printf(LOG_LEVEL_ERR, "module_load: not a relocatable object (type=%d)\n", ehdr.e_type);
        kfree(image);
        return -1;
    }

    if (ehdr.e_shnum == 0 || ehdr.e_shoff == 0 || ehdr.e_shnum > 512) {
        log_printf(LOG_LEVEL_ERR, "module_load: no/bad section headers\n");
        kfree(image);
        return -1;
    }

    /* Read section headers (bounds checked against the image) */
    uint16_t shnum = ehdr.e_shnum;
    Elf64_Shdr *shdrs = (Elf64_Shdr *)kmalloc(shnum * sizeof(Elf64_Shdr));
    if (!shdrs) { kfree(image); return -1; }

    if (module_image_read(image, image_size, ehdr.e_shoff,
                          (size_t)shnum * sizeof(Elf64_Shdr), shdrs) != 0) {
        log_printf(LOG_LEVEL_ERR, "module_load: read shdrs failed\n");
        kfree(shdrs);
        kfree(image);
        return -1;
    }

    /* Read section header string table.
     * Bug #8 fix: validate e_shstrndx bounds before using as array index. */
    if (ehdr.e_shstrndx >= shnum) {
        log_printf(LOG_LEVEL_ERR, "module_load: invalid e_shstrndx (%u >= %u)\n",
                   ehdr.e_shstrndx, shnum);
        kfree(shdrs);
        kfree(image);
        return -1;
    }

    Elf64_Shdr *shstrtab_hdr = &shdrs[ehdr.e_shstrndx];

    /* Bug #9 fix: validate sh_size and sh_offset against the image size. */
    size_t shstrtab_size = shstrtab_hdr->sh_size;
    if (shstrtab_size == 0 || shstrtab_size > 65536) {
        log_printf(LOG_LEVEL_ERR, "module_load: shstrtab size invalid (%zu)\n",
                   shstrtab_size);
        kfree(shdrs);
        kfree(image);
        return -1;
    }

    if (shstrtab_hdr->sh_offset > image_size ||
        shstrtab_size > image_size - (size_t)shstrtab_hdr->sh_offset) {
        log_printf(LOG_LEVEL_ERR, "module_load: shstrtab offset/size out of file bounds\n");
        kfree(shdrs);
        kfree(image);
        return -1;
    }

    char *shstrtab = (char *)kmalloc(shstrtab_size);
    if (!shstrtab) { kfree(shdrs); kfree(image); return -1; }
    memcpy(shstrtab, image + shstrtab_hdr->sh_offset, shstrtab_size);

    /* FIXED (v4.5.1): P1-MOD-DEPS/META — parse the module metadata and
     * dependency declarations.  The .modinfo.* sections are declared by
     * the MODULE_VERSION/AUTHOR/DESCRIPTION/LICENSE macros in module.h;
     * .aurora_deps carries a comma-separated list of module names. */
    {
        size_t mlen = 0;
        char *vsec = module_read_section(image, image_size, shdrs, shnum, shstrtab,
                                         shstrtab_size, ".modinfo.version", &mlen);
        if (vsec) {
            if (mlen >= sizeof(struct module_version)) {
                memcpy(&meta_ver, vsec, sizeof(struct module_version));
            }
            kfree(vsec);
        }
        meta_author  = module_read_section(image, image_size, shdrs, shnum, shstrtab,
                                           shstrtab_size, ".modinfo.author", NULL);
        meta_desc    = module_read_section(image, image_size, shdrs, shnum, shstrtab,
                                           shstrtab_size, ".modinfo.desc", NULL);
        meta_license = module_read_section(image, image_size, shdrs, shnum, shstrtab,
                                           shstrtab_size, ".modinfo.license", NULL);

        char *dsec = module_read_section(image, image_size, shdrs, shnum, shstrtab,
                                         shstrtab_size, ".aurora_deps", NULL);
        if (dsec) {
            /* Count comma/newline-separated tokens */
            int count = 0;
            for (char *p = dsec; *p; p++) {
                if ((*p == ',' || *p == '\n') && p != dsec && p[-1] != ',' && p[-1] != '\n')
                    count++;
            }
            char *last = dsec;
            while (*last) last++;
            if (last > dsec && last[-1] != ',' && last[-1] != '\n') count++;

            if (count > 0) {
                dep_names = (char **)kmalloc((size_t)count * sizeof(char *));
                if (!dep_names) {
                    kfree(dsec);
                    kfree(meta_author); kfree(meta_desc); kfree(meta_license);
                    kfree(shstrtab); kfree(shdrs); kfree(image);
                    return -1;
                }
                int idx = 0;
                char *tok = dsec;
                while (*tok && idx < count) {
                    while (*tok == ',' || *tok == '\n' || *tok == ' ') tok++;
                    if (!*tok) break;
                    char *end = tok;
                    while (*end && *end != ',' && *end != '\n') end++;
                    size_t tlen = (size_t)(end - tok);
                    dep_names[idx] = (char *)kmalloc(tlen + 1);
                    if (!dep_names[idx]) break;
                    memcpy(dep_names[idx], tok, tlen);
                    dep_names[idx][tlen] = '\0';
                    idx++;
                    tok = end;
                }
                num_deps = idx;
            }
            kfree(dsec);
        }
    }

    /* --- First pass: collect allocatable sections and compute total size ---
     * FIXED (v4.6.0): RPT-§4.10 — total_size was NEVER accumulated: the
     * old loop only aligned it before each section, so kmalloc(0) was
     * called below (returns NULL) and every module_load() failed with
     * "kmalloc failed" - the whole module subsystem, including the ECDSA
     * signature gate, was dead code at run time.  Each allocatable
     * section now contributes its sh_size, with 64-bit overflow checks
     * and an image-bounds check for its payload. */
    #define MAX_SECTIONS 64
    struct section_info secs[MAX_SECTIONS];
    int nsecs = 0;
    size_t total_size = 0;
    /* FIXED (v4.11.0): P1-23b — sections are laid out page-aligned, so every
     * page of the module belongs to exactly one section.  That is what makes
     * per-section W^X permissions possible without any page mixing module
     * code with module data (or with unrelated kernel heap). */

    /* Also locate symtab and strtab for later.  FIXED (v4.6.0): RPT-§9.4
     * — this scan is independent of the alloc-section cap: previously the
     * loop condition stopped scanning once MAX_SECTIONS allocatable
     * sections had been collected, so a module with many sections lost
     * its symbol table (init/exit were then silently not called). */
    Elf64_Shdr *symtab_hdr = NULL;
    Elf64_Shdr *strtab_hdr = NULL;
    int alloc_sections = 0;
    for (int i = 0; i < shnum; i++) {
        if (shdrs[i].sh_type == SHT_SYMTAB && !symtab_hdr) symtab_hdr = &shdrs[i];
        if (shdrs[i].sh_type == SHT_STRTAB && i != ehdr.e_shstrndx && !strtab_hdr)
            strtab_hdr = &shdrs[i];
        if ((shdrs[i].sh_flags & 0x2) && shdrs[i].sh_size != 0) alloc_sections++;
    }
    if (alloc_sections > MAX_SECTIONS) {
        log_printf(LOG_LEVEL_ERR, "module_load: too many allocatable sections (%d > %d)\n",
                   alloc_sections, MAX_SECTIONS);
        kfree(shstrtab); kfree(shdrs); kfree(image);
        return -1;
    }

    for (int i = 0; i < shnum && nsecs < MAX_SECTIONS; i++) {
        uint64_t sh_flags = shdrs[i].sh_flags;
        int is_alloc = (sh_flags & 0x2) != 0;  /* SHF_ALLOC */

        if (!is_alloc || shdrs[i].sh_size == 0) continue;

        uint64_t align = shdrs[i].sh_addralign;
        /* Bug #46: attacker-controlled sh_addralign can cause overflow in
         * alignment calculations. Validate it is a power of 2 and within
         * a reasonable range (<= 4096, the page size). */
        if (align == 0 || (align & (align - 1)) != 0 || align > 4096) {
            log_printf(LOG_LEVEL_ERR, "module_load: invalid sh_addralign %llu\n",
                       (unsigned long long)align);
            kfree(shstrtab); kfree(shdrs); kfree(image);
            return -1;
        }
        /* FIXED (v4.11.0): P1-23b — lay every allocatable section out on a
         * page boundary (<= 4096 satisfies every legal sh_addralign).  A
         * page must never contain both executable text and writable data. */
        align = PAGE_SIZE;

        /* FIXED (v4.11.0): P1-23b — W^X at section granularity: a section
         * that is both executable and writable cannot be given safe page
         * permissions, so refuse the module instead of mapping it RWX. */
        int sec_exec  = (sh_flags & 0x4) != 0;   /* SHF_EXECINSTR */
        int sec_write = (sh_flags & 0x1) != 0;   /* SHF_WRITE */
        if (sec_exec && sec_write) {
            log_printf(LOG_LEVEL_ERR,
                       "module_load: section %d is both writable and executable "
                       "— refusing W^X violation\n", i);
            kfree(shstrtab); kfree(shdrs); kfree(image);
            return -1;
        }

        /* The payload must lie inside the verified image (NOBITS has no
         * file bytes).  Reading sections via vfs_read() re-read the file
         * and raced with writers; this check makes the copy safe. */
        if (shdrs[i].sh_type != SHT_NOBITS) {
            if (shdrs[i].sh_offset > image_size ||
                shdrs[i].sh_size > image_size - (size_t)shdrs[i].sh_offset) {
                log_printf(LOG_LEVEL_ERR, "module_load: section %d out of bounds\n", i);
                kfree(shstrtab); kfree(shdrs); kfree(image);
                return -1;
            }
        }

        /* Bug #10 fix: integer-overflow-safe accumulation. */
        size_t old_total = total_size;
        total_size = align_up(total_size, (size_t)align);
        if (total_size < old_total) {
            log_printf(LOG_LEVEL_ERR, "module_load: total_size overflow\n");
            kfree(shstrtab); kfree(shdrs); kfree(image);
            return -1;
        }
        if ((size_t)shdrs[i].sh_size > SIZE_MAX - total_size) {
            log_printf(LOG_LEVEL_ERR, "module_load: total_size overflow\n");
            kfree(shstrtab); kfree(shdrs); kfree(image);
            return -1;
        }
        total_size += (size_t)shdrs[i].sh_size;
        if (total_size > MODULE_MAX_IMAGE_SIZE) {
            log_printf(LOG_LEVEL_ERR, "module_load: module too large (%zu)\n", total_size);
            kfree(shstrtab); kfree(shdrs); kfree(image);
            return -1;
        }

        secs[nsecs].addr        = 0;  /* will be assigned */
        secs[nsecs].size        = shdrs[i].sh_size;
        secs[nsecs].file_offset = shdrs[i].sh_offset;
        secs[nsecs].align       = align;
        secs[nsecs].type        = shdrs[i].sh_type;
        secs[nsecs].shndx       = (uint32_t)i;
        secs[nsecs].alloc       = 1;
        secs[nsecs].exec        = sec_exec;
        secs[nsecs].write       = sec_write;
        nsecs++;
    }

    if (nsecs == 0 || total_size == 0) {
        log_printf(LOG_LEVEL_ERR, "module_load: no allocatable sections\n");
        kfree(shstrtab); kfree(shdrs); kfree(image);
        return -1;
    }

    /* FIXED (v4.11.0): P1-23b — round the layout up to a whole number of
     * pages (the tail of the last section's page is padding). */
    total_size = align_up(total_size, PAGE_SIZE);
    if (total_size == 0 ||
        total_size > MODULE_MAX_IMAGE_SIZE - (size_t)PAGE_SIZE) {
        log_printf(LOG_LEVEL_ERR,
                   "module_load: module layout too large (%zu bytes)\n",
                   total_size);
        kfree(shstrtab); kfree(shdrs); kfree(image);
        return -1;
    }

    /* FIXED (v4.11.0): P1-23b — dedicated, page-aligned module memory.
     *
     * `total_size` is page-aligned, so adding one page forces kmalloc()'s
     * large-allocation path (> PAGE_SIZE), which returns a page-aligned,
     * physically contiguous buddy block instead of a slab object.  Module
     * pages are therefore never shared with unrelated kernel heap objects —
     * the old code made a slab page executable and exposed its neighbours.
     * kfree() recovers the page order from the page descriptor, and the
     * extra page is allocation slack that is never used as module data. */
    size_t alloc_size = total_size + PAGE_SIZE;
    void *alloc_base = kmalloc(alloc_size);
    if (!alloc_base) {
        log_printf(LOG_LEVEL_ERR, "module_load: kmalloc failed\n");
        kfree(shstrtab); kfree(shdrs); kfree(image);
        return -1;
    }
    void *mod_base = alloc_base;   /* page-aligned by the buddy allocator */
    memset(mod_base, 0, total_size);

    /* --- Second pass: assign addresses and copy section data from the
     * verified image (no more file reads, no TOCTOU). --- */
    size_t current_offset = 0;
    for (int i = 0; i < nsecs; i++) {
        current_offset = align_up(current_offset, secs[i].align);
        secs[i].addr = (uint64_t)(uintptr_t)mod_base + current_offset;

        if (secs[i].type != SHT_NOBITS) {
            if (module_image_read(image, image_size, secs[i].file_offset,
                                  (size_t)secs[i].size,
                                  (void *)(uintptr_t)secs[i].addr) != 0) {
                log_printf(LOG_LEVEL_ERR, "module_load: copy section %d failed\n", i);
                kfree(alloc_base); kfree(shstrtab); kfree(shdrs); kfree(image);
                return -1;
            }
        }
        current_offset += secs[i].size;
    }

    /* --- Resolve symbols and apply relocations --- */
    char *strtab_data = NULL;
    size_t strtab_size = 0;
    if (strtab_hdr && strtab_hdr->sh_size > 0) {
        /* Bug #11 fix: validate strtab size before kmalloc (1MB cap) and
         * against the verified image. */
        if (strtab_hdr->sh_size > 1048576) {
            log_printf(LOG_LEVEL_ERR, "module_load: strtab size too large (%llu)\n",
                       (unsigned long long)strtab_hdr->sh_size);
            kfree(alloc_base); kfree(shstrtab); kfree(shdrs); kfree(image);
            return -1;
        }
        if (strtab_hdr->sh_offset > image_size ||
            strtab_hdr->sh_size > image_size - (size_t)strtab_hdr->sh_offset) {
            log_printf(LOG_LEVEL_ERR, "module_load: strtab out of bounds\n");
            kfree(alloc_base); kfree(shstrtab); kfree(shdrs); kfree(image);
            return -1;
        }
        strtab_data = (char *)kmalloc(strtab_hdr->sh_size);
        if (strtab_data) {
            memcpy(strtab_data, image + strtab_hdr->sh_offset, strtab_hdr->sh_size);
            strtab_size = (size_t)strtab_hdr->sh_size;
        }
    }

    Elf64_Sym *symtab_data = NULL;
    uint32_t symtab_count = 0;
    if (symtab_hdr && symtab_hdr->sh_size >= sizeof(Elf64_Sym)) {
        if (symtab_hdr->sh_size > 1048576) {
            log_printf(LOG_LEVEL_ERR, "module_load: symtab size too large\n");
            kfree(strtab_data); kfree(alloc_base); kfree(shstrtab);
            kfree(shdrs); kfree(image);
            return -1;
        }
        if (symtab_hdr->sh_offset > image_size ||
            symtab_hdr->sh_size > image_size - (size_t)symtab_hdr->sh_offset) {
            log_printf(LOG_LEVEL_ERR, "module_load: symtab out of bounds\n");
            kfree(strtab_data); kfree(alloc_base); kfree(shstrtab);
            kfree(shdrs); kfree(image);
            return -1;
        }
        symtab_data = (Elf64_Sym *)kmalloc(symtab_hdr->sh_size);
        if (symtab_data) {
            memcpy(symtab_data, image + symtab_hdr->sh_offset, symtab_hdr->sh_size);
            symtab_count = symtab_hdr->sh_size / sizeof(Elf64_Sym);
        }
    }

    /* Process all RELA sections */
    int relocate_errors = 0;
    for (int i = 0; i < shnum; i++) {
        if (shdrs[i].sh_type != SHT_RELA) continue;
        if (shdrs[i].sh_size == 0) continue;

        /* The section being relocated */
        uint32_t target_sec = shdrs[i].sh_info;
        uint64_t target_base = 0;
        uint64_t tgt_size = 0;  /* FIXED (v4.5.0): SEC-MODULE-RELOC — hoisted
                                 * out of the if-block so the per-relocation
                                 * bounds check can use the section size. */

        /* Compute the base address of the target section.
         * FIXED (v4.6.0): RPT-§9.4 — map the section INDEX to the loaded
         * copy.  The old code matched on (size, file_offset) tuples,
         * which two different sections can share, so a relocation could
         * be applied to the wrong section.
         * Bug #12 fix: validate target_sec is a valid section index and
         * that the target section type is one we can relocate. */
        if (target_sec < shnum &&
            (shdrs[target_sec].sh_flags & 0x2) &&
            (shdrs[target_sec].sh_type == SHT_PROGBITS ||
             shdrs[target_sec].sh_type == SHT_NOBITS)) {
            tgt_size = shdrs[target_sec].sh_size;
            for (int j = 0; j < nsecs; j++) {
                if (secs[j].shndx == target_sec) {
                    target_base = secs[j].addr;
                    break;
                }
            }
        }

        /* Skip relocation if target section not found (avoid wild writes to address 0) */
        if (target_base == 0) {
            log_printf(LOG_LEVEL_WARN, "module_load: RELA target section %u not found, skipping\n", target_sec);
            continue;
        }

        /* Read RELA entries */
        uint64_t rela_count = shdrs[i].sh_size / sizeof(Elf64_Rela);
        /* Cap RELA section size to 1MB to prevent excessive allocation */
        if (shdrs[i].sh_size > (1ULL << 20)) {
            log_printf(LOG_LEVEL_WARN, "module_load: RELA section %d too large (%llu bytes), skipping\n",
                       i, (unsigned long long)shdrs[i].sh_size);
            continue;
        }
        Elf64_Rela *relas = (Elf64_Rela *)kmalloc(shdrs[i].sh_size);
        if (!relas) continue;
        if (shdrs[i].sh_offset > image_size ||
            shdrs[i].sh_size > image_size - (size_t)shdrs[i].sh_offset ||
            module_image_read(image, image_size, shdrs[i].sh_offset,
                              (size_t)shdrs[i].sh_size, relas) != 0) {
            log_printf(LOG_LEVEL_WARN, "module_load: RELA section %d out of bounds\n", i);
            kfree(relas);
            continue;
        }

        for (uint64_t r = 0; r < rela_count; r++) {
            uint64_t r_offset = relas[r].r_offset;
            uint64_t r_info   = relas[r].r_info;
            int64_t  r_addend = relas[r].r_addend;
            uint32_t r_type   = ELF64_R_TYPE(r_info);
            uint32_t r_sym    = ELF64_R_SYM(r_info);

            /* FIXED (v4.5.0): SEC-MODULE-RELOC — the previous check only
             * bounded r_offset by total_size (the whole module buffer),
             * but the write target is target_base + r_offset, so a small
             * target section at a high base could still be written up to
             * ~total_size bytes past the section (heap overflow).  Bound
             * r_offset by the TARGET SECTION size in addition to the
             * module buffer bound.
             * FIXED (S4, 1.0 backlog): the bound used a hardcoded 8 bytes
             * for every relocation type.  PC32/PLT32/32/32S only write
             * 4 bytes, so a legal 4-byte relocation in the last 4 bytes of
             * a section (the last `call` in .text of the sample module)
             * was rejected as out of bounds and no real module could ever
             * load.  The check is now relocation-width aware. */
            size_t reloc_width;
            switch (r_type) {
                case R_X86_64_64:
                case R_X86_64_RELATIVE:
                    reloc_width = 8;
                    break;
                case R_X86_64_PC32:
                case R_X86_64_PLT32:
                case R_X86_64_32:
                case R_X86_64_32S:
                    reloc_width = 4;
                    break;
                default:
                    reloc_width = 8;   /* conservative for unknown types */
                    break;
            }
            if (r_offset > tgt_size || reloc_width > tgt_size - r_offset ||
                r_offset > total_size || reloc_width > total_size - r_offset) {
                log_printf(LOG_LEVEL_ERR, "module_load: relocation r_offset %llu out of bounds "
                           "(target section %llu bytes, module size %zu)\n",
                           (unsigned long long)r_offset,
                           (unsigned long long)tgt_size, total_size);
                relocate_errors++;
                continue;
            }
            if (target_base + r_offset < target_base) {
                log_printf(LOG_LEVEL_ERR, "module_load: relocation address overflow (base=0x%llx, offset=%llu)\n",
                           (unsigned long long)target_base, (unsigned long long)r_offset);
                relocate_errors++;
                continue;
            }

            uint8_t *patch_addr = (uint8_t *)(uintptr_t)(target_base + r_offset);
            uint64_t S = 0;  /* symbol value */
            const char *sym_name = NULL;

            /* FIXED (S4, 1.0 backlog): ELF relocation semantics — a symbol
             * DEFINED in one of the loaded sections (st_shndx != SHN_UNDEF)
             * resolves to that section's loaded address + st_value.  The
             * old code only looked at STB_GLOBAL/STB_WEAK symbols by name,
             * so every STB_LOCAL symbol — in particular the SECTION
             * symbols GCC uses for .rodata/.bss references
             * (R_X86_64_32 .rodata.str1.1+addend) — resolved to 0 and the
             * module dereferenced near-NULL addresses.  Undefined globals
             * still resolve through the kernel/module export tables. */
            if (r_sym > 0 && r_sym < symtab_count && symtab_data) {
                uint16_t sym_shndx = symtab_data[r_sym].st_shndx;
                int sym_bind = ELF64_ST_BIND(symtab_data[r_sym].st_info);

                if (sym_shndx != 0 /* SHN_UNDEF */ && sym_shndx < shnum) {
                    for (int j = 0; j < nsecs; j++) {
                        if (secs[j].shndx == (uint32_t)sym_shndx) {
                            S = secs[j].addr +
                                (uint64_t)symtab_data[r_sym].st_value;
                            break;
                        }
                    }
                } else if (sym_bind == STB_GLOBAL || sym_bind == STB_WEAK) {
                    if (!strtab_data) {
                        log_printf(LOG_LEVEL_WARN,
                                   "module_load: relocation needs strtab\n");
                        relocate_errors++;
                        continue;
                    }
                    /* FIXED (v4.6.0): RPT-§9.4 — symbol names are validated
                     * as NUL-terminated strings inside the (copied) string
                     * table; a name that runs to the end of the table used to
                     * make module_lookup_symbol()'s strcmp() read past it. */
                    sym_name = module_symbol_name(strtab_data, strtab_size,
                                                  symtab_data[r_sym].st_name);
                    if (!sym_name) {
                        log_printf(LOG_LEVEL_WARN, "module_load: bad symbol st_name\n");
                        relocate_errors++;
                        continue;
                    }
                    void *sym_addr = module_lookup_symbol(sym_name);
                    if (sym_addr) {
                        S = (uint64_t)(uintptr_t)sym_addr;
                    } else if (sym_bind == STB_WEAK) {
                        S = 0;  /* weak undefined → 0 */
                    } else {
                        log_printf(LOG_LEVEL_WARN, "module_load: undefined symbol '%s'\n", sym_name);
                        relocate_errors++;
                    }
                }
            }

            switch (r_type) {
                case R_X86_64_64:
                    /* S + A */
                    *(uint64_t *)(uintptr_t)patch_addr = S + (uint64_t)r_addend;
                    break;

                case R_X86_64_PC32: {
                    /* S + A - P (32-bit PC-relative) */
                    uint64_t P = target_base + r_offset;
                    int64_t val = (int64_t)(S + (uint64_t)r_addend - P);
                    int32_t *p32 = (int32_t *)(uintptr_t)patch_addr;
                    *p32 = (int32_t)val;
                    break;
                }

                case R_X86_64_PLT32: {
                    /* FIXED (v4.6.0): RPT-§9.4 follow-up — x86-64 GCC emits
                     * R_X86_64_PLT32 (4) for `call symbol` in -fno-pic code.
                     * Kernel modules have no PLT, so it relaxes to the same
                     * S + A - P computation as PC32.  Without this case every
                     * module calling an exported kernel symbol (console_write,
                     * log_printf, ...) failed to load with "unknown relocation
                     * type 4". */
                    uint64_t P = target_base + r_offset;
                    int64_t val = (int64_t)(S + (uint64_t)r_addend - P);
                    int32_t *p32 = (int32_t *)(uintptr_t)patch_addr;
                    *p32 = (int32_t)val;
                    break;
                }

                case R_X86_64_32:
                    /* S + A (32-bit) */
                    *(uint32_t *)(uintptr_t)patch_addr = (uint32_t)(S + (uint64_t)r_addend);
                    break;

                case R_X86_64_32S: {
                    /* S + A (32-bit sign-extended) */
                    int32_t *p32s = (int32_t *)(uintptr_t)patch_addr;
                    *p32s = (int32_t)(S + (uint64_t)r_addend);
                    break;
                }

                case R_X86_64_RELATIVE:
                    /* B + A (base address of the module + addend) */
                    *(uint64_t *)(uintptr_t)patch_addr =
                        (uint64_t)(uintptr_t)mod_base + (uint64_t)r_addend;
                    break;

                default:
                    log_printf(LOG_LEVEL_WARN, "module_load: unknown relocation type %d\n", r_type);
                    relocate_errors++;
                    break;
            }
        }
        kfree(relas);
    }

    /* --- Look up module's init/exit symbols BEFORE freeing symtab/strtab ---
     * BUGFIX: The original code freed symtab_data and strtab_data first,
     * then tried to look up init/exit symbols from the freed memory (UAF).
     * FIXED (v4.5.1): P1-MOD-DEPS/META — also collect every DEFINED global
     * symbol into the module's export table so other modules can import
     * cross-module symbols (module_lookup_symbol searches mod->syms).
     * FIXED (v4.6.0): RPT-§9.4 — init/exit addresses are now bounds
     * checked: the symbol's section must be one of the sections actually
     * loaded and st_value must lie inside it (st_value is ELF-controlled,
     * so previously an unsigned/malicious module could store ANY 64-bit
     * value there and get the kernel to jump to it from module_load()).
     * A bad init/exit symbol rejects the whole module. */
    void (*module_init_fn)(void) = NULL;
    void (*module_exit_fn)(void) = NULL;
    int    bad_entry_symbol = 0;
    if (symtab_data && strtab_data && symtab_count > 0) {
        for (uint32_t s = 0; s < symtab_count; s++) {
            if (ELF64_ST_BIND(symtab_data[s].st_info) != STB_GLOBAL) continue;
            const char *sn = module_symbol_name(strtab_data, strtab_size,
                                                symtab_data[s].st_name);
            if (!sn) continue;

            /* Find the loaded copy of the section this symbol lives in.
             * FIXED (v4.6.0): map by section INDEX (shndx) instead of the
             * ambiguous (file_offset, size) tuple. */
            uint16_t sndx = symtab_data[s].st_shndx;
            uint64_t sec_addr = 0;
            uint64_t sec_size = 0;
            int      sec_found = 0;
            if (sndx != 0 /* SHN_UNDEF */ && sndx < shnum) {
                for (int j = 0; j < nsecs; j++) {
                    if (secs[j].shndx == (uint32_t)sndx) {
                        sec_addr  = secs[j].addr;
                        sec_size  = secs[j].size;
                        sec_found = 1;
                        break;
                    }
                }
            }

            /* Every DEFINED global symbol must resolve inside loaded
             * section data; entry points additionally must satisfy
             * st_value < section size. */
            if (sec_found) {
                if (symtab_data[s].st_value > sec_size ||
                    (symtab_data[s].st_size > 0 &&
                     symtab_data[s].st_value + symtab_data[s].st_size > sec_size)) {
                    if (strcmp(sn, "init") == 0 || strcmp(sn, "exit") == 0) {
                        log_printf(LOG_LEVEL_ERR,
                            "module_load: entry symbol '%s' outside its section\n", sn);
                        bad_entry_symbol = 1;
                    }
                    continue;
                }
                uint64_t sym_addr = sec_addr + symtab_data[s].st_value;

                if (strcmp(sn, "init") == 0) {
                    module_init_fn = (void (*)(void))(uintptr_t)sym_addr;
                } else if (strcmp(sn, "exit") == 0) {
                    module_exit_fn = (void (*)(void))(uintptr_t)sym_addr;
                }

                /* FIXED (v4.5.1): P1-MOD-DEPS/META — export the symbol
                 * (name is copied out; strtab is freed below). */
                if (strcmp(sn, "init") != 0 && strcmp(sn, "exit") != 0) {
                    size_t nlen = strlen(sn);
                    struct module_symbol *es =
                        (struct module_symbol *)kmalloc(sizeof(*es) + nlen + 1);
                    if (es) {
                        char *ncopy = (char *)(es + 1);
                        memcpy(ncopy, sn, nlen + 1);
                        es->name = ncopy;
                        es->addr = (void *)(uintptr_t)sym_addr;
                        es->next = export_list;
                        export_list = es;
                        num_exports++;
                    }
                }
            } else if (strcmp(sn, "init") == 0 || strcmp(sn, "exit") == 0) {
                /* Entry point not in any loaded section: never jump to it. */
                log_printf(LOG_LEVEL_ERR,
                    "module_load: entry symbol '%s' not in a loaded section\n", sn);
                bad_entry_symbol = 1;
            }
        }
    }

    if (strtab_data) kfree(strtab_data);
    if (symtab_data) kfree(symtab_data);
    kfree(shstrtab);
    kfree(shdrs);
    kfree(image);
    image = NULL;

    if (relocate_errors > 0 || bad_entry_symbol) {
        log_printf(LOG_LEVEL_ERR, "module_load: %d relocation errors, entry-ok=%d\n",
                   relocate_errors, bad_entry_symbol ? 0 : 1);
        module_free_symbol_list(export_list);
        kfree(alloc_base);
        return -1;
    }

    /* --- Allocate module descriptor --- */
    struct kernel_module *mod = (struct kernel_module *)kmalloc(sizeof(*mod));
    if (!mod) {
        module_free_symbol_list(export_list);
        kfree(alloc_base);
        return -1;
    }
    memset(mod, 0, sizeof(*mod));

    /* Extract module name from path (last component, strip extension) */
    {
        const char *name_start = path;
        for (const char *p = path; *p; p++) {
            if (*p == '/') name_start = p + 1;
        }
        size_t ni = 0;
        for (const char *p = name_start; *p && *p != '.' && ni < 63; p++, ni++)
            mod->name[ni] = *p;
        mod->name[ni] = '\0';
    }

    mod->base  = mod_base;
    mod->alloc_base = alloc_base;   /* FIXED (v4.6.0): RPT-§4.10 */
    mod->size  = total_size;
    mod->state = MODULE_LOADING;
    mod->deps  = NULL;
    mod->num_deps = 0;
    mod->syms  = export_list;      /* FIXED (v4.5.1): P1-MOD-DEPS/META */
    mod->num_syms = num_exports;
    mod->version  = meta_ver;
    if (meta_author)  strncpy(mod->author, meta_author, sizeof(mod->author) - 1);
    if (meta_desc)    strncpy(mod->description, meta_desc, sizeof(mod->description) - 1);
    if (meta_license) strncpy(mod->license, meta_license, sizeof(mod->license) - 1);

    /* FIXED (v4.11.0): P1-24 — publish the descriptor under module_lock and
     * refuse a duplicate name.  Two concurrent loads of the same file used to
     * insert two descriptors (and a later unload could free the wrong one);
     * now the loser of the race fails cleanly. */
    mod->init = module_init_fn;
    mod->exit = module_exit_fn;
    mod->next = NULL;
    {
        int duplicate = 0;
        spin_lock(&module_lock);
        for (struct kernel_module *m = module_head; m; m = m->next) {
            if (strcmp(m->name, mod->name) == 0) { duplicate = 1; break; }
        }
        if (!duplicate) {
            mod->next = module_head;
            module_head = mod;
        }
        spin_unlock(&module_lock);
        if (duplicate) {
            log_printf(LOG_LEVEL_ERR,
                       "module_load: '%s' is already loaded (duplicate refused)\n",
                       mod->name);
            module_free_symbol_list(mod->syms);
            for (int i = 0; i < num_deps; i++) kfree(dep_names[i]);
            kfree(dep_names);
            kfree(mod);
            kfree(alloc_base);
            kfree(meta_author); kfree(meta_desc); kfree(meta_license);
            return -1;
        }
    }

    /* FIXED (v4.5.1): P1-MOD-DEPS/META — resolve declared dependencies.
     * Already-loaded dependencies are linked directly; missing ones are
     * auto-loaded from the VFS (by name, then name.ko).  A dependency
     * that cannot be satisfied fails the whole load. */
    if (num_deps > 0) {
        mod->dep_names = dep_names;
        mod->num_deps  = num_deps;
        mod->deps = (struct kernel_module **)kmalloc(
            (size_t)num_deps * sizeof(struct kernel_module *));
        if (!mod->deps) {
            log_printf(LOG_LEVEL_ERR, "module_load: OOM resolving deps of %s\n",
                       mod->name);
            module_list_remove(mod);
            module_free_symbol_list(mod->syms);
            kfree(mod);
            kfree(alloc_base);
            for (int i = 0; i < num_deps; i++) kfree(dep_names[i]);
            kfree(dep_names);
            kfree(meta_author); kfree(meta_desc); kfree(meta_license);
            return -1;
        }
        for (int i = 0; i < num_deps; i++) {
            mod->deps[i] = module_find(dep_names[i]);
            if (!mod->deps[i]) {
                char try_path[96];
                size_t nlen = strlen(dep_names[i]);
                if (nlen < sizeof(try_path) - 4) {
                    memcpy(try_path, dep_names[i], nlen + 1);
                    if (module_load_internal(dep_names[i], depth + 1) != 0) {
                        /* append ".ko" (kernel has no strcat) */
                        size_t tl = strlen(try_path);
                        memcpy(try_path + tl, ".ko", 4);
                        module_load_internal(try_path, depth + 1);
                    }
                }
                mod->deps[i] = module_find(dep_names[i]);
            }
            if (!mod->deps[i]) {
                log_printf(LOG_LEVEL_ERR,
                    "module_load: %s depends on %s which is not available\n",
                    mod->name, dep_names[i]);
                module_list_remove(mod);
                kfree(mod->deps);
                module_free_symbol_list(mod->syms);
                kfree(mod);
                kfree(alloc_base);
                for (int j = 0; j < num_deps; j++) kfree(dep_names[j]);
                kfree(dep_names);
                kfree(meta_author); kfree(meta_desc); kfree(meta_license);
                return -1;
            }
        }
        if (module_dep_check(mod) != 0) {
            log_printf(LOG_LEVEL_ERR, "module_load: dependency check failed for %s\n",
                       mod->name);
            module_list_remove(mod);
            kfree(mod->deps);
            module_free_symbol_list(mod->syms);
            kfree(mod);
            kfree(alloc_base);
            for (int j = 0; j < num_deps; j++) kfree(dep_names[j]);
            kfree(dep_names);
            kfree(meta_author); kfree(meta_desc); kfree(meta_license);
            return -1;
        }
    }

    /* FIXED (v4.5.1): P1-MOD-DEPS/META — wire the version check that was
     * previously dead code. */
    if (module_version_check(mod) != 0) {
        log_printf(LOG_LEVEL_ERR, "module_load: %s incompatible kernel version\n",
                   mod->name);
        module_list_remove(mod);
        if (mod->deps) kfree(mod->deps);
        module_free_symbol_list(mod->syms);
        kfree(mod);
        kfree(alloc_base);
        /* FIXED (v4.11.0): P1-24 — this path leaked the dependency names
         * (they are owned by mod once deps were resolved; the descriptor is
         * gone now, so release them here like the other failure paths do). */
        for (int j = 0; j < num_deps; j++) {
            if (dep_names && dep_names[j]) kfree(dep_names[j]);
        }
        kfree(dep_names);
        kfree(meta_author); kfree(meta_desc); kfree(meta_license);
        return -1;
    }

    kfree(meta_author);
    kfree(meta_desc);
    kfree(meta_license);

    /*
     * FIXED (v4.9.1): module text must be executable.
     * FIXED (v4.11.0): P1-23b — and module DATA must stay non-executable.
     *
     * The kernel image is mapped W^X (data pages carry PTE_NX) and module
     * sections are kmalloc'd from that same identity-mapped heap, so calling
     * into the module faulted on instruction fetch:
     *
     *   [PF] CR2=0x29f40c0 IP=0x29f40c0 ERR=0x11 (I/D)
     *   PTE=0x80000000029f4063            (bit 63 = NX)
     *
     * The original fix re-mapped the WHOLE module page run RW+X.  Because the
     * run came from the generic heap, unrelated kernel heap objects sharing
     * those pages became writable+executable too, and module .data became
     * executable.  Sections are now page-aligned inside a dedicated page run,
     * so apply per-section permissions: text RO+X, data/bss RW+NX, rodata
     * RO+NX.  Relocations were already applied while the pages were writable
     * (fresh allocation), so sealing here is safe.
     */
    {
        int perm_ok = 1;
        for (int i = 0; i < nsecs; i++) {
            if (module_set_section_perms(&secs[i]) != 0) { perm_ok = 0; break; }
        }
        if (!perm_ok) {
            log_printf(LOG_LEVEL_ERR,
                       "module_load: cannot apply W^X page permissions for %s\n",
                       mod->name);
            /* Put every page back in the identity-map default state and tear
             * the descriptor down exactly like the other late failures. */
            module_restore_identity_pages(alloc_base, alloc_size);
            module_list_remove(mod);
            if (mod->syms) module_free_symbol_list(mod->syms);
            if (mod->deps) kfree(mod->deps);
            if (mod->dep_names) {
                for (int i = 0; i < mod->num_deps; i++) {
                    if (mod->dep_names[i]) kfree(mod->dep_names[i]);
                }
                kfree(mod->dep_names);
            }
            kfree(mod);
            kfree(alloc_base);
            return -1;
        }
    }

    /* Call the init function */
    if (mod->init) {
        mod->init();
    }

    mod->state = MODULE_LIVE;

    log_printf(LOG_LEVEL_INFO, "module_load: %s loaded, size %zu\n",
               mod->name, mod->size);
    return 0;
}

/* ================================================================
 * module_unload: Unload a kernel module
 * ================================================================ */
int module_unload(const char *name) {
    if (!name) return -1;

    struct kernel_module *mod = NULL;
    const char *used_by = NULL;
    int busy_refs = 0;
    int not_live = 0;

    /*
     * FIXED (v4.11.0): P1-24 — the whole find/validate/mark sequence runs
     * under module_lock.  The lock is NOT held across exit(), symbol/deps
     * freeing or the page-permission teardown below: those are long or run
     * module code.  Marking the descriptor MODULE_UNLOADING inside the lock
     * is what makes the unlocked teardown safe — lookups ignore non-LIVE
     * modules and a second unload/load is refused.
     */
    spin_lock(&module_lock);
    for (struct kernel_module *m = module_head; m; m = m->next) {
        if (strcmp(m->name, name) == 0) { mod = m; break; }
    }
    if (mod && mod->state != MODULE_LIVE) {
        not_live = 1;
    } else if (mod) {
        /* Check if any other module depends on this one */
        for (struct kernel_module *m = module_head; m; m = m->next) {
            /* FIXED (v4.13.0): AUDIT-P2-36 — a module still in MODULE_LOADING
             * may already hold raw dependency pointers to @mod; skipping it
             * let the dependency be unloaded/freed under the loader.  Only a
             * module already leaving (UNLOADING) is ignored. */
            if (m == mod || m->state == MODULE_UNLOADING) continue;
            for (int i = 0; i < m->num_deps; i++) {
                if (m->deps && m->deps[i] == mod) { used_by = m->name; break; }
            }
            if (used_by) break;
        }
        if (!used_by) {
            /* FIXED (v4.3.1): MOD-001 — refcount check before unload. */
            if (mod->refcount > 0) busy_refs = mod->refcount;
            else mod->state = MODULE_UNLOADING;
        }
    }
    spin_unlock(&module_lock);

    if (!mod) {
        log_printf(LOG_LEVEL_WARN, "module_unload: %s not found\n", name);
        return -1;
    }
    if (not_live) {
        log_printf(LOG_LEVEL_WARN, "module_unload: %s not live\n", name);
        return -1;
    }
    if (used_by) {
        log_printf(LOG_LEVEL_WARN, "module_unload: %s is used by %s\n",
                   name, used_by);
        return -1;
    }
    if (busy_refs > 0) {
        log_printf(LOG_LEVEL_WARN, "module: %s refcount=%d, cannot unload\n",
                   name, busy_refs);
        return -EBUSY;  /* FIXED (v4.3.3): MOD-004 */
    }

    /* Call exit function (module code, no lock held) */
    if (mod->exit) {
        mod->exit();
    }

    /* Free module-local symbol table.
     * FIXED (v4.6.0): RPT-§9.4 — exports are a LINKED LIST, one node per
     * symbol (names embedded after each node).  The old kfree(mod->syms)
     * released only the first node: every other export leaked AND the next
     * module_lookup_symbol() walked freed memory (UAF). */
    if (mod->syms) {
        module_free_symbol_list(mod->syms);
        mod->syms = NULL;
        mod->num_syms = 0;
    }

    /* Free dependency array */
    if (mod->deps) {
        kfree(mod->deps);
        mod->deps = NULL;
    }

    /* Free dependency names */
    if (mod->dep_names) {
        for (int i = 0; i < mod->num_deps; i++) {
            if (mod->dep_names[i]) kfree(mod->dep_names[i]);
        }
        kfree(mod->dep_names);
        mod->dep_names = NULL;
    }

    /*
     * Clean up dependencies: for each module that depends on this module,
     * remove this module from its dependency list.
     * FIXED (v4.11.0): P1-24 — deps/dep_names are read by the load path
     * under module_lock, so the mutation must hold it too.
     * FIXED (v4.11.0): P2-39 — when the removed dependency was the only one,
     * num_deps drops to 0 and the old `dep_names[num_deps - 1]` wrote 8 bytes
     * in front of the array.  Guard the post-shift NULL store.
     */
    spin_lock(&module_lock);
    for (struct kernel_module *m = module_head; m; m = m->next) {
        if (m == mod || m->state != MODULE_LIVE) continue;
        for (int i = 0; i < m->num_deps; i++) {
            if (!m->deps || m->deps[i] != mod) continue;
            /* Shift remaining deps */
            for (int j = i; j < m->num_deps - 1; j++) {
                m->deps[j] = m->deps[j + 1];
            }
            m->num_deps--;
            /* Free the dep name if it exists.
             * FIXED (v4.15.1): P3-2 — m->num_deps was already decremented,
             * so the OLD last index is the NEW count (num_deps).  The shift
             * loop must copy up to that last valid index (j < num_deps, NOT
             * num_deps-1) and only then NULL the vacated slot at
             * dep_names[num_deps].  The old code shifted one element short
             * and wrote NULL over dep_names[num_deps-1] — the last valid
             * name — so names were progressively lost after every unload. */
            if (m->dep_names && m->dep_names[i]) {
                kfree(m->dep_names[i]);
                for (int j = i; j < m->num_deps; j++) {
                    m->dep_names[j] = m->dep_names[j + 1];
                }
                m->dep_names[m->num_deps] = NULL;
            }
            break;
        }
    }
    spin_unlock(&module_lock);

    /* Free module memory.
     * FIXED (v4.6.0): RPT-§4.10 — `base` may be an aligned pointer past
     * the actual allocation; kfree() must receive alloc_base.
     * FIXED (v4.11.0): P1-23b — restore the identity-map default (RW+NX)
     * for the whole module page run before freeing: alloc_pages() memsets a
     * reallocated block through the identity map, which would fault on a
     * page still mapped read-only/executable by the module W^X pass. */
    {
        void *free_base = mod->alloc_base ? mod->alloc_base : mod->base;
        if (free_base) {
            module_restore_identity_pages(free_base, mod->size + PAGE_SIZE);
            kfree(free_base);
        }
    }

    /* FIXED (v4.11.0): P1-24 — unlink under module_lock (a concurrent load
     * may have inserted ahead of us; the old prev-pointer walk could not
     * know that). */
    module_list_remove(mod);

    kfree(mod);

    log_printf(LOG_LEVEL_INFO, "module_unload: %s unloaded\n", name);
    return 0;
}

/* ================================================================
 * module_init: Register core kernel symbols
 * ================================================================ */
void module_init(void) {
    /* FIXED (v4.2.5): BUG-MODULE-KEY — Initialize the module signing
     * key pair using the CSPRNG before registering symbols. */
    module_sign_init();

    module_register_symbol("kmalloc",        (void *)kmalloc);
    module_register_symbol("kfree",          (void *)kfree);
    module_register_symbol("alloc_page",     (void *)alloc_page);
    module_register_symbol("free_page",      (void *)free_page);
    module_register_symbol("alloc_pages",    (void *)alloc_pages);
    module_register_symbol("free_pages",     (void *)free_pages);
    module_register_symbol("log_printf",     (void *)log_printf);
    module_register_symbol("console_write",  (void *)console_write);
    module_register_symbol("console_putc",   (void *)console_putc);
    module_register_symbol("vfs_open",       (void *)vfs_open);
    module_register_symbol("vfs_read",       (void *)vfs_read);
    module_register_symbol("vfs_write",      (void *)vfs_write);
    module_register_symbol("vfs_close",      (void *)vfs_close);
    module_register_symbol("vfs_lookup",     (void *)vfs_lookup);
    module_register_symbol("memset",         (void *)memset);
    module_register_symbol("memcpy",         (void *)memcpy);
    module_register_symbol("strcmp",         (void *)strcmp);
    module_register_symbol("strlen",         (void *)strlen);
    module_register_symbol("printk",         (void *)printk);
    module_register_symbol("ramfs_add_file", (void *)ramfs_add_file);

    {
        int sym_count = 0;
        /* FIXED (v4.11.0): P1-24 — traverse under the module lock. */
        spin_lock(&module_lock);
        for (struct module_symbol *s = kernel_syms; s; s = s->next) sym_count++;
        spin_unlock(&module_lock);
        log_printf(LOG_LEVEL_INFO, "module: subsystem initialized, %d kernel symbols exported\n", sym_count);
    }
}

/* ================================================================
 * module_version_check: Check module version vs kernel version
 *
 * For .km modules, the module's version is embedded in the .modinfo
 * section. For .ko modules, version defaults to 0.0.0 and is always
 * considered compatible.
 *
 * A module is compatible if its major version matches the kernel's
 * major version. Minor/patch mismatches are warnings but not errors.
 * ================================================================ */
int module_version_check(struct kernel_module *mod) {
    if (!mod) return -1;

    /* Version 0.0.0 means unversioned (.ko format) — always compatible */
    if (mod->version.major == 0 && mod->version.minor == 0 &&
        mod->version.patch == 0) {
        return 0;
    }

    /* Major version must match */
    if (mod->version.major != AURORAOS_MAJOR) {
        log_printf(LOG_LEVEL_WARN,
            "module_version_check: %s version %d.%d.%d incompatible with kernel %d.%d.%d\n",
            mod->name,
            mod->version.major, mod->version.minor, mod->version.patch,
            AURORAOS_MAJOR, AURORAOS_MINOR, AURORAOS_PATCH);
        return -1;
    }

    /* Minor version warning */
    if (mod->version.minor > AURORAOS_MINOR) {
        log_printf(LOG_LEVEL_WARN,
            "module_version_check: %s minor version %d > kernel minor %d\n",
            mod->name, mod->version.minor, AURORAOS_MINOR);
    }

    return 0;
}

/* ================================================================
 * module_dep_check: Check module dependencies
 *
 * Verifies that all modules listed in dep_names are loaded and in
 * LIVE state. If any dependency is missing, returns -1.
 * ================================================================ */
int module_dep_check(struct kernel_module *mod) {
    if (!mod) return -1;

    /* FIXED (v4.11.0): P1-24 — a dependency may be unloaded concurrently;
     * read the state under the module lock. */
    int failed = 0;
    const char *dep_name = NULL;
    spin_lock(&module_lock);
    for (int i = 0; i < mod->num_deps; i++) {
        if (!mod->deps || !mod->deps[i] || mod->deps[i]->state != MODULE_LIVE) {
            dep_name = (mod->dep_names && mod->dep_names[i])
                       ? mod->dep_names[i] : "unknown";
            failed = 1;
            break;
        }
    }
    spin_unlock(&module_lock);

    if (failed) {
        log_printf(LOG_LEVEL_WARN,
            "module_dep_check: %s depends on %s (not loaded)\n",
            mod->name, dep_name);
        return -1;
    }

    return 0;
}

/* ================================================================
 * module_export_info: Export all loaded module metadata
 *
 * Returns a linked list of struct module_info, one per loaded module.
 * Caller must free with module_info_free().
 * FIXED (v4.11.0): P1-24 — a consistent snapshot is taken under module_lock
 * (the old traversal raced with unload and could copy a freed descriptor).
 * ================================================================ */
struct module_info *module_export_info(void) {
    struct module_info *head = NULL;
    struct module_info *tail = NULL;

    /* Small per-entry allocations under the lock: the entries are handed to
     * the caller as individually kfree()able nodes (module_info_free), so an
     * array snapshot is not an option.  This is /proc-scale work only. */
    spin_lock(&module_lock);
    for (struct kernel_module *m = module_head; m; m = m->next) {
        struct module_info *info = (struct module_info *)kmalloc(sizeof(*info));
        if (!info) continue;
        memset(info, 0, sizeof(*info));

        /* Copy name */
        for (int i = 0; i < 63 && m->name[i]; i++)
            info->name[i] = m->name[i];
        info->name[63] = '\0';

        /* Copy version */
        info->ver.major = m->version.major;
        info->ver.minor = m->version.minor;
        info->ver.patch = m->version.patch;

        /* Copy metadata */
        for (int i = 0; i < 63 && m->author[i]; i++)
            info->author[i] = m->author[i];
        info->author[63] = '\0';

        for (int i = 0; i < 127 && m->description[i]; i++)
            info->description[i] = m->description[i];
        info->description[127] = '\0';

        for (int i = 0; i < 31 && m->license[i]; i++)
            info->license[i] = m->license[i];
        info->license[31] = '\0';

        /* Copy state info */
        info->state    = m->state;
        info->refcount = m->refcount;
        info->num_deps = m->num_deps;
        info->base     = m->base;
        info->size     = m->size;
        info->next     = NULL;

        /* Append to list */
        if (!head) {
            head = tail = info;
        } else {
            tail->next = info;
            tail = info;
        }
    }
    spin_unlock(&module_lock);

    return head;
}

/* ================================================================
 * module_info_free: Free the module info list
 * ================================================================ */
void module_info_free(struct module_info *list) {
    while (list) {
        struct module_info *next = list->next;
        kfree(list);
        list = next;
    }
}