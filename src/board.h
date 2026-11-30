#ifndef DYN_BOARD_H
#define DYN_BOARD_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A board file (docs/guide/bare-metal.md "Board files"): where a bare-metal
   image runs. It is a DCF document checked against boards/board.schema.dcf
   (embedded from src/boards.inc), so defaults are filled in and errors name
   the file, line, column and key path. Every bare-metal build has one: the
   --board file, or the target's built-in board, which is the same text as
   the shipped boards/<name>.dcf. */
enum { DYN_BOARD_READ = 1, DYN_BOARD_WRITE = 2, DYN_BOARD_EXECUTE = 4 };
typedef struct {
  char *name;
  uint64_t origin, length;
  unsigned access;
} DynBoardRegion;
typedef struct {
  char *text;
  unsigned line, column;
} DynBoardName;
typedef struct {
  char *name;
  int region; /* Index into regions; the image region when absent. */
  uint64_t align;
  bool before; /* position = "before": ahead of the image's own sections. */
  DynBoardName *globals, *functions;
  size_t global_count, function_count;
  unsigned line, column;
} DynBoardSection;
typedef struct DynBoardTag {
  char *path; /* The file, or "<built-in NAME>". */
  char *target;
  bool supervisor, runtime_none, no_float, stack_check;
  char *entry;
  DynBoardRegion *regions;
  size_t region_count;
  int image_region, data_region; /* data_region is -1 without a separate one. */
  uint64_t image_address;
  bool linux_image; /* image.format = "linux": a raw Linux RISC-V Image. */
  bool efi_image; /* image.format = "efi": a PE32+ EFI application. */
  int stack_region; /* -1: reserved in the image's .bss. */
  uint64_t stack_size;
  bool has_heap;
  int heap_region; /* -1: reserved in the image's .bss. */
  uint64_t heap_size; /* 0 with a region: all of its free part. */
  bool heap_boot; /* heap.boot: found at run time (__dyn_heap_boot = 1). */
  DynBoardSection *sections;
  size_t section_count;
  uint64_t hash; /* Of the text, for build caches. */
} DynBoard;

/* Reads, checks and resolves a board file; on failure prints
   "path:line:column: error: ..." and returns false. A path without / and
   without the .dcf suffix names a shipped board (boards/NAME.dcf). */
bool dyn_board_load(const char *path, DynBoard *board);
bool dyn_board_parse(const char *path, const char *text, size_t length, DynBoard *board);
/* The built-in board of a bare-metal target, or NULL (x86_64-none has none). */
bool dyn_board_default(const char *target, DynBoard *board);
const char *dyn_board_default_name(const char *target);
void dyn_board_free(DynBoard *board);
/* The runtime objects an executable of the target links, by file name
   beside the compiler (or in ../lib/dyn): the start runtime, the support
   object and, for an EFI image on the UEFI start runtime, its firmware
   calls (else empty). On bare metal the board, when given, picks the start
   runtime: the UEFI runtime, the hooks for runtime "none" (_hooks) or the
   supervisor's (_sbi). The link and the build cache's key both use it. */
typedef struct {
  char start[96], support[96], firmware[96];
} DynRuntimeObjects;
void dyn_runtime_objects(const char *target, const char *kernel, const char *arch, const DynBoard *board,
                         bool release, DynRuntimeObjects *objects);
/* Stack checks keep this much below the limit word for bounded runtime and
   assembly helpers. */
enum { DYN_BOARD_STACK_HEADROOM = 4096 };
/* The stack's [bottom, top) when it lives in a region (known before the
   link): the region's last stack.size bytes. False for a stack reserved in
   the image. Inline: the code generator and linker use it without the
   loader. */
static inline bool dyn_board_stack_range(const DynBoard *board, uint64_t *bottom, uint64_t *top) {
  if (board->stack_region < 0) return false;
  const DynBoardRegion *region = &board->regions[board->stack_region];
  *top = region->origin + region->length;
  *bottom = *top - board->stack_size;
  return true;
}
#endif
