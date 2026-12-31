#include "ssa_internal.h"
#include "wasm_ssa.h"

/* WebAssembly SSA backend emitter.
   Consumes optimized target-neutral SSA IR from ssa_prepare_wasm() and emits
   WebAssembly bytecode directly into a WasmSsaBody buffer (standard linking v2
   code relocations) for integration with codegen_wasm.c and codegen_wasm_asm.c.

   Pipeline per function:
     1. Validate all live SSA ops and split any remaining critical edges into
        blocks with live SO_PHI values.
     2. Check CFG reducibility (dominator back-edge removal leaves a DAG) and
        build a hierarchical loop-tree contiguous block layout L[0..n-1].
     3. Run Stackifier scope placement (WebAssembly `block` / `loop` nesting)
        with explicit label-stack verification.
     4. Classify SSA integer values into native Wasm i32 (WV_I32_U / WV_I32_S)
        vs i64 (WV_I64) plus f32/f64/v128, stackify single-use expression trees
        onto the Wasm operand stack, and allocate/reuse typed Wasm locals via
        linear-scan liveness.
     5. Emit Wasm bytecode (omitting __stack_pointer prologue/epilogue whenever
        no live SO_FRAME survives SROA and frame compaction). */

struct WasmSsaSession {
  BackendContext ctx;
  SsaPool pool;
  const DynSource *source;
  const DynIrProgram *ir;
  unsigned saved_pointer_bits;
  unsigned stack_symbol;
  unsigned stack_low_symbol;
  unsigned *fn_syms;
  unsigned *glob_syms;
  bool *glob_tls;
  uint32_t *lit_offs;
};

static bool wasm_mv_collect(const DynIrProgram *ir, DynType t, uint32_t base_off,
                            WasmMvLeaf out[4], unsigned *count, unsigned depth) {
  if (depth > 16 || t == DYN_TYPE_VOID) return false;
  if (!ssa_wasm_agg(ir, t)) {
    if (*count >= 4) return false;
    DynType st = storage_type(ir, t);
    unsigned char vt = (st == DYN_TYPE_I64 || st == DYN_TYPE_U64) ? 0x7e :
                       st == DYN_TYPE_F32 ? 0x7d : st == DYN_TYPE_F64 ? 0x7c : 0x7f;
    out[(*count)++] = (WasmMvLeaf){base_off, t, vt};
    return true;
  }
  if (t == DYN_TYPE_STRING || dyn_type_is_slice(t)) {
    if (*count + 2 > 4) return false;
    out[(*count)++] = (WasmMvLeaf){base_off, DYN_TYPE_RAWPTR, 0x7f};
    out[(*count)++] = (WasmMvLeaf){base_off + 4u, DYN_TYPE_USIZE, 0x7f};
    return true;
  }
  if (dyn_type_is_struct(t) && t - DYN_TYPE_STRUCT_BASE < ir->struct_count) {
    const DynIrStruct *st = &ir->structs[t - DYN_TYPE_STRUCT_BASE];
    if (st->packed || st->is_union || st->field_count == 0) return false;
    uint32_t off = 0;
    for (uint32_t i = 0; i < st->field_count; ++i) {
      DynType ft = ir->fields[st->field_start + i].type;
      uint32_t fsz = 0, fal = 1;
      if (!layout(ir, ft, &fsz, &fal, 0) || fsz == 0) return false;
      off = (off + fal - 1u) & ~(fal - 1u);
      if (!wasm_mv_collect(ir, ft, base_off + off, out, count, depth + 1)) return false;
      off += fsz;
    }
    return true;
  }
  if (dyn_type_is_array(t) && t - DYN_TYPE_ARRAY_BASE < ir->array_count) {
    const DynIrArray *ar = &ir->arrays[t - DYN_TYPE_ARRAY_BASE];
    if (ar->length == 0 || ar->length > 4) return false;
    uint32_t esz = 0, eal = 1;
    if (!layout(ir, ar->element, &esz, &eal, 0) || esz == 0) return false;
    for (uint64_t i = 0; i < ar->length; ++i) {
      if (!wasm_mv_collect(ir, ar->element, base_off + (uint32_t)(i * esz), out, count, depth + 1))
        return false;
    }
    return true;
  }
  return false;
}

bool wasm_mv_leaves(const DynIrProgram *ir, DynType type, WasmMvLeaf out[4], unsigned *count) {
  *count = 0;
  if (!ssa_wasm_sret(ir, type)) return false;
  unsigned saved_bits = backend_pointer_bits;
  backend_pointer_bits = 32;
  bool ok = wasm_mv_collect(ir, type, 0, out, count, 0);
  backend_pointer_bits = saved_bits;
  return ok && *count >= 2 && *count <= 4;
}

WasmSsaSession *wasm_ssa_begin(const DynSource *source, const DynIrProgram *ir,
                               const unsigned *fn_symbol, const unsigned *global_symbol,
                               const unsigned *string_symbol, const unsigned *static_literal,
                               const uint8_t *fn_mv,
                               bool has_init, unsigned init_symbol,
                               unsigned stack_symbol, unsigned stack_low_symbol,
                               bool has_browser_console, unsigned browser_console_sym,
                               bool debug) {
  WasmSsaSession *sess = calloc(1, sizeof(*sess));
  if (!sess) return NULL;
  size_t nf = ir->function_count ? ir->function_count : 1;
  size_t ng = ir->global_count ? ir->global_count : 1;
  size_t ne = ir->expression_count ? ir->expression_count : 1;
  sess->fn_syms = calloc(nf, sizeof(unsigned));
  sess->glob_syms = calloc(ng, sizeof(unsigned));
  sess->glob_tls = calloc(ng, sizeof(bool));
  sess->lit_offs = calloc(ne, sizeof(uint32_t));
  if (!sess->fn_syms || !sess->glob_syms || !sess->glob_tls || !sess->lit_offs) {
    free(sess->fn_syms); free(sess->glob_syms); free(sess->glob_tls); free(sess->lit_offs); free(sess);
    return NULL;
  }
  for (size_t i = 0; i < ir->function_count; ++i)
    sess->fn_syms[i] = fn_symbol[i] != UINT32_MAX ? fn_symbol[i] + 1u : 0u;
  for (size_t i = 0; i < ir->global_count; ++i)
    sess->glob_syms[i] = global_symbol[i] + 1u;
  if (static_literal) {
    for (size_t i = 0; i < ir->expression_count; ++i)
      sess->lit_offs[i] = static_literal[i] != UINT32_MAX ? static_literal[i] + 1u : 0u;
  }
  sess->source = source;
  sess->ir = ir;
  sess->saved_pointer_bits = backend_pointer_bits;
  sess->stack_symbol = stack_symbol;
  sess->stack_low_symbol = stack_low_symbol;
  backend_pointer_bits = 32;
  layout_cache_begin(ir);

  BackendContext *ctx = &sess->ctx;
  ctx->wasm = true;
  ctx->active_ir = ir;
  ctx->debug_mode = debug;
  ctx->entry_function = SIZE_MAX;
  ctx->runtime_support = source->context.runtime_support;
  ctx->vectorize = true;
  ctx->optimization_remarks = source->context.optimization && source->context.optimization->remarks;
  ctx->function_symbols = sess->fn_syms;
  ctx->global_symbols = sess->glob_syms;
  ctx->global_tls = sess->glob_tls;
  ctx->literal_offsets = sess->lit_offs;
  ctx->initializer_symbol = has_init ? init_symbol + 1u : 0u;
  ctx->wasm_string_symbols = string_symbol;
  ctx->wasm_fn_mv = fn_mv;
  ctx->wasm_has_browser_console = has_browser_console;
  ctx->wasm_browser_console_sym = browser_console_sym;
  return sess;
}

void wasm_ssa_end(WasmSsaSession *sess) {
  if (!sess) return;
  ssa_pool_drain(&sess->pool);
  layout_cache_end();
  backend_pointer_bits = sess->saved_pointer_bits;
  free(sess->fn_syms);
  free(sess->glob_syms);
  free(sess->glob_tls);
  free(sess->lit_offs);
  free(sess);
}

void wasm_ssa_body_free(WasmSsaBody *body) {
  if (!body) return;
  free(body->code);
  free(body->local_types);
  free(body->relocs);
  *body = (WasmSsaBody){0};
}

/* ---- Bytecode & Relocation Buffer Helpers ---- */

static bool wb_grow(unsigned char **p, size_t *cap, size_t need) {
  if (need <= *cap) return true;
  size_t nc = *cap ? *cap : 256;
  while (nc < need) {
    if (nc > SIZE_MAX / 2) return false;
    nc *= 2;
  }
  unsigned char *q = realloc(*p, nc);
  if (!q) return false;
  *p = q; *cap = nc;
  return true;
}

typedef enum {
  WV_NONE = 0,
  WV_I32_U,  /* Wasm i32 holding zero-extended u32 (0 .. 2^32-1) */
  WV_I32_S,  /* Wasm i32 holding sign-extended i32 (-2^31 .. 2^31-1) */
  WV_I64,    /* Wasm i64 */
  WV_F32,    /* Wasm f32 */
  WV_F64,    /* Wasm f64 */
  WV_V128,   /* Wasm v128 */
} WasmValKind;

static unsigned wv_valtype(WasmValKind k) {
  switch (k) {
  case WV_I32_U: case WV_I32_S: return 0x7f;
  case WV_I64: return 0x7e;
  case WV_F32: return 0x7d;
  case WV_F64: return 0x7c;
  case WV_V128: return 0x7b;
  default: return 0;
  }
}

static unsigned wasm_dyn_valtype(const DynIrProgram *ir, DynType t) {
  t = storage_type(ir, t);
  if (t == DYN_TYPE_I64 || t == DYN_TYPE_U64) return 0x7e;
  if (t == DYN_TYPE_F32) return 0x7d;
  if (t == DYN_TYPE_F64) return 0x7c;
  return 0x7f;
}

typedef struct {
  uint32_t open_pos;
  uint32_t close_pos;
  uint32_t target_blk;
  bool is_loop;
} WasmScope;

typedef struct {
  WasmSsaSession *sess;
  Ssa *s;
  WasmSsaBody *out;
  WasmSsaSigFn intern_sig;
  void *sig_user;
  bool failed;

  uint32_t param_count;
  uint32_t frame_bytes;     /* 16-byte aligned frame size, 0 if frameless */
  uint32_t base_local;      /* Wasm local holding frame base, or UINT32_MAX */

  /* Layout & Stackifier state */
  uint32_t *layout;         /* L[0..n-1] */
  uint32_t *pos;            /* pos[block_id] = index in L, or UINT32_MAX */
  uint32_t n;
  WasmScope *scopes;
  uint32_t scope_count;
  WasmScope *stack;         /* active open Wasm scopes */
  uint32_t stack_depth;
  uint32_t stack_cap;

  /* Value metadata */
  WasmValKind *kind;
  bool *inlined;
  uint32_t *local_of;       /* Wasm local index per SSA value, or UINT32_MAX */
  uint32_t *use_count;

  /* Persistent scratch locals (allocated lazily on demand) */
  uint32_t tmp_i32[4], tmp_i64[6], tmp_f32[6], tmp_f64[6], tmp_v128[2];

  /* Peephole state for fusing consecutive `local.set L; local.get L` -> `local.tee L`. */
  size_t last_set_off, last_set_end;
  uint32_t last_set_loc;
} WasmEmit;

static void we_byte(WasmEmit *e, unsigned v) {
  if (e->failed) return;
  if (!wb_grow(&e->out->code, &e->out->code_cap, e->out->code_len + 1)) { e->failed = true; return; }
  e->out->code[e->out->code_len++] = (unsigned char)v;
}

static void we_u(WasmEmit *e, uint64_t v) {
  do {
    unsigned c = (unsigned)(v & 127u);
    v >>= 7;
    we_byte(e, c | (v ? 128u : 0u));
  } while (v);
}

static void we_s(WasmEmit *e, int64_t v) {
  bool more;
  do {
    unsigned c = (unsigned)(v & 127);
    v >>= 7;
    more = !((v == 0 && !(c & 64)) || (v == -1 && (c & 64)));
    we_byte(e, c | (more ? 128u : 0u));
  } while (more);
}

static void we_p5(WasmEmit *e, uint32_t v) {
  for (int i = 0; i < 4; ++i) {
    we_byte(e, (v & 127u) | 128u);
    v >>= 7;
  }
  we_byte(e, v & 15u);
}

static void we_reloc(WasmEmit *e, uint32_t type, uint32_t sym, int32_t addend) {
  if (e->failed) return;
  if (e->out->reloc_count == e->out->reloc_cap) {
    size_t nc = e->out->reloc_cap ? e->out->reloc_cap * 2 : 32;
    WasmSsaReloc *q = realloc(e->out->relocs, nc * sizeof(*q));
    if (!q) { e->failed = true; return; }
    e->out->relocs = q; e->out->reloc_cap = nc;
  }
  e->out->relocs[e->out->reloc_count++] = (WasmSsaReloc){type, (uint32_t)e->out->code_len, sym, addend};
  we_p5(e, 0);
}

static uint32_t we_alloc_local(WasmEmit *e, unsigned vt) {
  if (e->failed) return 0;
  if (!wb_grow(&e->out->local_types, &e->out->local_cap, e->out->local_count + 1)) {
    e->failed = true;
    return 0;
  }
  uint32_t idx = e->param_count + (uint32_t)e->out->local_count;
  e->out->local_types[e->out->local_count++] = (unsigned char)vt;
  return idx;
}

static uint32_t we_scratch(WasmEmit *e, unsigned vt, unsigned slot) {
  uint32_t *arr = vt == 0x7f ? e->tmp_i32 : vt == 0x7e ? e->tmp_i64 :
                  vt == 0x7d ? e->tmp_f32 : vt == 0x7c ? e->tmp_f64 : e->tmp_v128;
  if (arr[slot] == UINT32_MAX) arr[slot] = we_alloc_local(e, vt);
  return arr[slot];
}

static void we_get(WasmEmit *e, uint32_t loc) {
  if (!e->failed && e->last_set_off != SIZE_MAX && e->out->code_len == e->last_set_end &&
      e->last_set_loc == loc && e->out->code[e->last_set_off] == 0x21) {
    e->out->code[e->last_set_off] = 0x22; /* local.set L; local.get L -> local.tee L */
    e->last_set_off = SIZE_MAX;
    return;
  }
  we_byte(e, 0x20); we_u(e, loc);
}
static void we_set(WasmEmit *e, uint32_t loc) {
  size_t off = e->out->code_len;
  we_byte(e, 0x21); we_u(e, loc);
  if (!e->failed) {
    e->last_set_off = off;
    e->last_set_end = e->out->code_len;
    e->last_set_loc = loc;
  }
}
static void we_tee(WasmEmit *e, uint32_t loc) { we_byte(e, 0x22); we_u(e, loc); }
static void we_i32_const(WasmEmit *e, int32_t v) { we_byte(e, 0x41); we_s(e, v); }
static void we_i64_const(WasmEmit *e, int64_t v) { we_byte(e, 0x42); we_s(e, v); }
static void we_f32_bits(WasmEmit *e, uint32_t bits) {
  we_byte(e, 0x43);
  for (unsigned i = 0; i < 4; ++i) we_byte(e, (bits >> (i * 8)) & 0xffu);
}
static void we_f64_bits(WasmEmit *e, uint64_t bits) {
  we_byte(e, 0x44);
  for (unsigned i = 0; i < 8; ++i) we_byte(e, (unsigned)((bits >> (i * 8)) & 0xffu));
}

static void we_simd_op(WasmEmit *e, unsigned sub) {
  we_byte(e, 0xfd);
  we_u(e, sub);
}

/* Emit stack-frame restore epilogue before `return` when frame_bytes > 0. */
static void we_emit_epilogue(WasmEmit *e) {
  if (!e->frame_bytes) return;
  we_get(e, e->base_local);
  we_i32_const(e, (int32_t)e->frame_bytes);
  we_byte(e, 0x6a); /* i32.add */
  we_byte(e, 0x24); /* global.set __stack_pointer */
  we_reloc(e, 7, e->sess->stack_symbol, 0);
}

/* Emit stack-frame prologue when frame_bytes > 0. */
static void we_emit_prologue(WasmEmit *e) {
  if (!e->frame_bytes) return;
  uint32_t old = we_scratch(e, 0x7f, 0);
  we_byte(e, 0x23); /* global.get __stack_pointer */
  we_reloc(e, 7, e->sess->stack_symbol, 0);
  we_tee(e, old);
  we_i32_const(e, (int32_t)e->frame_bytes);
  we_byte(e, 0x4f); /* i32.ge_u */
  we_byte(e, 0x45); we_byte(e, 0x04); we_byte(e, 0x40); we_byte(e, 0x00); we_byte(e, 0x0b);
  we_get(e, old);
  we_i32_const(e, (int32_t)e->frame_bytes);
  we_byte(e, 0x6b); /* i32.sub */
  we_tee(e, e->base_local);
  we_byte(e, 0x41); /* i32.const __stack_low */
  we_reloc(e, 4, e->sess->stack_low_symbol, 0);
  we_byte(e, 0x4f); /* i32.ge_u */
  we_byte(e, 0x45); we_byte(e, 0x04); we_byte(e, 0x40); we_byte(e, 0x00); we_byte(e, 0x0b);
  we_get(e, e->base_local);
  we_byte(e, 0x24); /* global.set __stack_pointer */
  we_reloc(e, 7, e->sess->stack_symbol, 0);
}

/* ---- SIMD Opcode Lookup (matching codegen_wasm.c / codegen_wasm_asm.c) ---- */

static unsigned we_simd_bin_op(DynOperator op, DynType elem) {
  if (op == DYN_OP_BIT_AND) return 78;
  if (op == DYN_OP_BIT_OR) return 80;
  if (op == DYN_OP_BIT_XOR) return 81;
  switch (elem) {
  case DYN_TYPE_U8: case DYN_TYPE_I8:
    return op == DYN_OP_ADD ? 110 : op == DYN_OP_SUB ? 113 : 0;
  case DYN_TYPE_U16: case DYN_TYPE_I16:
    return op == DYN_OP_ADD ? 142 : op == DYN_OP_SUB ? 145 : op == DYN_OP_MUL ? 149 : 0;
  case DYN_TYPE_U32: case DYN_TYPE_I32:
    return op == DYN_OP_ADD ? 174 : op == DYN_OP_SUB ? 177 : op == DYN_OP_MUL ? 181 : 0;
  case DYN_TYPE_U64: case DYN_TYPE_I64:
    return op == DYN_OP_ADD ? 206 : op == DYN_OP_SUB ? 209 : op == DYN_OP_MUL ? 213 : 0;
  case DYN_TYPE_F32:
    return op == DYN_OP_ADD ? 228 : op == DYN_OP_SUB ? 229 : op == DYN_OP_MUL ? 230 : op == DYN_OP_DIV ? 231 : 0;
  case DYN_TYPE_F64:
    return op == DYN_OP_ADD ? 240 : op == DYN_OP_SUB ? 241 : op == DYN_OP_MUL ? 242 : op == DYN_OP_DIV ? 243 : 0;
  default: return 0;
  }
}

static unsigned we_simd_unary_op(DynOperator op, DynType elem) {
  if (op == DYN_OP_BIT_NOT) return 77;
  if (op != DYN_OP_NEG) return 0;
  switch (elem) {
  case DYN_TYPE_U8: case DYN_TYPE_I8: return 97;
  case DYN_TYPE_U16: case DYN_TYPE_I16: return 129;
  case DYN_TYPE_U32: case DYN_TYPE_I32: return 161;
  case DYN_TYPE_U64: case DYN_TYPE_I64: return 193;
  case DYN_TYPE_F32: return 225;
  case DYN_TYPE_F64: return 237;
  default: return 0;
  }
}

static unsigned we_simd_splat_op(DynType elem) {
  switch (elem) {
  case DYN_TYPE_U8: case DYN_TYPE_I8: return 15;
  case DYN_TYPE_U16: case DYN_TYPE_I16: return 16;
  case DYN_TYPE_U32: case DYN_TYPE_I32: return 17;
  case DYN_TYPE_U64: case DYN_TYPE_I64: return 18;
  case DYN_TYPE_F32: return 19;
  case DYN_TYPE_F64: return 20;
  default: return 0;
  }
}

static unsigned we_simd_ext_unary_op(int sop, DynType vt) {
  if (sop == 2) { /* ABS */
    switch (vt) {
    case DYN_TYPE_F32X4: return 224;
    case DYN_TYPE_F64X2: return 236;
    case DYN_TYPE_I32X4: return 160;
    case DYN_TYPE_I16X8: return 128;
    case DYN_TYPE_I8X16: return 96;
    default: return 0;
    }
  }
  if (sop == 3) { /* SQRT */
    return vt == DYN_TYPE_F32X4 ? 227 : vt == DYN_TYPE_F64X2 ? 239 : 0;
  }
  if (sop == 11) { /* MOVEMASK -> *.bitmask */
    switch (vt) {
    case DYN_TYPE_U8X16: case DYN_TYPE_I8X16: return 100;
    case DYN_TYPE_U16X8: case DYN_TYPE_I16X8: return 132;
    case DYN_TYPE_U32X4: case DYN_TYPE_I32X4: case DYN_TYPE_F32X4: return 164;
    case DYN_TYPE_U64X2: case DYN_TYPE_I64X2: case DYN_TYPE_F64X2: return 196;
    default: return 0;
    }
  }
  return 0;
}

static unsigned we_simd_ext_bin_op(int sop, DynType vt) {
  if (sop == 0) { /* MIN */
    switch (vt) {
    case DYN_TYPE_F32X4: return 232;
    case DYN_TYPE_F64X2: return 244;
    case DYN_TYPE_I32X4: return 182;
    case DYN_TYPE_U32X4: return 183;
    case DYN_TYPE_I16X8: return 150;
    case DYN_TYPE_U8X16: return 119;
    default: return 0;
    }
  }
  if (sop == 1) { /* MAX */
    switch (vt) {
    case DYN_TYPE_F32X4: return 233;
    case DYN_TYPE_F64X2: return 245;
    case DYN_TYPE_I32X4: return 184;
    case DYN_TYPE_U32X4: return 185;
    case DYN_TYPE_I16X8: return 152;
    case DYN_TYPE_U8X16: return 121;
    default: return 0;
    }
  }
  if (sop >= 4 && sop <= 8) { /* EQ, LT, LE, GT, GE */
    if (vt == DYN_TYPE_F32X4) {
      static const unsigned fops[5] = {65, 67, 69, 68, 70};
      return fops[sop - 4];
    }
    if (vt == DYN_TYPE_I32X4) {
      static const unsigned iops[5] = {55, 57, 61, 59, 63};
      return iops[sop - 4];
    }
    if (vt == DYN_TYPE_U8X16 && sop == 4) return 35;
  }
  return 0;
}

/* ---- Phase 1: Validate Live Ops & Split Remaining Critical Phi Edges ---- */

static bool wasm_ops_supported(Ssa *s, const uint32_t *order, uint32_t n) {
  for (uint32_t i = 0; i < n; ++i) {
    const SsaBlock *b = &s->blocks[order[i]];
    if (b->kind != SB_PLAIN && b->kind != SB_IF && b->kind != SB_SWITCH &&
        b->kind != SB_RETURN && b->kind != SB_EXIT)
      return false;
    SSA_FOR_VAL(s, b, vid) {
      const SsaValue *v = &s->values[vid];
      if (v->dead) continue;
      if (v->cls == SC_V256) return false;
      switch (v->op) {
      case SO_CONST: case SO_PARAM: case SO_PHI: case SO_COPY:
      case SO_ADD: case SO_SUB: case SO_MUL: case SO_AND: case SO_OR: case SO_XOR:
      case SO_SHL: case SO_SHR: case SO_SAR: case SO_DIV: case SO_REM:
      case SO_NEG: case SO_NOT: case SO_BSWAP: case SO_BITOP: case SO_EXT:
      case SO_CMP: case SO_FCMP:
      case SO_FADD: case SO_FSUB: case SO_FMUL: case SO_FDIV: case SO_FNEG:
      case SO_ITOF: case SO_FTOI: case SO_FCVT: case SO_BITS:
      case SO_ADDO: case SO_SUBO: case SO_MULO:
      case SO_CHECK: case SO_CHECK_SHL:
      case SO_LOAD: case SO_STORE: case SO_VLOAD: case SO_VSTORE:
      case SO_FRAME: case SO_SYMBOL: case SO_LEA:
      case SO_RESULT: case SO_COPYMEM: case SO_ZEROMEM:
      case SO_PANIC: case SO_TRAP: case SO_MULH: case SO_SELECT:
      case SO_VLOAD_VEC: case SO_VSTORE_VEC:
        break;
      case SO_VLOOP: {
        const uint32_t *w = &s->lists[ssa_val_list(s, v)];
        uint32_t bases = w[0], ops = w[3], bytes = w[18] & 0xff;
        const uint32_t *stride = w + 4, *program = w + VP_HEADER;
        if (bytes != 4 && bytes != 8) return false;
        for (uint32_t k = 0; k < bases; ++k)
          if (stride[k] != bytes && stride[k] != 2 * bytes) return false;
        for (uint32_t j = 0; j < ops; ++j) {
          uint32_t op = program[VP_WORDS * j];
          if (op == VP_STORE3 || op == VP_MUL32 || op == VP_SREM_C) return false;
        }
        break;
      }
      case SO_MATH: {
        DynMathIntrinsic k = (DynMathIntrinsic)ssa_aux(s, v);
        if (k != DYN_MATH_INTRINSIC_SQRT && k != DYN_MATH_INTRINSIC_FLOOR &&
            k != DYN_MATH_INTRINSIC_CEIL && k != DYN_MATH_INTRINSIC_TRUNC &&
            k != DYN_MATH_INTRINSIC_COPYSIGN)
          return false;
        break;
      }
      case SO_CALL: {
        int64_t a2 = ssa_aux2(s, v);
        if (a2 == 1) {
          int64_t rt = ssa_aux(s, v);
          if (rt != 7 && rt != 8) return false; /* fmod / fmodf only */
        } else if (a2 != 0 && a2 != 2) {
          return false;
        }
        break;
      }
      case SO_SIMD:
      case SO_VOP: {
        DynType vt = (DynType)ssa_aux(s, v);
        int64_t op_raw = ssa_aux2(s, v);
        if (dyn_simd_bytes(vt) != 16) return false;
        DynType elem = dyn_simd_elem(vt);
        if (v->op == SO_VOP && op_raw == -1) {
          if (!we_simd_splat_op(elem)) return false;
          break;
        }
        if (op_raw >= 64) {
          int sop = ((int)op_raw & 0xff) - 64;
          if ((sop == 19 || sop == 20) && v->op == SO_VOP) break; /* i*x*.shl/shr_{s,u} */
          if (sop == 10 && v->op == SO_VOP) break; /* v128.bitselect */
          if (sop == 12 && v->op == SO_VOP && vt == DYN_TYPE_U8X16) break; /* i8x16.swizzle */
          if (sop == 11 && v->op == SO_VOP) {
            if (!we_simd_ext_unary_op(sop, vt)) return false;
            break;
          }
          bool unary = (v->op == SO_SIMD ? v->c < 0 : v->b < 0);
          if (unary ? !we_simd_ext_unary_op(sop, vt) : !we_simd_ext_bin_op(sop, vt))
            return false;
          break;
        }
        DynOperator op = (DynOperator)op_raw;
        bool unary = (v->op == SO_SIMD ? v->c < 0 : v->b < 0);
        if (unary ? !we_simd_unary_op(op, elem) : !we_simd_bin_op(op, elem))
          return false;
        break;
      }
      default:
        return false;
      }
    }
  }
  return true;
}

static bool block_has_live_phi(const Ssa *s, uint32_t b) {
  const SsaBlock *blk = &s->blocks[b];
  SSA_FOR_VAL(s, blk, vid) {
    if (s->values[vid].op != SO_PHI) break;
    if (!s->values[vid].dead) return true;
  }
  return false;
}

/* Ensure NO multi-successor block (SB_IF or SB_SWITCH) branches directly to a
   block with live SO_PHI values. Also split self-edges on SB_PLAIN if needed?
   (SB_PLAIN self-loop `b -> b` is fine: phi copies execute before `br 0`!) */
static bool wasm_split_phi_edges(Ssa *s, uint32_t **order_io, uint32_t *n_io) {
  uint32_t *order = *order_io, n = *n_io;
  bool changed = false;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t u = order[i];
    uint8_t kind = s->blocks[u].kind;
    if (kind == SB_IF) {
      for (unsigned e = 0; e < 2; ++e) {
        uint32_t v = s->blocks[u].succ[e];
        if (v >= s->block_count || !block_has_live_phi(s, v)) continue;
        uint32_t mid = ssa_block(s);
        if (s->failed) return false;
        s->blocks[mid].kind = SB_PLAIN;
        s->blocks[mid].succ[0] = v;
        s->blocks[mid].sealed = true;
        s->blocks[mid].reachable = true;
        ssa_push(s, &s->blocks[mid].preds, u);
        if (s->failed) return false;
        s->blocks[u].succ[e] = mid;
        SsaBlock *vb = &s->blocks[v];
        for (uint32_t p = 0; p < vb->preds.count; ++p) {
          if (vb->preds.items[p] == u) {
            vb->preds.items[p] = mid;
            break;
          }
        }
        changed = true;
      }
    } else if (kind == SB_SWITCH) {
      uint32_t tbl = s->blocks[u].table;
      uint32_t entries = s->lists[tbl + 1];
      /* Collect unique targets of this switch that have live phis. */
      for (uint32_t k = 0; k <= entries; ++k) {
        uint32_t idx = k == 0 ? tbl + 2 : tbl + 3 + (k - 1);
        uint32_t v = s->lists[idx];
        if (v >= s->block_count || !block_has_live_phi(s, v)) continue;
        uint32_t mid = ssa_block(s);
        if (s->failed) return false;
        s->blocks[mid].kind = SB_PLAIN;
        s->blocks[mid].succ[0] = v;
        s->blocks[mid].sealed = true;
        s->blocks[mid].reachable = true;
        ssa_push(s, &s->blocks[mid].preds, u);
        if (s->failed) return false;
        /* Rewrite all switch slots targeting v to target mid. */
        if (s->lists[tbl + 2] == v) s->lists[tbl + 2] = mid;
        for (uint32_t m = 0; m < entries; ++m)
          if (s->lists[tbl + 3 + m] == v) s->lists[tbl + 3 + m] = mid;
        SsaBlock *vb = &s->blocks[v];
        for (uint32_t p = 0; p < vb->preds.count; ++p) {
          if (vb->preds.items[p] == u) {
            vb->preds.items[p] = mid;
            break;
          }
        }
        changed = true;
      }
    }
  }
  if (changed) {
    s->cfg_dirty = true;
    s->dom_valid = false;
    order = ssa_order(s, &n);
    if (!order || s->failed) return false;
    ssa_dominators(s, order, n);
    *order_io = order;
    *n_io = n;
  }
  return true;
}

/* ---- Phase 2: Reducibility Check & Hierarchical Loop-Tree Layout ---- */

typedef struct {
  Ssa *s;
  uint32_t n;
  uint32_t bc;
  bool *is_header;
  uint32_t *owner;        /* innermost enclosing loop header (or UINT32_MAX) for non-headers; for headers, same as parent_loop */
  uint32_t *loop_size;
  uint32_t *loop_end;     /* loop_end[H] = last L-index inside Loop(H) */
  uint32_t *layout;
  uint32_t *pos;
  uint32_t out_n;
  bool failed;
} WasmLayout;

static bool wl_in_loop(const WasmLayout *wl, uint32_t b, uint32_t scope) {
  if (scope == UINT32_MAX) return true;
  uint32_t cur = b;
  while (cur != UINT32_MAX) {
    if (cur == scope) return true;
    cur = wl->owner[cur];
  }
  return false;
}

/* Representative of block `b` inside `scope` (either a direct member of `scope`,
   or UINT32_MAX if `b` is not strictly inside `scope`). */
static uint32_t wl_rep(const WasmLayout *wl, uint32_t b, uint32_t scope) {
  if (b == scope) return UINT32_MAX;
  uint32_t cur = b;
  while (cur != UINT32_MAX) {
    uint32_t par = wl->owner[cur];
    if (par == scope) return cur;
    cur = par;
  }
  return UINT32_MAX;
}

static bool wl_check_reducible(Ssa *s, const uint32_t *order, uint32_t n) {
  uint32_t bc = s->block_count;
  uint8_t *color = calloc(bc, 1);
  uint32_t *stk_b = malloc((size_t)(n + 1) * sizeof(uint32_t));
  uint32_t *stk_e = malloc((size_t)(n + 1) * sizeof(uint32_t));
  if (!color || !stk_b || !stk_e) {
    free(color); free(stk_b); free(stk_e);
    return false;
  }
  bool reducible = true;
  for (uint32_t start_i = 0; start_i < n && reducible; ++start_i) {
    uint32_t root = order[start_i];
    if (color[root]) continue;
    uint32_t top = 0;
    color[root] = 1;
    stk_b[top] = root; stk_e[top] = 0; ++top;
    while (top && reducible) {
      uint32_t u = stk_b[top - 1];
      uint32_t ei = stk_e[top - 1];
      const SsaBlock *ub = &s->blocks[u];
      uint32_t sc = ssa_successors(s, ub);
      if (ei >= sc) {
        color[u] = 2;
        --top;
        continue;
      }
      stk_e[top - 1] = ei + 1;
      uint32_t v = ssa_successor(s, ub, ei);
      if (v >= bc || !s->blocks[v].reachable) continue;
      if (ssa_dominates(s, v, u)) continue; /* dominator back-edge removed */
      if (color[v] == 1) { reducible = false; break; }
      if (color[v] == 0) {
        color[v] = 1;
        stk_b[top] = v; stk_e[top] = 0; ++top;
      }
    }
  }
  free(color); free(stk_b); free(stk_e);
  return reducible;
}

/* Recursively lay out `scope` (UINT32_MAX = whole function, else loop header H). */
static void wl_emit_scope(WasmLayout *wl, uint32_t scope, const uint32_t *order, uint32_t n) {
  if (wl->failed) return;
  Ssa *s = wl->s;
  uint32_t bc = wl->bc;
  uint32_t start_pos = wl->out_n;
  if (scope != UINT32_MAX) {
    wl->pos[scope] = wl->out_n;
    wl->layout[wl->out_n++] = scope;
  }
  /* Collect direct members of `scope` (preserving RPO order for tie-breaking). */
  uint32_t m_count = 0;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = order[i];
    if (b != scope && wl->owner[b] == scope) ++m_count;
  }
  if (!m_count) {
    if (scope != UINT32_MAX) wl->loop_end[scope] = start_pos;
    return;
  }
  uint32_t *members = malloc(m_count * sizeof(uint32_t));
  int32_t *m_idx = malloc(bc * sizeof(int32_t));
  uint32_t *indeg = calloc(m_count, sizeof(uint32_t));
  if (!members || !m_idx || !indeg) {
    free(members); free(m_idx); free(indeg);
    wl->failed = true;
    return;
  }
  for (uint32_t b = 0; b < bc; ++b) m_idx[b] = -1;
  uint32_t mi = 0;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = order[i];
    if (b != scope && wl->owner[b] == scope) {
      m_idx[b] = (int32_t)mi;
      members[mi++] = b;
    }
  }
  /* Build contracted DAG edges between direct members of `scope`. */
  uint32_t edge_cap = m_count * 4u + 16u;
  uint32_t *edge_to = malloc(edge_cap * sizeof(uint32_t));
  uint32_t *edge_next = malloc(edge_cap * sizeof(uint32_t));
  int32_t *head = malloc(m_count * sizeof(int32_t));
  if (!edge_to || !edge_next || !head) {
    free(members); free(m_idx); free(indeg);
    free(edge_to); free(edge_next); free(head);
    wl->failed = true;
    return;
  }
  for (uint32_t i = 0; i < m_count; ++i) head[i] = -1;
  uint32_t edge_n = 0;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t u = order[i];
    if (!wl_in_loop(wl, u, scope)) continue;
    uint32_t ru = (u == scope) ? UINT32_MAX : wl_rep(wl, u, scope);
    if (ru == UINT32_MAX) continue;
    int32_t ui = m_idx[ru];
    if (ui < 0) continue;
    const SsaBlock *ub = &s->blocks[u];
    uint32_t sc = ssa_successors(s, ub);
    for (uint32_t k = 0; k < sc; ++k) {
      uint32_t v = ssa_successor(s, ub, k);
      if (v >= bc || !s->blocks[v].reachable) continue;
      if (ssa_dominates(s, v, u)) continue; /* back-edge */
      if (!wl_in_loop(wl, v, scope)) continue;
      uint32_t rv = wl_rep(wl, v, scope);
      if (rv == UINT32_MAX || rv == ru) continue;
      int32_t vi = m_idx[rv];
      if (vi < 0) continue;
      /* Avoid duplicate DAG edges ru -> rv. */
      bool dup = false;
      for (int32_t e = head[ui]; e >= 0; e = (int32_t)edge_next[e]) {
        if (edge_to[e] == (uint32_t)vi) { dup = true; break; }
      }
      if (dup) continue;
      if (edge_n == edge_cap) {
        edge_cap *= 2u;
        uint32_t *nt = realloc(edge_to, edge_cap * sizeof(uint32_t));
        uint32_t *nn = realloc(edge_next, edge_cap * sizeof(uint32_t));
        if (!nt || !nn) {
          free(nt ? nt : edge_to); free(nn ? nn : edge_next);
          free(members); free(m_idx); free(indeg); free(head);
          wl->failed = true;
          return;
        }
        edge_to = nt; edge_next = nn;
      }
      edge_to[edge_n] = (uint32_t)vi;
      edge_next[edge_n] = (uint32_t)head[ui];
      head[ui] = (int32_t)edge_n++;
      ++indeg[vi];
    }
  }
  /* Kahn topological emission: prefer non-cold blocks, and prefer immediate
     successor of the just-emitted member for fallthrough locality. */
  bool *emitted = calloc(m_count, sizeof(bool));
  uint32_t *ready = malloc(m_count * sizeof(uint32_t));
  if (!emitted || !ready) {
    free(emitted); free(ready);
    free(members); free(m_idx); free(indeg); free(edge_to); free(edge_next); free(head);
    wl->failed = true;
    return;
  }
  uint32_t rcount = 0;
  for (uint32_t i = 0; i < m_count; ++i)
    if (indeg[i] == 0) ready[rcount++] = i;
  uint32_t last_blk = scope;
  uint32_t done = 0;
  while (rcount && !wl->failed) {
    /* Pick best ready member:
       1. Entry block (0) MUST always be emitted first if present.
       2. Non-cold over cold.
       3. Direct successor of last_blk (for Wasm fallthrough!).
       4. Earliest RPO index (smallest member index). */
    uint32_t best_r = 0;
    uint32_t best_score = UINT32_MAX;
    for (uint32_t r = 0; r < rcount; ++r) {
      uint32_t idx = ready[r];
      uint32_t b = members[idx];
      if (b == 0) { best_r = r; break; }
      bool is_cold = s->blocks[b].cold;
      bool is_succ = false;
      if (last_blk != UINT32_MAX) {
        const SsaBlock *lb = &s->blocks[last_blk];
        if (lb->kind == SB_PLAIN && lb->succ[0] == b) is_succ = true;
        else if (lb->kind == SB_IF && (lb->succ[0] == b || lb->succ[1] == b)) is_succ = true;
      }
      uint32_t score = (is_cold ? 0x40000000u : 0u) | (is_succ ? 0u : 0x20000000u) | idx;
      if (score < best_score) { best_score = score; best_r = r; }
    }
    uint32_t pick = ready[best_r];
    ready[best_r] = ready[--rcount];
    emitted[pick] = true;
    ++done;
    uint32_t b = members[pick];
    if (wl->is_header[b]) {
      wl_emit_scope(wl, b, order, n);
      last_blk = wl->out_n ? wl->layout[wl->out_n - 1] : UINT32_MAX;
    } else {
      wl->pos[b] = wl->out_n;
      wl->layout[wl->out_n++] = b;
      last_blk = b;
    }
    for (int32_t e = head[pick]; e >= 0; e = (int32_t)edge_next[e]) {
      uint32_t vi = edge_to[e];
      if (--indeg[vi] == 0) ready[rcount++] = vi;
    }
  }
  if (done != m_count) wl->failed = true;
  if (scope != UINT32_MAX && !wl->failed) wl->loop_end[scope] = wl->out_n - 1;
  free(emitted); free(ready);
  free(members); free(m_idx); free(indeg); free(edge_to); free(edge_next); free(head);
}

static bool wasm_build_layout(Ssa *s, const uint32_t *order, uint32_t n,
                              uint32_t **layout_out, uint32_t **pos_out,
                              bool **is_header_out, uint32_t **loop_end_out) {
  if (!n || order[0] != 0) return false;
  if (!wl_check_reducible(s, order, n)) return false;
  uint32_t bc = s->block_count;
  bool *is_header = calloc(bc, sizeof(bool));
  uint32_t *owner = malloc(bc * sizeof(uint32_t));
  uint32_t *loop_size = calloc(bc, sizeof(uint32_t));
  uint32_t *loop_end = malloc(bc * sizeof(uint32_t));
  uint32_t *layout = malloc(n * sizeof(uint32_t));
  uint32_t *pos = malloc(bc * sizeof(uint32_t));
  uint8_t *in_h = calloc(bc, 1);
  uint32_t *work = malloc(bc * sizeof(uint32_t));
  if (!is_header || !owner || !loop_size || !loop_end || !layout || !pos || !in_h || !work) {
    free(is_header); free(owner); free(loop_size); free(loop_end);
    free(layout); free(pos); free(in_h); free(work);
    return false;
  }
  for (uint32_t b = 0; b < bc; ++b) {
    owner[b] = UINT32_MAX;
    loop_end[b] = UINT32_MAX;
    pos[b] = UINT32_MAX;
  }
  /* Find all loop headers (targets of dominator back-edges). */
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t u = order[i];
    const SsaBlock *ub = &s->blocks[u];
    uint32_t sc = ssa_successors(s, ub);
    for (uint32_t k = 0; k < sc; ++k) {
      uint32_t v = ssa_successor(s, ub, k);
      if (v < bc && s->blocks[v].reachable && ssa_dominates(s, v, u))
        is_header[v] = true;
    }
  }
  /* Compute natural loop Loop(H) for each header H and assign innermost owner[]. */
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t h = order[i];
    if (!is_header[h]) continue;
    memset(in_h, 0, bc);
    uint32_t wtop = 0;
    in_h[h] = 1;
    uint32_t sz = 1;
    const SsaBlock *hb = &s->blocks[h];
    for (uint32_t p = 0; p < hb->preds.count; ++p) {
      uint32_t pred = hb->preds.items[p];
      if (pred < bc && s->blocks[pred].reachable && ssa_dominates(s, h, pred) && !in_h[pred]) {
        in_h[pred] = 1;
        work[wtop++] = pred;
        ++sz;
      }
    }
    while (wtop) {
      uint32_t cur = work[--wtop];
      const SsaBlock *cb = &s->blocks[cur];
      for (uint32_t p = 0; p < cb->preds.count; ++p) {
        uint32_t pred = cb->preds.items[p];
        if (pred < bc && s->blocks[pred].reachable && !in_h[pred]) {
          in_h[pred] = 1;
          work[wtop++] = pred;
          ++sz;
        }
      }
    }
    loop_size[h] = sz;
    for (uint32_t j = 0; j < n; ++j) {
      uint32_t b = order[j];
      if (b == h || !in_h[b]) continue;
      if (owner[b] == UINT32_MAX || loop_size[h] < loop_size[owner[b]])
        owner[b] = h;
    }
  }
  free(in_h);
  free(work);

  WasmLayout wl = {
    .s = s, .n = n, .bc = bc,
    .is_header = is_header, .owner = owner, .loop_size = loop_size,
    .loop_end = loop_end, .layout = layout, .pos = pos, .out_n = 0, .failed = false,
  };
  wl_emit_scope(&wl, UINT32_MAX, order, n);
  bool ok = !wl.failed && wl.out_n == n && layout[0] == 0;
  /* Verify layout invariants: every backward edge targets an enclosing loop header. */
  for (uint32_t i = 0; ok && i < n; ++i) {
    uint32_t u = layout[i];
    const SsaBlock *ub = &s->blocks[u];
    uint32_t sc = ssa_successors(s, ub);
    for (uint32_t k = 0; k < sc && ok; ++k) {
      uint32_t v = ssa_successor(s, ub, k);
      if (v >= bc || pos[v] == UINT32_MAX) { ok = false; break; }
      if (pos[v] <= i) {
        if (!is_header[v] || i > loop_end[v]) ok = false;
      }
    }
  }
  free(owner);
  free(loop_size);
  if (!ok) {
    free(is_header); free(loop_end); free(layout); free(pos);
    return false;
  }
  *layout_out = layout;
  *pos_out = pos;
  *is_header_out = is_header;
  *loop_end_out = loop_end;
  return true;
}

/* ---- Phase 3: Stackifier Scope Placement ---- */

static bool wasm_place_scopes(WasmEmit *e, const bool *is_header, const uint32_t *loop_end) {
  Ssa *s = e->s;
  uint32_t n = e->n;
  uint32_t max_scopes = 2u * n + 4u;
  WasmScope *scopes = malloc(max_scopes * sizeof(WasmScope));
  uint32_t *earliest = malloc(n * sizeof(uint32_t));
  if (!scopes || !earliest) {
    free(scopes); free(earliest);
    return false;
  }
  uint32_t scount = 0;
  for (uint32_t i = 0; i < n; ++i) earliest[i] = UINT32_MAX;

  /* 1. Add all loop scopes [pos[H], loop_end[H] + 1]. */
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = e->layout[i];
    if (is_header[b])
      scopes[scount++] = (WasmScope){i, loop_end[b] + 1u, b, true};
  }

  /* 2. Record earliest explicit forward branch to each target t. */
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t u = e->layout[i];
    const SsaBlock *ub = &s->blocks[u];
    if (ub->kind == SB_PLAIN) {
      uint32_t t = e->pos[ub->succ[0]];
      if (t > i + 1 && i < earliest[t]) earliest[t] = i;
    } else if (ub->kind == SB_IF) {
      uint32_t t0 = e->pos[ub->succ[0]], t1 = e->pos[ub->succ[1]];
      if (t0 == i + 1) {
        if (t1 > i + 1 && i < earliest[t1]) earliest[t1] = i;
      } else if (t1 == i + 1) {
        if (t0 > i + 1 && i < earliest[t0]) earliest[t0] = i;
      } else {
        if (t0 > i && i < earliest[t0]) earliest[t0] = i;
        if (t1 > i && i < earliest[t1]) earliest[t1] = i;
      }
    } else if (ub->kind == SB_SWITCH) {
      uint32_t tbl = ub->table;
      uint32_t entries = s->lists[tbl + 1];
      uint32_t def_t = e->pos[s->lists[tbl + 2]];
      if (def_t > i && i < earliest[def_t]) earliest[def_t] = i;
      for (uint32_t k = 0; k < entries; ++k) {
        uint32_t tk = e->pos[s->lists[tbl + 3 + k]];
        if (tk > i && i < earliest[tk]) earliest[tk] = i;
      }
    }
  }

  /* 3. Place forward block scopes in increasing order of close_pos `t`. */
  for (uint32_t t = 1; t < n; ++t) {
    if (earliest[t] == UINT32_MAX) continue;
    uint32_t open = earliest[t];
    bool changed = true;
    while (changed) {
      changed = false;
      for (uint32_t k = 0; k < scount; ++k) {
        const WasmScope *sc = &scopes[k];
        if (sc->is_loop) {
          if (sc->open_pos < open && open < sc->close_pos && sc->close_pos <= t) {
            open = sc->open_pos;
            changed = true;
          }
        } else {
          if (sc->open_pos < open && open < sc->close_pos && sc->close_pos < t) {
            open = sc->open_pos;
            changed = true;
          }
        }
      }
    }
    scopes[scount++] = (WasmScope){open, t, e->layout[t], false};
  }
  free(earliest);
  e->scopes = scopes;
  e->scope_count = scount;
  e->stack_cap = scount + 8u;
  e->stack = malloc(e->stack_cap * sizeof(WasmScope));
  e->stack_depth = 0;
  if (!e->stack) return false;
  return true;
}

static uint32_t we_find_label(WasmEmit *e, uint32_t target_blk, bool is_back) {
  for (uint32_t d = 0; d < e->stack_depth; ++d) {
    const WasmScope *sc = &e->stack[e->stack_depth - 1 - d];
    if (sc->target_blk == target_blk && sc->is_loop == is_back) return d;
  }
  e->failed = true;
  return 0;
}

static void we_close_scopes_at(WasmEmit *e, uint32_t pos) {
  while (e->stack_depth > 0 && e->stack[e->stack_depth - 1].close_pos == pos) {
    --e->stack_depth;
    we_byte(e, 0x0b); /* end */
  }
}

static void we_open_scopes_at(WasmEmit *e, uint32_t pos) {
  /* Collect all scopes opening at `pos`, sort outermost first:
     larger close_pos first; on tie, block (!is_loop) before loop (is_loop). */
  uint32_t count = 0;
  for (uint32_t k = 0; k < e->scope_count; ++k)
    if (e->scopes[k].open_pos == pos) ++count;
  if (!count) return;
  WasmScope *list = malloc(count * sizeof(WasmScope));
  if (!list) { e->failed = true; return; }
  uint32_t j = 0;
  for (uint32_t k = 0; k < e->scope_count; ++k)
    if (e->scopes[k].open_pos == pos) list[j++] = e->scopes[k];
  for (uint32_t a = 1; a < count; ++a) {
    WasmScope key = list[a];
    uint32_t b = a;
    while (b > 0) {
      const WasmScope *prev = &list[b - 1];
      bool key_outer = (key.close_pos > prev->close_pos) ||
                       (key.close_pos == prev->close_pos && !key.is_loop && prev->is_loop);
      if (!key_outer) break;
      list[b] = list[b - 1];
      --b;
    }
    list[b] = key;
  }
  for (uint32_t a = 0; a < count; ++a) {
    if (e->stack_depth >= e->stack_cap) { e->failed = true; break; }
    e->stack[e->stack_depth++] = list[a];
    we_byte(e, list[a].is_loop ? 0x03 : 0x02); /* loop / block */
    we_byte(e, 0x40); /* void blocktype */
  }
  free(list);
}

/* ---- Phase 4: Value Classification, Stackification & Local Allocation ---- */

static bool we_const_fits_u32(Ssa *s, int32_t id, uint32_t *out) {
  uint64_t c;
  if (!ssa_is_const(s, id, &c) || c > UINT32_MAX) return false;
  if (out) *out = (uint32_t)c;
  return true;
}

static bool we_const_fits_s32(Ssa *s, int32_t id, int32_t *out) {
  uint64_t c;
  if (!ssa_is_const(s, id, &c)) return false;
  int64_t sc = (int64_t)c;
  if (sc < INT32_MIN || sc > INT32_MAX) return false;
  if (out) *out = (int32_t)sc;
  return true;
}

static void wasm_classify_values(WasmEmit *e) {
  Ssa *s = e->s;
  const DynIrProgram *ir = s->ir;
  uint32_t vc = s->value_count;
  for (uint32_t i = 0; i < vc; ++i) e->kind[i] = WV_NONE;
  for (uint32_t bi = 0; bi < e->n; ++bi) {
    const SsaBlock *blk = &s->blocks[e->layout[bi]];
    SSA_FOR_VAL(s, blk, vid) {
      SsaValue *v = &s->values[vid];
      if (v->dead || v->cls == SC_NONE) continue;
      if (v->cls == SC_F32) { e->kind[vid] = WV_F32; continue; }
      if (v->cls == SC_F64) { e->kind[vid] = WV_F64; continue; }
      if (v->cls == SC_V128) { e->kind[vid] = WV_V128; continue; }
      switch (v->op) {
      case SO_FRAME: case SO_SYMBOL: case SO_LEA: case SO_CMP: case SO_FCMP:
        e->kind[vid] = WV_I32_U;
        break;
      case SO_PARAM: {
        DynType t = storage_type(ir, (DynType)ssa_aux2(s, v));
        if (t == DYN_TYPE_I64 || t == DYN_TYPE_U64) e->kind[vid] = WV_I64;
        else e->kind[vid] = signed_scalar(t) ? WV_I32_S : WV_I32_U;
        break;
      }
      case SO_RESULT: {
        int64_t rmeta = ssa_aux2(s, v);
        if (rmeta && (rmeta & 0xff) <= 32)
          e->kind[vid] = (rmeta >> 8 & 1) ? WV_I32_S : WV_I32_U;
        else
          e->kind[vid] = WV_I64;
        break;
      }
      case SO_LOAD: case SO_VLOAD: {
        int64_t mem = ssa_aux2(s, v);
        unsigned bits = (unsigned)(mem & 0xff);
        bool sign = (mem >> 8 & 1) != 0;
        e->kind[vid] = bits <= 32 ? (sign ? WV_I32_S : WV_I32_U) : WV_I64;
        break;
      }
      case SO_BITOP:
        e->kind[vid] = WV_I32_U;
        break;
      case SO_EXT: {
        unsigned bits = (unsigned)ssa_aux(s, v);
        bool sign = ssa_aux2(s, v) != 0;
        e->kind[vid] = bits <= 32 ? (sign ? WV_I32_S : WV_I32_U) : WV_I64;
        break;
      }
      case SO_BITS:
        e->kind[vid] = (v->a >= 0 && s->values[v->a].cls == SC_F32) ? WV_I32_U : WV_I64;
        break;
      case SO_CONST: {
        uint64_t u = (uint64_t)ssa_aux(s, v);
        int64_t si = (int64_t)u;
        e->kind[vid] = u <= UINT32_MAX ? WV_I32_U : (si >= INT32_MIN && si <= INT32_MAX) ? WV_I32_S : WV_I64;
        break;
      }
      case SO_ADD: case SO_SUB: case SO_MUL: case SO_AND: case SO_OR: case SO_XOR:
      case SO_SHL: case SO_SHR: case SO_SAR: case SO_DIV: case SO_REM:
      case SO_NEG: case SO_NOT: case SO_ADDO: case SO_SUBO:
        e->kind[vid] = v->w32 ? WV_I32_U : WV_I64;
        break;
      case SO_PHI:
      case SO_SELECT:
        /* Optimistic start for fixpoint; resolved below. */
        e->kind[vid] = WV_I32_U;
        break;
      case SO_VOP:
        e->kind[vid] = WV_I32_U;
        break;
      default:
        e->kind[vid] = WV_I64;
        break;
      }
    }
  }
  /* Range-based u32 narrowing: any integer ALU op whose SSA value range is
     proven within [0, UINT32_MAX] can execute natively in Wasm i32! */
  ++s->range_stamp;
  if (s->dom_valid) {
    for (uint32_t bi = 0; bi < e->n; ++bi) {
      uint32_t b = e->layout[bi];
      const SsaBlock *blk = &s->blocks[b];
      SSA_FOR_VAL(s, blk, vid) {
        SsaValue *v = &s->values[vid];
        if (v->dead || v->cls != SC_INT || e->kind[vid] != WV_I64) continue;
        bool low32_op = (v->op == SO_ADD || v->op == SO_SUB || v->op == SO_MUL ||
                         v->op == SO_AND || v->op == SO_OR || v->op == SO_XOR ||
                         v->op == SO_SHL);
        bool u32_op = (v->op == SO_SHR || ((v->op == SO_DIV || v->op == SO_REM) && !ssa_aux2(s, v)));
        if (!low32_op && !u32_op) continue;
        if (v->op == SO_SHL || v->op == SO_SHR) {
          uint64_t sh;
          if (v->rotate || !ssa_is_const(s, v->b, &sh) || sh >= 32) continue;
        }
        uint64_t lo = 0, hi = UINT64_MAX;
        ssa_range(s, vid, b, &lo, &hi, 0);
        if (hi > UINT32_MAX) continue;
        if (u32_op) {
          uint64_t alo = 0, ahi = UINT64_MAX, blo = 0, bhi = UINT64_MAX;
          ssa_range(s, v->a, b, &alo, &ahi, 0);
          ssa_range(s, v->b, b, &blo, &bhi, 0);
          if (ahi > UINT32_MAX || bhi > UINT32_MAX) continue;
        }
        e->kind[vid] = WV_I32_U;
      }
    }
  }
  /* Fixpoint refinement for SO_PHI and SO_SELECT integer kinds:
     Try WV_I32_U first; if any operand cannot be represented as u32, check WV_I32_S;
     otherwise widen to WV_I64. */
  for (bool changed = true; changed;) {
    changed = false;
    for (uint32_t bi = 0; bi < e->n; ++bi) {
      uint32_t b = e->layout[bi];
      const SsaBlock *blk = &s->blocks[b];
      SSA_FOR_VAL(s, blk, vid) {
        SsaValue *v = &s->values[vid];
        if (v->dead || v->cls != SC_INT) continue;
        if (v->op != SO_PHI && v->op != SO_SELECT) continue;
        WasmValKind cur = e->kind[vid];
        if (cur == WV_I64) continue;
        bool all_u32 = true, all_s32 = true;
        uint32_t cnt = v->op == SO_PHI ? ssa_val_count(s, v) : 2u;
        for (uint32_t k = 0; k < cnt; ++k) {
          int32_t op = v->op == SO_PHI ? (int32_t)s->lists[ssa_val_list(s, v) + k]
                                       : (k == 0 ? v->b : v->c);
          if (op < 0 || (uint32_t)op >= vc) { all_u32 = all_s32 = false; break; }
          if (s->values[op].op == SO_CONST) {
            if (!we_const_fits_u32(s, op, NULL)) all_u32 = false;
            if (!we_const_fits_s32(s, op, NULL)) all_s32 = false;
          } else {
            if (e->kind[op] != WV_I32_U) {
              /* Allow WV_I64 operand if ssa_range proves it fits in u32 on its edge. */
              bool ok_u32 = false;
              if (s->dom_valid && e->kind[op] == WV_I64) {
                uint32_t rb = (v->op == SO_PHI && k < blk->preds.count) ? blk->preds.items[k] : b;
                uint64_t olo = 0, ohi = UINT64_MAX;
                ssa_range(s, op, rb, &olo, &ohi, 0);
                ok_u32 = (ohi <= UINT32_MAX);
              }
              if (!ok_u32) all_u32 = false;
            }
            if (e->kind[op] != WV_I32_S) all_s32 = false;
          }
        }
        WasmValKind next = all_u32 ? WV_I32_U : all_s32 ? WV_I32_S : WV_I64;
        if (next != cur) {
          e->kind[vid] = next;
          changed = true;
        }
      }
    }
  }
  /* Demand-driven low-32-bit narrowing: any WV_I64 integer value (ADD/SUB/MUL/
     AND/OR/XOR/NEG/NOT/SHL/PHI/SELECT) whose every use only reads its low 32
     bits can execute directly in Wasm i32 with zero extend/wrap traffic! */
  uint8_t *need64 = calloc(vc + 1u, 1);
  if (need64) {
    const DynIrFunction *fn = s->f;
    size_t fn_idx = (size_t)(fn - ir->functions);
    bool fn_is_mv = s->ctx->wasm_fn_mv && fn_idx < ir->function_count && s->ctx->wasm_fn_mv[fn_idx];
    WasmMvLeaf ret_leaves[4];
    unsigned ret_lc = 0;
    if (fn_is_mv) wasm_mv_leaves(ir, fn->return_type, ret_leaves, &ret_lc);
    DynType ret_t = fn->is_main ? DYN_TYPE_I32 : fn->return_type;
    bool ret_needs_64 = (!fn_is_mv && ret_t != DYN_TYPE_VOID && !ssa_wasm_sret(ir, ret_t) &&
                         wasm_dyn_valtype(ir, fn->is_main ? DYN_TYPE_I32 : ssa_wasm_flat(ir, ret_t)) == 0x7e);
    for (uint32_t bi = 0; bi < e->n; ++bi) {
      const SsaBlock *blk = &s->blocks[e->layout[bi]];
      if (blk->kind == SB_IF && blk->control >= 0 && (uint32_t)blk->control < vc)
        need64[blk->control] = 1;
      else if (blk->kind == SB_SWITCH && blk->control >= 0 && (uint32_t)blk->control < vc)
        need64[blk->control] = 1;
      else if (blk->kind == SB_RETURN && fn_is_mv) {
        int32_t ctrls[4] = {blk->control, blk->control2, blk->control3, blk->control4};
        for (unsigned k = 0; k < ret_lc; ++k) {
          if (ret_leaves[k].vt == 0x7e && ctrls[k] >= 0 && (uint32_t)ctrls[k] < vc)
            need64[ctrls[k]] = 1;
        }
      } else if (blk->kind == SB_RETURN && ret_needs_64 && blk->control >= 0 && (uint32_t)blk->control < vc)
        need64[blk->control] = 1;
      SSA_FOR_VAL(s, blk, vid) {
        SsaValue *v = &s->values[vid];
        if (v->dead) continue;
        uint64_t sh_c = 0;
        bool shl32 = (v->op == SO_SHL && !v->rotate && ssa_is_const(s, v->b, &sh_c) && sh_c < 32);
        bool low32_self = (v->cls == SC_INT &&
                           (v->op == SO_ADD || v->op == SO_SUB || v->op == SO_MUL ||
                            v->op == SO_AND || v->op == SO_OR || v->op == SO_XOR ||
                            v->op == SO_NEG || v->op == SO_NOT || v->op == SO_PHI ||
                            v->op == SO_SELECT || shl32));
        if (low32_self) {
          if (v->op == SO_SELECT && v->a >= 0 && (uint32_t)v->a < vc) need64[v->a] = 1;
          continue;
        }
        if (v->op == SO_LOAD || v->op == SO_VLOAD || v->op == SO_VLOAD_VEC || v->op == SO_LEA ||
            v->op == SO_COPYMEM || v->op == SO_ZEROMEM || v->op == SO_SIMD || v->op == SO_VLOOP)
          continue; /* all operands are 32-bit addresses / indices */
        if (v->op == SO_STORE || v->op == SO_VSTORE) {
          int64_t mem = ssa_aux2(s, v);
          if (!(mem >> 9 & 1) && (mem & 0xff) > 32 && v->c >= 0 && (uint32_t)v->c < vc)
            need64[v->c] = 1;
          continue;
        }
        if (v->op == SO_VSTORE_VEC) continue;
        if (v->op == SO_EXT && ssa_aux(s, v) <= 32) continue;
        if (v->op == SO_BITS && v->cls == SC_F32) continue;
        if ((v->op == SO_CMP || v->op == SO_CHECK) && v->w32) continue;
        if (v->op == SO_CALL && ssa_aux2(s, v) != 1) {
          uint32_t cnt = ssa_val_count(s, v);
          const uint32_t *args = cnt ? &s->lists[ssa_val_list(s, v)] : NULL;
          for (uint32_t k = 0; k < cnt; ++k) {
            int32_t aid = (int32_t)args[3 * k];
            if (args[3 * k + 1] == SSA_TARGET) continue;
            if (aid >= 0 && (uint32_t)aid < vc &&
                wasm_dyn_valtype(ir, ssa_wasm_flat(ir, (DynType)args[3 * k + 2])) == 0x7e)
              need64[aid] = 1;
          }
          continue;
        }
        uint32_t ops = ssa_operands(s, (uint32_t)vid, ssa_slots, SSA_MAX_OPERANDS);
        for (uint32_t k = 0; k < ops; ++k) {
          int32_t op = *ssa_slots[k];
          if (op >= 0 && (uint32_t)op < vc) need64[op] = 1;
        }
      }
    }
    /* Propagate need64 backward through low32-only ops until fixpoint. */
    for (bool ch = true; ch;) {
      ch = false;
      for (uint32_t bi = e->n; bi-- > 0;) {
        const SsaBlock *blk = &s->blocks[e->layout[bi]];
        for (int32_t vid = blk->last_val; vid >= 0; vid = s->val_links[vid].prev) {
          SsaValue *v = &s->values[vid];
          if (v->dead || !need64[vid] || v->cls != SC_INT) continue;
          if (v->op == SO_PHI) {
            for (uint32_t k = 0; k < ssa_val_count(s, v); ++k) {
              int32_t op = (int32_t)s->lists[ssa_val_list(s, v) + k];
              if (op >= 0 && (uint32_t)op < vc && !need64[op]) { need64[op] = 1; ch = true; }
            }
          } else if (v->op == SO_SELECT) {
            if (v->b >= 0 && (uint32_t)v->b < vc && !need64[v->b]) { need64[v->b] = 1; ch = true; }
            if (v->c >= 0 && (uint32_t)v->c < vc && !need64[v->c]) { need64[v->c] = 1; ch = true; }
          } else if (v->op == SO_ADD || v->op == SO_SUB || v->op == SO_MUL ||
                     v->op == SO_AND || v->op == SO_OR || v->op == SO_XOR ||
                     v->op == SO_NEG || v->op == SO_NOT || v->op == SO_SHL) {
            if (v->a >= 0 && (uint32_t)v->a < vc && !need64[v->a]) { need64[v->a] = 1; ch = true; }
            if (v->op != SO_SHL && v->b >= 0 && (uint32_t)v->b < vc && !need64[v->b]) { need64[v->b] = 1; ch = true; }
          }
        }
      }
    }
    for (uint32_t bi = 0; bi < e->n; ++bi) {
      const SsaBlock *blk = &s->blocks[e->layout[bi]];
      SSA_FOR_VAL(s, blk, vid) {
        SsaValue *v = &s->values[vid];
        if (v->dead || need64[vid] || v->cls != SC_INT || e->kind[vid] != WV_I64) continue;
        if (v->op == SO_ADD || v->op == SO_SUB || v->op == SO_MUL ||
            v->op == SO_AND || v->op == SO_OR || v->op == SO_XOR ||
            v->op == SO_NEG || v->op == SO_NOT || v->op == SO_PHI ||
            v->op == SO_SELECT) {
          e->kind[vid] = WV_I32_U;
        } else if (v->op == SO_SHL && !v->rotate) {
          uint64_t sh;
          if (ssa_is_const(s, v->b, &sh) && sh < 32) e->kind[vid] = WV_I32_U;
        }
      }
    }
    free(need64);
  }
}

/* Compute use counts, stackification (tree inlining), and linear-scan local allocation. */
static bool wasm_plan_locals(WasmEmit *e, const bool *is_header, const uint32_t *loop_end) {
  Ssa *s = e->s;
  uint32_t vc = s->value_count;
  uint32_t *uses = calloc(vc + 1u, sizeof(uint32_t));
  int32_t *sole_user = malloc((vc + 1u) * sizeof(int32_t));
  uint32_t *sole_user_blk = malloc((vc + 1u) * sizeof(uint32_t));
  bool *phi_used = calloc(vc + 1u, sizeof(bool));
  uint32_t *val_order = malloc((vc + 1u) * sizeof(uint32_t));
  int32_t *emit_anchor = malloc((vc + 1u) * sizeof(int32_t));
  if (!uses || !sole_user || !sole_user_blk || !phi_used || !val_order || !emit_anchor) {
    free(uses); free(sole_user); free(sole_user_blk); free(phi_used); free(val_order); free(emit_anchor);
    return false;
  }
  for (uint32_t i = 0; i <= vc; ++i) {
    sole_user[i] = -2;
    sole_user_blk[i] = UINT32_MAX;
    val_order[i] = UINT32_MAX;
    emit_anchor[i] = -1;
  }

  bool need_frame = false;
  uint32_t *blk_start = malloc((e->n + 1u) * sizeof(uint32_t));
  uint32_t *blk_end = malloc((e->n + 1u) * sizeof(uint32_t));
  if (!blk_start || !blk_end) {
    free(uses); free(sole_user); free(sole_user_blk); free(phi_used); free(val_order); free(emit_anchor);
    free(blk_start); free(blk_end);
    return false;
  }

  uint32_t inst_idx = 0;
  for (uint32_t bi = 0; bi < e->n; ++bi) {
    uint32_t b = e->layout[bi];
    const SsaBlock *blk = &s->blocks[b];
    blk_start[bi] = inst_idx;
    SSA_FOR_VAL(s, blk, vid) {
      SsaValue *v = &s->values[vid];
      if (v->dead) continue;
      if (v->op == SO_FRAME) need_frame = true;
      val_order[vid] = inst_idx++;
      uint32_t ops = ssa_operands(s, (uint32_t)vid, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t k = 0; k < ops; ++k) {
        int32_t op = *ssa_slots[k];
        if (op < 0 || (uint32_t)op >= vc) continue;
        ++uses[op];
        if (v->op == SO_PHI) phi_used[op] = true;
        if (sole_user[op] == -2) { sole_user[op] = vid; sole_user_blk[op] = b; }
        else sole_user[op] = -3;
      }
    }
    int32_t ctrls[4] = {blk->control, blk->control2, blk->control3, blk->control4};
    for (int ci = 0; ci < 4; ++ci) {
      int32_t ctrl = ctrls[ci];
      if (ctrl >= 0 && (uint32_t)ctrl < vc) {
        ++uses[ctrl];
        if (sole_user[ctrl] == -2) { sole_user[ctrl] = -1; sole_user_blk[ctrl] = b; }
        else sole_user[ctrl] = -3;
      }
    }
    blk_end[bi] = inst_idx++;
  }
  e->use_count = uses;

  /* Allocate frame base local if any live SO_FRAME exists. */
  if (need_frame && s->frame > 0) {
    e->frame_bytes = (s->frame + 15u) & ~15u;
    e->base_local = we_alloc_local(e, 0x7f);
  } else {
    e->frame_bytes = 0;
    e->base_local = UINT32_MAX;
  }

  /* Stackification: mark always-inlined ops (SO_CONST, SO_FRAME, SO_SYMBOL, SO_PARAM)
     and single-use same-block pure/safe-load expressions. */
  for (uint32_t i = 0; i < vc; ++i) e->inlined[i] = false;
  for (uint32_t bi = 0; bi < e->n; ++bi) {
    uint32_t b = e->layout[bi];
    const SsaBlock *blk = &s->blocks[b];
    /* Walk in reverse block order so emit_anchor[consumer] is known before producer. */
    for (int32_t vid = blk->last_val; vid >= 0; vid = s->val_links[vid].prev) {
      SsaValue *v = &s->values[vid];
      if (v->dead || v->cls == SC_NONE) continue;
      if (v->op == SO_CONST || v->op == SO_FRAME || v->op == SO_SYMBOL || v->op == SO_PARAM) {
        e->inlined[vid] = true;
        emit_anchor[vid] = vid;
        continue;
      }
      emit_anchor[vid] = vid;
      if (uses[vid] != 1 || phi_used[vid] || sole_user_blk[vid] != b) continue;
      if (v->op == SO_PHI || v->op == SO_RESULT || v->op == SO_VLOAD || v->op == SO_DIV || v->op == SO_REM)
        continue;
      if (v->effect && v->op != SO_LOAD && v->op != SO_VLOAD_VEC) continue;
      /* Check if consumer is another value or the block terminator. */
      int32_t consumer = sole_user[vid];
      int32_t anchor = (consumer >= 0) ? emit_anchor[consumer] : -1;
      /* Do not inline across an intervening multi-word op that needs a scratch local
         or if this is a load and any memory-writing / trapping op lies between vid and anchor. */
      if (v->op == SO_LOAD || v->op == SO_VLOAD_VEC) {
        bool blocked = false;
        for (int32_t cur = s->val_links[vid].next; cur >= 0 && cur != anchor; cur = s->val_links[cur].next) {
          const SsaValue *w = &s->values[cur];
          if (w->dead) continue;
          if ((w->effect && w->op != SO_LOAD && w->op != SO_VLOAD_VEC) ||
              (ssa_op_info[w->op].flags & SSA_OP_WRITES_MEM)) {
            blocked = true;
            break;
          }
        }
        if (blocked) continue;
      }
      /* Avoid inlining complex multi-instruction ops that use scratch locals if their
         consumer also might evaluate operands on stack with scratch reuse (keep safe). */
      if (v->op == SO_MULH || v->op == SO_BSWAP || v->op == SO_BITOP) continue;
      e->inlined[vid] = true;
      emit_anchor[vid] = anchor;
    }
  }

  /* Linear-scan local allocation for non-inlined SSA values. */
  uint32_t *iv_start = malloc((vc + 1u) * sizeof(uint32_t));
  uint32_t *iv_end = malloc((vc + 1u) * sizeof(uint32_t));
  uint32_t *order_vals = malloc((vc + 1u) * sizeof(uint32_t));
  if (!iv_start || !iv_end || !order_vals) {
    free(sole_user); free(sole_user_blk); free(phi_used); free(val_order); free(emit_anchor);
    free(blk_start); free(blk_end); free(iv_start); free(iv_end); free(order_vals);
    return false;
  }
  uint32_t live_n = 0;
  for (uint32_t i = 0; i < vc; ++i) {
    e->local_of[i] = UINT32_MAX;
    iv_start[i] = UINT32_MAX;
    iv_end[i] = 0;
  }
  for (uint32_t bi = 0; bi < e->n; ++bi) {
    uint32_t b = e->layout[bi];
    const SsaBlock *blk = &s->blocks[b];
    SSA_FOR_VAL(s, blk, vid) {
      SsaValue *v = &s->values[vid];
      if (v->dead) continue;
      if (e->kind[vid] != WV_NONE && !e->inlined[vid]) {
        iv_start[vid] = (v->op == SO_PHI) ? blk_start[bi] : val_order[vid];
        iv_end[vid] = iv_start[vid];
        order_vals[live_n++] = (uint32_t)vid;
      }
    }
  }
  /* Propagate use endpoints, walking through inlined trees to attribute uses to
     the anchor instruction's position. */
  for (uint32_t bi = 0; bi < e->n; ++bi) {
    uint32_t b = e->layout[bi];
    const SsaBlock *blk = &s->blocks[b];
    SSA_FOR_VAL(s, blk, vid) {
      SsaValue *v = &s->values[vid];
      if (v->dead) continue;
      if (v->op == SO_PHI) {
        for (uint32_t k = 0; k < ssa_val_count(s, v); ++k) {
          int32_t op = (int32_t)s->lists[ssa_val_list(s, v) + k];
          if (op < 0 || (uint32_t)op >= vc || iv_start[op] == UINT32_MAX) continue;
          uint32_t pblk = blk->preds.items[k];
          uint32_t pbi = e->pos[pblk];
          if (pbi < e->n && blk_end[pbi] > iv_end[op]) iv_end[op] = blk_end[pbi];
        }
        continue;
      }
      int32_t anch = emit_anchor[vid];
      uint32_t use_pt = (anch >= 0 && val_order[anch] != UINT32_MAX) ? val_order[anch] : blk_end[bi];
      uint32_t ops = ssa_operands(s, (uint32_t)vid, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t k = 0; k < ops; ++k) {
        int32_t op = *ssa_slots[k];
        if (op < 0 || (uint32_t)op >= vc || iv_start[op] == UINT32_MAX) continue;
        if (use_pt > iv_end[op]) iv_end[op] = use_pt;
      }
    }
    int32_t ctrls[4] = {blk->control, blk->control2, blk->control3, blk->control4};
    for (int ci = 0; ci < 4; ++ci) {
      int32_t ctrl = ctrls[ci];
      if (ctrl >= 0 && (uint32_t)ctrl < vc && iv_start[ctrl] != UINT32_MAX) {
        if (blk_end[bi] > iv_end[ctrl]) iv_end[ctrl] = blk_end[bi];
      }
    }
  }
  /* Extend live ranges across any enclosing loop where the value is live in the loop. */
  for (uint32_t hi = 0; hi < e->n; ++hi) {
    uint32_t h = e->layout[hi];
    if (!is_header[h]) continue;
    uint32_t ls = blk_start[hi];
    uint32_t le = blk_end[loop_end[h]];
    for (uint32_t k = 0; k < live_n; ++k) {
      uint32_t vid = order_vals[k];
      if (iv_start[vid] <= ls && iv_end[vid] >= ls && iv_end[vid] < le)
        iv_end[vid] = le;
    }
  }
  /* Linear-scan pool allocator over per-valtype free lists. */
  uint32_t *active = malloc((live_n + 1u) * sizeof(uint32_t));
  uint32_t *pool_idx[5];
  uint32_t pool_n[5] = {0, 0, 0, 0, 0};
  uint32_t pool_cap = live_n + 1u;
  bool pool_ok = active != NULL;
  for (int t = 0; t < 5; ++t) {
    pool_idx[t] = malloc(pool_cap * sizeof(uint32_t));
    if (!pool_idx[t]) pool_ok = false;
  }
  if (!pool_ok) {
    for (int t = 0; t < 5; ++t) free(pool_idx[t]);
    free(active);
    free(sole_user); free(sole_user_blk); free(phi_used); free(val_order); free(emit_anchor);
    free(blk_start); free(blk_end); free(iv_start); free(iv_end); free(order_vals);
    return false;
  }
  uint32_t active_n = 0;
  for (uint32_t k = 0; k < live_n && !e->failed; ++k) {
    uint32_t vid = order_vals[k];
    uint32_t cur_s = iv_start[vid];
    /* Expire intervals that ended strictly before cur_s. */
    uint32_t kept = 0;
    for (uint32_t a = 0; a < active_n; ++a) {
      uint32_t aid = active[a];
      if (iv_end[aid] < cur_s) {
        unsigned vt = wv_valtype(e->kind[aid]);
        unsigned ti = vt == 0x7f ? 0 : vt == 0x7e ? 1 : vt == 0x7d ? 2 : vt == 0x7c ? 3 : 4;
        pool_idx[ti][pool_n[ti]++] = e->local_of[aid];
      } else {
        active[kept++] = aid;
      }
    }
    active_n = kept;
    unsigned vt = wv_valtype(e->kind[vid]);
    unsigned ti = vt == 0x7f ? 0 : vt == 0x7e ? 1 : vt == 0x7d ? 2 : vt == 0x7c ? 3 : 4;
    if (pool_n[ti] > 0)
      e->local_of[vid] = pool_idx[ti][--pool_n[ti]];
    else
      e->local_of[vid] = we_alloc_local(e, vt);
    active[active_n++] = vid;
  }
  /* Safe phi back-edge coalescing: if a non-inlined value `upd` is used ONLY by
     a single SO_PHI `phi` (on a single edge from upd's own block `pb`), has the
     same Wasm valtype as `phi`, and `phi` has no use in `pb` strictly after `upd`
     nor as an input to any OTHER phi of `phi`'s block, then `upd` can write
     directly into `local_of[phi]` — eliminating the back-edge local copy! */
  for (uint32_t bi = 0; bi < e->n; ++bi) {
    uint32_t hb = e->layout[bi];
    const SsaBlock *hblk = &s->blocks[hb];
    SSA_FOR_VAL(s, hblk, pvid) {
      const SsaValue *phi = &s->values[pvid];
      if (phi->op != SO_PHI) break;
      if (phi->dead || e->local_of[pvid] == UINT32_MAX) continue;
      uint32_t ploc = e->local_of[pvid];
      unsigned pvt = wv_valtype(e->kind[pvid]);
      uint32_t pcnt = ssa_val_count(s, phi);
      for (uint32_t k = 0; k < pcnt; ++k) {
        int32_t upd = (int32_t)s->lists[ssa_val_list(s, phi) + k];
        if (upd < 0 || (uint32_t)upd >= vc || e->inlined[upd] || e->local_of[upd] == UINT32_MAX) continue;
        if (e->local_of[upd] == ploc || wv_valtype(e->kind[upd]) != pvt) continue;
        if (uses[upd] != 1) continue;
        uint32_t pb = hblk->preds.items[k];
        if (s->values[upd].block != pb || s->blocks[pb].kind != SB_PLAIN) continue;
        /* Verify no value in `pb` after `upd` reads `pvid`, and no OTHER value
           sharing `ploc` is live at `[val_order[upd], blk_end[pos[pb]]]`. */
        bool conflict = false;
        for (int32_t cur = s->val_links[upd].next; cur >= 0 && !conflict; cur = s->val_links[cur].next) {
          if (s->values[cur].dead) continue;
          uint32_t ops = ssa_operands(s, (uint32_t)cur, ssa_slots, SSA_MAX_OPERANDS);
          for (uint32_t o = 0; o < ops; ++o)
            if (*ssa_slots[o] == pvid) { conflict = true; break; }
        }
        /* Check no other phi in `hb` reads `pvid` on edge `k` (or targets `ploc`). */
        SSA_FOR_VAL(s, hblk, opvid) {
          const SsaValue *ophi = &s->values[opvid];
          if (ophi->op != SO_PHI) break;
          if (ophi->dead || opvid == pvid) continue;
          if (e->local_of[opvid] == ploc) { conflict = true; break; }
          if (k < ssa_val_count(s, ophi) && (int32_t)s->lists[ssa_val_list(s, ophi) + k] == pvid) {
            conflict = true;
            break;
          }
        }
        if (conflict) continue;
        /* Check no other SSA value allocated to `ploc` overlaps [val_order[upd], blk_end[pos[pb]]]. */
        uint32_t u_start = val_order[upd], u_end = blk_end[e->pos[pb]];
        for (uint32_t m = 0; m < live_n && !conflict; ++m) {
          uint32_t other = order_vals[m];
          if (other == (uint32_t)pvid || other == (uint32_t)upd) continue;
          if (e->local_of[other] != ploc) continue;
          if (iv_start[other] <= u_end && iv_end[other] >= u_start) conflict = true;
        }
        if (!conflict) {
          e->local_of[upd] = ploc;
          break;
        }
      }
    }
  }
  for (int t = 0; t < 5; ++t) free(pool_idx[t]);
  free(active);
  free(sole_user); free(sole_user_blk); free(phi_used); free(val_order); free(emit_anchor);
  free(blk_start); free(blk_end); free(iv_start); free(iv_end); free(order_vals);
  return !e->failed;
}

/* ---- Phase 5: Expression & Instruction Emission ---- */

static void we_push_value(WasmEmit *e, int32_t id);

static void we_push_i32(WasmEmit *e, int32_t id) {
  Ssa *s = e->s;
  uint64_t c;
  if (ssa_is_const(s, id, &c)) {
    we_i32_const(e, (int32_t)(uint32_t)c);
    return;
  }
  we_push_value(e, id);
  if (e->kind[id] == WV_I64) we_byte(e, 0xa7); /* i32.wrap_i64 */
}

static void we_push_i64(WasmEmit *e, int32_t id) {
  Ssa *s = e->s;
  uint64_t c;
  if (ssa_is_const(s, id, &c)) {
    we_i64_const(e, (int64_t)c);
    return;
  }
  we_push_value(e, id);
  if (e->kind[id] == WV_I32_U) we_byte(e, 0xad);      /* i64.extend_i32_u */
  else if (e->kind[id] == WV_I32_S) we_byte(e, 0xac); /* i64.extend_i32_s */
}

static void we_push_as_kind(WasmEmit *e, int32_t id, WasmValKind target) {
  if (target == WV_I64) we_push_i64(e, id);
  else if (target == WV_I32_U || target == WV_I32_S) we_push_i32(e, id);
  else we_push_value(e, id);
}

static void we_push_for_type(WasmEmit *e, int32_t id, DynType t) {
  unsigned vt = wasm_dyn_valtype(e->s->ir, t);
  if (vt == 0x7e) we_push_i64(e, id);
  else if (vt == 0x7f) we_push_i32(e, id);
  else we_push_value(e, id);
}

/* Compute memory base address + constant offset folded into memarg.offset. */
static uint32_t we_emit_mem_addr(WasmEmit *e, int32_t a, int32_t b, uint8_t scale, int64_t disp) {
  Ssa *s = e->s;
  uint32_t mem_off = 0;
  bool pushed = false;

  /* Fold SO_FRAME directly into base_local + positive offset. */
  if (a >= 0 && s->values[a].op == SO_FRAME && b < 0) {
    int64_t total = (int64_t)e->frame_bytes + ssa_aux(s, &s->values[a]) + disp;
    if (total >= 0 && total <= UINT32_MAX) {
      we_get(e, e->base_local);
      return (uint32_t)total;
    }
  }
  /* Fold non-negative `disp` directly into Wasm memarg.offset when `a` is valid. */
  if (disp >= 0 && disp <= UINT32_MAX) {
    mem_off = (uint32_t)disp;
    disp = 0;
  }
  if (a >= 0) {
    if (s->values[a].op == SO_FRAME) {
      int64_t foff = (int64_t)e->frame_bytes + ssa_aux(s, &s->values[a]);
      if (b < 0 && disp == 0 && foff >= 0 && (uint64_t)foff + mem_off <= UINT32_MAX) {
        we_get(e, e->base_local);
        return (uint32_t)((uint64_t)foff + mem_off);
      }
      we_get(e, e->base_local);
      if (foff != 0) { we_i32_const(e, (int32_t)foff); we_byte(e, 0x6a); }
    } else {
      we_push_i32(e, a);
    }
    pushed = true;
  }
  if (b >= 0) {
    uint64_t bc;
    if (ssa_is_const(s, b, &bc)) {
      int64_t scaled = (int64_t)bc * (int64_t)scale;
      disp += scaled;
    } else {
      we_push_i32(e, b);
      if (scale == 2) { we_i32_const(e, 1); we_byte(e, 0x74); }
      else if (scale == 4) { we_i32_const(e, 2); we_byte(e, 0x74); }
      else if (scale == 8) { we_i32_const(e, 3); we_byte(e, 0x74); }
      else if (scale > 1) { we_i32_const(e, (int32_t)scale); we_byte(e, 0x6c); }
      if (pushed) we_byte(e, 0x6a);
      pushed = true;
    }
  }
  if (!pushed) {
    we_i32_const(e, (int32_t)disp);
  } else if (disp != 0) {
    we_i32_const(e, (int32_t)disp);
    we_byte(e, 0x6a);
  }
  return mem_off;
}

static bool we_can_cmp_i32(WasmEmit *e, int32_t a, int32_t b, Cond cond, bool w32, bool *use_signed) {
  Ssa *s = e->s;
  bool is_signed = (cond == CC_L || cond == CC_LE || cond == CC_G || cond == CC_GE);
  if (w32 && !is_signed) { *use_signed = false; return true; }
  bool a_u = (s->values[a].op == SO_CONST) ? we_const_fits_u32(s, a, NULL) : (e->kind[a] == WV_I32_U);
  bool b_u = (s->values[b].op == SO_CONST) ? we_const_fits_u32(s, b, NULL) : (e->kind[b] == WV_I32_U);
  if (!is_signed && a_u && b_u) { *use_signed = false; return true; }
  bool a_s = (s->values[a].op == SO_CONST) ? we_const_fits_s32(s, a, NULL) : (e->kind[a] == WV_I32_S);
  bool b_s = (s->values[b].op == SO_CONST) ? we_const_fits_s32(s, b, NULL) : (e->kind[b] == WV_I32_S);
  if (a_s && b_s) { *use_signed = is_signed; return true; }
  return false;
}

static void we_emit_cmp_ex(WasmEmit *e, int32_t a, int32_t b, Cond cond, bool w32, bool truthy) {
  bool use_s = false;
  if (we_can_cmp_i32(e, a, b, cond, w32, &use_s)) {
    uint32_t bc = 0, ac = 0;
    if ((cond == CC_E || cond == CC_NE) && we_const_fits_u32(e->s, a, &ac) && ac == 0 &&
        !(we_const_fits_u32(e->s, b, &bc) && bc == 0)) {
      int32_t t = a; a = b; b = t;
    }
    if (we_const_fits_u32(e->s, b, &bc) && bc == 0) {
      if (cond == CC_E) {
        we_push_i32(e, a);
        we_byte(e, 0x45); /* i32.eqz */
        return;
      }
      if (cond == CC_NE && truthy) {
        we_push_i32(e, a); /* truthy consumer (`if`/`br_if`/`select`) tests != 0 directly */
        return;
      }
    }
    we_push_i32(e, a);
    we_push_i32(e, b);
    unsigned op = 0;
    switch (cond) {
    case CC_E: op = 0x46; break;
    case CC_NE: op = 0x47; break;
    case CC_L: op = 0x48; break;
    case CC_B: op = 0x49; break;
    case CC_G: op = 0x4a; break;
    case CC_A: op = 0x4b; break;
    case CC_LE: op = 0x4c; break;
    case CC_BE: op = 0x4d; break;
    case CC_GE: op = 0x4e; break;
    case CC_AE: op = 0x4f; break;
    default: e->failed = true; return;
    }
    (void)use_s;
    we_byte(e, op);
    return;
  }
  uint64_t bc = 0, ac = 0;
  if ((cond == CC_E || cond == CC_NE) && ssa_is_const(e->s, a, &ac) && ac == 0 &&
      !(ssa_is_const(e->s, b, &bc) && bc == 0)) {
    int32_t t = a; a = b; b = t;
  }
  if (cond == CC_E && ssa_is_const(e->s, b, &bc) && bc == 0) {
    we_push_i64(e, a);
    we_byte(e, 0x50); /* i64.eqz */
    return;
  }
  we_push_i64(e, a);
  we_push_i64(e, b);
  unsigned op = 0;
  switch (cond) {
  case CC_E: op = 0x51; break;
  case CC_NE: op = 0x52; break;
  case CC_L: op = 0x53; break;
  case CC_B: op = 0x54; break;
  case CC_G: op = 0x55; break;
  case CC_A: op = 0x56; break;
  case CC_LE: op = 0x57; break;
  case CC_BE: op = 0x58; break;
  case CC_GE: op = 0x59; break;
  case CC_AE: op = 0x5a; break;
  default: e->failed = true; return;
  }
  we_byte(e, op);
}

static void we_emit_cmp(WasmEmit *e, int32_t a, int32_t b, Cond cond, bool w32) {
  we_emit_cmp_ex(e, a, b, cond, w32, false);
}

static void we_emit_fcmp(WasmEmit *e, int32_t a, int32_t b, int64_t fop) {
  bool f64 = e->s->values[a].cls == SC_F64;
  we_push_value(e, a);
  we_push_value(e, b);
  /* DYN_OP_EQ..DYN_OP_GE = EQ, NE, LT, LE, GT, GE */
  static const unsigned f32_ops[6] = {0x5b, 0x5c, 0x5d, 0x5f, 0x5e, 0x60};
  if (fop < 0 || fop >= 6) { e->failed = true; return; }
  we_byte(e, f32_ops[fop] + (f64 ? 6u : 0u));
}

static void we_emit_trap_if_zero(WasmEmit *e) {
  we_byte(e, 0x45); /* i32.eqz */
  we_byte(e, 0x04); we_byte(e, 0x40); /* if void */
  we_byte(e, 0x00); /* unreachable */
  we_byte(e, 0x0b); /* end */
}

/* Exact inline IEEE-754 fmod/fmodf (Sterbenz-exact power-of-2 reduction),
   matching codegen_wasm.c so zero external fmod import is required. */
static void we_emit_fmod(WasmEmit *e, int32_t la, int32_t rb, bool f64) {
  unsigned vt = f64 ? 0x7c : 0x7d;
  unsigned d = f64 ? 14u : 0u, cmp = f64 ? 6u : 0u;
  uint32_t lv = we_scratch(e, vt, 0);
  uint32_t x = we_scratch(e, vt, 1);
  uint32_t y = we_scratch(e, vt, 2);
  uint32_t scale = we_scratch(e, vt, 3);
  uint32_t res = we_scratch(e, vt, 4);

  we_push_value(e, la);
  we_tee(e, lv);
  we_byte(e, 0x8b + d); /* abs */
  we_set(e, x);
  we_push_value(e, rb);
  we_byte(e, 0x8b + d); /* abs */
  we_set(e, y);

  /* (x - x != 0) | (y != y) | (y == 0) */
  we_get(e, x); we_get(e, x); we_byte(e, 0x93 + d);
  if (f64) we_f64_bits(e, 0); else we_f32_bits(e, 0);
  we_byte(e, 0x5c + cmp); /* ne */
  we_get(e, y); we_get(e, y); we_byte(e, 0x5c + cmp); we_byte(e, 0x72);
  we_get(e, y);
  if (f64) we_f64_bits(e, 0); else we_f32_bits(e, 0);
  we_byte(e, 0x5b + cmp); /* eq */
  we_byte(e, 0x72);

  we_byte(e, 0x04); we_byte(e, 0x40); /* if */
  if (f64) { we_f64_bits(e, 0); we_f64_bits(e, 0); } else { we_f32_bits(e, 0); we_f32_bits(e, 0); }
  we_byte(e, 0x95 + d); /* 0/0 = NaN */
  we_set(e, res);
  we_byte(e, 0x05); /* else */
  we_get(e, y); we_set(e, scale);
  /* Scale up loop: while scale <= x * 0.5: scale *= 2 */
  we_byte(e, 0x02); we_byte(e, 0x40); /* block */
  we_byte(e, 0x03); we_byte(e, 0x40); /* loop */
  we_get(e, scale);
  we_get(e, x);
  if (f64) we_f64_bits(e, UINT64_C(0x3fe0000000000000)); else we_f32_bits(e, 0x3f000000u); /* 0.5 */
  we_byte(e, 0x94 + d); /* mul */
  we_byte(e, 0x5e + cmp); /* gt */
  we_byte(e, 0x0d); we_u(e, 1); /* br_if 1 */
  we_get(e, scale);
  if (f64) we_f64_bits(e, UINT64_C(0x4000000000000000)); else we_f32_bits(e, 0x40000000u); /* 2.0 */
  we_byte(e, 0x94 + d); /* mul */
  we_set(e, scale);
  we_byte(e, 0x0c); we_u(e, 0); /* br 0 */
  we_byte(e, 0x0b); we_byte(e, 0x0b);
  /* Subtract loop */
  we_byte(e, 0x02); we_byte(e, 0x40); /* block */
  we_byte(e, 0x03); we_byte(e, 0x40); /* loop */
  we_get(e, x); we_get(e, scale); we_byte(e, 0x60 + cmp); /* ge */
  we_byte(e, 0x04); we_byte(e, 0x40);
  we_get(e, x); we_get(e, scale); we_byte(e, 0x93 + d); we_set(e, x);
  we_byte(e, 0x0b);
  we_get(e, scale); we_get(e, y); we_byte(e, 0x5f + cmp); /* le */
  we_byte(e, 0x0d); we_u(e, 1); /* br_if 1 */
  we_get(e, scale);
  if (f64) we_f64_bits(e, UINT64_C(0x3fe0000000000000)); else we_f32_bits(e, 0x3f000000u); /* 0.5 */
  we_byte(e, 0x94 + d);
  we_set(e, scale);
  we_byte(e, 0x0c); we_u(e, 0);
  we_byte(e, 0x0b); we_byte(e, 0x0b);
  we_get(e, x); we_get(e, lv); we_byte(e, 0x98 + d); /* copysign */
  we_set(e, res);
  we_byte(e, 0x0b); /* end if */
  we_get(e, res);
}

/* Compute high 64 bits of 64x64 multiply (signed or unsigned) onto Wasm stack (i64). */
static void we_emit_mulh(WasmEmit *e, int32_t a, int32_t b, bool is_signed) {
  uint32_t la = we_scratch(e, 0x7e, 0), lb = we_scratch(e, 0x7e, 1);
  uint32_t a0 = we_scratch(e, 0x7e, 2), a1 = we_scratch(e, 0x7e, 3);
  uint32_t b0 = we_scratch(e, 0x7e, 4), b1 = we_scratch(e, 0x7e, 5);
  we_push_i64(e, a); we_tee(e, la);
  we_i64_const(e, 0xffffffffLL); we_byte(e, 0x83); we_set(e, a0);
  we_get(e, la); we_i64_const(e, 32); we_byte(e, 0x88); we_set(e, a1);
  we_push_i64(e, b); we_tee(e, lb);
  we_i64_const(e, 0xffffffffLL); we_byte(e, 0x83); we_set(e, b0);
  we_get(e, lb); we_i64_const(e, 32); we_byte(e, 0x88); we_set(e, b1);
  /* Unsigned high product:
     p00 = a0*b0; p01 = a0*b1; p10 = a1*b0; p11 = a1*b1;
     mid = (p00 >> 32) + (p01 & 0xffffffff) + (p10 & 0xffffffff);
     hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32); */
  we_get(e, a1); we_get(e, b1); we_byte(e, 0x7e); /* p11 */
  we_get(e, a0); we_get(e, b1); we_byte(e, 0x7e); we_i64_const(e, 32); we_byte(e, 0x88); we_byte(e, 0x7c);
  we_get(e, a1); we_get(e, b0); we_byte(e, 0x7e); we_i64_const(e, 32); we_byte(e, 0x88); we_byte(e, 0x7c);
  we_get(e, a0); we_get(e, b0); we_byte(e, 0x7e); we_i64_const(e, 32); we_byte(e, 0x88);
  we_get(e, a0); we_get(e, b1); we_byte(e, 0x7e); we_i64_const(e, 0xffffffffLL); we_byte(e, 0x83); we_byte(e, 0x7c);
  we_get(e, a1); we_get(e, b0); we_byte(e, 0x7e); we_i64_const(e, 0xffffffffLL); we_byte(e, 0x83); we_byte(e, 0x7c);
  we_i64_const(e, 32); we_byte(e, 0x88);
  we_byte(e, 0x7c); /* unsigned hi on stack */
  if (is_signed) {
    /* Signed adjustment: hi -= ((a >>s 63) & b) + ((b >>s 63) & a) */
    we_get(e, la); we_i64_const(e, 63); we_byte(e, 0x87); we_get(e, lb); we_byte(e, 0x83);
    we_byte(e, 0x7d); /* sub */
    we_get(e, lb); we_i64_const(e, 63); we_byte(e, 0x87); we_get(e, la); we_byte(e, 0x83);
    we_byte(e, 0x7d); /* sub */
  }
}

/* Emit computation of SSA value `id`, leaving its result (of kind e->kind[id]) on Wasm stack. */
static void we_emit_compute(WasmEmit *e, uint32_t id) {
  Ssa *s = e->s;
  const SsaValue *v = &s->values[id];
  WasmValKind k = e->kind[id];
  switch (v->op) {
  case SO_CONST:
    if (k == WV_F32) we_f32_bits(e, (uint32_t)(uint64_t)ssa_aux(s, v));
    else if (k == WV_F64) we_f64_bits(e, (uint64_t)ssa_aux(s, v));
    else if (k == WV_V128) { we_i64_const(e, ssa_aux(s, v)); we_simd_op(e, 18); } /* i64x2.splat */
    else if (k == WV_I64) we_i64_const(e, ssa_aux(s, v));
    else we_i32_const(e, (int32_t)(uint32_t)(uint64_t)ssa_aux(s, v));
    return;
  case SO_PARAM:
    we_get(e, (uint32_t)ssa_aux(s, v));
    return;
  case SO_COPY:
    we_push_as_kind(e, v->a, k);
    return;
  case SO_FRAME: {
    int64_t off = (int64_t)e->frame_bytes + ssa_aux(s, v);
    we_get(e, e->base_local);
    if (off != 0) { we_i32_const(e, (int32_t)off); we_byte(e, 0x6a); }
    return;
  }
  case SO_SYMBOL: {
    uint32_t sym = (uint32_t)ssa_aux(s, v);
    if (!sym) { e->failed = true; return; }
    uint32_t rtype = (ssa_aux2(s, v) == SYM_FUNCTION) ? 1u : 4u;
    we_byte(e, 0x41); /* i32.const */
    we_reloc(e, rtype, sym - 1u, rtype == 4u ? v->c : 0);
    return;
  }
  case SO_LEA: {
    uint32_t off = we_emit_mem_addr(e, v->a, v->b, v->scale, ssa_aux(s, v));
    if (off) { we_i32_const(e, (int32_t)off); we_byte(e, 0x6a); }
    return;
  }
  case SO_ADD: case SO_SUB: case SO_MUL: case SO_AND: case SO_OR: case SO_XOR:
  case SO_SHL: case SO_SHR: case SO_SAR: case SO_DIV: case SO_REM: {
    bool is_32 = (k == WV_I32_U || k == WV_I32_S);
    if (v->rotate && (v->op == SO_SHL || v->op == SO_SHR)) {
      if (is_32) { we_push_i32(e, v->a); we_push_i32(e, v->b); }
      else { we_push_i64(e, v->a); we_push_i64(e, v->b); }
      we_byte(e, is_32 ? (v->op == SO_SHL ? 0x77 : 0x78) : (v->op == SO_SHL ? 0x89 : 0x8a));
      return;
    }
    if (is_32) { we_push_i32(e, v->a); we_push_i32(e, v->b); }
    else { we_push_i64(e, v->a); we_push_i64(e, v->b); }
    bool sign = ssa_aux2(s, v) != 0;
    unsigned op32 = v->op == SO_ADD ? 0x6a : v->op == SO_SUB ? 0x6b : v->op == SO_MUL ? 0x6c :
                    v->op == SO_DIV ? (sign ? 0x6d : 0x6e) : v->op == SO_REM ? (sign ? 0x6f : 0x70) :
                    v->op == SO_AND ? 0x71 : v->op == SO_OR ? 0x72 : v->op == SO_XOR ? 0x73 :
                    v->op == SO_SHL ? 0x74 : v->op == SO_SAR ? 0x75 : 0x76;
    we_byte(e, op32 + (is_32 ? 0u : 0x12u));
    return;
  }
  case SO_NEG:
    if (k == WV_I32_U || k == WV_I32_S) {
      we_i32_const(e, 0); we_push_i32(e, v->a); we_byte(e, 0x6b);
    } else {
      we_i64_const(e, 0); we_push_i64(e, v->a); we_byte(e, 0x7d);
    }
    return;
  case SO_NOT:
    if (k == WV_I32_U || k == WV_I32_S) {
      we_push_i32(e, v->a); we_i32_const(e, -1); we_byte(e, 0x73);
    } else {
      we_push_i64(e, v->a); we_i64_const(e, -1); we_byte(e, 0x85);
    }
    return;
  case SO_BSWAP: {
    unsigned bits = (unsigned)ssa_aux(s, v);
    if (bits == 16) {
      uint32_t t = we_scratch(e, 0x7f, 0);
      we_push_i32(e, v->a); we_tee(e, t);
      we_i32_const(e, 8); we_byte(e, 0x74); we_i32_const(e, 0xff00); we_byte(e, 0x71);
      we_get(e, t); we_i32_const(e, 8); we_byte(e, 0x76); we_i32_const(e, 0xff); we_byte(e, 0x71);
      we_byte(e, 0x72);
      if (k == WV_I64) we_byte(e, 0xad);
    } else if (bits == 32) {
      uint32_t t = we_scratch(e, 0x7f, 0);
      we_push_i32(e, v->a); we_tee(e, t);
      we_i32_const(e, 24); we_byte(e, 0x74);
      we_get(e, t); we_i32_const(e, 0xff00); we_byte(e, 0x71); we_i32_const(e, 8); we_byte(e, 0x74); we_byte(e, 0x72);
      we_get(e, t); we_i32_const(e, 8); we_byte(e, 0x76); we_i32_const(e, 0xff00); we_byte(e, 0x71); we_byte(e, 0x72);
      we_get(e, t); we_i32_const(e, 24); we_byte(e, 0x76); we_byte(e, 0x72);
      if (k == WV_I64) we_byte(e, 0xad);
    } else {
      uint32_t t = we_scratch(e, 0x7e, 0);
      we_push_i64(e, v->a); we_set(e, t);
      for (unsigned bi = 0; bi < 8; ++bi) {
        we_get(e, t);
        if (bi) { we_i64_const(e, (int64_t)(bi * 8)); we_byte(e, 0x88); }
        we_i64_const(e, 0xff); we_byte(e, 0x83);
        unsigned dst_sh = (7u - bi) * 8u;
        if (dst_sh) { we_i64_const(e, (int64_t)dst_sh); we_byte(e, 0x86); }
        if (bi) we_byte(e, 0x84);
      }
    }
    return;
  }
  case SO_BITOP: {
    uint32_t kind = (uint32_t)ssa_aux(s, v);
    unsigned bits = (unsigned)ssa_aux2(s, v);
    if (bits == 64) {
      we_push_i64(e, v->a);
      we_byte(e, kind == DYN_MATH_INTRINSIC_CLZ ? 0x79 : kind == DYN_MATH_INTRINSIC_CTZ ? 0x7a : 0x7b);
      if (k != WV_I64) we_byte(e, 0xa7); /* i32.wrap_i64 */
    } else {
      we_push_i32(e, v->a);
      if (bits < 32) {
        we_i32_const(e, bits == 8 ? 0xff : 0xffff);
        we_byte(e, 0x71); /* i32.and */
      }
      if (kind == DYN_MATH_INTRINSIC_CLZ) {
        we_byte(e, 0x67); /* i32.clz */
        if (bits < 32) {
          we_i32_const(e, (int32_t)(32 - bits));
          we_byte(e, 0x6b); /* i32.sub */
        }
      } else if (kind == DYN_MATH_INTRINSIC_CTZ) {
        if (bits < 32) {
          we_i32_const(e, (int32_t)(1u << bits));
          we_byte(e, 0x72); /* i32.or */
        }
        we_byte(e, 0x68); /* i32.ctz */
      } else {
        we_byte(e, 0x69); /* i32.popcnt */
      }
      if (k == WV_I64) we_byte(e, 0xad); /* i64.extend_i32_u */
    }
    return;
  }
  case SO_EXT: {
    unsigned bits = (unsigned)ssa_aux(s, v);
    bool sign = ssa_aux2(s, v) != 0;
    if (bits <= 32) {
      we_push_i32(e, v->a);
      if (bits == 8) {
        if (sign) we_byte(e, 0xc0); /* i32.extend8_s */
        else { we_i32_const(e, 0xff); we_byte(e, 0x71); }
      } else if (bits == 16) {
        if (sign) we_byte(e, 0xc1); /* i32.extend16_s */
        else { we_i32_const(e, 0xffff); we_byte(e, 0x71); }
      } else if (bits < 32) {
        if (sign) {
          we_i32_const(e, (int32_t)(32 - bits)); we_byte(e, 0x74);
          we_i32_const(e, (int32_t)(32 - bits)); we_byte(e, 0x75);
        } else {
          we_i32_const(e, (int32_t)((1u << bits) - 1u)); we_byte(e, 0x71);
        }
      }
      /* bits == 32: i32 value is already 32 bits; k is WV_I32_S or WV_I32_U. */
    } else {
      we_push_i64(e, v->a);
    }
    return;
  }
  case SO_CMP:
    we_emit_cmp(e, v->a, v->b, (Cond)v->cond, v->w32);
    return;
  case SO_FCMP:
    we_emit_fcmp(e, v->a, v->b, ssa_aux(s, v));
    return;
  case SO_FADD: case SO_FSUB: case SO_FMUL: case SO_FDIV: {
    bool f64 = (k == WV_F64);
    we_push_value(e, v->a);
    we_push_value(e, v->b);
    unsigned op = v->op == SO_FADD ? 0x92 : v->op == SO_FSUB ? 0x93 : v->op == SO_FMUL ? 0x94 : 0x95;
    we_byte(e, op + (f64 ? 14u : 0u));
    return;
  }
  case SO_FNEG:
    we_push_value(e, v->a);
    we_byte(e, k == WV_F64 ? 0x9a : 0x8c);
    return;
  case SO_MATH: {
    bool f64 = (k == WV_F64);
    DynMathIntrinsic mk = (DynMathIntrinsic)ssa_aux(s, v);
    we_push_value(e, v->a);
    if (mk == DYN_MATH_INTRINSIC_COPYSIGN) {
      we_push_value(e, v->b);
      we_byte(e, f64 ? 0xa6 : 0x98);
      return;
    }
    unsigned op = mk == DYN_MATH_INTRINSIC_SQRT ? 0x91 :
                  mk == DYN_MATH_INTRINSIC_FLOOR ? 0x8e :
                  mk == DYN_MATH_INTRINSIC_CEIL ? 0x8d : 0x8f; /* trunc */
    we_byte(e, op + (f64 ? 14u : 0u));
    return;
  }
  case SO_ITOF: {
    bool u64 = ssa_aux(s, v) != 0;
    bool f64 = (k == WV_F64);
    if (!u64 && e->kind[v->a] == WV_I32_S) {
      we_push_i32(e, v->a);
      we_byte(e, f64 ? 0xb7 : 0xb2); /* convert_i32_s */
    } else if (!u64 && e->kind[v->a] == WV_I32_U) {
      we_push_i32(e, v->a);
      we_byte(e, f64 ? 0xb8 : 0xb3); /* convert_i32_u */
    } else {
      we_push_i64(e, v->a);
      we_byte(e, f64 ? (u64 ? 0xba : 0xb9) : (u64 ? 0xb5 : 0xb4)); /* convert_i64_u/s */
    }
    return;
  }
  case SO_FTOI: {
    bool u64 = ssa_aux(s, v) != 0;
    bool f64 = s->values[v->a].cls == SC_F64;
    we_push_value(e, v->a);
    we_byte(e, 0xfc);
    we_u(e, 4u + (f64 ? 2u : 0u) + (u64 ? 1u : 0u)); /* i64.trunc_sat_f{32,64}_{s,u} */
    return;
  }
  case SO_FCVT:
    we_push_value(e, v->a);
    we_byte(e, k == WV_F64 ? 0xbb : 0xb6); /* f64.promote_f32 / f32.demote_f64 */
    return;
  case SO_BITS: {
    uint8_t src_cls = s->values[v->a].cls;
    if (k == WV_F32) { we_push_i32(e, v->a); we_byte(e, 0xbe); }
    else if (k == WV_F64) { we_push_i64(e, v->a); we_byte(e, 0xbf); }
    else if (src_cls == SC_F32) { we_push_value(e, v->a); we_byte(e, 0xbc); }
    else { we_push_value(e, v->a); we_byte(e, 0xbd); }
    return;
  }
  /* Zero-copy operand helper for SO_ADDO / SO_SUBO / SO_MULO: if operand is
     already in a Wasm local (or param), reuse it directly instead of copying
     to a scratch local; constants are rematerialized inline. */
  case SO_ADDO: case SO_SUBO: {
    bool sign = ssa_aux2(s, v) != 0;
    uint32_t dst_loc = (!e->inlined[id] && e->local_of[id] != UINT32_MAX) ? e->local_of[id] : UINT32_MAX;
    if (v->w32 && !sign) {
      bool a_const = s->values[v->a].op == SO_CONST;
      bool b_const = s->values[v->b].op == SO_CONST;
      uint32_t la = (!a_const && !e->inlined[v->a] && e->kind[v->a] != WV_I64) ? e->local_of[v->a]
                  : (!a_const && s->values[v->a].op == SO_PARAM && e->kind[v->a] != WV_I64) ? (uint32_t)ssa_aux(s, &s->values[v->a])
                  : UINT32_MAX;
      uint32_t lb = (!b_const && !e->inlined[v->b] && e->kind[v->b] != WV_I64) ? e->local_of[v->b]
                  : (!b_const && s->values[v->b].op == SO_PARAM && e->kind[v->b] != WV_I64) ? (uint32_t)ssa_aux(s, &s->values[v->b])
                  : UINT32_MAX;
      if (!a_const && (la == UINT32_MAX || la == dst_loc)) {
        la = we_scratch(e, 0x7f, 0);
        we_push_i32(e, v->a); we_set(e, la);
      }
      if (!b_const && (lb == UINT32_MAX || lb == dst_loc)) {
        lb = we_scratch(e, 0x7f, 1);
        we_push_i32(e, v->b); we_set(e, lb);
      }
      uint32_t lr = dst_loc != UINT32_MAX ? dst_loc : we_scratch(e, 0x7f, 2);
      if (a_const) we_push_i32(e, v->a); else we_get(e, la);
      if (b_const) we_push_i32(e, v->b); else we_get(e, lb);
      we_byte(e, v->op == SO_ADDO ? 0x6a : 0x6b);
      if (v->op == SO_ADDO) {
        we_tee(e, lr);
        if (a_const) we_push_i32(e, v->a); else we_get(e, la);
        we_byte(e, 0x4f); /* r >=u a */
      } else {
        we_set(e, lr);
        if (a_const) we_push_i32(e, v->a); else we_get(e, la);
        if (b_const) we_push_i32(e, v->b); else we_get(e, lb);
        we_byte(e, 0x4f); /* a >=u b */
      }
      we_emit_trap_if_zero(e);
      if (dst_loc == UINT32_MAX) we_get(e, lr);
      return;
    }
    bool a_const = s->values[v->a].op == SO_CONST;
    bool b_const = s->values[v->b].op == SO_CONST;
    uint32_t la = (!a_const && !e->inlined[v->a] && e->kind[v->a] == WV_I64) ? e->local_of[v->a]
                : (!a_const && s->values[v->a].op == SO_PARAM && e->kind[v->a] == WV_I64) ? (uint32_t)ssa_aux(s, &s->values[v->a])
                : UINT32_MAX;
    uint32_t lb = (!b_const && !e->inlined[v->b] && e->kind[v->b] == WV_I64) ? e->local_of[v->b]
                : (!b_const && s->values[v->b].op == SO_PARAM && e->kind[v->b] == WV_I64) ? (uint32_t)ssa_aux(s, &s->values[v->b])
                : UINT32_MAX;
    if (!a_const && (la == UINT32_MAX || la == dst_loc)) {
      la = we_scratch(e, 0x7e, 0);
      we_push_i64(e, v->a); we_set(e, la);
    }
    if (!b_const && (lb == UINT32_MAX || lb == dst_loc)) {
      lb = we_scratch(e, 0x7e, 1);
      we_push_i64(e, v->b); we_set(e, lb);
    }
    uint32_t lr = dst_loc != UINT32_MAX ? dst_loc : we_scratch(e, 0x7e, 2);
    if (a_const) we_push_i64(e, v->a); else we_get(e, la);
    if (b_const) we_push_i64(e, v->b); else we_get(e, lb);
    we_byte(e, v->op == SO_ADDO ? 0x7c : 0x7d);
    we_set(e, lr);
    if (sign) {
      if (a_const) we_push_i64(e, v->a); else we_get(e, la);
      we_get(e, lr); we_byte(e, 0x85);
      if (v->op == SO_ADDO) {
        if (b_const) we_push_i64(e, v->b); else we_get(e, lb);
        we_get(e, lr);
      } else {
        if (a_const) we_push_i64(e, v->a); else we_get(e, la);
        if (b_const) we_push_i64(e, v->b); else we_get(e, lb);
      }
      we_byte(e, 0x85);
      we_byte(e, 0x83);
      we_i64_const(e, 0);
      we_byte(e, 0x59); /* >=s 0 */
    } else if (v->op == SO_ADDO) {
      we_get(e, lr);
      if (a_const) we_push_i64(e, v->a); else we_get(e, la);
      we_byte(e, 0x5a); /* >=u */
    } else {
      if (a_const) we_push_i64(e, v->a); else we_get(e, la);
      if (b_const) we_push_i64(e, v->b); else we_get(e, lb);
      we_byte(e, 0x5a); /* >=u */
    }
    we_emit_trap_if_zero(e);
    if (dst_loc == UINT32_MAX) we_get(e, lr);
    return;
  }
  case SO_MULO: {
    bool sign = ssa_aux2(s, v) != 0;
    uint32_t la = we_scratch(e, 0x7e, 0), lb = we_scratch(e, 0x7e, 1), lr = we_scratch(e, 0x7e, 2);
    we_push_i64(e, v->a); we_set(e, la);
    we_push_i64(e, v->b); we_set(e, lb);
    we_get(e, la); we_get(e, lb); we_byte(e, 0x7e); we_set(e, lr);
    we_get(e, lb); we_byte(e, 0x50); /* lb == 0 */
    we_byte(e, 0x04); we_byte(e, 0x40); /* if zero: ok */
    we_byte(e, 0x05); /* else */
    if (sign) {
      /* Guard INT64_MIN * -1 and -1 * INT64_MIN */
      we_get(e, la); we_i64_const(e, INT64_MIN); we_byte(e, 0x51);
      we_get(e, lb); we_i64_const(e, -1); we_byte(e, 0x51);
      we_byte(e, 0x71); we_byte(e, 0x45); we_emit_trap_if_zero(e);
      we_get(e, lb); we_i64_const(e, INT64_MIN); we_byte(e, 0x51);
      we_get(e, la); we_i64_const(e, -1); we_byte(e, 0x51);
      we_byte(e, 0x71); we_byte(e, 0x45); we_emit_trap_if_zero(e);
    }
    we_get(e, lr); we_get(e, lb); we_byte(e, sign ? 0x7f : 0x80);
    we_get(e, la); we_byte(e, 0x51);
    we_emit_trap_if_zero(e);
    we_byte(e, 0x0b); /* end if */
    we_get(e, lr);
    return;
  }
  case SO_MULH:
    we_emit_mulh(e, v->a, v->b, ssa_aux2(s, v) != 0);
    return;
  case SO_LOAD:
  case SO_VLOAD: {
    uint32_t off = we_emit_mem_addr(e, v->a, v->b, v->scale, ssa_aux(s, v));
    int64_t mem = ssa_aux2(s, v);
    unsigned bits = (unsigned)(mem & 0xff);
    bool sign = (mem >> 8 & 1) != 0;
    bool flt = (mem >> 9 & 1) != 0;
    unsigned op = flt ? (bits == 32 ? 0x2a : 0x2b)
                : bits == 8 ? (sign ? 0x2c : 0x2d)
                : bits == 16 ? (sign ? 0x2e : 0x2f)
                : bits == 32 ? 0x28 : 0x29;
    we_byte(e, op);
    we_u(e, 0); /* p2align=0 (safe for packed/unaligned) */
    we_u(e, off);
    return;
  }
  case SO_VLOAD_VEC: {
    uint32_t off = we_emit_mem_addr(e, v->a, v->b, v->scale, ssa_aux(s, v));
    we_simd_op(e, 0); /* v128.load */
    we_u(e, 0);
    we_u(e, off);
    return;
  }
  case SO_VOP: {
    DynType vt = (DynType)ssa_aux(s, v);
    int64_t op_raw = ssa_aux2(s, v);
    DynType elem = dyn_simd_elem(vt);
    if (op_raw == -1) {
      we_push_for_type(e, v->a, elem);
      we_simd_op(e, we_simd_splat_op(elem));
      return;
    }
    if (op_raw >= 64) {
      int sop = ((int)op_raw & 0xff) - 64;
      if (sop == 19 || sop == 20) { /* SHL_IMM / SHR_IMM */
        uint32_t shift_imm = (uint32_t)(((uint64_t)op_raw >> 8) & 0xffu);
        unsigned ebytes = dyn_simd_bytes(vt) / dyn_simd_lanes(vt);
        unsigned base = ebytes == 1 ? 107u : ebytes == 2 ? 139u : ebytes == 4 ? 171u : 203u;
        unsigned sub = sop == 19 ? base : (dyn_simd_is_signed(vt) ? base + 1u : base + 2u);
        we_push_value(e, v->a);
        we_i32_const(e, (int32_t)shift_imm);
        we_simd_op(e, sub);
        return;
      }
      if (sop == 10) { /* #simd_select(mask, t, f) -> v128.bitselect(t, f, mask) */
        we_push_value(e, v->b);
        we_push_value(e, v->c);
        we_push_value(e, v->a);
        we_simd_op(e, 82);
        return;
      }
      if (sop == 11) { /* #simd_movemask -> *.bitmask */
        we_push_value(e, v->a);
        we_simd_op(e, we_simd_ext_unary_op(sop, vt));
        if (k == WV_I64) we_byte(e, 0xad); /* i64.extend_i32_u */
        return;
      }
      if (sop == 12) { /* #simd_shuffle_bytes(table, idx) -> swizzle(table, idx & 0x8f) */
        we_push_value(e, v->a);
        we_push_value(e, v->b);
        we_i32_const(e, 0x8f);
        we_simd_op(e, 15); /* i8x16.splat */
        we_simd_op(e, 78); /* v128.and */
        we_simd_op(e, 14); /* i8x16.swizzle */
        return;
      }
      we_push_value(e, v->a);
      if (v->b >= 0) {
        we_push_value(e, v->b);
        we_simd_op(e, we_simd_ext_bin_op(sop, vt));
      } else {
        we_simd_op(e, we_simd_ext_unary_op(sop, vt));
      }
      return;
    }
    DynOperator dop = (DynOperator)op_raw;
    we_push_value(e, v->a);
    if (v->b >= 0) {
      we_push_value(e, v->b);
      we_simd_op(e, we_simd_bin_op(dop, elem));
    } else {
      we_simd_op(e, we_simd_unary_op(dop, elem));
    }
    return;
  }
  case SO_SELECT: {
    const SsaValue *cv = v->a >= 0 ? &s->values[v->a] : NULL;
    bool swapped = false;
    if (cv && e->inlined[v->a] && cv->op == SO_CMP && (Cond)cv->cond == CC_E) {
      uint32_t z32 = 0;
      bool use_s = false;
      if (we_can_cmp_i32(e, cv->a, cv->b, CC_NE, cv->w32, &use_s) &&
          ((we_const_fits_u32(s, cv->b, &z32) && z32 == 0) ||
           (we_const_fits_u32(s, cv->a, &z32) && z32 == 0)))
        swapped = true;
    }
    we_push_as_kind(e, swapped ? v->c : v->b, k);
    we_push_as_kind(e, swapped ? v->b : v->c, k);
    if (cv && e->inlined[v->a] && cv->op == SO_CMP) {
      Cond cc = swapped ? ssa_negate((Cond)cv->cond) : (Cond)cv->cond;
      we_emit_cmp_ex(e, cv->a, cv->b, cc, cv->w32, true);
    } else if (e->kind[v->a] == WV_I64) {
      we_push_i64(e, v->a); we_i64_const(e, 0); we_byte(e, 0x52); /* i64.ne */
    } else {
      we_push_i32(e, v->a);
    }
    we_byte(e, 0x1b); /* select */
    return;
  }
  default:
    e->failed = true;
    return;
  }
}

static void we_push_value(WasmEmit *e, int32_t id) {
  if (id < 0) { e->failed = true; return; }
  if (e->inlined[id]) we_emit_compute(e, (uint32_t)id);
  else we_get(e, e->local_of[id]);
}

/* Emit a statement-level (non-inlined or effectful) SSA instruction. */
static void we_emit_stmt(WasmEmit *e, uint32_t id) {
  Ssa *s = e->s;
  const SsaValue *v = &s->values[id];
  if (v->dead || v->op == SO_PHI || v->op == SO_RESULT) return;
  if (e->inlined[id]) return;

  switch (v->op) {
  case SO_CHECK:
    we_emit_cmp_ex(e, v->a, v->b, ssa_negate((Cond)v->cond), v->w32, true);
    we_byte(e, 0x04); we_byte(e, 0x40); /* if */
    we_byte(e, 0x00);                   /* unreachable */
    we_byte(e, 0x0b);                   /* end */
    return;
  case SO_CHECK_SHL: {
    bool sign = ssa_aux2(s, v) != 0;
    uint32_t la = we_scratch(e, 0x7e, 0), lb = we_scratch(e, 0x7e, 1);
    we_push_i64(e, v->a); we_set(e, la);
    we_push_i64(e, v->b); we_set(e, lb);
    we_get(e, la); we_get(e, lb); we_byte(e, 0x86); /* shl */
    we_get(e, lb); we_byte(e, sign ? 0x87 : 0x88);   /* shr_s / shr_u */
    we_get(e, la); we_byte(e, 0x51);                 /* eq */
    we_emit_trap_if_zero(e);
    return;
  }
  case SO_STORE:
  case SO_VSTORE: {
    int64_t mem = ssa_aux2(s, v);
    unsigned bits = (unsigned)(mem & 0xff);
    bool flt = (mem >> 9 & 1) != 0;
    uint32_t off = we_emit_mem_addr(e, v->a, v->b, v->scale, ssa_aux(s, v));
    if (flt) we_push_value(e, v->c);
    else if (bits <= 32) we_push_i32(e, v->c);
    else we_push_i64(e, v->c);
    unsigned op = flt ? (bits == 32 ? 0x38 : 0x39)
                : bits == 8 ? 0x3a : bits == 16 ? 0x3b : bits == 32 ? 0x36 : 0x37;
    we_byte(e, op);
    we_u(e, 0);
    we_u(e, off);
    return;
  }
  case SO_VSTORE_VEC: {
    uint32_t off = we_emit_mem_addr(e, v->a, v->b, v->scale, ssa_aux(s, v));
    we_push_value(e, v->c);
    we_simd_op(e, 11); /* v128.store */
    we_u(e, 0);
    we_u(e, off);
    return;
  }
  case SO_COPYMEM: {
    uint64_t sz = (uint64_t)ssa_aux(s, v);
    if (sz == 0) return;
    we_push_i32(e, v->a);
    we_push_i32(e, v->b);
    we_i32_const(e, (int32_t)(uint32_t)sz);
    we_byte(e, 0xfc); we_u(e, 10); we_byte(e, 0); we_byte(e, 0); /* memory.copy 0, 0 */
    return;
  }
  case SO_ZEROMEM: {
    uint64_t sz = (uint64_t)ssa_aux(s, v);
    if (sz == 0) return;
    if (sz <= 16 && (sz == 1 || sz == 2 || sz == 4 || sz == 8 || sz == 16)) {
      uint32_t dst = we_scratch(e, 0x7f, 0);
      we_push_i32(e, v->a);
      if (sz == 16) {
        we_tee(e, dst);
        we_i64_const(e, 0); we_byte(e, 0x37); we_u(e, 0); we_u(e, 0);
        we_get(e, dst);
        we_i64_const(e, 0); we_byte(e, 0x37); we_u(e, 0); we_u(e, 8);
      } else if (sz == 8) {
        we_i64_const(e, 0); we_byte(e, 0x37); we_u(e, 0); we_u(e, 0);
      } else if (sz == 4) {
        we_i32_const(e, 0); we_byte(e, 0x36); we_u(e, 0); we_u(e, 0);
      } else if (sz == 2) {
        we_i32_const(e, 0); we_byte(e, 0x3b); we_u(e, 0); we_u(e, 0);
      } else {
        we_i32_const(e, 0); we_byte(e, 0x3a); we_u(e, 0); we_u(e, 0);
      }
      return;
    }
    we_push_i32(e, v->a);
    we_i32_const(e, 0);
    we_i32_const(e, (int32_t)(uint32_t)sz);
    we_byte(e, 0xfc); we_u(e, 11); we_byte(e, 0); /* memory.fill 0 */
    return;
  }
  case SO_SIMD: {
    DynType vt = (DynType)ssa_aux(s, v);
    int64_t op_raw = ssa_aux2(s, v);
    DynType elem = dyn_simd_elem(vt);
    we_push_i32(e, v->a); /* dst */
    we_push_i32(e, v->b); we_simd_op(e, 0); we_u(e, 0); we_u(e, 0); /* v128.load */
    if (v->c >= 0) {
      we_push_i32(e, v->c); we_simd_op(e, 0); we_u(e, 0); we_u(e, 0);
      we_simd_op(e, op_raw >= 64 ? we_simd_ext_bin_op((int)(op_raw - 64), vt)
                                 : we_simd_bin_op((DynOperator)op_raw, elem));
    } else {
      we_simd_op(e, op_raw >= 64 ? we_simd_ext_unary_op((int)(op_raw - 64), vt)
                                 : we_simd_unary_op((DynOperator)op_raw, elem));
    }
    we_simd_op(e, 11); we_u(e, 0); we_u(e, 0); /* v128.store */
    return;
  }
  case SO_VLOOP: {
    /* Native Wasm SIMD128 (v128) emission for SO_VLOOP: 4x f32/i32 or 2x f64/i64
       vector loop with runtime bounds + disjoint-range alias checks and bit-exact
       IEEE-754 ordered float reductions. */
    const uint32_t *w = &s->lists[ssa_val_list(s, v)];
    uint32_t bases = w[0], sum_count = w[1], ops = w[3], step = w[16], counter_step = w[17];
    uint32_t sums_at = w[8], inputs_at = w[9], length_count = w[10], lengths_at = w[11];
    uint32_t bytes = w[18] & 0xff, lanes = 16u / bytes;
    bool wide = bytes == 8, integer = (w[18] >> 8 & 1) != 0;
    const uint32_t *stride = w + 4, *scale = w + 12, *program = w + VP_HEADER;

    uint32_t fbase = we_alloc_local(e, 0x7f);
    uint32_t i_start = we_alloc_local(e, 0x7e);
    uint32_t vec_iters = we_alloc_local(e, 0x7e);
    uint32_t idx64 = we_alloc_local(e, 0x7e);
    uint32_t idx_end64 = we_alloc_local(e, 0x7e);
    uint32_t idx32 = we_alloc_local(e, 0x7f);
    uint32_t idx_end32 = we_alloc_local(e, 0x7f);
    uint32_t ptr_tmp = we_alloc_local(e, 0x7f);
    uint32_t base64[VP_MAX_BASES], base32[VP_MAX_BASES];
    for (uint32_t k = 0; k < bases; ++k) {
      base64[k] = we_alloc_local(e, 0x7e);
      base32[k] = we_alloc_local(e, 0x7f);
    }
    /* Allocate v128 locals only for used VP register slots + 2 stride-2 scratch v128s. */
    uint32_t vreg[VP_TEMP];
    for (uint32_t r = 0; r < VP_TEMP; ++r) vreg[r] = UINT32_MAX;
    bool need_shuf = false;
    for (uint32_t j = 0; j < ops; ++j) {
      const uint32_t *o = program + VP_WORDS * j;
      uint32_t op = o[0];
      if (op == VP_LOAD && stride[o[4]] == 2 * bytes) need_shuf = true;
      if (op == VP_STORE2) need_shuf = true;
      if (op != VP_STORE && op != VP_STORE2 && !(op == VP_SUM && !integer)) {
        if (o[1] < VP_TEMP && vreg[o[1]] == UINT32_MAX) vreg[o[1]] = we_alloc_local(e, 0x7b);
      }
    }
    uint32_t vtmp0 = need_shuf ? we_alloc_local(e, 0x7b) : UINT32_MAX;
    uint32_t vtmp1 = need_shuf ? we_alloc_local(e, 0x7b) : UINT32_MAX;
    uint32_t sum_loc[VP_MAX_SUMS];
    for (uint32_t r = 0; r < sum_count; ++r)
      sum_loc[r] = !integer ? we_alloc_local(e, wide ? 0x7c : 0x7d) : UINT32_MAX;

    we_push_i32(e, v->a);
    we_set(e, fbase);

    /* block $done (any failed guard branches to depth 0) */
    we_byte(e, 0x02); we_byte(e, 0x40);

    /* Guard 1: i_start <u i_end and vec_iters > 0 */
    we_get(e, fbase); we_byte(e, 0x29); we_u(e, 0); we_u(e, 0); we_tee(e, i_start);
    we_get(e, fbase); we_byte(e, 0x29); we_u(e, 0); we_u(e, 8);
    we_byte(e, 0x5a); /* i64.ge_u */
    we_byte(e, 0x0d); we_u(e, 0); /* br_if $done */

    we_get(e, fbase); we_byte(e, 0x29); we_u(e, 0); we_u(e, 8);
    we_get(e, i_start);
    we_byte(e, 0x7d); /* i_end - i_start */
    if (counter_step > 1) {
      we_i64_const(e, (int64_t)(counter_step - 1u));
      we_byte(e, 0x7c); /* add */
      we_i64_const(e, (int64_t)counter_step);
      we_byte(e, 0x80); /* i64.div_u */
    }
    we_i64_const(e, ~(int64_t)(lanes - 1u));
    we_byte(e, 0x83); /* i64.and */
    we_tee(e, vec_iters);
    we_byte(e, 0x50); /* i64.eqz */
    we_byte(e, 0x0d); we_u(e, 0); /* br_if $done */

    /* Guard 2: invariant slice length checks (i_start + vec_iters <= length[k]) */
    for (uint32_t k = 0; k < length_count; ++k) {
      we_get(e, i_start); we_get(e, vec_iters); we_byte(e, 0x7c); /* add */
      we_get(e, fbase); we_byte(e, 0x29); we_u(e, 0); we_u(e, lengths_at + 8u * k);
      we_byte(e, 0x56); /* i64.gt_u */
      we_byte(e, 0x0d); we_u(e, 0);
    }

    /* Compute idx64 and idx_end64 = idx64 + vec_iters * step; ensure idx_end64 fits u32 (or 2^31 for VP_INDEX). */
    we_get(e, fbase); we_byte(e, 0x29); we_u(e, 0); we_u(e, 16); we_tee(e, idx64);
    we_get(e, vec_iters);
    if (step > 1) { we_i64_const(e, (int64_t)step); we_byte(e, 0x7e); }
    we_byte(e, 0x7c); /* add */
    we_tee(e, idx_end64);
    bool has_vp_index = false;
    for (uint32_t j = 0; j < ops; ++j)
      if (program[VP_WORDS * j] == VP_INDEX) { has_vp_index = true; break; }
    we_i64_const(e, has_vp_index ? (int64_t)UINT64_C(0x80000000) : (int64_t)UINT64_C(0xffffffff));
    we_byte(e, 0x56); /* i64.gt_u */
    we_byte(e, 0x0d); we_u(e, 0);

    /* Load base pointers. */
    for (uint32_t k = 0; k < bases; ++k) {
      we_get(e, fbase); we_byte(e, 0x29); we_u(e, 0); we_u(e, 24u + 8u * k);
      we_tee(e, base64[k]);
      we_byte(e, 0xa7); /* i32.wrap_i64 */
      we_set(e, base32[k]);
    }

    /* Guard 3: runtime disjoint-range alias checks for every stored base vs every other base. */
    for (uint32_t a = 0; a < bases; ++a) {
      bool stored = false;
      for (uint32_t j = 0; j < ops; ++j) {
        const uint32_t *o = program + VP_WORDS * j;
        if ((o[0] == VP_STORE || o[0] == VP_STORE2) && o[4] == a) { stored = true; break; }
      }
      if (!stored) continue;
      for (uint32_t b = 0; b < bases; ++b) {
        if (b == a) continue;
        unsigned sa = scale[a] == 8 ? 3u : scale[a] == 4 ? 2u : scale[a] == 2 ? 1u : 0u;
        unsigned sb = scale[b] == 8 ? 3u : scale[b] == 4 ? 2u : scale[b] == 2 ? 1u : 0u;
        /* (base[a] + idx*scale[a] >=u base[b] + idx_end*scale[b]) |
           (base[b] + idx*scale[b] >=u base[a] + idx_end*scale[a]) */
        we_get(e, base64[a]); we_get(e, idx64);
        if (sa) { we_i64_const(e, sa); we_byte(e, 0x86); }
        we_byte(e, 0x7c);
        we_get(e, base64[b]); we_get(e, idx_end64);
        if (sb) { we_i64_const(e, sb); we_byte(e, 0x86); }
        we_byte(e, 0x7c);
        we_byte(e, 0x5a); /* i64.ge_u */

        we_get(e, base64[b]); we_get(e, idx64);
        if (sb) { we_i64_const(e, sb); we_byte(e, 0x86); }
        we_byte(e, 0x7c);
        we_get(e, base64[a]); we_get(e, idx_end64);
        if (sa) { we_i64_const(e, sa); we_byte(e, 0x86); }
        we_byte(e, 0x7c);
        we_byte(e, 0x5a); /* i64.ge_u */

        we_byte(e, 0x72); /* i32.or */
        we_byte(e, 0x45); /* i32.eqz */
        we_byte(e, 0x0d); we_u(e, 0); /* br_if $done */
      }
    }

    /* Initialize constants, broadcasts, lanes, and running sums before loop. */
    for (uint32_t j = 0; j < ops; ++j) {
      const uint32_t *o = program + VP_WORDS * j;
      if (o[0] == VP_CONST) {
        if (wide) {
          we_i64_const(e, (int64_t)((uint64_t)o[3] << 32 | o[5]));
          we_simd_op(e, 18); /* i64x2.splat */
        } else {
          we_i32_const(e, (int32_t)o[5]);
          we_simd_op(e, 17); /* i32x4.splat */
        }
        we_set(e, vreg[o[1]]);
      } else if (o[0] == VP_BCAST) {
        we_get(e, fbase);
        if (wide) {
          we_byte(e, 0x29); we_u(e, 0); we_u(e, inputs_at + 8u * o[4]);
          we_simd_op(e, 18); /* i64x2.splat */
        } else {
          we_byte(e, 0x28); we_u(e, 0); we_u(e, inputs_at + 4u * o[4]);
          we_simd_op(e, 17); /* i32x4.splat */
        }
        we_set(e, vreg[o[1]]);
      } else if (o[0] == VP_SUM && integer) {
        uint32_t rkind = (o[5] >> 2) & 3u;
        if (rkind == 3u) {
          we_get(e, fbase);
          if (wide) { we_byte(e, 0x29); we_u(e, 0); we_u(e, sums_at + 8u * o[4]); we_simd_op(e, 18); }
          else { we_byte(e, 0x28); we_u(e, 0); we_u(e, sums_at + 8u * o[4]); we_simd_op(e, 17); }
        } else if (wide) {
          we_i64_const(e, 0);
          we_simd_op(e, 18); /* i64x2.splat(0) */
          we_get(e, fbase);
          we_byte(e, 0x29); we_u(e, 0); we_u(e, sums_at + 8u * o[4]);
          we_simd_op(e, 30); we_byte(e, 0); /* i64x2.replace_lane 0 */
        } else {
          we_i32_const(e, 0);
          we_simd_op(e, 17); /* i32x4.splat(0) */
          we_get(e, fbase);
          we_byte(e, 0x28); we_u(e, 0); we_u(e, sums_at + 8u * o[4]); /* i32.load low 32 bits */
          we_simd_op(e, 28); we_byte(e, 0); /* i32x4.replace_lane 0 */
        }
        we_set(e, vreg[o[1]]);
      } else if (o[0] == VP_SUM) {
        we_get(e, fbase);
        we_byte(e, wide ? 0x2b : 0x2a); we_u(e, 0); we_u(e, sums_at + bytes * o[4]);
        we_set(e, sum_loc[o[4]]);
      } else if (o[0] == VP_LANES) {
        we_i32_const(e, 0); we_simd_op(e, 17);
        we_i32_const(e, 1); we_simd_op(e, 28); we_byte(e, 1);
        we_i32_const(e, 2); we_simd_op(e, 28); we_byte(e, 2);
        we_i32_const(e, 3); we_simd_op(e, 28); we_byte(e, 3);
        we_set(e, vreg[o[1]]);
      }
    }

    we_get(e, idx64); we_byte(e, 0xa7); we_set(e, idx32);
    we_get(e, idx_end64); we_byte(e, 0xa7); we_set(e, idx_end32);

    /* loop $vec (depth 0 inside loop) */
    we_byte(e, 0x03); we_byte(e, 0x40);
    for (uint32_t j = 0; j < ops; ++j) {
      const uint32_t *o = program + VP_WORDS * j;
      uint32_t op = o[0], d = o[1], x = o[2], y = o[3], base = o[4];
      switch (op) {
      case VP_LOAD: {
        unsigned sh = scale[base] == 8 ? 3u : scale[base] == 4 ? 2u : scale[base] == 2 ? 1u : 0u;
        we_get(e, base32[base]);
        we_get(e, idx32);
        if (sh) { we_i32_const(e, (int32_t)sh); we_byte(e, 0x74); }
        we_byte(e, 0x6a); /* i32.add */
        if (stride[base] == bytes) {
          we_simd_op(e, 0); we_u(e, 0); we_u(e, 0); /* v128.load */
          we_set(e, vreg[d]);
        } else {
          /* Stride-2 deinterleave via two v128.loads + i8x16.shuffle. */
          we_tee(e, ptr_tmp);
          we_simd_op(e, 0); we_u(e, 0); we_u(e, 0); we_set(e, vtmp0);
          we_get(e, ptr_tmp);
          we_simd_op(e, 0); we_u(e, 0); we_u(e, 16); we_set(e, vtmp1);
          static const unsigned char shuf4_even[16] = {0,1,2,3, 8,9,10,11, 16,17,18,19, 24,25,26,27};
          static const unsigned char shuf4_odd[16]  = {4,5,6,7, 12,13,14,15, 20,21,22,23, 28,29,30,31};
          static const unsigned char shuf8_even[16] = {0,1,2,3,4,5,6,7, 16,17,18,19,20,21,22,23};
          static const unsigned char shuf8_odd[16]  = {8,9,10,11,12,13,14,15, 24,25,26,27,28,29,30,31};
          const unsigned char *m0 = wide ? (o[5] ? shuf8_odd : shuf8_even) : (o[5] ? shuf4_odd : shuf4_even);
          we_get(e, vtmp0); we_get(e, vtmp1); we_simd_op(e, 13);
          for (int li = 0; li < 16; ++li) we_byte(e, m0[li]);
          we_set(e, vreg[d]);
          const uint32_t *next = j + 1 < ops ? o + VP_WORDS : NULL;
          if (next && next[0] == VP_LOAD && next[4] == base && next[5] == (o[5] ^ bytes)) {
            const unsigned char *m1 = wide ? (next[5] ? shuf8_odd : shuf8_even) : (next[5] ? shuf4_odd : shuf4_even);
            we_get(e, vtmp0); we_get(e, vtmp1); we_simd_op(e, 13);
            for (int li = 0; li < 16; ++li) we_byte(e, m1[li]);
            we_set(e, vreg[next[1]]);
            ++j;
          }
        }
        break;
      }
      case VP_STORE: {
        unsigned sh = scale[base] == 8 ? 3u : scale[base] == 4 ? 2u : scale[base] == 2 ? 1u : 0u;
        we_get(e, base32[base]);
        we_get(e, idx32);
        if (sh) { we_i32_const(e, (int32_t)sh); we_byte(e, 0x74); }
        we_byte(e, 0x6a);
        we_get(e, vreg[x]);
        we_simd_op(e, 11); we_u(e, 0); we_u(e, 0); /* v128.store */
        break;
      }
      case VP_STORE2: {
        unsigned sh = scale[base] == 8 ? 3u : scale[base] == 4 ? 2u : scale[base] == 2 ? 1u : 0u;
        static const unsigned char ilv4_lo[16] = {0,1,2,3, 16,17,18,19, 4,5,6,7, 20,21,22,23};
        static const unsigned char ilv4_hi[16] = {8,9,10,11, 24,25,26,27, 12,13,14,15, 28,29,30,31};
        static const unsigned char ilv8_lo[16] = {0,1,2,3,4,5,6,7, 16,17,18,19,20,21,22,23};
        static const unsigned char ilv8_hi[16] = {8,9,10,11,12,13,14,15, 24,25,26,27,28,29,30,31};
        const unsigned char *ml = wide ? ilv8_lo : ilv4_lo;
        const unsigned char *mh = wide ? ilv8_hi : ilv4_hi;
        we_get(e, base32[base]);
        we_get(e, idx32);
        if (sh) { we_i32_const(e, (int32_t)sh); we_byte(e, 0x74); }
        we_byte(e, 0x6a);
        we_tee(e, ptr_tmp);
        we_get(e, vreg[x]); we_get(e, vreg[y]); we_simd_op(e, 13);
        for (int li = 0; li < 16; ++li) we_byte(e, ml[li]);
        we_simd_op(e, 11); we_u(e, 0); we_u(e, 0);
        we_get(e, ptr_tmp);
        we_get(e, vreg[x]); we_get(e, vreg[y]); we_simd_op(e, 13);
        for (int li = 0; li < 16; ++li) we_byte(e, mh[li]);
        we_simd_op(e, 11); we_u(e, 0); we_u(e, 16);
        break;
      }
      case VP_INDEX:
        we_get(e, idx32);
        we_simd_op(e, 17); /* i32x4.splat */
        we_get(e, vreg[x]);
        we_simd_op(e, 174); /* i32x4.add */
        we_simd_op(e, 250); /* f32x4.convert_i32x4_s */
        we_set(e, vreg[d]);
        break;
      case VP_ADD: case VP_SUB: case VP_MUL: case VP_DIV: {
        we_get(e, vreg[x]);
        we_get(e, vreg[y]);
        unsigned sub = 0;
        if (integer) {
          if (wide) sub = op == VP_ADD ? 206u : op == VP_SUB ? 209u : 213u;
          else sub = op == VP_ADD ? 174u : op == VP_SUB ? 177u : 181u;
        } else if (wide) {
          sub = op == VP_ADD ? 240u : op == VP_SUB ? 241u : op == VP_MUL ? 242u : 243u;
        } else {
          sub = op == VP_ADD ? 228u : op == VP_SUB ? 229u : op == VP_MUL ? 230u : 231u;
        }
        we_simd_op(e, sub);
        we_set(e, vreg[d]);
        break;
      }
      case VP_AND: case VP_OR: case VP_XOR:
        we_get(e, vreg[x]);
        we_get(e, vreg[y]);
        we_simd_op(e, op == VP_AND ? 78u : op == VP_OR ? 80u : 81u);
        we_set(e, vreg[d]);
        break;
      case VP_SHL: case VP_SHR: case VP_SAR: {
        we_get(e, vreg[x]);
        we_i32_const(e, (int32_t)o[5]);
        unsigned sub = wide ? (op == VP_SHL ? 203u : op == VP_SAR ? 204u : 205u)
                            : (op == VP_SHL ? 171u : op == VP_SAR ? 172u : 173u);
        we_simd_op(e, sub);
        we_set(e, vreg[d]);
        break;
      }
      case VP_CMP: {
        we_get(e, vreg[x]);
        we_get(e, vreg[y]);
        unsigned sub = 0;
        if (integer) sub = base ? 59u : 55u; /* i32x4.gt_s / i32x4.eq */
        else if (wide) sub = base == 0 ? 71u : base == 1 ? 73u : base == 2 ? 75u : 72u;
        else sub = base == 0 ? 65u : base == 1 ? 67u : base == 2 ? 69u : 66u;
        we_simd_op(e, sub);
        we_set(e, vreg[d]);
        break;
      }
      case VP_SELECT:
        we_get(e, vreg[x]);
        we_get(e, vreg[y]);
        we_get(e, vreg[o[5]]);
        we_simd_op(e, 82); /* v128.bitselect(x, y, mask) */
        we_set(e, vreg[d]);
        break;
      case VP_SUM:
        if (integer) {
          uint32_t rkind = (o[5] >> 2) & 3u;
          unsigned sub = rkind == 1u ? 81u : rkind == 2u ? 80u : rkind == 3u ? 78u :
                         wide ? ((o[5] & 1u) ? 209u : 206u) : ((o[5] & 1u) ? 177u : 174u);
          we_get(e, vreg[d]);
          we_get(e, vreg[x]);
          we_simd_op(e, sub);
          we_set(e, vreg[d]);
        } else {
          /* Exact scalar-order lane accumulation for bit-exact IEEE-754 parity. */
          we_get(e, sum_loc[base]);
          for (unsigned lane = 0; lane < lanes; ++lane) {
            we_get(e, vreg[x]);
            we_simd_op(e, wide ? 33u : 31u); we_byte(e, lane); /* f64x2/f32x4.extract_lane */
            we_byte(e, wide ? (o[5] ? 0xa1u : 0xa0u) : (o[5] ? 0x93u : 0x92u)); /* fadd / fsub */
          }
          we_set(e, sum_loc[base]);
        }
        break;
      default:
        break;
      }
    }
    /* idx32 += lanes * step; br_if $vec (idx32 <u idx_end32) */
    we_get(e, idx32);
    we_i32_const(e, (int32_t)(lanes * step));
    we_byte(e, 0x6a);
    we_tee(e, idx32);
    we_get(e, idx_end32);
    we_byte(e, 0x49); /* i32.lt_u */
    we_byte(e, 0x0d); we_u(e, 0); /* br_if $vec */
    we_byte(e, 0x0b); /* end loop $vec */

    /* Write back updated idx, i, and sums to frame. */
    we_get(e, fbase);
    we_get(e, idx32);
    we_byte(e, 0xad); /* i64.extend_i32_u */
    we_byte(e, 0x37); we_u(e, 0); we_u(e, 16);

    we_get(e, fbase);
    we_get(e, i_start);
    we_get(e, vec_iters);
    if (counter_step > 1) { we_i64_const(e, (int64_t)counter_step); we_byte(e, 0x7e); }
    we_byte(e, 0x7c); /* add */
    we_byte(e, 0x37); we_u(e, 0); we_u(e, 0);

    for (uint32_t j = 0; j < ops; ++j) {
      const uint32_t *o = program + VP_WORDS * j;
      if (o[0] != VP_SUM) continue;
      we_get(e, fbase);
      if (integer) {
        uint32_t rkind = (o[5] >> 2) & 3u;
        if (wide) {
          uint8_t i64op = rkind == 1u ? 0x85u : rkind == 2u ? 0x84u : rkind == 3u ? 0x83u : 0x7cu;
          we_get(e, vreg[o[1]]); we_simd_op(e, 29); we_byte(e, 0); /* i64x2.extract_lane 0 */
          we_get(e, vreg[o[1]]); we_simd_op(e, 29); we_byte(e, 1); /* i64x2.extract_lane 1 */
          we_byte(e, i64op);
          we_byte(e, 0x37); we_u(e, 0); we_u(e, sums_at + 8u * o[4]);
        } else {
          uint8_t i32op = rkind == 1u ? 0x73u : rkind == 2u ? 0x72u : rkind == 3u ? 0x71u : 0x6au;
          for (unsigned lane = 0; lane < 4; ++lane) {
            we_get(e, vreg[o[1]]);
            we_simd_op(e, 27); we_byte(e, lane); /* i32x4.extract_lane */
            if (lane) we_byte(e, i32op);
          }
          we_byte(e, (o[5] & 2) ? 0xad : 0xac); /* i64.extend_i32_u / _s */
          we_byte(e, 0x37); we_u(e, 0); we_u(e, sums_at + 8u * o[4]);
        }
      } else {
        we_get(e, sum_loc[o[4]]);
        we_byte(e, wide ? 0x39 : 0x38); we_u(e, 0); we_u(e, sums_at + bytes * o[4]);
      }
    }

    we_byte(e, 0x0b); /* end block $done */
    return;
  }
  case SO_CALL: {
    int64_t a2 = ssa_aux2(s, v);
    uint32_t count = ssa_val_count(s, v);
    const uint32_t *args = count ? &s->lists[ssa_val_list(s, v)] : NULL;
    /* Find all following SO_RESULTs belonging to this SO_CALL (1 for scalar, 2..4 for multi-value). */
    int32_t res_ids[4] = {-1, -1, -1, -1};
    unsigned res_found = 0;
    for (int32_t nxt = s->val_links[id].next; nxt >= 0; nxt = s->val_links[nxt].next) {
      const SsaValue *nv = &s->values[nxt];
      if (nv->dead) continue;
      if (nv->op == SO_CALL) break;
      if (nv->op == SO_RESULT && nv->a == (int32_t)id) {
        int64_t ridx = ssa_aux(s, nv);
        if (ridx >= 0 && ridx < 4 && res_ids[ridx] < 0) res_ids[ridx] = nxt;
        else if (res_found < 4 && res_ids[res_found] < 0) res_ids[res_found] = nxt;
        ++res_found;
      }
    }
    int32_t res_id = res_ids[0];

    if (a2 == 1) {
      /* Runtime float remainder: aux 7 = fmod (f64), aux 8 = fmodf (f32). */
      bool f64 = ssa_aux(s, v) == 7;
      we_emit_fmod(e, (int32_t)args[0], (int32_t)args[3], f64);
      if (res_id >= 0) we_set(e, e->local_of[res_id]);
      else we_byte(e, 0x1a); /* drop */
      return;
    }
    bool indirect = (a2 == 2);
    int32_t callee_val = -1;
    uint32_t fn_type_idx = 0;
    for (uint32_t k = 0; k < count; ++k) {
      int32_t arg_id = (int32_t)args[3 * k];
      uint32_t slot = args[3 * k + 1];
      uint32_t meta = args[3 * k + 2];
      if (slot == SSA_TARGET) {
        callee_val = arg_id;
        fn_type_idx = meta;
        continue;
      }
      we_push_for_type(e, arg_id, (DynType)meta);
    }
    if (indirect) {
      we_push_i32(e, callee_val);
      const DynIrFnType *ft = &s->ir->fn_types[fn_type_idx];
      const DynType *pts = ft->param_count ? &s->ir->fn_type_params[ft->param_start] : NULL;
      unsigned sig = e->intern_sig(e->sig_user, ft->return_type, pts, ft->param_count);
      we_byte(e, 0x11); /* call_indirect */
      we_reloc(e, 6, sig, 0);
      we_byte(e, 0); /* table 0 */
    } else {
      uint32_t sym = (uint32_t)ssa_aux(s, v);
      if (!sym) { e->failed = true; return; }
      we_byte(e, 0x10); /* call */
      we_reloc(e, 0, sym - 1u, 0);
    }
    /* How many Wasm values does the callee leave on the operand stack? */
    unsigned wasm_ret_count = 0;
    if (indirect) {
      DynType rt = s->ir->fn_types[fn_type_idx].return_type;
      wasm_ret_count = (rt != DYN_TYPE_VOID && !ssa_wasm_sret(s->ir, rt)) ? 1u : 0u;
    } else {
      uint32_t sym = (uint32_t)ssa_aux(s, v);
      bool found_fn = false;
      for (size_t fi = 0; fi < s->ir->function_count; ++fi) {
        if (e->sess->fn_syms[fi] && e->sess->fn_syms[fi] == sym) {
          found_fn = true;
          if (s->ctx->wasm_fn_mv && s->ctx->wasm_fn_mv[fi]) {
            wasm_ret_count = s->ctx->wasm_fn_mv[fi];
          } else {
            const DynIrFunction *cf = &s->ir->functions[fi];
            DynType rt = cf->is_main ? DYN_TYPE_I32 : cf->return_type;
            wasm_ret_count = (rt != DYN_TYPE_VOID && !ssa_wasm_sret(s->ir, rt)) ? 1u : 0u;
          }
          break;
        }
      }
      if (!found_fn && res_found > 0) wasm_ret_count = 1u;
    }
    if (wasm_ret_count == 1u) {
      int32_t rid = res_id;
      if (rid < 0) {
        for (unsigned k = 0; k < 4; ++k) if (res_ids[k] >= 0) { rid = res_ids[k]; break; }
      }
      if (rid >= 0 && !s->values[rid].dead && e->local_of[rid] != UINT32_MAX)
        we_set(e, e->local_of[rid]);
      else
        we_byte(e, 0x1a); /* drop unused return value */
    } else if (wasm_ret_count > 1u) {
      /* Multi-value return: pop leaves in reverse order (top of stack is leaf[lc-1]). */
      for (unsigned k = wasm_ret_count; k-- > 0;) {
        int32_t rid = res_ids[k];
        if (rid >= 0 && !s->values[rid].dead && e->local_of[rid] != UINT32_MAX)
          we_set(e, e->local_of[rid]);
        else
          we_byte(e, 0x1a); /* drop unused leaf */
      }
    }
    return;
  }
  case SO_PANIC:
  case SO_TRAP:
    we_byte(e, 0x00); /* unreachable */
    return;
  default:
    we_emit_compute(e, id);
    if ((v->op == SO_ADDO || v->op == SO_SUBO) && e->local_of[id] != UINT32_MAX)
      return; /* already stored directly into local_of[id] */
    if (e->kind[id] != WV_NONE) {
      if (e->local_of[id] != UINT32_MAX) we_set(e, e->local_of[id]);
      else we_byte(e, 0x1a);
    }
    return;
  }
}

/* Emit parallel phi copies for edge `from_blk -> to_blk` (only called on SB_PLAIN). */
static void we_emit_phi_copies(WasmEmit *e, uint32_t from_blk, uint32_t to_blk) {
  Ssa *s = e->s;
  const SsaBlock *tb = &s->blocks[to_blk];
  uint32_t pred_idx = UINT32_MAX;
  for (uint32_t p = 0; p < tb->preds.count; ++p) {
    if (tb->preds.items[p] == from_blk) { pred_idx = p; break; }
  }
  if (pred_idx == UINT32_MAX) return;

  typedef struct { uint32_t dst_loc; int32_t src_id; WasmValKind dst_kind; } PhiCopy;
  PhiCopy stack_copies[64];
  uint32_t count = 0;
  SSA_FOR_VAL(s, tb, vid) {
    const SsaValue *v = &s->values[vid];
    if (v->op != SO_PHI) break;
    if (v->dead || e->local_of[vid] == UINT32_MAX) continue;
    ++count;
  }
  if (!count) return;
  PhiCopy *copies = count <= 64 ? stack_copies : malloc(count * sizeof(PhiCopy));
  if (!copies) { e->failed = true; return; }
  uint32_t n = 0;
  SSA_FOR_VAL(s, tb, vid) {
    const SsaValue *v = &s->values[vid];
    if (v->op != SO_PHI) break;
    if (v->dead || e->local_of[vid] == UINT32_MAX) continue;
    int32_t src = (int32_t)s->lists[ssa_val_list(s, v) + pred_idx];
    uint32_t dst = e->local_of[vid];
    /* Skip self-copies when src already lives in dst with identical Wasm type. */
    if (src >= 0 && !e->inlined[src] && e->local_of[src] == dst &&
        wv_valtype(e->kind[src]) == wv_valtype(e->kind[vid]))
      continue;
    copies[n++] = (PhiCopy){dst, src, e->kind[vid]};
  }
  if (!n) { if (copies != stack_copies) free(copies); return; }

  /* Wasm stack makes parallel phi copies trivial and cycle-free!
     Push all sources onto the Wasm operand stack, then pop into destinations in
     reverse order. Zero scratch locals, handles arbitrary cycles (a, b = b, a)! */
  for (uint32_t i = 0; i < n; ++i)
    we_push_as_kind(e, copies[i].src_id, copies[i].dst_kind);
  for (uint32_t i = n; i-- > 0;)
    we_set(e, copies[i].dst_loc);

  if (copies != stack_copies) free(copies);
}

static void we_emit_cond_i32(WasmEmit *e, int32_t cond_id, bool negate) {
  Ssa *s = e->s;
  const SsaValue *v = &s->values[cond_id];
  if (e->inlined[cond_id] && v->op == SO_CMP) {
    Cond c = negate ? ssa_negate((Cond)v->cond) : (Cond)v->cond;
    we_emit_cmp_ex(e, v->a, v->b, c, v->w32, true);
    return;
  }
  if (e->inlined[cond_id] && v->op == SO_FCMP) {
    int64_t fop = ssa_aux(s, v);
    if (negate && (fop == 0 || fop == 1)) {
      we_emit_fcmp(e, v->a, v->b, fop ^ 1); /* EQ <-> NE is IEEE-754 exact even with NaN */
      return;
    }
    if (!negate) {
      we_emit_fcmp(e, v->a, v->b, fop);
      return;
    }
  }
  if (e->kind[cond_id] == WV_I64) {
    we_push_i64(e, cond_id);
    if (negate) we_byte(e, 0x50); /* i64.eqz */
    else { we_i64_const(e, 0); we_byte(e, 0x52); } /* i64.ne */
    return;
  }
  we_push_i32(e, cond_id);
  if (negate) we_byte(e, 0x45); /* i32.eqz */
}

static void we_emit_branch(WasmEmit *e, uint32_t from_pos, uint32_t target_blk, bool cond) {
  uint32_t tp = e->pos[target_blk];
  bool is_back = tp <= from_pos;
  uint32_t depth = we_find_label(e, target_blk, is_back);
  we_byte(e, cond ? 0x0d : 0x0c); /* br_if / br */
  we_u(e, depth);
}

static void we_emit_terminator(WasmEmit *e, uint32_t bi) {
  Ssa *s = e->s;
  uint32_t b = e->layout[bi];
  const SsaBlock *blk = &s->blocks[b];
  switch (blk->kind) {
  case SB_PLAIN: {
    uint32_t succ = blk->succ[0];
    we_emit_phi_copies(e, b, succ);
    if (e->pos[succ] != bi + 1)
      we_emit_branch(e, bi, succ, false);
    return;
  }
  case SB_IF: {
    uint32_t t = blk->succ[0], f = blk->succ[1];
    uint32_t pt = e->pos[t], pf = e->pos[f];
    if (pt == bi + 1) {
      if (pf != bi + 1) {
        we_emit_cond_i32(e, blk->control, true);
        we_emit_branch(e, bi, f, true);
      }
    } else if (pf == bi + 1) {
      we_emit_cond_i32(e, blk->control, false);
      we_emit_branch(e, bi, t, true);
    } else {
      we_emit_cond_i32(e, blk->control, false);
      we_emit_branch(e, bi, t, true);
      we_emit_branch(e, bi, f, false);
    }
    return;
  }
  case SB_SWITCH: {
    uint32_t tbl = blk->table;
    uint32_t entries = s->lists[tbl + 1];
    uint32_t def_blk = s->lists[tbl + 2];
    int64_t minimum = blk->control2 >= 0 ? ssa_aux(s, &s->values[blk->control2])
                                         : (int64_t)(int32_t)s->lists[tbl];
    int32_t subj = blk->control;
    if (e->kind[subj] == WV_I32_U && minimum == 0) {
      we_push_i32(e, subj);
    } else {
      uint32_t tmp = we_scratch(e, 0x7e, 0);
      we_push_i64(e, subj);
      if (minimum != 0) { we_i64_const(e, minimum); we_byte(e, 0x7d); } /* sub */
      we_tee(e, tmp);
      we_i64_const(e, (int64_t)entries);
      we_byte(e, 0x5a); /* i64.ge_u */
      we_emit_branch(e, bi, def_blk, true);
      we_get(e, tmp);
      we_byte(e, 0xa7); /* i32.wrap_i64 */
    }
    we_byte(e, 0x0e); /* br_table */
    we_u(e, entries);
    for (uint32_t k = 0; k < entries; ++k) {
      uint32_t tk = s->lists[tbl + 3 + k];
      we_u(e, we_find_label(e, tk, e->pos[tk] <= bi));
    }
    we_u(e, we_find_label(e, def_blk, e->pos[def_blk] <= bi));
    return;
  }
  case SB_RETURN: {
    const DynIrFunction *f = s->f;
    size_t fn_idx = (size_t)(f - s->ir->functions);
    bool fn_is_mv = s->ctx->wasm_fn_mv && fn_idx < s->ir->function_count && s->ctx->wasm_fn_mv[fn_idx];
    if (fn_is_mv) {
      WasmMvLeaf leaves[4];
      unsigned lc = 0;
      wasm_mv_leaves(s->ir, f->return_type, leaves, &lc);
      int32_t ctrls[4] = {blk->control, blk->control2, blk->control3, blk->control4};
      for (unsigned k = 0; k < lc; ++k) {
        if (ctrls[k] >= 0) we_push_for_type(e, ctrls[k], leaves[k].type);
        else if (leaves[k].vt == 0x7e) we_i64_const(e, 0);
        else if (leaves[k].vt == 0x7d) we_f32_bits(e, 0);
        else if (leaves[k].vt == 0x7c) we_f64_bits(e, 0);
        else we_i32_const(e, 0);
      }
    } else {
      DynType ret = f->is_main ? DYN_TYPE_I32 : f->return_type;
      bool has_val = (ret != DYN_TYPE_VOID && !ssa_wasm_sret(s->ir, ret));
      if (has_val) {
        DynType flat = f->is_main ? DYN_TYPE_I32 : ssa_wasm_flat(s->ir, ret);
        if (blk->control >= 0) we_push_for_type(e, blk->control, flat);
        else we_i32_const(e, 0);
      }
    }
    we_emit_epilogue(e);
    /* Omit trailing `return` opcode if this is the very last block and no scopes remain. */
    if (bi + 1 < e->n || e->stack_depth > 0)
      we_byte(e, 0x0f); /* return */
    return;
  }
  case SB_EXIT:
    /* Terminal SO_TRAP / SO_PANIC already emitted `unreachable`. */
    return;
  }
}

/* ---- Entry Point ---- */

bool wasm_ssa_emit_function(WasmSsaSession *sess, size_t fn_idx,
                            WasmSsaSigFn intern_sig, void *sig_user,
                            WasmSsaBody *out) {
  *out = (WasmSsaBody){0};
  const DynIrProgram *ir = sess->ir;
  const DynIrFunction *f = &ir->functions[fn_idx];
  Ssa s = {.ctx = &sess->ctx, .ir = ir, .f = f, .current = UINT32_MAX, .pool = &sess->pool};
  s.values = sess->pool.values; s.val_links = sess->pool.val_links; s.value_capacity = sess->pool.value_cap;
  sess->pool.values = NULL; sess->pool.val_links = NULL; sess->pool.value_cap = 0;
  s.extra = sess->pool.extra; s.extra_capacity = sess->pool.extra_cap;
  sess->pool.extra = NULL; sess->pool.extra_cap = 0;
  s.blocks = sess->pool.blocks; s.block_capacity = sess->pool.block_cap;
  sess->pool.blocks = NULL; sess->pool.block_cap = 0;
  s.lists = sess->pool.lists; s.list_capacity = sess->pool.list_cap;
  sess->pool.lists = NULL; sess->pool.list_cap = 0;

  uint32_t *order = NULL, n = 0;
  bool ok = ssa_prepare_wasm(&s, sess->source, &order, &n);
  if (ok) ok = wasm_ops_supported(&s, order, n);
  if (ok) ok = wasm_split_phi_edges(&s, &order, &n);

  uint32_t *layout = NULL, *pos = NULL, *loop_end = NULL;
  bool *is_header = NULL;
  if (ok) ok = wasm_build_layout(&s, order, n, &layout, &pos, &is_header, &loop_end);

  WasmEmit e = {0};
  if (ok) {
    bool fn_is_mv = sess->ctx.wasm_fn_mv && fn_idx < ir->function_count && sess->ctx.wasm_fn_mv[fn_idx];
    bool sr = !f->is_main && !fn_is_mv && ssa_wasm_sret(ir, f->return_type);
    e.sess = sess;
    e.s = &s;
    e.out = out;
    e.intern_sig = intern_sig;
    e.sig_user = sig_user;
    e.param_count = f->param_count + (unsigned)sr + (f->variadic ? 2u : 0u);
    e.base_local = UINT32_MAX;
    e.last_set_off = SIZE_MAX;
    e.last_set_end = SIZE_MAX;
    e.last_set_loc = UINT32_MAX;
    e.layout = layout;
    e.pos = pos;
    e.n = n;
    for (int i = 0; i < 4; ++i) e.tmp_i32[i] = UINT32_MAX;
    for (int i = 0; i < 6; ++i) { e.tmp_i64[i] = UINT32_MAX; e.tmp_f32[i] = UINT32_MAX; e.tmp_f64[i] = UINT32_MAX; }
    for (int i = 0; i < 2; ++i) e.tmp_v128[i] = UINT32_MAX;

    e.kind = malloc((s.value_count + 1u) * sizeof(WasmValKind));
    e.inlined = malloc((s.value_count + 1u) * sizeof(bool));
    e.local_of = malloc((s.value_count + 1u) * sizeof(uint32_t));
    if (!e.kind || !e.inlined || !e.local_of) ok = false;
  }
  if (ok) ok = wasm_place_scopes(&e, is_header, loop_end);
  if (ok) {
    wasm_classify_values(&e);
    ok = wasm_plan_locals(&e, is_header, loop_end);
  }
  if (ok) {
    we_emit_prologue(&e);
    bool emitted_trailing_val = false;
    for (uint32_t bi = 0; bi < n && !e.failed; ++bi) {
      we_close_scopes_at(&e, bi);
      we_open_scopes_at(&e, bi);
      uint32_t b = layout[bi];
      const SsaBlock *blk = &s.blocks[b];
      SSA_FOR_VAL(&s, blk, vid) {
        if (e.failed) break;
        we_emit_stmt(&e, (uint32_t)vid);
      }
      if (!e.failed) {
        if (bi + 1 == n && blk->kind == SB_RETURN && e.stack_depth == 0)
          emitted_trailing_val = true;
        we_emit_terminator(&e, bi);
      }
    }
    if (!e.failed) we_close_scopes_at(&e, n);
    if (!e.failed && e.stack_depth != 0) e.failed = true;
    /* If control could fall off the outer function body (e.g., closed a block/loop
       or ended in a branch), append `unreachable` when the Wasm signature expects
       a return value so the Wasm validator is always satisfied. */
    if (!e.failed) {
      DynType ret = f->is_main ? DYN_TYPE_I32 : f->return_type;
      bool fn_is_mv = sess->ctx.wasm_fn_mv && fn_idx < ir->function_count && sess->ctx.wasm_fn_mv[fn_idx];
      bool has_val = fn_is_mv || (ret != DYN_TYPE_VOID && !ssa_wasm_sret(ir, ret));
      if (has_val && !emitted_trailing_val)
        we_byte(&e, 0x00); /* unreachable */
    }
    ok = !e.failed;
  }

  free(e.scopes);
  free(e.stack);
  free(e.kind);
  free(e.inlined);
  free(e.local_of);
  free(e.use_count);
  free(layout);
  free(pos);
  free(is_header);
  free(loop_end);
  ssa_free(&s);
  if (!ok) wasm_ssa_body_free(out);
  return ok;
}
