#include "ssa_internal.h"

/* Per-function native machine-code cache (`FnCache`).
   Stores serialized `SsaEmitted` entries for one `(project, target/opt config)`
   in a single mmap'd binary file under `<dyn_cache_dir>/fn/`.
   On an incremental edit, unchanged live functions hit in O(1) and skip
   SSA build, optimization, register allocation, and machine emission entirely;
   only changed functions are dispatched to worker threads. */

#ifdef _WIN32
void fn_cache_free(FnCache *fc) { (void)fc; }
bool fn_cache_record_emitted(FnCache *fc, size_t place, const SsaEmitted *m) {
  (void)fc; (void)place; (void)m;
  return false;
}
void fn_cache_flush(FnCache *fc) { (void)fc; }
FnCache *fn_cache_open(BackendContext *ctx, const DynSource *source, const DynIrProgram *ir,
                                     const size_t *functions, size_t count,
                                     SsaEmitted **emitted, atomic_bool *ready) {
  (void)ctx; (void)source; (void)ir; (void)functions; (void)count; (void)emitted; (void)ready;
  return NULL;
}
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "dyn_cache_dir.h"

#define FN_CACHE_MAGIC UINT64_C(0x44594e464e433042) /* "DYNFNC0B" */
#define FN_CACHE_DUPLICATE UINT32_MAX

typedef struct {
  uint64_t h1, h2;
} FnHash;

static inline FnHash fn_hash_init(uint64_t seed) {
  return (FnHash){UINT64_C(1469598103934665603) ^ seed,
                  UINT64_C(0x9e3779b97f4a7c15) ^ (seed * UINT64_C(0xbf58476d1ce4e5b9))};
}

static inline void fn_hash_u64(FnHash *h, uint64_t v) {
  uint64_t a = (h->h1 ^ v) * UINT64_C(0x9e3779b97f4a7c15);
  uint64_t b = (h->h2 ^ (v + UINT64_C(0x517cc1b727220a95))) * UINT64_C(0xbf58476d1ce4e5b9);
  h->h1 = a ^ (a >> 31);
  h->h2 = b ^ (b >> 27);
}

static inline void fn_hash_bytes(FnHash *h, const void *data, size_t n) {
  const unsigned char *p = data;
  while (n >= 8) {
    uint64_t w;
    memcpy(&w, p, 8);
    fn_hash_u64(h, w);
    p += 8;
    n -= 8;
  }
  if (n) {
    uint64_t tail = 0;
    memcpy(&tail, p, n);
    fn_hash_u64(h, tail ^ ((uint64_t)n << 56));
  }
}

static inline void fn_hash_str(FnHash *h, const char *s) {
  if (!s) { fn_hash_u64(h, UINT64_C(0xdead0001)); return; }
  size_t n = strlen(s);
  fn_hash_u64(h, n);
  fn_hash_bytes(h, s, n);
}

enum {
  FN_SYM_NONE = 0,
  FN_SYM_RODATA = 1,
  FN_SYM_LITERALS = 2,
  FN_SYM_INIT = 3,
  FN_SYM_INIT_FLAG = 4,
  FN_SYM_DLL_ENTRY = 5,
  FN_SYM_FUNC = 6,
  FN_SYM_FUNC_SUFFIXED = 7,
  FN_SYM_GLOBAL = 8,
  FN_SYM_ANCHOR = 9,
  FN_SYM_SHARD_LIT = 10,
  FN_SYM_SHARD_RT = 11
};

typedef struct {
  uint8_t kind;
  const char *name;
} FnSymDesc;

typedef struct {
  uint64_t hash;
  uint8_t kind;
  const char *name;
  uint32_t sym; /* FN_CACHE_DUPLICATE if ambiguous */
} FnSymMapEntry;

typedef struct {
  uint64_t h1, h2;
  uint64_t payload_offset;
  uint32_t payload_size;
  uint32_t reserved;
} FnCacheDiskIndex;

typedef struct {
  uint64_t magic;
  uint64_t config_key;
  uint32_t entry_count;
  uint32_t reserved;
} FnCacheDiskHeader;

typedef struct {
  uint64_t r_offset;
  int64_t r_addend;
  uint32_t r_type;
  uint32_t sym_val;
  uint8_t tag;
  uint8_t pad[7];
} FnCacheDiskReloc;

typedef struct {
  uint64_t pc;
  uint32_t path_idx;
  uint32_t line;
  uint32_t column;
  uint8_t prologue_end;
  uint8_t pad[3];
} FnCacheDiskDwarfRow;

typedef struct {
  int32_t result;
  uint32_t flags; /* bit 0: aligned_entry, bit 1: dwarf */
  uint32_t text_length;
  uint32_t hot_length;
  uint32_t cold_patch_count;
  uint32_t relocation_count;
  uint32_t piece_count;
  uint32_t piece_bytes_length;
  uint32_t anchor_count;
  uint32_t unwind_frame_count;
  uint32_t arm_epilogue_count;
  uint32_t trace_row_count;
  uint32_t sym_name_count;
  uint32_t sym_names_bytes;
  /* DWARF payload (nonzero only when flags & 2). */
  uint32_t prologue_pc;
  uint32_t dwarf_row_count;
  uint32_t epilogue_count;
  uint32_t local_count;
  uint32_t dwarf_path_count;
  uint32_t dwarf_paths_bytes;
} FnCacheDiskPayload;

typedef struct {
  uint64_t h1, h2;
  uint32_t payload_size;
  bool from_mmap;
  uint64_t mmap_offset;
  unsigned char *owned_payload;
} FnCacheRecord;

typedef struct FnCache {
  bool active;
  char path[4096];
  uint64_t config_key;
  /* Mapped previous cache file (read-only). */
  unsigned char *mapped;
  size_t mapped_size;
  const FnCacheDiskIndex *disk_index;
  uint32_t disk_count;
  /* Open-addressed index into disk_index[]. */
  uint32_t *disk_hash;
  size_t disk_hash_cap;
  /* Symbol reverse and forward maps for current object. */
  FnSymDesc *sym_desc;
  size_t sym_desc_count;
  FnSymMapEntry *sym_map;
  size_t sym_map_cap;
  /* Per-pipeline-place records for write-back. */
  FnCacheRecord *records;
  size_t record_count;
  size_t hits, misses;
  bool failed;
} FnCache;

static uint64_t fn_sym_name_hash(uint8_t kind, const char *name) {
  uint64_t h = UINT64_C(1469598103934665603) ^ ((uint64_t)kind * UINT64_C(0x9e3779b97f4a7c15));
  for (const unsigned char *p = (const unsigned char *)name; *p; ++p)
    h = (h ^ *p) * UINT64_C(1099511628211);
  return h ? h : 1;
}

static void fn_sym_map_put(FnCache *fc, uint8_t kind, const char *name, uint32_t sym) {
  if (!name || !*name) return;
  uint64_t h = fn_sym_name_hash(kind, name);
  size_t mask = fc->sym_map_cap - 1;
  size_t slot = (size_t)h & mask;
  for (;;) {
    FnSymMapEntry *e = &fc->sym_map[slot];
    if (!e->hash) {
      e->hash = h; e->kind = kind; e->name = name; e->sym = sym;
      return;
    }
    if (e->hash == h && e->kind == kind && !strcmp(e->name, name)) {
      if (e->sym != sym) e->sym = FN_CACHE_DUPLICATE;
      return;
    }
    slot = (slot + 1) & mask;
  }
}

static uint32_t fn_sym_map_get(const FnCache *fc, uint8_t kind, const char *name) {
  if (!name || !*name || !fc->sym_map_cap) return 0;
  uint64_t h = fn_sym_name_hash(kind, name);
  size_t mask = fc->sym_map_cap - 1;
  size_t slot = (size_t)h & mask;
  for (;;) {
    const FnSymMapEntry *e = &fc->sym_map[slot];
    if (!e->hash) return 0;
    if (e->hash == h && e->kind == kind && !strcmp(e->name, name)) return e->sym;
    slot = (slot + 1) & mask;
  }
}

/* Type hashing with cycle protection. Precomputed before parallel hashing so
   workers only perform read-only table lookups. */
typedef struct {
  const DynIrProgram *ir;
  uint64_t *struct_h; uint8_t *struct_state;
  uint64_t *enum_h;   uint8_t *enum_state;
  uint64_t *array_h;  uint8_t *array_state;
  uint64_t *slice_h;  uint8_t *slice_state;
  uint64_t *ptr_h;    uint8_t *ptr_state;
  uint64_t *fnt_h;    uint8_t *fnt_state;
} FnTypeHasher;

static uint64_t fn_hash_type(FnTypeHasher *th, DynType t, unsigned depth) {
  const DynIrProgram *ir = th->ir;
  if (depth > 8) return UINT64_C(0x5a5a5a5a) ^ (uint64_t)(t & 0xffu);
  if (dyn_type_is_struct(t)) {
    size_t idx = t - DYN_TYPE_STRUCT_BASE;
    if (idx >= ir->struct_count) return (uint64_t)t;
    if (th->struct_state[idx] == 2) return th->struct_h[idx];
    if (th->struct_state[idx] == 1) {
      const DynIrStruct *st = &ir->structs[idx];
      FnHash h = fn_hash_init(0x101);
      fn_hash_u64(&h, st->size); fn_hash_u64(&h, st->alignment);
      fn_hash_u64(&h, st->field_count);
      fn_hash_str(&h, st->name);
      return h.h1;
    }
    th->struct_state[idx] = 1;
    const DynIrStruct *st = &ir->structs[idx];
    FnHash h = fn_hash_init(0x201);
    fn_hash_u64(&h, st->size); fn_hash_u64(&h, st->alignment);
    fn_hash_u64(&h, (uint64_t)st->packed | ((uint64_t)st->is_union << 1));
    fn_hash_u64(&h, st->nonnull_fields);
    fn_hash_u64(&h, st->field_count);
    for (uint32_t i = 0; i < st->field_count && st->field_start + i < ir->field_count; ++i) {
      const DynIrField *fld = &ir->fields[st->field_start + i];
      fn_hash_u64(&h, fld->offset);
      fn_hash_u64(&h, fn_hash_type(th, fld->type, depth + 1));
    }
    th->struct_h[idx] = h.h1 ^ h.h2;
    th->struct_state[idx] = 2;
    return th->struct_h[idx];
  }
  if (dyn_type_is_enum(t)) {
    size_t idx = t - DYN_TYPE_ENUM_BASE;
    if (idx >= ir->enum_count) return (uint64_t)t;
    if (th->enum_state[idx] == 2) return th->enum_h[idx];
    if (th->enum_state[idx] == 1) {
      const DynIrEnum *en = &ir->enums[idx];
      FnHash h = fn_hash_init(0x102);
      fn_hash_u64(&h, en->size); fn_hash_u64(&h, en->variant_count); fn_hash_str(&h, en->name);
      return h.h1;
    }
    th->enum_state[idx] = 1;
    const DynIrEnum *en = &ir->enums[idx];
    FnHash h = fn_hash_init(0x202);
    fn_hash_u64(&h, en->size); fn_hash_u64(&h, en->alignment);
    fn_hash_u64(&h, en->payload_size); fn_hash_u64(&h, en->payload_alignment);
    fn_hash_u64(&h, (uint64_t)en->tag_type);
    fn_hash_u64(&h, (uint64_t)en->has_payload | ((uint64_t)en->fallible << 1));
    fn_hash_u64(&h, en->variant_count);
    for (uint32_t i = 0; i < en->variant_count && en->variant_start + i < ir->variant_count; ++i) {
      const DynIrVariant *v = &ir->variants[en->variant_start + i];
      fn_hash_u64(&h, v->tag);
      fn_hash_u64(&h, fn_hash_type(th, v->payload_type, depth + 1));
    }
    th->enum_h[idx] = h.h1 ^ h.h2;
    th->enum_state[idx] = 2;
    return th->enum_h[idx];
  }
  if (dyn_type_is_array(t)) {
    size_t idx = t - DYN_TYPE_ARRAY_BASE;
    if (idx >= ir->array_count) return (uint64_t)t;
    if (th->array_state[idx] == 2) return th->array_h[idx];
    if (th->array_state[idx] == 1) return UINT64_C(0x103) ^ ir->arrays[idx].length;
    th->array_state[idx] = 1;
    FnHash h = fn_hash_init(0x203);
    fn_hash_u64(&h, ir->arrays[idx].length);
    fn_hash_u64(&h, fn_hash_type(th, ir->arrays[idx].element, depth + 1));
    th->array_h[idx] = h.h1 ^ h.h2;
    th->array_state[idx] = 2;
    return th->array_h[idx];
  }
  if (dyn_type_is_slice(t)) {
    size_t idx = t - DYN_TYPE_SLICE_BASE;
    if (idx >= ir->slice_count) return (uint64_t)t;
    if (th->slice_state[idx] == 2) return th->slice_h[idx];
    if (th->slice_state[idx] == 1) return UINT64_C(0x104) ^ (uint64_t)ir->slices[idx].is_const;
    th->slice_state[idx] = 1;
    FnHash h = fn_hash_init(0x204);
    fn_hash_u64(&h, ir->slices[idx].is_const);
    fn_hash_u64(&h, fn_hash_type(th, ir->slices[idx].element, depth + 1));
    th->slice_h[idx] = h.h1 ^ h.h2;
    th->slice_state[idx] = 2;
    return th->slice_h[idx];
  }
  if (dyn_type_is_pointer(t)) {
    size_t idx = t - DYN_TYPE_POINTER_BASE;
    if (idx >= ir->pointer_count) return (uint64_t)t;
    if (th->ptr_state[idx] == 2) return th->ptr_h[idx];
    if (th->ptr_state[idx] == 1) return UINT64_C(0x105) ^ (uint64_t)ir->pointers[idx].is_const;
    th->ptr_state[idx] = 1;
    FnHash h = fn_hash_init(0x205);
    fn_hash_u64(&h, ir->pointers[idx].is_const);
    fn_hash_u64(&h, fn_hash_type(th, ir->pointers[idx].pointee, depth + 1));
    th->ptr_h[idx] = h.h1 ^ h.h2;
    th->ptr_state[idx] = 2;
    return th->ptr_h[idx];
  }
  if (dyn_type_is_function(t)) {
    size_t idx = t - DYN_TYPE_FN_BASE;
    if (idx >= ir->fn_type_count) return (uint64_t)t;
    if (th->fnt_state[idx] == 2) return th->fnt_h[idx];
    if (th->fnt_state[idx] == 1) return UINT64_C(0x106) ^ ir->fn_types[idx].param_count;
    th->fnt_state[idx] = 1;
    const DynIrFnType *ft = &ir->fn_types[idx];
    FnHash h = fn_hash_init(0x206);
    fn_hash_u64(&h, fn_hash_type(th, ft->return_type, depth + 1));
    fn_hash_u64(&h, (uint64_t)ft->variadic | ((uint64_t)ft->in_region << 1));
    fn_hash_u64(&h, ft->param_count);
    for (uint32_t i = 0; i < ft->param_count && ft->param_start + i < ir->fn_type_param_count; ++i)
      fn_hash_u64(&h, fn_hash_type(th, ir->fn_type_params[ft->param_start + i], depth + 1));
    th->fnt_h[idx] = h.h1 ^ h.h2;
    th->fnt_state[idx] = 2;
    return th->fnt_h[idx];
  }
  return UINT64_C(0x30000000) ^ (uint64_t)t;
}

/* Read-only O(1) lookup after precomputation. */
static inline uint64_t fn_type_hash_ro(const FnTypeHasher *th, DynType t) {
  const DynIrProgram *ir = th->ir;
  if (dyn_type_is_struct(t)) {
    size_t idx = t - DYN_TYPE_STRUCT_BASE;
    return idx < ir->struct_count ? th->struct_h[idx] : (uint64_t)t;
  }
  if (dyn_type_is_enum(t)) {
    size_t idx = t - DYN_TYPE_ENUM_BASE;
    return idx < ir->enum_count ? th->enum_h[idx] : (uint64_t)t;
  }
  if (dyn_type_is_array(t)) {
    size_t idx = t - DYN_TYPE_ARRAY_BASE;
    return idx < ir->array_count ? th->array_h[idx] : (uint64_t)t;
  }
  if (dyn_type_is_slice(t)) {
    size_t idx = t - DYN_TYPE_SLICE_BASE;
    return idx < ir->slice_count ? th->slice_h[idx] : (uint64_t)t;
  }
  if (dyn_type_is_pointer(t)) {
    size_t idx = t - DYN_TYPE_POINTER_BASE;
    return idx < ir->pointer_count ? th->ptr_h[idx] : (uint64_t)t;
  }
  if (dyn_type_is_function(t)) {
    size_t idx = t - DYN_TYPE_FN_BASE;
    return idx < ir->fn_type_count ? th->fnt_h[idx] : (uint64_t)t;
  }
  return UINT64_C(0x30000000) ^ (uint64_t)t;
}

typedef struct {
  const BackendContext *ctx;
  const DynIrProgram *ir;
  const FnTypeHasher *th;
  const uint64_t *fn_sig_h;
  const uint64_t *global_sig_h;
  const DynIrFunction *f;
  size_t fn_idx;
  bool hash_locs;
  bool hash_dwarf;
} FnBodyHasher;

static void fn_hash_expr(const FnBodyHasher *bh, FnHash *h, DynExprId id, unsigned depth);

static void fn_hash_stmt(const FnBodyHasher *bh, FnHash *h, uint32_t sid, unsigned depth) {
  if (depth > 128 || sid >= bh->ir->statement_count) { fn_hash_u64(h, UINT64_C(0xbad1)); return; }
  const DynIrStmt *st = &bh->ir->statements[sid];
  uint64_t meta = ((uint64_t)st->kind) | ((uint64_t)st->assignment_op << 8) |
                  ((uint64_t)st->defer_block << 16) | ((uint64_t)st->for_pointer << 17) |
                  ((uint64_t)st->for_range << 18) | ((uint64_t)st->for_inclusive << 19) |
                  ((uint64_t)st->for_index << 21) |
                  ((uint64_t)st->assignment_wrap << 22) | ((uint64_t)st->profile_hint << 24);
  fn_hash_u64(h, meta);
  uint32_t loc = (st->local_id >= bh->f->local_start && st->local_id < bh->f->local_start + bh->f->local_count)
                     ? (st->local_id - bh->f->local_start) : UINT32_MAX;
  fn_hash_u64(h, ((uint64_t)loc << 32) | (uint64_t)st->loop_id);
  fn_hash_u64(h, ((uint64_t)st->target_loop_id << 32) | (uint64_t)st->body_count);
  fn_hash_u64(h, ((uint64_t)st->else_count << 32) | (uint64_t)st->case_arm_count);
  if (st->check_origin && st->check_origin <= bh->ir->function_count) {
    fn_hash_u64(h, 0x7701);
    fn_hash_str(h, report_name(&bh->ir->functions[st->check_origin - 1]));
    fn_hash_u64(h, st->check_origin == bh->fn_idx + 1 ? 1u : 0u);
  }
  if (bh->hash_locs && bh->ctx->debug_locations) {
    const char *path = ""; unsigned line = 0, column = 0;
    dyn_location_get(bh->ctx->debug_locations, bh->ctx->debug_source, st->span.start_byte, &path, &line, &column);
    fn_hash_u64(h, bh->hash_dwarf ? (((uint64_t)line << 32) | (uint64_t)column) : (uint64_t)line);
    fn_hash_str(h, path);
    if (bh->hash_dwarf) {
      /* Local lexical scope ranges compare statement start/end bytes within the function. */
      uint32_t base = bh->f->source_offset;
      fn_hash_u64(h, ((uint64_t)(st->span.start_byte - base) << 32) | (uint64_t)(st->span.end_byte - base));
    }
  }
  if (st->expression != DYN_NO_EXPR) fn_hash_expr(bh, h, st->expression, depth + 1);
  if (st->target != DYN_NO_EXPR) fn_hash_expr(bh, h, st->target, depth + 1);
  for (uint32_t i = 0; i < st->body_count && st->body_start + i < bh->ir->child_count; ++i)
    fn_hash_stmt(bh, h, bh->ir->children[st->body_start + i], depth + 1);
  for (uint32_t i = 0; i < st->else_count && st->else_start + i < bh->ir->child_count; ++i)
    fn_hash_stmt(bh, h, bh->ir->children[st->else_start + i], depth + 1);
  for (uint32_t i = 0; i < st->case_arm_count && st->case_arm_start + i < bh->ir->case_arm_count; ++i) {
    uint32_t arm_idx = st->case_arm_start + i;
    const DynIrCaseArm *arm = &bh->ir->case_arms[arm_idx];
    bool live = !bh->ctx->case_arm_live || bh->ctx->case_arm_live[arm_idx];
    uint32_t aloc = (arm->local_id >= bh->f->local_start && arm->local_id < bh->f->local_start + bh->f->local_count)
                        ? (arm->local_id - bh->f->local_start) : UINT32_MAX;
    fn_hash_u64(h, ((uint64_t)live) | ((uint64_t)arm->wildcard << 1) | ((uint64_t)arm->pointer_binding << 2) |
                       ((uint64_t)arm->profile_cold << 3) | ((uint64_t)aloc << 8) | ((uint64_t)arm->pattern_count << 40));
    for (uint32_t p = 0; p < arm->pattern_count && arm->pattern_start + p < bh->ir->pattern_count; ++p) {
      const DynIrPattern *pat = &bh->ir->patterns[arm->pattern_start + p];
      fn_hash_u64(h, pat->first);
      fn_hash_u64(h, pat->last);
      fn_hash_u64(h, fn_type_hash_ro(bh->th, pat->type));
      if (pat->is_type) fn_hash_u64(h, (uint64_t)pat->type); /* raw type ID used for `any` match */
      fn_hash_u64(h, ((uint64_t)pat->variant << 4) | ((uint64_t)pat->is_enum) |
                         ((uint64_t)pat->is_signed << 1) | ((uint64_t)pat->is_type << 2));
    }
    for (uint32_t j = 0; j < arm->body_count && arm->body_start + j < bh->ir->child_count; ++j)
      fn_hash_stmt(bh, h, bh->ir->children[arm->body_start + j], depth + 1);
  }
}

static void fn_hash_expr(const FnBodyHasher *bh, FnHash *h, DynExprId id, unsigned depth) {
  if (depth > 128 || id >= bh->ir->expression_count) { fn_hash_u64(h, UINT64_C(0xbad2)); return; }
  const DynIrExpr *e = &bh->ir->expressions[id];
  fn_hash_u64(h, ((uint64_t)e->kind) | ((uint64_t)e->op << 8) | ((uint64_t)e->boolean << 16) |
                     ((uint64_t)e->wrap << 17) | ((uint64_t)e->item_count << 24));
  fn_hash_u64(h, fn_type_hash_ro(bh->th, e->type));
  if (bh->ctx->literal_offsets && bh->ctx->literal_offsets[id]) {
    fn_hash_u64(h, UINT64_C(0x8801));
    fn_hash_u64(h, bh->ctx->literal_offsets[id]);
  }
  if (e->check_origin && e->check_origin <= bh->ir->function_count) {
    fn_hash_u64(h, 0x7702);
    fn_hash_str(h, report_name(&bh->ir->functions[e->check_origin - 1]));
    fn_hash_u64(h, e->check_origin == bh->fn_idx + 1 ? 1u : 0u);
  }
  switch (e->kind) {
  case DYN_EXPR_NAME: {
    uint32_t loc = (bh->f && e->integer >= bh->f->local_start && e->integer < bh->f->local_start + bh->f->local_count)
                       ? (uint32_t)(e->integer - bh->f->local_start) : UINT32_MAX;
    fn_hash_u64(h, loc);
    break;
  }
  case DYN_EXPR_STRING:
  case DYN_EXPR_ASM:
    if (e->integer < bh->ir->string_count) {
      const DynIrString *str = &bh->ir->strings[e->integer];
      fn_hash_u64(h, str->length);
      fn_hash_bytes(h, str->data, str->length);
    }
    break;
  case DYN_EXPR_INT128:
    if (e->integer < bh->ir->int128_count) {
      fn_hash_u64(h, bh->ir->int128s[e->integer].lo);
      fn_hash_u64(h, bh->ir->int128s[e->integer].hi);
    }
    break;
  case DYN_EXPR_GLOBAL:
    if (e->integer < bh->ir->global_count) fn_hash_u64(h, bh->global_sig_h[e->integer]);
    break;
  case DYN_EXPR_CALL:
  case DYN_EXPR_FUNCTION:
    if (e->integer < bh->ir->function_count) {
      fn_hash_u64(h, bh->fn_sig_h[e->integer]);
      fn_hash_u64(h, (bh->f && e->integer == bh->fn_idx) ? 1u : 0u);
    }
    break;
  case DYN_EXPR_ENUM:
    if (dyn_type_is_enum(e->type) && e->type - DYN_TYPE_ENUM_BASE < bh->ir->enum_count &&
        e->integer < bh->ir->variant_count) {
      const DynIrEnum *en = &bh->ir->enums[e->type - DYN_TYPE_ENUM_BASE];
      fn_hash_u64(h, e->integer - en->variant_start);
      fn_hash_u64(h, bh->ir->variants[e->integer].tag);
    } else {
      fn_hash_u64(h, e->integer);
    }
    break;
  case DYN_EXPR_SLICE:
    if (e->integer != DYN_NO_EXPR) fn_hash_expr(bh, h, (DynExprId)e->integer, depth + 1);
    else fn_hash_u64(h, UINT64_C(0x51ce0000));
    break;
  case DYN_EXPR_CONVERT:
    if (e->type == DYN_TYPE_ANY && e->left < bh->ir->expression_count)
      fn_hash_u64(h, (uint64_t)bh->ir->expressions[e->left].type);
    fn_hash_u64(h, e->integer);
    break;
  case DYN_EXPR_FLOAT: {
    uint64_t bits = 0;
    memcpy(&bits, &e->floating, sizeof(bits));
    fn_hash_u64(h, bits);
    break;
  }
  default:
    fn_hash_u64(h, e->integer);
    break;
  }
  if (e->left != DYN_NO_EXPR) fn_hash_expr(bh, h, e->left, depth + 1);
  if (e->right != DYN_NO_EXPR) fn_hash_expr(bh, h, e->right, depth + 1);
  for (uint32_t i = 0; i < e->item_count && e->item_start + i < bh->ir->item_count; ++i) {
    const DynIrItem *it = &bh->ir->items[e->item_start + i];
    fn_hash_u64(h, it->field_index);
    if (it->expression != DYN_NO_EXPR) fn_hash_expr(bh, h, it->expression, depth + 1);
  }
}

static uint64_t fn_cache_config_key(const BackendContext *ctx, const DynSource *source, const DynIrProgram *ir) {
  FnHash h = fn_hash_init(FN_CACHE_MAGIC);
  fn_hash_u64(&h, source->context.compiler_hash);
  fn_hash_str(&h, DYN_FRONTEND_VERSION);
  uint64_t flags = ((uint64_t)backend_pointer_bits) |
                   ((uint64_t)ctx->a64 << 8) | ((uint64_t)ctx->rv64 << 9) |
                   ((uint64_t)ctx->rv32 << 10) | ((uint64_t)ctx->t32 << 11) |
                   ((uint64_t)ctx->darwin << 12) | ((uint64_t)ctx->win64 << 13) |
                   ((uint64_t)ctx->winarm64 << 14) | ((uint64_t)ctx->soft_float << 15) |
                   ((uint64_t)ctx->shared << 16) | ((uint64_t)ctx->soft_float_abi << 17) |
                   ((uint64_t)ctx->debug_mode << 18) | ((uint64_t)ctx->trace_table << 19) |
                   ((uint64_t)ctx->no_float << 20) | ((uint64_t)ctx->vectorize << 21) |
                   ((uint64_t)ctx->avx2 << 22) | ((uint64_t)ctx->byte_fill << 23) |
                   ((uint64_t)ctx->bare_stack_checks << 24) |
                   ((uint64_t)(ctx->stack_limit_global != 0) << 25) |
                   ((uint64_t)ctx->bmi2 << 26) | ((uint64_t)ctx->sse41 << 27) |
                   ((uint64_t)ctx->fma << 28) | ((uint64_t)(ctx->dwarf != NULL) << 29) |
                   ((uint64_t)ctx->runtime_support << 30) |
                   ((uint64_t)ctx->avx512 << 31) |
                   ((uint64_t)ctx->asm_kernel << 32);
  fn_hash_u64(&h, flags);
  fn_hash_u64(&h, ctx->bare_stack_limit);
  if (source->context.target) fn_hash_str(&h, source->context.target->name);
  if (source->context.optimization) {
    const DynOptimization *opt = source->context.optimization;
    fn_hash_u64(&h, opt->level);
    fn_hash_u64(&h, ((uint64_t)opt->native_cpu) | ((uint64_t)opt->check_overflow << 1) |
                        ((uint64_t)opt->check_memory << 2) | ((uint64_t)opt->region_stats << 3) |
                        ((uint64_t)opt->race << 4) | ((uint64_t)opt->no_float << 5) |
                        ((uint64_t)opt->fp_contract << 6));
    fn_hash_str(&h, opt->cpu);
    fn_hash_str(&h, opt->features);
  }
  bool has_region_alloc = false;
  for (size_t i = 0; i < ir->function_count; ++i) {
    const char *nm = function_name(&ir->functions[i]);
    if (nm && (!strcmp(nm, "dyn_region_alloc") || !strcmp(nm, "dyn_region_try_alloc")) &&
        ctx->function_symbols && ctx->function_symbols[i]) {
      has_region_alloc = true;
      break;
    }
  }
  fn_hash_u64(&h, has_region_alloc ? 1u : 0u);
  return h.h1 ^ h.h2;
}

void fn_cache_free(FnCache *fc) {
  if (!fc) return;
  if (fc->mapped && fc->mapped != MAP_FAILED) munmap(fc->mapped, fc->mapped_size);
  free(fc->disk_hash);
  free(fc->sym_desc);
  free(fc->sym_map);
  if (fc->records) {
    for (size_t i = 0; i < fc->record_count; ++i) free(fc->records[i].owned_payload);
    free(fc->records);
  }
  free(fc);
}

static bool fn_cache_disk_lookup(const FnCache *fc, FnHash key, uint64_t *offset, uint32_t *size) {
  if (!fc->disk_hash || !fc->disk_hash_cap) return false;
  size_t mask = fc->disk_hash_cap - 1;
  size_t slot = (size_t)key.h1 & mask;
  for (;;) {
    uint32_t idx = fc->disk_hash[slot];
    if (idx == UINT32_MAX) return false;
    const FnCacheDiskIndex *e = &fc->disk_index[idx];
    if (e->h1 == key.h1 && e->h2 == key.h2) {
      *offset = e->payload_offset;
      *size = e->payload_size;
      return true;
    }
    slot = (slot + 1) & mask;
  }
}

static bool fn_cache_mul(size_t count, size_t elem, size_t *out) {
  if (elem && count > SIZE_MAX / elem) return false;
  *out = count * elem;
  return true;
}

static bool fn_cache_mul_add(size_t *acc, size_t count, size_t elem, size_t *out) {
  size_t prod = 0;
  if (!fn_cache_mul(count, elem, &prod) || prod > SIZE_MAX - *acc) return false;
  *acc += prod;
  if (out) *out = prod;
  return true;
}

static SsaEmitted *fn_cache_restore_emitted(const FnCache *fc, const BackendContext *ctx,
                                            uint64_t offset, uint32_t size) {
  if (offset > fc->mapped_size || size > fc->mapped_size - offset || size < sizeof(FnCacheDiskPayload))
    return NULL;
  const unsigned char *p = fc->mapped + offset;
  const unsigned char *end = p + size;
  FnCacheDiskPayload hdr;
  memcpy(&hdr, p, sizeof(hdr));
  p += sizeof(hdr);

  bool has_dwarf = (hdr.flags & 2u) != 0;
  if (has_dwarf != (ctx->dwarf != NULL && hdr.result == SSA_EMITTED)) return NULL;
  if (has_dwarf && hdr.local_count > ctx->local_capacity) return NULL;
  if (hdr.sym_name_count > hdr.sym_names_bytes) return NULL;
  if (has_dwarf && hdr.dwarf_path_count > hdr.dwarf_paths_bytes) return NULL;

  size_t need = 0;
  size_t reloc_bytes = 0, piece_bytes = 0, anchor_bytes = 0, unwind_bytes = 0, arm_ep_bytes = 0, trace_bytes = 0;
  size_t cold_patch_bytes = 0;
  size_t drow_disk_bytes = 0, ep_bytes = 0, loc_off_bytes = 0, scope_bytes = 0, dpath_bytes = 0;
  if (!fn_cache_mul_add(&need, hdr.text_length, 1, NULL) ||
      !fn_cache_mul_add(&need, hdr.cold_patch_count, sizeof(struct SsaColdPatch), &cold_patch_bytes) ||
      !fn_cache_mul_add(&need, hdr.relocation_count, sizeof(FnCacheDiskReloc), &reloc_bytes) ||
      !fn_cache_mul_add(&need, hdr.piece_count, sizeof(struct SsaShardPiece), &piece_bytes) ||
      !fn_cache_mul_add(&need, hdr.piece_bytes_length, 1, NULL) ||
      !fn_cache_mul_add(&need, hdr.anchor_count, sizeof(uint32_t), &anchor_bytes) ||
      !fn_cache_mul_add(&need, hdr.unwind_frame_count, sizeof(uint32_t[5]), &unwind_bytes) ||
      !fn_cache_mul_add(&need, hdr.arm_epilogue_count, sizeof(uint32_t[2]), &arm_ep_bytes) ||
      !fn_cache_mul_add(&need, hdr.trace_row_count, sizeof(struct TraceRow), &trace_bytes) ||
      !fn_cache_mul_add(&need, hdr.sym_names_bytes, 1, NULL) ||
      (has_dwarf && (!fn_cache_mul_add(&need, hdr.dwarf_row_count, sizeof(FnCacheDiskDwarfRow), &drow_disk_bytes) ||
                     !fn_cache_mul_add(&need, hdr.epilogue_count, sizeof(uint32_t), &ep_bytes) ||
                     !fn_cache_mul_add(&need, hdr.local_count, sizeof(uint32_t), &loc_off_bytes) ||
                     !fn_cache_mul_add(&need, hdr.local_count, sizeof(size_t), &scope_bytes) ||
                     !fn_cache_mul_add(&need, hdr.local_count, sizeof(size_t), NULL) ||
                     !fn_cache_mul_add(&need, hdr.dwarf_paths_bytes, 1, &dpath_bytes))))
    return NULL;
  if ((size_t)(end - p) < need) return NULL;

  const unsigned char *text_src = p; p += hdr.text_length;
  const unsigned char *cold_patch_src = p; p += cold_patch_bytes;
  const unsigned char *reloc_src = p; p += reloc_bytes;
  const unsigned char *pieces_src = p; p += piece_bytes;
  const unsigned char *pbytes_src = p; p += hdr.piece_bytes_length;
  const unsigned char *anchors_src = p; p += anchor_bytes;
  const unsigned char *unwind_src = p; p += unwind_bytes;
  const unsigned char *arm_ep_src = p; p += arm_ep_bytes;
  const unsigned char *trace_src = p; p += trace_bytes;
  const char *sym_names = (const char *)p; p += hdr.sym_names_bytes;
  const unsigned char *drow_src = p; p += drow_disk_bytes;
  const unsigned char *ep_src = p; p += ep_bytes;
  const unsigned char *loc_off_src = p; p += loc_off_bytes;
  const unsigned char *sbegin_src = p; p += scope_bytes;
  const unsigned char *send_src = p; p += scope_bytes;
  const char *dpaths_src = (const char *)p;

  /* Resolve local symbol table before allocating SsaEmitted. */
  uint32_t *resolved_syms = NULL;
  if (hdr.sym_name_count) {
    size_t sym_alloc = 0;
    if (!fn_cache_mul(hdr.sym_name_count, sizeof(uint32_t), &sym_alloc)) return NULL;
    resolved_syms = malloc(sym_alloc);
    if (!resolved_syms) return NULL;
    size_t off = 0;
    for (uint32_t i = 0; i < hdr.sym_name_count; ++i) {
      if (off + 2 > hdr.sym_names_bytes) { free(resolved_syms); return NULL; }
      uint8_t kind = (uint8_t)sym_names[off++];
      const char *nm = sym_names + off;
      const void *nul = memchr(nm, 0, hdr.sym_names_bytes - off);
      if (!nul) { free(resolved_syms); return NULL; }
      size_t len = (size_t)((const char *)nul - nm);
      off += len + 1;
      uint32_t sym = fn_sym_map_get(fc, kind, nm);
      if (!sym || sym == FN_CACHE_DUPLICATE) { free(resolved_syms); return NULL; }
      resolved_syms[i] = sym;
    }
  }

  /* Resolve DWARF path pointers directly into fc->mapped (stays mapped through ssa_shard_merge). */
  const char **dpaths = NULL;
  if (has_dwarf && hdr.dwarf_path_count) {
    size_t dpath_alloc = 0;
    if (!fn_cache_mul(hdr.dwarf_path_count, sizeof(const char *), &dpath_alloc)) { free(resolved_syms); return NULL; }
    dpaths = malloc(dpath_alloc);
    if (!dpaths) { free(resolved_syms); return NULL; }
    size_t off = 0;
    for (uint32_t i = 0; i < hdr.dwarf_path_count; ++i) {
      if (off >= hdr.dwarf_paths_bytes) { free(dpaths); free(resolved_syms); return NULL; }
      const char *sp = dpaths_src + off;
      const void *nul = memchr(sp, 0, hdr.dwarf_paths_bytes - off);
      if (!nul) { free(dpaths); free(resolved_syms); return NULL; }
      dpaths[i] = sp;
      off += (size_t)((const char *)nul - sp) + 1;
    }
  }

  size_t reloc_mem_bytes = 0, drow_mem_bytes = 0;
  if (!fn_cache_mul(hdr.relocation_count, sizeof(Elf64_Rela), &reloc_mem_bytes) ||
      (has_dwarf && !fn_cache_mul(hdr.dwarf_row_count, sizeof(struct SsaShardRow), &drow_mem_bytes))) {
    free(dpaths); free(resolved_syms); return NULL;
  }
  size_t sizes[] = {hdr.text_length, cold_patch_bytes, reloc_mem_bytes,
                    piece_bytes, hdr.piece_bytes_length, anchor_bytes, unwind_bytes,
                    arm_ep_bytes, trace_bytes,
                    drow_mem_bytes, ep_bytes, loc_off_bytes, scope_bytes, scope_bytes};
  size_t total = (sizeof(SsaEmitted) + 7) & ~(size_t)7;
  for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
    if (sizes[i] > SIZE_MAX - 7) { free(dpaths); free(resolved_syms); return NULL; }
    size_t aligned = (sizes[i] + 7) & ~(size_t)7;
    if (aligned > SIZE_MAX - total) { free(dpaths); free(resolved_syms); return NULL; }
    total += aligned;
  }
  char *block = malloc(total);
  if (!block) { free(dpaths); free(resolved_syms); return NULL; }
  SsaEmitted *m = (SsaEmitted *)block;
  *m = (SsaEmitted){.result = hdr.result, .aligned_entry = (hdr.flags & 1u) != 0};
  size_t at = (sizeof(SsaEmitted) + 7) & ~(size_t)7;
  if (hdr.result == SSA_EMITTED) {
    m->text = ssa_copy_out(block, &at, text_src, m->text_length = hdr.text_length, 1);
    m->hot_length = hdr.hot_length;
    m->cold_patches = ssa_copy_out(block, &at, cold_patch_src, m->cold_patch_count = hdr.cold_patch_count, sizeof(struct SsaColdPatch));
    if (hdr.relocation_count) {
      m->relocations = (Elf64_Rela *)(block + at);
      m->relocation_count = hdr.relocation_count;
      at += (hdr.relocation_count * sizeof(Elf64_Rela) + 7) & ~(size_t)7;
      for (uint32_t i = 0; i < hdr.relocation_count; ++i) {
        FnCacheDiskReloc dr;
        memcpy(&dr, reloc_src + (size_t)i * sizeof(dr), sizeof(dr));
        uint32_t sym = 0;
        switch (dr.tag) {
        case FN_SYM_ANCHOR:
        case FN_SYM_SHARD_LIT:
        case FN_SYM_SHARD_RT:
          sym = dr.sym_val; break;
        case FN_SYM_RODATA:
          sym = 1; break;
        case FN_SYM_LITERALS:
          sym = ctx->literals_symbol; break;
        case FN_SYM_INIT:
          sym = ctx->initializer_symbol; break;
        case FN_SYM_INIT_FLAG:
          sym = ctx->initializer_flag_symbol; break;
        case FN_SYM_DLL_ENTRY:
          sym = ctx->dll_entry_symbol; break;
        case FN_SYM_FUNC:
        case FN_SYM_FUNC_SUFFIXED:
        case FN_SYM_GLOBAL:
          if (dr.sym_val >= hdr.sym_name_count) { free(dpaths); free(resolved_syms); free(block); return NULL; }
          sym = resolved_syms[dr.sym_val]; break;
        default:
          free(dpaths); free(resolved_syms); free(block); return NULL;
        }
        if (!sym) { free(dpaths); free(resolved_syms); free(block); return NULL; }
        m->relocations[i] = (Elf64_Rela){
            .r_offset = dr.r_offset,
            .r_info = ELF64_R_INFO(sym, dr.r_type),
            .r_addend = dr.r_addend};
      }
    }
    m->pieces.pieces = ssa_copy_out(block, &at, pieces_src, m->pieces.piece_count = hdr.piece_count,
                                    sizeof(struct SsaShardPiece));
    m->pieces.bytes = ssa_copy_out(block, &at, pbytes_src, m->pieces.byte_count = hdr.piece_bytes_length, 1);
    m->anchors = ssa_copy_out(block, &at, anchors_src, m->anchor_count = hdr.anchor_count, sizeof(uint32_t));
    m->unwind_frames = ssa_copy_out(block, &at, unwind_src, m->unwind_frame_count = hdr.unwind_frame_count,
                                    sizeof(uint32_t[5]));
    m->arm_epilogues = ssa_copy_out(block, &at, arm_ep_src, m->arm_epilogue_count = hdr.arm_epilogue_count,
                                    sizeof(uint32_t[2]));
    m->trace_rows = ssa_copy_out(block, &at, trace_src, m->trace_row_count = hdr.trace_row_count,
                                 sizeof(struct TraceRow));
    if (has_dwarf) {
      m->dwarf = true;
      m->prologue_pc = hdr.prologue_pc;
      if (hdr.dwarf_row_count) {
        m->dwarf_rows = (struct SsaShardRow *)(block + at);
        m->dwarf_row_count = hdr.dwarf_row_count;
        at += (drow_mem_bytes + 7) & ~(size_t)7;
        for (uint32_t i = 0; i < hdr.dwarf_row_count; ++i) {
          FnCacheDiskDwarfRow dr;
          memcpy(&dr, drow_src + (size_t)i * sizeof(dr), sizeof(dr));
          if (dr.path_idx >= hdr.dwarf_path_count) { free(dpaths); free(resolved_syms); free(block); return NULL; }
          m->dwarf_rows[i] = (struct SsaShardRow){
              .pc = (size_t)dr.pc, .path = dpaths[dr.path_idx],
              .line = dr.line, .column = dr.column, .prologue_end = dr.prologue_end != 0};
        }
      }
      m->epilogues = ssa_copy_out(block, &at, ep_src, m->epilogue_count = hdr.epilogue_count, sizeof(uint32_t));
      m->local_count = hdr.local_count;
      m->local_offsets = ssa_copy_out(block, &at, loc_off_src, hdr.local_count, sizeof(uint32_t));
      m->scope_begin = ssa_copy_out(block, &at, sbegin_src, hdr.local_count, sizeof(size_t));
      m->scope_end = ssa_copy_out(block, &at, send_src, hdr.local_count, sizeof(size_t));
    }
  }
  free(dpaths);
  free(resolved_syms);
  return m;
}

bool fn_cache_record_emitted(FnCache *fc, size_t place, const SsaEmitted *m) {
  if (!fc || !fc->active || place >= fc->record_count || !m || m->retry) return false;
  if (m->result != SSA_EMITTED && m->result != SSA_UNSUPPORTED) return false;
  if (fc->records[place].from_mmap) return true;

  uint32_t *local_syms = NULL;
  uint32_t local_count = 0, local_cap = 0;
  size_t names_bytes = 0;
  FnCacheDiskReloc *drelocs = NULL;

  if (m->result == SSA_EMITTED && m->relocation_count) {
    drelocs = malloc(m->relocation_count * sizeof(*drelocs));
    if (!drelocs) return false;
    for (size_t i = 0; i < m->relocation_count; ++i) {
      Elf64_Rela r = m->relocations[i];
      uint32_t sym = (uint32_t)ELF64_R_SYM(r.r_info);
      uint32_t rtype = (uint32_t)ELF64_R_TYPE(r.r_info);
      FnCacheDiskReloc dr = {.r_offset = r.r_offset, .r_addend = r.r_addend, .r_type = rtype};
      if (sym & 0x80000000u) { dr.tag = FN_SYM_ANCHOR; dr.sym_val = sym; }
      else if (sym >= SHARD_LITERAL_SYMBOL) { dr.tag = FN_SYM_SHARD_LIT; dr.sym_val = sym; }
      else if (sym >= SHARD_RUNTIME_SYMBOL) { dr.tag = FN_SYM_SHARD_RT; dr.sym_val = sym; }
      else if (sym < fc->sym_desc_count && fc->sym_desc[sym].kind) {
        const FnSymDesc *sd = &fc->sym_desc[sym];
        dr.tag = sd->kind;
        if (sd->kind == FN_SYM_FUNC || sd->kind == FN_SYM_FUNC_SUFFIXED || sd->kind == FN_SYM_GLOBAL) {
          if (!sd->name || fn_sym_map_get(fc, sd->kind, sd->name) != sym) {
            free(drelocs); free(local_syms); return false;
          }
          uint32_t found = UINT32_MAX;
          for (uint32_t k = 0; k < local_count; ++k)
            if (local_syms[k] == sym) { found = k; break; }
          if (found == UINT32_MAX) {
            if (local_count == local_cap) {
              uint32_t ncap = local_cap ? local_cap * 2 : 16;
              uint32_t *g = realloc(local_syms, ncap * sizeof(*g));
              if (!g) { free(drelocs); free(local_syms); return false; }
              local_syms = g; local_cap = ncap;
            }
            found = local_count++;
            local_syms[found] = sym;
            names_bytes += 1 + strlen(sd->name) + 1;
          }
          dr.sym_val = found;
        } else {
          dr.sym_val = 0;
        }
      } else {
        free(drelocs); free(local_syms); return false;
      }
      drelocs[i] = dr;
    }
  }

  /* Deduplicate DWARF row paths when DWARF is active. */
  bool emitted = m->result == SSA_EMITTED;
  bool has_dwarf = emitted && m->dwarf;
  const char **dpaths = NULL;
  uint32_t dpath_count = 0, dpath_cap = 0;
  size_t dpaths_bytes = 0;
  FnCacheDiskDwarfRow *drows = NULL;
  if (has_dwarf && m->dwarf_row_count) {
    drows = malloc(m->dwarf_row_count * sizeof(*drows));
    if (!drows) { free(drelocs); free(local_syms); return false; }
    for (uint32_t i = 0; i < m->dwarf_row_count; ++i) {
      const struct SsaShardRow *sr = &m->dwarf_rows[i];
      const char *sp = sr->path ? sr->path : "";
      uint32_t pidx = UINT32_MAX;
      for (uint32_t k = 0; k < dpath_count; ++k)
        if (dpaths[k] == sp || !strcmp(dpaths[k], sp)) { pidx = k; break; }
      if (pidx == UINT32_MAX) {
        if (dpath_count == dpath_cap) {
          uint32_t ncap = dpath_cap ? dpath_cap * 2 : 4;
          const char **g = realloc(dpaths, ncap * sizeof(*g));
          if (!g) { free(drows); free(dpaths); free(drelocs); free(local_syms); return false; }
          dpaths = g; dpath_cap = ncap;
        }
        pidx = dpath_count++;
        dpaths[pidx] = sp;
        dpaths_bytes += strlen(sp) + 1;
      }
      drows[i] = (FnCacheDiskDwarfRow){
          .pc = (uint64_t)sr->pc, .path_idx = pidx, .line = sr->line,
          .column = sr->column, .prologue_end = sr->prologue_end ? 1u : 0u};
    }
  }

  FnCacheDiskPayload hdr = {
      .result = m->result,
      .flags = (m->aligned_entry ? 1u : 0u) | (has_dwarf ? 2u : 0u),
      .text_length = emitted ? (uint32_t)m->text_length : 0,
      .hot_length = emitted ? (uint32_t)m->hot_length : 0,
      .cold_patch_count = emitted ? m->cold_patch_count : 0,
      .relocation_count = emitted ? (uint32_t)m->relocation_count : 0,
      .piece_count = emitted ? m->pieces.piece_count : 0,
      .piece_bytes_length = emitted ? (uint32_t)m->pieces.byte_count : 0,
      .anchor_count = emitted ? m->anchor_count : 0,
      .unwind_frame_count = emitted ? m->unwind_frame_count : 0,
      .arm_epilogue_count = emitted ? m->arm_epilogue_count : 0,
      .trace_row_count = emitted ? (uint32_t)m->trace_row_count : 0,
      .sym_name_count = local_count,
      .sym_names_bytes = (uint32_t)names_bytes,
      .prologue_pc = has_dwarf ? m->prologue_pc : 0,
      .dwarf_row_count = has_dwarf ? m->dwarf_row_count : 0,
      .epilogue_count = has_dwarf ? m->epilogue_count : 0,
      .local_count = has_dwarf ? m->local_count : 0,
      .dwarf_path_count = dpath_count,
      .dwarf_paths_bytes = (uint32_t)dpaths_bytes};

  size_t cold_patch_bytes = (size_t)hdr.cold_patch_count * sizeof(struct SsaColdPatch);
  size_t reloc_bytes = (size_t)hdr.relocation_count * sizeof(FnCacheDiskReloc);
  size_t piece_bytes = (size_t)hdr.piece_count * sizeof(struct SsaShardPiece);
  size_t anchor_bytes = (size_t)hdr.anchor_count * sizeof(uint32_t);
  size_t unwind_bytes = (size_t)hdr.unwind_frame_count * sizeof(uint32_t[5]);
  size_t arm_ep_bytes = (size_t)hdr.arm_epilogue_count * sizeof(uint32_t[2]);
  size_t trace_bytes = (size_t)hdr.trace_row_count * sizeof(struct TraceRow);
  size_t drow_bytes = (size_t)hdr.dwarf_row_count * sizeof(FnCacheDiskDwarfRow);
  size_t ep_bytes = (size_t)hdr.epilogue_count * sizeof(uint32_t);
  size_t loc_off_bytes = (size_t)hdr.local_count * sizeof(uint32_t);
  size_t scope_bytes = (size_t)hdr.local_count * sizeof(size_t);
  size_t total = sizeof(hdr) + hdr.text_length + cold_patch_bytes + reloc_bytes + piece_bytes + hdr.piece_bytes_length +
                 anchor_bytes + unwind_bytes + arm_ep_bytes + trace_bytes + names_bytes +
                 drow_bytes + ep_bytes + loc_off_bytes + 2 * scope_bytes + dpaths_bytes;
  if (total > UINT32_MAX) { free(drows); free(dpaths); free(drelocs); free(local_syms); return false; }

  unsigned char *buf = malloc(total);
  if (!buf) { free(drows); free(dpaths); free(drelocs); free(local_syms); return false; }
  unsigned char *w = buf;
  memcpy(w, &hdr, sizeof(hdr)); w += sizeof(hdr);
  if (hdr.text_length) { memcpy(w, m->text, hdr.text_length); w += hdr.text_length; }
  if (cold_patch_bytes) { memcpy(w, m->cold_patches, cold_patch_bytes); w += cold_patch_bytes; }
  if (reloc_bytes) { memcpy(w, drelocs, reloc_bytes); w += reloc_bytes; }
  if (piece_bytes) { memcpy(w, m->pieces.pieces, piece_bytes); w += piece_bytes; }
  if (hdr.piece_bytes_length) { memcpy(w, m->pieces.bytes, hdr.piece_bytes_length); w += hdr.piece_bytes_length; }
  if (anchor_bytes) { memcpy(w, m->anchors, anchor_bytes); w += anchor_bytes; }
  if (unwind_bytes) { memcpy(w, m->unwind_frames, unwind_bytes); w += unwind_bytes; }
  if (arm_ep_bytes) { memcpy(w, m->arm_epilogues, arm_ep_bytes); w += arm_ep_bytes; }
  if (trace_bytes) { memcpy(w, m->trace_rows, trace_bytes); w += trace_bytes; }
  for (uint32_t k = 0; k < local_count; ++k) {
    const FnSymDesc *sd = &fc->sym_desc[local_syms[k]];
    size_t len = strlen(sd->name);
    *w++ = sd->kind;
    memcpy(w, sd->name, len + 1);
    w += len + 1;
  }
  if (drow_bytes) { memcpy(w, drows, drow_bytes); w += drow_bytes; }
  if (ep_bytes) { memcpy(w, m->epilogues, ep_bytes); w += ep_bytes; }
  if (loc_off_bytes) { memcpy(w, m->local_offsets, loc_off_bytes); w += loc_off_bytes; }
  if (scope_bytes) { memcpy(w, m->scope_begin, scope_bytes); w += scope_bytes; }
  if (scope_bytes) { memcpy(w, m->scope_end, scope_bytes); w += scope_bytes; }
  for (uint32_t k = 0; k < dpath_count; ++k) {
    size_t len = strlen(dpaths[k]);
    memcpy(w, dpaths[k], len + 1);
    w += len + 1;
  }
  free(drows);
  free(dpaths);
  free(drelocs);
  free(local_syms);
  fc->records[place].owned_payload = buf;
  fc->records[place].payload_size = (uint32_t)total;
  return true;
}

void fn_cache_flush(FnCache *fc) {
  if (!fc || !fc->active || fc->failed || !fc->misses) return;
  enum { FN_CACHE_MAX_MERGED = 32768 };
  uint32_t fresh_count = 0;
  for (size_t i = 0; i < fc->record_count; ++i)
    if (fc->records[i].payload_size) ++fresh_count;
  if (!fresh_count) return;

  /* Build a tiny hash set of fresh (h1, h2) keys so we can merge non-overlapping
     entries from the previous shared cache file without O(N^2) scans. */
  size_t seen_cap = 64;
  while (seen_cap < (size_t)fresh_count * 2) seen_cap *= 2;
  uint64_t *seen_h1 = calloc(seen_cap, sizeof(uint64_t));
  uint64_t *seen_h2 = calloc(seen_cap, sizeof(uint64_t));
  uint8_t *seen_used = calloc(seen_cap, 1);
  if (!seen_h1 || !seen_h2 || !seen_used) {
    free(seen_h1); free(seen_h2); free(seen_used);
    return;
  }
  size_t mask = seen_cap - 1;
  for (size_t i = 0; i < fc->record_count; ++i) {
    if (!fc->records[i].payload_size) continue;
    uint64_t h1 = fc->records[i].h1, h2 = fc->records[i].h2;
    size_t slot = (size_t)(h1 ^ h2) & mask;
    while (seen_used[slot] && (seen_h1[slot] != h1 || seen_h2[slot] != h2))
      slot = (slot + 1) & mask;
    seen_used[slot] = 1;
    seen_h1[slot] = h1;
    seen_h2[slot] = h2;
  }

  /* Select up to (FN_CACHE_MAX_MERGED - fresh_count) valid prior entries not in fresh. */
  uint32_t keep_cap = (fc->mapped && fc->disk_index && fresh_count < FN_CACHE_MAX_MERGED)
                          ? (FN_CACHE_MAX_MERGED - fresh_count)
                          : 0;
  uint32_t *keep_idx = (keep_cap && fc->disk_count) ? malloc((size_t)(fc->disk_count < keep_cap ? fc->disk_count : keep_cap) * sizeof(uint32_t)) : NULL;
  uint32_t keep_count = 0;
  if (keep_idx) {
    for (uint32_t i = 0; i < fc->disk_count && keep_count < keep_cap; ++i) {
      const FnCacheDiskIndex *d = &fc->disk_index[i];
      if (!d->payload_size || d->payload_offset > fc->mapped_size ||
          d->payload_size > fc->mapped_size - d->payload_offset)
        continue;
      size_t slot = (size_t)(d->h1 ^ d->h2) & mask;
      bool dup = false;
      while (seen_used[slot]) {
        if (seen_h1[slot] == d->h1 && seen_h2[slot] == d->h2) { dup = true; break; }
        slot = (slot + 1) & mask;
      }
      if (!dup) keep_idx[keep_count++] = i;
    }
  }
  free(seen_h1); free(seen_h2); free(seen_used);

  uint32_t count = fresh_count + keep_count;
  char tmp[4200];
  int n = snprintf(tmp, sizeof(tmp), "%s.%ld.tmp", fc->path, (long)getpid());
  if (n <= 0 || (size_t)n >= sizeof(tmp)) { free(keep_idx); return; }
  FILE *f = fopen(tmp, "wb");
  if (!f) { free(keep_idx); return; }

  FnCacheDiskHeader hdr = {.magic = FN_CACHE_MAGIC, .config_key = fc->config_key, .entry_count = count};
  FnCacheDiskIndex *idx = malloc((size_t)count * sizeof(*idx));
  if (!idx) { free(keep_idx); fclose(f); remove(tmp); return; }

  uint64_t payload_off = sizeof(hdr) + (uint64_t)count * sizeof(*idx);
  uint32_t at = 0;
  for (size_t i = 0; i < fc->record_count; ++i) {
    if (!fc->records[i].payload_size) continue;
    idx[at++] = (FnCacheDiskIndex){
        .h1 = fc->records[i].h1,
        .h2 = fc->records[i].h2,
        .payload_offset = payload_off,
        .payload_size = fc->records[i].payload_size};
    payload_off += fc->records[i].payload_size;
  }
  for (uint32_t k = 0; k < keep_count; ++k) {
    const FnCacheDiskIndex *d = &fc->disk_index[keep_idx[k]];
    idx[at++] = (FnCacheDiskIndex){
        .h1 = d->h1,
        .h2 = d->h2,
        .payload_offset = payload_off,
        .payload_size = d->payload_size};
    payload_off += d->payload_size;
  }

  bool ok = fwrite(&hdr, sizeof(hdr), 1, f) == 1 &&
            fwrite(idx, sizeof(*idx), count, f) == count;
  for (size_t i = 0; ok && i < fc->record_count; ++i) {
    const FnCacheRecord *r = &fc->records[i];
    if (!r->payload_size) continue;
    const unsigned char *src = r->from_mmap ? (fc->mapped + r->mmap_offset) : r->owned_payload;
    if (!src || fwrite(src, 1, r->payload_size, f) != r->payload_size) ok = false;
  }
  for (uint32_t k = 0; ok && k < keep_count; ++k) {
    const FnCacheDiskIndex *d = &fc->disk_index[keep_idx[k]];
    if (fwrite(fc->mapped + d->payload_offset, 1, d->payload_size, f) != d->payload_size) ok = false;
  }
  free(keep_idx);
  free(idx);
  if (fclose(f) != 0) ok = false;
  if (!ok || rename(tmp, fc->path) != 0) remove(tmp);
}

typedef struct {
  FnCache *fc;
  const BackendContext *ctx;
  const DynIrProgram *ir;
  const FnTypeHasher *th;
  const uint64_t *fn_sig_h;
  const uint64_t *global_sig_h;
  const size_t *functions;
  size_t count;
  SsaEmitted **emitted;
  atomic_bool *ready;
  uint64_t config_key;
  atomic_size_t next;
  atomic_size_t hits;
  atomic_size_t misses;
} FnCacheProbeJob;

static void fn_cache_probe_worker(void *raw, unsigned id, unsigned total) {
  (void)id; (void)total;
  FnCacheProbeJob *job = raw;
  const BackendContext *ctx = job->ctx;
  const DynIrProgram *ir = job->ir;
  FnCache *fc = job->fc;
  size_t local_hits = 0, local_misses = 0;
  for (;;) {
    size_t start = atomic_fetch_add_explicit(&job->next, 32, memory_order_relaxed);
    if (start >= job->count) break;
    size_t end = start + 32;
    if (end > job->count) end = job->count;
    for (size_t place = start; place < end; ++place) {
      size_t fn_idx = job->functions[place];
      const DynIrFunction *f = &ir->functions[fn_idx];
      FnHash h = fn_hash_init(job->config_key);
      fn_hash_u64(&h, job->fn_sig_h[fn_idx]);
      fn_hash_u64(&h, f->local_count);
      fn_hash_u64(&h, f->nonnull_params);
      bool is_entry = f->is_main || fn_idx == ctx->entry_function;
      fn_hash_u64(&h, ((uint64_t)is_entry) | ((uint64_t)(is_entry && ctx->initializer_symbol) << 1));
      if (is_entry && ctx->trace_table) fn_hash_u64(&h, ctx->trace_header);
      if (f->variadic) {
        uint32_t vloc = (f->variadic_local_id >= f->local_start && f->variadic_local_id < f->local_start + f->local_count)
                            ? (f->variadic_local_id - f->local_start) : UINT32_MAX;
        fn_hash_u64(&h, vloc);
      }
      if ((ctx->debug_mode || ctx->trace_table || ctx->dwarf) && ctx->debug_locations) {
        const char *path = ""; unsigned line = 0, column = 0;
        dyn_location_get(ctx->debug_locations, ctx->debug_source, f->source_offset, &path, &line, &column);
        fn_hash_u64(&h, ctx->dwarf ? (((uint64_t)line << 32) | (uint64_t)column) : (uint64_t)line);
        fn_hash_str(&h, path);
      }
      for (uint32_t p = 0; p < f->param_count && f->param_start + p < ir->param_count; ++p) {
        uint32_t ploc = ir->params[f->param_start + p].local_id;
        uint32_t norm = (ploc >= f->local_start && ploc < f->local_start + f->local_count)
                            ? (ploc - f->local_start) : UINT32_MAX;
        fn_hash_u64(&h, norm);
      }
      for (uint32_t l = 0; l < f->local_count && f->local_start + l < ir->local_count; ++l)
        fn_hash_u64(&h, fn_type_hash_ro(job->th, ir->locals[f->local_start + l].type));

      FnBodyHasher bh = {.ctx = ctx, .ir = ir, .th = job->th, .fn_sig_h = job->fn_sig_h,
                         .global_sig_h = job->global_sig_h, .f = f, .fn_idx = fn_idx,
                         .hash_locs = ctx->debug_mode || ctx->trace_table || ctx->dwarf != NULL,
                         .hash_dwarf = ctx->dwarf != NULL};
      fn_hash_u64(&h, f->body_count);
      for (uint32_t b = 0; b < f->body_count && f->body_start + b < ir->child_count; ++b)
        fn_hash_stmt(&bh, &h, ir->children[f->body_start + b], 0);

      fc->records[place].h1 = h.h1;
      fc->records[place].h2 = h.h2;

      uint64_t off = 0; uint32_t sz = 0;
      if (fn_cache_disk_lookup(fc, h, &off, &sz)) {
        SsaEmitted *restored = fn_cache_restore_emitted(fc, ctx, off, sz);
        if (restored) {
          job->emitted[place] = restored;
          atomic_store_explicit(&job->ready[place], true, memory_order_release);
          fc->records[place].from_mmap = true;
          fc->records[place].mmap_offset = off;
          fc->records[place].payload_size = sz;
          ++local_hits;
          continue;
        }
      }
      ++local_misses;
    }
  }
  atomic_fetch_add_explicit(&job->hits, local_hits, memory_order_relaxed);
  atomic_fetch_add_explicit(&job->misses, local_misses, memory_order_relaxed);
}

FnCache *fn_cache_open(BackendContext *ctx, const DynSource *source, const DynIrProgram *ir,
                              const size_t *functions, size_t count,
                              SsaEmitted **emitted, atomic_bool *ready) {
  if (!count || source->context.no_cache || source->context.runtime_support ||
      ctx->profile_generate ||
      (source->context.optimization && source->context.optimization->profile_use) ||
      ctx->optimization_remarks)
    return NULL;
  static _Atomic(const char *) skip_slot = dyn_env_unread;
  static _Atomic(const char *) no_fc_slot = dyn_env_unread;
  const char *skip = dyn_env_once(&skip_slot, "DYN_SKIP");
  const char *no_fc = dyn_env_once(&no_fc_slot, "DYN_NO_FN_CACHE");
  if ((skip && *skip) || (no_fc && *no_fc && strcmp(no_fc, "0"))) return NULL;

  char root[4000];
  if (!dyn_cache_dir_resolve(root, sizeof(root))) return NULL;
  char dir[4040];
  int dn = snprintf(dir, sizeof(dir), "%s/fn", root);
  if (dn <= 0 || (size_t)dn >= sizeof(dir)) return NULL;
  if (mkdir(dir, 0777) && errno != EEXIST) return NULL;

  uint64_t config_key = fn_cache_config_key(ctx, source, ir);
  FnHash bh = fn_hash_init(config_key);
  /* Share machine-code buckets across workspaces when DWARF source paths are not embedded. */
  if (ctx->dwarf != NULL)
    fn_hash_str(&bh, source->path ? source->path : "");
  uint64_t bucket = bh.h1 ^ bh.h2;

  FnCache *fc = calloc(1, sizeof(*fc));
  if (!fc) return NULL;
  fc->config_key = config_key;
  int pn = snprintf(fc->path, sizeof(fc->path), "%s/%016llx.dynfn", dir, (unsigned long long)bucket);
  if (pn <= 0 || (size_t)pn >= sizeof(fc->path)) { free(fc); return NULL; }

  /* Build symbol reverse & forward maps. */
  fc->sym_desc_count = ctx->runtime_base;
  fc->sym_desc = calloc(fc->sym_desc_count ? fc->sym_desc_count : 1, sizeof(*fc->sym_desc));
  size_t map_need = 2 * (ir->function_count + ir->global_count) + 32;
  size_t map_cap = 64;
  while (map_cap < map_need) map_cap *= 2;
  fc->sym_map = calloc(map_cap, sizeof(*fc->sym_map));
  fc->sym_map_cap = map_cap;
  fc->records = calloc(count, sizeof(*fc->records));
  fc->record_count = count;
  if (!fc->sym_desc || !fc->sym_map || !fc->records) { fn_cache_free(fc); return NULL; }

  if (1 < fc->sym_desc_count) fc->sym_desc[1].kind = FN_SYM_RODATA;
  if (ctx->literals_symbol && ctx->literals_symbol < fc->sym_desc_count)
    fc->sym_desc[ctx->literals_symbol].kind = FN_SYM_LITERALS;
  if (ctx->initializer_symbol && ctx->initializer_symbol < fc->sym_desc_count)
    fc->sym_desc[ctx->initializer_symbol].kind = FN_SYM_INIT;
  if (ctx->initializer_flag_symbol && ctx->initializer_flag_symbol < fc->sym_desc_count)
    fc->sym_desc[ctx->initializer_flag_symbol].kind = FN_SYM_INIT_FLAG;
  if (ctx->dll_entry_symbol && ctx->dll_entry_symbol < fc->sym_desc_count)
    fc->sym_desc[ctx->dll_entry_symbol].kind = FN_SYM_DLL_ENTRY;
  for (size_t i = 0; i < ir->function_count; ++i) {
    unsigned sym = ctx->function_symbols ? ctx->function_symbols[i] : 0;
    if (!sym || sym >= fc->sym_desc_count) continue;
    uint8_t kind = (ctx->function_suffixed && ctx->function_suffixed[i]) ? FN_SYM_FUNC_SUFFIXED : FN_SYM_FUNC;
    const char *nm = function_name(&ir->functions[i]);
    fc->sym_desc[sym] = (FnSymDesc){.kind = kind, .name = nm};
    fn_sym_map_put(fc, kind, nm, sym);
  }
  for (size_t i = 0; i < ir->global_count; ++i) {
    unsigned sym = ctx->global_symbols ? ctx->global_symbols[i] : 0;
    if (!sym || sym >= fc->sym_desc_count) continue;
    const DynIrGlobal *g = &ir->globals[i];
    const char *nm = g->symbol ? g->symbol : (g->foreign && g->link_name ? g->link_name : g->name);
    fc->sym_desc[sym] = (FnSymDesc){.kind = FN_SYM_GLOBAL, .name = nm};
    fn_sym_map_put(fc, FN_SYM_GLOBAL, nm, sym);
  }

  /* Open & mmap existing cache file if present and valid. */
  int fd = open(fc->path, O_RDONLY);
  if (fd >= 0) {
    struct stat st;
    if (fstat(fd, &st) == 0 && st.st_size >= (off_t)sizeof(FnCacheDiskHeader)) {
      void *m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
      if (m != MAP_FAILED) {
        fc->mapped = m;
        fc->mapped_size = (size_t)st.st_size;
        FnCacheDiskHeader hdr;
        memcpy(&hdr, fc->mapped, sizeof(hdr));
        size_t idx_bytes = (size_t)hdr.entry_count * sizeof(FnCacheDiskIndex);
        if (hdr.magic == FN_CACHE_MAGIC && hdr.config_key == config_key &&
            hdr.entry_count > 0 && sizeof(hdr) + idx_bytes <= fc->mapped_size) {
          fc->disk_index = (const FnCacheDiskIndex *)(fc->mapped + sizeof(hdr));
          fc->disk_count = hdr.entry_count;
          size_t hcap = 64;
          while (hcap < (size_t)hdr.entry_count * 2) hcap *= 2;
          fc->disk_hash = malloc(hcap * sizeof(uint32_t));
          if (fc->disk_hash) {
            for (size_t i = 0; i < hcap; ++i) fc->disk_hash[i] = UINT32_MAX;
            fc->disk_hash_cap = hcap;
            size_t mask = hcap - 1;
            for (uint32_t i = 0; i < hdr.entry_count; ++i) {
              size_t slot = (size_t)fc->disk_index[i].h1 & mask;
              while (fc->disk_hash[slot] != UINT32_MAX) slot = (slot + 1) & mask;
              fc->disk_hash[slot] = i;
            }
          }
        }
      }
    }
    close(fd);
  }

  /* Precompute ALL composite type hashes upfront so workers are 100% read-only. */
  FnTypeHasher th = {.ir = ir};
  th.struct_h = calloc(ir->struct_count ? ir->struct_count : 1, sizeof(uint64_t));
  th.struct_state = calloc(ir->struct_count ? ir->struct_count : 1, 1);
  th.enum_h = calloc(ir->enum_count ? ir->enum_count : 1, sizeof(uint64_t));
  th.enum_state = calloc(ir->enum_count ? ir->enum_count : 1, 1);
  th.array_h = calloc(ir->array_count ? ir->array_count : 1, sizeof(uint64_t));
  th.array_state = calloc(ir->array_count ? ir->array_count : 1, 1);
  th.slice_h = calloc(ir->slice_count ? ir->slice_count : 1, sizeof(uint64_t));
  th.slice_state = calloc(ir->slice_count ? ir->slice_count : 1, 1);
  th.ptr_h = calloc(ir->pointer_count ? ir->pointer_count : 1, sizeof(uint64_t));
  th.ptr_state = calloc(ir->pointer_count ? ir->pointer_count : 1, 1);
  th.fnt_h = calloc(ir->fn_type_count ? ir->fn_type_count : 1, sizeof(uint64_t));
  th.fnt_state = calloc(ir->fn_type_count ? ir->fn_type_count : 1, 1);
  uint64_t *fn_sig_h = calloc(ir->function_count ? ir->function_count : 1, sizeof(uint64_t));
  uint64_t *global_sig_h = calloc(ir->global_count ? ir->global_count : 1, sizeof(uint64_t));
  bool alloc_ok = th.struct_h && th.struct_state && th.enum_h && th.enum_state &&
                  th.array_h && th.array_state && th.slice_h && th.slice_state &&
                  th.ptr_h && th.ptr_state && th.fnt_h && th.fnt_state && fn_sig_h && global_sig_h;
  if (alloc_ok) {
    for (size_t i = 0; i < ir->struct_count; ++i) fn_hash_type(&th, (DynType)(DYN_TYPE_STRUCT_BASE + i), 0);
    for (size_t i = 0; i < ir->enum_count; ++i) fn_hash_type(&th, (DynType)(DYN_TYPE_ENUM_BASE + i), 0);
    for (size_t i = 0; i < ir->array_count; ++i) fn_hash_type(&th, (DynType)(DYN_TYPE_ARRAY_BASE + i), 0);
    for (size_t i = 0; i < ir->slice_count; ++i) fn_hash_type(&th, (DynType)(DYN_TYPE_SLICE_BASE + i), 0);
    for (size_t i = 0; i < ir->pointer_count; ++i) fn_hash_type(&th, (DynType)(DYN_TYPE_POINTER_BASE + i), 0);
    for (size_t i = 0; i < ir->fn_type_count; ++i) fn_hash_type(&th, (DynType)(DYN_TYPE_FN_BASE + i), 0);

    for (size_t i = 0; i < ir->function_count; ++i) {
      const DynIrFunction *f = &ir->functions[i];
      FnHash h = fn_hash_init(0x401);
      fn_hash_str(&h, function_name(f));
      fn_hash_u64(&h, fn_type_hash_ro(&th, f->return_type));
      uint64_t fl = ((uint64_t)f->is_main) | ((uint64_t)f->foreign << 1) |
                    ((uint64_t)f->variadic << 2) | ((uint64_t)f->is_public << 3) |
                    ((uint64_t)f->exported << 4) | ((uint64_t)f->linked << 5) |
                    ((uint64_t)f->asm_only << 6) | ((uint64_t)f->asm_ends << 7) |
                    ((uint64_t)f->asm_kept << 8) | ((uint64_t)f->readonly_fn << 9) |
                    ((uint64_t)f->math_intrinsic << 12) |
                    ((uint64_t)(ctx->function_suffixed && ctx->function_suffixed[i]) << 20);
      fn_hash_u64(&h, fl);
      fn_hash_u64(&h, f->alignment);
      if (f->variadic) fn_hash_u64(&h, fn_type_hash_ro(&th, f->variadic_type));
      fn_hash_u64(&h, f->param_count);
      for (uint32_t p = 0; p < f->param_count && f->param_start + p < ir->param_count; ++p)
        fn_hash_u64(&h, fn_type_hash_ro(&th, ir->params[f->param_start + p].type));
      fn_sig_h[i] = h.h1 ^ h.h2;
    }
    for (size_t i = 0; i < ir->global_count; ++i) {
      const DynIrGlobal *g = &ir->globals[i];
      FnHash h = fn_hash_init(0x501);
      const char *nm = g->symbol ? g->symbol : (g->foreign && g->link_name ? g->link_name : g->name);
      fn_hash_str(&h, nm);
      fn_hash_u64(&h, fn_type_hash_ro(&th, g->type));
      uint64_t fl = ((uint64_t)g->is_const) | ((uint64_t)g->foreign << 1) |
                    ((uint64_t)(ctx->global_tls && ctx->global_tls[i]) << 2) |
                    ((uint64_t)(ctx->global_static && ctx->global_static[i]) << 3);
      fn_hash_u64(&h, fl);
      global_sig_h[i] = h.h1 ^ h.h2;
    }
    FnBodyHasher gbh = {.ctx = ctx, .ir = ir, .th = &th, .fn_sig_h = fn_sig_h, .global_sig_h = global_sig_h};
    for (size_t i = 0; i < ir->global_count; ++i) {
      const DynIrGlobal *g = &ir->globals[i];
      if (g->is_const && g->initializer != DYN_NO_EXPR) {
        FnHash h = fn_hash_init(global_sig_h[i]);
        fn_hash_expr(&gbh, &h, g->initializer, 0);
        global_sig_h[i] = h.h1 ^ h.h2;
      }
    }

    FnCacheProbeJob job = {
        .fc = fc, .ctx = ctx, .ir = ir, .th = &th,
        .fn_sig_h = fn_sig_h, .global_sig_h = global_sig_h,
        .functions = functions, .count = count,
        .emitted = emitted, .ready = ready, .config_key = config_key};
    atomic_init(&job.next, 0);
    atomic_init(&job.hits, 0);
    atomic_init(&job.misses, 0);
    unsigned pworkers = count >= 128 ? dyn_pool_online() : 1;
    if (pworkers > 1) dyn_pool_run(fn_cache_probe_worker, &job, pworkers);
    else fn_cache_probe_worker(&job, 0, 1);
    fc->hits = atomic_load_explicit(&job.hits, memory_order_relaxed);
    fc->misses = atomic_load_explicit(&job.misses, memory_order_relaxed);
    fc->active = true;
  }

  free(th.struct_h); free(th.struct_state);
  free(th.enum_h);   free(th.enum_state);
  free(th.array_h);  free(th.array_state);
  free(th.slice_h);  free(th.slice_state);
  free(th.ptr_h);    free(th.ptr_state);
  free(th.fnt_h);    free(th.fnt_state);
  free(fn_sig_h);    free(global_sig_h);
  if (!fc->active) { fn_cache_free(fc); return NULL; }
  return fc;
}
#endif /* !_WIN32 */
