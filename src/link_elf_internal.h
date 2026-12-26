#ifndef DYN_LINK_ELF_INTERNAL_H
#define DYN_LINK_ELF_INTERNAL_H

#include "link_elf.h"
#include "elf_class.h"
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

enum {
  ELF_REL = 1, ELF_EXEC = 2, ELF_DYN = 3,
  MACHINE_ARM = 40, MACHINE_X86_64 = 62, MACHINE_AARCH64 = 183, MACHINE_RISCV = 243,
  SHT_PROGBITS = 1, SHT_SYMTAB = 2, SHT_STRTAB = 3, SHT_RELA = 4, SHT_NOTE = 7, SHT_NOBITS = 8,
  SHT_REL = 9, SHT_INIT_ARRAY = 14, SHT_FINI_ARRAY = 15, SHT_PREINIT_ARRAY = 16,
  SHT_GROUP = 17, SHT_SYMTAB_SHNDX = 18, SHT_X86_64_UNWIND = 0x70000001,
  SHT_CALL_GRAPH_PROFILE = 0x6fff4c09, SHT_HASH = 5, SHT_DYNAMIC = 6, SHT_DYNSYM = 11,
  SHT_VERDEF = 0x6ffffffd, SHT_VERNEED = 0x6ffffffe, SHT_VERSYM = 0x6fffffff,
  SHF_WRITE = 1, SHF_ALLOC = 2, SHF_EXEC = 4, SHF_GROUP = 0x200, SHF_TLS = 0x400,
  SHF_RETAIN = 0x200000,
  SHN_UNDEF = 0, SHN_ABS = 0xfff1, SHN_COMMON = 0xfff2, SHN_XINDEX = 0xffff,
  STB_LOCAL = 0, STB_GLOBAL = 1, STB_WEAK = 2,
  STT_NOTYPE = 0, STT_OBJECT = 1, STT_FUNC = 2, STT_SECTION = 3, STT_FILE = 4, STT_TLS = 6,
  STT_GNU_IFUNC = 10,
  STV_DEFAULT = 0, STV_HIDDEN = 2, STV_PROTECTED = 3,
  PT_TLS = 7, PT_LOAD = 1, PT_DYNAMIC = 2, PT_INTERP = 3, PT_NOTE = 4, PT_PHDR = 6, PT_GNU_STACK = 0x6474e551, PT_GNU_RELRO = 0x6474e552,
  DT_PLTGOT = 3, DT_PLTRELSZ = 2, DT_PLTREL = 20, DT_JMPREL = 23,
  DT_NULL = 0, DT_NEEDED = 1, DT_HASH = 4, DT_STRTAB = 5, DT_SYMTAB = 6, DT_RELA = 7, DT_RELASZ = 8,
  DT_RELAENT = 9, DT_STRSZ = 10, DT_SYMENT = 11, DT_SONAME = 14, DT_RUNPATH = 29, DT_DEBUG = 21, DT_INIT_ARRAY = 25,
  DT_FINI_ARRAY = 26, DT_INIT_ARRAYSZ = 27, DT_FINI_ARRAYSZ = 28, DT_FLAGS = 30, DF_BIND_NOW = 8,
  DT_VERSYM = 0x6ffffff0, DT_RELACOUNT = 0x6ffffff9, DT_FLAGS_1 = 0x6ffffffb, DF_1_NOW = 1, DF_1_PIE = 0x08000000,
  DT_VERNEED = 0x6ffffffe, DT_VERNEEDNUM = 0x6fffffff,
  GRP_COMDAT = 1,
};
enum {
  R_X86_64_NONE = 0, R_X86_64_64 = 1, R_X86_64_PC32 = 2, R_X86_64_PLT32 = 4,
  R_X86_64_GOTPCREL = 9, R_X86_64_32 = 10, R_X86_64_32S = 11, R_X86_64_PC64 = 24,
  R_X86_64_SIZE32 = 32, R_X86_64_SIZE64 = 33, R_X86_64_GOTPCRELX = 41,
  R_X86_64_REX_GOTPCRELX = 42, R_X86_64_COPY = 5, R_X86_64_GLOB_DAT = 6, R_X86_64_JUMP_SLOT = 7,
  R_X86_64_RELATIVE = 8, R_X86_64_DTPOFF64 = 17, R_X86_64_TPOFF64 = 18,
  R_X86_64_TLSLD = 20, R_X86_64_DTPOFF32 = 21, R_X86_64_TPOFF32 = 23,
};
enum {
  R_AARCH64_NONE = 256, R_AARCH64_ABS64 = 257, R_AARCH64_ABS32 = 258, R_AARCH64_ABS16 = 259,
  R_AARCH64_PREL64 = 260, R_AARCH64_PREL32 = 261, R_AARCH64_PREL16 = 262,
  R_AARCH64_MOVW_UABS_G0 = 263, R_AARCH64_MOVW_UABS_G3 = 269,
  R_AARCH64_LD_PREL_LO19 = 273, R_AARCH64_ADR_PREL_LO21 = 274, R_AARCH64_ADR_PREL_PG_HI21 = 275,
  R_AARCH64_ADR_PREL_PG_HI21_NC = 276, R_AARCH64_ADD_ABS_LO12_NC = 277, R_AARCH64_LDST8_ABS_LO12_NC = 278,
  R_AARCH64_TSTBR14 = 279, R_AARCH64_CONDBR19 = 280, R_AARCH64_JUMP26 = 282, R_AARCH64_CALL26 = 283,
  R_AARCH64_LDST16_ABS_LO12_NC = 284, R_AARCH64_LDST32_ABS_LO12_NC = 285, R_AARCH64_LDST64_ABS_LO12_NC = 286,
  R_AARCH64_LDST128_ABS_LO12_NC = 299, R_AARCH64_ADR_GOT_PAGE = 311, R_AARCH64_LD64_GOT_LO12_NC = 312,
  R_AARCH64_TLSLE_ADD_TPREL_HI12 = 549, R_AARCH64_TLSLE_ADD_TPREL_LO12_NC = 551,
  R_AARCH64_COPY = 1024, R_AARCH64_GLOB_DAT = 1025, R_AARCH64_JUMP_SLOT = 1026, R_AARCH64_RELATIVE = 1027,
};
enum {
  R_ARM_NONE = 0, R_ARM_ABS32 = 2, R_ARM_REL32 = 3, R_ARM_THM_CALL = 10, R_ARM_THM_JUMP24 = 30,
  R_ARM_TARGET1 = 38, R_ARM_V4BX = 40, R_ARM_THM_MOVW_ABS_NC = 47, R_ARM_THM_MOVT_ABS = 48,
  R_RISCV_NONE = 0, R_RISCV_32 = 1, R_RISCV_64 = 2, R_RISCV_RELATIVE = 3,
  R_RISCV_COPY = 4, R_RISCV_JUMP_SLOT = 5, R_RISCV_BRANCH = 16, R_RISCV_JAL = 17,
  R_RISCV_CALL = 18, R_RISCV_CALL_PLT = 19, R_RISCV_GOT_HI20 = 20,
  R_RISCV_PCREL_HI20 = 23, R_RISCV_PCREL_LO12_I = 24, R_RISCV_PCREL_LO12_S = 25,
  R_RISCV_HI20 = 26, R_RISCV_LO12_I = 27, R_RISCV_LO12_S = 28,
  R_RISCV_TPREL_HI20 = 29, R_RISCV_TPREL_LO12_I = 30, R_RISCV_TPREL_LO12_S = 31, R_RISCV_TPREL_ADD = 32,
  R_RISCV_ADD8 = 33, R_RISCV_ADD16 = 34, R_RISCV_ADD32 = 35, R_RISCV_ADD64 = 36,
  R_RISCV_SUB8 = 37, R_RISCV_SUB16 = 38, R_RISCV_SUB32 = 39, R_RISCV_SUB64 = 40,
  R_RISCV_RELAX = 51, R_RISCV_SUB6 = 52, R_RISCV_SET6 = 53, R_RISCV_SET8 = 54,
  R_RISCV_SET16 = 55, R_RISCV_SET32 = 56, R_RISCV_32_PCREL = 57,
};
/* How a relocation uses its symbol, for dynamic linking decisions. */
typedef enum { USE_OTHER, USE_GOT, USE_CALL, USE_WORD, USE_ADDRESS, USE_ABSOLUTE } SymbolUse;
#define IMAGE_BASE 0x200000u
#define SHF_EXCLUDE 0x80000000u

typedef struct LinkObject LinkObject;
typedef struct LinkScript LinkScript;
typedef struct {
  uint32_t from, to; /* Symbol indexes. */
  uint64_t weight;
} LinkProfileEdge;
typedef struct LinkSymbol LinkSymbol;
typedef struct {
  uint64_t offset, addend;
  uint32_t type, symbol;
} LinkRela;
/* Allocated outputs in address order: read-only, code, then writable. */
typedef enum {
  OUT_INTERP, OUT_NOTE, OUT_HASH, OUT_DYNSYM, OUT_DYNSTR, OUT_VERSYM, OUT_VERNEED, OUT_RELA_DYN, OUT_RELA_PLT,
  OUT_RODATA, OUT_EH_FRAME, OUT_TEXT, OUT_PLT, OUT_DYNAMIC, OUT_INIT_ARRAY, OUT_FINI_ARRAY,
  OUT_DATA_REL_RO, OUT_GOT, OUT_DATA, OUT_TDATA, OUT_TBSS, OUT_BSS, OUT_ALLOC_COUNT
} OutputKind;
typedef struct {
  const char *path; /* As given; also the DT_NEEDED name without a soname. */
  const char *soname;
  const char **versions; /* Version names by verdef index. */
  size_t version_count;
  uint32_t name_string; /* Offset in .dynstr. */
  bool as_needed, used;
} LinkShared;
typedef struct {
  LinkObject *object; /* NULL for synthetic sections. */
  const char *name;
  const uint8_t *data;
  uint8_t *owned;
  uint64_t size, align, flags, address, offset; /* offset within its output. */
  uint32_t type, index;
  LinkRela *relas;
  size_t rela_count;
  int output;
  bool live, discarded, eh_frame;
} LinkSection;
struct LinkSymbol {
  const char *name;
  LinkSection *section;
  uint64_t value, size, common_align;
  uint8_t binding, type, visibility;
  bool defined, absolute, common, referenced, strong_reference;
  bool library_reference; /* A loaded shared library uses it. */
  bool canonical; /* Imported function whose address is its PLT entry. */
  bool copied; /* Imported data copied into the executable's .bss. */
  uint32_t got, plt, dynsym; /* One-based slots; 0 when absent. */
  uint32_t dynstr;
  uint16_t version; /* .gnu.version index. */
  /* First shared-library definition, used when no object defines it. */
  LinkShared *shared;
  const char *shared_version;
  uint64_t shared_value, shared_size;
  uint8_t shared_type;
  bool shared_hidden;
  int64_t archive_member; /* Lazy archive member, or -1. */
  size_t archive;
};
typedef struct {
  LinkSection *section;
  uint64_t offset, addend;
  uint32_t type;
  LinkSymbol *symbol;
} DynamicRelocation;
struct LinkObject {
  const char *path;
  const uint8_t *data;
  size_t size;
  LinkSection *sections;
  size_t section_count;
  LinkSymbol **symbols;
  LinkSymbol *locals;
  size_t symbol_count;
  const char *strings;
  LinkProfileEdge *profile; /* .llvm.call-graph-profile entries. */
  size_t profile_count;
};
typedef struct {
  const char *path;
  const uint8_t *data;
  size_t size;
  uint64_t *loaded;
  size_t loaded_count, loaded_capacity;
} LinkArchive;
typedef struct {
  char *name;
  LinkSection **sections;
  size_t count, capacity;
  uint64_t align, size, address, file_offset, flags, entry_size;
  uint32_t type, header_index, info;
  int link; /* Output whose section index goes in sh_link, or -1. */
  /* A board's output section (DynLinkPlacement): allocated, in its own
     segment, at region_start's next free address (zero: after the image). */
  bool placed, before;
  uint64_t region_start, region_end;
} LinkOutput;
typedef struct LinkSymbolChunk {
  struct LinkSymbolChunk *next;
  size_t used;
  LinkSymbol items[512];
} LinkSymbolChunk;
typedef struct {
  const char *output_path;
  char error[512];
  LinkObject **objects;
  size_t object_count, object_capacity;
  LinkArchive *archives;
  size_t archive_count;
  LinkSymbol **archive_queue;
  size_t archive_queue_count, archive_queue_capacity;
  uint8_t **buffers;
  size_t buffer_count, buffer_capacity;
  LinkSymbol **table;
  size_t table_capacity, table_count;
  LinkSymbolChunk *symbol_chunks;
  LinkSection **commons;
  size_t common_count, common_capacity;
  LinkSection got, tls_index, tls_info;
  uint8_t tls_index_data[16], tls_info_data[16];
  bool has_tls;
  LinkSymbol **got_symbols;
  size_t got_count, got_capacity;
  LinkOutput outputs[OUT_ALLOC_COUNT];
  LinkOutput *extra; /* Non-allocated sections such as DWARF. */
  size_t extra_count, extra_capacity;
  char **signatures;
  size_t signature_count, signature_capacity;
  bool shared_output, pie, has_interp, dynamic, lazy_plt, bare;
  bool class32; /* Inputs are ELF32: they were widened on load, the output is narrowed. */
  uint64_t relro_offset, relro_address, relro_size;
  uint16_t machine; /* Of the first input; all must match. */
  uint32_t riscv_flags;
  bool riscv_flags_seen;
  uint32_t arm_float_flags;
  uint64_t page; /* Maximum page size: segments never share one. */
  uint32_t copy_type, glob_dat_type, jump_slot_type, relative_type, word_type;
  const char *interpreter;
  const char *runpath;
  uint32_t runpath_string;
  const char *soname; /* DynLinkOptions.soname: a shared library's DT_SONAME. */
  uint32_t soname_string;
  uint64_t base, data_base, image_end, data_end;
  LinkShared **shareds;
  size_t shared_count, shared_capacity;
  LinkSymbol **plt_symbols, **dynsyms;
  size_t plt_count, plt_capacity, dynsym_count, dynsym_capacity;
  DynamicRelocation *relocations;
  size_t relocation_count, relocation_capacity, relative_count;
  LinkSection synthetic[OUT_ALLOC_COUNT];
  LinkSection **copies;
  size_t copy_count, copy_capacity;
  struct { LinkShared *library; const char *version; uint32_t string; } *needs;
  size_t need_count, need_capacity;
  uint8_t *dynstr;
  size_t dynstr_size, dynstr_capacity;
  size_t dynamic_entries;
  char **local_scripts;
  size_t local_script_count, local_script_capacity;
  const DynLinkOptions *options;
  /* Memory the board reserves in the image after .bss: the stack, then the
     heap. reserve_start is the first one's address (where _end points). */
  LinkSection reserve[2];
  uint64_t reserve_start, image_top;
  LinkScript *script; /* --linker-script: the layout is the script's (link_script.inc). */
  LinkSection image_header; /* DynLinkOptions.image_path: the Linux Image header. */
  uint8_t image_header_bytes[64];
  /* DynLinkOptions.efi: the firmware's entry stub and the addresses of the
     image's absolute 64-bit addresses, for the PE base relocations. */
  LinkSection efi_stub;
  uint8_t efi_stub_bytes[32];
  /* The places of 64-bit addresses of the image: an EFI application's base
     relocations, or an arm64 or riscv64 Linux Image's table for the start
     runtime to relocate itself by (relocatable_image). */
  uint64_t *efi_fixups;
  size_t efi_fixup_count, efi_fixup_capacity;
  bool relocatable_image;
  uint64_t relocation_table; /* A relocatable Image: the table's address. */
} Linker;

typedef struct {
  uint64_t offset, address, file_size, memory_size, load_address;
  uint32_t flags;
} Segment;

bool link_elf_fail(Linker *linker, const char *format, const char *a, const char *b);
uint64_t link_elf_align_up(uint64_t value, uint64_t align);
bool link_elf_grow(void **items, size_t *capacity, size_t count, size_t size);
LinkSymbol *link_elf_symbol_find(Linker *linker, const char *name);
LinkSymbol *link_elf_symbol_intern(Linker *linker, const char *name);
uint8_t *link_elf_read_file(Linker *linker, const char *path, size_t *size);
char *link_elf_keep_string(Linker *linker, const char *text, size_t length);
bool link_elf_add_to_output(Linker *linker, LinkOutput *output, LinkSection *section);
bool link_elf_assign_outputs(Linker *linker);
void link_elf_place(LinkOutput *output, uint64_t *offset, uint64_t delta, bool allocated);
uint64_t link_elf_symbol_address(const LinkSymbol *symbol);
void link_elf_define_linker_symbols(Linker *linker, Segment *segments, size_t segment_count);

bool link_script_load(Linker *linker, const char *path);
void link_script_free(LinkScript *script);
bool link_script_kept(const Linker *linker, const LinkSection *section);
bool link_script_assign(Linker *linker);
size_t link_script_layout(Linker *linker, Segment *segments, uint64_t header_size);
void link_script_linker_symbols(Linker *linker);
const char *link_script_entry(const LinkScript *script);

#endif
