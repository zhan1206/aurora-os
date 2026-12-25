#include "elf.h"
#include "vfs.h"
#include "include/log.h"
#include "include/userspace.h"
#include "mem.h"
#include "pagetable.h"
#include "smp.h"        /* FIXED (v4.11.0): P0-5 — int smp_tlb_shootdown_all() */
#include "user.h"
#include "aslr.h"
#include "sched.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* FIXED (v4.5.0): P0-21 — Forward declaration of elf_load_pie.  exec_elf_interp()
 * (below) calls it before the definition that used to sit at line 1232, so the
 * call was an implicit declaration (int return) — "returning int from void *"
 * is a hard -Wint-conversion error on modern compilers. */
void *elf_load_pie(const char *path, char *const argv[], char *const envp[],
                   uint64_t *pml4_out, uint64_t *stack_out);

/* PIE default base address (used if ASLR is unavailable) */
#define PIE_DEFAULT_BASE    0x555555554000ULL
#define USER_STACK_PAGES    16
#define USER_STACK_SIZE     (USER_STACK_PAGES * PAGE_SIZE)

/* TECH-DEBT (v4.5.0): Userspace dynamic linking (ld-so).
 * userspace/ld-so/ is a complete user-mode dynamic linker, but the
 * kernel still executes static ELFs directly: exec_elf_interp() loads a
 * PT_INTERP interpreter ELF itself and returns its entry point, and the
 * handoff to /lib/ld-linux.so with AT_BASE/AT_PHDR auxv entries is not
 * connected.  Action items: 1) build userspace/ld-so into the embedded/
 * initramfs filesystem; 2) in exec_elf_replace() detect PT_INTERP and
 * exec the interpreter with the main binary described via auxv; 3) the
 * kernel-side PIE relocation work (-fPIE/.rela.dyn handling) must land
 * first so ld-so can resolve symbols against the main image. */

/* FIXED (v4.7.0): free a detached VMA list (exec failure rollback). */
static void elf_free_vma_list(struct vm_area *v) {
    while (v) {
        struct vm_area *n = v->next;
        if (v->vm_file) vfs_close(v->vm_file);
        kfree(v);
        v = n;
    }
}

/* LDSO (v4.2.6) */
/* Interpreter (ld.so) fixed load address */
#define INTERP_BASE         0x7F000000ULL
#define INTERP_MAX_SIZE     0x00800000ULL  /* 8 MB max for interpreter */
#define INTERP_PATH_MAX     256

/* Default interpreter paths */
#define INTERP_DEFAULT_1    "/lib/ld.so"
#define INTERP_DEFAULT_2    "/lib/ld-linux-x86-64.so.2"

/* Internal structure for .dynamic parsing results */
struct elf_dyn_info {
    uint64_t rela_addr;
    uint64_t rela_size;
    uint64_t rela_ent;
    uint64_t symtab;
    uint64_t strtab;
    int      has_rela;
    /* FIXED (v4.5.1): P0-LDSO-JMPREL — the interpreter's OWN PLT
     * relocations (.rela.plt) are announced via DT_JMPREL/DT_PLTRELSZ,
     * NOT DT_RELA.  Before this field existed, ld.so's JUMP_SLOT for
     * ld_start was silently left at its link-time value (0x1010) and
     * the first PLT call faulted into a supervisor identity page. */
    uint64_t jmprel_addr;
    uint64_t jmprel_size;
    int      has_jmprel;
};

/*
 * elf_resolve_va: Walk a 4-level page table to translate a virtual
 * address to its physical address. Returns 0 if not mapped.
 */
static uint64_t elf_resolve_va(uint64_t pml4_phys, uint64_t va) {
    uint64_t *pml4 = phys_to_virt(pml4_phys);
    uint64_t idx = (va >> 39) & 0x1FF;
    if (!(pml4[idx] & PTE_PRESENT)) return 0;

    uint64_t *pdpt = phys_to_virt(pml4[idx] & PTE_ADDR_MASK);
    idx = (va >> 30) & 0x1FF;
    if (!(pdpt[idx] & PTE_PRESENT)) return 0;

    uint64_t *pd = phys_to_virt(pdpt[idx] & PTE_ADDR_MASK);
    idx = (va >> 21) & 0x1FF;
    if (!(pd[idx] & PTE_PRESENT)) return 0;

    /*
     * FIXED (v4.1.9): Handle 2MB huge pages in elf_resolve_va.
     * When the PDE has PS=1, the physical address is directly in the
     * PDE with a 2MB-aligned base, and the offset within the 2MB region
     * is (va & 0x1FFFFF).  (H-28: elfloader huge page handling)
     */
    if (pd[idx] & PTE_PS) {
        /* 2MB huge page: PDE contains the physical address */
        return (pd[idx] & PTE_ADDR_MASK) | (va & 0x1FFFFFULL);
    }

    uint64_t *pt = phys_to_virt(pd[idx] & PTE_ADDR_MASK);
    idx = (va >> 12) & 0x1FF;
    if (!(pt[idx] & PTE_PRESENT)) return 0;

    return (pt[idx] & PTE_ADDR_MASK) | (va & 0xFFF);
}

/*
 * FIXED (v4.6.0): RPT-§10.8 — a relocation may only write into a WRITABLE
 * user page.  elf_poke64/elf_poke32 used to write through any PRESENT
 * mapping, so a malformed .rela.dyn could modify read-only text/rodata.
 */
static int elf_page_writable(uint64_t pml4_phys, uint64_t va) {
    uint64_t *pml4 = phys_to_virt(pml4_phys);
    uint64_t idx = (va >> 39) & 0x1FF;
    if (!(pml4[idx] & PTE_PRESENT) || !(pml4[idx] & PTE_RW)) return 0;

    uint64_t *pdpt = phys_to_virt(pml4[idx] & PTE_ADDR_MASK);
    idx = (va >> 30) & 0x1FF;
    if (!(pdpt[idx] & PTE_PRESENT) || !(pdpt[idx] & PTE_RW)) return 0;

    uint64_t *pd = phys_to_virt(pdpt[idx] & PTE_ADDR_MASK);
    idx = (va >> 21) & 0x1FF;
    if (!(pd[idx] & PTE_PRESENT) || !(pd[idx] & PTE_RW)) return 0;
    if (pd[idx] & PTE_PS) return 1;

    uint64_t *pt = phys_to_virt(pd[idx] & PTE_ADDR_MASK);
    idx = (va >> 12) & 0x1FF;
    return (pt[idx] & PTE_PRESENT) && (pt[idx] & PTE_RW);
}

/*
 * elf_poke64: Write a 64-bit value to a virtual address in a given
 * page table. Returns 0 on success, -1 if the address is not mapped.
 */
static int elf_poke64(uint64_t pml4_phys, uint64_t va, uint64_t val) {
    uint64_t phys = elf_resolve_va(pml4_phys, va);
    if (!phys) return -1;
    if (!elf_page_writable(pml4_phys, va)) return -1;
    *(uint64_t *)(uintptr_t)phys = val;
    return 0;
}

/*
 * elf_poke32: Write a 32-bit value to a virtual address in a given
 * page table. Returns 0 on success, -1 if the address is not mapped.
 */
static int elf_poke32(uint64_t pml4_phys, uint64_t va, uint32_t val) {
    uint64_t phys = elf_resolve_va(pml4_phys, va);
    if (!phys) return -1;
    if (!elf_page_writable(pml4_phys, va)) return -1;
    *(uint32_t *)(uintptr_t)phys = val;
    return 0;
}

/* LDSO (v4.2.6) */
/*
 * elf_read_interp: Read the PT_INTERP segment from an ELF file.
 * Finds the PT_INTERP program header, reads the interpreter path
 * string from the file, and copies it to the output buffer.
 *
 * @f:       open file handle (must be positioned at file offset 0)
 * @phdrs:   array of program headers
 * @phnum:   number of program headers
 * @interp:  output buffer for the interpreter path
 * @maxlen:  size of the output buffer
 * Returns:  0 on success, -1 if no PT_INTERP found or read error.
 */
static int elf_read_interp(struct file *f, Elf64_Phdr *phdrs, int phnum,
                            char *interp, int maxlen) {
    for (int i = 0; i < phnum; ++i) {
        if (phdrs[i].p_type != PT_INTERP) continue;

        /* Validate the interpreter path segment */
        uint64_t filesz = phdrs[i].p_filesz;
        /* FIXED (v4.3.0): NEW-2 OFF-BY-ONE */
        if (filesz == 0 || filesz >= (uint64_t)maxlen) {
            log_printf(LOG_LEVEL_WARN,
                       "elf_read_interp: bad PT_INTERP size %lu\n",
                       (unsigned long)filesz);
            return -1;
        }

        f->offset = phdrs[i].p_offset;
        ssize_t r = vfs_read(f, interp, (size_t)filesz);
        if (r != (ssize_t)filesz) {
            log_printf(LOG_LEVEL_ERR, "elf_read_interp: read failed\n");
            return -1;
        }
        interp[filesz] = '\0';
        log_printf(LOG_LEVEL_INFO, "elf_read_interp: interpreter path = %s\n",
                   interp);
        return 0;
    }
    return -1; /* no PT_INTERP */
}

/*
 * elf_load_dynamic: Parse the .dynamic section of an ELF to find
 * the RELA table, symbol table, and string table.
 *
 * @f:       open file handle
 * @phdrs:   array of program headers
 * @phnum:   number of program headers
 * @base:    load base address (0 for ET_EXEC, ASLR base for ET_DYN)
 * @dyn:     output — filled with parsed .dynamic info
 * Returns:  0 on success, -1 on failure.
 */
static int elf_load_dynamic(struct file *f, Elf64_Phdr *phdrs, int phnum,
                             uint64_t base, struct elf_dyn_info *dyn) {
    (void)base;
    memset(dyn, 0, sizeof(*dyn));

    /* Find the PT_DYNAMIC segment */
    Elf64_Phdr *dyn_phdr = NULL;
    for (int i = 0; i < phnum; ++i) {
        if (phdrs[i].p_type == PT_DYNAMIC) {
            dyn_phdr = &phdrs[i];
            break;
        }
    }
    if (!dyn_phdr) {
        log_printf(LOG_LEVEL_WARN, "elf_load_dynamic: no PT_DYNAMIC segment\n");
        return -1;
    }

    /* Read the .dynamic section from the file */
    uint64_t dyn_size = dyn_phdr->p_filesz;
    if (dyn_size == 0 || dyn_size > 65536) {
        log_printf(LOG_LEVEL_ERR, "elf_load_dynamic: bad .dynamic size %lu\n",
                   (unsigned long)dyn_size);
        return -1;
    }

    size_t num_entries = (size_t)(dyn_size / sizeof(Elf64_Dyn));
    Elf64_Dyn *dyn_entries = (Elf64_Dyn *)kmalloc((size_t)dyn_size);
    if (!dyn_entries) {
        log_printf(LOG_LEVEL_ERR, "elf_load_dynamic: kmalloc failed\n");
        return -1;
    }

    f->offset = dyn_phdr->p_offset;
    ssize_t r = vfs_read(f, dyn_entries, (size_t)dyn_size);
    if (r != (ssize_t)dyn_size) {
        log_printf(LOG_LEVEL_ERR, "elf_load_dynamic: read .dynamic failed\n");
        kfree(dyn_entries);
        return -1;
    }

    /* Parse the dynamic entries */
    for (size_t i = 0; i < num_entries; ++i) {
        int64_t tag = dyn_entries[i].d_tag;
        uint64_t val = dyn_entries[i].d_val;
        switch (tag) {
        case DT_NULL:
            goto done;
        case DT_RELA:
            dyn->rela_addr = val;
            dyn->has_rela = 1;
            break;
        case DT_RELASZ:
            dyn->rela_size = val;
            break;
        case DT_RELAENT:
            dyn->rela_ent = val;
            break;
        case DT_JMPREL:
            /* P0-LDSO-JMPREL: PLT relocation table */
            dyn->jmprel_addr = val;
            dyn->has_jmprel = 1;
            break;
        case DT_PLTRELSZ:
            dyn->jmprel_size = val;
            break;
        case DT_SYMTAB:
            dyn->symtab = val;
            break;
        case DT_STRTAB:
            dyn->strtab = val;
            break;
        default:
            break;
        }
    }

done:
    kfree(dyn_entries);
    log_printf(LOG_LEVEL_INFO,
               "elf_load_dynamic: RELA at vaddr=%p size=%lu JMPREL=%p/%lu symtab=%p strtab=%p\n",
               (void *)(uintptr_t)(base + dyn->rela_addr),
               (unsigned long)dyn->rela_size,
               (void *)(uintptr_t)(base + dyn->jmprel_addr),
               (unsigned long)dyn->jmprel_size,
               (void *)(uintptr_t)(base + dyn->symtab),
               (void *)(uintptr_t)(base + dyn->strtab));
    return 0;
}

/*
 * elf_apply_jmprel: Apply an interpreter's OWN .rela.plt (DT_JMPREL)
 * self-relocations.  Only R_X86_64_JUMP_SLOT entries occur there and
 * their symbols are always defined inside the interpreter itself, so
 * sym_val = base + st_value resolves without any cross-library lookup
 * (the MAIN binary's JUMP_SLOT entries are resolved by ld.so instead —
 * their targets live in shared libraries the kernel has not loaded).
 *
 * The .rela.plt section of a shared object is typically NOT covered by
 * any PT_LOAD segment (it is discarded at runtime), so the file offset
 * is resolved through the section header table when no load segment
 * contains the JMPREL virtual address.
 */
static int elf_apply_jmprel(uint64_t pml4, uint64_t base,
                            struct elf_dyn_info *dyn,
                            Elf64_Phdr *phdrs, int phnum,
                            struct file *f) {
    if (!dyn->has_jmprel || dyn->jmprel_size == 0) return 0;
    if (dyn->jmprel_size % sizeof(Elf64_Rela) != 0) {
        log_printf(LOG_LEVEL_ERR, "elf_apply_jmprel: bad size %lu\n",
                   (unsigned long)dyn->jmprel_size);
        return -1;
    }
    size_t num = (size_t)(dyn->jmprel_size / sizeof(Elf64_Rela));

    /* 1. File offset of the JMPREL table: PT_LOAD scan, else section scan */
    uint64_t file_off = 0;
    int found = 0;
    for (int i = 0; i < phnum; ++i) {
        if (phdrs[i].p_type != PT_LOAD) continue;
        if (dyn->jmprel_addr >= phdrs[i].p_vaddr &&
            dyn->jmprel_addr < phdrs[i].p_vaddr + phdrs[i].p_memsz) {
            file_off = dyn->jmprel_addr - phdrs[i].p_vaddr + phdrs[i].p_offset;
            found = 1;
            break;
        }
    }
    if (!found) {
        Elf64_Ehdr ehdr;
        f->offset = 0;
        if (vfs_read(f, &ehdr, sizeof(ehdr)) != (ssize_t)sizeof(ehdr) ||
            ehdr.e_shoff == 0 || ehdr.e_shnum == 0 ||
            ehdr.e_shnum > 1024 ||
            ehdr.e_shentsize < sizeof(Elf64_Shdr)) {
            log_printf(LOG_LEVEL_ERR, "elf_apply_jmprel: bad section table\n");
            return -1;
        }
        size_t shdr_bytes = (size_t)ehdr.e_shnum * sizeof(Elf64_Shdr);
        Elf64_Shdr *shdrs = (Elf64_Shdr *)kmalloc(shdr_bytes);
        if (!shdrs) return -1;
        f->offset = ehdr.e_shoff;
        ssize_t r = vfs_read(f, shdrs, shdr_bytes);
        if (r != (ssize_t)shdr_bytes) {
            kfree(shdrs);
            log_printf(LOG_LEVEL_ERR, "elf_apply_jmprel: read shdrs failed\n");
            return -1;
        }
        for (int i = 0; i < (int)ehdr.e_shnum; ++i) {
            if (shdrs[i].sh_addr == dyn->jmprel_addr &&
                shdrs[i].sh_type != SHT_NOBITS) {
                file_off = shdrs[i].sh_offset;
                found = 1;
                break;
            }
        }
        kfree(shdrs);
        if (!found) {
            log_printf(LOG_LEVEL_ERR,
                       "elf_apply_jmprel: JMPREL %p not in segments/sections\n",
                       (void *)(uintptr_t)dyn->jmprel_addr);
            return -1;
        }
    }

    /* 2. Read the JMPREL table */
    Elf64_Rela *rela = (Elf64_Rela *)kmalloc((size_t)dyn->jmprel_size);
    if (!rela) return -1;
    f->offset = file_off;
    if (vfs_read(f, rela, (size_t)dyn->jmprel_size) !=
        (ssize_t)dyn->jmprel_size) {
        kfree(rela);
        log_printf(LOG_LEVEL_ERR, "elf_apply_jmprel: read JMPREL failed\n");
        return -1;
    }

    /* 3. Symbol table (self symbols): reuse the symtab/strtab bounds */
    Elf64_Sym *symtab = NULL;
    size_t sym_count = 0;
    if (dyn->symtab != 0 && dyn->strtab > dyn->symtab) {
        uint64_t sym_size = dyn->strtab - dyn->symtab;
        sym_count = sym_size / sizeof(Elf64_Sym);
        if (sym_count > 16384) sym_count = 16384;
        uint64_t sym_file_off = 0;
        int sym_found = 0;
        for (int i = 0; i < phnum; ++i) {
            if (phdrs[i].p_type != PT_LOAD) continue;
            if (dyn->symtab >= phdrs[i].p_vaddr &&
                dyn->symtab < phdrs[i].p_vaddr + phdrs[i].p_memsz) {
                sym_file_off = dyn->symtab - phdrs[i].p_vaddr +
                               phdrs[i].p_offset;
                sym_found = 1;
                break;
            }
        }
        if (sym_found && sym_count > 0) {
            symtab = (Elf64_Sym *)kmalloc(sym_count * sizeof(Elf64_Sym));
            if (symtab) {
                f->offset = sym_file_off;
                if (vfs_read(f, symtab, sym_count * sizeof(Elf64_Sym)) <= 0) {
                    kfree(symtab);
                    symtab = NULL;
                    sym_count = 0;
                }
            }
        }
    }

    /* 4. Apply */
    int errors = 0;
    for (size_t i = 0; i < num; ++i) {
        uint64_t r_offset = rela[i].r_offset;
        uint32_t r_type   = ELF64_R_TYPE(rela[i].r_info);
        uint32_t r_sym    = ELF64_R_SYM(rela[i].r_info);
        uint64_t target_va = base + r_offset;
        if (r_type != R_X86_64_JUMP_SLOT) {
            log_printf(LOG_LEVEL_WARN,
                       "elf_apply_jmprel: unexpected reloc type %u\n", r_type);
            continue;
        }
        uint64_t sym_val = 0;
        if (symtab && r_sym < sym_count) {
            sym_val = base + symtab[r_sym].st_value;
        }
        if (elf_poke64(pml4, target_va, sym_val) != 0) {
            log_printf(LOG_LEVEL_WARN,
                       "elf_apply_jmprel: poke failed at %p\n",
                       (void *)(uintptr_t)target_va);
            ++errors;
        }
    }

    if (symtab) kfree(symtab);
    kfree(rela);
    log_printf(LOG_LEVEL_INFO, "elf_apply_jmprel: %zu JUMP_SLOT applied\n",
               num - (size_t)errors);
    /* FIXED (v4.13.0): P3 #42 — a failed patch used to be counted and then
     * reported as success (return 0). */
    return errors ? -1 : 0;
}

/*
 * elf_apply_relocations: Apply ELF RELA relocations for a PIE executable.
 *
 * Handles: R_X86_64_RELATIVE, R_X86_64_GLOB_DAT, R_X86_64_JUMP_SLOT,
 *          R_X86_64_64, R_X86_64_PC32.
 * R_X86_64_IRELATIVE is deliberately NOT applied by the kernel (RPT-§4.14);
 * see the case below and @ifunc_userspace.
 *
 * @ifunc_userspace: non-zero when a user-space dynamic loader will process
 * this object's ifunc relocations (PT_INTERP present / this is ld.so).
 */
static int elf_apply_relocations(uint64_t pml4, uint64_t base,
                                  struct elf_dyn_info *dyn,
                                  Elf64_Phdr *phdrs, int phnum,
                                  struct file *f, int ifunc_userspace) {
    if (!dyn->has_rela || dyn->rela_size == 0) {
        log_printf(LOG_LEVEL_INFO, "elf_apply_relocations: no RELA, skipping\n");
        return 0;
    }
    if (dyn->rela_ent < sizeof(Elf64_Rela)) {
        log_printf(LOG_LEVEL_ERR, "elf_apply_relocations: bad RELA entry size %lu\n",
                   (unsigned long)dyn->rela_ent);
        return -1;
    }

    /* Find the file offset of the RELA table */
    uint64_t rela_file_off = 0;
    int found_seg = 0;
    for (int i = 0; i < phnum; ++i) {
        if (phdrs[i].p_type != PT_LOAD) continue;
        uint64_t seg_start = phdrs[i].p_vaddr;
        uint64_t seg_end   = seg_start + phdrs[i].p_memsz;
        if (dyn->rela_addr >= seg_start && dyn->rela_addr < seg_end) {
            rela_file_off = dyn->rela_addr - seg_start + phdrs[i].p_offset;
            found_seg = 1;
            break;
        }
    }
    if (!found_seg) {
        log_printf(LOG_LEVEL_ERR, "elf_apply_relocations: RELA not in any segment\n");
        return -1;
    }

    /* Read the entire RELA table from the file */
    size_t num_rela = (size_t)(dyn->rela_size / sizeof(Elf64_Rela));
    Elf64_Rela *rela = (Elf64_Rela *)kmalloc((size_t)dyn->rela_size);
    if (!rela) {
        log_printf(LOG_LEVEL_ERR, "elf_apply_relocations: kmalloc failed\n");
        return -1;
    }

    f->offset = rela_file_off;
    ssize_t r = vfs_read(f, rela, (size_t)dyn->rela_size);
    if (r != (ssize_t)dyn->rela_size) {
        log_printf(LOG_LEVEL_ERR, "elf_apply_relocations: read RELA failed\n");
        kfree(rela);
        return -1;
    }

    /* Read the symbol table from the file for symbol-based relocations.
     * Estimate the number of entries: the symbol table usually ends at
     * the string table. Use a reasonable upper bound. */
    Elf64_Sym *symtab = NULL;
    size_t sym_count = 0;
    if (dyn->symtab != 0 && dyn->strtab > dyn->symtab) {
        uint64_t sym_size = dyn->strtab - dyn->symtab;
        sym_count = (size_t)(sym_size / sizeof(Elf64_Sym));
        if (sym_count > 16384) sym_count = 16384; /* safety cap */

        /* Find the file offset of the symbol table */
        uint64_t sym_file_off = 0;
        int sym_found = 0;
        for (int i = 0; i < phnum; ++i) {
            if (phdrs[i].p_type != PT_LOAD) continue;
            if (dyn->symtab >= phdrs[i].p_vaddr &&
                dyn->symtab < phdrs[i].p_vaddr + phdrs[i].p_memsz) {
                sym_file_off = dyn->symtab - phdrs[i].p_vaddr + phdrs[i].p_offset;
                sym_found = 1;
                break;
            }
        }
        if (sym_found && sym_count > 0) {
            symtab = (Elf64_Sym *)kmalloc(sym_count * sizeof(Elf64_Sym));
            if (symtab) {
                f->offset = sym_file_off;
                r = vfs_read(f, symtab, sym_count * sizeof(Elf64_Sym));
                if (r <= 0) {
                    kfree(symtab);
                    symtab = NULL;
                    sym_count = 0;
                }
            }
        }
    }

    /* Process each relocation */
    int errors = 0;
    for (size_t i = 0; i < num_rela; ++i) {
        uint64_t r_offset = rela[i].r_offset;
        uint64_t r_info   = rela[i].r_info;
        int64_t  r_addend = rela[i].r_addend;
        uint32_t r_type   = ELF64_R_TYPE(r_info);
        uint32_t r_sym    = ELF64_R_SYM(r_info);

        uint64_t target_va = base + r_offset;
        uint64_t sym_val   = 0;

        /* Resolve symbol value if needed.  FIXED (v4.6.0): RPT-§10.8 — only
         * symbols DEFINED in this object are resolved by the kernel; imported
         * (SHN_UNDEF) symbols belong to the user-space dynamic loader.  The
         * old code wrote 0 for them, corrupting the GOT slot. */
        int sym_defined = 0;
        if (r_type == R_X86_64_GLOB_DAT || r_type == R_X86_64_JUMP_SLOT ||
            r_type == R_X86_64_64) {
            if (symtab && r_sym < sym_count &&
                symtab[r_sym].st_shndx != 0 /* SHN_UNDEF */) {
                sym_val = base + symtab[r_sym].st_value;
                sym_defined = 1;
            }
            if (!sym_defined) {
                if (ifunc_userspace) {
                    /* Leave for ld.so. */
                    continue;
                }
                log_printf(LOG_LEVEL_ERR,
                           "elf_apply_relocations: unresolved symbol %u in static object\n",
                           r_sym);
                ++errors;
                continue;
            }
        }

        switch (r_type) {
        case R_X86_64_RELATIVE:
            /* *loc = base + addend */
            if (elf_poke64(pml4, target_va, base + (uint64_t)r_addend) != 0) {
                log_printf(LOG_LEVEL_WARN,
                           "elf_apply_relocations: R_RELATIVE poke failed at %p\n",
                           (void *)(uintptr_t)target_va);
                ++errors;
            }
            break;

        case R_X86_64_64:
            /* *loc = sym_val + addend */
            if (elf_poke64(pml4, target_va, sym_val + (uint64_t)r_addend) != 0) {
                log_printf(LOG_LEVEL_WARN,
                           "elf_apply_relocations: R_64 poke failed at %p\n",
                           (void *)(uintptr_t)target_va);
                ++errors;
            }
            break;

        case R_X86_64_PC32: {
            /* *(uint32_t*)loc = sym_val + addend - loc */
            uint64_t result = sym_val + (uint64_t)r_addend - target_va;
            if (elf_poke32(pml4, target_va, (uint32_t)result) != 0) {
                log_printf(LOG_LEVEL_WARN,
                           "elf_apply_relocations: R_PC32 poke failed at %p\n",
                           (void *)(uintptr_t)target_va);
                ++errors;
            }
            break;
        }

        case R_X86_64_GLOB_DAT:
            /* *loc = sym_val + addend */
            if (elf_poke64(pml4, target_va, sym_val + (uint64_t)r_addend) != 0) {
                log_printf(LOG_LEVEL_WARN,
                           "elf_apply_relocations: R_GLOB_DAT poke failed at %p\n",
                           (void *)(uintptr_t)target_va);
                ++errors;
            }
            break;

        case R_X86_64_JUMP_SLOT:
            /* *loc = sym_val (PLT slots ignore addend) */
            if (elf_poke64(pml4, target_va, sym_val) != 0) {
                log_printf(LOG_LEVEL_WARN,
                           "elf_apply_relocations: R_JUMP_SLOT poke failed at %p\n",
                           (void *)(uintptr_t)target_va);
                ++errors;
            }
            break;

        case R_X86_64_IRELATIVE: {
            /* FIXED (v4.6.0): RPT-§4.14 — the kernel MUST NOT execute code
             * supplied by the loaded file.  The old implementation resolved
             * the resolver address from the untrusted ELF and called it in
             * ring 0 with SMEP temporarily disabled — a one-relocation
             * privilege-escalation primitive.
             *
             * New semantics (user-space ifunc handoff):
             *   - @ifunc_userspace != 0 (the object is loaded together with a
             *     user-space dynamic loader, i.e. it has PT_INTERP or IS the
             *     interpreter): the slot is left untouched; ld.so performs
             *     the R_X86_64_IRELATIVE relocation itself, in user mode.
             *   - static program (no PT_INTERP): nobody can resolve an ifunc;
             *     fail the load with an error so exec() reports failure
             *     instead of running with an unresolved GOT slot. */
            if (!ifunc_userspace) {
                log_printf(LOG_LEVEL_ERR,
                           "elf: R_IRELATIVE in statically linked ELF at %p "
                           "(no user-space ld.so available); refusing exec\n",
                           (void *)(uintptr_t)target_va);
                ++errors;
            } else {
                log_printf(LOG_LEVEL_INFO,
                           "elf: R_IRELATIVE at %p deferred to user-space ld.so\n",
                           (void *)(uintptr_t)target_va);
            }
            break;
        }

        case R_X86_64_32:
        case R_X86_64_32S:
            /* These are uncommon for x86_64 PIE; skip with a warning */
            log_printf(LOG_LEVEL_WARN,
                       "elf_apply_relocations: unsupported reloc type %u at %p\n",
                       r_type, (void *)(uintptr_t)target_va);
            break;

        default:
            /* Unknown relocation type — non-fatal for now */
            break;
        }
    }

    if (symtab) kfree(symtab);
    kfree(rela);

    if (errors > 0) {
        /* FIXED (v4.6.0): RPT-§4.14 — a failed/refused relocation must abort
         * the load (a static IRELATIVE leaves an unresolved GOT slot). */
        log_printf(LOG_LEVEL_ERR, "elf_apply_relocations: %d errors\n", errors);
        return -1;
    } else {
        log_printf(LOG_LEVEL_INFO, "elf_apply_relocations: %zu relocations applied\n",
                   num_rela);
    }
    return 0;
}

/*
 * FIXED (v4.6.0): RPT-§10.8 — copy @len bytes of user stack memory starting
 * at virtual address @va, translating each physical page separately.  The
 * old stack-string loop resolved only the first physical page and then
 * memcpy'd the whole string into physical memory contiguously: any string
 * crossing a 4 KiB boundary (roughly one per 4 KiB of argv/envp) wrote the
 * tail into whatever unrelated physical frame followed the first page.
 * Returns 0 on success, -1 if a page is not mapped.
 */
static int elf_write_user(uint64_t pml4, uint64_t va, const void *src,
                          size_t len) {
    const uint8_t *s = (const uint8_t *)src;
    while (len > 0) {
        uint64_t page_va = va & ~0xFFFULL;
        uint64_t inner = va & 0xFFFULL;
        size_t chunk = (size_t)(4096 - inner);
        if (chunk > len) chunk = len;
        uint64_t phys = elf_resolve_va(pml4, page_va);  /* page base */
        if (!phys) return -1;
        memcpy((void *)(uintptr_t)(phys + inner), s, chunk);
        va += chunk;
        s += chunk;
        len -= chunk;
    }
    return 0;
}

/*
 * elf_setup_user_stack: Create a user-mode stack with argc, argv, envp,
 * and auxiliary vector. Allocates and maps physical pages, then writes
 * the initial stack layout.
 *
 * Returns the initial RSP value (user virtual address), or 0 on failure.
 */
static uint64_t elf_setup_user_stack(uint64_t pml4, int argc,
                                      char *const argv[],
                                      char *const envp[],
                                      uint64_t entry,
                                      uint64_t phdr_addr,
                                      uint16_t phnum,
                                      uint16_t phentsize,
                                      uint64_t interp_base,
                                      uint64_t main_base) {
    /* Count envp entries */
    int envc = 0;
    if (envp) {
        while (envp[envc]) ++envc;
    }

    /* Calculate total string data size */
    size_t strings_size = 0;
    for (int i = 0; i < argc; ++i) {
        if (argv[i]) strings_size += strlen(argv[i]) + 1;
    }
    for (int i = 0; i < envc; ++i) {
        if (envp[i]) strings_size += strlen(envp[i]) + 1;
    }

    /* Calculate metadata size:
     *   auxv:  6 base entries × 16 bytes = 96
     *           + 16 for AT_BASE (when an interpreter is present)
     *           + 16 for AT_AURORA_MAIN_BASE (when a PIE base is known)
     *   envp:  (envc + 1) × 8 bytes
     *   argv:  (argc + 1) × 8 bytes
     *   argc:  8 bytes
     */
    size_t metadata_size = 96 + (interp_base ? 16 : 0) + (main_base ? 16 : 0) +
                           (size_t)(envc + 1) * 8 +
                           (size_t)(argc + 1) * 8 + 8;
    size_t total_needed = strings_size + metadata_size + 16; /* +16 for alignment slack */

    if (total_needed > USER_STACK_SIZE) {
        log_printf(LOG_LEVEL_ERR,
                   "elf_setup_user_stack: data too large (%lu > %lu)\n",
                   (unsigned long)total_needed, (unsigned long)USER_STACK_SIZE);
        return 0;
    }

    /* Get a randomized stack top */
    uint64_t stack_top = aslr_randomize_stack();

    /* FIXED (v4.3.0): NEW-18 STACK-ALIGN — detect integer overflow
     * when stack_top is too small (e.g., ASLR returns a very low address). */
    if (stack_top < USER_STACK_SIZE) {
        log_printf(LOG_LEVEL_ERR, "elf_setup_user_stack: stack_top too low (%p)\n",
                   (void *)stack_top);
        return 0;
    }

    /* Allocate and map stack pages */
    uint64_t stack_bottom = stack_top - USER_STACK_SIZE;
    uint64_t va;
    void *stack_pages[USER_STACK_PAGES];
    int num_stack_pages = 0;
    for (va = stack_bottom; va < stack_top; va += PAGE_SIZE) {
        void *phys = alloc_page();
        if (!phys) {
            log_printf(LOG_LEVEL_ERR, "elf_setup_user_stack: out of memory\n");
            goto free_stack;
        }
        stack_pages[num_stack_pages++] = phys;
        memset(phys, 0, PAGE_SIZE);
        if (map_page(pml4, va, (uint64_t)(uintptr_t)phys,
                     PTE_USER | PTE_RW | PTE_NX) != 0) {
            log_printf(LOG_LEVEL_ERR, "elf_setup_user_stack: map_page failed\n");
            goto free_stack;
        }
    }

    /*
     * FIXED (v4.7.0): register the user stack VMA.
     *
     * The stack pages are mapped here, but no VMA ever covered them for
     * exec'd programs (create_user_task_from_entry() only registers the
     * VMA for the two-page fallback stack it allocates itself).  The
     * missing VMA was invisible until fork(): fork write-protects every
     * writable user page for COW, and the first stack write afterwards
     * takes the "present + write" fault path, where vma_flags_at()
     * returns 0 and the fault is turned into SIGSEGV.  Registering the
     * region also makes stack growth and guard-page checks consistent
     * with the fallback path (VM_GROWSDOWN).
     */
    {
        extern int vma_register(struct task_struct *task, uint64_t start,
                                uint64_t end, uint64_t flags);
        if (current) {
            vma_register(current, stack_bottom, stack_top,
                         VM_READ | VM_WRITE | VM_GROWSDOWN);
        }
    }

    /*
     * Stack layout (high to low):
     *   [envp strings] [argv strings]
     *   [alignment padding to 16 bytes]
     *   [Elf64_auxv_t AT_NULL]
     *   [Elf64_auxv_t entries ...]
     *   [NULL envp terminator]
     *   [envp pointers ...]
     *   [NULL argv terminator]
     *   [argv pointers ...]
     *   [argc (8 bytes)]
     *   <- RSP
     */

    /* Write position: start at stack_top - 1 and go down */
    uint64_t write_pos = stack_top;

    /* Helper: write bytes to the stack at a given offset from stack_top.
     * offset is how far below stack_top to write. */
    /* We'll write sequentially from high to low using phys_to_virt. */

    /* --- Step 1: Copy envp and argv strings to the top of the stack --- */
    /* We'll collect string pointers as we go */
    uint64_t *str_ptrs = (uint64_t *)kmalloc(
        (size_t)(argc + envc + 1) * sizeof(uint64_t));
    if (!str_ptrs) {
        log_printf(LOG_LEVEL_ERR, "elf_setup_user_stack: kmalloc failed\n");
        goto free_stack;
    }

    int str_idx = 0;
    /* Copy envp strings first (they end up at higher addresses) */
    for (int i = 0; i < envc; ++i) {
        if (!envp[i]) continue;
        size_t len = strlen(envp[i]) + 1;
        write_pos -= len;
        if (write_pos < stack_bottom) goto free_stack_and_data;
        if (elf_write_user(pml4, write_pos, envp[i], len) != 0)
            goto free_stack_and_data;
        str_ptrs[str_idx++] = write_pos;
    }
    int envp_start_idx = 0;       /* first envp string in str_ptrs */
    int argv_start_idx = str_idx; /* first argv string in str_ptrs */

    /* Copy argv strings */
    for (int i = 0; i < argc; ++i) {
        if (!argv[i]) continue;
        size_t len = strlen(argv[i]) + 1;
        write_pos -= len;
        if (write_pos < stack_bottom) goto free_stack_and_data;
        if (elf_write_user(pml4, write_pos, argv[i], len) != 0)
            goto free_stack_and_data;
        str_ptrs[str_idx++] = write_pos;
    }

    /* --- Step 2: Align to 16 bytes --- */
    write_pos &= ~0xFULL;

    /* --- Step 3: Write auxv entries --- */
    write_pos -= 16;
    if (elf_poke64(pml4, write_pos, AT_NULL) != 0 ||
        elf_poke64(pml4, write_pos + 8, 0) != 0) {
        goto free_stack_and_data;
    }

    write_pos -= 16;
    if (elf_poke64(pml4, write_pos, AT_PAGESZ) != 0 ||
        elf_poke64(pml4, write_pos + 8, PAGE_SIZE) != 0) {
        goto free_stack_and_data;
    }

    write_pos -= 16;
    if (elf_poke64(pml4, write_pos, AT_ENTRY) != 0 ||
        elf_poke64(pml4, write_pos + 8, entry) != 0) {
        goto free_stack_and_data;
    }

    write_pos -= 16;
    if (elf_poke64(pml4, write_pos, AT_PHNUM) != 0 ||
        elf_poke64(pml4, write_pos + 8, phnum) != 0) {
        goto free_stack_and_data;
    }

    write_pos -= 16;
    if (elf_poke64(pml4, write_pos, AT_PHENT) != 0 ||
        elf_poke64(pml4, write_pos + 8, phentsize) != 0) {
        goto free_stack_and_data;
    }

    write_pos -= 16;
    if (elf_poke64(pml4, write_pos, AT_PHDR) != 0 ||
        elf_poke64(pml4, write_pos + 8, phdr_addr) != 0) {
        goto free_stack_and_data;
    }

    /* LDSO (v4.2.6): AT_BASE — interpreter base address */
    if (interp_base != 0) {
        write_pos -= 16;
        if (elf_poke64(pml4, write_pos, AT_BASE) != 0 ||
            elf_poke64(pml4, write_pos + 8, interp_base) != 0) {
            goto free_stack_and_data;
        }
    }

    /* FIXED (v4.5.1): P0-6-LDSO-PIE — AT_AURORA_MAIN_BASE: the load
     * base of the MAIN binary, so ld.so can relocate a PIE main whose
     * dynamic section addresses are base-relative. */
    if (main_base != 0) {
        write_pos -= 16;
        if (elf_poke64(pml4, write_pos, AT_AURORA_MAIN_BASE) != 0 ||
            elf_poke64(pml4, write_pos + 8, main_base) != 0) {
            goto free_stack_and_data;
        }
    }

    /* --- Step 4: Write envp pointer array (NULL-terminated) --- */
    write_pos -= 8;
    if (elf_poke64(pml4, write_pos, 0) != 0) { goto free_stack_and_data; }
    for (int i = envc - 1; i >= 0; --i) {
        write_pos -= 8;
        if (elf_poke64(pml4, write_pos, str_ptrs[envp_start_idx + i]) != 0) {
            goto free_stack_and_data;
        }
    }

    /* --- Step 5: Write argv pointer array (NULL-terminated) --- */
    write_pos -= 8;
    if (elf_poke64(pml4, write_pos, 0) != 0) { goto free_stack_and_data; }
    for (int i = argc - 1; i >= 0; --i) {
        write_pos -= 8;
        if (elf_poke64(pml4, write_pos, str_ptrs[argv_start_idx + i]) != 0) {
            goto free_stack_and_data;
        }
    }

    /* --- Step 6: Write argc ---
     * FIXED (v4.5.1): P0-STACK-ALIGN — NO padding slot may be inserted
     * anywhere between argc and the auxv: ld.so's _start walks the
     * chain as contiguous 8-byte slots (argc, argv, envp, auxv), so a
     * padding word anywhere in that chain shifts every subsequent slot
     * by 8 and the auxv parses as garbage ("no AT_ENTRY").  The chain
     * stays contiguous; RSP ends at argc.  (The historical "16-byte
     * alignment" padding sat BELOW argc — pointing RSP at the pad and
     * shifting argc to [RSP+8] — the same class of bug.)  Userspace is
     * built -mno-sse, so entry alignment is not required. */
    write_pos -= 8;
    if (elf_poke64(pml4, write_pos, (uint64_t)argc) != 0) {
        goto free_stack_and_data;
    }

    kfree(str_ptrs);

    log_printf(LOG_LEVEL_INFO,
               "elf_setup_user_stack: argc=%d envc=%d rsp=%p stack_top=%p\n",
               argc, envc, (void *)(uintptr_t)write_pos,
               (void *)(uintptr_t)stack_top);
    return write_pos;

free_stack_and_data:
    kfree(str_ptrs);
free_stack:
    /* Unmap and free all stack pages allocated so far */
    for (uint64_t v = stack_bottom, idx = 0; idx < (uint64_t)num_stack_pages; v += PAGE_SIZE, idx++) {
        unmap_page(pml4, v);
        free_page(stack_pages[idx]);
    }
    return 0;
}

/*
 * elf_load_core: Core ELF loading logic shared by elf_load and elf_load_pie.
 *
 * Loads an ELF (ET_EXEC or ET_DYN) into a new page table, applies
 * relocations for PIE (ET_DYN), and optionally sets up a user stack.
 *
 * @path:       path to the ELF file in VFS
 * @pml4_out:   output — physical address of the new PML4 table
 * @stack_out:  output — user stack pointer (RSP), or NULL if no stack setup
 * @argv:       argv array for stack setup (NULL for no argv)
 * @envp:       envp array for stack setup (NULL for no envp)
 * Returns:     user virtual entry point, or NULL on failure.
 */
static void *elf_load_core_inner(const char *path, uint64_t *pml4_out,
                            uint64_t *stack_out,
                            char *const argv[], char *const envp[],
                            uint64_t interp_base) {
    struct file *f = vfs_open(path, 0);
    if (!f) { log_printf(LOG_LEVEL_ERR, "elf_load: open failed %s\n", path); return NULL; }

    Elf64_Ehdr ehdr;
    f->offset = 0;
    ssize_t r = vfs_read(f, &ehdr, sizeof(ehdr));
    if (r != (ssize_t)sizeof(ehdr)) { vfs_close(f); log_printf(LOG_LEVEL_ERR, "elf_load: read ehdr failed\n"); return NULL; }
    if (ehdr.e_ident[0] != 0x7f || ehdr.e_ident[1] != 'E' || ehdr.e_ident[2] != 'L' || ehdr.e_ident[3] != 'F') {
        vfs_close(f); log_printf(LOG_LEVEL_ERR, "elf_load: bad magic\n"); return NULL;
    }
    if (ehdr.e_machine != 0x3E) { vfs_close(f); log_printf(LOG_LEVEL_ERR, "elf_load: not x86-64\n"); return NULL; }

    /* Validate program header table bounds */
    if (ehdr.e_phnum > 128) { vfs_close(f); log_printf(LOG_LEVEL_ERR, "elf_load: too many program headers %u\n", ehdr.e_phnum); return NULL; }
    if (ehdr.e_phentsize < sizeof(Elf64_Phdr)) { vfs_close(f); log_printf(LOG_LEVEL_ERR, "elf_load: bad phentsize %u\n", ehdr.e_phentsize); return NULL; }

    /* Determine ELF type and base address */
    int is_pie = (ehdr.e_type == ET_DYN);
    uint64_t base = 0;
    if (is_pie) {
        base = aslr_randomize_mmap();
        if (base == 0) base = PIE_DEFAULT_BASE;
        log_printf(LOG_LEVEL_INFO, "elf_load: PIE base=%p\n", (void *)(uintptr_t)base);
    } else if (ehdr.e_type != ET_EXEC) {
        vfs_close(f);
        log_printf(LOG_LEVEL_ERR, "elf_load: unsupported ELF type %u\n", ehdr.e_type);
        return NULL;
    }

    /* Read all program headers into an array */
    int phnum = (int)ehdr.e_phnum;
    Elf64_Phdr *phdrs = (Elf64_Phdr *)kmalloc((size_t)phnum * sizeof(Elf64_Phdr));
    if (!phdrs) { vfs_close(f); log_printf(LOG_LEVEL_ERR, "elf_load: kmalloc phdrs failed\n"); return NULL; }
    f->offset = ehdr.e_phoff;
    r = vfs_read(f, phdrs, (size_t)phnum * sizeof(Elf64_Phdr));
    if (r != (ssize_t)(phnum * sizeof(Elf64_Phdr))) {
        kfree(phdrs); vfs_close(f);
        log_printf(LOG_LEVEL_ERR, "elf_load: read phdrs failed\n");
        return NULL;
    }

    /* first pass: find loadable segment bounds */
    uint64_t min_vaddr = UINT64_MAX;
    uint64_t max_vaddr = 0;
    for (int i = 0; i < phnum; ++i) {
        if (phdrs[i].p_type != PT_LOAD) continue;
        uint64_t seg_start = base + phdrs[i].p_vaddr;
        uint64_t seg_end   = seg_start + phdrs[i].p_memsz;
        if (seg_start < min_vaddr) min_vaddr = seg_start;
        if (seg_end > max_vaddr) max_vaddr = seg_end;
    }
    if (min_vaddr == UINT64_MAX) {
        kfree(phdrs); vfs_close(f);
        log_printf(LOG_LEVEL_ERR, "elf_load: no loadable segments\n");
        return NULL;
    }

    /*
     * FIXED (v4.15.0): P3-5 — reject overlapping PT_LOAD segments.  The
     * second pass maps each segment page by page; a later segment that
     * overlaps an earlier one silently overwrote its mappings and leaked
     * the earlier page (no memory-safety issue, but an invalid image was
     * accepted and executed half-garbled).  Compare page-rounded ranges
     * pairwise; the bounds themselves are validated per segment below.
     */
    for (int i = 0; i < phnum; ++i) {
        if (phdrs[i].p_type != PT_LOAD || phdrs[i].p_memsz == 0) continue;
        uint64_t ai_s = base + phdrs[i].p_vaddr;
        if (ai_s < base || ai_s + phdrs[i].p_memsz < ai_s) continue; /* rejected below */
        uint64_t a_s = ai_s & ~0xFFFULL;
        uint64_t a_e = (ai_s + phdrs[i].p_memsz + 0xFFFULL) & ~0xFFFULL;
        for (int j = i + 1; j < phnum; ++j) {
            if (phdrs[j].p_type != PT_LOAD || phdrs[j].p_memsz == 0) continue;
            uint64_t bj_s = base + phdrs[j].p_vaddr;
            if (bj_s < base || bj_s + phdrs[j].p_memsz < bj_s) continue;
            uint64_t b_s = bj_s & ~0xFFFULL;
            uint64_t b_e = (bj_s + phdrs[j].p_memsz + 0xFFFULL) & ~0xFFFULL;
            if (a_s < b_e && b_s < a_e) {
                kfree(phdrs); vfs_close(f);
                log_printf(LOG_LEVEL_ERR,
                           "elf_load: PT_LOAD segments %d and %d overlap\n", i, j);
                return NULL;
            }
        }
    }

    /* create a new PML4 for this program (kernel-only, fresh user space) */
    uint64_t new_pml4 = clone_kernel_pml4();
    if (!new_pml4 || new_pml4 == get_kernel_cr3()) {
        kfree(phdrs); vfs_close(f);
        log_printf(LOG_LEVEL_ERR, "elf_load: failed to clone kernel pml4\n");
        return NULL;
    }

    /* second pass: load segments page-by-page and map into new_pml4 */
    for (int i = 0; i < phnum; ++i) {
        if (phdrs[i].p_type != PT_LOAD) continue;

        uint64_t seg_vstart = base + phdrs[i].p_vaddr;
        uint64_t seg_filesz = phdrs[i].p_filesz;
        uint64_t seg_memsz  = phdrs[i].p_memsz;
        uint64_t file_offset = phdrs[i].p_offset;

        /* FIXED (v4.6.0): RPT-§10.8 — a program header is untrusted input:
         * p_filesz must not exceed p_memsz (the old code sized the mapped
         * range from p_memsz but read p_filesz bytes into it), and the file
         * range must not wrap. */
        if (seg_filesz > seg_memsz || file_offset + seg_filesz < file_offset) {
            kfree(phdrs); vfs_close(f);
            free_pagetable(new_pml4);
            log_printf(LOG_LEVEL_ERR,
                       "elf_load: segment %d has filesz=%llu > memsz=%llu\n",
                       i, (unsigned long long)seg_filesz,
                       (unsigned long long)seg_memsz);
            return NULL;
        }

        /* Security: Validate segment bounds are within user address space */
        if (seg_vstart > USER_ADDR_MAX || seg_vstart + seg_memsz < seg_vstart ||
            seg_vstart + seg_memsz > USER_ADDR_MAX) {
            kfree(phdrs); vfs_close(f);
            free_pagetable(new_pml4);
            log_printf(LOG_LEVEL_ERR, "elf_load: segment %d vaddr=%p out of bounds\n",
                       i, (void *)(uintptr_t)seg_vstart);
            return NULL;
        }

        /*
         * FIXED (v4.11.0): P1-23a — W^X enforcement for user PT_LOAD
         * segments.  p_flags are attacker/supplier-controlled ELF input, and
         * the old code happily mapped a PF_W|PF_X segment RW+X: a user
         * process could then run self-modifying code, defeating the whole
         * W^X split the page tables otherwise provide.  A loadable segment
         * may be writable or executable, never both (EINVAL/ENOEXEC is
         * reported to exec by the NULL return).  All programs built in this
         * tree use the standard four-segment R--/R-X/R--/RW- layout.
         */
        if ((phdrs[i].p_flags & PF_W) && (phdrs[i].p_flags & PF_X)) {
            log_printf(LOG_LEVEL_ERR,
                       "elf_load: segment %d is W+X (p_flags=0x%x) — refusing "
                       "to load a writable+executable mapping\n",
                       i, (unsigned)phdrs[i].p_flags);
            kfree(phdrs); vfs_close(f);
            free_pagetable(new_pml4);
            return NULL;
        }

        uint64_t page_base   = seg_vstart & ~0xFFFULL;
        uint64_t page_offset = seg_vstart & 0xFFFULL;
        uint64_t to_alloc = (page_offset + seg_memsz + 4095) & ~0xFFFULL;
        uint64_t pages = to_alloc / 4096;

        /* permissions: user pages with NX for non-executable segments */
        uint64_t flags = PTE_USER;
        if (phdrs[i].p_flags & PF_W) flags |= PTE_RW;
        if (!(phdrs[i].p_flags & PF_X)) flags |= PTE_NX;

        /*
         * FIXED (v4.1.9): Use 2MB huge pages for large, aligned segments.
         * When a LOAD segment is 2MB-aligned and large enough, map it
         * with PDE PS=1 (2MB pages) instead of 512 × 4KB pages.  This
         * reduces TLB pressure and saves page table memory.
         * Fall back to 4KB pages if contiguous 2MB allocation fails.
         * (H-28: elfloader huge page handling)
         */
        #define HUGE_PAGE_2MB    0x200000ULL
        #define HUGE_PAGE_ORDER  9  /* 2^9 = 512 pages = 2MB */

        for (uint64_t p = 0; p < pages; ) {
            uint64_t va = page_base + p * 4096;
            uint64_t remaining_pages = pages - p;

            /*
             * Try 2MB huge page if:
             *   - At least 512 pages (2MB) remaining
             *   - Virtual address is 2MB-aligned
             *   - No page_offset (segment starts at page boundary)
             */
            if (remaining_pages >= 512 &&
                (va & (HUGE_PAGE_2MB - 1)) == 0 &&
                page_offset == 0) {

                void *huge_phys = alloc_pages(HUGE_PAGE_ORDER);
                if (huge_phys) {
                    memset(huge_phys, 0, HUGE_PAGE_2MB);
                    if (map_huge_page_2mb(new_pml4, va,
                                          (uint64_t)(uintptr_t)huge_phys,
                                          flags) == 0) {
                        p += 512;
                        continue;
                    }
                    /* Mapping failed: free and fall through to 4KB */
                    free_pages(huge_phys, HUGE_PAGE_ORDER);
                }
                /* Contiguous allocation failed: fall through to 4KB */
            }

            /* 4KB page fallback */
            void *phys = alloc_page();
            if (!phys) {
                kfree(phdrs); vfs_close(f);
                free_pagetable(new_pml4);
                log_printf(LOG_LEVEL_ERR, "elf_load: out of phys pages\n");
                return NULL;
            }
            memset(phys, 0, 4096);
            if (map_page(new_pml4, va, (uint64_t)(uintptr_t)phys, flags) != 0) {
                kfree(phdrs); vfs_close(f);
                free_page(phys);
                free_pagetable(new_pml4);
                log_printf(LOG_LEVEL_ERR, "elf_load: map_page failed\n");
                return NULL;
            }
            ++p;
        }

        /* now read file contents into the mapped physical pages */
        uint64_t remaining = seg_filesz;
        uint64_t read_off = 0;
        while (remaining > 0) {
            uint64_t va = seg_vstart + read_off;
            uint64_t page_vbase = va & ~0xFFFULL;
            uint64_t page_inner = va & 0xFFFULL;
            uint64_t toread = 4096 - page_inner;
            if (toread > remaining) toread = remaining;

            /* Walk page table to find physical page (with PRESENT checks) */
            uint64_t *pml4 = phys_to_virt(new_pml4);
            uint64_t pml4_idx = (page_vbase >> 39) & 0x1FF;
            if (!(pml4[pml4_idx] & PTE_PRESENT)) break;
            uint64_t pdpt_phys = pml4[pml4_idx] & PTE_ADDR_MASK;
            uint64_t *pdpt = phys_to_virt(pdpt_phys);
            uint64_t pdpt_idx = (page_vbase >> 30) & 0x1FF;
            if (!(pdpt[pdpt_idx] & PTE_PRESENT)) break;
            uint64_t pd_phys = pdpt[pdpt_idx] & PTE_ADDR_MASK;
            uint64_t *pd = phys_to_virt(pd_phys);
            uint64_t pd_idx = (page_vbase >> 21) & 0x1FF;
            if (!(pd[pd_idx] & PTE_PRESENT)) break;

            uint64_t phys_page;
            /*
             * FIXED (v4.1.9): Handle 2MB huge pages in file read.
             * When the PDE has PS=1, the physical address is directly
             * in the PDE, and the offset within the 2MB region is
             * (page_vbase & 0x1FFFFF).  (H-28: elfloader huge page)
             */
            if (pd[pd_idx] & PTE_PS) {
                /* 2MB huge page: PDE contains the physical address */
                phys_page = (pd[pd_idx] & PTE_ADDR_MASK) +
                            (page_vbase & 0x1FFFFFULL);
            } else {
                /* 4KB page: walk to PT */
                uint64_t pt_phys = pd[pd_idx] & PTE_ADDR_MASK;
                uint64_t *pt = phys_to_virt(pt_phys);
                uint64_t pt_idx = (page_vbase >> 12) & 0x1FF;
                if (!(pt[pt_idx] & PTE_PRESENT)) break;
                phys_page = pt[pt_idx] & PTE_ADDR_MASK;
            }

            void *dst = (void*)(uintptr_t)(phys_page + page_inner);
            f->offset = file_offset + read_off;
            ssize_t got = vfs_read(f, dst, toread);
            if (got <= 0) break;
            read_off += (uint64_t)got;
            remaining -= (uint64_t)got;
        }

        /* FIXED (v4.6.0): RPT-§10.8 — a short read used to be accepted
         * silently, executing a half-initialised image. */
        if (remaining != 0) {
            kfree(phdrs); vfs_close(f);
            free_pagetable(new_pml4);
            log_printf(LOG_LEVEL_ERR,
                       "elf_load: short read in segment %d (%llu bytes missing)\n",
                       i, (unsigned long long)remaining);
            return NULL;
        }

        /* zero BSS beyond filesz up to memsz (already zeroed by memset on pages) */

        /* FIXED (v4.1.4): Register VMA for this PT_LOAD segment so the
         * page fault handler can validate lazy allocations.  The VMA
         * is temporarily registered on 'current' (the calling task) and
         * will be transferred to the new task in create_user_task_from_entry.
         * (BUG 3.1) */
        {
            uint64_t vma_flags = VM_READ;
            if (phdrs[i].p_flags & PF_W) vma_flags |= VM_WRITE;
            if (phdrs[i].p_flags & PF_X) vma_flags |= VM_EXEC;
            uint64_t vma_start = page_base;
            uint64_t vma_end   = page_base + pages * 4096;
            extern int vma_register(struct task_struct *task, uint64_t start, uint64_t end, uint64_t flags);
            vma_register(current, vma_start, vma_end, vma_flags);
        }
    }

    /* Apply relocations for PIE executables */
    if (is_pie) {
        /* FIXED (v4.6.0): RPT-§4.14 — whether a user-space dynamic loader
         * will handle this object's R_X86_64_IRELATIVE relocations. */
        int has_interp = 0;
        for (int i = 0; i < phnum; i++) {
            if (phdrs[i].p_type == PT_INTERP) { has_interp = 1; break; }
        }
        struct elf_dyn_info dyn;
        if (elf_load_dynamic(f, phdrs, phnum, base, &dyn) == 0) {
            if (elf_apply_relocations(new_pml4, base, &dyn, phdrs, phnum, f,
                                      has_interp) < 0) {
                kfree(phdrs); vfs_close(f);
                free_pagetable(new_pml4);
                log_printf(LOG_LEVEL_ERR,
                           "elf_load: relocation failure for %s\n", path);
                return NULL;
            }
        }
    }

    uint64_t entry = base + ehdr.e_entry;

    /* Security: Validate entry point is within mapped user space */
    if (entry < min_vaddr || entry >= max_vaddr) {
        kfree(phdrs); vfs_close(f);
        free_pagetable(new_pml4);
        log_printf(LOG_LEVEL_ERR, "elf_load: entry point %p outside mapped range [%p, %p)\n",
                   (void *)(uintptr_t)entry, (void *)min_vaddr, (void *)max_vaddr);
        return NULL;
    }

    /* Compute AT_PHDR value: virtual address of the program header table.
     * Find the PT_LOAD segment that contains the PHDR file offset. */
    uint64_t at_phdr = 0;
    {
        uint64_t phdr_start = ehdr.e_phoff;
        uint64_t phdr_end   = phdr_start + (uint64_t)phnum * ehdr.e_phentsize;
        for (int i = 0; i < phnum; ++i) {
            if (phdrs[i].p_type != PT_LOAD) continue;
            uint64_t seg_file_start = phdrs[i].p_offset;
            uint64_t seg_file_end   = seg_file_start + phdrs[i].p_filesz;
            if (phdr_start >= seg_file_start && phdr_end <= seg_file_end) {
                at_phdr = base + phdrs[i].p_vaddr +
                          (phdr_start - seg_file_start);
                break;
            }
        }
        /* FIXED (v4.6.0): RPT-§10.8 — do not hand ld.so an AT_PHDR pointing
         * at unmapped memory: a forged e_phoff used to fall back to
         * base + e_phoff without any mapping check. */
        if (at_phdr < min_vaddr || at_phdr >= max_vaddr) {
            kfree(phdrs); vfs_close(f);
            free_pagetable(new_pml4);
            log_printf(LOG_LEVEL_ERR,
                       "elf_load: program headers not backed by a mapped segment (at_phdr=%p)\n",
                       (void *)(uintptr_t)at_phdr);
            return NULL;
        }
    }

    /* Set up user stack */
    if (stack_out) {
        int argc = 0;
        if (argv) { while (argv[argc]) ++argc; }
        uint64_t rsp = elf_setup_user_stack(new_pml4, argc, argv, envp,
                                             entry, at_phdr,
                                             ehdr.e_phnum, ehdr.e_phentsize,
                                             interp_base, base);
        if (rsp == 0) {
            kfree(phdrs); vfs_close(f);
            free_pagetable(new_pml4);
            log_printf(LOG_LEVEL_ERR, "elf_load: stack setup failed\n");
            return NULL;
        }
        *stack_out = rsp;
    }

    kfree(phdrs);
    *pml4_out = new_pml4;
    vfs_close(f);
    log_printf(LOG_LEVEL_INFO, "elf_load: loaded %s entry=%p pml4=%p base=%p\n",
               path, (void *)(uintptr_t)entry, (void *)(uintptr_t)new_pml4,
               (void *)(uintptr_t)base);
    return (void *)(uintptr_t)entry;
}

/*
 * FIXED (v4.15.1): P2-4 — VMA ownership around the loader.
 *
 * elf_load_core_inner() registers one VMA per PT_LOAD segment on `current`
 * and the shell's static-ELF branch (sh_spawn) hands that list to the new
 * task through create_user_task_from_entry().  When loading failed part-way
 * (or the spawn afterwards failed) the already-registered VMAs stayed on the
 * shell task for good: repeated `exec <broken ELF>` leaked one VMA list per
 * attempt.  The wrapper detaches the caller's list before the load, frees the
 * partial list and restores the caller's list on failure, and on success
 * discards the caller's old list (the new image replaces it, exactly like
 * exec_elf_replace()).
 */
static void *elf_load_core(const char *path, uint64_t *pml4_out,
                           uint64_t *stack_out,
                           char *const argv[], char *const envp[],
                           uint64_t interp_base) {
    struct vm_area *saved = current ? current->vm_areas : NULL;
    if (current) current->vm_areas = NULL;

    void *ret = elf_load_core_inner(path, pml4_out, stack_out, argv, envp,
                                    interp_base);
    if (!current) return ret;
    if (!ret) {
        elf_free_vma_list(current->vm_areas);
        current->vm_areas = saved;
    } else {
        elf_free_vma_list(saved);
    }
    return ret;
}

/*
 * elf_load: Load an ELF executable into a new page table.
 * @path:      path to the ELF file in VFS
 * @pml4_out:  output — physical address of the new PML4 table
 * Returns:    user virtual entry point, or NULL on failure.
 *
 * Supports both ET_EXEC (fixed-address) and ET_DYN (PIE) executables.
 * Sets up a basic user stack with auxv (no argv/envp).
 *
 * On failure, all allocated resources (pages, page tables) are freed,
 * so the caller does not need to call free_pagetable().
 */
void *elf_load(const char *path, uint64_t *pml4_out) {
    uint64_t stack_unused;
    return elf_load_core(path, pml4_out, &stack_unused, NULL, NULL, 0);
}

/*
 * exec_elf_replace - Replace current process with a new ELF image.
 *
 * FIXED (v4.2.0): Completely rewritten to implement proper POSIX exec()
 * semantics.  Previously, exec_elf() created a new process via
 * create_user_task_from_entry(), which leaked the old process's
 * memory, page tables, and file descriptors.  The new implementation
 * replaces the current process's address space in-place.
 *
 * Steps:
 *   1. Clone the kernel page table (clone_kernel_pml4) as the base
 *   2. Load the ELF into the new address space
 *   3. Replace current->cr3 with the new PML4 (and reload CR3)
 *   4. Free the old page table
 *   5. Reset signal handlers (signal_reset_on_exec)
 *   6. Close CLOEXEC file descriptors
 *   7. Return the new entry point and stack pointer
 *
 * The caller (sys_execve) is responsible for:
 *   - Setting tf->rcx to the new entry point (for sysretq)
 *   - Storing the new RSP to %gs:208 (for sysretq RSP restore; FIXED v4.5.0 P0-2)
 *
 * Returns: new user entry point, or NULL on failure.
 * On success: *new_rsp_out is set to the new stack pointer.
 *             *new_pml4_out is set to the new PML4 physical address.
 *
 * (Top 10 #1 / BUG-PROC-H1)
 */
/* LDSO (v4.2.6) */
/*
 * exec_elf_interp: Load a dynamically linked ELF with an interpreter.
 *
 * When the main binary has a PT_INTERP segment, the kernel loads the
 * interpreter (ld.so) at a fixed address, then loads the main binary's
 * segments. The interpreter handles loading shared libraries, symbol
 * resolution, and relocations before jumping to the main binary's entry.
 *
 * Steps:
 *   1. Read the interpreter path from the main binary's PT_INTERP
 *   2. Try to open the interpreter file; if not found, fall back to
 *      static linking (load the binary directly)
 *   3. Load the interpreter ELF at INTERP_BASE (0x7F000000)
 *   4. Load the main binary's segments into the same address space
 *   5. Set up the user stack with AT_BASE pointing to the interpreter
 *   6. Return the interpreter's entry point
 *
 * Returns: interpreter entry point on success, NULL on failure.
 * On success: *new_rsp_out and *new_pml4_out are set.
 */
/* FIXED (v4.4.4): P0-3 — Accept argv/envp to forward to elf_load_pie */
static void *exec_elf_interp(const char *path, const char *interp_path,
                              uint64_t *new_rsp_out, uint64_t *new_pml4_out,
                              char *const argv[], char *const envp[]) {
    if (!path || !interp_path || !new_rsp_out || !new_pml4_out) return NULL;

    log_printf(LOG_LEVEL_INFO, "exec_elf_interp: main=%s interp=%s\n",
               path, interp_path);

    /* 1. Try to open the interpreter file */
    struct file *interp_f = vfs_open(interp_path, 0);
    if (!interp_f) {
        log_printf(LOG_LEVEL_WARN,
                   "exec_elf_interp: cannot open interpreter %s, "
                   "falling back to static\n", interp_path);
        /* Fall back: load the main binary directly (static linking) */
        return elf_load_pie(path, argv, envp, new_pml4_out, new_rsp_out);
    }

    /* 2. Read the interpreter's ELF header */
    Elf64_Ehdr interp_ehdr;
    interp_f->offset = 0;
    ssize_t r = vfs_read(interp_f, &interp_ehdr, sizeof(interp_ehdr));
    if (r != (ssize_t)sizeof(interp_ehdr) ||
        interp_ehdr.e_ident[0] != 0x7f || interp_ehdr.e_ident[1] != 'E' ||
        interp_ehdr.e_ident[2] != 'L' || interp_ehdr.e_ident[3] != 'F' ||
        interp_ehdr.e_machine != 0x3E) {
        log_printf(LOG_LEVEL_ERR, "exec_elf_interp: invalid interpreter ELF\n");
        vfs_close(interp_f);
        return NULL;
    }

    if (interp_ehdr.e_phnum == 0 || interp_ehdr.e_phnum > 128) {
        vfs_close(interp_f);
        return NULL;
    }

    /* 3. Read interpreter program headers */
    int interp_phnum = (int)interp_ehdr.e_phnum;
    Elf64_Phdr *interp_phdrs = (Elf64_Phdr *)kmalloc(
        (size_t)interp_phnum * sizeof(Elf64_Phdr));
    if (!interp_phdrs) { vfs_close(interp_f); return NULL; }

    interp_f->offset = interp_ehdr.e_phoff;
    r = vfs_read(interp_f, interp_phdrs,
                 (size_t)interp_phnum * sizeof(Elf64_Phdr));
    if (r != (ssize_t)(interp_phnum * sizeof(Elf64_Phdr))) {
        kfree(interp_phdrs); vfs_close(interp_f);
        return NULL;
    }

    /* 4. Find interpreter loadable segment bounds */
    uint64_t interp_min_vaddr = UINT64_MAX;
    uint64_t interp_max_vaddr = 0;
    for (int i = 0; i < interp_phnum; ++i) {
        if (interp_phdrs[i].p_type != PT_LOAD) continue;
        uint64_t s = interp_phdrs[i].p_vaddr;
        uint64_t e = s + interp_phdrs[i].p_memsz;
        if (interp_phdrs[i].p_filesz > interp_phdrs[i].p_memsz ||
            e < s || e > USER_ADDR_MAX - INTERP_BASE) {
            log_printf(LOG_LEVEL_ERR,
                       "exec_elf_interp: interpreter segment %d out of bounds\n",
                       i);
            kfree(interp_phdrs); vfs_close(interp_f);
            return NULL;
        }
        if (s < interp_min_vaddr) interp_min_vaddr = s;
        if (e > interp_max_vaddr) interp_max_vaddr = e;
    }
    if (interp_min_vaddr == UINT64_MAX || interp_max_vaddr <= interp_min_vaddr) {
        kfree(interp_phdrs); vfs_close(interp_f);
        return NULL;
    }

    /* 5. FIXED (v4.2.7): BUG-EXEC-DOUBLE-PML4
     * Do NOT create a PML4 here.  Let elf_load_core create it by
     * passing &new_pml4 (initialized to 0).  Previously we cloned the
     * PML4, loaded the interpreter into it, then elf_load_core cloned
     * another PML4 and overwrote the pointer — leaking the first PML4. */
    uint64_t new_pml4 = 0;
    uint64_t interp_base = INTERP_BASE;
    uint64_t stack = 0;

    /* 6. Load the main binary — this creates the PML4.
     * FIXED (v4.5.1): P1-EXEC-ARGV — argv/envp were dropped here, so
     * every dynamically-linked program saw argc=0 and no argv. */
    void *entry = (void *)elf_load_core(path, &new_pml4, &stack, argv, envp,
                                         interp_base);
    if (!entry) {
        log_printf(LOG_LEVEL_ERR, "exec_elf_interp: failed to load main binary\n");
        kfree(interp_phdrs); vfs_close(interp_f);
        return NULL;
    }

    /* 7. Load interpreter segments at INTERP_BASE + vaddr */
    for (int i = 0; i < interp_phnum; ++i) {
        if (interp_phdrs[i].p_type != PT_LOAD) continue;

        uint64_t seg_vstart = interp_base + interp_phdrs[i].p_vaddr;
        uint64_t seg_filesz = interp_phdrs[i].p_filesz;
        uint64_t seg_memsz  = interp_phdrs[i].p_memsz;
        uint64_t file_offset = interp_phdrs[i].p_offset;

        /* FIXED (v4.6.0): RPT-§10.8 — the interpreter's PT_LOAD segments had
         * NO address validation at all, while the main program's did: a
         * forged ld.so could map user pages into kernel address space.  Apply
         * the same user-address-range and sizing checks here. */
        if (seg_filesz > seg_memsz ||
            seg_vstart > USER_ADDR_MAX ||
            seg_memsz > USER_ADDR_MAX - seg_vstart ||
            file_offset + seg_filesz < file_offset) {
            log_printf(LOG_LEVEL_ERR,
                       "exec_elf_interp: invalid interpreter segment %d\n", i);
            kfree(interp_phdrs); vfs_close(interp_f);
            free_pagetable(new_pml4);
            return NULL;
        }

        /*
         * FIXED (v4.11.0): P1-23a — same W^X rule for the interpreter
         * (ld.so).  Its PT_LOAD segments are mapped into the new address
         * space exactly like the main program's, so a writable+executable
         * one must be rejected here as well.
         */
        if ((interp_phdrs[i].p_flags & PF_W) &&
            (interp_phdrs[i].p_flags & PF_X)) {
            log_printf(LOG_LEVEL_ERR,
                       "exec_elf_interp: interpreter segment %d is W+X — "
                       "refusing writable+executable mapping\n", i);
            kfree(interp_phdrs); vfs_close(interp_f);
            free_pagetable(new_pml4);
            return NULL;
        }

        uint64_t page_base   = seg_vstart & ~0xFFFULL;
        uint64_t page_offset = seg_vstart & 0xFFFULL;
        uint64_t to_alloc = (page_offset + seg_memsz + 4095) & ~0xFFFULL;
        uint64_t pages = to_alloc / 4096;

        uint64_t flags = PTE_USER;
        if (interp_phdrs[i].p_flags & PF_W) flags |= PTE_RW;
        if (!(interp_phdrs[i].p_flags & PF_X)) flags |= PTE_NX;

        for (uint64_t p = 0; p < pages; ++p) {
            uint64_t va = page_base + p * 4096;
            void *phys = alloc_page();
            if (!phys) {
                kfree(interp_phdrs); vfs_close(interp_f);
                free_pagetable(new_pml4);
                return NULL;
            }
            memset(phys, 0, 4096);
            if (map_page(new_pml4, va, (uint64_t)(uintptr_t)phys, flags) != 0) {
                free_page(phys);
                kfree(interp_phdrs); vfs_close(interp_f);
                free_pagetable(new_pml4);
                return NULL;
            }
        }

        /* Read file contents */
        uint64_t remaining = seg_filesz;
        uint64_t read_off = 0;
        while (remaining > 0) {
            uint64_t va = seg_vstart + read_off;
            uint64_t phys = elf_resolve_va(new_pml4, va);
            if (!phys) break;
            uint64_t page_inner = va & 0xFFFULL;
            uint64_t toread = 4096 - page_inner;
            if (toread > remaining) toread = remaining;

            interp_f->offset = file_offset + read_off;
            ssize_t got = vfs_read(interp_f, (void *)(uintptr_t)phys, toread);
            if (got <= 0) break;
            read_off += (uint64_t)got;
            remaining -= (uint64_t)got;
        }
        /*
         * FIXED (v4.7.0): register a VMA for each interpreter segment.
         * The main binary's PT_LOAD segments were registered but the
         * interpreter's were not, so a fork() of a dynamically linked
         * process COW-protected pages that no VMA covered: the first
         * stack/heap write after fork took the "present + write" path,
         * vma_flags_at() returned 0 and the child got SIGSEGV.
         */
        {
            uint64_t vma_flags = VM_READ;
            if (interp_phdrs[i].p_flags & PF_W) vma_flags |= VM_WRITE;
            if (interp_phdrs[i].p_flags & PF_X) vma_flags |= VM_EXEC;
            extern int vma_register(struct task_struct *task, uint64_t start,
                                    uint64_t end, uint64_t flags);
            if (current) {
                vma_register(current, page_base, page_base + pages * 4096,
                             vma_flags);
            }
        }

        /* FIXED (v4.6.0): RPT-§10.8 — reject a short read of the interpreter
         * instead of running with a partially mapped ld.so. */
        if (remaining != 0) {
            log_printf(LOG_LEVEL_ERR,
                       "exec_elf_interp: short read in segment %d\n", i);
            kfree(interp_phdrs); vfs_close(interp_f);
            free_pagetable(new_pml4);
            return NULL;
        }
    }

    /* 7. Apply relocations for the interpreter.  The interpreter is the
     * user-space dynamic loader itself: pass ifunc_userspace=1 so the kernel
     * leaves R_X86_64_IRELATIVE to ld.so (RPT-§4.14). */
    {
        struct elf_dyn_info interp_dyn;
        if (elf_load_dynamic(interp_f, interp_phdrs, interp_phnum,
                              interp_base, &interp_dyn) == 0) {
            if (elf_apply_relocations(new_pml4, interp_base, &interp_dyn,
                                      interp_phdrs, interp_phnum, interp_f,
                                      1) < 0) {
                kfree(interp_phdrs); vfs_close(interp_f);
                free_pagetable(new_pml4);
                return NULL;
            }
            /* P0-LDSO-JMPREL: the interpreter's OWN .rela.plt entries
             * (self-defined symbols only). */
            if (elf_apply_jmprel(new_pml4, interp_base, &interp_dyn,
                                 interp_phdrs, interp_phnum, interp_f) < 0) {
                kfree(interp_phdrs); vfs_close(interp_f);
                free_pagetable(new_pml4);
                return NULL;
            }
        }
    }

    kfree(interp_phdrs);
    vfs_close(interp_f);

    /* 8. The interpreter's entry point is what we return */
    uint64_t interp_entry = interp_base + interp_ehdr.e_entry;

    /* FIXED (v4.6.0): RPT-§10.8 — the interpreter entry must lie inside the
     * interpreter's mapped segments; a forged e_entry could point anywhere in
     * the user address space (or outside it). */
    if (interp_entry < interp_base + interp_min_vaddr ||
        interp_entry >= interp_base + interp_max_vaddr) {
        log_printf(LOG_LEVEL_ERR,
                   "exec_elf_interp: interpreter entry %p outside [%p,%p)\n",
                   (void *)(uintptr_t)interp_entry,
                   (void *)(uintptr_t)(interp_base + interp_min_vaddr),
                   (void *)(uintptr_t)(interp_base + interp_max_vaddr));
        free_pagetable(new_pml4);
        return NULL;
    }

    *new_rsp_out = stack;
    *new_pml4_out = new_pml4;

    log_printf(LOG_LEVEL_INFO,
               "exec_elf_interp: interp_entry=%p main_entry=%p\n",
               (void *)(uintptr_t)interp_entry, entry);
    return (void *)(uintptr_t)interp_entry;
}

/* Forward declaration */
void *elf_load_pie(const char *path, char *const argv[], char *const envp[],
                   uint64_t *pml4_out, uint64_t *stack_out);

/* FIXED (v4.4.4): P0-3 — Accept argv/envp to forward to the ELF loader.
 * Previously envp was parsed by sys_execve but never forwarded, so child
 * programs received no environment variables and no argv. */
void *exec_elf_replace(const char *path, uint64_t *new_rsp_out,
                       uint64_t *new_pml4_out,
                       char *const argv[], char *const envp[]) {
    if (!path || !new_rsp_out || !new_pml4_out) return NULL;

    /* LDSO (v4.2.6): Check if the ELF has a PT_INTERP segment.
     * If so, load the interpreter (ld.so). */
    struct file *f = vfs_open(path, 0);
    if (!f) {
        log_printf(LOG_LEVEL_ERR, "exec: open failed %s\n", path);
        return NULL;
    }

    Elf64_Ehdr ehdr;
    f->offset = 0;
    ssize_t r = vfs_read(f, &ehdr, sizeof(ehdr));
    if (r != (ssize_t)sizeof(ehdr) ||
        ehdr.e_ident[0] != 0x7f || ehdr.e_ident[1] != 'E' ||
        ehdr.e_ident[2] != 'L' || ehdr.e_ident[3] != 'F' ||
        ehdr.e_machine != 0x3E) {
        vfs_close(f);
        log_printf(LOG_LEVEL_ERR, "exec: invalid ELF header\n");
        return NULL;
    }

    if (ehdr.e_phnum == 0 || ehdr.e_phnum > 128) {
        vfs_close(f);
        return NULL;
    }

    /*
     * FIXED (v4.7.0): detach the old image's VMAs before the loader
     * registers the new ones.  exec_elf_replace() never cleared them, so
     * after a few execs the task carried VMAs for images it no longer ran
     * (wrong permissions for vma_flags_at, wrong mmap layout, and stale
     * ranges cloned into every fork).  The list is restored if the load
     * fails, because POSIX exec keeps the old image alive in that case.
     */
    struct vm_area *saved_vmas = current->vm_areas;
    current->vm_areas = NULL;

    int phnum = (int)ehdr.e_phnum;
    Elf64_Phdr *phdrs = (Elf64_Phdr *)kmalloc((size_t)phnum * sizeof(Elf64_Phdr));
    if (!phdrs) { vfs_close(f); current->vm_areas = saved_vmas; return NULL; }

    f->offset = ehdr.e_phoff;
    r = vfs_read(f, phdrs, (size_t)phnum * sizeof(Elf64_Phdr));
    if (r != (ssize_t)(phnum * sizeof(Elf64_Phdr))) {
        kfree(phdrs); vfs_close(f);
        current->vm_areas = saved_vmas;
        return NULL;
    }

    char interp_path[INTERP_PATH_MAX];
    int has_interp = (elf_read_interp(f, phdrs, phnum, interp_path,
                                       INTERP_PATH_MAX) == 0);

    kfree(phdrs);
    vfs_close(f);

    /* 1. Create a fresh address space (kernel mappings only) */
    uint64_t new_pml4;
    uint64_t stack = 0;
    void *entry;

    if (has_interp) {
        /* Dynamically linked: exec_elf_interp creates its own pml4 */
        entry = exec_elf_interp(path, interp_path, &stack, &new_pml4, argv, envp);
        if (!entry) {
            log_printf(LOG_LEVEL_ERR, "exec: exec_elf_interp failed for %s\n", path);
            elf_free_vma_list(current->vm_areas);
            current->vm_areas = saved_vmas;
            return NULL;
        }
    } else {
        /* Statically linked.
         * FIXED (v4.6.0): RPT-§10.8 — do NOT clone a PML4 here: elf_load_core
         * creates its own address space, so the old explicit clone leaked one
         * PML4/PDPT/PD set on every static exec. */
        new_pml4 = 0;
        entry = elf_load_pie(path, argv, envp, &new_pml4, &stack);
        if (!entry) {
            log_printf(LOG_LEVEL_ERR, "exec: elf_load_pie failed for %s\n", path);
            /* elf_load_core freed its own page tables on failure. */
            elf_free_vma_list(current->vm_areas);
            current->vm_areas = saved_vmas;
            return NULL;
        }
    }

    /* 3. Replace the current address space.
     *    Save the old PML4 first, then switch CR3.
     *    The kernel is identity-mapped, so this is safe. */
    uint64_t old_pml4 = current->cr3;

    /* Disable interrupts during CR3 switch to prevent
     * interrupt handlers from using stale page tables. */
    uint64_t irq_flags;
    asm volatile (
        "pushfq\n\t"
        "pop %0\n\t"
        "cli"
        : "=r"(irq_flags) :: "memory"
    );

    current->cr3 = new_pml4;
    /* FIXED (v4.6.0): RPT-§10.8/§7 — the new address space is now owned by
     * this task; mark it so task_free() releases it on exit. */
    current->cr3_owned = 1;
    asm volatile ("mov %0, %%cr3" :: "r"(new_pml4) : "memory");

    /* Restore interrupt state */
    if (irq_flags & (1 << 9)) {
        asm volatile ("sti" ::: "memory");
    }

    /* 4. Free the old page table (user pages are freed via ref_count).
     * FIXED (v4.3.0): NEW-1 UAF-SMP
     * First, invalidate all TLB entries on ALL CPUs, then free the
     * old page tables.  Previously, free_pagetable was called before
     * the TLB shootdown, so remote CPUs could still access freed
     * page tables via stale TLB entries.
     *
     * FIXED (v4.9.3): B-EXEC-THREADS — a CLONE_VM sibling thread still has
     * this PML4 in its task_struct (threads share cr3, cr3_owned = 0).  The
     * old code freed the page table unconditionally, so after an exec every
     * sibling thread returned into an address space whose PML4/PDPT/PD pages
     * had been handed back to the buddy allocator: the next walk read freed
     * memory (UAF, and a silent duplicate-mapping source).  POSIX wants those
     * threads terminated before exec returns; this kernel has no cross-CPU
     * thread-teardown handshake yet, so the address space is kept alive
     * instead of being freed under them (a bounded leak, chosen over memory
     * corruption).  See LIMITATIONS.md. */
    extern int sched_vm_users(uint64_t cr3, int exclude_pid);
    if (old_pml4) {
        /*
         * FIXED (v4.11.0): P0-5 — release the old address space ONLY when
         * the full TLB flush was ACKed by every online CPU.
         *
         * smp_tlb_shootdown_all() now reports whether each target CPU
         * confirmed the flush (0 = all confirmed, <0 = at least one missed).
         * Freeing the page tables after a missed ACK is a use-after-free
         * source: that CPU still has stale translations into these page
         * tables and can write through them after the pages went back to the
         * buddy allocator.  On failure we deliberately leak the address
         * space (bounded leak) and log a rate-limited warning, because a
         * silent leak is strictly better than memory corruption.  Normally
         * the flush is confirmed and the address space is freed as before.
         */
        int flush_confirmed = (smp_tlb_shootdown_all() == 0);
        int still_used = sched_vm_users(old_pml4, current->pid);
        if (!flush_confirmed) {
            /* Rate-limit: a persistently failing CPU would otherwise spam
             * the log on every exec. */
            static unsigned tlb_fail_warned;
            if (tlb_fail_warned < 8 || (tlb_fail_warned & 63u) == 0) {
                log_printf(LOG_LEVEL_WARN,
                           "exec: TLB flush not ACKed by every CPU — keeping "
                           "old address space %p alive (stale translations "
                           "must not outlive the page tables; warning %u)\n",
                           (void *)(uintptr_t)old_pml4, tlb_fail_warned + 1);
            }
            tlb_fail_warned++;
        } else if (still_used == 0) {
            free_pagetable(old_pml4);
        } else {
            log_printf(LOG_LEVEL_WARN,
                       "exec: keeping old address space %p alive — %d sibling "
                       "thread(s) still share it (exec does not terminate "
                       "thread groups; see LIMITATIONS.md)\n",
                       (void *)(uintptr_t)old_pml4, still_used);
        }
    }

    /* The new image's VMAs are now installed; release the old image's. */
    elf_free_vma_list(saved_vmas);

    /* 5. Reset signal handlers to default (POSIX requirement) */
    extern void signal_reset_on_exec(struct task_struct *task);
    signal_reset_on_exec(current);

    /* 6. Close file descriptors marked with CLOEXEC */
    extern void fd_close_exec(struct task_struct *t);
    fd_close_exec(current);

    /* 7. Clear pending signals (already done by signal_reset_on_exec above,
         * but we clear again here as a safety net in case the signal module
         * is not yet fully initialized).  */
        /* FIXED (v4.2.5): BUG-EXEC-NULL — check sig before deref */
    if (current->sig) {
        current->sig->pending = 0;
    }

    /* FIXED (v4.5.2): R-03 — keep the process name in sync with the exec'd
     * image.  sys_execve() already names the task from argv[0]; only fill
     * the gap here (e.g. execve(path, NULL, NULL)), so no caller-provided
     * name is overwritten. */
    if (current && current->name[0] == '\0' && path && *path) {
        const char *base = path;
        for (const char *q = path; *q; q++) {
            if (*q == '/') base = q + 1;
        }
        if (*base) {
            size_t i = 0;
            /* FIXED (v4.11.0): P3-cppcheck — bounds check first, then index
             * (arrayIndexThenCheck: base[i] was read before the bound was
             * tested, harmless only because name[] is larger than the
             * source could be, but the order is wrong as a pattern). */
            for (; i < sizeof(current->name) - 1 && base[i]; i++)
                current->name[i] = base[i];
            current->name[i] = '\0';
        }
    }

    *new_rsp_out = stack;
    *new_pml4_out = new_pml4;
    return entry;
}

/* helper to create task from ELF path (DEPRECATED — use exec_elf_replace for correct exec) */
int exec_elf_argv(const char *path, char *const argv[], char *const envp[]) {
    /* FIXED (v4.5.1): P0-6-EXEC-INTERP — this took the static
     * elf_load_pie() path and ignored PT_INTERP completely, so the
     * kernel shell's `exec /dynhello` ran the PIE WITHOUT ld.so: its
     * BIND_NOW PLT GOT slots stayed unresolved and the first PLT call
     * jumped to the link-time stub address (crash at RIP=0x1020).
     *
     * Do NOT reuse exec_elf_replace() here: that function REPLACES the
     * calling task's own address space (sys_execve semantics) — using
     * it from the kernel shell switched the SHELL's CR3 to the new
     * user pml4 and freed its old one out from under it.  The shell's
     * `exec` only needs the LOAD half: detect PT_INTERP, load the
     * image (with interpreter when present), and spawn a new task. */
    if (!path || !*path) return -1;

    struct file *f = vfs_open(path, 0);
    if (!f) return -1;

    Elf64_Ehdr ehdr;
    f->offset = 0;
    ssize_t r = vfs_read(f, &ehdr, sizeof(ehdr));
    if (r != (ssize_t)sizeof(ehdr) ||
        ehdr.e_ident[0] != 0x7f || ehdr.e_ident[1] != 'E' ||
        ehdr.e_ident[2] != 'L' || ehdr.e_ident[3] != 'F' ||
        ehdr.e_machine != 0x3E) {
        vfs_close(f);
        return -1;
    }
    if (ehdr.e_phnum == 0 || ehdr.e_phnum > 128) {
        vfs_close(f);
        return -1;
    }

    int phnum = (int)ehdr.e_phnum;
    Elf64_Phdr *phdrs = (Elf64_Phdr *)kmalloc((size_t)phnum * sizeof(Elf64_Phdr));
    if (!phdrs) { vfs_close(f); return -1; }

    f->offset = ehdr.e_phoff;
    r = vfs_read(f, phdrs, (size_t)phnum * sizeof(Elf64_Phdr));
    if (r != (ssize_t)(phnum * sizeof(Elf64_Phdr))) {
        kfree(phdrs); vfs_close(f);
        return -1;
    }

    char interp_path[INTERP_PATH_MAX];
    int has_interp = (elf_read_interp(f, phdrs, phnum, interp_path,
                                       INTERP_PATH_MAX) == 0);
    kfree(phdrs);
    vfs_close(f);

    /* FIXED (v4.13.0): AUDIT-P2-34 — the loader registers VMAs on `current`
     * (the shell task) as it maps segments; when loading fails part-way those
     * nodes stayed on the task forever (one leak per failed exec).  Detach
     * the old list, free the partially built one on failure and restore. */
    struct vm_area *saved_vmas = current->vm_areas;
    current->vm_areas = NULL;

    uint64_t new_pml4 = 0;
    uint64_t stack = 0;
    void *entry;

    /*
     * FIXED (v4.12.0): §6.D D14 — forward the caller's argv/envp.
     *
     * This always built a synthetic argv of exactly one element
     * (argv[0] = path) and dropped the arguments the shell had parsed, so
     * `exec /dynhello alpha beta` ran with argc == 1 and every dynamically
     * linked program was unable to receive arguments (the shell's own comment
     * admitted the limitation).  The dynamic and static branches now receive
     * the real vector; exec_elf() keeps its old behaviour for callers that
     * genuinely have none.
     */
    char *argv1[2] = { (char *)path, NULL };
    char *const *use_argv = argv ? argv : argv1;

    if (has_interp) {
        entry = exec_elf_interp(path, interp_path, &stack, &new_pml4,
                                use_argv, envp);
        if (!entry) {
            elf_free_vma_list(current->vm_areas);
            current->vm_areas = saved_vmas;
            return -1;
        }
    } else {
        /* FIXED (v4.6.0): RPT-§10.8 — no explicit clone here; elf_load_core
         * allocates the address space itself (the old clone leaked a PML4 on
         * every statically linked `exec` from the shell). */
        new_pml4 = 0;
        entry = elf_load_pie(path, use_argv, envp, &new_pml4, &stack);
        if (!entry) {
            elf_free_vma_list(current->vm_areas);
            current->vm_areas = saved_vmas;
            return -1;
        }
    }
    if (!entry) {
        elf_free_vma_list(current->vm_areas);
        current->vm_areas = saved_vmas;
        return -1;
    }
    /* Success: the new image's VMAs replace the old list (same contract as
     * exec_elf_replace). */
    elf_free_vma_list(saved_vmas);

    /*
     * FIXED (v4.14.0): P0-3 — create_user_task_from_entry() now copies the
     * caller's complete credential set (uid/euid/suid, gid/egid/sgid,
     * fsuid/fsgid, cap_effective/cap_permitted) from `current` BEFORE the
     * new task is published.  The kernel shell's sh_spawn() invokes this
     * function (and elf_load_pie() below) with the logged-in session
     * identity applied to `current`, so a guest's `exec` creates a uid-1000,
     * zero-capability task from the very first schedule and never a task
     * that starts as euid 0.  Do not call this on behalf of a guest from a
     * context that still carries the kernel shell's root euid.
     */
    int pid = create_user_task_from_entry((void (*)(void))entry,
                                          new_pml4, stack);

    /* FIXED (v4.5.2): R-03 — create_task() zero-fills task->name, so every
     * program started through the kernel shell's `exec` used to show up as
     * "-" in `ps`.  Name the new task after the program's basename
     * (comm-style).  This is safe right here: create_user_task_from_entry()
     * only queues the task and the caller is never preempted inside it, so
     * the task cannot have run (or exited) before we touch its name. */
    if (pid >= 0) {
        struct task_struct *nt = task_get_by_pid(pid);
        if (nt) {
            const char *base = path;
            for (const char *q = path; *q; q++) {
                if (*q == '/') base = q + 1;
            }
            if (!*base) base = "user";
            size_t i = 0;
            /* FIXED (v4.11.0): P3-cppcheck — check the bound before indexing. */
            for (; i < sizeof(nt->name) - 1 && base[i]; i++)
                nt->name[i] = base[i];
            nt->name[i] = '\0';
            task_put(nt);
        }
    }
    return pid;
}

/* FIXED (v4.12.0): §6.D D14 — compatibility wrapper: callers with no
 * argument vector keep the historical one-element argv (argv[0] = path). */
int exec_elf(const char *path) {
    return exec_elf_argv(path, NULL, NULL);
}

void *elf_load_pie(const char *path, char *const argv[], char *const envp[],
                   uint64_t *pml4_out, uint64_t *stack_out) {
    if (!stack_out) return NULL;
    return elf_load_core(path, pml4_out, stack_out, argv, envp, 0);
}

/* FIXED (v4.5.0): P0-21 — Removed dead exec_with_interp().  The real LDSO
 * path (exec_elf_interp()+exec_elf_replace(), see the v4.4.4 P0-3 and v4.2.6
 * LDSO notes above) loads the interpreter (/lib/ld-linux.so) for dynamic
 * ELFs; exec_with_interp was an unreferenced legacy duplicate that called
 * six functions defined nowhere in the tree (elf_read_header/elf_get_interp/
 * elf_setup_auxv/elf_jump_to_entry/elf_exec_direct) and called elf_load()
 * with the wrong arity — an unavoidable linker failure (undefined
 * references).  Deleted. */
