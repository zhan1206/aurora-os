#ifndef ELF_H
#define ELF_H

#include <stdint.h>

#define EI_NIDENT 16

typedef struct {
    unsigned char e_ident[EI_NIDENT];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} Elf64_Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} Elf64_Phdr;

/* Section header */
typedef struct {
    uint32_t sh_name;
    uint32_t sh_type;
    uint64_t sh_flags;
    uint64_t sh_addr;
    uint64_t sh_offset;
    uint64_t sh_size;
    uint32_t sh_link;
    uint32_t sh_info;
    uint64_t sh_addralign;
    uint64_t sh_entsize;
} Elf64_Shdr;

/* Symbol table entry */
typedef struct {
    uint32_t st_name;
    unsigned char st_info;
    unsigned char st_other;
    uint16_t st_shndx;
    uint64_t st_value;
    uint64_t st_size;
} Elf64_Sym;

/* Relocation entry with explicit addend */
typedef struct {
    uint64_t r_offset;
    uint64_t r_info;
    int64_t  r_addend;
} Elf64_Rela;

/* --- Symbol binding --- */
#define ELF64_ST_BIND(i)    ((i) >> 4)
#define ELF64_ST_TYPE(i)    ((i) & 0xF)
#define ELF64_ST_INFO(b,t)  (((b) << 4) + ((t) & 0xF))

/* --- Relocation --- */
#define ELF64_R_SYM(i)      ((i) >> 32)
#define ELF64_R_TYPE(i)     ((i) & 0xFFFFFFFF)
#define ELF64_R_INFO(s,t)   ((((uint64_t)(s)) << 32) + ((t) & 0xFFFFFFFF))

/* --- Section types --- */
#define SHT_NULL        0
#define SHT_PROGBITS    1
#define SHT_SYMTAB      2
#define SHT_STRTAB      3
#define SHT_RELA        4
#define SHT_NOBITS      8
#define SHT_REL         9

/* --- Symbol types --- */
#define STT_NOTYPE      0
#define STT_OBJECT      1
#define STT_FUNC        2
#define STT_SECTION     3
#define STT_FILE        4

/* --- Symbol binding --- */
#define STB_LOCAL       0
#define STB_GLOBAL      1
#define STB_WEAK        2

/* --- x86_64 relocation types --- */
#define R_X86_64_64        1
#define R_X86_64_PC32      2
/* FIXED (v4.6.0): RPT-§9.4 — GCC emits this for `call sym` in -fno-pic code
 * (kernel modules).  Resolved like PC32 (no PLT in freestanding modules). */
#define R_X86_64_PLT32     4
#define R_X86_64_32        10
#define R_X86_64_32S       11
#define R_X86_64_RELATIVE  8

/* --- ELF file types --- */
#define ET_NONE  0
#define ET_REL   1
#define ET_EXEC  2
#define ET_DYN   3

/* --- Program header types --- */
#define PT_NULL      0
#define PT_LOAD      1
#define PT_DYNAMIC   2
#define PT_INTERP    3
#define PT_PHDR      6
#define PT_TLS       7
#define PT_GNU_RELRO 0x6474e552

/* Program header p_flags */
#define PF_X 1
#define PF_W 2
#define PF_R 4

/* --- .dynamic section entry --- */
typedef struct {
    int64_t  d_tag;
    uint64_t d_val;
} Elf64_Dyn;

/* Dynamic tags */
#define DT_NULL       0
#define DT_NEEDED     1
#define DT_PLTRELSZ   2
#define DT_PLTGOT     3
#define DT_HASH       4
#define DT_STRTAB     5
#define DT_SYMTAB     6
#define DT_RELA       7
#define DT_RELASZ     8
#define DT_RELAENT    9
#define DT_STRSZ      10
#define DT_SYMENT     11
#define DT_INIT       12
#define DT_FINI       13
#define DT_SONAME     14
#define DT_RPATH      15
#define DT_SYMBOLIC   16
#define DT_REL        17
#define DT_RELSZ      18
#define DT_RELENT     19
#define DT_PLTREL     20
#define DT_DEBUG      21
#define DT_TEXTREL    22
#define DT_JMPREL     23
#define DT_BIND_NOW   24
#define DT_INIT_ARRAY 25
#define DT_FINI_ARRAY 26
#define DT_INIT_ARRAYSZ 27
#define DT_FINI_ARRAYSZ 28
#define DT_FLAGS      30
#define DT_GNU_HASH   0x6ffffef5
#define DT_FLAGS_1    0x6ffffffb

/* DT_FLAGS_1 values */
#define DF_1_NOW      0x00000001
#define DF_1_PIE      0x08000000

/* --- x86_64 relocation types (additional) --- */
#define R_X86_64_COPY       5
#define R_X86_64_GLOB_DAT   6
#define R_X86_64_JUMP_SLOT  7
#define R_X86_64_IRELATIVE  37

/* --- Auxiliary vector types --- */
#define AT_NULL    0
#define AT_PHDR    3
#define AT_PHENT   4
#define AT_PHNUM   5
#define AT_PAGESZ  6
#define AT_BASE    7
#define AT_ENTRY   9

/*
 * FIXED (v4.5.1): P0-6-LDSO-PIE — AuroraOS-private auxv entry carrying
 * the MAIN binary's load base.  Standard auxv gives an ELF interpreter
 * no portable way to recover the load base of a PIE main program;
 * we pass it explicitly from the kernel to our own ld.so.  The value
 * sits far outside the SysV/architecture reserved ranges and is
 * ignored by anything that does not know it.
 */
#define AT_AURORA_MAIN_BASE 0x7D00

typedef struct {
    uint64_t a_type;
    uint64_t a_val;
} Elf64_auxv_t;

#endif
