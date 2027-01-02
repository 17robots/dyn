#ifndef DYN_LINK_ELF_H
#define DYN_LINK_ELF_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
  uint64_t from, to, weight;
} DynLinkEdge;
/* Orders call-graph nodes for locality, writing node indexes to order. */
typedef bool (*DynLinkLayout)(const uint64_t *sizes, const uint64_t *counts, size_t node_count,
                              const DynLinkEdge *edges, const uint64_t *offsets, size_t edge_count,
                              uint64_t *order);
/* An absolute symbol the link defines when an input refers to it and no
   input defines it (board region bounds, a fixed stack or heap). */
typedef struct {
  const char *name;
  uint64_t value;
} DynLinkValue;
/* A board's output section: input sections of this name, kept even when
   nothing refers to them, in their own segment. region_start is zero for
   the image's region (after the image's own segments, or before them when
   before is set); otherwise the section starts at the region's next free
   address, below region_end. */
typedef struct {
  const char *name;
  uint64_t align, region_start, region_end;
  bool before; /* In the image's region, ahead of its own sections at base. */
} DynLinkPlacement;
typedef struct {
  bool shared; /* A shared library instead of an executable. */
  bool pie; /* Position-independent executable (ET_DYN, base 0, RELRO). */
  bool strip; /* Omit .symtab, .strtab, and non-ALLOC debug sections. */
  const char *entry; /* Executable entry symbol. */
  const char *interpreter; /* Dynamic loader, for executables using shared libraries. */
  const char *soname; /* A shared library's DT_SONAME (Android needs one); none when NULL. */
  /* Android: a .note.android.ident note (and PT_NOTE) naming this API
     level, as the NDK's crtbegin objects add; none when zero. */
  uint32_t android_api;
  DynLinkLayout layout; /* Orders code by a call-graph profile; may be NULL. */
  uint64_t base; /* Executable load address; zero selects the default. */
  uint64_t data_base; /* Optional bare-metal RAM base; initialized bytes live after ROM. */
  uint64_t image_end, data_end; /* Exclusive ROM/RAM limits; zero means unchecked. */
  bool bare; /* Bare-metal image loaded at base, even when base is zero. */
  /* Bare metal: values to define, sections to place, and memory reserved
     in the image after .bss: stack_reserve bytes define __dyn_stack_bottom,
     __dyn_stack_top and __dyn_stack_limit (the bottom plus 4096),
     heap_reserve bytes __dyn_heap_start and __dyn_heap_end. heap_after_image
     instead starts the heap on the first page after the image and ends it at
     heap_limit, or heap_max bytes in when that is smaller and nonzero. */
  const DynLinkValue *values;
  size_t value_count;
  const DynLinkPlacement *placements;
  size_t placement_count;
  uint64_t stack_reserve, heap_reserve;
  bool heap_after_image;
  bool heap_empty; /* __dyn_heap_start = __dyn_heap_end = the image's end. */
  /* RISC-V: the image starts with a Linux Image header, and image_path gets
     the raw Image (the file bytes from the header on) besides the ELF. */
  const char *image_path;
  /* AArch64 and RISC-V 64: the Image relocates itself (the start runtime applies a table
     of the image's 64-bit addresses), so the loader may put it anywhere. */
  bool image_relocatable;
  /* x86-64: image_path gets a PE32+ EFI application instead, with base
     relocations for the image's absolute addresses and an entry stub from
     the firmware's calling convention to entry's. */
  bool efi;
  uint64_t heap_limit, heap_max;
  /* Bare metal: a GNU linker script (the subset in link_script.inc) lays
     the image out instead of the fixed order; the board's symbols, stack
     and heap reserves and placed sections' names still apply. */
  const char *script;
} DynLinkOptions;
/* Links x86-64, AArch64 and RV64 objects, archives, shared libraries and GNU linker scripts
   into an executable or shared library at output. Prints a diagnostic and
   returns nonzero on failure. */
int dyn_link_elf(const char *const *inputs, size_t input_count, const char *output, const DynLinkOptions *options);
/* Whether the built-in linker reads this input: native ELF objects, archives,
   shared libraries and linker scripts. */
bool dyn_link_elf_supported(const char *path);
/* Global symbol names that objects, archive members and shared libraries
   define or reference; unreadable inputs are skipped. */
bool dyn_link_elf_symbols(const char *const *inputs, size_t input_count, char ***defined, size_t *defined_count,
                          char ***used, size_t *used_count);
void dyn_link_elf_names_free(char **names, size_t count);
#ifdef __cplusplus
}
#endif
#endif
