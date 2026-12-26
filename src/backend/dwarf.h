#ifndef DYN_BACKEND_DWARF_H
#define DYN_BACKEND_DWARF_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Debugger DWARF: source lines, functions, RBP frame unwinding, and frame-slot
   parameters/locals with base, pointer, struct, array and enum types. */
enum { BACKEND_DWARF_INFO, BACKEND_DWARF_ABBREV, BACKEND_DWARF_LINE,
       BACKEND_DWARF_FRAME, BACKEND_DWARF_LOC, BACKEND_DWARF_SECTION_COUNT,
       BACKEND_DWARF_TEXT = BACKEND_DWARF_SECTION_COUNT };
typedef struct {
  size_t begin, end;
  uint8_t expr[24];
  uint8_t expr_len;
} BackendDwarfLoc;
typedef struct { unsigned char *data; size_t size, capacity; } BackendDwarfBytes;
typedef struct {
  unsigned section, target, type;
  size_t offset;
  int64_t addend;
} BackendDwarfRelocation;
typedef struct BackendDwarf BackendDwarf;
typedef struct {
  BackendDwarfBytes sections[BACKEND_DWARF_SECTION_COUNT];
  BackendDwarfRelocation *relocations;
  size_t relocation_count, relocation_capacity;
} BackendDwarfOutput;
BackendDwarf *backend_dwarf_create(void);
/* AArch64 frames: stp x29, x30, [sp, #-16]!; mov x29, sp ... mov sp, x29; ldp; ret. */
BackendDwarf *backend_dwarf_create_a64(void);
BackendDwarf *backend_dwarf_create_rv64(void);
/* RV32 uses the RV64 fixed 16-byte frame with word-sized saves. */
BackendDwarf *backend_dwarf_create_rv32(void);
/* Thumb: push {r3-r11,lr}; subw r11,sp,#4092; final pop {r3-r11,pc}.
   Frame base is r11+4092; no epilogue marker is needed. */
BackendDwarf *backend_dwarf_create_t32(void);
void backend_dwarf_free(BackendDwarf *);
/* Best-effort capacity hints for rows, functions and variables; never sets failed. */
void backend_dwarf_reserve(BackendDwarf *, size_t rows, size_t functions, size_t variables);
/* All offsets are relative to this object's .text. Functions cannot overlap.
   x86-64 frames begin with push rbp; mov rbp,rsp and end with leave; ret.
   Epilogue offsets mark the first epilogue instruction. Relocation types
   are x86-64 R_X86_64_32/64; target writers map them to native ELF types. */
bool backend_dwarf_begin(BackendDwarf *, size_t begin, const char *name,
                         const char *path, unsigned line, unsigned column);
void backend_dwarf_return_type(BackendDwarf *, unsigned type);
bool backend_dwarf_line(BackendDwarf *, size_t pc, const char *path,
                        unsigned line, unsigned column, bool prologue_end);
/* Marks the first frame-establishing instruction after an optional entry guard. */
bool backend_dwarf_prologue(BackendDwarf *, size_t pc);
bool backend_dwarf_epilogue(BackendDwarf *, size_t leave_pc);
bool backend_dwarf_end(BackendDwarf *, size_t end);
/* Type ids are nonzero; zero means unknown and suppresses dependent variables.
   Composite types reserve their member slots so nested types may be created
   before the members are filled in. */
unsigned backend_dwarf_base_type(BackendDwarf *, const char *name,
                                 unsigned encoding, unsigned size);
unsigned backend_dwarf_pointer_type(BackendDwarf *, unsigned target);
unsigned backend_dwarf_struct_type(BackendDwarf *, const char *name,
                                   uint64_t size, unsigned members);
bool backend_dwarf_member(BackendDwarf *, unsigned type, unsigned index,
                          const char *name, unsigned member_type, uint64_t offset);
unsigned backend_dwarf_union_type(BackendDwarf *, const char *name,
                                  uint64_t size, unsigned members);
unsigned backend_dwarf_array_type(BackendDwarf *, unsigned element, uint64_t count);
unsigned backend_dwarf_enum_type(BackendDwarf *, const char *name, unsigned base,
                                 uint64_t size, unsigned enumerators);
bool backend_dwarf_enumerator(BackendDwarf *, unsigned type, unsigned index,
                              const char *name, int64_t value);
/* A variable of the active function at a fixed frame-base-relative offset.
   A nonempty [scope_begin, scope_end) text range nests it in a lexical block;
   otherwise it is visible in the whole function. */
bool backend_dwarf_variable(BackendDwarf *, const char *name, unsigned type,
                            int64_t frame_offset, bool parameter,
                            size_t scope_begin, size_t scope_end);
/* A variable or parameter described by PC-indexed DWARF location expressions.
   When locs is empty and parameter is true, emits an optimized-out parameter DIE
   so debuggers retain the full function signature. */
bool backend_dwarf_variable_locs(BackendDwarf *, const char *name, unsigned type,
                                 bool parameter, size_t scope_begin, size_t scope_end,
                                 const BackendDwarfLoc *locs, size_t loc_count);
/* Target-accurate DWARF register numbers and location expression builders. */
int backend_dwarf_reg_number(const BackendDwarf *, unsigned internal_reg);
uint8_t backend_dwarf_expr_reg(const BackendDwarf *, uint8_t *out, size_t cap,
                               unsigned internal_reg, bool indirect);
uint8_t backend_dwarf_expr_fbreg(uint8_t *out, size_t cap, int64_t offset, bool deref);
uint8_t backend_dwarf_expr_const(uint8_t *out, size_t cap, uint64_t val, bool is_signed);
uint8_t backend_dwarf_expr_pair(uint8_t *out, size_t cap,
                                const uint8_t *lo, uint8_t lo_len,
                                const uint8_t *hi, uint8_t hi_len,
                                uint8_t piece_bytes);
/* Output must initially be zeroed. Failure frees and zeros every output field.
   Relocation target indexes identify sections above, not ELF symbol indexes;
   callers map these to their final local section symbols. */
bool backend_dwarf_finish(BackendDwarf *, BackendDwarfOutput *);
void backend_dwarf_output_free(BackendDwarfOutput *);
#endif
