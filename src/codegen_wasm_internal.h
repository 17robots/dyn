#ifndef DYN_CODEGEN_WASM_INTERNAL_H
#define DYN_CODEGEN_WASM_INTERNAL_H

#include "backend/output.h"
#include "dyn_int128.h"
#include "ir.h"
#include <setjmp.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

void wasm_cg_allocation_failure(void);
void *wasm_cg_allocate(size_t n);
void *wasm_cg_calloc(size_t n, size_t size);
void *wasm_cg_reallocate(void *old, size_t n);
void wasm_cg_free(void *p);
char *wasm_cg_strdup(const char *s);

#define malloc wasm_cg_allocate
#define calloc wasm_cg_calloc
#define realloc wasm_cg_reallocate
#define free wasm_cg_free
#define strdup wasm_cg_strdup

typedef struct {
  unsigned char *p;
  size_t n, cap;
} WB;
typedef struct {
  uint32_t type, offset, symbol;
  int32_t addend;
} WR;
typedef struct {
  WR *p;
  size_t n, cap;
} WRs;
typedef struct {
  char *name;
  unsigned kind, flags, index, offset, size;
} WSym;
typedef struct {
  unsigned break_depth, continue_depth;
  size_t defer_count;
} WLoop;
typedef struct {
  size_t start, end, reloc_start, reloc_end;
} WSpan;
typedef struct {
  const DynIrProgram *ir;
  const DynSource *source;
  bool failed, unwinding, base_used;
  WB code, data, types, imports, exports;
  unsigned type_count, import_count, export_count;
  WSym *symbols;
  size_t ns, cs;
  unsigned *fn_symbol, *fn_index, *fn_type, *global_symbol, *string_symbol;
  uint8_t *fn_mv;
  size_t fn_cur;
  unsigned stack_symbol, stack_low_symbol, init_symbol, guard_symbol,
      init_index;
  unsigned browser_console_fn, browser_console_sym;
  bool has_browser_console;
  WB body, localtypes;
  size_t temp_cursor;
  WRs relocs, bodyrelocs;
  unsigned param_count, base, frame, depth;
  unsigned *localoffset, *localalias, *captured;
  uint32_t *captured_gen, body_gen;
  unsigned *static_literal;
  uint32_t *defers;
  size_t ndefer;
  WLoop *loops;
  const DynIrFunction *function;
  unsigned return_ptr;
  size_t frame_patch, prologue_end, prologue_relocs;
  WSpan *restores;
  size_t restore_count, restore_cap;
} WG;

void wasm_cg_wn(WB *b, const void *p, size_t n);
DynType wasm_cg_wtag(WG *g, DynType t);
bool wasm_cg_wsign(DynType t);
unsigned wasm_cg_wvt(WG *g, DynType t);
void wasm_cg_op(WG *g, unsigned c);
void wasm_cg_get(WG *g, unsigned n);
void wasm_cg_set(WG *g, unsigned n);
unsigned wasm_cg_tmp(WG *g, unsigned vt);
unsigned wasm_cg_save(WG *g, unsigned vt);
void wasm_cg_icon(WG *g, uint64_t v, unsigned vt);
unsigned wasm_cg_constant(WG *g, uint64_t v, unsigned vt);
unsigned wasm_cg_offset(WG *g, unsigned p, unsigned n);
unsigned wasm_cg_slot(WG *g, unsigned n, unsigned a);
unsigned wasm_cg_load(WG *g, unsigned p, DynType t);
void wasm_cg_store(WG *g, unsigned p, unsigned v, DynType t);
void wasm_cg_begin(WG *g, unsigned c, unsigned type);
void wasm_cg_end(WG *g);
void wasm_cg_guard(WG *g);
void wasm_cg_branch(WG *g, unsigned depth, bool cond);
unsigned wasm_cg_normalize(WG *g, unsigned v, DynType t);
unsigned wasm_cg_float_constant(WG *g, double value, unsigned vt);
unsigned wasm_cg_convert(WG *g, unsigned v, DynType from, DynType to, bool bitcast);

bool wasm_w128(DynType t);
unsigned wasm_w128_pack(WG *g, unsigned lo, unsigned hi);
unsigned wasm_w128_lo(WG *g, unsigned p);
unsigned wasm_w128_hi(WG *g, unsigned p);
void wasm_w128_neg_words(WG *g, unsigned lo, unsigned hi, unsigned *olo, unsigned *ohi);
unsigned wasm_w128_binary(WG *g, DynOperator o, DynType t, DynType rt,
                          unsigned lp, unsigned rp, bool wrap, bool proven);
unsigned wasm_w128_convert(WG *g, unsigned v, DynType from, DynType to);

bool wasm_assembly_write(WG *g, const char *path, unsigned init_type);

#endif
