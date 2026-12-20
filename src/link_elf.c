/* Built-in ELF linker, so a build needs no external linker. Inputs are
   relocatable objects, ar archives, shared libraries and GNU linker scripts
   (GROUP/INPUT/AS_NEEDED); the output is an executable (PIE or fixed-base,
   dynamic when it uses shared libraries) or a shared library. Unused sections are
   removed, matching what the compiler previously asked ld.lld for. The host
   may be any OS, so ELF structures are read field by field instead of
   through <elf.h>. */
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
static bool script_kept(const Linker *linker, const LinkSection *section);

static bool fail(Linker *linker, const char *format, const char *a, const char *b) {
  if (!linker->error[0])
    snprintf(linker->error, sizeof(linker->error), format, a, b);
  return false;
}
static uint16_t read16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t read32(const uint8_t *p) { return (uint32_t)read16(p) | (uint32_t)read16(p + 2) << 16; }
static uint64_t read64(const uint8_t *p) { return (uint64_t)read32(p) | (uint64_t)read32(p + 4) << 32; }
static void write16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void write32(uint8_t *p, uint32_t v) { write16(p, (uint16_t)v); write16(p + 2, (uint16_t)(v >> 16)); }
static void write64(uint8_t *p, uint64_t v) { write32(p, (uint32_t)v); write32(p + 4, (uint32_t)(v >> 32)); }
static uint64_t align_up(uint64_t value, uint64_t align) {
  return align > 1 ? (value + align - 1) & ~(align - 1) : value;
}
static bool grow(void **items, size_t *capacity, size_t count, size_t size) {
  if (count < *capacity) return true;
  size_t next = *capacity ? *capacity * 2 : 16;
  void *grown = realloc(*items, next * size);
  if (!grown) return false;
  *items = grown;
  *capacity = next;
  return true;
}

static uint64_t hash_name(const char *name) {
  uint64_t hash = 14695981039346656037ull;
  for (; *name; ++name) hash = (hash ^ (uint8_t)*name) * 1099511628211ull;
  return hash;
}
static LinkSymbol *symbol_find(Linker *linker, const char *name) {
  if (!linker->table_capacity) return NULL;
  for (size_t i = hash_name(name) & (linker->table_capacity - 1);; i = (i + 1) & (linker->table_capacity - 1)) {
    LinkSymbol *symbol = linker->table[i];
    if (!symbol) return NULL;
    if (!strcmp(symbol->name, name)) return symbol;
  }
}
static LinkSymbol *symbol_intern(Linker *linker, const char *name) {
  LinkSymbol *found = symbol_find(linker, name);
  if (found) return found;
  if ((linker->table_count + 1) * 2 > linker->table_capacity) {
    size_t capacity = linker->table_capacity ? linker->table_capacity * 2 : 1024;
    LinkSymbol **table = calloc(capacity, sizeof(*table));
    if (!table) return NULL;
    for (size_t i = 0; i < linker->table_capacity; ++i) {
      LinkSymbol *symbol = linker->table[i];
      if (!symbol) continue;
      size_t at = hash_name(symbol->name) & (capacity - 1);
      while (table[at]) at = (at + 1) & (capacity - 1);
      table[at] = symbol;
    }
    free(linker->table);
    linker->table = table;
    linker->table_capacity = capacity;
  }
  LinkSymbolChunk *chunk = linker->symbol_chunks;
  if (!chunk || chunk->used >= 512) {
    chunk = calloc(1, sizeof(*chunk));
    if (!chunk) return NULL;
    chunk->next = linker->symbol_chunks;
    linker->symbol_chunks = chunk;
  }
  LinkSymbol *symbol = &chunk->items[chunk->used++];
  symbol->name = name;
  symbol->archive_member = -1;
  size_t at = hash_name(name) & (linker->table_capacity - 1);
  while (linker->table[at]) at = (at + 1) & (linker->table_capacity - 1);
  linker->table[at] = symbol;
  ++linker->table_count;
  return symbol;
}

static uint8_t *read_file(Linker *linker, const char *path, size_t *size) {
  FILE *file = fopen(path, "rb");
  if (!file) { fail(linker, "cannot open '%s'%s", path, ""); return NULL; }
  struct stat info;
  uint8_t *data = NULL;
  if (!stat(path, &info) && info.st_size >= 0 &&
      (data = malloc((size_t)info.st_size + 1)) &&
      fread(data, 1, (size_t)info.st_size, file) == (size_t)info.st_size) {
    data[info.st_size] = 0;
    *size = (size_t)info.st_size;
  } else {
    free(data);
    data = NULL;
    fail(linker, "cannot read '%s'%s", path, "");
  }
  fclose(file);
  if (data && !grow((void **)&linker->buffers, &linker->buffer_capacity, linker->buffer_count, sizeof(*linker->buffers))) {
    free(data);
    return NULL;
  }
  if (data) linker->buffers[linker->buffer_count++] = data;
  return data;
}

static bool in_bounds(size_t size, uint64_t offset, uint64_t length) {
  return offset <= size && length <= size - offset;
}
static const char *section_name(const LinkObject *object, const uint8_t *headers, uint32_t strings, uint32_t name) {
  const uint8_t *table = headers + (size_t)strings * 64;
  uint64_t offset = read64(table + 24), size = read64(table + 32);
  if (name >= size || offset > object->size || size > object->size - offset) return "";
  const char *text = (const char *)object->data + offset;
  return memchr(text + name, 0, size - name) ? text + name : "";
}
static int signature_seen(Linker *linker, const char *signature) {
  if (linker->signature_capacity) {
    size_t mask = linker->signature_capacity - 1;
    for (size_t i = hash_name(signature) & mask;; i = (i + 1) & mask) {
      if (!linker->signatures[i]) break;
      if (!strcmp(linker->signatures[i], signature)) return 1;
    }
  }
  if ((linker->signature_count + 1) * 2 > linker->signature_capacity) {
    size_t capacity = linker->signature_capacity ? linker->signature_capacity * 2 : 64;
    char **table = calloc(capacity, sizeof(*table));
    if (!table) return -1;
    size_t mask = capacity - 1;
    for (size_t i = 0; i < linker->signature_capacity; ++i) {
      if (!linker->signatures[i]) continue;
      size_t at = hash_name(linker->signatures[i]) & mask;
      while (table[at]) at = (at + 1) & mask;
      table[at] = linker->signatures[i];
    }
    free(linker->signatures);
    linker->signatures = table;
    linker->signature_capacity = capacity;
  }
  size_t mask = linker->signature_capacity - 1;
  size_t at = hash_name(signature) & mask;
  while (linker->signatures[at]) at = (at + 1) & mask;
  linker->signatures[at] = (char *)signature;
  ++linker->signature_count;
  return 0;
}
static bool enqueue_archive_symbol(Linker *linker, LinkSymbol *symbol) {
  if (!symbol || symbol->defined || symbol->shared || !symbol->strong_reference || symbol->archive_member < 0)
    return true;
  if (!grow((void **)&linker->archive_queue, &linker->archive_queue_capacity, linker->archive_queue_count,
            sizeof(*linker->archive_queue)))
    return fail(linker, "out of memory%s%s", "", "");
  linker->archive_queue[linker->archive_queue_count++] = symbol;
  return true;
}

static void merge_visibility(LinkSymbol *symbol, uint8_t visibility) {
  if (visibility != STV_DEFAULT && (symbol->visibility == STV_DEFAULT || visibility < symbol->visibility))
    symbol->visibility = visibility;
}
static bool define_symbol(Linker *linker, LinkObject *object, LinkSymbol *symbol, const uint8_t *entry,
                          LinkSection *section) {
  uint8_t binding = entry[4] >> 4, type = entry[4] & 15;
  uint16_t index = read16(entry + 6);
  uint64_t value = read64(entry + 8), size = read64(entry + 16);
  if (index == SHN_COMMON) {
    if (symbol->defined && !symbol->common) return true;
    if (!symbol->common || size > symbol->size) symbol->size = size;
    if (value > symbol->common_align) symbol->common_align = value;
    symbol->common = symbol->defined = true;
    symbol->binding = binding;
    symbol->type = type;
    return true;
  }
  if (symbol->defined && !symbol->common) {
    if (binding == STB_WEAK || symbol->binding == STB_WEAK) {
      if (binding == STB_WEAK) return true;
    } else {
      return fail(linker, "duplicate symbol '%s' (also in %s)", symbol->name, object->path);
    }
  }
  symbol->defined = true;
  symbol->common = false;
  symbol->absolute = index == SHN_ABS;
  symbol->section = section;
  symbol->value = value;
  symbol->size = size;
  symbol->binding = binding;
  symbol->type = type;
  symbol->archive_member = -1;
  return true;
}

/* Architectures differ in relocation numbering, page size and PLT. */
static bool set_machine(Linker *linker, const char *path, uint16_t machine) {
  if (machine != MACHINE_X86_64 && machine != MACHINE_AARCH64 && machine != MACHINE_RISCV && machine != MACHINE_ARM)
    return fail(linker, "'%s' is not x86-64, AArch64, RISC-V or Arm%s", path, "");
  if (machine == MACHINE_ARM && !linker->class32)
    return fail(linker, "'%s' is a 64-bit Arm object%s", path, "");
  if (linker->machine && linker->machine != machine)
    return fail(linker, "'%s' is for a different architecture than the other inputs%s", path, "");
  linker->machine = machine;
  bool arm = machine == MACHINE_AARCH64, riscv = machine == MACHINE_RISCV;
  /* AArch64 Linux allows 64 KiB pages; bare metal images use 4 KiB. */
  linker->page = arm && !linker->bare ? 0x10000 : 0x1000;
  linker->copy_type = riscv ? R_RISCV_COPY : arm ? R_AARCH64_COPY : R_X86_64_COPY;
  linker->glob_dat_type = riscv ? R_RISCV_64 : arm ? R_AARCH64_GLOB_DAT : R_X86_64_GLOB_DAT;
  linker->jump_slot_type = riscv ? R_RISCV_JUMP_SLOT : arm ? R_AARCH64_JUMP_SLOT : R_X86_64_JUMP_SLOT;
  linker->relative_type = riscv ? R_RISCV_RELATIVE : arm ? R_AARCH64_RELATIVE : R_X86_64_RELATIVE;
  linker->word_type = riscv ? R_RISCV_64 : arm ? R_AARCH64_ABS64 : R_X86_64_64;
  if (machine == MACHINE_ARM) {
    /* Static bare-metal images only: no GOT, PLT or dynamic relocations. */
    linker->copy_type = linker->glob_dat_type = linker->jump_slot_type = linker->relative_type = UINT32_MAX;
    linker->word_type = UINT32_MAX;
  }
  return true;
}
static SymbolUse symbol_use(const Linker *linker, uint32_t type) {
  if (linker->machine == MACHINE_ARM) {
    switch (type) {
    case R_ARM_THM_CALL: case R_ARM_THM_JUMP24: return USE_CALL;
    case R_ARM_ABS32: case R_ARM_TARGET1: case R_ARM_THM_MOVW_ABS_NC: case R_ARM_THM_MOVT_ABS: return USE_ABSOLUTE;
    case R_ARM_REL32: return USE_ADDRESS;
    default: return USE_OTHER;
    }
  }
  if (linker->machine == MACHINE_RISCV) {
    switch (type) {
    case R_RISCV_GOT_HI20: return USE_GOT;
    case R_RISCV_CALL: case R_RISCV_CALL_PLT: case R_RISCV_JAL: return USE_CALL;
    case R_RISCV_64: return USE_WORD;
    case R_RISCV_32: case R_RISCV_HI20: case R_RISCV_LO12_I: case R_RISCV_LO12_S: return USE_ABSOLUTE;
    case R_RISCV_PCREL_HI20: case R_RISCV_BRANCH: return USE_ADDRESS;
    default: return USE_OTHER;
    }
  }
  if (linker->machine == MACHINE_AARCH64) {
    switch (type) {
    case R_AARCH64_ADR_GOT_PAGE: case R_AARCH64_LD64_GOT_LO12_NC: return USE_GOT;
    case R_AARCH64_CALL26: case R_AARCH64_JUMP26: return USE_CALL;
    case R_AARCH64_ABS64: return USE_WORD;
    case R_AARCH64_ABS32: case R_AARCH64_ABS16: return USE_ABSOLUTE;
    case R_AARCH64_NONE: case 0:
    case R_AARCH64_TLSLE_ADD_TPREL_HI12: case R_AARCH64_TLSLE_ADD_TPREL_LO12_NC:
      return USE_OTHER;
    default:
      if (type >= R_AARCH64_MOVW_UABS_G0 && type <= R_AARCH64_MOVW_UABS_G3) return USE_ABSOLUTE;
      return USE_ADDRESS;
    }
  }
  switch (type) {
  case R_X86_64_GOTPCREL: case R_X86_64_GOTPCRELX: case R_X86_64_REX_GOTPCRELX: return USE_GOT;
  case R_X86_64_PLT32: return USE_CALL;
  case R_X86_64_64: return USE_WORD;
  case R_X86_64_32: case R_X86_64_32S: return USE_ABSOLUTE;
  case R_X86_64_PC32: case R_X86_64_PC64: return USE_ADDRESS;
  default: return USE_OTHER;
  }
}
/* Addenda32: AEABI file attributes, including default-zero VFP arguments.
 * Section/symbol attributes are deprecated and may be ignored. */
static bool arm_attribute_uleb(const uint8_t **cursor, const uint8_t *end, uint32_t *value) {
  *value = 0;
  for (unsigned shift = 0; shift < 35; shift += 7) {
    if (*cursor == end) return false;
    uint8_t byte = *(*cursor)++;
    if (shift == 28 && (byte & 0xf0)) return false;
    *value |= (uint32_t)(byte & 0x7f) << shift;
    if (!(byte & 0x80)) return true;
  }
  return false;
}
static bool arm_attributes(const uint8_t *data, size_t size, bool *file_seen,
                           bool *vfp_seen, uint32_t *vfp) {
  if (!size || *data != 'A') return false;
  const uint8_t *p = data + 1, *end = data + size;
  while (p < end) {
    if (end - p < 4) return false;
    uint32_t length = read32(p);
    if (length < 5 || length > (size_t)(end - p)) return false;
    const uint8_t *vendor_end = p + length;
    p += 4;
    const uint8_t *name_end = memchr(p, 0, (size_t)(vendor_end - p));
    if (!name_end) return false;
    bool aeabi = name_end - p == 5 && !memcmp(p, "aeabi", 5);
    p = name_end + 1;
    if (!aeabi) { p = vendor_end; continue; }
    while (p < vendor_end) {
      const uint8_t *start = p;
      uint32_t scope;
      if (!arm_attribute_uleb(&p, vendor_end, &scope) || vendor_end - p < 4) return false;
      length = read32(p);
      p += 4;
      if (length < (size_t)(p - start) || length > (size_t)(vendor_end - start)) return false;
      const uint8_t *scope_end = start + length;
      if (scope != 1) { p = scope_end; continue; }
      *file_seen = true;
      while (p < scope_end) {
        uint32_t tag, value = 0;
        if (!arm_attribute_uleb(&p, scope_end, &tag)) return false;
        /* Addenda32: unknown tags below 64 modulo 128 are mandatory.
         * Recognize standard metadata, including that emitted by Clang. */
        bool known = (tag >= 4 && tag <= 32) || tag == 34 || tag == 36 ||
                     tag == 38 || tag == 42 || tag == 44 || tag == 46 ||
                     tag == 48 || tag == 50 || tag == 52;
        if (!known && tag % 128 < 64) return false;
        bool string = tag == 4 || tag == 5 || (tag > 32 && (tag & 1));
        if (!string && !arm_attribute_uleb(&p, scope_end, &value)) return false;
        /* Tag_compatibility has both a ULEB128 flag and a vendor NTBS. */
        if (string || tag == 32) {
          const uint8_t *nul = memchr(p, 0, (size_t)(scope_end - p));
          if (!nul) return false;
          /* No vendor-specific toolchain contracts are implemented here. */
          if (tag == 32 && value != 0) return false;
          p = nul + 1;
        }
        if (tag == 28) {
          if (value == 2 || value > 3 || (*vfp_seen && *vfp != value)) return false;
          *vfp_seen = true;
          *vfp = value;
        }
      }
    }
  }
  return true;
}
static bool kept_section(const LinkSection *section);
static bool load_object64(Linker *linker, const char *path, const uint8_t *data, size_t size);
/* ELF32 objects are widened to ELF64 on load; the output is narrowed again. */
static bool load_object(Linker *linker, const char *path, const uint8_t *data, size_t size) {
  if (size >= 52 && !memcmp(data, "\x7f" "ELF", 4) && data[4] == 1) {
    if (linker->object_count && !linker->class32)
      return fail(linker, "'%s' is a 32-bit object but other inputs are 64-bit%s", path, "");
    uint8_t *wide = NULL; size_t wide_size = 0;
    if (!dyn_elf_widen(data, size, &wide, &wide_size))
      return fail(linker, "'%s' is not a supported 32-bit relocatable object%s", path, "");
    if (!grow((void **)&linker->buffers, &linker->buffer_capacity, linker->buffer_count, sizeof(*linker->buffers))) {
      free(wide);
      return fail(linker, "out of memory%s%s", "", "");
    }
    linker->buffers[linker->buffer_count++] = wide;
    linker->class32 = true;
    return load_object64(linker, path, wide, wide_size);
  }
  if (linker->class32 && size >= 5 && data[4] == 2)
    return fail(linker, "'%s' is a 64-bit object but other inputs are 32-bit%s", path, "");
  return load_object64(linker, path, data, size);
}
static bool load_object64(Linker *linker, const char *path, const uint8_t *data, size_t size) {
  if (size < 64 || memcmp(data, "\x7f" "ELF", 4))
    return fail(linker, "'%s' is not an ELF object%s", path, "");
  if (data[4] != 2 || data[5] != 1 || read16(data + 16) != ELF_REL)
    return fail(linker, "'%s' is not a 64-bit little-endian relocatable object%s", path, "");
  if (!set_machine(linker, path, read16(data + 18))) return false;
  if (linker->machine == MACHINE_RISCV) {
    uint32_t flags = read32(data + 48);
    if (((flags & 6) != 4 && !((flags & 6) == 0 && linker->class32 && linker->bare)) || (flags & ~7u))
      return fail(linker, "'%s' uses an unsupported RISC-V ABI%s", path, "");
    if (linker->riscv_flags_seen && (flags & 6) != (linker->riscv_flags & 6))
      return fail(linker, "'%s' has a conflicting RISC-V floating-point ABI%s", path, "");
    linker->riscv_flags_seen = true;
    linker->riscv_flags |= flags;
  }
  if (linker->machine == MACHINE_ARM && (read32(data + 48) & 0xff000000u) != 0x05000000u)
    return fail(linker, "'%s' does not use the Arm EABI version 5%s", path, "");
  LinkObject *object = calloc(1, sizeof(*object));
  if (!object || !grow((void **)&linker->objects, &linker->object_capacity, linker->object_count, sizeof(*linker->objects))) {
    free(object);
    return fail(linker, "out of memory%s%s", "", "");
  }
  linker->objects[linker->object_count++] = object;
  object->path = path;
  object->data = data;
  object->size = size;
  uint64_t header_offset = read64(data + 40);
  uint64_t count64 = read16(data + 60);
  uint32_t strings = read16(data + 62);
  if (header_offset && !count64 && in_bounds(size, header_offset, 64)) count64 = read64(data + header_offset + 32);
  if (strings == SHN_XINDEX && in_bounds(size, header_offset, 64)) strings = read32(data + header_offset + 40);
  if (header_offset > size || count64 > (size - header_offset) / 64 || strings >= count64)
    return fail(linker, "'%s' has malformed section headers%s", path, "");
  size_t count = (size_t)count64;
  const uint8_t *headers = data + header_offset;
  object->sections = calloc(count, sizeof(LinkSection));
  if (!object->sections) return fail(linker, "out of memory%s%s", "", "");
  object->section_count = count;
  uint32_t symtab = 0;
  for (uint32_t i = 1; i < count; ++i) {
    const uint8_t *h = headers + (size_t)i * 64;
    LinkSection *section = &object->sections[i];
    section->object = object;
    section->index = i;
    section->name = section_name(object, headers, strings, read32(h));
    section->type = read32(h + 4);
    section->flags = read64(h + 8);
    section->size = read64(h + 32);
    section->align = read64(h + 48) ? read64(h + 48) : 1;
    section->output = -1;
    if (section->type != SHT_NOBITS) {
      uint64_t offset = read64(h + 24);
      if (!in_bounds(size, offset, section->size))
        return fail(linker, "'%s' has a section outside the file%s", path, "");
      section->data = data + offset;
    }
    if (section->type == SHT_SYMTAB) symtab = i;
    section->eh_frame = !strcmp(section->name, ".eh_frame") || section->type == SHT_X86_64_UNWIND;
  }
  if (linker->machine == MACHINE_ARM) {
    bool file_seen = false, vfp_seen = false;
    uint32_t vfp = 0, abi = read32(data + 48) & 0x600;
    for (uint32_t i = 1; i < count; ++i) {
      LinkSection *section = &object->sections[i];
      if (section->type == 0x70000003 &&
          !arm_attributes(section->data, section->size, &file_seen, &vfp_seen, &vfp))
        return fail(linker, "'%s' has malformed Arm ABI attributes%s", path, "");
    }
    /* Only 3 is compatible with both standard variants; toolchain-specific
     * value 2 is rejected above, even with explicit flags. No attributes means
     * unspecified: generated startup objects use only explicit ELF flags. */
    uint32_t attribute_abi = file_seen && vfp < 2 ? (vfp == 1 ? 0x400 : 0x200) : 0;
    if (abi == 0x600 || (abi && attribute_abi && abi != attribute_abi))
      return fail(linker, "'%s' has a conflicting Arm floating-point ABI%s", path, "");
    if (!abi) abi = attribute_abi;
    if (abi && linker->arm_float_flags && abi != linker->arm_float_flags)
      return fail(linker, "'%s' has a conflicting Arm floating-point ABI%s", path, "");
    if (abi) linker->arm_float_flags = abi;
  }
  /* Later copies of a COMDAT group are dropped whole. */
  for (uint32_t i = 1; i < count; ++i) {
    LinkSection *group = &object->sections[i];
    if (group->type != SHT_GROUP || group->size < 4 || !symtab) continue;
    const uint8_t *h = headers + (size_t)i * 64;
    uint32_t info = read32(h + 44);
    const uint8_t *sh = headers + (size_t)symtab * 64;
    uint64_t sym_offset = read64(sh + 24), sym_size = read64(sh + 32);
    uint32_t link = read32(sh + 40);
    if (!object->sections[symtab].data || (uint64_t)info >= sym_size / 24 || link >= count) continue;
    const uint8_t *entry = data + sym_offset + (size_t)info * 24;
    const LinkSection *names = &object->sections[link];
    uint32_t name = read32(entry);
    if (!names->data || name >= names->size || !memchr(names->data + name, 0, names->size - name)) continue;
    if (!(read32(group->data) & GRP_COMDAT)) continue;
    int seen = signature_seen(linker, (const char *)names->data + name);
    if (seen < 0) return fail(linker, "out of memory%s%s", "", "");
    if (seen) {
      for (uint64_t at = 4; at + 4 <= group->size; at += 4) {
        uint32_t member = read32(group->data + at);
        if (member < count) object->sections[member].discarded = true;
      }
    }
  }
  if (!symtab) return true;
  const uint8_t *sh = headers + (size_t)symtab * 64;
  LinkSection *table = &object->sections[symtab];
  uint32_t link = read32(sh + 40);
  if (link >= count || object->sections[link].type != SHT_STRTAB)
    return fail(linker, "'%s' has a malformed symbol table%s", path, "");
  const LinkSection *names = &object->sections[link];
  object->strings = (const char *)names->data;
  object->symbol_count = (size_t)(table->size / 24);
  object->symbols = calloc(object->symbol_count ? object->symbol_count : 1, sizeof(LinkSymbol *));
  object->locals = calloc(object->symbol_count ? object->symbol_count : 1, sizeof(LinkSymbol));
  if (!object->symbols || !object->locals) return fail(linker, "out of memory%s%s", "", "");
  for (size_t i = 1; i < object->symbol_count; ++i) {
    const uint8_t *entry = table->data + i * 24;
    uint32_t name = read32(entry);
    if (name >= names->size || !memchr(names->data + name, 0, names->size - name))
      return fail(linker, "'%s' has a malformed symbol name%s", path, "");
    uint8_t binding = entry[4] >> 4, type = entry[4] & 15;
    uint16_t index = read16(entry + 6);
    if (type == STT_TLS && (linker->shared_output || (linker->machine != MACHINE_X86_64 && linker->machine != MACHINE_AARCH64 && linker->machine != MACHINE_RISCV)))
      return fail(linker, "'%s' needs TLS outside the supported executable model%s", path, "");
    if (index == SHN_XINDEX) return fail(linker, "'%s' needs extended section indexes%s", path, "");
    LinkSection *section = index && index < count ? &object->sections[index] : NULL;
    bool discarded = section && section->discarded;
    if (binding == STB_LOCAL) {
      LinkSymbol *local = &object->locals[i];
      local->name = (const char *)names->data + name;
      local->section = discarded ? NULL : section;
      local->value = read64(entry + 8);
      local->size = read64(entry + 16);
      local->binding = binding;
      local->type = type;
      local->defined = index != SHN_UNDEF && !discarded;
      local->absolute = index == SHN_ABS;
      local->archive_member = -1;
      object->symbols[i] = local;
      continue;
    }
    LinkSymbol *symbol = symbol_intern(linker, (const char *)names->data + name);
    if (!symbol) return fail(linker, "out of memory%s%s", "", "");
    object->symbols[i] = symbol;
    merge_visibility(symbol, entry[5] & 3);
    if (index == SHN_UNDEF || discarded) {
      symbol->referenced = true;
      if (binding != STB_WEAK) {
        symbol->strong_reference = true;
        if (!enqueue_archive_symbol(linker, symbol)) return false;
      }
      continue;
    }
    if (index >= count && index != SHN_ABS && index != SHN_COMMON)
      return fail(linker, "'%s' has a symbol in a missing section%s", path, "");
    if (!define_symbol(linker, object, symbol, entry, section)) return false;
  }
  for (uint32_t i = 1; i < count; ++i) {
    LinkSection *relocation = &object->sections[i];
    if (relocation->type != SHT_RELA && relocation->type != SHT_REL) continue;
    uint32_t target = read32(headers + (size_t)i * 64 + 44);
    if (target >= count) return fail(linker, "'%s' has a malformed relocation section%s", path, "");
    LinkSection *profile = &object->sections[target];
    if (profile->type == SHT_CALL_GRAPH_PROFILE && !object->profile) {
      /* Each 8-byte weight pairs with two relocations naming caller and callee. */
      size_t entry = relocation->type == SHT_RELA ? 24 : 16;
      size_t n = (size_t)(profile->size / 8);
      if (relocation->size / entry < (uint64_t)n * 2) continue;
      object->profile = calloc(n ? n : 1, sizeof(*object->profile));
      if (!object->profile) return fail(linker, "out of memory%s%s", "", "");
      for (size_t k = 0; k < n; ++k) {
        uint32_t from = (uint32_t)(read64(relocation->data + 2 * k * entry + 8) >> 32);
        uint32_t to = (uint32_t)(read64(relocation->data + (2 * k + 1) * entry + 8) >> 32);
        if (from >= object->symbol_count || to >= object->symbol_count) continue;
        object->profile[object->profile_count++] = (LinkProfileEdge){from, to, read64(profile->data + k * 8)};
      }
      continue;
    }
    /* Other metadata is not output. */
    if (!kept_section(profile)) continue;
    if (relocation->type == SHT_REL)
      return fail(linker, "'%s' uses REL relocations%s", path, "");
    LinkSection *section = &object->sections[target];
    size_t n = (size_t)(relocation->size / 24);
    if (n > SIZE_MAX - section->rela_count || (section->rela_count + n) > SIZE_MAX / sizeof(LinkRela))
      return fail(linker, "out of memory%s%s", "", "");
    size_t old_count = section->rela_count;
    size_t total = old_count + n;
    LinkRela *grown = realloc(section->relas, (total ? total : 1) * sizeof(LinkRela));
    if (!grown) return fail(linker, "out of memory%s%s", "", "");
    section->relas = grown;
    section->rela_count = total;
    for (size_t k = 0; k < n; ++k) {
      const uint8_t *r = relocation->data + k * 24;
      uint64_t info = read64(r + 8);
      section->relas[old_count + k] = (LinkRela){read64(r), read64(r + 16), (uint32_t)info, (uint32_t)(info >> 32)};
      if (section->relas[old_count + k].symbol >= object->symbol_count || section->relas[old_count + k].offset > section->size)
        return fail(linker, "'%s' has a malformed relocation%s", path, "");
    }
  }
  return true;
}

/* A shared library contributes its exported definitions (preferring each
   name's default version) and its undefined names, which the output must
   export if it defines them. */
static bool load_shared(Linker *linker, const char *path, const uint8_t *data, size_t size, bool as_needed) {
  if (size < 64 || data[4] != 2 || data[5] != 1)
    return fail(linker, "'%s' is not a 64-bit little-endian shared library%s", path, "");
  if (!set_machine(linker, path, read16(data + 18))) return false;
  if (linker->machine == MACHINE_RISCV) {
    uint32_t flags = read32(data + 48);
    if (((flags & 6) != 4 && !((flags & 6) == 0 && linker->class32 && linker->bare)) || (flags & ~7u))
      return fail(linker, "'%s' uses an unsupported RISC-V ABI%s", path, "");
    if (linker->riscv_flags_seen && (flags & 6) != (linker->riscv_flags & 6))
      return fail(linker, "'%s' has a conflicting RISC-V floating-point ABI%s", path, "");
    linker->riscv_flags_seen = true;
    linker->riscv_flags |= flags;
  }
  uint64_t header_offset = read64(data + 40);
  size_t count = read16(data + 60);
  if (!in_bounds(size, header_offset, (uint64_t)count * 64))
    return fail(linker, "'%s' has malformed section headers%s", path, "");
  const uint8_t *headers = data + header_offset;
  LinkShared *library = calloc(1, sizeof(*library));
  if (!library || !grow((void **)&linker->shareds, &linker->shared_capacity, linker->shared_count, sizeof(*linker->shareds))) {
    free(library);
    return fail(linker, "out of memory%s%s", "", "");
  }
  linker->shareds[linker->shared_count++] = library;
  library->path = path;
  library->as_needed = as_needed;
  const uint8_t *dynsym = NULL, *versym = NULL, *verdef = NULL, *dynamic = NULL;
  uint64_t dynsym_size = 0, versym_size = 0, verdef_size = 0, dynamic_size = 0, verdef_count = 0;
  const char *strings = NULL;
  uint64_t strings_size = 0;
  for (size_t i = 0; i < count; ++i) {
    const uint8_t *h = headers + i * 64;
    uint32_t type = read32(h + 4);
    uint64_t offset = read64(h + 24), length = read64(h + 32);
    if (!in_bounds(size, offset, length)) continue;
    if (type == SHT_DYNSYM) {
      dynsym = data + offset;
      dynsym_size = length;
      uint32_t link = read32(h + 40);
      if (link < count) {
        const uint8_t *sh = headers + (size_t)link * 64;
        if (in_bounds(size, read64(sh + 24), read64(sh + 32))) {
          strings = (const char *)data + read64(sh + 24);
          strings_size = read64(sh + 32);
        }
      }
    } else if (type == SHT_VERSYM) {
      versym = data + offset;
      versym_size = length;
    } else if (type == SHT_VERDEF) {
      verdef = data + offset;
      verdef_size = length;
      verdef_count = read32(h + 44);
    } else if (type == SHT_DYNAMIC) {
      dynamic = data + offset;
      dynamic_size = length;
    }
  }
  if (!dynsym || !strings) return fail(linker, "'%s' has no dynamic symbol table%s", path, "");
  if (strings_size && strings[strings_size - 1]) return fail(linker, "'%s' has a malformed string table%s", path, "");
  for (uint64_t at = 0; dynamic && at + 16 <= dynamic_size; at += 16)
    if (read64(dynamic + at) == DT_SONAME && read64(dynamic + at + 8) < strings_size)
      library->soname = strings + read64(dynamic + at + 8);
  /* Version definitions name each verdef index. */
  for (uint64_t at = 0, n = 0; verdef && n < verdef_count && at + 20 <= verdef_size; ++n) {
    uint16_t index = read16(verdef + at + 4);
    uint32_t aux = read32(verdef + at + 12), next = read32(verdef + at + 16);
    if (at + aux + 8 <= verdef_size && read32(verdef + at + aux) < strings_size) {
      if (index >= library->version_count) {
        const char **versions = realloc(library->versions, (index + 1u) * sizeof(*versions));
        if (!versions) return fail(linker, "out of memory%s%s", "", "");
        for (size_t v = library->version_count; v <= index; ++v) versions[v] = NULL;
        library->versions = versions;
        library->version_count = index + 1u;
      }
      library->versions[index] = strings + read32(verdef + at + aux);
    }
    if (!next) break;
    at += next;
  }
  for (uint64_t i = 1; i < dynsym_size / 24; ++i) {
    const uint8_t *entry = dynsym + i * 24;
    uint8_t binding = entry[4] >> 4, type = entry[4] & 15;
    uint32_t name = read32(entry);
    if (binding == STB_LOCAL || name >= strings_size || !strings[name]) continue;
    uint16_t version = (versym && i * 2 + 2 <= versym_size) ? read16(versym + i * 2) : 1;
    uint16_t index = version & 0x7fff;
    bool hidden = (version & 0x8000) != 0;
    /* Undefined imports may carry VER_NDX_LOCAL (GNU ld); they still
       require matching executable definitions in .dynsym. */
    if (index == 0 && read16(entry + 6) != SHN_UNDEF) continue;
    LinkSymbol *symbol = symbol_intern(linker, strings + name);
    if (!symbol) return fail(linker, "out of memory%s%s", "", "");
    if (read16(entry + 6) == SHN_UNDEF) {
      symbol->library_reference = true;
      continue;
    }
    if (symbol->shared && (symbol->shared != library || hidden || !symbol->shared_hidden)) continue;
    symbol->shared = library;
    symbol->shared_value = read64(entry + 8);
    symbol->shared_size = read64(entry + 16);
    symbol->shared_type = type;
    symbol->shared_hidden = hidden;
    symbol->shared_version = index >= 2 && index < library->version_count ? library->versions[index] : NULL;
  }
  return true;
}

static char *keep_string(Linker *linker, const char *text, size_t length) {
  char *copy = malloc(length + 1);
  if (!copy || !grow((void **)&linker->buffers, &linker->buffer_capacity, linker->buffer_count, sizeof(*linker->buffers))) {
    free(copy);
    return NULL;
  }
  memcpy(copy, text, length);
  copy[length] = 0;
  linker->buffers[linker->buffer_count++] = (uint8_t *)copy;
  return copy;
}
/* GNU linker scripts as installed for C libraries: GROUP, INPUT and
   AS_NEEDED lists of files, with OUTPUT_FORMAT and comments ignored. */
typedef bool (*ScriptFile)(void *context, const char *path, size_t length, bool as_needed);
static bool parse_script(const char *text, size_t size, ScriptFile file, ScriptFile version, void *context) {
  size_t at = 0;
  int depth = 0, needed_depth = -1;
  bool listing = false, skipping = false;
  while (at < size) {
    char c = text[at];
    if (c == '/' && at + 1 < size && text[at + 1] == '*') {
      const char *end = NULL;
      for (size_t k = at + 2; k + 1 < size; ++k)
        if (text[k] == '*' && text[k + 1] == '/') { end = text + k; break; }
      if (!end) return false;
      at = (size_t)(end - text) + 2;
      continue;
    }
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == ',') { ++at; continue; }
    if (c == '(') { ++depth; ++at; continue; }
    if (c == ')') {
      if (--depth < 0) return false;
      if (depth == needed_depth) needed_depth = -1;
      if (depth == 0) listing = skipping = false;
      ++at;
      continue;
    }
    size_t start = at;
    while (at < size && !strchr(" \t\n\r,()", text[at])) ++at;
    size_t length = at - start;
    const char *word = text + start;
    if (depth == 0) {
      if (length == 7 && !memcmp(word, "VERSION", 7)) {
        while (at < size && isspace((unsigned char)text[at])) ++at;
        if (at == size || text[at++] != '{') return false;
        size_t begin = at;
        unsigned braces = 1;
        while (at < size && braces) {
          if (text[at] == '{') ++braces;
          else if (text[at] == '}') --braces;
          if (braces) ++at;
        }
        if (braces || (version && !version(context, text + begin, at - begin, false))) return false;
        ++at;
        continue;
      }
      listing = (length == 5 && !memcmp(word, "GROUP", 5)) || (length == 5 && !memcmp(word, "INPUT", 5));
      skipping = !listing;
      bool ignored = (length == 13 && !memcmp(word, "OUTPUT_FORMAT", 13)) ||
                     (length == 11 && !memcmp(word, "OUTPUT_ARCH", 11)) ||
                     (length == 10 && !memcmp(word, "SEARCH_DIR", 10));
      if (skipping && !ignored) return false;
      continue;
    }
    if (skipping) continue;
    if (length == 9 && !memcmp(word, "AS_NEEDED", 9)) { needed_depth = depth; continue; }
    if (!listing || !file(context, word, length, needed_depth >= 0)) return false;
  }
  return depth == 0;
}
static bool is_script(const uint8_t *data, size_t size) {
  size_t n = size < 512 ? size : 512;
  for (size_t i = 0; i < n; ++i)
    if (!data[i] || data[i] > 0x7e) return false;
  return n > 0;
}
static bool load_input(Linker *linker, const char *path, bool as_needed, int depth);
typedef struct {
  Linker *linker;
  const char *script;
  int depth;
} ScriptLoad;
static bool script_version(void *context, const char *text, size_t length, bool unused) {
  ScriptLoad *load = context;
  (void)unused;
  char *copy = keep_string(load->linker, text, length);
  if (!copy || !grow((void **)&load->linker->local_scripts, &load->linker->local_script_capacity,
                    load->linker->local_script_count, sizeof(char *))) return false;
  load->linker->local_scripts[load->linker->local_script_count++] = copy;
  return true;
}
static bool script_file(void *context, const char *word, size_t length, bool as_needed) {
  ScriptLoad *load = context;
  if (length >= 2 && word[0] == '-' && word[1] == 'l')
    return fail(load->linker, "linker script '%s' uses -l, which the linker does not support%s", load->script, "");
  char *path = keep_string(load->linker, word, length);
  if (!path) return fail(load->linker, "out of memory%s%s", "", "");
  return load_input(load->linker, path, as_needed, load->depth + 1);
}
static bool load_archive(Linker *linker, const char *path, const uint8_t *data, size_t size);
/* An import stub: a text file that stands for a shared library the link
   cannot read, as the NDK's stub libraries stand for Android's. Its first
   line is "dyn-elf-stub 1", then "soname NAME", then one function the
   library defines per line; '#' starts a comment. Linking against it
   records DT_NEEDED NAME and imports the functions it uses, unversioned. */
static const char elf_stub_magic[] = "dyn-elf-stub 1\n";
static bool load_stub(Linker *linker, const char *path, const uint8_t *data, size_t size, bool as_needed) {
  LinkShared *library = calloc(1, sizeof(*library));
  if (!library || !grow((void **)&linker->shareds, &linker->shared_capacity, linker->shared_count, sizeof(*linker->shareds))) {
    free(library);
    return fail(linker, "out of memory%s%s", "", "");
  }
  linker->shareds[linker->shared_count++] = library;
  library->path = path;
  library->as_needed = as_needed;
  size_t at = sizeof(elf_stub_magic) - 1;
  while (at < size) {
    size_t end = at;
    while (end < size && data[end] != '\n') ++end;
    size_t start = at, stop = end;
    at = end + 1;
    while (start < stop && isspace(data[start])) ++start;
    while (stop > start && isspace(data[stop - 1])) --stop;
    if (start == stop || data[start] == '#') continue;
    const char *line = (const char *)data + start;
    size_t length = stop - start;
    if (length > 7 && !memcmp(line, "soname ", 7)) {
      library->soname = keep_string(linker, line + 7, length - 7);
      if (!library->soname) return fail(linker, "out of memory%s%s", "", "");
      continue;
    }
    for (size_t k = 0; k < length; ++k)
      if (!(isalnum((unsigned char)line[k]) || line[k] == '_' || line[k] == '.' || line[k] == '$'))
        return fail(linker, "'%s': a stub line is 'soname NAME' or one symbol name%s", path, "");
    char *name = keep_string(linker, line, length);
    LinkSymbol *symbol = name ? symbol_intern(linker, name) : NULL;
    if (!symbol) return fail(linker, "out of memory%s%s", "", "");
    if (symbol->shared) continue;
    symbol->shared = library;
    symbol->shared_type = STT_FUNC;
  }
  if (!library->soname) return fail(linker, "'%s': a stub needs a soname line%s", path, "");
  return true;
}
static bool load_input(Linker *linker, const char *path, bool as_needed, int depth) {
  size_t size = 0;
  uint8_t *data = read_file(linker, path, &size);
  if (!data) return false;
  if (size >= sizeof(elf_stub_magic) - 1 && !memcmp(data, elf_stub_magic, sizeof(elf_stub_magic) - 1))
    return load_stub(linker, path, data, size, as_needed);
  if (size >= 8 && !memcmp(data, "!<arch>\n", 8)) return load_archive(linker, path, data, size);
  if (size >= 18 && !memcmp(data, "\x7f" "ELF", 4)) {
    if (read16(data + 16) == ELF_DYN) return load_shared(linker, path, data, size, as_needed);
    return load_object(linker, path, data, size);
  }
  if (depth < 4 && is_script(data, size)) {
    ScriptLoad load = {linker, path, depth};
    if (parse_script((const char *)data, size, script_file, script_version, &load)) return true;
    return fail(linker, "cannot read linker script '%s'%s", path, "");
  }
  return fail(linker, "'%s' is not an object, archive, shared library or linker script%s", path, "");
}

/* GNU and BSD ar archives. Members load on demand from the symbol index. */
static bool parse_ar_decimal(const uint8_t *p, size_t max_len, size_t *out) {
  size_t val = 0, i = 0;
  while (i < max_len && p[i] == ' ') ++i;
  bool any = false;
  for (; i < max_len && p[i] >= '0' && p[i] <= '9'; ++i) {
    size_t d = (size_t)(p[i] - '0');
    if (val > (SIZE_MAX - d) / 10) return false;
    val = val * 10 + d;
    any = true;
  }
  if (!any) return false;
  *out = val;
  return true;
}
static bool archive_member_seen(LinkArchive *archive, uint64_t at) {
  uint64_t key = at + 1;
  if (!archive->loaded_capacity) return false;
  size_t mask = archive->loaded_capacity - 1;
  for (size_t i = (size_t)((key * UINT64_C(11400714819323198485)) >> 32) & mask;; i = (i + 1) & mask) {
    if (!archive->loaded[i]) return false;
    if (archive->loaded[i] == key) return true;
  }
}
static bool archive_member_mark(Linker *linker, LinkArchive *archive, uint64_t at) {
  uint64_t key = at + 1;
  if ((archive->loaded_count + 1) * 2 > archive->loaded_capacity) {
    size_t cap = archive->loaded_capacity ? archive->loaded_capacity * 2 : 32;
    uint64_t *tab = calloc(cap, sizeof(*tab));
    if (!tab) return fail(linker, "out of memory%s%s", "", "");
    size_t mask = cap - 1;
    for (size_t i = 0; i < archive->loaded_capacity; ++i) {
      uint64_t k = archive->loaded[i];
      if (!k) continue;
      size_t slot = (size_t)((k * UINT64_C(11400714819323198485)) >> 32) & mask;
      while (tab[slot]) slot = (slot + 1) & mask;
      tab[slot] = k;
    }
    free(archive->loaded);
    archive->loaded = tab;
    archive->loaded_capacity = cap;
  }
  size_t mask = archive->loaded_capacity - 1;
  size_t slot = (size_t)((key * UINT64_C(11400714819323198485)) >> 32) & mask;
  while (archive->loaded[slot]) {
    if (archive->loaded[slot] == key) return true;
    slot = (slot + 1) & mask;
  }
  archive->loaded[slot] = key;
  ++archive->loaded_count;
  return true;
}
static bool load_archive(Linker *linker, const char *path, const uint8_t *data, size_t size) {
  LinkArchive *archive = realloc(linker->archives, (linker->archive_count + 1) * sizeof(*archive));
  if (!archive) return fail(linker, "out of memory%s%s", "", "");
  linker->archives = archive;
  size_t archive_index = linker->archive_count++;
  archive = &linker->archives[archive_index];
  *archive = (LinkArchive){path, data, size, NULL, 0, 0};
  size_t at = 8;
  while (at <= size && size - at >= 60) {
    const uint8_t *header = data + at;
    size_t member_size = 0;
    size_t body = at + 60;
    if (!parse_ar_decimal(header + 48, 10, &member_size) || member_size > size - body)
      return fail(linker, "'%s' is a malformed archive%s", path, "");
    if (!memcmp(header, "/               ", 16) && member_size >= 4) {
      const uint8_t *index = data + body;
      uint32_t n = (uint32_t)index[0] << 24 | (uint32_t)index[1] << 16 | (uint32_t)index[2] << 8 | index[3];
      if ((uint64_t)n * 4 + 4 > member_size) return fail(linker, "'%s' has a malformed symbol index%s", path, "");
      const char *names = (const char *)index + 4 + (size_t)n * 4, *end = (const char *)index + member_size;
      for (uint32_t k = 0; k < n && names < end; ++k) {
        const uint8_t *p = index + 4 + (size_t)k * 4;
        uint32_t offset = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
        const char *name_end = memchr(names, 0, (size_t)(end - names));
        if (!name_end) break;
        LinkSymbol *symbol = symbol_intern(linker, names);
        if (!symbol) return fail(linker, "out of memory%s%s", "", "");
        if (!symbol->defined && symbol->archive_member < 0) {
          symbol->archive_member = (int64_t)offset;
          symbol->archive = archive_index;
          if (!enqueue_archive_symbol(linker, symbol)) return false;
        }
        names = name_end + 1;
      }
      return true;
    }
    at = body + member_size + (member_size & 1);
  }
  return fail(linker, "'%s' has no symbol index (run ranlib)%s", path, "");
}
static bool load_member(Linker *linker, LinkSymbol *symbol) {
  LinkArchive *archive = &linker->archives[symbol->archive];
  size_t at = (size_t)symbol->archive_member;
  symbol->archive_member = -1;
  if (at > archive->size || archive->size - at < 60)
    return fail(linker, "'%s' has a malformed member offset%s", archive->path, "");
  size_t member_size = 0;
  size_t body = at + 60;
  if (!parse_ar_decimal(archive->data + at + 48, 10, &member_size) || member_size > archive->size - body)
    return fail(linker, "'%s' is a malformed archive%s", archive->path, "");
  const uint8_t *member = archive->data + body;
  /* BSD long names prefix the member body with the name. */
  if (!memcmp(archive->data + at, "#1/", 3)) {
    size_t skip = 0;
    if (!parse_ar_decimal(archive->data + at + 3, 13, &skip) || skip > member_size)
      return fail(linker, "'%s' is a malformed archive%s", archive->path, "");
    member += skip;
    member_size -= skip;
  }
  if (archive_member_seen(archive, at)) return true;
  if (!archive_member_mark(linker, archive, at)) return false;
  return load_object(linker, archive->path, member, member_size);
}
static bool resolve_archives(Linker *linker) {
  size_t head = 0;
  while (head < linker->archive_queue_count) {
    LinkSymbol *symbol = linker->archive_queue[head++];
    if (!symbol || symbol->defined || symbol->shared || !symbol->strong_reference || symbol->archive_member < 0)
      continue;
    if (!load_member(linker, symbol)) return false;
  }
  return true;
}

static int classify(const LinkSection *section) {
  if (!(section->flags & SHF_ALLOC)) return -1;
  if (section->eh_frame) return OUT_EH_FRAME;
  if (section->type == SHT_INIT_ARRAY || section->type == SHT_PREINIT_ARRAY ||
      !strncmp(section->name, ".init_array", 11))
    return OUT_INIT_ARRAY;
  if (section->type == SHT_FINI_ARRAY || !strncmp(section->name, ".fini_array", 11)) return OUT_FINI_ARRAY;
  if (section->flags & SHF_EXEC) return OUT_TEXT;
  if (section->flags & SHF_TLS) return section->type == SHT_NOBITS ? OUT_TBSS : OUT_TDATA;
  if (section->type == SHT_NOBITS) return OUT_BSS;
  if (section->flags & SHF_WRITE)
    return strncmp(section->name, ".data.rel.ro", 12) ? OUT_DATA : OUT_DATA_REL_RO;
  return OUT_RODATA;
}
static bool kept_section(const LinkSection *section) {
  if (section->discarded || section->flags & SHF_EXCLUDE) return false;
  if (section->type == SHT_SYMTAB || section->type == SHT_STRTAB || section->type == SHT_RELA ||
      section->type == SHT_REL || section->type == SHT_GROUP || section->type == SHT_SYMTAB_SHNDX)
    return false;
  if (section->flags & SHF_ALLOC) return section->type == SHT_PROGBITS || section->type == SHT_NOBITS ||
                                         section->type == SHT_INIT_ARRAY || section->type == SHT_FINI_ARRAY ||
                                         section->type == SHT_PREINIT_ARRAY || section->type == SHT_X86_64_UNWIND;
  return !strncmp(section->name, ".debug_", 7);
}

static LinkSection *symbol_section(LinkSymbol *symbol) {
  return symbol && symbol->defined ? symbol->section : NULL;
}
static bool mark(Linker *linker, LinkSection ***stack, size_t *count, size_t *capacity, LinkSection *section) {
  if (!section || section->live || section->discarded || !kept_section(section) || section->eh_frame) return true;
  section->live = true;
  if (!grow((void **)stack, capacity, *count, sizeof(**stack))) return fail(linker, "out of memory%s%s", "", "");
  (*stack)[(*count)++] = section;
  return true;
}
static bool mark_relocations(Linker *linker, LinkSection ***stack, size_t *count, size_t *capacity,
                             LinkSection *section, uint64_t start, uint64_t end) {
  for (size_t i = 0; i < section->rela_count; ++i) {
    LinkRela *rela = &section->relas[i];
    if (rela->offset < start || rela->offset >= end) continue;
    LinkSymbol *symbol = section->object->symbols[rela->symbol];
    if (!symbol) continue;
    if (!mark(linker, stack, count, capacity, symbol_section(symbol))) return false;
  }
  return true;
}
/* Collects .eh_frame records; FDEs for dead code are dropped and the rest
   keep their CIEs, so the output stays a valid unwind table. */
typedef struct {
  uint64_t start, size, new_start, cie;
  bool fde, keep;
} FrameRecord;
static bool frame_records(Linker *linker, LinkSection *section, FrameRecord **out, size_t *out_count) {
  FrameRecord *records = NULL;
  size_t count = 0, capacity = 0;
  for (uint64_t at = 0; at + 4 <= section->size;) {
    uint64_t length = read32(section->data + at);
    if (!length) break;
    if (length == 0xffffffffu || length + 4 > section->size - at) {
      free(records);
      return fail(linker, "'%s' has a malformed .eh_frame%s", section->object->path, "");
    }
    if (!grow((void **)&records, &capacity, count, sizeof(*records))) { free(records); return false; }
    uint32_t id = length >= 4 ? read32(section->data + at + 4) : 0;
    records[count++] = (FrameRecord){at, length + 4, 0, id ? at + 4 - id : 0, id != 0, false};
    at += length + 4;
  }
  *out = records;
  *out_count = count;
  return true;
}
static int compare_rela_offset(const void *a, const void *b) {
  uint64_t x = ((const LinkRela *)a)->offset, y = ((const LinkRela *)b)->offset;
  return (x > y) - (x < y);
}
static void sort_relas_by_offset(LinkSection *section) {
  bool sorted = true;
  for (size_t i = 1; i < section->rela_count; ++i)
    if (section->relas[i].offset < section->relas[i - 1].offset) { sorted = false; break; }
  if (!sorted && section->rela_count > 1)
    qsort(section->relas, section->rela_count, sizeof(LinkRela), compare_rela_offset);
}
static size_t rela_lower_bound(const LinkSection *section, uint64_t offset) {
  size_t lo = 0, hi = section->rela_count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (section->relas[mid].offset < offset) lo = mid + 1;
    else hi = mid;
  }
  return lo;
}
static bool mark_relocations_sorted(Linker *linker, LinkSection ***stack, size_t *count, size_t *capacity,
                                    LinkSection *section, uint64_t start, uint64_t end) {
  for (size_t i = rela_lower_bound(section, start); i < section->rela_count && section->relas[i].offset < end; ++i) {
    LinkSymbol *symbol = section->object->symbols[section->relas[i].symbol];
    if (!symbol) continue;
    if (!mark(linker, stack, count, capacity, symbol_section(symbol))) return false;
  }
  return true;
}
static size_t find_cie(const FrameRecord *records, size_t count, uint64_t cie_start) {
  size_t lo = 0, hi = count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (records[mid].start < cie_start) lo = mid + 1;
    else hi = mid;
  }
  return (lo < count && !records[lo].fde && records[lo].start == cie_start) ? lo : SIZE_MAX;
}
static LinkSection *fde_target(LinkSection *section, const FrameRecord *record) {
  size_t idx = rela_lower_bound(section, record->start + 8);
  if (idx < section->rela_count && section->relas[idx].offset == record->start + 8) {
    LinkSymbol *symbol = section->object->symbols[section->relas[idx].symbol];
    return symbol_section(symbol);
  }
  return NULL;
}
static bool rewrite_frames(Linker *linker, LinkSection *section) {
  sort_relas_by_offset(section);
  FrameRecord *records;
  size_t count;
  if (!frame_records(linker, section, &records, &count)) return false;
  for (size_t i = 0; i < count; ++i) {
    if (!records[i].fde) continue;
    LinkSection *target = fde_target(section, &records[i]);
    records[i].keep = target && target->live;
    if (records[i].keep) {
      size_t cie = find_cie(records, count, records[i].cie);
      if (cie != SIZE_MAX) records[cie].keep = true;
    }
  }
  uint64_t size = 0;
  for (size_t i = 0; i < count; ++i) {
    records[i].new_start = size;
    if (records[i].keep) size += records[i].size;
  }
  uint8_t *data = malloc(size ? size : 1);
  LinkRela *relas = malloc((section->rela_count ? section->rela_count : 1) * sizeof(*relas));
  if (!data || !relas) { free(data); free(relas); free(records); return fail(linker, "out of memory%s%s", "", ""); }
  size_t rela_count = 0, ri = 0;
  for (size_t i = 0; i < count; ++i) {
    FrameRecord *record = &records[i];
    if (!record->keep) continue;
    memcpy(data + record->new_start, section->data + record->start, record->size);
    if (record->fde) {
      size_t cie_idx = find_cie(records, count, record->cie);
      if (cie_idx == SIZE_MAX) { free(data); free(relas); free(records); return fail(linker, "'%s' has an FDE without a CIE%s", section->object->path, ""); }
      write32(data + record->new_start + 4, (uint32_t)(record->new_start + 4 - records[cie_idx].new_start));
    }
    while (ri < section->rela_count && section->relas[ri].offset < record->start) ++ri;
    while (ri < section->rela_count && section->relas[ri].offset < record->start + record->size) {
      LinkRela rela = section->relas[ri++];
      rela.offset = rela.offset - record->start + record->new_start;
      relas[rela_count++] = rela;
    }
  }
  free(records);
  free(section->relas);
  section->owned = data;
  section->data = data;
  section->size = size;
  section->relas = relas;
  section->rela_count = rela_count;
  section->live = size != 0;
  return true;
}
/* Dynamic symbols the output defines: everything visible from a shared
   library, or what an executable's libraries refer back to. */
static bool exported(const Linker *linker, const LinkSymbol *symbol) {
  if (!symbol->defined || (symbol->absolute && !linker->shared_output)) return false;
  if (symbol->visibility != STV_DEFAULT && symbol->visibility != STV_PROTECTED) return false;
  return linker->shared_output || (linker->has_interp && symbol->library_reference);
}
/* The board placement an input section of this name goes to, or -1. */
static int placement_of(const Linker *linker, const char *name) {
  const DynLinkOptions *o = linker->options;
  for (size_t i = 0; o && i < o->placement_count; ++i)
    if (!strcmp(o->placements[i].name, name)) return (int)i;
  return -1;
}
static bool collect_garbage(Linker *linker, const char *entry) {
  LinkSection **stack = NULL;
  size_t count = 0, capacity = 0;
  bool ok = true;
  if (entry) {
    LinkSymbol *start = symbol_find(linker, entry);
    if (!start || !start->defined) return fail(linker, "entry symbol '%s' is undefined%s", entry, "");
    ok = mark(linker, &stack, &count, &capacity, symbol_section(start));
  }
  for (size_t i = 0; ok && i < linker->table_capacity; ++i) {
    LinkSymbol *symbol = linker->table[i];
    if (symbol && exported(linker, symbol)) ok = mark(linker, &stack, &count, &capacity, symbol_section(symbol));
  }
  for (size_t o = 0; ok && o < linker->object_count; ++o) {
    LinkObject *object = linker->objects[o];
    for (size_t i = 1; ok && i < object->section_count; ++i) {
      LinkSection *section = &object->sections[i];
      int kind = classify(section);
      if (kind == OUT_INIT_ARRAY || kind == OUT_FINI_ARRAY || section->flags & SHF_RETAIN ||
          (kind >= 0 && placement_of(linker, section->name) >= 0) || (linker->script && script_kept(linker, section)))
        ok = mark(linker, &stack, &count, &capacity, section);
    }
  }
  /* Personality routines and LSDAs of kept frames are live too. */
  for (size_t o = 0; ok && o < linker->object_count; ++o) {
    LinkObject *object = linker->objects[o];
    for (size_t i = 1; i < object->section_count; ++i) {
      LinkSection *section = &object->sections[i];
      if (section->eh_frame && !section->discarded && (section->flags & SHF_ALLOC))
        sort_relas_by_offset(section);
    }
  }
  for (bool again = true; ok && again;) {
    while (ok && count) {
      LinkSection *section = stack[--count];
      ok = mark_relocations(linker, &stack, &count, &capacity, section, 0, UINT64_MAX);
    }
    for (size_t o = 0; ok && o < linker->object_count; ++o) {
      LinkObject *object = linker->objects[o];
      for (size_t i = 1; ok && i < object->section_count; ++i) {
        LinkSection *section = &object->sections[i];
        if (!section->eh_frame || section->discarded || !(section->flags & SHF_ALLOC)) continue;
        FrameRecord *records;
        size_t record_count;
        if (!(ok = frame_records(linker, section, &records, &record_count))) break;
        for (size_t r = 0; ok && r < record_count; ++r) {
          if (!records[r].fde) continue;
          LinkSection *target = fde_target(section, &records[r]);
          if (!target || !target->live) continue;
          ok = mark_relocations_sorted(linker, &stack, &count, &capacity, section, records[r].start + 12,
                                       records[r].start + records[r].size);
          size_t cie_idx = find_cie(records, record_count, records[r].cie);
          if (ok && cie_idx != SIZE_MAX && !records[cie_idx].keep) {
            records[cie_idx].keep = true;
            ok = mark_relocations_sorted(linker, &stack, &count, &capacity, section, records[cie_idx].start,
                                         records[cie_idx].start + records[cie_idx].size);
          }
        }
        free(records);
      }
    }
    again = count != 0;
  }
  free(stack);
  for (size_t o = 0; ok && o < linker->object_count; ++o) {
    LinkObject *object = linker->objects[o];
    for (size_t i = 1; ok && i < object->section_count; ++i) {
      LinkSection *section = &object->sections[i];
      if (section->eh_frame && !section->discarded && section->flags & SHF_ALLOC) ok = rewrite_frames(linker, section);
      else if (!(section->flags & SHF_ALLOC) && kept_section(section)) section->live = true;
    }
  }
  return ok;
}

static bool add_to_output(Linker *linker, LinkOutput *output, LinkSection *section) {
  if (!grow((void **)&output->sections, &output->capacity, output->count, sizeof(*output->sections)))
    return fail(linker, "out of memory%s%s", "", "");
  output->sections[output->count++] = section;
  if (section->align > output->align) output->align = section->align;
  return true;
}
static bool allocate_commons(Linker *linker) {
  for (size_t i = 0; i < linker->table_capacity; ++i) {
    LinkSymbol *symbol = linker->table[i];
    if (!symbol || !symbol->common) continue;
    LinkSection *section = calloc(1, sizeof(*section));
    if (!section || !grow((void **)&linker->commons, &linker->common_capacity, linker->common_count, sizeof(*linker->commons))) {
      free(section);
      return fail(linker, "out of memory%s%s", "", "");
    }
    linker->commons[linker->common_count++] = section;
    *section = (LinkSection){.name = ".bss", .size = symbol->size, .type = SHT_NOBITS,
                             .align = symbol->common_align ? symbol->common_align : 1,
                             .flags = SHF_ALLOC | SHF_WRITE, .live = true, .output = OUT_BSS};
    symbol->section = section;
    symbol->value = 0;
    symbol->common = false;
  }
  return true;
}
static bool assign_outputs(Linker *linker) {
  static const struct {
    const char *name;
    uint32_t type;
    uint64_t entry_size;
    int link;
  } kinds[OUT_ALLOC_COUNT] = {
    [OUT_INTERP] = {".interp", SHT_PROGBITS, 0, -1},
    [OUT_NOTE] = {".note.android.ident", SHT_NOTE, 0, -1},
    [OUT_HASH] = {".hash", SHT_HASH, 4, OUT_DYNSYM},
    [OUT_DYNSYM] = {".dynsym", SHT_DYNSYM, 24, OUT_DYNSTR},
    [OUT_DYNSTR] = {".dynstr", SHT_STRTAB, 0, -1},
    [OUT_VERSYM] = {".gnu.version", SHT_VERSYM, 2, OUT_DYNSYM},
    [OUT_VERNEED] = {".gnu.version_r", SHT_VERNEED, 0, OUT_DYNSTR},
    [OUT_RELA_DYN] = {".rela.dyn", SHT_RELA, 24, OUT_DYNSYM},
    [OUT_RELA_PLT] = {".rela.plt", SHT_RELA, 24, OUT_DYNSYM},
    [OUT_RODATA] = {".rodata", SHT_PROGBITS, 0, -1},
    [OUT_EH_FRAME] = {".eh_frame", SHT_PROGBITS, 0, -1},
    [OUT_TEXT] = {".text", SHT_PROGBITS, 0, -1},
    [OUT_PLT] = {".plt", SHT_PROGBITS, 16, -1},
    [OUT_DYNAMIC] = {".dynamic", SHT_DYNAMIC, 16, OUT_DYNSTR},
    [OUT_INIT_ARRAY] = {".init_array", SHT_INIT_ARRAY, 8, -1},
    [OUT_FINI_ARRAY] = {".fini_array", SHT_FINI_ARRAY, 8, -1},
    [OUT_DATA_REL_RO] = {".data.rel.ro", SHT_PROGBITS, 0, -1},
    [OUT_GOT] = {".got", SHT_PROGBITS, 8, -1},
    [OUT_DATA] = {".data", SHT_PROGBITS, 0, -1},
    [OUT_TDATA] = {".tdata", SHT_PROGBITS, 0, -1},
    [OUT_TBSS] = {".tbss", SHT_NOBITS, 0, -1},
    [OUT_BSS] = {".bss", SHT_NOBITS, 0, -1},
  };
  for (int k = 0; k < OUT_ALLOC_COUNT; ++k) {
    LinkOutput *output = &linker->outputs[k];
    output->name = (char *)kinds[k].name;
    output->type = kinds[k].type;
    output->entry_size = kinds[k].entry_size;
    output->link = kinds[k].link;
    output->align = 1;
    output->flags = SHF_ALLOC | (k == OUT_TEXT || k == OUT_PLT ? SHF_EXEC : 0) |
                    (k >= OUT_DYNAMIC ? SHF_WRITE : 0) |
                    (k == OUT_TDATA || k == OUT_TBSS ? SHF_TLS : 0);
  }
  linker->outputs[OUT_DYNSYM].info = 1;
  const DynLinkOptions *options = linker->options;
  for (size_t i = 0; options && i < options->placement_count; ++i) {
    const DynLinkPlacement *placement = &options->placements[i];
    if (!grow((void **)&linker->extra, &linker->extra_capacity, linker->extra_count, sizeof(*linker->extra)))
      return fail(linker, "out of memory%s%s", "", "");
    linker->extra[linker->extra_count++] = (LinkOutput){.name = (char *)placement->name, .type = SHT_NOBITS,
      .flags = SHF_ALLOC, .align = placement->align > 1 ? placement->align : 1, .placed = true,
      .before = placement->before, .region_start = placement->region_start, .region_end = placement->region_end};
  }
  for (size_t o = 0; o < linker->object_count; ++o) {
    LinkObject *object = linker->objects[o];
    for (size_t i = 1; i < object->section_count; ++i) {
      LinkSection *section = &object->sections[i];
      if (!section->live) continue;
      if (section->flags & SHF_TLS) {
        if (linker->shared_output || (linker->machine != MACHINE_X86_64 && linker->machine != MACHINE_AARCH64 && linker->machine != MACHINE_RISCV))
          return fail(linker, "'%s' needs TLS outside the supported executable model%s", object->path, "");
        linker->has_tls = true;
      }
      int kind = classify(section);
      int placed = kind >= 0 ? placement_of(linker, section->name) : -1;
      if (placed >= 0) {
        LinkOutput *output = &linker->extra[placed];
        if (section->type != SHT_NOBITS) output->type = SHT_PROGBITS;
        output->flags |= section->flags & (SHF_WRITE | SHF_EXEC);
        section->output = OUT_ALLOC_COUNT + placed;
        if (!add_to_output(linker, output, section)) return false;
        continue;
      }
      if (kind >= 0) {
        section->output = kind;
        if (!add_to_output(linker, &linker->outputs[kind], section)) return false;
        continue;
      }
      size_t e = 0;
      while (e < linker->extra_count && strcmp(linker->extra[e].name, section->name)) ++e;
      if (e == linker->extra_count) {
        if (!grow((void **)&linker->extra, &linker->extra_capacity, linker->extra_count, sizeof(*linker->extra)))
          return fail(linker, "out of memory%s%s", "", "");
        linker->extra[linker->extra_count++] = (LinkOutput){.name = (char *)section->name, .align = 1, .type = SHT_PROGBITS};
      }
      section->output = OUT_ALLOC_COUNT + (int)e;
      if (!add_to_output(linker, &linker->extra[e], section)) return false;
    }
  }
  for (size_t i = 0; i < linker->common_count; ++i)
    if (!add_to_output(linker, &linker->outputs[OUT_BSS], linker->commons[i])) return false;
  if (linker->has_tls) {
    linker->tls_info = (LinkSection){.name = ".rodata", .data = linker->tls_info_data,
        .size = 16, .align = 8, .type = SHT_PROGBITS, .flags = SHF_ALLOC,
        .live = true, .output = OUT_RODATA};
    if (!add_to_output(linker, &linker->outputs[OUT_RODATA], &linker->tls_info)) return false;
  }
  /* A bare-metal RISC-V image starts executing at its first byte (QEMU
     -bios none, a board's reset vector): the input section holding the
     entry symbol goes first. On Arm the vector table is first instead. */
  const char *entry = options ? options->entry : NULL;
  LinkSymbol *start = entry && linker->bare && linker->machine == MACHINE_RISCV ? symbol_find(linker, entry) : NULL;
  LinkOutput *text = &linker->outputs[OUT_TEXT];
  for (size_t i = 1; start && start->defined && i < text->count; ++i)
    if (text->sections[i] == start->section) {
      LinkSection *first = text->sections[i];
      memmove(text->sections + 1, text->sections, i * sizeof(*text->sections));
      text->sections[0] = first;
      break;
    }
  /* An EFI application's entry stub ends the code: 24 bytes on x86-64, one
     branch on AArch64. */
  if (options && options->efi) {
    linker->efi_stub = (LinkSection){.name = ".text", .size = linker->machine == MACHINE_AARCH64 ? 4 : 24, .align = 16,
                                      .type = SHT_PROGBITS,
                                      .flags = SHF_ALLOC | SHF_EXEC, .live = true, .output = OUT_TEXT,
                                      .data = linker->efi_stub_bytes};
    if (!add_to_output(linker, text, &linker->efi_stub)) return false;
  }
  /* A Linux Image header goes ahead of everything, entry included. */
  if (options && options->image_path && !options->efi) {
    linker->image_header = (LinkSection){.name = ".text", .size = 64, .align = 8, .type = SHT_PROGBITS,
                                          .flags = SHF_ALLOC | SHF_EXEC, .live = true, .output = OUT_TEXT,
                                          .data = linker->image_header_bytes};
    if (!add_to_output(linker, text, &linker->image_header)) return false;
    memmove(text->sections + 1, text->sections, (text->count - 1) * sizeof(*text->sections));
    text->sections[0] = &linker->image_header;
    linker->relocatable_image = options->image_relocatable &&
                                (linker->machine == MACHINE_AARCH64 || linker->machine == MACHINE_RISCV);
  }
  /* The board's stack and heap reserved in the image follow .bss. */
  uint64_t sizes[2] = {options ? options->stack_reserve : 0, options ? options->heap_reserve : 0};
  for (int r = 0; r < 2; ++r) {
    if (!sizes[r]) continue;
    linker->reserve[r] = (LinkSection){.name = r ? ".dyn_heap" : ".dyn_stack", .size = sizes[r], .type = SHT_NOBITS,
                                       .align = r ? 4096 : 16, .flags = SHF_ALLOC | SHF_WRITE, .live = true,
                                       .output = OUT_BSS};
    if (!add_to_output(linker, &linker->outputs[OUT_BSS], &linker->reserve[r])) return false;
  }
  return true;
}

/* Dynamic linking: which symbols need GOT slots, PLT entries or copy
   relocations, what the dynamic symbol table holds, and the run-time
   relocations. Sizes are fixed here; contents are written after layout. */
/* Whether the dynamic loader decides what a reference means: imports, and
   in a shared library its own default-visibility definitions, which an
   executable may interpose or copy. */
static bool preemptible(const Linker *linker, const LinkSymbol *symbol) {
  if (symbol->defined)
    return linker->shared_output && symbol->binding != STB_LOCAL && symbol->visibility == STV_DEFAULT &&
           !symbol->absolute;
  /* A hidden reference binds inside this module, even if a dependency exports
     the same name. In particular, runtime unwind boundary references are
     defined by this linker after layout, not imported from another DSO.
     Undefined weak GOT references in dynamic executables (such as exit or
     pthread_create) also emit a dynamic GLOB_DAT relocation so ld.so resolves
     them when libc is loaded directly or transitively, while static binaries
     leave the GOT slot at zero. */
  return symbol->visibility == STV_DEFAULT &&
         (symbol->shared || (linker->has_interp && symbol->got && !symbol->strong_reference) ||
          (linker->shared_output && symbol->referenced));
}
static bool function_like(const LinkSymbol *symbol) {
  return symbol->shared_type == STT_FUNC || symbol->shared_type == STT_GNU_IFUNC;
}
static bool add_symbol(Linker *linker, LinkSymbol ***list, size_t *count, size_t *capacity, LinkSymbol *symbol,
                       uint32_t *slot) {
  if (*slot) return true;
  if (!grow((void **)list, capacity, *count, sizeof(**list))) return fail(linker, "out of memory%s%s", "", "");
  (*list)[(*count)++] = symbol;
  *slot = (uint32_t)*count;
  return true;
}
static bool add_relocation(Linker *linker, LinkSection *section, uint64_t offset, uint32_t type,
                           LinkSymbol *symbol, uint64_t addend) {
  if (!grow((void **)&linker->relocations, &linker->relocation_capacity, linker->relocation_count,
            sizeof(*linker->relocations)))
    return fail(linker, "out of memory%s%s", "", "");
  linker->relocations[linker->relocation_count++] = (DynamicRelocation){section, offset, addend, type, symbol};
  return true;
}
static bool add_dynsym(Linker *linker, LinkSymbol *symbol) {
  return add_symbol(linker, &linker->dynsyms, &linker->dynsym_count, &linker->dynsym_capacity, symbol,
                    &symbol->dynsym);
}
static uint32_t dynstr_add(Linker *linker, const char *text) {
  size_t length = strlen(text) + 1;
  while (linker->dynstr_size + length > linker->dynstr_capacity) {
    size_t next = linker->dynstr_capacity ? linker->dynstr_capacity * 2 : 1024;
    uint8_t *grown = realloc(linker->dynstr, next);
    if (!grown) return UINT32_MAX;
    linker->dynstr = grown;
    linker->dynstr_capacity = next;
  }
  memcpy(linker->dynstr + linker->dynstr_size, text, length);
  linker->dynstr_size += length;
  return (uint32_t)(linker->dynstr_size - length);
}
static uint32_t elf_hash(const char *name) {
  uint32_t hash = 0;
  for (; *name; ++name) {
    hash = (hash << 4) + (uint8_t)*name;
    uint32_t high = hash & 0xf0000000u;
    if (high) hash ^= high >> 24;
    hash &= ~high;
  }
  return hash;
}
static bool synthetic(Linker *linker, int kind, uint64_t size, uint64_t align) {
  LinkSection *section = &linker->synthetic[kind];
  *section = (LinkSection){.name = linker->outputs[kind].name, .size = size, .align = align,
                           .type = linker->outputs[kind].type, .flags = linker->outputs[kind].flags,
                           .live = true, .output = kind};
  if (size) {
    section->owned = calloc(1, size);
    if (!section->owned) return fail(linker, "out of memory%s%s", "", "");
    section->data = section->owned;
  }
  return add_to_output(linker, &linker->outputs[kind], section);
}
static bool plan_dynamic(Linker *linker) {
  for (size_t o = 0; o < linker->object_count; ++o) {
    LinkObject *object = linker->objects[o];
    for (size_t i = 1; i < object->section_count; ++i) {
      LinkSection *section = &object->sections[i];
      if (!section->live) continue;
      for (size_t r = 0; r < section->rela_count; ++r) {
        LinkRela *rela = &section->relas[r];
        LinkSymbol *symbol = object->symbols[rela->symbol];
        if (!symbol) continue;
        SymbolUse use = symbol_use(linker, rela->type);
        if (linker->machine == MACHINE_X86_64 && rela->type == R_X86_64_TLSLD && !linker->tls_index.size) {
          if (!linker->has_tls || linker->shared_output)
            return fail(linker, "unsupported TLS local-dynamic use in '%s'%s", object->path, "");
          /* The main executable owns TLS module 1. __tls_get_addr accepts
             this (module, offset) pair for every local-dynamic access. */
          write64(linker->tls_index_data, 1);
          linker->tls_index = (LinkSection){.name = ".got", .data = linker->tls_index_data,
              .size = 16, .align = 8, .type = SHT_PROGBITS, .flags = SHF_ALLOC | SHF_WRITE,
              .live = true, .output = OUT_GOT};
          if (!add_to_output(linker, &linker->outputs[OUT_GOT], &linker->tls_index)) return false;
        }
        if (use == USE_GOT) {
          if (!add_symbol(linker, &linker->got_symbols, &linker->got_count, &linker->got_capacity, symbol, &symbol->got))
            return false;
          continue;
        }
        if (!(section->flags & SHF_ALLOC)) continue;
        bool direct = use == USE_WORD || use == USE_ABSOLUTE || use == USE_ADDRESS;
        if (preemptible(linker, symbol)) {
          if (use == USE_CALL) {
            if (!add_symbol(linker, &linker->plt_symbols, &linker->plt_count, &linker->plt_capacity, symbol, &symbol->plt))
              return false;
          } else if (linker->shared_output) {
            if (use != USE_WORD)
              return fail(linker, "'%s' cannot refer to '%s' this way in a shared library; recompile with -fPIC",
                          object->path, symbol->name);
            if (!(section->flags & SHF_WRITE))
              return fail(linker, "'%s' has a text relocation for '%s' in a shared library; recompile with -fPIC",
                          object->path, symbol->name);
            if (!add_relocation(linker, section, rela->offset, linker->word_type, symbol, rela->addend)) return false;
          } else if (linker->pie && use == USE_ABSOLUTE) {
            return fail(linker, "'%s' uses absolute addressing for '%s' in a position-independent executable; recompile with -fPIE or link with --no-pie",
                        object->path, symbol->name);
          } else if (linker->pie && use == USE_WORD) {
            if (!(section->flags & SHF_WRITE))
              return fail(linker, "'%s' has a text relocation for '%s' in a position-independent executable; recompile with -fPIE or link with --no-pie",
                          object->path, symbol->name);
            if (!add_relocation(linker, section, rela->offset, linker->word_type, symbol, rela->addend)) return false;
          } else if (direct && function_like(symbol)) {
            /* The PLT entry stands in as the function's address. */
            symbol->canonical = true;
            if (!add_symbol(linker, &linker->plt_symbols, &linker->plt_count, &linker->plt_capacity, symbol, &symbol->plt))
              return false;
          } else if (direct) {
            /* Data the executable addresses directly is copied into .bss. */
            LinkSection *copy = calloc(1, sizeof(*copy));
            if (!copy || !grow((void **)&linker->copies, &linker->copy_capacity, linker->copy_count, sizeof(*linker->copies))) {
              free(copy);
              return fail(linker, "out of memory%s%s", "", "");
            }
            linker->copies[linker->copy_count++] = copy;
            uint64_t align = 1;
            while (align < 64 && !(symbol->shared_value & align)) align <<= 1;
            *copy = (LinkSection){.name = ".bss", .size = symbol->shared_size, .type = SHT_NOBITS, .align = align,
                                  .flags = SHF_ALLOC | SHF_WRITE, .live = true, .output = OUT_BSS};
            if (!add_to_output(linker, &linker->outputs[OUT_BSS], copy) ||
                !add_relocation(linker, copy, 0, linker->copy_type, symbol, 0))
              return false;
            symbol->defined = true;
            symbol->section = copy;
            symbol->value = 0;
            symbol->size = symbol->shared_size;
            symbol->type = symbol->shared_type;
            symbol->binding = STB_GLOBAL;
            symbol->copied = true;
            symbol->shared->used = true;
            if (!add_dynsym(linker, symbol)) return false;
          }
          continue;
        }
        if ((linker->shared_output || linker->pie) && (use == USE_WORD || use == USE_ABSOLUTE) && symbol->defined && !symbol->absolute) {
          if (use != USE_WORD)
            return fail(linker, linker->shared_output
                                    ? "'%s' uses absolute addressing for '%s' in a shared library; recompile with -fPIC"
                                    : "'%s' uses absolute addressing for '%s' in a position-independent executable; recompile with -fPIE or link with --no-pie",
                        object->path, symbol->name);
          if (!(section->flags & SHF_WRITE))
            return fail(linker, linker->shared_output
                                    ? "'%s' has a text relocation for '%s' in a shared library; recompile with -fPIC"
                                    : "'%s' has a text relocation for '%s' in a position-independent executable; recompile with -fPIE or link with --no-pie",
                        object->path, symbol->name);
          if (!add_relocation(linker, section, rela->offset, linker->relative_type, symbol, rela->addend)) return false;
        }
      }
    }
  }
  /* PLT slots follow the GOT. They bind with JUMP_SLOT, which never resolves
     to an executable's own canonical PLT entry. */
  linker->lazy_plt = linker->shared_output && linker->machine == MACHINE_X86_64 && linker->plt_count;
  size_t slots = linker->got_count + linker->plt_count + (linker->lazy_plt ? 3 : 0);
  if (slots) {
    linker->got = (LinkSection){.name = ".got", .size = slots * 8, .align = 8, .type = SHT_PROGBITS,
                                .flags = SHF_ALLOC | SHF_WRITE, .live = true, .output = OUT_GOT};
    if (!add_to_output(linker, &linker->outputs[OUT_GOT], &linker->got)) return false;
  }
  if (!linker->dynamic) return true;
  /* GOT slots of imports are bound at load time; position-independent
     output also rebases slots of its own definitions. */
  for (size_t i = 0; i < linker->got_count; ++i) {
    LinkSymbol *symbol = linker->got_symbols[i];
    bool ok = true;
    if (preemptible(linker, symbol)) {
      ok = add_relocation(linker, &linker->got, i * 8, linker->glob_dat_type, symbol, 0) && add_dynsym(linker, symbol);
    } else if ((linker->shared_output || linker->pie) && symbol->defined && !symbol->absolute) {
      ok = add_relocation(linker, &linker->got, i * 8, linker->relative_type, symbol, 0);
    }
    if (!ok) return false;
  }
  for (size_t i = 0; i < linker->plt_count; ++i) {
    LinkSymbol *symbol = linker->plt_symbols[i];
    if ((!linker->lazy_plt && !add_relocation(linker, &linker->got, (linker->got_count + i) * 8, linker->jump_slot_type, symbol, 0)) ||
        !add_dynsym(linker, symbol))
      return false;
  }
  for (size_t i = 0; i < linker->relocation_count; ++i)
    if (linker->relocations[i].type == linker->word_type && !add_dynsym(linker, linker->relocations[i].symbol))
      return false;
  for (size_t i = 0; i < linker->table_capacity; ++i) {
    LinkSymbol *symbol = linker->table[i];
    if (symbol && exported(linker, symbol) && (!symbol->section || symbol->section->live) && !add_dynsym(linker, symbol))
      return false;
  }
  /* Strings, needed libraries and symbol versions. */
  if (dynstr_add(linker, "") == UINT32_MAX) return fail(linker, "out of memory%s%s", "", "");
  for (size_t i = 0; i < linker->dynsym_count; ++i) {
    LinkSymbol *symbol = linker->dynsyms[i];
    if (!symbol->defined && symbol->shared) symbol->shared->used = true;
    symbol->dynstr = dynstr_add(linker, symbol->name);
    if (symbol->dynstr == UINT32_MAX) return fail(linker, "out of memory%s%s", "", "");
  }
  if (linker->soname) {
    linker->soname_string = dynstr_add(linker, linker->soname);
    if (linker->soname_string == UINT32_MAX) return fail(linker, "out of memory%s%s", "", "");
  }
  if (linker->runpath) {
    linker->runpath_string = dynstr_add(linker, linker->runpath);
    if (linker->runpath_string == UINT32_MAX) return fail(linker, "out of memory%s%s", "", "");
  }
  size_t needed = 0;
  for (size_t i = 0; i < linker->shared_count; ++i) {
    LinkShared *library = linker->shareds[i];
    if (library->as_needed && !library->used) continue;
    library->used = true;
    library->name_string = dynstr_add(linker, library->soname ? library->soname : library->path);
    if (library->name_string == UINT32_MAX) return fail(linker, "out of memory%s%s", "", "");
    ++needed;
  }
  for (size_t i = 0; i < linker->dynsym_count; ++i) {
    LinkSymbol *symbol = linker->dynsyms[i];
    symbol->version = 1;
    bool imported = symbol->shared && (!symbol->defined || symbol->copied);
    if (!imported || !symbol->shared_version) continue;
    size_t n = 0;
    while (n < linker->need_count &&
           (linker->needs[n].library != symbol->shared || strcmp(linker->needs[n].version, symbol->shared_version)))
      ++n;
    if (n == linker->need_count) {
      if (!grow((void **)&linker->needs, &linker->need_capacity, linker->need_count, sizeof(*linker->needs)))
        return fail(linker, "out of memory%s%s", "", "");
      linker->needs[n].library = symbol->shared;
      linker->needs[n].version = symbol->shared_version;
      linker->needs[n].string = dynstr_add(linker, symbol->shared_version);
      if (linker->needs[n].string == UINT32_MAX) return fail(linker, "out of memory%s%s", "", "");
      ++linker->need_count;
    }
    symbol->version = (uint16_t)(n + 2);
  }
  size_t libraries = 0;
  for (size_t i = 0; i < linker->shared_count; ++i) {
    bool any = false;
    for (size_t n = 0; n < linker->need_count; ++n) any |= linker->needs[n].library == linker->shareds[i];
    libraries += any;
  }
  /* Place RELATIVE relocations first so DT_RELACOUNT describes a contiguous prefix. */
  linker->relative_count = 0;
  for (size_t i = 0; i < linker->relocation_count; ++i) {
    if (linker->relocations[i].type == linker->relative_type) {
      if (i != linker->relative_count) {
        DynamicRelocation tmp = linker->relocations[i];
        linker->relocations[i] = linker->relocations[linker->relative_count];
        linker->relocations[linker->relative_count] = tmp;
      }
      ++linker->relative_count;
    }
  }
  size_t symbols = linker->dynsym_count + 1;
  linker->dynamic_entries = needed + (linker->has_interp ? 1 : 0) + (linker->soname ? 1 : 0) +
                            (linker->runpath ? 1 : 0) +
                            (linker->outputs[OUT_INIT_ARRAY].count ? 2 : 0) +
                            (linker->outputs[OUT_FINI_ARRAY].count ? 2 : 0) +
                            5 + 3 + (linker->relative_count ? 1 : 0) +
                            (linker->need_count ? 3 : 0) +
                            (linker->lazy_plt ? 4 : 2) + 1;
  bool ok = (!linker->has_interp || synthetic(linker, OUT_INTERP, strlen(linker->interpreter) + 1, 1)) &&
            synthetic(linker, OUT_HASH, 4 * (2 + 2 * (uint64_t)symbols), 4) &&
            synthetic(linker, OUT_DYNSYM, 24 * (uint64_t)symbols, 8) &&
            synthetic(linker, OUT_DYNSTR, linker->dynstr_size, 1) &&
            (!linker->need_count || (synthetic(linker, OUT_VERSYM, 2 * (uint64_t)symbols, 2) &&
                                     synthetic(linker, OUT_VERNEED, 16 * (uint64_t)(libraries + linker->need_count), 4))) &&
            synthetic(linker, OUT_RELA_DYN, 24 * (uint64_t)linker->relocation_count, 8) &&
            (!linker->lazy_plt || synthetic(linker, OUT_RELA_PLT, 24 * (uint64_t)linker->plt_count, 8)) &&
            (!linker->plt_count || synthetic(linker, OUT_PLT, 16 * ((uint64_t)linker->plt_count + (linker->lazy_plt ? 1 : 0)), 16)) &&
            synthetic(linker, OUT_DYNAMIC, 16 * (uint64_t)linker->dynamic_entries, 8);
  if (ok) {
    linker->outputs[OUT_VERNEED].info = (uint32_t)libraries;
    memcpy(linker->synthetic[OUT_DYNSTR].owned, linker->dynstr, linker->dynstr_size);
  }
  return ok;
}

/* Segments: headers and read-only data, then code, then writable data with
   zero-fill. Each starts on a page so it can carry its own permissions.
   Data that is constant after relocation (.data.rel.ro) joins the read-only
   segment when nothing relocates at load time. Otherwise it leads the
   writable segment, ends on a page boundary, and PT_GNU_RELRO tells the
   loader to make it read-only once relocations are applied. */
typedef struct {
  uint64_t offset, address, file_size, memory_size, load_address;
  uint32_t flags;
} Segment;
static void place(LinkOutput *output, uint64_t *offset, uint64_t delta, bool allocated) {
  *offset = align_up(*offset, output->align);
  output->file_offset = *offset;
  output->address = allocated ? delta + *offset : 0;
  uint64_t size = 0;
  for (size_t i = 0; i < output->count; ++i) {
    LinkSection *section = output->sections[i];
    size = align_up(size, section->align);
    section->offset = size;
    section->address = output->address + size;
    size += section->size;
  }
  output->size = size;
  if (output->type != SHT_NOBITS) *offset += size;
}
/* As lld does, segments are contiguous in the file; each starts on a fresh
   page in memory at an address congruent to its file offset. */
static bool relro(const Linker *linker) {
  return linker->dynamic;
}
static size_t layout(Linker *linker, Segment *segments, uint64_t header_size) {
  static const int groups[3][2] = {{OUT_INTERP, OUT_EH_FRAME}, {OUT_TEXT, OUT_PLT}, {OUT_DYNAMIC, OUT_TDATA}};
  static const uint32_t flags[3] = {4, 5, 6};
  if (linker->outputs[OUT_TBSS].align > linker->outputs[OUT_TDATA].align)
    linker->outputs[OUT_TDATA].align = linker->outputs[OUT_TBSS].align;
  /* Bare-metal images start executing at the load address, so code comes
     first there and the file headers are not loaded. */
  static const int orders[2][3] = {{0, 1, 2}, {1, 0, 2}};
  uint64_t offset = header_size, end = linker->base, page = linker->page;
  size_t count = 0;
  /* A board's sections placed before the image start at the base; the
     image's own segments follow on the next page. */
  uint64_t base = linker->base;
  for (size_t e = 0; linker->bare && e < linker->extra_count; ++e) {
    LinkOutput *output = &linker->extra[e];
    if (!output->placed || !output->before || !output->count) continue;
    uint64_t align = output->align > page ? output->align : page;
    offset = align_up(offset, align);
    uint64_t address = align_up(base, output->align), start = offset;
    place(output, &offset, address - start, true);
    uint32_t flags = 4 | (output->flags & SHF_WRITE ? 2 : 0) | (output->flags & SHF_EXEC ? 1 : 0);
    segments[count++] = (Segment){start, address, output->type == SHT_NOBITS ? 0 : offset - start,
                                  output->size, address, flags};
    base = align_up(address + output->size, page);
  }
  end = base;
  size_t first = count;
  for (int i = 0; i < 3; ++i) {
    int g = orders[linker->bare][i];
    bool any = g == 0 && !linker->bare;
    for (int k = groups[g][0]; k <= groups[g][1]; ++k) any |= linker->outputs[k].count != 0;
    if (g == 0 && !linker->dynamic) any |= linker->outputs[OUT_DATA_REL_RO].count != 0;
    if (g == 2) any |= linker->outputs[OUT_BSS].count != 0 || linker->outputs[OUT_TBSS].count != 0;
    if (!any) continue;
    uint64_t start = g ? offset : 0;
    uint64_t address = g ? align_up(end, page) + (offset & (page - 1)) : linker->base;
    if (linker->bare && count == first) {
      offset = start = align_up(offset, page);
      address = base;
    } else if (linker->bare && linker->efi_stub.size) {
      /* PE sections start on pages, in the file as in memory. */
      offset = start = align_up(offset, page);
      address = align_up(end, page);
    } else if (linker->bare) {
      start = offset;
      address = align_up(end, page) + (offset & (page - 1));
    }
    uint64_t load_address = address;
    if (linker->bare && linker->data_base && g == 2) {
      offset = start = align_up(offset, page);
      load_address = align_up(end, page);
      address = linker->data_base;
    }
    uint64_t delta = address - start;
    int relro_end = linker->lazy_plt ? OUT_DATA_REL_RO : OUT_GOT;
    for (int k = groups[g][0]; k <= groups[g][1]; ++k) {
      if (k == OUT_DATA_REL_RO && !linker->dynamic) continue;
      place(&linker->outputs[k], &offset, delta, true);
      if (k == relro_end && relro(linker)) {
        linker->relro_offset = start;
        linker->relro_address = address;
        offset = align_up(offset, page);
        linker->relro_size = offset - start;
      }
    }
    if (g == 0 && !linker->dynamic) {
      place(&linker->outputs[OUT_DATA_REL_RO], &offset, delta, true);
      linker->outputs[OUT_DATA_REL_RO].flags &= ~(uint64_t)SHF_WRITE;
    }
    uint64_t file_end = offset, memory_end = offset;
    if (g == 2) {
      uint64_t tls_end = offset;
      place(&linker->outputs[OUT_TBSS], &tls_end, delta, true);
      if (!linker->outputs[OUT_TDATA].count && linker->outputs[OUT_TBSS].count) {
        linker->outputs[OUT_TDATA].address = linker->outputs[OUT_TBSS].address;
        linker->outputs[OUT_TDATA].file_offset = linker->outputs[OUT_TBSS].file_offset;
      }
      uint64_t bss = offset;
      place(&linker->outputs[OUT_BSS], &bss, delta, true);
      memory_end = bss + linker->outputs[OUT_BSS].size;
    }
    segments[count++] = (Segment){start, address, file_end - start, memory_end - start, load_address, flags[g]};
    end = address + (memory_end - start);
  }
  /* Board placements, each its own segment: in the image's region after
     everything above, or at the next free address of another region. */
  uint64_t image_top = end;
  for (size_t e = 0; e < linker->extra_count; ++e) {
    LinkOutput *output = &linker->extra[e];
    if (!output->placed || output->before || !output->count) continue;
    uint64_t align = output->align > page ? output->align : page;
    uint64_t cursor = output->region_start ? output->region_start : image_top;
    for (size_t k = 0; k < e; ++k)
      if (linker->extra[k].placed && !linker->extra[k].before && linker->extra[k].count &&
          linker->extra[k].region_start == output->region_start &&
          linker->extra[k].address + linker->extra[k].size > cursor)
        cursor = linker->extra[k].address + linker->extra[k].size;
    offset = align_up(offset, align);
    uint64_t address = align_up(cursor, align), start = offset;
    place(output, &offset, address - start, true);
    uint64_t memory_end = output->address + output->size;
    uint32_t flags = 4 | (output->flags & SHF_WRITE ? 2 : 0) | (output->flags & SHF_EXEC ? 1 : 0);
    segments[count++] = (Segment){start, address, output->type == SHT_NOBITS ? 0 : offset - start,
                                  memory_end - address, address, flags};
    if (!output->region_start && memory_end > image_top) image_top = memory_end;
  }
  linker->image_top = image_top;
  for (size_t e = 0; e < linker->extra_count; ++e)
    if (!linker->extra[e].placed) place(&linker->extra[e], &offset, 0, false);
  return count;
}

/* Start of .plt for the link in progress; links run one at a time. */
static uint64_t plt_address;
static uint64_t symbol_address(const LinkSymbol *symbol) {
  if (!symbol->defined) return symbol->plt ? plt_address + (uint64_t)(symbol->plt - 1) * 16 : 0;
  if (symbol->absolute || !symbol->section) return symbol->value;
  return symbol->section->address + symbol->value;
}
static void tls_layout(const Linker *linker, uint64_t *start_out, uint64_t *memsz_out, uint64_t *align_out) {
  const LinkOutput *data = &linker->outputs[OUT_TDATA], *bss = &linker->outputs[OUT_TBSS];
  uint64_t align = data->align > bss->align ? data->align : bss->align;
  if (align < 1) align = 1;
  uint64_t start = data->count ? data->address : bss->address;
  uint64_t end = bss->count ? bss->address + bss->size : data->address + data->size;
  uint64_t memsz = end > start ? align_up(end - start, align) : 0;
  if (start_out) *start_out = start;
  if (memsz_out) *memsz_out = memsz;
  if (align_out) *align_out = align;
}
static void define_linker_symbols(Linker *linker, Segment *segments, size_t segment_count) {
  const LinkOutput *init = &linker->outputs[OUT_INIT_ARRAY], *fini = &linker->outputs[OUT_FINI_ARRAY];
  const LinkOutput *bss = &linker->outputs[OUT_BSS], *text = &linker->outputs[OUT_TEXT];
  const LinkOutput *tdata = &linker->outputs[OUT_TDATA];
  uint64_t tls_start = 0, tls_memsz = 0, tls_align = 0;
  if (linker->has_tls) tls_layout(linker, &tls_start, &tls_memsz, &tls_align);
  static const Segment empty_segment = {0};
  const Segment *last = segment_count ? &segments[segment_count - 1] : &empty_segment;
  struct { const char *name; uint64_t value; bool override_weak; } defined[] = {
    {"__ehdr_start", linker->base, false}, {"__executable_start", linker->base, false},
    {"_DYNAMIC", linker->outputs[OUT_DYNAMIC].address, false},
    {"__init_array_start", init->address, false}, {"__init_array_end", init->address + init->size, false},
    {"__preinit_array_start", init->address, false}, {"__preinit_array_end", init->address, false},
    {"__fini_array_start", fini->address, false}, {"__fini_array_end", fini->address + fini->size, false},
    {"_etext", text->address + text->size, false}, {"etext", text->address + text->size, false},
    {"__data_start", last->address, false}, {"__data_load", last->load_address, false},
    {"__bss_start", bss->address, false}, {"_edata", last->address + last->file_size, false},
    {"edata", last->address + last->file_size, false},
    {"_end", linker->reserve_start ? linker->reserve_start : last->address + last->memory_size, false},
    {"end", linker->reserve_start ? linker->reserve_start : last->address + last->memory_size, false},
  };
  for (size_t i = 0; i < sizeof(defined) / sizeof(*defined); ++i) {
    LinkSymbol *symbol = symbol_find(linker, defined[i].name);
    if (!symbol || (symbol->defined && !(defined[i].override_weak && symbol->binding == STB_WEAK))) continue;
    symbol->defined = symbol->absolute = true;
    symbol->binding = STB_GLOBAL;
    symbol->value = defined[i].value;
  }
  if (linker->has_tls) {
    uint64_t eff_align = tls_align < 16 ? 16 : tls_align;
    write64(linker->tls_info_data, tls_memsz);
    write64(linker->tls_info_data + 8, eff_align);
    LinkSymbol *s_start = symbol_find(linker, "__dyn_tdata_start");
    if (s_start && (!s_start->defined || s_start->binding == STB_WEAK)) {
      s_start->defined = s_start->absolute = true;
      s_start->section = NULL;
      s_start->binding = STB_GLOBAL;
      s_start->value = tls_start;
    }
    LinkSymbol *s_end = symbol_find(linker, "__dyn_tdata_end");
    if (s_end && (!s_end->defined || s_end->binding == STB_WEAK)) {
      s_end->defined = s_end->absolute = true;
      s_end->section = NULL;
      s_end->binding = STB_GLOBAL;
      s_end->value = tls_start + tdata->size;
    }
    LinkSymbol *s_memsz = symbol_find(linker, "__dyn_tls_memsz");
    if (s_memsz && (!s_memsz->defined || s_memsz->binding == STB_WEAK)) {
      s_memsz->defined = true;
      s_memsz->absolute = false;
      s_memsz->section = &linker->tls_info;
      s_memsz->binding = STB_GLOBAL;
      s_memsz->value = 0;
    }
    LinkSymbol *s_align = symbol_find(linker, "__dyn_tls_align");
    if (s_align && (!s_align->defined || s_align->binding == STB_WEAK)) {
      s_align->defined = true;
      s_align->absolute = false;
      s_align->section = &linker->tls_info;
      s_align->binding = STB_GLOBAL;
      s_align->value = 8;
    }
  }
}

/* The board's symbols: values it gives, and the stack and heap the link
   placed, unless an input defines them. They are in the symbol table even
   when nothing refers to them, for debuggers and checks. */
static void define_absolute(Linker *linker, const char *name, uint64_t value) {
  LinkSymbol *symbol = symbol_intern(linker, name);
  if (!symbol || symbol->defined) return;
  symbol->binding = STB_GLOBAL;
  symbol->defined = symbol->absolute = true;
  symbol->value = value;
}
static bool define_board_symbols(Linker *linker) {
  const DynLinkOptions *o = linker->options;
  /* The offset of a Linux Image's relocation table (write_output), 0 in
     every other image, linker scripts' included. */
  if (linker->machine == MACHINE_AARCH64 || linker->machine == MACHINE_RISCV)
    define_absolute(linker, "__dyn_image_relocations", 0);
  if (!o) return true;
  for (size_t i = 0; i < o->value_count; ++i) define_absolute(linker, o->values[i].name, o->values[i].value);
  /* 1 when the board's heap is found at boot (heap.boot), set by a value. */
  define_absolute(linker, "__dyn_heap_boot", 0);
  /* The image's last byte, placed sections and reservations included: the
     start of the memory a boot-time heap may use. */
  define_absolute(linker, "__dyn_image_end", align_up(linker->image_top, 16));
  if (o->stack_reserve) {
    uint64_t bottom = linker->reserve[0].address;
    define_absolute(linker, "__dyn_stack_bottom", bottom);
    define_absolute(linker, "__dyn_stack_top", bottom + o->stack_reserve);
    define_absolute(linker, "__dyn_stack_limit", bottom + 4096);
  }
  if (o->heap_empty) {
    define_absolute(linker, "__dyn_heap_start", align_up(linker->image_top, 16));
    define_absolute(linker, "__dyn_heap_end", align_up(linker->image_top, 16));
  } else if (o->heap_reserve) {
    define_absolute(linker, "__dyn_heap_start", linker->reserve[1].address);
    define_absolute(linker, "__dyn_heap_end", linker->reserve[1].address + o->heap_reserve);
  } else if (o->heap_after_image) {
    uint64_t start = align_up(linker->image_top, 4096), end = o->heap_limit;
    if (start > end) return fail(linker, "the image leaves no room for the board's heap%s%s", "", "");
    if (o->heap_max && end - start > o->heap_max) end = start + o->heap_max;
    define_absolute(linker, "__dyn_heap_start", start);
    define_absolute(linker, "__dyn_heap_end", end);
  }
  return true;
}

/* An EFI application moves: each 64-bit address of the image itself is a
   PE base relocation. Addresses outside it (absolute values) stay. */
static bool efi_fixup(Linker *linker, uint64_t place, uint64_t value) {
  if (value < linker->base || value > linker->image_top) return true;
  if (!grow((void **)&linker->efi_fixups, &linker->efi_fixup_capacity, linker->efi_fixup_count, sizeof(uint64_t)))
    return fail(linker, "out of memory%s%s", "", "");
  linker->efi_fixups[linker->efi_fixup_count++] = place;
  return true;
}
/* AArch64 instruction fields. */
static bool fits_signed(int64_t value, int bits) {
  return value >= -((int64_t)1 << (bits - 1)) && value < ((int64_t)1 << (bits - 1));
}
static void set_bits(uint8_t *at, uint32_t mask, int shift, uint64_t value) {
  write32(at, (read32(at) & ~(mask << shift)) | ((uint32_t)value & mask) << shift);
}
static void set_adr(uint8_t *at, uint64_t immediate) {
  set_bits(at, 3, 29, immediate);
  set_bits(at, 0x7ffff, 5, immediate >> 2);
}
static uint64_t page_of(uint64_t address) { return address & ~0xfffull; }
/* lld's relaxations of adjacent pairs naming one symbol with no addend:
   adrp+add becomes nop+adr when the target is within 1 MiB, and adrp+ldr of
   a GOT slot for a local symbol becomes adrp+add. */
static bool relax_aarch64(Linker *linker, LinkSection *section, size_t i, uint8_t *out) {
  if (i + 1 >= section->rela_count) return false;
  LinkRela *first = &section->relas[i], *second = &section->relas[i + 1];
  LinkSymbol *symbol = section->object->symbols[first->symbol];
  if (!symbol || first->symbol != second->symbol || second->offset != first->offset + 4 ||
      section->size < 8 || first->offset > section->size - 8 ||
      first->addend || second->addend || !symbol->defined || symbol->absolute || preemptible(linker, symbol) ||
      symbol->type == STT_GNU_IFUNC)
    return false;
  uint8_t *at = out + first->offset;
  uint32_t adrp = read32(at), next = read32(at + 4), rd = adrp & 31;
  if ((adrp & 0x9f000000u) != 0x90000000u) return false;
  uint64_t place = section->address + first->offset, target = symbol_address(symbol) + first->addend;
  if (first->type == R_AARCH64_ADR_GOT_PAGE && second->type == R_AARCH64_LD64_GOT_LO12_NC) {
    if ((next & 0xffc00000u) != 0xf9400000u || (next & 31) != rd || ((next >> 5) & 31) != rd || first->addend) return false;
    if (!fits_signed((int64_t)(page_of(target) - page_of(place)), 33)) return false;
    set_adr(at, (page_of(target) - page_of(place)) >> 12);
    write32(at + 4, 0x91000000u | (uint32_t)(target & 0xfff) << 10 | rd << 5 | rd);
    next = read32(at + 4);
  } else if (!(first->type == R_AARCH64_ADR_PREL_PG_HI21 && second->type == R_AARCH64_ADD_ABS_LO12_NC)) {
    return false;
  } else if ((next & 0xffc00000u) != 0x91000000u || (next & 31) != rd || ((next >> 5) & 31) != rd) {
    return false;
  }
  int64_t delta = (int64_t)(target - (place + 4));
  if (fits_signed(delta, 21)) {
    write32(at, 0xd503201fu);
    write32(at + 4, 0x10000000u | rd);
    set_adr(at + 4, (uint64_t)delta);
  } else {
    set_adr(at, (page_of(target) - page_of(place)) >> 12);
    set_bits(at + 4, 0xfff, 10, target);
  }
  return true;
}
static bool relocate_aarch64(Linker *linker, LinkSection *section, LinkRela *rela, LinkSymbol *symbol, uint8_t *at,
                             uint64_t value, bool debug) {
  uint64_t place = section->address + rela->offset, target = value + rela->addend;
  uint64_t got = symbol && symbol->got ? linker->got.address + (uint64_t)(symbol->got - 1) * 8 : 0;
  int64_t relative = (int64_t)(target - place);
  bool ok = true;
  int width = rela->type == R_AARCH64_ABS64 || rela->type == R_AARCH64_PREL64 ? 8
              : rela->type == R_AARCH64_ABS16 || rela->type == R_AARCH64_PREL16 ? 2 : 4;
  if ((uint64_t)width > section->size || rela->offset > section->size - (uint64_t)width)
    return fail(linker, "relocation outside its section in '%s'%s", section->object->path, "");
  switch (rela->type) {
  case 0: case R_AARCH64_NONE: return true;
  case R_AARCH64_ABS64:
    if ((linker->relocatable_image || linker->efi_stub.size) && !debug && !efi_fixup(linker, place, target)) return false;
    write64(at, target);
    return true;
  case R_AARCH64_PREL64: write64(at, (uint64_t)relative); return true;
  case R_AARCH64_ABS32:
    if ((linker->relocatable_image || linker->efi_stub.size) && !debug && target >= linker->base &&
        target <= linker->image_top)
      return fail(linker, linker->efi_stub.size ? "an EFI application is relocated: '%s' takes a 32-bit absolute address of %s"
                                                : "a Linux Image relocates itself: '%s' takes a 32-bit absolute address of %s",
                  section->object->path, symbol ? symbol->name : "the image");
    ok = fits_signed((int64_t)target, 32) || target <= UINT32_MAX;
    write32(at, (uint32_t)target);
    break;
  case R_AARCH64_PREL32:
    ok = fits_signed(relative, 32) || (uint64_t)relative <= UINT32_MAX;
    write32(at, (uint32_t)relative);
    break;
  case R_AARCH64_ABS16: ok = fits_signed((int64_t)target, 16) || target <= 0xffff; write16(at, (uint16_t)target); break;
  case R_AARCH64_PREL16: ok = fits_signed(relative, 16); write16(at, (uint16_t)relative); break;
  case R_AARCH64_ADR_PREL_PG_HI21: case R_AARCH64_ADR_PREL_PG_HI21_NC: {
    int64_t pages = (int64_t)(page_of(target) - page_of(place));
    ok = rela->type == R_AARCH64_ADR_PREL_PG_HI21_NC || fits_signed(pages, 33);
    set_adr(at, (uint64_t)pages >> 12);
    break;
  }
  case R_AARCH64_ADR_PREL_LO21: ok = fits_signed(relative, 21); set_adr(at, (uint64_t)relative); break;
  case R_AARCH64_ADD_ABS_LO12_NC: set_bits(at, 0xfff, 10, target); break;
  case R_AARCH64_LDST8_ABS_LO12_NC: set_bits(at, 0xfff, 10, target & 0xfff); break;
  case R_AARCH64_LDST16_ABS_LO12_NC: set_bits(at, 0xfff, 10, (target & 0xfff) >> 1); break;
  case R_AARCH64_LDST32_ABS_LO12_NC: set_bits(at, 0xfff, 10, (target & 0xfff) >> 2); break;
  case R_AARCH64_LDST64_ABS_LO12_NC: set_bits(at, 0xfff, 10, (target & 0xfff) >> 3); break;
  case R_AARCH64_LDST128_ABS_LO12_NC: set_bits(at, 0xfff, 10, (target & 0xfff) >> 4); break;
  case R_AARCH64_CALL26: case R_AARCH64_JUMP26:
    if (symbol && symbol->plt) relative = (int64_t)(plt_address + (uint64_t)(symbol->plt - 1) * 16 + rela->addend - place);
    /* A branch to an absent weak function falls through, as with lld. */
    else if (symbol && !symbol->defined) relative = 4;
    ok = (relative & 3) == 0 && fits_signed(relative, 28);
    set_bits(at, 0x3ffffff, 0, (uint64_t)relative >> 2);
    break;
  case R_AARCH64_CONDBR19: case R_AARCH64_LD_PREL_LO19:
    ok = (relative & 3) == 0 && fits_signed(relative, 21);
    set_bits(at, 0x7ffff, 5, (uint64_t)relative >> 2);
    break;
  case R_AARCH64_TSTBR14: ok = (relative & 3) == 0 && fits_signed(relative, 16); set_bits(at, 0x3fff, 5, (uint64_t)relative >> 2); break;
  case R_AARCH64_ADR_GOT_PAGE: {
    int64_t pages = (int64_t)(page_of(got) - page_of(place));
    ok = fits_signed(pages, 33);
    set_adr(at, (uint64_t)pages >> 12);
    break;
  }
  case R_AARCH64_LD64_GOT_LO12_NC: set_bits(at, 0xfff, 10, (got & 0xfff) >> 3); break;
  case R_AARCH64_TLSLE_ADD_TPREL_HI12: case R_AARCH64_TLSLE_ADD_TPREL_LO12_NC: {
    if (!symbol || symbol->type != STT_TLS) return fail(linker, "invalid TLS offset in '%s'%s", section->object->path, "");
    uint64_t tls_start = 0, tls_align = 16;
    tls_layout(linker, &tls_start, NULL, &tls_align);
    uint64_t tcb = align_up(16, tls_align);
    uint64_t tprel = tcb + (value - tls_start) + rela->addend;
    if (rela->type == R_AARCH64_TLSLE_ADD_TPREL_HI12) {
      ok = tprel < (1ull << 24);
      set_bits(at, 0xfff, 10, (tprel >> 12) & 0xfff);
    } else {
      set_bits(at, 0xfff, 10, tprel & 0xfff);
    }
    break;
  }
  default:
    if (rela->type >= R_AARCH64_MOVW_UABS_G0 && rela->type <= R_AARCH64_MOVW_UABS_G3) {
      if ((linker->relocatable_image || linker->efi_stub.size) && !debug && target >= linker->base &&
          target <= linker->image_top)
        return fail(linker, linker->efi_stub.size
                                ? "an EFI application is relocated: '%s' builds an absolute address of %s with movz/movk"
                                : "a Linux Image relocates itself: '%s' builds an absolute address of %s with movz/movk",
                    section->object->path, symbol ? symbol->name : "the image");
      set_bits(at, 0xffff, 5, target >> (16 * ((rela->type - R_AARCH64_MOVW_UABS_G0) / 2)));
      break;
    }
    char type[32];
    snprintf(type, sizeof(type), "%u", rela->type);
    return fail(linker, "unsupported relocation type %s in '%s'", type, section->object->path);
  }
  if (!ok && !debug)
    return fail(linker, "relocation to '%s' out of range in '%s'", symbol ? symbol->name : "?", section->object->path);
  return true;
}
static bool relocate_riscv(Linker *linker, LinkSection *section, const LinkRela *rela,
                           LinkSymbol *symbol, uint8_t *at, uint64_t value, bool debug) {
  uint32_t type = rela->type;
  if (type == R_RISCV_NONE || type == R_RISCV_RELAX) return true;
  unsigned width = type == R_RISCV_64 || type == R_RISCV_CALL || type == R_RISCV_CALL_PLT ||
                   type == R_RISCV_ADD64 || type == R_RISCV_SUB64 ? 8 : 4;
  if (type == R_RISCV_ADD8 || type == R_RISCV_SUB8 || type == R_RISCV_SET8 || type == R_RISCV_SET6 || type == R_RISCV_SUB6) width = 1;
  if (type == R_RISCV_ADD16 || type == R_RISCV_SUB16 || type == R_RISCV_SET16) width = 2;
  if (rela->offset > section->size || width > section->size - rela->offset)
    return fail(linker, "relocation outside its section in '%s'%s", section->object->path, "");
  uint64_t target = value + rela->addend;
  int64_t relative = (int64_t)(target - (section->address + rela->offset));
  /* A Linux Image that relocates itself lists its 64-bit addresses and
     cannot have the image's address in an instruction or a 32-bit word. */
  if (linker->relocatable_image && !debug) {
    if (type == R_RISCV_64 && !efi_fixup(linker, section->address + rela->offset, target)) return false;
    if ((type == R_RISCV_32 || type == R_RISCV_HI20 || type == R_RISCV_LO12_I || type == R_RISCV_LO12_S) &&
        target >= linker->base && target <= linker->image_top)
      return fail(linker, "a Linux Image relocates itself: '%s' takes an absolute address of %s (lui or a 32-bit word)",
                  section->object->path, symbol ? symbol->name : "the image");
  }
  if ((type == R_RISCV_CALL || type == R_RISCV_CALL_PLT || type == R_RISCV_JAL) && symbol && symbol->plt)
    relative = (int64_t)(plt_address + (uint64_t)(symbol->plt - 1) * 16 + rela->addend - (section->address + rela->offset));
  if (type == R_RISCV_PCREL_LO12_I || type == R_RISCV_PCREL_LO12_S) {
    if (rela->addend) return fail(linker, "nonzero RISC-V LO12 addend in '%s'%s", section->object->path, "");
    /* LO12 names a local label at its matching HI20, not the target symbol. */
    LinkSection *high_section = symbol_section(symbol);
    const LinkRela *high = NULL;
    if (high_section) for (size_t i = 0; i < high_section->rela_count; ++i) {
      const LinkRela *candidate = &high_section->relas[i];
      if (candidate->offset == symbol->value &&
          (candidate->type == R_RISCV_PCREL_HI20 || candidate->type == R_RISCV_GOT_HI20)) { high = candidate; break; }
    }
    if (!high) return fail(linker, "missing RISC-V HI20 pair in '%s'%s", section->object->path, "");
    LinkSymbol *destination = high_section->object->symbols[high->symbol];
    if (!destination || (high->type == R_RISCV_GOT_HI20 && !destination->got))
      return fail(linker, "invalid RISC-V HI20 target in '%s'%s", section->object->path, "");
    uint64_t address = high->type == R_RISCV_GOT_HI20
        ? linker->got.address + (uint64_t)(destination->got - 1) * 8 : symbol_address(destination);
    relative = (int64_t)(address + high->addend - (high_section->address + high->offset));
  } else if (type == R_RISCV_GOT_HI20) {
    if (!symbol || !symbol->got) return fail(linker, "invalid RISC-V GOT target in '%s'%s", section->object->path, "");
    relative = (int64_t)(linker->got.address + (uint64_t)(symbol->got - 1) * 8 + rela->addend - (section->address + rela->offset));
  }
  switch (type) {
  case R_RISCV_64: write64(at, target); return true;
  case R_RISCV_32: if (!debug && target > UINT32_MAX) break; write32(at, (uint32_t)target); return true;
  case R_RISCV_32_PCREL: if (!debug && !fits_signed(relative, 32)) break; write32(at, (uint32_t)relative); return true;
  case R_RISCV_HI20: relative = (int64_t)target; /* fall through */
  case R_RISCV_PCREL_HI20: case R_RISCV_GOT_HI20:
    if (relative > INT64_MAX - 0x800 || !fits_signed((relative + 0x800) >> 12, 20)) break;
    write32(at, (read32(at) & 0xfff) | ((uint32_t)(relative + 0x800) & 0xfffff000)); return true;
  case R_RISCV_LO12_I: relative = (int64_t)target; /* fall through */
  case R_RISCV_PCREL_LO12_I:
    write32(at, (read32(at) & 0xfffff) | (uint32_t)relative << 20); return true;
  case R_RISCV_LO12_S: relative = (int64_t)target; /* fall through */
  case R_RISCV_PCREL_LO12_S:
    write32(at, (read32(at) & 0x01fff07f) | ((uint32_t)relative & 0xfe0) << 20 | ((uint32_t)relative & 31) << 7); return true;
  case R_RISCV_CALL: case R_RISCV_CALL_PLT:
    if (relative > INT64_MAX - 0x800 || !fits_signed((relative + 0x800) >> 12, 20)) break;
    write32(at, (read32(at) & 0xfff) | ((uint32_t)(relative + 0x800) & 0xfffff000));
    write32(at + 4, (read32(at + 4) & 0xfffff) | (uint32_t)relative << 20); return true;
  case R_RISCV_JAL:
    if ((relative & 1) || !fits_signed(relative, 21)) break;
    write32(at, (read32(at) & 0xfff) | ((uint32_t)relative & 0x100000) << 11 |
            ((uint32_t)relative & 0x7fe) << 20 | ((uint32_t)relative & 0x800) << 9 | ((uint32_t)relative & 0xff000)); return true;
  case R_RISCV_BRANCH:
    if ((relative & 1) || !fits_signed(relative, 13)) break;
    write32(at, (read32(at) & 0x01fff07f) | ((uint32_t)relative & 0x1000) << 19 |
            ((uint32_t)relative & 0x7e0) << 20 | ((uint32_t)relative & 0x1e) << 7 | ((uint32_t)relative & 0x800) >> 4); return true;
  case R_RISCV_ADD8: *at += (uint8_t)target; return true;
  case R_RISCV_ADD16: write16(at, (uint16_t)(read16(at) + target)); return true;
  case R_RISCV_ADD32: write32(at, (uint32_t)(read32(at) + target)); return true;
  case R_RISCV_ADD64: write64(at, read64(at) + target); return true;
  case R_RISCV_SUB8: *at -= (uint8_t)target; return true;
  case R_RISCV_SUB16: write16(at, (uint16_t)(read16(at) - target)); return true;
  case R_RISCV_SUB32: write32(at, (uint32_t)(read32(at) - target)); return true;
  case R_RISCV_SUB64: write64(at, read64(at) - target); return true;
  case R_RISCV_SET6: *at = (*at & 0xc0) | (target & 0x3f); return true;
  case R_RISCV_SUB6: *at = (*at & 0xc0) | ((*at - target) & 0x3f); return true;
  case R_RISCV_SET8: *at = (uint8_t)target; return true;
  case R_RISCV_SET16: write16(at, (uint16_t)target); return true;
  case R_RISCV_SET32: write32(at, (uint32_t)target); return true;
  case R_RISCV_TPREL_ADD: return true;
  case R_RISCV_TPREL_HI20: case R_RISCV_TPREL_LO12_I: case R_RISCV_TPREL_LO12_S: {
    if (!symbol || symbol->type != STT_TLS) return fail(linker, "invalid TLS offset in '%s'%s", section->object->path, "");
    uint64_t tls_start = 0;
    tls_layout(linker, &tls_start, NULL, NULL);
    int64_t tprel = (int64_t)((value - tls_start) + rela->addend);
    if (type == R_RISCV_TPREL_HI20) {
      if (tprel > INT64_MAX - 0x800 || !fits_signed((tprel + 0x800) >> 12, 20)) break;
      write32(at, (read32(at) & 0xfff) | ((uint32_t)(tprel + 0x800) & 0xfffff000));
    } else if (type == R_RISCV_TPREL_LO12_I) {
      write32(at, (read32(at) & 0xfffff) | (uint32_t)tprel << 20);
    } else {
      write32(at, (read32(at) & 0x01fff07f) | ((uint32_t)tprel & 0xfe0) << 20 | ((uint32_t)tprel & 31) << 7);
    }
    return true;
  }
  default: {
    char number[32]; snprintf(number, sizeof(number), "%u", type);
    return fail(linker, "unsupported RISC-V relocation %s in '%s'", number, section->object->path);
  }
  }
  return fail(linker, "relocation to '%s' out of range in '%s'", symbol ? symbol->name : "?", section->object->path);
}
/* Thumb: code addresses carry bit 0 (T) wherever they are taken, and every
   function is Thumb, so T is set for any target in an executable section. */
static void thumb_immediate16(uint8_t *at, uint32_t value) {
  uint16_t first = read16(at), second = read16(at + 2);
  first = (uint16_t)((first & 0xfbf0) | ((value >> 12) & 15) | ((value >> 11) & 1) << 10);
  second = (uint16_t)((second & 0x8f00) | ((value >> 8) & 7) << 12 | (value & 0xff));
  write16(at, first); write16(at + 2, second);
}
static bool relocate_arm(Linker *linker, LinkSection *section, const LinkRela *rela,
                         LinkSymbol *symbol, uint8_t *at, uint64_t value, bool debug) {
  uint32_t type = rela->type;
  if (type == R_ARM_NONE || type == R_ARM_V4BX) return true;
  if (rela->offset > section->size || 4 > section->size - rela->offset)
    return fail(linker, "relocation outside its section in '%s'%s", section->object->path, "");
  LinkSection *target_section = symbol ? symbol_section(symbol) : NULL;
  uint64_t thumb = target_section && (target_section->flags & SHF_EXEC) ? 1 : 0;
  /* Debug ranges describe instruction addresses, not callable pointers. */
  uint64_t target = debug && thumb ? (value + rela->addend) & ~UINT64_C(1)
                                   : (value + rela->addend) | thumb;
  int64_t relative = (int64_t)(target - (section->address + rela->offset));
  switch (type) {
  case R_ARM_ABS32: case R_ARM_TARGET1:
    if (!debug && target > UINT32_MAX) break;
    write32(at, (uint32_t)target); return true;
  case R_ARM_REL32: write32(at, (uint32_t)relative); return true;
  case R_ARM_THM_MOVW_ABS_NC: thumb_immediate16(at, (uint32_t)target & 0xffff); return true;
  case R_ARM_THM_MOVT_ABS: thumb_immediate16(at, (uint32_t)(target >> 16) & 0xffff); return true;
  case R_ARM_THM_CALL: case R_ARM_THM_JUMP24: {
    /* BL and B.W: the offset is from the instruction plus four. */
    relative -= 4;
    if (!thumb || !fits_signed(relative, 25)) break;
    uint32_t u = (uint32_t)relative, sign = (u >> 24) & 1;
    uint32_t j1 = (~(u >> 23) ^ sign) & 1, j2 = (~(u >> 22) ^ sign) & 1;
    write16(at, (uint16_t)(0xf000 | sign << 10 | ((u >> 12) & 0x3ff)));
    write16(at + 2, (uint16_t)((read16(at + 2) & 0xd000) | j1 << 13 | j2 << 11 | ((u >> 1) & 0x7ff)));
    return true;
  }
  default: {
    char number[32]; snprintf(number, sizeof(number), "%u", type);
    return fail(linker, "unsupported Arm relocation %s in '%s'", number, section->object->path);
  }
  }
  return fail(linker, "relocation to '%s' out of range in '%s'", symbol ? symbol->name : "?", section->object->path);
}
static bool relocate(Linker *linker, LinkSection *section, uint8_t *out) {
  LinkObject *object = section->object;
  bool debug = !(section->flags & SHF_ALLOC);
  bool arm = linker->machine == MACHINE_AARCH64;
  for (size_t i = 0; i < section->rela_count; ++i) {
    LinkRela *rela = &section->relas[i];
    LinkSymbol *symbol = object->symbols[rela->symbol];
    uint8_t *at = out + rela->offset;
    uint64_t place = section->address + rela->offset, addend = rela->addend;
    uint64_t value = 0;
    bool dead = false;
    if (symbol) {
      LinkSection *target = symbol_section(symbol);
      dead = symbol->defined && target && !target->live;
      if (!symbol->defined && !symbol->shared && !linker->shared_output && symbol->strong_reference && !debug)
        return fail(linker, "undefined symbol '%s' (referenced from %s)", symbol->name, object->path);
      value = symbol_address(symbol);
    }
    if (dead && debug) {
      /* Point descriptions of discarded code at nothing, as lld does. */
      bool ranges = !strcmp(section->name, ".debug_ranges") || !strcmp(section->name, ".debug_loc");
      if (rela->type == linker->word_type) {
        if (8 > section->size || rela->offset > section->size - 8)
          return fail(linker, "relocation outside its section in '%s'%s", object->path, "");
        write64(at, ranges ? 1 : 0);
      } else if (rela->type == (linker->machine == MACHINE_RISCV ? R_RISCV_32 : linker->machine == MACHINE_ARM ? R_ARM_ABS32 : arm ? R_AARCH64_ABS32 : R_X86_64_32)) {
        if (4 > section->size || rela->offset > section->size - 4)
          return fail(linker, "relocation outside its section in '%s'%s", object->path, "");
        write32(at, 0);
      }
      continue;
    }
    if (linker->machine == MACHINE_ARM) {
      if (!relocate_arm(linker, section, rela, symbol, at, value, debug)) return false;
      continue;
    }
    if (dead) return fail(linker, "'%s' references discarded section of '%s'", object->path, symbol->name);
    if (linker->machine == MACHINE_RISCV) {
      if (!relocate_riscv(linker, section, rela, symbol, at, value, debug)) return false;
      continue;
    }
    if (arm) {
      if (!debug && relax_aarch64(linker, section, i, out)) {
        ++i;
        continue;
      }
      if (!relocate_aarch64(linker, section, rela, symbol, at, value, debug)) return false;
      continue;
    }
    uint64_t result;
    int width;
    bool is_signed = true;
    switch (rela->type) {
    case R_X86_64_NONE: continue;
    case R_X86_64_TLSLD:
      result = linker->tls_index.address + addend - place; width = 32; break;
    case R_X86_64_DTPOFF32: case R_X86_64_DTPOFF64:
      if (!symbol || symbol->type != STT_TLS) return fail(linker, "invalid TLS offset in '%s'%s", object->path, "");
      result = value - linker->outputs[OUT_TDATA].address + addend;
      width = rela->type == R_X86_64_DTPOFF64 ? 64 : 32; break;
    case R_X86_64_TPOFF32: case R_X86_64_TPOFF64: {
      if (!symbol || symbol->type != STT_TLS) return fail(linker, "invalid TLS offset in '%s'%s", object->path, "");
      uint64_t start = 0, size = 0;
      tls_layout(linker, &start, &size, NULL);
      result = value - start - size + addend;
      width = rela->type == R_X86_64_TPOFF64 ? 64 : 32; break;
    }
    case R_X86_64_64:
      result = value + addend;
      width = 64;
      if (linker->efi_stub.size && !debug && !efi_fixup(linker, place, result)) return false;
      break;
    case R_X86_64_32: case R_X86_64_32S:
      result = value + addend;
      width = 32;
      is_signed = rela->type == R_X86_64_32S;
      if (linker->efi_stub.size && !debug && result >= linker->base && result <= linker->image_top)
        return fail(linker, "an EFI application is relocated: '%s' takes a 32-bit absolute address of %s", object->path,
                    symbol ? symbol->name : "the image");
      break;
    case R_X86_64_PLT32:
      if (symbol && symbol->plt) value = plt_address + (uint64_t)(symbol->plt - 1) * 16;
      result = value + addend - place;
      width = 32;
      break;
    case R_X86_64_PC32: result = value + addend - place; width = 32; break;
    case R_X86_64_PC64: result = value + addend - place; width = 64; break;
    case R_X86_64_SIZE32: result = (symbol ? symbol->size : 0) + addend; width = 32; is_signed = false; break;
    case R_X86_64_SIZE64: result = (symbol ? symbol->size : 0) + addend; width = 64; break;
    case R_X86_64_GOTPCREL: case R_X86_64_GOTPCRELX: case R_X86_64_REX_GOTPCRELX:
      if (!symbol) return fail(linker, "missing GOT relocation symbol in '%s'%s", object->path, "");
      /* A load of a defined symbol's address becomes lea, as lld does. */
      if (rela->type != R_X86_64_GOTPCREL && symbol->defined && !symbol->absolute && !preemptible(linker, symbol) &&
          rela->offset >= 2 && at[-2] == 0x8b) {
        at[-2] = 0x8d;
        result = value + addend - place;
        width = 32;
        break;
      }
      if (!symbol->got) return fail(linker, "missing GOT slot for '%s' in '%s'", symbol->name, object->path);
      result = linker->got.address + (uint64_t)(symbol->got - 1) * 8 + addend - place;
      width = 32;
      break;
    default: {
      char type[32];
      snprintf(type, sizeof(type), "%u", rela->type);
      return fail(linker, "unsupported relocation type %s in '%s'", type, object->path);
    }
    }
    if ((uint64_t)(width / 8) > section->size || rela->offset > section->size - (uint64_t)(width / 8))
      return fail(linker, "relocation outside its section in '%s'%s", object->path, "");
    if (width == 64) { write64(at, result); continue; }
    bool fits = is_signed ? (int64_t)result == (int64_t)(int32_t)(uint32_t)result : result <= UINT32_MAX;
    if (!fits && !debug)
      return fail(linker, "relocation to '%s' out of range in '%s'", symbol ? symbol->name : "?", object->path);
    write32(at, (uint32_t)result);
  }
  return true;
}

/* A symbol table lets debuggers and profilers name code without DWARF. */
typedef struct {
  uint8_t *data;
  size_t size, capacity;
} Bytes;
static bool bytes_append(Bytes *bytes, const void *data, size_t size) {
  while (bytes->size + size > bytes->capacity) {
    size_t next = bytes->capacity ? bytes->capacity * 2 : 4096;
    uint8_t *grown = realloc(bytes->data, next);
    if (!grown) return false;
    bytes->data = grown;
    bytes->capacity = next;
  }
  memcpy(bytes->data + bytes->size, data, size);
  bytes->size += size;
  return true;
}
static uint16_t output_index(Linker *linker, const LinkSymbol *symbol) {
  if (symbol->absolute || !symbol->section) return SHN_ABS;
  int output = symbol->section->output;
  if (output < 0) return SHN_UNDEF;
  return (uint16_t)(output < OUT_ALLOC_COUNT ? linker->outputs[output].header_index
                                             : linker->extra[output - OUT_ALLOC_COUNT].header_index);
}
static bool symbol_entry(Linker *linker, Bytes *symbols, Bytes *names, const LinkSymbol *symbol, bool global) {
  uint8_t entry[24] = {0};
  write32(entry, (uint32_t)names->size);
  entry[4] = (uint8_t)((global ? symbol->binding : STB_LOCAL) << 4 | symbol->type);
  write16(entry + 6, output_index(linker, symbol));
  write64(entry + 8, symbol_address(symbol) - (symbol->type == STT_TLS ? linker->outputs[OUT_TDATA].address : 0));
  write64(entry + 16, symbol->size);
  return bytes_append(names, symbol->name, strlen(symbol->name) + 1) && bytes_append(symbols, entry, 24);
}
/* Set by dyn_link_elf for the link in progress; links run one at a time. */
static const Linker *listing_linker;
static bool placed_output(const LinkSection *section) {
  return listing_linker && listing_linker->extra[section->output - OUT_ALLOC_COUNT].placed;
}
static bool listed(const LinkSymbol *symbol) {
  if (!symbol->defined || !symbol->name[0]) return false;
  if (symbol->type != STT_FUNC && symbol->type != STT_OBJECT && symbol->type != STT_NOTYPE && symbol->type != STT_TLS) return false;
  if (symbol->section && (!symbol->section->live || symbol->section->output < 0 ||
                          (symbol->section->output >= OUT_ALLOC_COUNT && !placed_output(symbol->section))))
    return false;
  return symbol->name[0] != '.';
}
static bool build_symtab(Linker *linker, Bytes *symbols, Bytes *names, uint32_t *first_global) {
  uint8_t zero[24] = {0};
  if (!bytes_append(symbols, zero, 24) || !bytes_append(names, "", 1)) return false;
  for (size_t o = 0; o < linker->object_count; ++o) {
    LinkObject *object = linker->objects[o];
    for (size_t i = 1; i < object->symbol_count; ++i) {
      LinkSymbol *symbol = object->symbols[i];
      if (symbol && symbol == &object->locals[i] && listed(symbol) &&
          !symbol_entry(linker, symbols, names, symbol, false))
        return false;
    }
  }
  for (size_t i = 0; i < linker->table_capacity; ++i) {
    LinkSymbol *symbol = linker->table[i];
    if (symbol && symbol->visibility == STV_HIDDEN && listed(symbol) &&
        (linker->bare || !symbol->absolute) && !symbol_entry(linker, symbols, names, symbol, false))
      return false;
  }
  *first_global = (uint32_t)(symbols->size / 24);
  for (size_t i = 0; i < linker->table_capacity; ++i) {
    LinkSymbol *symbol = linker->table[i];
    if (symbol && symbol->visibility != STV_HIDDEN && listed(symbol) &&
        (linker->bare || !symbol->absolute) && !symbol_entry(linker, symbols, names, symbol, true))
      return false;
  }
  return true;
}

/* With a sample profile, order code by its call graph the way lld does by
   default (cache-directed sort): profiled sections first in layout order, then
   the rest in input order. */
typedef struct {
  LinkSection *from, *to;
  uint64_t weight;
} SectionEdge;
static bool order_text(Linker *linker, DynLinkLayout layout) {
  LinkOutput *text = &linker->outputs[OUT_TEXT];
  SectionEdge *edges = NULL;
  size_t edge_count = 0, edge_capacity = 0;
  bool ok = true;
  for (size_t o = 0; ok && o < linker->object_count; ++o) {
    LinkObject *object = linker->objects[o];
    for (size_t i = 0; ok && i < object->profile_count; ++i) {
      LinkSymbol *from = object->symbols[object->profile[i].from], *to = object->symbols[object->profile[i].to];
      LinkSection *a = from ? symbol_section(from) : NULL, *b = to ? symbol_section(to) : NULL;
      if (!a || !b) continue;
      size_t k = 0;
      while (k < edge_count && (edges[k].from != a || edges[k].to != b)) ++k;
      if (k == edge_count) {
        if (!(ok = grow((void **)&edges, &edge_capacity, edge_count, sizeof(*edges)))) break;
        edges[edge_count++] = (SectionEdge){a, b, 0};
      }
      edges[k].weight += object->profile[i].weight;
    }
  }
  LinkSection **nodes = NULL;
  uint64_t *sizes = NULL, *counts = NULL, *offsets = NULL, *order = NULL;
  DynLinkEdge *calls = NULL;
  size_t node_count = 0, call_count = 0;
  if (ok && edge_count) {
    nodes = calloc(edge_count * 2, sizeof(*nodes));
    sizes = calloc(edge_count * 2, sizeof(*sizes));
    counts = calloc(edge_count * 2, sizeof(*counts));
    order = calloc(edge_count * 2, sizeof(*order));
    offsets = calloc(edge_count, sizeof(*offsets));
    calls = calloc(edge_count, sizeof(*calls));
    ok = nodes && sizes && counts && order && offsets && calls;
  }
  for (size_t k = 0; ok && k < edge_count; ++k) {
    SectionEdge *edge = &edges[k];
    bool same = edge->from->live && edge->to->live && edge->from->output == edge->to->output;
    if (!same || !edge->weight) continue;
    size_t ends[2];
    LinkSection *pair[2] = {edge->from, edge->to};
    for (int e = 0; e < 2; ++e) {
      size_t n = 0;
      while (n < node_count && nodes[n] != pair[e]) ++n;
      if (n == node_count) {
        nodes[node_count] = pair[e];
        sizes[node_count] = pair[e]->size;
        counts[node_count++] = 0;
      }
      ends[e] = n;
    }
    if (ends[0] == ends[1]) continue;
    calls[call_count] = (DynLinkEdge){ends[0], ends[1], edge->weight};
    offsets[call_count++] = (sizes[ends[0]] + 1) / 2;
    counts[ends[1]] += edge->weight;
  }
  if (ok && node_count && nodes[0]->output == OUT_TEXT) {
    ok = layout(sizes, counts, node_count, calls, offsets, call_count, order);
    if (ok) {
      LinkSection **sorted = malloc(text->count * sizeof(*sorted));
      ok = sorted != NULL;
      size_t at = 0;
      for (size_t n = 0; ok && n < node_count; ++n)
        if (order[n] < node_count && nodes[order[n]]->output == OUT_TEXT) sorted[at++] = nodes[order[n]];
      for (size_t i = 0; ok && i < text->count; ++i) {
        size_t n = 0;
        while (n < node_count && nodes[n] != text->sections[i]) ++n;
        if (n == node_count) sorted[at++] = text->sections[i];
      }
      if (ok && at == text->count) memcpy(text->sections, sorted, at * sizeof(*sorted));
      free(sorted);
    }
  }
  free(edges); free(nodes); free(sizes); free(counts); free(offsets); free(order); free(calls);
  return ok || fail(linker, "call-graph ordering failed%s%s", "", "");
}
/* Writes .interp, .hash, .dynsym, versions, .rela.dyn, .plt and .dynamic
   once addresses and section indexes are final. */
static uint16_t output_index(Linker *linker, const LinkSymbol *symbol);
static void fill_dynamic(Linker *linker) {
  LinkSection *section = &linker->synthetic[OUT_INTERP];
  if (section->owned) memcpy(section->owned, linker->interpreter, strlen(linker->interpreter) + 1);
  size_t symbols = linker->dynsym_count + 1;
  uint8_t *dynsym = linker->synthetic[OUT_DYNSYM].owned;
  for (size_t i = 0; i < linker->dynsym_count; ++i) {
    LinkSymbol *symbol = linker->dynsyms[i];
    uint8_t *entry = dynsym + (i + 1) * 24;
    uint8_t binding = symbol->defined ? (symbol->binding == STB_WEAK ? STB_WEAK : STB_GLOBAL)
                                      : (symbol->strong_reference || symbol->shared ? STB_GLOBAL : STB_WEAK);
    uint8_t type = symbol->defined ? symbol->type : symbol->shared_type == STT_GNU_IFUNC ? STT_FUNC : symbol->shared_type;
    write32(entry, symbol->dynstr);
    entry[4] = (uint8_t)(binding << 4 | type);
    entry[5] = symbol->defined ? symbol->visibility : 0;
    write16(entry + 6, symbol->defined ? output_index(linker, symbol) : SHN_UNDEF);
    write64(entry + 8, symbol->defined || symbol->canonical ? symbol_address(symbol) - (symbol->type == STT_TLS ? linker->outputs[OUT_TDATA].address : 0) : 0);
    write64(entry + 16, symbol->defined ? symbol->size : 0);
  }
  /* SysV hash: one bucket per symbol. */
  uint8_t *hash = linker->synthetic[OUT_HASH].owned;
  write32(hash, (uint32_t)symbols);
  write32(hash + 4, (uint32_t)symbols);
  for (size_t i = 0; i < linker->dynsym_count; ++i) {
    uint32_t bucket = elf_hash(linker->dynsyms[i]->name) % (uint32_t)symbols;
    uint8_t *head = hash + 8 + bucket * 4;
    write32(hash + 8 + (symbols + i + 1) * 4, read32(head));
    write32(head, (uint32_t)(i + 1));
  }
  if (linker->need_count) {
    uint8_t *versions = linker->synthetic[OUT_VERSYM].owned;
    for (size_t i = 0; i < linker->dynsym_count; ++i) write16(versions + (i + 1) * 2, linker->dynsyms[i]->version);
    uint8_t *need = linker->synthetic[OUT_VERNEED].owned, *previous = NULL;
    for (size_t l = 0; l < linker->shared_count; ++l) {
      LinkShared *library = linker->shareds[l];
      uint16_t count = 0;
      for (size_t n = 0; n < linker->need_count; ++n) count += linker->needs[n].library == library;
      if (!count) continue;
      if (previous) write32(previous + 12, (uint32_t)(need - previous));
      write16(need, 1);
      write16(need + 2, count);
      write32(need + 4, library->name_string);
      write32(need + 8, 16);
      uint8_t *aux = need + 16, *last = NULL;
      for (size_t n = 0; n < linker->need_count; ++n) {
        if (linker->needs[n].library != library) continue;
        if (last) write32(last + 12, 16);
        write32(aux, elf_hash(linker->needs[n].version));
        write16(aux + 6, (uint16_t)(n + 2));
        write32(aux + 8, linker->needs[n].string);
        last = aux;
        aux += 16;
      }
      previous = need;
      need = aux;
    }
  }
  uint8_t *rela = linker->synthetic[OUT_RELA_DYN].owned;
  for (size_t i = 0; i < linker->relocation_count; ++i) {
    DynamicRelocation *relocation = &linker->relocations[i];
    uint8_t *entry = rela + i * 24;
    bool relative = relocation->type == linker->relative_type;
    write64(entry, relocation->section->address + relocation->offset);
    write64(entry + 8, (uint64_t)(relative ? 0 : relocation->symbol->dynsym) << 32 | relocation->type);
    write64(entry + 16, relative ? symbol_address(relocation->symbol) + relocation->addend : relocation->addend);
  }
  /* Each PLT entry jumps through its GOT slot. x86-64: jmp *slot(%rip),
     then traps. AArch64: adrp x16, slot; ldr x17, [x16, :lo12:slot];
     add x16, x16, :lo12:slot; br x17. */
  uint8_t *plt = linker->synthetic[OUT_PLT].owned;
  for (size_t i = 0; plt && i < linker->plt_count; ++i) {
    uint64_t index = i + (linker->lazy_plt ? 1 : 0);
    uint8_t *entry = plt + index * 16;
    uint64_t at = linker->synthetic[OUT_PLT].address + index * 16;
    uint64_t slot = linker->got.address + (uint64_t)(linker->got_count + i + (linker->lazy_plt ? 3 : 0)) * 8;
    if (linker->machine == MACHINE_RISCV) {
      int64_t displacement = (int64_t)(slot - at);
      write32(entry, ((uint32_t)(displacement + 0x800) & 0xfffff000) | (28u << 7) | 0x17);
      write32(entry + 4, ((uint32_t)displacement & 0xfff) << 20 | (28u << 15) | (3u << 12) | (28u << 7) | 3);
      write32(entry + 8, (28u << 15) | 0x67);
      write32(entry + 12, 0x13);
      continue;
    }
    if (linker->machine == MACHINE_AARCH64) {
      uint64_t pages = ((slot & ~0xfffull) - (at & ~0xfffull)) >> 12;
      write32(entry, 0x90000010u | (uint32_t)(pages & 3) << 29 | (uint32_t)((pages >> 2) & 0x7ffff) << 5);
      write32(entry + 4, 0xf9400211u | (uint32_t)((slot & 0xfff) >> 3) << 10);
      write32(entry + 8, 0x91000210u | (uint32_t)(slot & 0xfff) << 10);
      write32(entry + 12, 0xd61f0220u);
      continue;
    }
    memset(entry, 0xcc, 16);
    entry[0] = 0xff;
    entry[1] = 0x25;
    write32(entry + 2, (uint32_t)(slot - (at + 6)));
    if (linker->lazy_plt) {
      entry[6] = 0x68; write32(entry + 7, (uint32_t)i);
      entry[11] = 0xe9; write32(entry + 12, (uint32_t)(linker->synthetic[OUT_PLT].address - (at + 16)));
      uint8_t *relocation = linker->synthetic[OUT_RELA_PLT].owned + i * 24;
      write64(relocation, slot);
      write64(relocation + 8, (uint64_t)linker->plt_symbols[i]->dynsym << 32 | linker->jump_slot_type);
    }
  }
  if (linker->lazy_plt) {
    uint64_t at = linker->synthetic[OUT_PLT].address;
    uint64_t got = linker->got.address + linker->got_count * 8;
    memset(plt, 0x90, 16);
    plt[0] = 0xff; plt[1] = 0x35; write32(plt + 2, (uint32_t)(got + 8 - (at + 6)));
    plt[6] = 0xff; plt[7] = 0x25; write32(plt + 8, (uint32_t)(got + 16 - (at + 12)));
  }
  uint8_t *dynamic = linker->synthetic[OUT_DYNAMIC].owned;
  size_t n = 0;
#define DYNAMIC_ENTRY(tag, value) (write64(dynamic + n * 16, (tag)), write64(dynamic + n * 16 + 8, (value)), ++n)
  for (size_t l = 0; l < linker->shared_count; ++l)
    if (linker->shareds[l]->used) DYNAMIC_ENTRY(DT_NEEDED, linker->shareds[l]->name_string);
  if (linker->has_interp) DYNAMIC_ENTRY(DT_DEBUG, 0);
  if (linker->soname) DYNAMIC_ENTRY(DT_SONAME, linker->soname_string);
  if (linker->runpath) DYNAMIC_ENTRY(DT_RUNPATH, linker->runpath_string);
  if (linker->outputs[OUT_INIT_ARRAY].count) {
    DYNAMIC_ENTRY(DT_INIT_ARRAY, linker->outputs[OUT_INIT_ARRAY].address);
    DYNAMIC_ENTRY(DT_INIT_ARRAYSZ, linker->outputs[OUT_INIT_ARRAY].size);
  }
  if (linker->outputs[OUT_FINI_ARRAY].count) {
    DYNAMIC_ENTRY(DT_FINI_ARRAY, linker->outputs[OUT_FINI_ARRAY].address);
    DYNAMIC_ENTRY(DT_FINI_ARRAYSZ, linker->outputs[OUT_FINI_ARRAY].size);
  }
  DYNAMIC_ENTRY(DT_HASH, linker->synthetic[OUT_HASH].address);
  DYNAMIC_ENTRY(DT_STRTAB, linker->synthetic[OUT_DYNSTR].address);
  DYNAMIC_ENTRY(DT_SYMTAB, linker->synthetic[OUT_DYNSYM].address);
  DYNAMIC_ENTRY(DT_STRSZ, linker->dynstr_size);
  DYNAMIC_ENTRY(DT_SYMENT, 24);
  DYNAMIC_ENTRY(DT_RELA, linker->synthetic[OUT_RELA_DYN].address);
  DYNAMIC_ENTRY(DT_RELASZ, linker->relocation_count * 24);
  DYNAMIC_ENTRY(DT_RELAENT, 24);
  if (linker->relative_count) DYNAMIC_ENTRY(DT_RELACOUNT, linker->relative_count);
  if (linker->need_count) {
    DYNAMIC_ENTRY(DT_VERSYM, linker->synthetic[OUT_VERSYM].address);
    DYNAMIC_ENTRY(DT_VERNEED, linker->synthetic[OUT_VERNEED].address);
    DYNAMIC_ENTRY(DT_VERNEEDNUM, linker->outputs[OUT_VERNEED].info);
  }
  if (linker->lazy_plt) {
    DYNAMIC_ENTRY(DT_PLTGOT, linker->got.address + linker->got_count * 8);
    DYNAMIC_ENTRY(DT_JMPREL, linker->synthetic[OUT_RELA_PLT].address);
    DYNAMIC_ENTRY(DT_PLTRELSZ, linker->plt_count * 24);
    DYNAMIC_ENTRY(DT_PLTREL, DT_RELA);
  } else {
    DYNAMIC_ENTRY(DT_FLAGS, DF_BIND_NOW);
    DYNAMIC_ENTRY(DT_FLAGS_1, DF_1_NOW | (linker->pie ? DF_1_PIE : 0));
  }
  DYNAMIC_ENTRY(DT_NULL, 0);
#undef DYNAMIC_ENTRY
}
#include "link_script.inc"

/* An input section's bytes in the image, relocated; the GOT is filled. */
static bool write_section(Linker *linker, uint8_t *at, LinkSection *section) {
  if (section == &linker->got) {
    for (size_t g = 0; g < linker->got_count; ++g)
      if (!preemptible(linker, linker->got_symbols[g])) {
        write64(at + g * 8, symbol_address(linker->got_symbols[g]));
        if ((linker->efi_stub.size || linker->relocatable_image) &&
            !efi_fixup(linker, section->address + g * 8, symbol_address(linker->got_symbols[g])))
          return false;
      }
    if (linker->lazy_plt) {
      write64(at + linker->got_count * 8, linker->outputs[OUT_DYNAMIC].address);
      for (size_t g = 0; g < linker->plt_count; ++g)
        write64(at + (linker->got_count + 3 + g) * 8, plt_address + g * 16 + 6);
    }
    return true;
  }
  if (section->data) memcpy(at, section->data, section->size);
  return section->object ? relocate(linker, section, at) : true;
}
static bool write_image(Linker *linker, const char *entry_name, const Segment *segments, size_t segment_count,
                        size_t phdr_count, uint64_t header_size);
/* The firmware enters an EFI application with the Microsoft x64
   convention on x86-64 (image handle in rcx, system table in rdx; rdi and
   rsi preserved); the stub calls entry with the System V one. AArch64
   firmware uses AAPCS64, entry's own: the stub is a branch to it. */
static bool efi_stub(Linker *linker, const char *entry_name) {
  LinkSymbol *entry = entry_name ? symbol_find(linker, entry_name) : NULL;
  if (!entry || !entry->defined) return fail(linker, "the EFI application has no entry symbol%s%s", "", "");
  if (linker->machine == MACHINE_AARCH64) {
    int64_t offset = (int64_t)(symbol_address(entry) - linker->efi_stub.address);
    if ((offset & 3) || !fits_signed(offset, 28)) return fail(linker, "the EFI entry is out of reach of its stub%s%s", "", "");
    write32(linker->efi_stub_bytes, 0x14000000u | ((uint32_t)(offset >> 2) & 0x3ffffffu));
    return true;
  }
  static const uint8_t code[24] = {0x57, 0x56, 0x48, 0x83, 0xec, 0x08, 0x48, 0x89, 0xcf, 0x48, 0x89, 0xd6, 0xe8, 0, 0, 0, 0,
                                   0x48, 0x83, 0xc4, 0x08, 0x5e, 0x5f, 0xc3};
  memcpy(linker->efi_stub_bytes, code, sizeof(code));
  int64_t relative = (int64_t)(symbol_address(entry) - (linker->efi_stub.address + 17));
  if (relative != (int32_t)relative) return fail(linker, "the EFI entry is out of reach of its stub%s%s", "", "");
  write32(linker->efi_stub_bytes + 13, (uint32_t)relative);
  return true;
}
static int compare_fixups(const void *a, const void *b) {
  uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
  return x < y ? -1 : x > y;
}
/* The image as a PE32+ EFI application (x86-64 or ARM64): one section per
   load segment and .reloc with a DIR64 entry for each absolute address of
   the image. */
static bool write_efi_image(Linker *linker, const uint8_t *image, const Segment *segments, size_t count) {
  enum { FileAlign = 512, SectionAlign = 4096 };
  uint64_t base = linker->base - SectionAlign;
  qsort(linker->efi_fixups, linker->efi_fixup_count, sizeof(uint64_t), compare_fixups);
  /* .reloc: a block per page, entries of 16 bits, padded to 4 bytes. */
  Bytes reloc = {0};
  bool ok = true;
  for (size_t i = 0; ok && i < linker->efi_fixup_count;) {
    uint64_t page = linker->efi_fixups[i] & ~UINT64_C(4095);
    size_t j = i;
    while (j < linker->efi_fixup_count && (linker->efi_fixups[j] & ~UINT64_C(4095)) == page) ++j;
    size_t entries = j - i + ((j - i) & 1);
    uint8_t head[8];
    write32(head, (uint32_t)(page - base));
    write32(head + 4, (uint32_t)(8 + 2 * entries));
    ok = bytes_append(&reloc, head, 8);
    for (size_t k = i; ok && k < j; ++k) {
      uint8_t entry[2];
      write16(entry, (uint16_t)(0xa000 | (linker->efi_fixups[k] & 4095)));
      ok = bytes_append(&reloc, entry, 2);
    }
    if (ok && ((j - i) & 1)) ok = bytes_append(&reloc, "\0\0", 2);
    i = j;
  }
  if (!ok) return fail(linker, "out of memory%s%s", "", "");
  size_t sections = count + (reloc.size ? 1 : 0);
  if (sections > 16) {
    free(reloc.data);
    return fail(linker, "an EFI application takes at most 15 segments%s%s", "", "");
  }
  uint64_t headers = align_up(64 + 4 + 20 + 240 + 40 * sections, FileAlign);
  /* File layout: headers, each segment's bytes, .reloc. */
  uint64_t raw[17] = {0}, raw_size[17] = {0}, at = headers, end = 0;
  for (size_t i = 0; i < count; ++i) {
    if (segments[i].address < base + SectionAlign || (segments[i].address & (SectionAlign - 1))) {
      free(reloc.data);
      return fail(linker, "an EFI application's segments start on pages after its headers%s%s", "", "");
    }
    raw[i] = at;
    raw_size[i] = align_up(segments[i].file_size, FileAlign);
    at += raw_size[i];
    if (segments[i].address + segments[i].memory_size > end) end = segments[i].address + segments[i].memory_size;
  }
  uint64_t reloc_address = align_up(end, SectionAlign);
  if (reloc.size) {
    raw[count] = at;
    raw_size[count] = align_up(reloc.size, FileAlign);
    at += raw_size[count];
    end = reloc_address + reloc.size;
  }
  uint8_t *pe = calloc(1, (size_t)at);
  if (!pe) {
    free(reloc.data);
    return fail(linker, "out of memory%s%s", "", "");
  }
  uint64_t code = 0, data = 0, bss = 0;
  for (size_t i = 0; i < count; ++i) {
    memcpy(pe + raw[i], image + segments[i].offset, (size_t)segments[i].file_size);
    if (segments[i].flags & 1) code += raw_size[i];
    else data += raw_size[i];
    bss += segments[i].memory_size - segments[i].file_size;
  }
  if (reloc.size) memcpy(pe + raw[count], reloc.data, reloc.size);
  pe[0] = 'M';
  pe[1] = 'Z';
  write32(pe + 0x3c, 64);
  memcpy(pe + 64, "PE\0\0", 4);
  uint8_t *coff = pe + 68;
  write16(coff, linker->machine == MACHINE_AARCH64 ? 0xaa64 : 0x8664);
  write16(coff + 2, (uint16_t)sections);
  write16(coff + 16, 240);
  write16(coff + 18, 0x0022); /* executable, large address aware */
  uint8_t *opt = coff + 20;
  write16(opt, 0x20b);
  write32(opt + 4, (uint32_t)code);
  write32(opt + 8, (uint32_t)data);
  write32(opt + 12, (uint32_t)bss);
  write32(opt + 16, (uint32_t)(linker->efi_stub.address - base));
  write32(opt + 20, (uint32_t)(segments[0].address - base));
  write64(opt + 24, base);
  write32(opt + 32, SectionAlign);
  write32(opt + 36, FileAlign);
  write16(opt + 48, 1); /* subsystem version */
  write32(opt + 56, (uint32_t)align_up(end - base, SectionAlign));
  write32(opt + 60, (uint32_t)headers);
  write16(opt + 68, 10); /* IMAGE_SUBSYSTEM_EFI_APPLICATION */
  write16(opt + 70, 0x0160); /* dynamic base, NX compatible, high entropy VA */
  write64(opt + 72, 0x100000);
  write64(opt + 80, 0x10000);
  write64(opt + 88, 0x100000);
  write64(opt + 96, 0x1000);
  write32(opt + 108, 16);
  if (reloc.size) {
    write32(opt + 112 + 5 * 8, (uint32_t)(reloc_address - base));
    write32(opt + 112 + 5 * 8 + 4, (uint32_t)reloc.size);
  }
  uint8_t *section = opt + 240;
  for (size_t i = 0; i < sections; ++i, section += 40) {
    bool relocs = i == count;
    uint32_t flags = relocs ? 0x42000040u
                     : (segments[i].flags & 1) ? 0x60000020u
                     : !segments[i].file_size ? 0xc0000080u
                     : (segments[i].flags & 2) ? 0xc0000040u : 0x40000040u;
    const char *name = relocs ? ".reloc" : (segments[i].flags & 1) ? ".text" : !segments[i].file_size ? ".bss"
                       : (segments[i].flags & 2) ? ".data" : ".rdata";
    memcpy(section, name, strlen(name));
    write32(section + 8, (uint32_t)(relocs ? reloc.size : segments[i].memory_size));
    write32(section + 12, (uint32_t)((relocs ? reloc_address : segments[i].address) - base));
    write32(section + 16, (uint32_t)raw_size[i]);
    write32(section + 20, raw_size[i] ? (uint32_t)raw[i] : 0);
    write32(section + 36, flags);
  }
  free(reloc.data);
  FILE *file = fopen(linker->options->image_path, "wb");
  ok = file && fwrite(pe, 1, (size_t)at, file) == (size_t)at;
  if (file && fclose(file)) ok = false;
  free(pe);
  return ok ? true : fail(linker, "cannot write '%s'%s", linker->options->image_path, "");
}
/* The Linux RISC-V Image header (Documentation/arch/riscv/boot-image-header.rst):
   code0 jumps to the entry, text_offset is the offset from the 1 GiB
   boundary below, image_size the memory the image needs. */
static bool linux_image_header(Linker *linker, const char *entry_name) {
  LinkSymbol *entry = entry_name ? symbol_find(linker, entry_name) : NULL;
  if (!entry || !entry->defined) return fail(linker, "the Linux Image has no entry symbol%s%s", "", "");
  uint64_t base = linker->image_header.address, target = symbol_address(entry);
  int64_t offset = (int64_t)(target - base);
  uint8_t *h = linker->image_header_bytes;
  if (linker->machine == MACHINE_AARCH64) {
    /* The arm64 Image header (Documentation/arch/arm64/booting.rst): code0
       is a b to the entry, text_offset the offset from the 1 GiB boundary
       below (from a 2 MiB-aligned base, so the loader puts the image where
       it was linked when RAM starts on that boundary), image_size the
       memory the image needs, flags little-endian, 4 KiB pages, base near
       the start of RAM; then the magic "ARM\x64". */
    if (offset <= 0 || offset >= (1 << 27) || (offset & 3))
      return fail(linker, "the Linux Image's entry is not within 128 MiB after its header%s%s", "", "");
    memset(h, 0, 64);
    write32(h, 0x14000000u | (uint32_t)(offset >> 2));
    write64(h + 8, base & ((UINT64_C(1) << 30) - 1));
    write64(h + 16, align_up(linker->image_top, 4096) - base);
    /* Bit 0 little-endian, bits 1-2 4 KiB pages, bit 3 placement anywhere
       in RAM when _start relocates the image to where the loader put it,
       else as near the start of RAM as the link address says. */
    write64(h + 24, 2 | (linker->relocatable_image ? 8 : 0));
    memcpy(h + 56, "ARM\x64", 4);
    return true;
  }
  if (offset <= 0 || offset >= (1 << 20) || (offset & 1))
    return fail(linker, "the Linux Image's entry is not within 1 MiB after its header%s%s", "", "");
  uint32_t u = (uint32_t)offset;
  uint32_t jump = 0x6f | ((u >> 12) & 255) << 12 | ((u >> 11) & 1) << 20 | ((u >> 1) & 1023) << 21 | ((u >> 20) & 1) << 31;
  memset(h, 0, 64);
  write32(h, jump);
  write64(h + 8, base & ((UINT64_C(1) << 30) - 1));
  write64(h + 16, align_up(linker->image_top, 16) - base);
  write32(h + 32, 2); /* header version 0.2 */
  memcpy(h + 48, "RISCV\0\0\0", 8);
  memcpy(h + 56, "RSC\x05", 4);
  return true;
}
/* The file bytes of every segment from the header on, as the Image. */
static bool write_linux_image(Linker *linker, const uint8_t *image, const Segment *segments, size_t count) {
  uint64_t base = linker->image_header.address, end = base;
  for (size_t i = 0; i < count; ++i) {
    if (!segments[i].file_size) continue;
    if (segments[i].load_address != segments[i].address || segments[i].address < base)
      return fail(linker, "a Linux Image needs every segment after its header, loaded where it runs%s%s", "", "");
    if (segments[i].address + segments[i].file_size > end) end = segments[i].address + segments[i].file_size;
  }
  /* arm64 and riscv64: the relocation table, {link base, count, u32
     offsets from the base}, for _start to add the load offset to each
     64-bit address. */
  uint64_t table_size = linker->relocatable_image ? 16 + 4 * (uint64_t)linker->efi_fixup_count : 0;
  if (linker->relocatable_image) {
    if (linker->relocation_table < end) return fail(linker, "the Linux Image's relocation table overlaps it%s%s", "", "");
    end = linker->relocation_table + table_size;
  }
  uint8_t *raw = calloc(1, (size_t)(end - base) + 1);
  if (!raw) return fail(linker, "out of memory%s%s", "", "");
  for (size_t i = 0; i < count; ++i)
    if (segments[i].file_size)
      memcpy(raw + (segments[i].address - base), image + segments[i].offset, (size_t)segments[i].file_size);
  if (linker->relocatable_image) {
    uint8_t *table = raw + (linker->relocation_table - base);
    write64(table, base);
    write64(table + 8, linker->efi_fixup_count);
    for (size_t i = 0; i < linker->efi_fixup_count; ++i) {
      if (linker->efi_fixups[i] < base || linker->efi_fixups[i] - base > UINT32_MAX)
        return free(raw), fail(linker, "a Linux Image address is outside it%s%s", "", "");
      write32(table + 16 + 4 * i, (uint32_t)(linker->efi_fixups[i] - base));
    }
    /* image_size covers the table, should it reach past .bss. */
    uint64_t size = align_up(end > linker->image_top ? end : linker->image_top, 4096) - base;
    if (size > read64(raw + 16)) write64(raw + 16, size);
  }
  FILE *file = fopen(linker->options->image_path, "wb");
  bool ok = file && fwrite(raw, 1, (size_t)(end - base), file) == (size_t)(end - base);
  if (file && fclose(file)) ok = false;
  free(raw);
  return ok ? true : fail(linker, "cannot write '%s'%s", linker->options->image_path, "");
}
static bool write_output(Linker *linker, const char *entry_name) {
  size_t placed = 0;
  for (size_t e = 0; e < linker->extra_count; ++e) placed += linker->extra[e].placed && linker->extra[e].count;
  Segment segments[3 + 64];
  if (placed > 64) return fail(linker, "more than 64 placed sections%s%s", "", "");
  /* Loads and the stack note; dynamic output adds PT_DYNAMIC, and
     executables PT_PHDR and PT_INTERP. A board's placed sections get a load
     segment each; the fixed four count three loads. */
  size_t script_loads = 0;
  for (size_t e = 0; linker->script && e < linker->extra_count; ++e)
    script_loads += linker->extra[e].placed && linker->extra[e].count;
  if (script_loads > 64) return fail(linker, "more than 64 output sections%s%s", "", "");
  size_t image_loads = 0;
  if (!linker->script) {
    static const int groups[3][2] = {{OUT_INTERP, OUT_EH_FRAME}, {OUT_TEXT, OUT_PLT}, {OUT_DYNAMIC, OUT_TDATA}};
    for (int g = 0; g < 3; ++g) {
      bool any = g == 0 && !linker->bare;
      for (int k = groups[g][0]; k <= groups[g][1]; ++k) any |= linker->outputs[k].count != 0;
      if (g == 0 && !linker->dynamic) any |= linker->outputs[OUT_DATA_REL_RO].count != 0;
      if (g == 2) any |= linker->outputs[OUT_BSS].count != 0 || linker->outputs[OUT_TBSS].count != 0;
      image_loads += any;
    }
  }
  const size_t load_count = linker->script ? script_loads : image_loads + placed;
  const size_t phdr_count = load_count + 1 +
                            (linker->dynamic && !linker->shared_output ? 1 : 0) +
                            (linker->has_interp ? 1 : 0) +
                            (linker->dynamic ? 1 : 0) +
                            (linker->has_tls ? 1 : 0) + (relro(linker) ? 1 : 0) +
                            (linker->outputs[OUT_NOTE].count ? 1 : 0);
  uint64_t header_size = 64 + 56 * phdr_count;
  if (linker->script) {
    size_t segment_count = script_layout(linker, segments, header_size);
    if (!segment_count) return false;
    if (linker->reserve[0].size || linker->reserve[1].size)
      linker->reserve_start = linker->reserve[0].size ? linker->reserve[0].address : linker->reserve[1].address;
    script_linker_symbols(linker);
    if (!define_board_symbols(linker)) return false;
    return write_image(linker, entry_name, segments, segment_count, phdr_count, header_size);
  }
  size_t segment_count = layout(linker, segments, header_size);
  /* Segments: placed before the image, the image's own, placed after. */
  size_t before = 0;
  for (size_t e = 0; e < linker->extra_count; ++e) before += linker->extra[e].placed && linker->extra[e].before && linker->extra[e].count;
  size_t image_segments = segment_count - placed;
  if (linker->reserve[0].size || linker->reserve[1].size)
    linker->reserve_start = linker->reserve[0].size ? linker->reserve[0].address : linker->reserve[1].address;
  for (size_t pass = 0, s = 0; pass < 2; ++pass) {
    if (pass) s = before + image_segments;
    for (size_t e = 0; e < linker->extra_count; ++e) {
      const LinkOutput *output = &linker->extra[e];
      if (!output->placed || !output->count || output->before != !pass) continue;
      const Segment *segment = &segments[s++];
      uint64_t limit = output->region_start ? output->region_end : linker->image_end;
      if (limit && (segment->address > limit || segment->memory_size > limit - segment->address))
        return fail(linker, "placed section %s does not fit its region%s", output->name, "");
    }
  }
  for (size_t i = before; i < before + image_segments; ++i) {
    const Segment *s = &segments[i];
    uint64_t limit = linker->data_base && (s->flags & 2) ? linker->data_end : linker->image_end;
    if (limit && (s->address > limit || s->memory_size > limit - s->address))
      return fail(linker, "bare-metal image exceeds %s region%s", s->flags & 2 ? "RAM" : "ROM", "");
    if (linker->image_end && (s->load_address > linker->image_end || s->file_size > linker->image_end - s->load_address))
      return fail(linker, "bare-metal initialized data exceeds ROM%s%s", "", "");
  }
  plt_address = linker->outputs[OUT_PLT].address + (linker->lazy_plt ? 16 : 0);
  define_linker_symbols(linker, segments + before, image_segments);
  /* A relocatable Linux Image's relocation table follows its file bytes (in
     memory .bss and the reserves take later, after the start runtime
     applied it); __dyn_image_relocations is its offset from the image's
     start (define_board_symbols makes it 0 in every other image). */
  if (linker->relocatable_image) {
    uint64_t file_end = linker->base;
    for (size_t i = before; i < before + image_segments; ++i)
      if (segments[i].file_size && segments[i].address + segments[i].file_size > file_end)
        file_end = segments[i].address + segments[i].file_size;
    linker->relocation_table = align_up(file_end, 8);
    define_absolute(linker, "__dyn_image_relocations", linker->relocation_table - linker->base);
  }
  if (!define_board_symbols(linker)) return false;
  return write_image(linker, entry_name, segments, segment_count, phdr_count, header_size);
}
/* Section headers, contents and program headers of the laid-out image. */
static bool write_image(Linker *linker, const char *entry_name, const Segment *segments, size_t segment_count,
                        size_t phdr_count, uint64_t header_size) {
  if (linker->image_header.size && !linux_image_header(linker, entry_name)) return false;
  if (linker->efi_stub.size && !efi_stub(linker, entry_name)) return false;
  /* Section headers: null, allocated outputs, extras, .symtab, .strtab, .shstrtab. */
  Bytes shstrtab = {0}, symtab = {0}, strtab = {0};
  uint32_t header_count = 1;
  bool ok = bytes_append(&shstrtab, "", 1);
  uint32_t name_offsets[OUT_ALLOC_COUNT + 64];
  for (int k = 0; ok && k < OUT_ALLOC_COUNT; ++k) {
    if (!linker->outputs[k].count) continue;
    linker->outputs[k].header_index = header_count++;
    name_offsets[k] = (uint32_t)shstrtab.size;
    ok = bytes_append(&shstrtab, linker->outputs[k].name, strlen(linker->outputs[k].name) + 1);
  }
  uint32_t *extra_names = calloc(linker->extra_count + 1, sizeof(*extra_names));
  ok = ok && extra_names;
  for (size_t e = 0; ok && e < linker->extra_count; ++e) {
    linker->extra[e].header_index = header_count++;
    extra_names[e] = (uint32_t)shstrtab.size;
    ok = bytes_append(&shstrtab, linker->extra[e].name, strlen(linker->extra[e].name) + 1);
  }
  uint32_t symtab_name = (uint32_t)shstrtab.size;
  ok = ok && bytes_append(&shstrtab, ".symtab", 8);
  uint32_t strtab_name = (uint32_t)shstrtab.size;
  ok = ok && bytes_append(&shstrtab, ".strtab", 8);
  uint32_t shstrtab_name = (uint32_t)shstrtab.size;
  ok = ok && bytes_append(&shstrtab, ".shstrtab", 10);
  uint32_t first_global = 0;
  ok = ok && build_symtab(linker, &symtab, &strtab, &first_global);
  if (ok && linker->dynamic) fill_dynamic(linker);
  if (!ok) {
    free(extra_names); free(shstrtab.data); free(symtab.data); free(strtab.data);
    return fail(linker, "out of memory%s%s", "", "");
  }
  uint64_t end = header_size;
  for (int k = 0; k < OUT_ALLOC_COUNT; ++k)
    if (linker->outputs[k].count && linker->outputs[k].type != SHT_NOBITS &&
        linker->outputs[k].file_offset + linker->outputs[k].size > end)
      end = linker->outputs[k].file_offset + linker->outputs[k].size;
  for (size_t e = 0; e < linker->extra_count; ++e)
    if (linker->extra[e].type != SHT_NOBITS && linker->extra[e].file_offset + linker->extra[e].size > end)
      end = linker->extra[e].file_offset + linker->extra[e].size;
  for (size_t s = 0; s < segment_count; ++s)
    if (segments[s].offset + segments[s].file_size > end)
      end = segments[s].offset + segments[s].file_size;
  uint64_t symtab_offset = align_up(end, 8);
  uint64_t strtab_offset = symtab_offset + symtab.size;
  uint64_t shstrtab_offset = strtab_offset + strtab.size;
  uint64_t section_headers = align_up(shstrtab_offset + shstrtab.size, 8);
  header_count += 3;
  uint64_t file_size = section_headers + (uint64_t)header_count * 64;
  uint8_t *image = calloc(1, file_size);
  if (!image) {
    free(extra_names); free(shstrtab.data); free(symtab.data); free(strtab.data);
    return fail(linker, "out of memory%s%s", "", "");
  }
  /* Section contents, relocated in place. */
  int trap_byte = linker->machine == MACHINE_AARCH64 ? 0xd4
                : linker->machine == MACHINE_RISCV   ? 0x00
                : linker->machine == MACHINE_ARM     ? 0xde
                                                     : 0xcc;
  for (int k = 0; ok && k < OUT_ALLOC_COUNT; ++k) {
    LinkOutput *output = &linker->outputs[k];
    if (output->type == SHT_NOBITS) continue;
    /* Gaps between functions trap, as with lld. */
    if (k == OUT_TEXT) memset(image + output->file_offset, trap_byte, output->size);
    for (size_t i = 0; ok && i < output->count; ++i)
      ok = write_section(linker, image + output->file_offset + output->sections[i]->offset, output->sections[i]);
  }
  for (size_t e = 0; ok && e < linker->extra_count; ++e) {
    LinkOutput *output = &linker->extra[e];
    if (output->type == SHT_NOBITS) continue;
    /* A script's code output: gaps trap, as in .text. */
    if (linker->script && output->placed && (output->flags & SHF_EXEC))
      memset(image + output->file_offset, trap_byte, output->size);
    for (size_t i = 0; ok && i < output->count; ++i)
      ok = write_section(linker, image + output->file_offset + output->sections[i]->offset, output->sections[i]);
  }
  LinkSymbol *entry = entry_name ? symbol_find(linker, entry_name) : NULL;
  if (ok) {
    memcpy(image, "\x7f" "ELF\x02\x01\x01", 7);
    write16(image + 16, linker->shared_output || linker->pie ? ELF_DYN : ELF_EXEC);
    write16(image + 18, linker->machine);
    write32(image + 20, 1);
    write64(image + 24, entry ? symbol_address(entry) | (linker->machine == MACHINE_ARM) : 0);
    write64(image + 32, 64);
    write64(image + 40, section_headers);
    if (linker->machine == MACHINE_RISCV) write32(image + 48, linker->riscv_flags);
    if (linker->machine == MACHINE_ARM) write32(image + 48, 0x05000000 | linker->arm_float_flags);
    write16(image + 52, 64);
    write16(image + 54, 56);
    write16(image + 56, (uint16_t)phdr_count);
    write16(image + 58, 64);
    write16(image + 60, (uint16_t)header_count);
    write16(image + 62, (uint16_t)(header_count - 1));
    uint8_t *p = image + 64;
#define PROGRAM_HEADER(type, flags, offset, address, file_size, memory_size, align)                                  \
  (write32(p, (type)), write32(p + 4, (flags)), write64(p + 8, (offset)), write64(p + 16, (address)),                 \
   write64(p + 24, (address)), write64(p + 32, (file_size)), write64(p + 40, (memory_size)), write64(p + 48, (align)), \
   p += 56)
    if (linker->dynamic && !linker->shared_output)
      PROGRAM_HEADER(PT_PHDR, 4, 64, linker->base + 64, 56 * phdr_count, 56 * phdr_count, 8);
    if (linker->has_interp) {
      const LinkOutput *interp = &linker->outputs[OUT_INTERP];
      PROGRAM_HEADER(PT_INTERP, 4, interp->file_offset, interp->address, interp->size, interp->size, 1);
    }
    for (size_t s = 0; s < segment_count; ++s) {
      PROGRAM_HEADER(PT_LOAD, segments[s].flags, segments[s].offset, segments[s].address, segments[s].file_size,
                     segments[s].memory_size, linker->page);
      write64(p - 56 + 24, segments[s].load_address);
    }
    if (linker->dynamic) {
      const LinkOutput *dynamic = &linker->outputs[OUT_DYNAMIC];
      PROGRAM_HEADER(PT_DYNAMIC, 6, dynamic->file_offset, dynamic->address, dynamic->size, dynamic->size, 8);
    }
    if (linker->has_tls) {
      const LinkOutput *data = &linker->outputs[OUT_TDATA];
      uint64_t tls_start = 0, tls_memsz = 0, tls_align = 1;
      tls_layout(linker, &tls_start, &tls_memsz, &tls_align);
      PROGRAM_HEADER(PT_TLS, 4, data->file_offset, tls_start, data->size, tls_memsz, tls_align);
    }
    if (linker->outputs[OUT_NOTE].count) {
      const LinkOutput *note = &linker->outputs[OUT_NOTE];
      PROGRAM_HEADER(PT_NOTE, 4, note->file_offset, note->address, note->size, note->size, 4);
    }
    if (relro(linker))
      PROGRAM_HEADER(PT_GNU_RELRO, 4, linker->relro_offset, linker->relro_address, linker->relro_size,
                     linker->relro_size, 1);
    PROGRAM_HEADER(PT_GNU_STACK, 6, 0, 0, 0, 0, 16);
#undef PROGRAM_HEADER
    memcpy(image + symtab_offset, symtab.data, symtab.size);
    memcpy(image + strtab_offset, strtab.data, strtab.size);
    memcpy(image + shstrtab_offset, shstrtab.data, shstrtab.size);
    uint8_t *h = image + section_headers + 64;
    for (int k = 0; k < OUT_ALLOC_COUNT; ++k) {
      LinkOutput *output = &linker->outputs[k];
      if (!output->count) continue;
      write32(h, name_offsets[k]);
      write32(h + 4, output->type);
      write64(h + 8, output->flags);
      write64(h + 16, output->address);
      write64(h + 24, output->file_offset);
      write64(h + 32, output->size);
      write64(h + 48, output->align);
      write64(h + 56, output->entry_size);
      if (output->link >= 0) write32(h + 40, linker->outputs[output->link].header_index);
      write32(h + 44, output->info);
      h += 64;
    }
    for (size_t e = 0; e < linker->extra_count; ++e) {
      LinkOutput *output = &linker->extra[e];
      write32(h, extra_names[e]);
      write32(h + 4, output->placed ? output->type : SHT_PROGBITS);
      if (output->placed) {
        write64(h + 8, output->flags);
        write64(h + 16, output->address);
      }
      write64(h + 24, output->file_offset);
      write64(h + 32, output->size);
      write64(h + 48, output->align);
      h += 64;
    }
    uint32_t base = header_count - 3;
    write32(h, symtab_name); write32(h + 4, SHT_SYMTAB);
    write64(h + 24, symtab_offset); write64(h + 32, symtab.size);
    write32(h + 40, base + 1); write32(h + 44, first_global);
    write64(h + 48, 8); write64(h + 56, 24);
    h += 64;
    write32(h, strtab_name); write32(h + 4, SHT_STRTAB);
    write64(h + 24, strtab_offset); write64(h + 32, strtab.size); write64(h + 48, 1);
    h += 64;
    write32(h, shstrtab_name); write32(h + 4, SHT_STRTAB);
    write64(h + 24, shstrtab_offset); write64(h + 32, shstrtab.size); write64(h + 48, 1);
  }
  free(extra_names); free(shstrtab.data); free(symtab.data); free(strtab.data);
  if (ok && linker->image_header.size) ok = write_linux_image(linker, image, segments, segment_count);
  if (ok && linker->efi_stub.size) ok = write_efi_image(linker, image, segments, segment_count);
  if (ok && linker->class32) {
    uint8_t *narrow = NULL; size_t narrow_size = 0;
    if (linker->dynamic || !dyn_elf_narrow(image, file_size, &narrow, &narrow_size))
      ok = fail(linker, "cannot write '%s' as a 32-bit static executable%s", linker->output_path, "");
    else { free(image); image = narrow; file_size = narrow_size; }
  }
  if (ok) {
    FILE *file = fopen(linker->output_path, "wb");
    ok = file && fwrite(image, 1, file_size, file) == file_size;
    if (file && fclose(file)) ok = false;
    if (!ok) fail(linker, "cannot write '%s'%s", linker->output_path, "");
#ifndef _WIN32
    if (ok && chmod(linker->output_path, 0755)) ok = fail(linker, "cannot mark '%s' executable%s", linker->output_path, "");
#endif
  }
  free(image);
  return ok;
}

static void linker_free(Linker *linker) {
  free(linker->efi_fixups);
  script_free(linker->script);
  for (size_t o = 0; o < linker->object_count; ++o) {
    LinkObject *object = linker->objects[o];
    for (size_t i = 0; i < object->section_count; ++i) {
      free(object->sections[i].relas);
      free(object->sections[i].owned);
    }
    free(object->sections);
    free(object->symbols);
    free(object->locals);
    free(object->profile);
    free(object);
  }
  for (size_t i = 0; i < linker->shared_count; ++i) {
    free(linker->shareds[i]->versions);
    free(linker->shareds[i]);
  }
  free(linker->shareds);
  for (size_t i = 0; i < linker->copy_count; ++i) free(linker->copies[i]);
  free(linker->copies);
  for (int k = 0; k < OUT_ALLOC_COUNT; ++k) free(linker->synthetic[k].owned);
  free(linker->plt_symbols);
  free(linker->dynsyms);
  free(linker->relocations);
  free(linker->needs);
  free(linker->dynstr);
  free(linker->objects);
  for (size_t i = 0; i < linker->archive_count; ++i) free(linker->archives[i].loaded);
  free(linker->archives);
  free(linker->archive_queue);
  for (size_t i = 0; i < linker->buffer_count; ++i) free(linker->buffers[i]);
  free(linker->buffers);
  while (linker->symbol_chunks) {
    LinkSymbolChunk *next = linker->symbol_chunks->next;
    free(linker->symbol_chunks);
    linker->symbol_chunks = next;
  }
  free(linker->table);
  free(linker->local_scripts);
  for (size_t i = 0; i < linker->common_count; ++i) free(linker->commons[i]);
  free(linker->commons);
  free(linker->got_symbols);
  for (int k = 0; k < OUT_ALLOC_COUNT; ++k) free(linker->outputs[k].sections);
  for (size_t e = 0; e < linker->extra_count; ++e) free(linker->extra[e].sections);
  free(linker->extra);
  free(linker->signatures);
}

bool dyn_link_elf_supported(const char *path) {
  FILE *file = fopen(path, "rb");
  if (!file) return true; /* Let the link report the missing input. */
  uint8_t magic[20] = {0};
  size_t n = fread(magic, 1, sizeof(magic), file);
  fclose(file);
  if (n >= 8 && !memcmp(magic, "!<arch>\n", 8)) return true;
  if (n >= 20 && !memcmp(magic, "\x7f" "ELF", 4))
    return (magic[4] == 2 || (magic[4] == 1 && read16(magic + 16) == ELF_REL &&
                               (read16(magic + 18) == MACHINE_RISCV || read16(magic + 18) == MACHINE_ARM))) &&
           (read16(magic + 16) == ELF_REL || read16(magic + 16) == ELF_DYN) &&
           (read16(magic + 18) == MACHINE_X86_64 || read16(magic + 18) == MACHINE_AARCH64 ||
            read16(magic + 18) == MACHINE_RISCV || read16(magic + 18) == MACHINE_ARM);
  return is_script(magic, n);
}

/* Anonymous local-only scripts preserve runtime symbol isolation. Reject richer
   versioning syntax rather than silently changing the requested ABI. */
static bool local_version_text(Linker *linker, const char *path, const char *p, size_t size) {
  const char *end = p + size;
#define SKIP_SPACE() do { while (p < end && isspace((unsigned char)*p)) ++p; } while (0)
  SKIP_SPACE();
  if (p == end || *p++ != '{') goto unsupported;
  SKIP_SPACE();
  if (end - p < 5 || memcmp(p, "local", 5)) goto unsupported;
  p += 5;
  SKIP_SPACE();
  if (p == end || *p++ != ':') goto unsupported;
  for (;;) {
    SKIP_SPACE();
    if (p < end && *p == '}') { ++p; break; }
    const char *start = p;
    while (p < end && (isalnum((unsigned char)*p) || *p == '_' || *p == '.' || *p == '$')) ++p;
    if (p == start) goto unsupported;
    char *name = keep_string(linker, start, (size_t)(p - start));
    if (!name) return false;
    SKIP_SPACE();
    if (p == end || *p++ != ';') goto unsupported;
    LinkSymbol *symbol = symbol_find(linker, name);
    if (symbol && symbol->defined) symbol->visibility = STV_HIDDEN;
  }
  SKIP_SPACE();
  if (p == end || *p++ != ';') goto unsupported;
  SKIP_SPACE();
  if (p != end) goto unsupported;
#undef SKIP_SPACE
  return true;
unsupported:
  return fail(linker, "unsupported version script '%s': only anonymous local symbol lists are supported%s", path, "");
}

static bool local_version_script(Linker *linker, const char *path) {
  size_t size = 0;
  uint8_t *data = read_file(linker, path, &size);
  return data && local_version_text(linker, path, (const char *)data, size);
}

/* Android's ABI note, as the NDK's crtbegin writes it: name "Android",
   type 1 (NT_ANDROID_TYPE_IDENT), and the API level the output targets. */
static bool android_note(Linker *linker, uint32_t api) {
  if (!synthetic(linker, OUT_NOTE, 24, 4)) return false;
  uint8_t *note = linker->synthetic[OUT_NOTE].owned;
  write32(note, 8);
  write32(note + 4, 4);
  write32(note + 8, 1);
  memcpy(note + 12, "Android", 8);
  write32(note + 20, api);
  return true;
}
int dyn_link_elf(const char *const *inputs, size_t input_count, const char *output, const DynLinkOptions *options) {
  Linker linker = {.output_path = output, .shared_output = options->shared,
                   .data_base = options->data_base, .image_end = options->image_end, .data_end = options->data_end,
                   .interpreter = options->interpreter ? options->interpreter : "/lib64/ld-linux-x86-64.so.2",
                   .base = options->shared ? 0 : options->base || options->bare ? options->base : IMAGE_BASE,
                   .bare = !options->shared && (options->base || options->bare), .options = options,
                   .soname = options->shared ? options->soname : NULL};
  const char *entry = options->shared ? NULL : options->entry;
  /* An EFI application's headers take the first page of its address space. */
  if (options->efi) linker.base += 4096;
  bool ok = true;
  for (size_t i = 0; ok && i < input_count; ++i) {
    const char *input = inputs[i];
    if (!strncmp(input, "-rpath=", 7)) linker.runpath = input + 7;
    else if (!strncmp(input, "--rpath=", 8)) linker.runpath = input + 8;
    else if (!strncmp(input, "--version-script=", 17)) continue;
    else if (input[0] == '-') ok = fail(&linker, "unsupported ELF linker option '%s'%s", input, "");
    else ok = load_input(&linker, input, false, 0);
  }
  ok = ok && resolve_archives(&linker) && allocate_commons(&linker);
  for (size_t i = 0; ok && i < input_count; ++i)
    if (!strncmp(inputs[i], "--version-script=", 17)) ok = local_version_script(&linker, inputs[i] + 17);
  for (size_t i = 0; ok && i < linker.local_script_count; ++i)
    ok = local_version_text(&linker, "embedded VERSION", linker.local_scripts[i], strlen(linker.local_scripts[i]));
  linker.pie = options->pie && !linker.shared_output && !linker.bare && !linker.class32 &&
               !options->base && !options->script && !options->efi && !options->image_path;
  if (linker.pie) linker.base = 0;
  linker.has_interp = !linker.shared_output && linker.shared_count > 0;
  linker.dynamic = linker.shared_output || linker.shared_count > 0 || linker.pie;
  listing_linker = &linker;
  if (ok && options->script) {
    ok = script_load(&linker, options->script);
    if (ok && linker.script->entry && entry && strcmp(linker.script->entry, entry))
      ok = fail(&linker, "the linker script's ENTRY(%s) is not the board's entry %s", linker.script->entry, entry);
    if (ok && linker.script->entry && !entry) entry = linker.script->entry;
  }
  ok = ok && collect_garbage(&linker, entry) &&
       assign_outputs(&linker) && (!options->android_api || android_note(&linker, options->android_api)) &&
       plan_dynamic(&linker) && (!linker.script || script_assign(&linker)) &&
       (linker.script || !options->layout || order_text(&linker, options->layout)) && write_output(&linker, entry);
  if (!ok) {
    fprintf(stderr, "error: link: %s\n", linker.error[0] ? linker.error : "out of memory");
    remove(output);
  }
  listing_linker = NULL;
  linker_free(&linker);
  return ok ? 0 : 2;
}

/* Global symbols that non-bitcode inputs define or reference, for ThinLTO
   symbol resolution. Archive members count only through their references,
   since a bitcode definition keeps them from loading. */
typedef struct {
  char **names;
  size_t count, capacity;
} NameList;
static bool name_add(NameList *list, const char *name, size_t length) {
  if (!grow((void **)&list->names, &list->capacity, list->count, sizeof(*list->names))) return false;
  char *copy = malloc(length + 1);
  if (!copy) return false;
  memcpy(copy, name, length);
  copy[length] = 0;
  list->names[list->count++] = copy;
  return true;
}
static bool scan_symbols(const uint8_t *data, size_t size, bool member, NameList *defined, NameList *used) {
  if (size < 64 || memcmp(data, "\x7f" "ELF", 4) || data[4] != 2 || data[5] != 1) return true;
  uint16_t kind = read16(data + 16);
  if (kind != ELF_REL && kind != 3) return true;
  uint64_t header_offset = read64(data + 40);
  size_t count = read16(data + 60);
  if (!in_bounds(size, header_offset, (uint64_t)count * 64)) return true;
  const uint8_t *headers = data + header_offset;
  uint32_t wanted = kind == ELF_REL ? SHT_SYMTAB : 11; /* SHT_DYNSYM */
  for (size_t i = 0; i < count; ++i) {
    const uint8_t *h = headers + i * 64;
    if (read32(h + 4) != wanted) continue;
    uint32_t link = read32(h + 40);
    if (link >= count) continue;
    const uint8_t *sh = headers + (size_t)link * 64;
    uint64_t offset = read64(h + 24), length = read64(h + 32);
    uint64_t names = read64(sh + 24), names_size = read64(sh + 32);
    if (!in_bounds(size, offset, length) || !in_bounds(size, names, names_size)) continue;
    for (uint64_t at = 24; at + 24 <= length; at += 24) {
      const uint8_t *entry = data + offset + at;
      uint8_t binding = entry[4] >> 4;
      uint32_t name = read32(entry);
      if (binding == STB_LOCAL || name >= names_size) continue;
      const char *text = (const char *)data + names + name;
      const char *end = memchr(text, 0, names_size - name);
      if (!end || !*text) continue;
      bool undefined = read16(entry + 6) == SHN_UNDEF;
      /* Shared libraries' definitions never displace bitcode ones. */
      NameList *list = undefined ? used : kind == ELF_REL && !member ? defined : NULL;
      if (list && !name_add(list, text, (size_t)(end - text))) return false;
    }
  }
  return true;
}
static bool scan_archive(const uint8_t *data, size_t size, NameList *defined, NameList *used) {
  for (size_t at = 8; at <= size && size - at >= 60;) {
    const uint8_t *header = data + at;
    size_t member_size = 0;
    size_t body = at + 60;
    if (!parse_ar_decimal(header + 48, 10, &member_size) || member_size > size - body) return true;
    const uint8_t *member = data + body;
    size_t length = member_size;
    if (!memcmp(header, "#1/", 3)) {
      size_t skip = 0;
      if (!parse_ar_decimal(header + 3, 13, &skip) || skip > length) return true;
      member += skip;
      length -= skip;
    }
    if (!scan_symbols(member, length, true, defined, used)) return false;
    at = body + member_size + (member_size & 1);
  }
  return true;
}
void dyn_link_elf_names_free(char **names, size_t count) {
  for (size_t i = 0; i < count; ++i) free(names[i]);
  free(names);
}
typedef struct {
  NameList *defined, *used;
  int depth;
} ScanContext;
static bool scan_file(const char *path, NameList *defined, NameList *used, int depth);
static bool scan_script_file(void *context, const char *word, size_t length, bool as_needed) {
  ScanContext *scan = context;
  (void)as_needed;
  char path[4096];
  if (length >= sizeof(path)) return true;
  memcpy(path, word, length);
  path[length] = 0;
  return scan_file(path, scan->defined, scan->used, scan->depth + 1);
}
static bool scan_file(const char *path, NameList *defined, NameList *used, int depth) {
  Linker scratch = {0};
  size_t size = 0;
  uint8_t *data = read_file(&scratch, path, &size);
  bool ok = true;
  if (data) {
    if (size >= 8 && !memcmp(data, "!<arch>\n", 8)) {
      ok = scan_archive(data, size, defined, used);
    } else if (size >= 4 && !memcmp(data, "\x7f" "ELF", 4)) {
      ok = scan_symbols(data, size, false, defined, used);
    } else if (depth < 4 && is_script(data, size)) {
      ScanContext scan = {defined, used, depth};
      parse_script((const char *)data, size, scan_script_file, NULL, &scan);
    }
  }
  linker_free(&scratch);
  return ok;
}
bool dyn_link_elf_symbols(const char *const *inputs, size_t input_count, char ***defined, size_t *defined_count,
                          char ***used, size_t *used_count) {
  NameList define = {0}, use = {0};
  bool ok = true;
  for (size_t i = 0; ok && i < input_count; ++i) ok = scan_file(inputs[i], &define, &use, 0);
  if (!ok) {
    dyn_link_elf_names_free(define.names, define.count);
    dyn_link_elf_names_free(use.names, use.count);
    return false;
  }
  *defined = define.names;
  *defined_count = define.count;
  *used = use.names;
  *used_count = use.count;
  return true;
}
