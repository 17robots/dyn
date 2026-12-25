#ifndef DYN_WASM_SSA_H
#define DYN_WASM_SSA_H

#include "ir.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
  uint32_t type;
  uint32_t offset;
  uint32_t symbol;
  int32_t addend;
} WasmSsaReloc;

typedef struct {
  unsigned char *code;
  size_t code_len, code_cap;
  unsigned char *local_types;
  size_t local_count, local_cap;
  WasmSsaReloc *relocs;
  size_t reloc_count, reloc_cap;
} WasmSsaBody;

typedef struct {
  uint32_t offset;
  DynType type;
  unsigned char vt;
} WasmMvLeaf;

bool wasm_mv_leaves(const DynIrProgram *ir, DynType type, WasmMvLeaf out[4], unsigned *count);

typedef unsigned (*WasmSsaSigFn)(void *user, DynType ret, const DynType *args, unsigned n);

typedef struct WasmSsaSession WasmSsaSession;

WasmSsaSession *wasm_ssa_begin(const DynSource *source, const DynIrProgram *ir,
                               const unsigned *fn_symbol, const unsigned *global_symbol,
                               const unsigned *string_symbol, const unsigned *static_literal,
                               const uint8_t *fn_mv,
                               bool has_init, unsigned init_symbol,
                               unsigned stack_symbol, unsigned stack_low_symbol,
                               bool has_browser_console, unsigned browser_console_sym,
                               bool debug);
void wasm_ssa_end(WasmSsaSession *session);
bool wasm_ssa_emit_function(WasmSsaSession *session, size_t fn_idx,
                            WasmSsaSigFn intern_sig, void *sig_user,
                            WasmSsaBody *out);
void wasm_ssa_body_free(WasmSsaBody *body);

#endif
