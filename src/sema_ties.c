#include "sema_internal.h"

/* Post-sema interprocedural #tie inference and cross-region escape verification.
   Runs serially in dyn_sema_base after sema_program has resolved all types,
   generic instances, locals, and region depths, and before region lowering.

   Infers:
     - kind 0: #tie(dep)          (param flows into an explicit #tie(dep) callee)
     - kind 1: #tie(return, dep)  (param flows into return / fail value)
     - kind 2: #tie(owner, dep)   (param flows into caller's owner param)
     - kind 3: owner_param mutates a growing region container (`#push`, `#upsert`,
               or map insertion) in the caller's `in region`

   Distinguishes:
     - typed region pointers (`*T`, `[]T`, `str`, `cstr`, `any`, `region`) vs opaque
       FFI `rawptr` handles read out of temporary scratch slices;
     - content ties (reading fields through `*param`) vs address ties (`&local`,
       `buf[..]`, or explicit `#tie` callees such as `thread.spawn`);
     - per-field return summaries for struct-returning functions (`PemBlock`, etc.). */

#define DYN_TIE_FLAG_INFERRED           1u
#define DYN_TIE_FLAG_OWNER_REGION       2u
#define DYN_TIE_FLAG_ADDR_ESCAPE        4u
#define DYN_TIE_FLAG_OWNER_FIELD_REGION 8u
#define DYN_TIE_MAX_FIELDS              48u

static bool tie_is_global_container(DynAstProgram *a, DynExprId id) {
  if (id == DYN_NO_EXPR || id >= a->expression_count) return false;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS && e->left != DYN_NO_EXPR)
    return sema_global_storage(a, e->left);
  return sema_global_storage(a, id);
}

typedef struct {
  uint8_t *struct_rptr; /* a->struct_count: 0=unknown, 1=no, 2=yes */
  uint8_t *enum_rptr;   /* a->enum_count:   0=unknown, 1=no, 2=yes */
} TieTypeCache;

/* Whether `t` contains typed region-allocatable pointers (excludes bare FFI `rawptr`
   handles so opaque C handles stored in scratch arrays do not inherit scratch lifetimes). */
static bool tie_type_has_region_ptrs_cached(DynAstProgram *a, TieTypeCache *tc, DynType t, unsigned depth) {
  if (depth > 64 || t == DYN_TYPE_ERROR || t == DYN_TYPE_VOID) return false;
  if (t < DYN_TYPE_STRUCT_BASE) {
    return t == DYN_TYPE_ANY || t == DYN_TYPE_STRING || t == DYN_TYPE_CSTR || t == DYN_TYPE_REGION;
  }
  if (dyn_type_is_pointer(t) || dyn_type_is_slice(t) || t == DYN_TYPE_ANY ||
      t == DYN_TYPE_STRING || t == DYN_TYPE_CSTR || t == DYN_TYPE_REGION)
    return true;
  if (dyn_type_is_struct(t)) {
    uint32_t sidx = (uint32_t)(t - DYN_TYPE_STRUCT_BASE);
    if (tc && tc->struct_rptr && sidx < a->struct_count) {
      uint8_t c = tc->struct_rptr[sidx];
      if (c != 0) return c == 2;
    }
    DynAstStruct *st = &a->structs[sidx];
    bool res = false;
    for (uint32_t i = 0; i < st->field_count; ++i) {
      if (tie_type_has_region_ptrs_cached(a, tc, a->fields[st->field_start + i].type, depth + 1)) {
        res = true;
        break;
      }
    }
    if (tc && tc->struct_rptr && sidx < a->struct_count && depth == 0)
      tc->struct_rptr[sidx] = res ? 2 : 1;
    return res;
  }
  if (dyn_type_is_array(t))
    return tie_type_has_region_ptrs_cached(a, tc, a->arrays[t - DYN_TYPE_ARRAY_BASE].element, depth + 1);
  if (dyn_type_is_enum(t)) {
    uint32_t eidx = (uint32_t)(t - DYN_TYPE_ENUM_BASE);
    if (tc && tc->enum_rptr && eidx < a->enum_count) {
      uint8_t c = tc->enum_rptr[eidx];
      if (c != 0) return c == 2;
    }
    DynAstEnum *en = &a->enums[eidx];
    bool res = false;
    for (uint32_t i = 0; i < en->variant_count; ++i) {
      DynType pt = a->variants[en->variant_start + i].payload_type;
      if (pt != DYN_TYPE_VOID && tie_type_has_region_ptrs_cached(a, tc, pt, depth + 1)) {
        res = true;
        break;
      }
    }
    if (tc && tc->enum_rptr && eidx < a->enum_count && depth == 0)
      tc->enum_rptr[eidx] = res ? 2 : 1;
    return res;
  }
  return false;
}

static uint32_t tie_non_tls_global_id(DynAstProgram *a, DynExprId id) {
  for (unsigned step = 0; step < 16 && id != DYN_NO_EXPR && id < a->expression_count; ++step) {
    const DynAstExpr *e = &a->expressions[id];
    if (e->kind == DYN_EXPR_GLOBAL && e->integer < a->global_count) {
      return a->globals[e->integer].is_thread_local ? UINT32_MAX : (uint32_t)e->integer;
    }
    if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS) { id = e->left; continue; }
    if (e->kind == DYN_EXPR_FIELD && e->left != DYN_NO_EXPR &&
        !dyn_type_is_pointer(sema_underlying_type(a, a->expressions[e->left].type))) { id = e->left; continue; }
    if (e->kind == DYN_EXPR_INDEX && e->left != DYN_NO_EXPR &&
        dyn_type_is_array(sema_underlying_type(a, a->expressions[e->left].type))) { id = e->left; continue; }
    break;
  }
  return UINT32_MAX;
}

typedef struct {
  uint32_t content;      /* bit k: pointer-bearing value/field from param k */
  uint32_t addr;         /* bit k: address/identity of param k itself (not dereferenced) */
  bool in_region;        /* value allocated in caller's `in region` */
  bool elem_in_region;   /* slice/container elements allocated in caller's `in region` */
} TieVal;

static TieVal tie_val_zero(void) { return (TieVal){0, 0, false, false}; }

static TieVal tie_val_or(TieVal a, TieVal b) {
  return (TieVal){a.content | b.content, a.addr | b.addr,
                  a.in_region || b.in_region, a.elem_in_region || b.elem_in_region};
}

static bool tie_val_eq(TieVal a, TieVal b) {
  return a.content == b.content && a.addr == b.addr &&
         a.in_region == b.in_region && a.elem_in_region == b.elem_in_region;
}

static TieVal tie_val_drop_param(TieVal v, uint32_t k) {
  uint32_t m = ~(1u << k);
  v.content &= m;
  v.addr &= m;
  return v;
}

static bool sema_fn_add_tie(DynAstFn *fn, uint8_t kind, uint8_t own, uint8_t dep, uint8_t flags) {
  for (uint8_t i = 0; i < fn->tie_count; ++i) {
    if (fn->ties[i].kind == kind &&
        (kind == 0 || kind == 1 || fn->ties[i].owner_param == own) &&
        (kind == 3 || fn->ties[i].dep_param == dep)) {
      uint8_t prev = fn->ties[i].flags;
      uint8_t add = (uint8_t)(flags & ~DYN_TIE_FLAG_INFERRED);
      fn->ties[i].flags |= add;
      return fn->ties[i].flags != prev;
    }
  }
  if (fn->tie_count >= 16) return false;
  fn->ties[fn->tie_count].kind = kind;
  fn->ties[fn->tie_count].owner_param = own;
  fn->ties[fn->tie_count].dep_param = dep;
  fn->ties[fn->tie_count].flags = flags;
  ++fn->tie_count;
  return true;
}

typedef struct {
  uint32_t field_off;
  uint8_t field_count;
  bool track_fields;
  bool has_elem_info;
  bool ret_elem_in_region;
} TieRetSummary;

typedef struct {
  TieVal whole;
  uint32_t alias_params;
  uint32_t struct_idx;
  uint32_t field_off;
  uint8_t field_count;
  bool track_fields;
} TieLocal;

typedef struct {
  uint32_t *callee;
  uint32_t *caller;
  uint32_t count;
  uint32_t cap;
  bool oom;
} TieEdgeBuf;

typedef struct {
  DynAstProgram *a;
  TieTypeCache *tc;
  TieEdgeBuf *edges;
  const DynAstFn *fn;
  uint32_t fn_id;
  uint32_t local_start;
  uint32_t local_count;
  TieLocal *locals;
  TieVal *local_fields;
  uint32_t local_field_used;
  TieLocal *if_scratch;
  TieVal *if_field_scratch;
  uint32_t if_scratch_cap;
  uint32_t if_field_cap;
  const TieRetSummary *ret_summaries;
  const TieVal *ret_field_pool;
  TieVal ret_taint;
  bool ret_has_fields;
  uint8_t ret_field_count;
  TieVal ret_fields[DYN_TIE_MAX_FIELDS];
  TieVal global_taint;
  uint32_t g_ids[16];
  TieVal g_vals[16];
  uint8_t g_count;
  uint32_t defer_starts[16];
  uint32_t defer_counts[16];
  uint8_t defer_count;
  TieVal owner_taint[32];
  uint32_t owner_container_reg_mask; /* bit k: param k grows a [..]T / map[K]V in caller's `in region` */
  uint32_t region_depth; /* 0 = none, 1 = caller `in region`, 2+ = nested lexical region */
  uint32_t loop_depth;
  uint32_t taint_seq;
} TieCtx;

static void tie_record_edge(TieEdgeBuf *eb, uint32_t caller_fn, uint32_t callee_fn, uint32_t fn_count) {
  if (!eb || eb->oom || callee_fn >= fn_count) return;
  if (eb->count > 0 && eb->caller[eb->count - 1] == caller_fn &&
      eb->callee[eb->count - 1] == callee_fn)
    return;
  if (eb->count >= eb->cap) {
    uint32_t ncap = eb->cap ? eb->cap * 2 : 512;
    uint32_t *nc = realloc(eb->callee, (size_t)ncap * sizeof(*nc));
    if (!nc) { eb->oom = true; return; }
    eb->callee = nc;
    uint32_t *nr = realloc(eb->caller, (size_t)ncap * sizeof(*nr));
    if (!nr) { eb->oom = true; return; }
    eb->caller = nr;
    eb->cap = ncap;
  }
  eb->callee[eb->count] = callee_fn;
  eb->caller[eb->count] = caller_fn;
  ++eb->count;
}

static DynType tie_unwrap_ok_type(DynAstProgram *a, DynType t) {
  if (sema_type_is_fallible(a, t)) {
    DynType ok = a->enums[t - DYN_TYPE_ENUM_BASE].ok_type;
    if (ok != DYN_TYPE_VOID) return ok;
  }
  return t;
}

static uint32_t tie_struct_for_type(DynAstProgram *a, TieTypeCache *tc, DynType t) {
  t = sema_underlying_type(a, tie_unwrap_ok_type(a, t));
  if (dyn_type_is_pointer(t))
    t = sema_underlying_type(a, a->pointers[t - DYN_TYPE_POINTER_BASE].pointee);
  if (!dyn_type_is_struct(t)) return UINT32_MAX;
  uint32_t idx = (uint32_t)(t - DYN_TYPE_STRUCT_BASE);
  const DynAstStruct *st = &a->structs[idx];
  if (st->is_union || st->is_dyn_array || st->is_map || st->is_map_entry) return UINT32_MAX;
  if (st->field_count == 0 || st->field_count > DYN_TIE_MAX_FIELDS) return UINT32_MAX;
  if (!tie_type_has_region_ptrs_cached(a, tc, t, 0)) return UINT32_MAX;
  return idx;
}

static bool tie_local_idx(const TieCtx *ctx, uint32_t lid, uint32_t *out_idx) {
  if (lid < ctx->local_start || lid >= ctx->local_start + ctx->local_count) return false;
  *out_idx = lid - ctx->local_start;
  return true;
}

static TieVal tie_local_total_taint(const TieCtx *ctx, const TieLocal *tl) {
  TieVal t = tl->whole;
  if (tl->track_fields) {
    const TieVal *fs = &ctx->local_fields[tl->field_off];
    for (uint8_t i = 0; i < tl->field_count; ++i) t = tie_val_or(t, fs[i]);
  }
  return t;
}

static void tie_record_global_write(TieCtx *ctx, uint32_t gid, TieVal v, bool strong) {
  if (gid == UINT32_MAX) return;
  for (uint8_t i = 0; i < ctx->g_count; ++i) {
    if (ctx->g_ids[i] == gid) {
      ctx->g_vals[i] = strong ? v : tie_val_or(ctx->g_vals[i], v);
      return;
    }
  }
  if (ctx->g_count < 16) {
    ctx->g_ids[ctx->g_count] = gid;
    ctx->g_vals[ctx->g_count] = v;
    ++ctx->g_count;
  } else {
    ctx->global_taint = tie_val_or(ctx->global_taint, v);
  }
}

static void tie_walk_block(TieCtx *ctx, uint32_t start, uint32_t count, bool in_branch,
                           TieVal *yield_taint, unsigned depth);

static void tie_flush_globals(TieCtx *ctx) {
  /* Replay registered non-branch defers on a snapshot of g_vals so `defer { g = prev }`
     or `defer { g = nil }` clears temporary global writes before return. */
  TieVal saved_vals[16];
  uint8_t saved_count = ctx->g_count;
  uint32_t saved_ids[16];
  if (saved_count) {
    memcpy(saved_ids, ctx->g_ids, saved_count * sizeof(*saved_ids));
    memcpy(saved_vals, ctx->g_vals, saved_count * sizeof(*saved_vals));
  }
  uint8_t dc = ctx->defer_count;
  ctx->defer_count = 0;
  for (int i = (int)dc - 1; i >= 0; --i) {
    tie_walk_block(ctx, ctx->defer_starts[i], ctx->defer_counts[i], false, NULL, 1);
  }
  for (uint8_t i = 0; i < ctx->g_count; ++i) {
    ctx->global_taint = tie_val_or(ctx->global_taint, ctx->g_vals[i]);
  }
  ctx->defer_count = dc;
  ctx->g_count = saved_count;
  if (saved_count) {
    memcpy(ctx->g_ids, saved_ids, saved_count * sizeof(*saved_ids));
    memcpy(ctx->g_vals, saved_vals, saved_count * sizeof(*saved_vals));
  }
}

static void tie_record_owners(TieCtx *ctx) {
  tie_flush_globals(ctx);
  uint32_t pcount = ctx->fn->param_count < 32 ? ctx->fn->param_count : 32;
  for (uint32_t k = 0; k < pcount; ++k) {
    uint32_t plid = ctx->a->params[ctx->fn->param_start + k].local_id;
    uint32_t idx = 0;
    if (!tie_local_idx(ctx, plid, &idx)) continue;
    TieVal t = tie_val_drop_param(tie_local_total_taint(ctx, &ctx->locals[idx]), k);
    ctx->owner_taint[k] = tie_val_or(ctx->owner_taint[k], t);
  }
}

static void tie_taint_local_whole(TieCtx *ctx, uint32_t lid, TieVal t, bool strong) {
  uint32_t idx = 0;
  if (!tie_local_idx(ctx, lid, &idx)) return;
  TieLocal *tl = &ctx->locals[idx];
  if (strong) {
    if (!tie_val_eq(tl->whole, t)) ++ctx->taint_seq;
    tl->whole = t;
    if (tl->track_fields) {
      memset(&ctx->local_fields[tl->field_off], 0, tl->field_count * sizeof(TieVal));
      ++ctx->taint_seq;
    }
  } else {
    TieVal m = tie_val_or(tl->whole, t);
    if (!tie_val_eq(tl->whole, m)) { tl->whole = m; ++ctx->taint_seq; }
  }
}

static void tie_taint_struct_copy(TieCtx *ctx, uint32_t lid, TieVal rhs_t, bool strong) {
  uint32_t idx = 0;
  if (!tie_local_idx(ctx, lid, &idx)) return;
  TieLocal *tl = &ctx->locals[idx];
  if (tl->track_fields && tl->struct_idx != UINT32_MAX) {
    const DynAstStruct *st = &ctx->a->structs[tl->struct_idx];
    TieVal field_v = {rhs_t.content, rhs_t.addr, false, false};
    TieVal *fs = &ctx->local_fields[tl->field_off];
    if (strong) {
      tl->whole = (TieVal){0, 0, tl->whole.in_region || rhs_t.in_region, tl->whole.elem_in_region || rhs_t.elem_in_region};
    } else {
      tl->whole.in_region = tl->whole.in_region || rhs_t.in_region;
      tl->whole.elem_in_region = tl->whole.elem_in_region || rhs_t.elem_in_region;
    }
    for (uint8_t i = 0; i < tl->field_count && i < st->field_count; ++i) {
      DynType ft = ctx->a->fields[st->field_start + i].type;
      if (tie_type_has_region_ptrs_cached(ctx->a, ctx->tc, ft, 0)) {
        TieVal nv = strong ? field_v : tie_val_or(fs[i], field_v);
        if (!tie_val_eq(fs[i], nv)) { fs[i] = nv; ++ctx->taint_seq; }
      } else if (strong) {
        fs[i] = tie_val_zero();
      }
    }
  } else {
    tie_taint_local_whole(ctx, lid, rhs_t, strong);
  }
}

static void tie_taint_field(TieCtx *ctx, uint32_t lid, uint32_t field_idx, TieVal rhs_t, bool strong) {
  uint32_t idx = 0;
  if (!tie_local_idx(ctx, lid, &idx)) return;
  TieLocal *tl = &ctx->locals[idx];
  if (tl->track_fields && field_idx < tl->field_count) {
    TieVal *fp = &ctx->local_fields[tl->field_off + field_idx];
    TieVal nv = strong ? rhs_t : tie_val_or(*fp, rhs_t);
    if (!tie_val_eq(*fp, nv)) { *fp = nv; ++ctx->taint_seq; }
  } else {
    TieVal nv = tie_val_or(tl->whole, rhs_t);
    if (!tie_val_eq(tl->whole, nv)) { tl->whole = nv; ++ctx->taint_seq; }
  }
}

static uint32_t tie_expr_alias_params(TieCtx *ctx, DynExprId id, unsigned guard) {
  if (id == DYN_NO_EXPR || id >= ctx->a->expression_count || guard > 32) return 0;
  const DynAstExpr *e = &ctx->a->expressions[id];
  if (e->kind == DYN_EXPR_NAME && e->integer < ctx->a->local_count) {
    uint32_t idx = 0;
    if (tie_local_idx(ctx, (uint32_t)e->integer, &idx)) return ctx->locals[idx].alias_params;
    return 0;
  }
  if ((e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS) ||
      e->kind == DYN_EXPR_FIELD || e->kind == DYN_EXPR_INDEX ||
      e->kind == DYN_EXPR_SLICE || e->kind == DYN_EXPR_CONVERT ||
      e->kind == DYN_EXPR_CAST || e->kind == DYN_EXPR_BITCAST ||
      e->kind == DYN_EXPR_TRY || e->kind == DYN_EXPR_CATCH) {
    return tie_expr_alias_params(ctx, e->left, guard + 1);
  }
  return 0;
}

static void tie_walk_block(TieCtx *ctx, uint32_t start, uint32_t count, bool in_branch,
                           TieVal *yield_taint, unsigned depth);
static TieVal tie_eval_expr(TieCtx *ctx, DynExprId id, bool in_branch, unsigned depth);

static DynExprId tie_unwrap_value_expr(const DynAstProgram *a, DynExprId id) {
  for (unsigned g = 0; g < 8 && id != DYN_NO_EXPR && id < a->expression_count; ++g) {
    const DynAstExpr *e = &a->expressions[id];
    if (e->kind == DYN_EXPR_TRY || e->kind == DYN_EXPR_CONVERT) {
      id = e->left;
      continue;
    }
    if (e->kind == DYN_EXPR_CATCH && e->item_count == 0 && e->right == DYN_NO_EXPR) {
      id = e->left;
      continue;
    }
    break;
  }
  return id;
}

static TieVal tie_map_summary_val(const TieVal *sv, const TieVal *arg_t, uint32_t argc,
                                  bool callee_in_region, bool caller_in_region_at_1) {
  TieVal out = {0, 0, sv->in_region && callee_in_region && caller_in_region_at_1,
                sv->elem_in_region && callee_in_region && caller_in_region_at_1};
  uint32_t all = sv->content | sv->addr;
  for (uint32_t p = 0; p < argc && p < 32; ++p) {
    if (!(all & (1u << p))) continue;
    TieVal v = arg_t[p];
    if (!(sv->addr & (1u << p))) v.addr = 0;
    out = tie_val_or(out, v);
  }
  return out;
}

static bool tie_eval_struct_fields(TieCtx *ctx, DynExprId id, bool in_branch,
                                   TieVal *out_fields, uint8_t fcount, unsigned depth) {
  DynAstProgram *a = ctx->a;
  DynExprId raw = tie_unwrap_value_expr(a, id);
  if (raw == DYN_NO_EXPR || raw >= a->expression_count) return false;
  const DynAstExpr *e = &a->expressions[raw];
  if (e->kind == DYN_EXPR_STRUCT) {
    memset(out_fields, 0, fcount * sizeof(*out_fields));
    for (uint32_t fi = 0; fi < e->item_count; ++fi) {
      uint32_t fidx = a->items[e->item_start + fi].field_index;
      if (fidx < fcount)
        out_fields[fidx] = tie_eval_expr(ctx, a->items[e->item_start + fi].expression, in_branch, depth + 1);
    }
    return true;
  }
  if (e->kind == DYN_EXPR_NAME && e->integer < a->local_count) {
    uint32_t idx = 0;
    if (tie_local_idx(ctx, (uint32_t)e->integer, &idx) && ctx->locals[idx].track_fields &&
        ctx->locals[idx].field_count == fcount) {
      const TieVal *fs = &ctx->local_fields[ctx->locals[idx].field_off];
      for (uint8_t fi = 0; fi < fcount; ++fi)
        out_fields[fi] = tie_val_or(ctx->locals[idx].whole, fs[fi]);
      return true;
    }
    return false;
  }
  if (e->kind == DYN_EXPR_CALL && e->integer < a->function_count && ctx->ret_summaries) {
    const TieRetSummary *rs = &ctx->ret_summaries[e->integer];
    if (!rs->track_fields || rs->field_count != fcount) return false;
    tie_record_edge(ctx->edges, ctx->fn_id, (uint32_t)e->integer, a->function_count);
    const DynAstFn *callee = &a->functions[e->integer];
    TieVal arg_t[32];
    uint32_t argc = e->item_count < 32 ? e->item_count : 32;
    for (uint32_t i = 0; i < e->item_count; ++i) {
      TieVal at = tie_eval_expr(ctx, a->items[e->item_start + i].expression, in_branch, depth + 1);
      if (i < 32) arg_t[i] = at;
    }
    bool at1 = ctx->fn->in_region && ctx->region_depth == 1;
    const TieVal *rfs = &ctx->ret_field_pool[rs->field_off];
    for (uint8_t fi = 0; fi < fcount; ++fi)
      out_fields[fi] = tie_map_summary_val(&rfs[fi], arg_t, argc, callee->in_region, at1);
    return true;
  }
  if (e->kind == DYN_EXPR_CATCH && e->left != DYN_NO_EXPR) {
    if (!tie_eval_struct_fields(ctx, e->left, in_branch, out_fields, fcount, depth + 1)) return false;
    TieVal fb = tie_val_zero();
    if (e->item_count > 0)
      tie_walk_block(ctx, e->item_start, e->item_count, true, &fb, depth + 1);
    else if (e->right != DYN_NO_EXPR)
      fb = tie_eval_expr(ctx, e->right, true, depth + 1);
    if (fb.content || fb.addr || fb.in_region) {
      for (uint8_t fi = 0; fi < fcount; ++fi)
        out_fields[fi] = tie_val_or(out_fields[fi], fb);
    }
    return true;
  }
  return false;
}

static TieVal tie_eval_expr(TieCtx *ctx, DynExprId id, bool in_branch, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= ctx->a->expression_count || depth > 48) return tie_val_zero();
  DynAstProgram *a = ctx->a;
  const DynAstExpr *e = &a->expressions[id];

  if (e->kind == DYN_EXPR_CLONE) {
    (void)tie_eval_expr(ctx, e->left, in_branch, depth + 1);
    bool at1 = ctx->fn->in_region && ctx->region_depth == 1;
    return (TieVal){0, 0, at1, at1};
  }

  if (e->kind == DYN_EXPR_ALLOC || e->kind == DYN_EXPR_TRY_ALLOC) {
    bool at1 = ctx->fn->in_region && ctx->region_depth == 1;
    TieVal t = {0, 0, at1, e->boolean ? false : at1};
    if (e->boolean && e->right != DYN_NO_EXPR) {
      (void)tie_eval_expr(ctx, e->right, in_branch, depth + 1);
    } else if (!e->boolean && e->left != DYN_NO_EXPR) {
      t = tie_val_or(t, tie_eval_expr(ctx, e->left, in_branch, depth + 1));
    }
    return t;
  }

  if (e->kind == DYN_EXPR_PUSH) {
    TieVal val_t = tie_eval_expr(ctx, e->right, in_branch, depth + 1);
    bool at_caller_reg = ctx->fn->in_region && ctx->region_depth == 1;
    TieVal elem_t = val_t;
    elem_t.elem_in_region = val_t.in_region || val_t.elem_in_region;
    if (at_caller_reg) elem_t.in_region = true;
    uint32_t tloc = sema_expr_root_local(a, e->left);
    uint32_t gid = tie_non_tls_global_id(a, e->left);
    if (gid != UINT32_MAX) {
      tie_record_global_write(ctx, gid, elem_t, false);
    } else if (tloc != UINT32_MAX) {
      tie_taint_local_whole(ctx, tloc, elem_t, false);
      uint32_t aliases = tie_expr_alias_params(ctx, e->left, 0);
      if (at_caller_reg) ctx->owner_container_reg_mask |= aliases;
      for (uint32_t k = 0; k < 32; ++k)
        if (aliases & (1u << k))
          ctx->owner_taint[k] = tie_val_or(ctx->owner_taint[k], tie_val_drop_param(elem_t, k));
    }
    return tie_val_zero();
  }

  if (e->kind == DYN_EXPR_UPSERT) {
    TieVal key_t = tie_eval_expr(ctx, e->right, in_branch, depth + 1);
    TieVal val_t = e->item_count > 0
                       ? tie_eval_expr(ctx, a->items[e->item_start].expression, in_branch, depth + 1)
                       : tie_val_zero();
    DynType kt = e->right != DYN_NO_EXPR ? sema_underlying_type(a, a->expressions[e->right].type) : DYN_TYPE_ERROR;
    if (kt == DYN_TYPE_STRING) key_t = tie_val_zero();
    TieVal add_t = tie_val_or(key_t, val_t);
    add_t.elem_in_region = add_t.in_region || add_t.elem_in_region;
    bool at_caller_reg = ctx->fn->in_region && ctx->region_depth == 1;
    if (at_caller_reg) add_t.in_region = true;
    uint32_t tloc = sema_expr_root_local(a, e->left);
    uint32_t gid = tie_non_tls_global_id(a, e->left);
    if (gid != UINT32_MAX) {
      tie_record_global_write(ctx, gid, add_t, false);
    } else if (tloc != UINT32_MAX) {
      tie_taint_local_whole(ctx, tloc, add_t, false);
      uint32_t aliases = tie_expr_alias_params(ctx, e->left, 0);
      if (at_caller_reg) ctx->owner_container_reg_mask |= aliases;
      for (uint32_t k = 0; k < 32; ++k)
        if (aliases & (1u << k))
          ctx->owner_taint[k] = tie_val_or(ctx->owner_taint[k], tie_val_drop_param(add_t, k));
    }
    return add_t;
  }

  if (e->kind == DYN_EXPR_CALL) {
    TieVal arg_t[32];
    uint32_t argc = e->item_count < 32 ? e->item_count : 32;
    for (uint32_t i = 0; i < e->item_count; ++i) {
      TieVal at = tie_eval_expr(ctx, a->items[e->item_start + i].expression, in_branch, depth + 1);
      if (i < 32) arg_t[i] = at;
    }
    TieVal ret = tie_val_zero();
    if (e->integer < a->function_count) {
      tie_record_edge(ctx->edges, ctx->fn_id, (uint32_t)e->integer, a->function_count);
      const DynAstFn *callee = &a->functions[e->integer];
      bool at_caller_reg = ctx->fn->in_region && ctx->region_depth == 1;
      if (callee->in_region && at_caller_reg) {
        ret.in_region = true;
        if (!ctx->ret_summaries || !ctx->ret_summaries[e->integer].has_elem_info ||
            ctx->ret_summaries[e->integer].ret_elem_in_region)
          ret.elem_in_region = true;
      }
      for (uint8_t ti = 0; ti < callee->tie_count; ++ti) {
        uint8_t kind = callee->ties[ti].kind;
        uint8_t own = callee->ties[ti].owner_param;
        uint8_t dep = callee->ties[ti].dep_param;
        uint8_t flags = callee->ties[ti].flags;
        bool preserves_addr = (flags & DYN_TIE_FLAG_INFERRED) == 0 ||
                              (flags & DYN_TIE_FLAG_ADDR_ESCAPE) != 0;
        if (kind == 0 && dep < argc) {
          TieVal v = arg_t[dep];
          if (!preserves_addr) v.addr = 0;
          ctx->global_taint = tie_val_or(ctx->global_taint, v);
        } else if (kind == 1 && dep < argc) {
          TieVal v = arg_t[dep];
          if (!preserves_addr) v.addr = 0;
          ret = tie_val_or(ret, v);
        } else if (kind == 2 && own < argc && dep < argc) {
          DynExprId own_e = a->items[e->item_start + own].expression;
          TieVal add = arg_t[dep];
          if (!preserves_addr) add.addr = 0;
          bool own_reg = (flags & DYN_TIE_FLAG_OWNER_REGION) && at_caller_reg;
          bool own_field_reg = (flags & DYN_TIE_FLAG_OWNER_FIELD_REGION) && at_caller_reg;
          if (own_reg || own_field_reg) add.in_region = true;
          uint32_t oloc = sema_expr_root_local(a, own_e);
          if (oloc != UINT32_MAX) tie_taint_local_whole(ctx, oloc, add, false);
          uint32_t aliases = tie_expr_alias_params(ctx, own_e, 0);
          if (own_reg) ctx->owner_container_reg_mask |= aliases;
          for (uint32_t k = 0; k < 32; ++k)
            if (aliases & (1u << k))
              ctx->owner_taint[k] = tie_val_or(ctx->owner_taint[k], tie_val_drop_param(add, k));
        } else if (kind == 3 && own < argc) {
          if (at_caller_reg) {
            TieVal reg_only = {0, 0, true, true};
            DynExprId own_e = a->items[e->item_start + own].expression;
            uint32_t oloc = sema_expr_root_local(a, own_e);
            if (oloc != UINT32_MAX) tie_taint_local_whole(ctx, oloc, reg_only, false);
            uint32_t aliases = tie_expr_alias_params(ctx, own_e, 0);
            if (flags & DYN_TIE_FLAG_OWNER_REGION) ctx->owner_container_reg_mask |= aliases;
            for (uint32_t k = 0; k < 32; ++k)
              if (aliases & (1u << k))
                ctx->owner_taint[k] = tie_val_or(ctx->owner_taint[k], reg_only);
          }
        }
      }
    }
    if (e->type == DYN_TYPE_ERROR || !tie_type_has_region_ptrs_cached(a, ctx->tc, e->type, 0)) return tie_val_zero();
    return ret;
  }

  if (e->kind == DYN_EXPR_INDIRECT_CALL) {
    (void)tie_eval_expr(ctx, e->left, in_branch, depth + 1);
    for (uint32_t i = 0; i < e->item_count; ++i)
      (void)tie_eval_expr(ctx, a->items[e->item_start + i].expression, in_branch, depth + 1);
    if (e->type == DYN_TYPE_ERROR || !tie_type_has_region_ptrs_cached(a, ctx->tc, e->type, 0)) return tie_val_zero();
    if (e->integer < a->fn_type_count && a->fn_types[e->integer].in_region &&
        ctx->fn->in_region && ctx->region_depth == 1)
      return (TieVal){0, 0, true, true};
    return tie_val_zero();
  }

  if (e->kind == DYN_EXPR_IF || e->kind == DYN_EXPR_CASE) {
    TieVal yielded = tie_val_zero();
    tie_walk_block(ctx, e->item_start, e->item_count, true, &yielded, depth + 1);
    if (e->type == DYN_TYPE_ERROR || !tie_type_has_region_ptrs_cached(a, ctx->tc, e->type, 0)) return tie_val_zero();
    return yielded;
  }

  if (e->kind == DYN_EXPR_CATCH) {
    TieVal t = tie_eval_expr(ctx, e->left, in_branch, depth + 1);
    if (e->item_count > 0) {
      TieVal yielded = tie_val_zero();
      tie_walk_block(ctx, e->item_start, e->item_count, true, &yielded, depth + 1);
      t = tie_val_or(t, yielded);
    } else if (e->right != DYN_NO_EXPR) {
      t = tie_val_or(t, tie_eval_expr(ctx, e->right, true, depth + 1));
    }
    if (e->type == DYN_TYPE_ERROR || !tie_type_has_region_ptrs_cached(a, ctx->tc, e->type, 0)) return tie_val_zero();
    return t;
  }

  if (e->kind == DYN_EXPR_NAME && e->integer < a->local_count) {
    if (e->type == DYN_TYPE_ERROR || !sema_type_has_pointers(a, e->type, 0)) return tie_val_zero();
    uint32_t idx = 0;
    if (tie_local_idx(ctx, (uint32_t)e->integer, &idx))
      return tie_local_total_taint(ctx, &ctx->locals[idx]);
    return tie_val_zero();
  }

  if (e->kind == DYN_EXPR_FIELD && e->left != DYN_NO_EXPR) {
    const DynAstExpr *base = &a->expressions[e->left];
    TieVal t = tie_eval_expr(ctx, e->left, in_branch, depth + 1);
    if (e->type == DYN_TYPE_ERROR || !tie_type_has_region_ptrs_cached(a, ctx->tc, e->type, 0)) return tie_val_zero();
    if (dyn_type_is_pointer(sema_underlying_type(a, base->type))) {
      t.addr = 0;
    }
    if (base->kind == DYN_EXPR_NAME && base->integer < a->local_count) {
      uint32_t idx = 0;
      if (tie_local_idx(ctx, (uint32_t)base->integer, &idx)) {
        const TieLocal *tl = &ctx->locals[idx];
        if (tl->track_fields && e->integer < tl->field_count) {
          TieVal f = tie_val_or(tl->whole, ctx->local_fields[tl->field_off + e->integer]);
          if (dyn_type_is_pointer(sema_underlying_type(a, base->type))) f.addr = 0;
          return f;
        }
      }
    }
    return t;
  }

  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_DEREF && e->left != DYN_NO_EXPR) {
    TieVal t = tie_eval_expr(ctx, e->left, in_branch, depth + 1);
    if (e->type == DYN_TYPE_ERROR || !tie_type_has_region_ptrs_cached(a, ctx->tc, e->type, 0)) return tie_val_zero();
    t.addr = 0;
    return t;
  }

  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS && e->left != DYN_NO_EXPR) {
    TieVal t = tie_eval_expr(ctx, e->left, in_branch, depth + 1);
    uint32_t aliases = tie_expr_alias_params(ctx, e->left, 0);
    t.addr |= aliases;
    t.content |= aliases;
    return t;
  }

  if (e->kind == DYN_EXPR_STRUCT || e->kind == DYN_EXPR_ARRAY) {
    TieVal t = tie_val_zero();
    for (uint32_t i = 0; i < e->item_count; ++i)
      t = tie_val_or(t, tie_eval_expr(ctx, a->items[e->item_start + i].expression, in_branch, depth + 1));
    if (e->type == DYN_TYPE_ERROR || !sema_type_has_pointers(a, e->type, 0)) return tie_val_zero();
    return t;
  }

  if (e->kind == DYN_EXPR_INDEX || e->kind == DYN_EXPR_SLICE) {
    TieVal t = tie_eval_expr(ctx, e->left, in_branch, depth + 1);
    if (e->right != DYN_NO_EXPR) (void)tie_eval_expr(ctx, e->right, in_branch, depth + 1);
    if (e->kind == DYN_EXPR_SLICE && (DynExprId)e->integer != DYN_NO_EXPR)
      (void)tie_eval_expr(ctx, (DynExprId)e->integer, in_branch, depth + 1);
    if (e->type == DYN_TYPE_ERROR || !tie_type_has_region_ptrs_cached(a, ctx->tc, e->type, 0)) return tie_val_zero();
    if (e->kind == DYN_EXPR_INDEX) {
      t.addr = 0;
      t.in_region = t.elem_in_region;
    }
    return t;
  }

  if (e->kind == DYN_EXPR_CONVERT || e->kind == DYN_EXPR_CAST ||
      e->kind == DYN_EXPR_BITCAST || e->kind == DYN_EXPR_TRY) {
    TieVal t = tie_eval_expr(ctx, e->left, in_branch, depth + 1);
    /* Preserve `*T -> rawptr` conversions/casts so typed pointers cannot hide in rawptr. */
    if (e->type == DYN_TYPE_ERROR || !sema_type_has_pointers(a, e->type, 0)) return tie_val_zero();
    return t;
  }

  (void)tie_eval_expr(ctx, e->left, in_branch, depth + 1);
  if (e->kind != DYN_EXPR_IF && e->kind != DYN_EXPR_CASE)
    (void)tie_eval_expr(ctx, e->right, in_branch, depth + 1);
  if (!dyn_expr_has_block(e) && e->kind != DYN_EXPR_OFFSET) {
    for (uint32_t i = 0; i < e->item_count; ++i)
      (void)tie_eval_expr(ctx, a->items[e->item_start + i].expression, in_branch, depth + 1);
  }
  return tie_val_zero();
}

static void tie_walk_block(TieCtx *ctx, uint32_t start, uint32_t count, bool in_branch,
                           TieVal *yield_taint, unsigned depth) {
  if (depth > 96) return;
  DynAstProgram *a = ctx->a;
  for (uint32_t i = 0; i < count; ++i) {
    const DynAstStmt *st = &a->statements[a->children[start + i]];
    if (st->kind == DYN_STMT_DEFER || st->kind == DYN_STMT_ERRDEFER) {
      if (st->kind == DYN_STMT_DEFER && !in_branch && ctx->defer_count < 16) {
        ctx->defer_starts[ctx->defer_count] = st->body_start;
        ctx->defer_counts[ctx->defer_count] = st->body_count;
        ++ctx->defer_count;
      } else {
        tie_walk_block(ctx, st->body_start, st->body_count, true, NULL, depth + 1);
      }
      continue;
    }
    if (st->kind == DYN_STMT_REGION || st->kind == DYN_STMT_IN) {
      if (st->expression != DYN_NO_EXPR)
        (void)tie_eval_expr(ctx, st->expression, in_branch, depth + 1);
      uint32_t saved_rd = ctx->region_depth;
      if (st->kind == DYN_STMT_REGION) {
        ctx->region_depth = saved_rd + 1;
      } else {
        bool is_caller_ambient = false;
        if (ctx->fn->in_region && st->expression != DYN_NO_EXPR && st->expression < a->expression_count) {
          const DynAstExpr *ie = &a->expressions[st->expression];
          if (ie->kind == DYN_EXPR_NAME && ie->integer < a->local_count &&
              a->locals[ie->integer].region_depth == 1 &&
              a->locals[ie->integer].region_owner == UINT32_MAX) {
            is_caller_ambient = true;
          }
        }
        ctx->region_depth = is_caller_ambient ? 1 : saved_rd + 1;
      }
      tie_walk_block(ctx, st->body_start, st->body_count, in_branch, yield_taint, depth + 1);
      ctx->region_depth = saved_rd;
      continue;
    }
    if (st->kind == DYN_STMT_LOCAL) {
      if (st->expression != DYN_NO_EXPR) {
        uint32_t idx = 0;
        bool tracked = tie_local_idx(ctx, st->local_id, &idx) && ctx->locals[idx].track_fields;
        TieVal fbuf[DYN_TIE_MAX_FIELDS];
        DynExprId init_e = st->expression;
        bool alloc_in_reg = false;
        if (init_e < a->expression_count &&
            (a->expressions[init_e].kind == DYN_EXPR_ALLOC ||
             a->expressions[init_e].kind == DYN_EXPR_TRY_ALLOC) &&
            !a->expressions[init_e].boolean) {
          init_e = a->expressions[init_e].left;
          alloc_in_reg = ctx->fn->in_region && ctx->region_depth == 1;
        }
        if (tracked && tie_eval_struct_fields(ctx, init_e, in_branch, fbuf, ctx->locals[idx].field_count, depth + 1)) {
          TieLocal *tl = &ctx->locals[idx];
          TieVal *fs = &ctx->local_fields[tl->field_off];
          if (!in_branch) {
            tl->whole = (TieVal){0, 0, alloc_in_reg, alloc_in_reg};
            memcpy(fs, fbuf, tl->field_count * sizeof(*fbuf));
          } else {
            tl->whole.in_region = tl->whole.in_region || alloc_in_reg;
            tl->whole.elem_in_region = tl->whole.elem_in_region || alloc_in_reg;
            for (uint8_t fi = 0; fi < tl->field_count; ++fi)
              fs[fi] = tie_val_or(fs[fi], fbuf[fi]);
          }
          ++ctx->taint_seq;
          if (dyn_type_is_pointer(a->locals[st->local_id].type))
            tl->alias_params = tie_expr_alias_params(ctx, st->expression, 0);
        } else {
          TieVal rhs_t = tie_eval_expr(ctx, st->expression, in_branch, depth + 1);
          if (tie_local_idx(ctx, st->local_id, &idx)) {
            tie_taint_local_whole(ctx, st->local_id, rhs_t, !in_branch);
            if (dyn_type_is_pointer(a->locals[st->local_id].type))
              ctx->locals[idx].alias_params = tie_expr_alias_params(ctx, st->expression, 0);
          }
        }
      }
      continue;
    }
    if (st->kind == DYN_STMT_ASSIGN) {
      if (st->target == DYN_NO_EXPR) {
        uint32_t idx = 0;
        if (st->local_id != UINT32_MAX && tie_local_idx(ctx, st->local_id, &idx)) {
          TieLocal *tl = &ctx->locals[idx];
          TieVal fbuf[DYN_TIE_MAX_FIELDS];
          if (tl->track_fields &&
              tie_eval_struct_fields(ctx, st->expression, in_branch, fbuf, tl->field_count, depth + 1)) {
            TieVal *fs = &ctx->local_fields[tl->field_off];
            if (!in_branch) {
              tl->whole = tie_val_zero();
              memcpy(fs, fbuf, tl->field_count * sizeof(*fbuf));
            } else {
              for (uint8_t fi = 0; fi < tl->field_count; ++fi)
                fs[fi] = tie_val_or(fs[fi], fbuf[fi]);
            }
            ++ctx->taint_seq;
          } else {
            TieVal rhs_t = tie_eval_expr(ctx, st->expression, in_branch, depth + 1);
            tie_taint_local_whole(ctx, st->local_id, rhs_t, !in_branch);
          }
          if (dyn_type_is_pointer(a->locals[st->local_id].type)) {
            uint32_t ap = tie_expr_alias_params(ctx, st->expression, 0);
            if (!in_branch) ctx->locals[idx].alias_params = ap;
            else ctx->locals[idx].alias_params |= ap;
          }
        } else {
          (void)tie_eval_expr(ctx, st->expression, in_branch, depth + 1);
        }
        continue;
      }
      TieVal rhs_t = tie_eval_expr(ctx, st->expression, in_branch, depth + 1);
      if (sema_global_storage(a, st->target)) {
        uint32_t gid = tie_non_tls_global_id(a, st->target);
        bool direct_global = a->expressions[st->target].kind == DYN_EXPR_GLOBAL;
        if (gid != UINT32_MAX)
          tie_record_global_write(ctx, gid, rhs_t, !in_branch && direct_global);
        continue;
      }
      const DynAstExpr *te = &a->expressions[st->target];
      bool is_map_set = te->boolean && sema_expr_map_index(a, st->target);
      if (is_map_set) {
        bool at_caller_reg = ctx->fn->in_region && ctx->region_depth == 1;
        TieVal elem_t = rhs_t;
        elem_t.elem_in_region = rhs_t.in_region || rhs_t.elem_in_region;
        if (at_caller_reg) elem_t.in_region = true;
        if (sema_global_storage(a, te->left)) {
          uint32_t gid = tie_non_tls_global_id(a, te->left);
          if (gid != UINT32_MAX) tie_record_global_write(ctx, gid, elem_t, false);
          continue;
        }
        uint32_t mloc = sema_expr_root_local(a, te->left);
        if (mloc != UINT32_MAX) tie_taint_local_whole(ctx, mloc, elem_t, false);
        uint32_t aliases = tie_expr_alias_params(ctx, te->left, 0);
        if (at_caller_reg) ctx->owner_container_reg_mask |= aliases;
        for (uint32_t k = 0; k < 32; ++k)
          if (aliases & (1u << k))
            ctx->owner_taint[k] = tie_val_or(ctx->owner_taint[k], tie_val_drop_param(elem_t, k));
        continue;
      }
      bool handled = false;
      if (te->kind == DYN_EXPR_UNARY && te->op == DYN_OP_DEREF && te->left != DYN_NO_EXPR &&
          a->expressions[te->left].kind == DYN_EXPR_NAME) {
        uint32_t tloc = (uint32_t)a->expressions[te->left].integer;
        uint32_t idx = 0;
        TieVal fbuf[DYN_TIE_MAX_FIELDS];
        if (tie_local_idx(ctx, tloc, &idx) && ctx->locals[idx].track_fields &&
            tie_eval_struct_fields(ctx, st->expression, in_branch, fbuf, ctx->locals[idx].field_count, depth + 1)) {
          TieLocal *tl = &ctx->locals[idx];
          TieVal *fs = &ctx->local_fields[tl->field_off];
          if (!in_branch) {
            tl->whole = (TieVal){0, 0, tl->whole.in_region || rhs_t.in_region,
                                 tl->whole.elem_in_region || rhs_t.elem_in_region};
            memcpy(fs, fbuf, tl->field_count * sizeof(*fbuf));
          } else {
            tl->whole.in_region = tl->whole.in_region || rhs_t.in_region;
            tl->whole.elem_in_region = tl->whole.elem_in_region || rhs_t.elem_in_region;
            for (uint8_t fi = 0; fi < tl->field_count; ++fi)
              fs[fi] = tie_val_or(fs[fi], fbuf[fi]);
          }
          ++ctx->taint_seq;
          handled = true;
        } else {
          tie_taint_struct_copy(ctx, tloc, rhs_t, !in_branch);
          handled = true;
        }
      } else if (te->kind == DYN_EXPR_FIELD && te->left != DYN_NO_EXPR &&
                 a->expressions[te->left].kind == DYN_EXPR_NAME) {
        uint32_t tloc = (uint32_t)a->expressions[te->left].integer;
        tie_taint_field(ctx, tloc, (uint32_t)te->integer, rhs_t, !in_branch);
        handled = true;
      }
      if (!handled) {
        uint32_t tloc = sema_expr_root_local(a, st->target);
        if (tloc != UINT32_MAX) tie_taint_local_whole(ctx, tloc, rhs_t, false);
      }
      uint32_t root = sema_expr_root_local(a, st->target);
      uint32_t aliases = tie_expr_alias_params(ctx, st->target, 0);
      for (uint32_t k = 0; k < 32 && k < ctx->fn->param_count; ++k) {
        if (!(aliases & (1u << k))) continue;
        if (a->params[ctx->fn->param_start + k].local_id == root) continue;
        ctx->owner_taint[k] = tie_val_or(ctx->owner_taint[k], tie_val_drop_param(rhs_t, k));
      }
      continue;
    }
    if (st->kind == DYN_STMT_RETURN || st->kind == DYN_STMT_FAIL) {
      if (st->expression != DYN_NO_EXPR) {
        TieVal fbuf[DYN_TIE_MAX_FIELDS];
        if (st->kind == DYN_STMT_RETURN && ctx->ret_has_fields &&
            tie_eval_struct_fields(ctx, st->expression, in_branch, fbuf, ctx->ret_field_count, depth + 1)) {
          for (uint8_t fi = 0; fi < ctx->ret_field_count; ++fi) {
            ctx->ret_fields[fi] = tie_val_or(ctx->ret_fields[fi], fbuf[fi]);
            ctx->ret_taint = tie_val_or(ctx->ret_taint, fbuf[fi]);
          }
        } else {
          TieVal rt = tie_eval_expr(ctx, st->expression, in_branch, depth + 1);
          ctx->ret_taint = tie_val_or(ctx->ret_taint, rt);
          if (st->kind == DYN_STMT_RETURN && ctx->ret_has_fields) {
            for (uint8_t fi = 0; fi < ctx->ret_field_count; ++fi)
              ctx->ret_fields[fi] = tie_val_or(ctx->ret_fields[fi], rt);
          }
        }
      }
      tie_record_owners(ctx);
      continue;
    }
    if (st->kind == DYN_STMT_BREAK) {
      if (st->expression != DYN_NO_EXPR) {
        TieVal bt = tie_eval_expr(ctx, st->expression, in_branch, depth + 1);
        if (yield_taint) *yield_taint = tie_val_or(*yield_taint, bt);
      }
      continue;
    }
    if (st->kind == DYN_STMT_EXPR || st->kind == DYN_STMT_PANIC) {
      if (st->expression != DYN_NO_EXPR)
        (void)tie_eval_expr(ctx, st->expression, in_branch, depth + 1);
      continue;
    }
    if (st->kind == DYN_STMT_IF) {
      if (st->expression != DYN_NO_EXPR)
        (void)tie_eval_expr(ctx, st->expression, in_branch, depth + 1);
      if (st->else_count > 0 && !in_branch && depth == 0 && ctx->if_scratch &&
          ctx->local_count <= ctx->if_scratch_cap && ctx->local_field_used <= ctx->if_field_cap) {
        TieLocal *saved = ctx->if_scratch;
        TieLocal *then_out = ctx->if_scratch + ctx->if_scratch_cap;
        TieVal *fsaved = ctx->if_field_scratch;
        TieVal *fthen = ctx->if_field_scratch + ctx->if_field_cap;
        uint32_t fcnt = ctx->local_field_used;
        memcpy(saved, ctx->locals, ctx->local_count * sizeof(*saved));
        if (fcnt) memcpy(fsaved, ctx->local_fields, fcnt * sizeof(*fsaved));
        tie_walk_block(ctx, st->body_start, st->body_count, false, yield_taint, depth + 1);
        memcpy(then_out, ctx->locals, ctx->local_count * sizeof(*then_out));
        if (fcnt) memcpy(fthen, ctx->local_fields, fcnt * sizeof(*fthen));
        memcpy(ctx->locals, saved, ctx->local_count * sizeof(*saved));
        if (fcnt) memcpy(ctx->local_fields, fsaved, fcnt * sizeof(*fsaved));
        tie_walk_block(ctx, st->else_start, st->else_count, false, yield_taint, depth + 1);
        for (uint32_t li = 0; li < ctx->local_count; ++li) {
          ctx->locals[li].whole = tie_val_or(ctx->locals[li].whole, then_out[li].whole);
          ctx->locals[li].alias_params |= then_out[li].alias_params;
        }
        for (uint32_t fi = 0; fi < fcnt; ++fi)
          ctx->local_fields[fi] = tie_val_or(ctx->local_fields[fi], fthen[fi]);
        continue;
      }
      tie_walk_block(ctx, st->body_start, st->body_count, true, yield_taint, depth + 1);
      if (st->else_count > 0)
        tie_walk_block(ctx, st->else_start, st->else_count, true, yield_taint, depth + 1);
      continue;
    }
    if (st->kind == DYN_STMT_FOR) {
      if (st->expression != DYN_NO_EXPR)
        (void)tie_eval_expr(ctx, st->expression, in_branch, depth + 1);
      uint32_t seq_before = ctx->taint_seq;
      ++ctx->loop_depth;
      tie_walk_block(ctx, st->body_start, st->body_count, true, yield_taint, depth + 1);
      if (ctx->loop_depth <= 2 && ctx->taint_seq != seq_before)
        tie_walk_block(ctx, st->body_start, st->body_count, true, yield_taint, depth + 1);
      --ctx->loop_depth;
      continue;
    }
    if (st->kind == DYN_STMT_CASE) {
      if (st->expression != DYN_NO_EXPR)
        (void)tie_eval_expr(ctx, st->expression, in_branch, depth + 1);
      for (uint32_t j = 0; j < st->case_arm_count; ++j)
        tie_walk_block(ctx, a->case_arms[st->case_arm_start + j].body_start,
                       a->case_arms[st->case_arm_start + j].body_count, true, yield_taint, depth + 1);
      continue;
    }
  }
}

static void tie_scan_calls_block(const DynAstProgram *a, uint32_t fn_id, TieEdgeBuf *eb,
                                 uint32_t start, uint32_t count, unsigned depth);

static void tie_scan_calls_expr(const DynAstProgram *a, uint32_t fn_id, TieEdgeBuf *eb,
                                DynExprId id, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 64) return;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_CALL && e->integer < a->function_count)
    tie_record_edge(eb, fn_id, (uint32_t)e->integer, a->function_count);
  if (dyn_expr_has_block(e)) {
    tie_scan_calls_expr(a, fn_id, eb, e->left, depth + 1);
    tie_scan_calls_block(a, fn_id, eb, e->item_start, e->item_count, depth + 1);
    return;
  }
  tie_scan_calls_expr(a, fn_id, eb, e->left, depth + 1);
  if (e->kind != DYN_EXPR_IF && e->kind != DYN_EXPR_CASE)
    tie_scan_calls_expr(a, fn_id, eb, e->right, depth + 1);
  if (e->kind == DYN_EXPR_SLICE && (DynExprId)e->integer != DYN_NO_EXPR)
    tie_scan_calls_expr(a, fn_id, eb, (DynExprId)e->integer, depth + 1);
  if (e->kind != DYN_EXPR_OFFSET) {
    for (uint32_t i = 0; i < e->item_count; ++i)
      tie_scan_calls_expr(a, fn_id, eb, a->items[e->item_start + i].expression, depth + 1);
  }
}

static void tie_scan_calls_block(const DynAstProgram *a, uint32_t fn_id, TieEdgeBuf *eb,
                                 uint32_t start, uint32_t count, unsigned depth) {
  if (depth > 96) return;
  for (uint32_t i = 0; i < count; ++i) {
    const DynAstStmt *st = &a->statements[a->children[start + i]];
    if (st->target != DYN_NO_EXPR) tie_scan_calls_expr(a, fn_id, eb, st->target, depth + 1);
    if (st->expression != DYN_NO_EXPR) tie_scan_calls_expr(a, fn_id, eb, st->expression, depth + 1);
    if (st->kind == DYN_STMT_IF) {
      tie_scan_calls_block(a, fn_id, eb, st->body_start, st->body_count, depth + 1);
      if (st->else_count > 0)
        tie_scan_calls_block(a, fn_id, eb, st->else_start, st->else_count, depth + 1);
    } else if (st->kind == DYN_STMT_FOR || st->kind == DYN_STMT_REGION || st->kind == DYN_STMT_IN ||
               st->kind == DYN_STMT_DEFER || st->kind == DYN_STMT_ERRDEFER) {
      tie_scan_calls_block(a, fn_id, eb, st->body_start, st->body_count, depth + 1);
    } else if (st->kind == DYN_STMT_CASE) {
      for (uint32_t j = 0; j < st->case_arm_count; ++j)
        tie_scan_calls_block(a, fn_id, eb, a->case_arms[st->case_arm_start + j].body_start,
                             a->case_arms[st->case_arm_start + j].body_count, depth + 1);
    }
  }
}

static bool sema_infer_fn_ties_ex(DynAstProgram *a, TieTypeCache *tc, TieEdgeBuf *edges,
                                  uint32_t fn_id, TieRetSummary *ret_summaries,
                                  TieVal *ret_field_pool, TieLocal *locals_buf, TieVal *local_fields,
                                  TieLocal *if_scratch, TieVal *if_field_scratch,
                                  uint32_t if_cap, uint32_t if_fcap,
                                  DynAstFn *tie_out, const TieRetSummary *ret_summaries_in,
                                  const TieVal *ret_field_pool_in) {
  DynAstFn *fn = &a->functions[fn_id];
  if (fn->foreign || fn->interface_only || fn->is_generic || fn->asm_only || fn->body_count == 0)
    return false;
  if (fn->local_count == 0 || fn->local_start + fn->local_count > a->local_count) {
    if (edges) tie_scan_calls_block(a, fn_id, edges, fn->body_start, fn->body_count, 0);
    return false;
  }

  uint32_t pcount = fn->param_count < 32 ? fn->param_count : 32;
  bool any_ptr_param = fn->in_region;
  for (uint32_t k = 0; k < pcount && !any_ptr_param; ++k) {
    DynType pt = a->params[fn->param_start + k].type;
    if (tie_type_has_region_ptrs_cached(a, tc, pt, 0) ||
        dyn_type_is_pointer(sema_underlying_type(a, pt)))
      any_ptr_param = true;
  }
  if (!any_ptr_param) {
    if (edges) tie_scan_calls_block(a, fn_id, edges, fn->body_start, fn->body_count, 0);
    return false;
  }

  memset(locals_buf, 0, fn->local_count * sizeof(*locals_buf));
  uint32_t field_used = 0;
  for (uint32_t i = 0; i < fn->local_count; ++i) {
    uint32_t lid = fn->local_start + i;
    uint32_t sidx = tie_struct_for_type(a, tc, a->locals[lid].type);
    locals_buf[i].struct_idx = sidx;
    if (sidx != UINT32_MAX) {
      uint8_t fc = (uint8_t)a->structs[sidx].field_count;
      locals_buf[i].track_fields = true;
      locals_buf[i].field_count = fc;
      locals_buf[i].field_off = field_used;
      field_used += fc;
    } else {
      locals_buf[i].field_off = UINT32_MAX;
    }
  }
  if (field_used > 0) memset(local_fields, 0, field_used * sizeof(TieVal));

  for (uint32_t k = 0; k < pcount; ++k) {
    DynAstParam *p = &a->params[fn->param_start + k];
    if (p->local_id < fn->local_start || p->local_id >= fn->local_start + fn->local_count) continue;
    uint32_t idx = p->local_id - fn->local_start;
    if (tie_type_has_region_ptrs_cached(a, tc, p->type, 0)) {
      locals_buf[idx].whole.content = (1u << k);
      locals_buf[idx].whole.addr = (1u << k);
    }
    if (dyn_type_is_pointer(sema_underlying_type(a, p->type))) {
      locals_buf[idx].alias_params = (1u << k);
    }
  }

  uint32_t ret_sidx = (ret_summaries && ret_summaries[fn_id].field_off != UINT32_MAX)
                          ? tie_struct_for_type(a, tc, fn->return_type)
                          : UINT32_MAX;
  TieCtx ctx = {
      .a = a,
      .tc = tc,
      .edges = edges,
      .fn = fn,
      .fn_id = fn_id,
      .local_start = fn->local_start,
      .local_count = fn->local_count,
      .locals = locals_buf,
      .local_fields = local_fields,
      .local_field_used = field_used,
      .if_scratch = if_scratch,
      .if_field_scratch = if_field_scratch,
      .if_scratch_cap = if_cap,
      .if_field_cap = if_fcap,
      .ret_summaries = ret_summaries_in,
      .ret_field_pool = ret_field_pool_in,
      .ret_has_fields = ret_sidx != UINT32_MAX,
      .ret_field_count = ret_sidx != UINT32_MAX ? (uint8_t)a->structs[ret_sidx].field_count : 0,
      .region_depth = fn->in_region ? 1 : 0,
  };
  tie_walk_block(&ctx, fn->body_start, fn->body_count, false, NULL, 0);
  tie_record_owners(&ctx);

  bool changed = false;
  if (ret_summaries) {
    TieRetSummary *rs = &ret_summaries[fn_id];
    DynType rt_ok = sema_underlying_type(a, tie_unwrap_ok_type(a, fn->return_type));
    if (fn->in_region && (dyn_type_is_slice(rt_ok) || sema_dyn_array_info(a, rt_ok))) {
      if (!rs->has_elem_info) {
        rs->has_elem_info = true;
        rs->ret_elem_in_region = ctx.ret_taint.elem_in_region;
        changed = true;
      } else if (ctx.ret_taint.elem_in_region && !rs->ret_elem_in_region) {
        rs->ret_elem_in_region = true;
        changed = true;
      }
    }
    if (ctx.ret_has_fields && rs->field_off != UINT32_MAX) {
      if (!rs->track_fields) {
        rs->track_fields = true;
        rs->field_count = ctx.ret_field_count;
        changed = true;
      }
      TieVal *rfs = &ret_field_pool[rs->field_off];
      for (uint8_t fi = 0; fi < ctx.ret_field_count; ++fi) {
        TieVal merged = tie_val_or(rfs[fi], ctx.ret_fields[fi]);
        if (!tie_val_eq(merged, rfs[fi])) {
          rfs[fi] = merged;
          changed = true;
        }
      }
    }
  }

  DynAstFn *dst = tie_out ? tie_out : fn;
  if (tie_out) {
    tie_out->tie_count = fn->tie_count;
    if (fn->tie_count) memcpy(tie_out->ties, fn->ties, fn->tie_count * sizeof(fn->ties[0]));
  }
  for (uint32_t k = 0; k < pcount; ++k) {
    if ((ctx.global_taint.content | ctx.global_taint.addr) & (1u << k)) {
      uint8_t fl = (uint8_t)(DYN_TIE_FLAG_INFERRED |
                             ((ctx.global_taint.addr & (1u << k)) ? DYN_TIE_FLAG_ADDR_ESCAPE : 0));
      changed |= sema_fn_add_tie(dst, 0, 0, (uint8_t)k, fl);
    }
    if ((ctx.ret_taint.content | ctx.ret_taint.addr) & (1u << k)) {
      uint8_t fl = (uint8_t)(DYN_TIE_FLAG_INFERRED |
                             ((ctx.ret_taint.addr & (1u << k)) ? DYN_TIE_FLAG_ADDR_ESCAPE : 0));
      changed |= sema_fn_add_tie(dst, 1, 0, (uint8_t)k, fl);
    }
  }
  for (uint32_t own = 0; own < pcount; ++own) {
    DynType pt = sema_underlying_type(a, a->params[fn->param_start + own].type);
    if (!dyn_type_is_pointer(pt)) continue;
    if (a->pointers[pt - DYN_TYPE_POINTER_BASE].is_const) continue;
    TieVal ot = ctx.owner_taint[own];
    bool grows_container = (ctx.owner_container_reg_mask & (1u << own)) != 0;
    bool writes_field_reg = ot.in_region && !grows_container;
    uint8_t reg_fl = (uint8_t)((grows_container ? DYN_TIE_FLAG_OWNER_REGION : 0) |
                               (writes_field_reg ? DYN_TIE_FLAG_OWNER_FIELD_REGION : 0));
    bool added_dep = false;
    uint32_t deps = ot.content | ot.addr;
    for (uint32_t dep = 0; dep < pcount; ++dep) {
      if (dep == own) continue;
      if (deps & (1u << dep)) {
        uint8_t addr_fl = (ot.addr & (1u << dep)) ? DYN_TIE_FLAG_ADDR_ESCAPE : 0;
        changed |= sema_fn_add_tie(dst, 2, (uint8_t)own, (uint8_t)dep,
                                   (uint8_t)(DYN_TIE_FLAG_INFERRED | reg_fl | addr_fl));
        added_dep = true;
      }
    }
    if ((grows_container || writes_field_reg) && !added_dep) {
      changed |= sema_fn_add_tie(dst, 3, (uint8_t)own, 0,
                                 (uint8_t)(DYN_TIE_FLAG_INFERRED | reg_fl));
    }
  }

  return changed;
}

static bool sema_infer_fn_ties(DynAstProgram *a, TieTypeCache *tc, TieEdgeBuf *edges,
                               uint32_t fn_id, TieRetSummary *ret_summaries,
                               TieVal *ret_field_pool, TieLocal *locals_buf, TieVal *local_fields,
                               TieLocal *if_scratch, TieVal *if_field_scratch,
                               uint32_t if_cap, uint32_t if_fcap) {
  return sema_infer_fn_ties_ex(a, tc, edges, fn_id, ret_summaries, ret_field_pool,
                               locals_buf, local_fields, if_scratch, if_field_scratch,
                               if_cap, if_fcap, NULL, ret_summaries, ret_field_pool);
}

typedef struct {
  uint32_t depth;
  uint32_t owner;
  bool stack;
  bool reassigned;
  bool dangling_region;
  DynExprId init_call;
  uint32_t init_depth;
  uint32_t init_owner;
  uint64_t overwritten_fields;
  uint32_t written_depth;
  uint32_t written_owner;
  bool written_stack;
} PostLocal;

typedef struct {
  TieTypeCache *tc;
  const TieRetSummary *ret_summaries;
  const TieVal *ret_field_pool;
  uint32_t local_start;
  uint32_t local_count;
  PostLocal *locals;
  bool in_branch;
} PostTieCtx;

static bool post_expr_is_dangling(DynAstProgram *a, const PostTieCtx *pctx, DynExprId id) {
  if (!pctx || !pctx->locals || id == DYN_NO_EXPR || id >= a->expression_count) return false;
  uint32_t lid = sema_expr_root_local(a, id);
  if (lid == UINT32_MAX || lid < pctx->local_start || lid >= pctx->local_start + pctx->local_count)
    return false;
  return pctx->locals[lid - pctx->local_start].dangling_region;
}

static bool post_local_is_param(const Sema *sema, const DynAstProgram *a, uint32_t lid) {
  if (lid == UINT32_MAX || sema->current_function >= a->function_count) return false;
  const DynAstFn *cf = &a->functions[sema->current_function];
  for (uint32_t k = 0; k < cf->param_count; ++k)
    if (a->params[cf->param_start + k].local_id == lid) return true;
  return false;
}

static bool tie_struct_has_any_region_field(DynAstProgram *a, DynType t) {
  t = sema_underlying_type(a, t);
  if (dyn_type_is_pointer(t)) t = sema_underlying_type(a, a->pointers[t - DYN_TYPE_POINTER_BASE].pointee);
  if (!dyn_type_is_struct(t)) return false;
  DynAstStruct *st = &a->structs[t - DYN_TYPE_STRUCT_BASE];
  for (uint32_t i = 0; i < st->field_count; ++i) {
    DynType ft = sema_underlying_type(a, a->fields[st->field_start + i].type);
    if (ft == DYN_TYPE_REGION) return true;
    if (dyn_type_is_pointer(ft)) {
      DynType pt = sema_underlying_type(a, a->pointers[ft - DYN_TYPE_POINTER_BASE].pointee);
      if (pt == DYN_TYPE_REGION) return true;
    }
  }
  return false;
}

static void post_expr_region_info(const Sema *sema, DynAstProgram *a, const PostTieCtx *pctx,
                                  DynExprId id, uint32_t *out_depth, uint32_t *out_owner,
                                  bool *out_stack, bool track_stack, unsigned guard) {
  *out_depth = 0;
  *out_owner = UINT32_MAX;
  if (out_stack) *out_stack = false;
  if (id == DYN_NO_EXPR || id >= a->expression_count || guard > 48) return;
  const DynAstExpr *e = &a->expressions[id];
  if (e->type == DYN_TYPE_ERROR || !sema_type_has_pointers(a, e->type, 0)) return;

  if (e->kind == DYN_EXPR_ALLOC || e->kind == DYN_EXPR_TRY_ALLOC || e->kind == DYN_EXPR_CLONE) {
    if (sema->region_depth > 0) {
      *out_depth = sema->region_stack[sema->region_depth - 1].depth;
      *out_owner = sema->region_stack[sema->region_depth - 1].owner_local;
    }
    return;
  }
  if (e->kind == DYN_EXPR_CALL && e->integer < a->function_count) {
    const DynAstFn *callee = &a->functions[e->integer];
    if (callee->in_region && sema->region_depth > 0) {
      *out_depth = sema->region_stack[sema->region_depth - 1].depth;
      *out_owner = sema->region_stack[sema->region_depth - 1].owner_local;
    }
    if (e->thread_local_capture && out_stack) *out_stack = true;
    for (uint8_t ti = 0; ti < callee->tie_count; ++ti) {
      if (callee->ties[ti].kind != 1) continue;
      uint8_t dep = callee->ties[ti].dep_param;
      if (dep >= e->item_count) continue;
      uint8_t fl = callee->ties[ti].flags;
      bool addr_esc = (fl & DYN_TIE_FLAG_INFERRED) == 0 || (fl & DYN_TIE_FLAG_ADDR_ESCAPE) != 0;
      uint32_t dd = 0, do_owner = UINT32_MAX;
      bool ds = false;
      DynExprId dep_e = a->items[e->item_start + dep].expression;
      post_expr_region_info(sema, a, pctx, dep_e,
                            &dd, &do_owner, &ds, addr_esc, guard + 1);
      if (do_owner == UINT32_MAX) {
        uint32_t dl = sema_expr_root_local(a, dep_e);
        if (dl != UINT32_MAX && dl < a->local_count &&
            tie_struct_has_any_region_field(a, a->locals[dl].type))
          do_owner = dl;
      }
      if (dd > *out_depth) { *out_depth = dd; *out_owner = do_owner; }
      else if (*out_owner == UINT32_MAX && do_owner != UINT32_MAX) *out_owner = do_owner;
      if (ds && addr_esc && out_stack) *out_stack = true;
    }
    return;
  }
  if (e->kind == DYN_EXPR_INDIRECT_CALL && e->integer < a->fn_type_count && a->fn_types[e->integer].in_region) {
    if (sema->region_depth > 0) {
      *out_depth = sema->region_stack[sema->region_depth - 1].depth;
      *out_owner = sema->region_stack[sema->region_depth - 1].owner_local;
    }
    return;
  }
  if (e->kind == DYN_EXPR_NAME && e->integer < a->local_count) {
    const DynAstLocal *l = &a->locals[e->integer];
    *out_depth = l->region_depth;
    *out_owner = l->region_depth > 0 ? l->region_owner : UINT32_MAX;
    if (l->thread_local_capture && out_stack) *out_stack = true;
    if (pctx && pctx->locals &&
        e->integer >= pctx->local_start && e->integer < pctx->local_start + pctx->local_count) {
      const PostLocal *pl = &pctx->locals[(uint32_t)e->integer - pctx->local_start];
      if (pl->reassigned) {
        if (pl->depth > *out_depth) {
          *out_depth = pl->depth;
          *out_owner = pl->owner;
        }
        if (out_stack) *out_stack = pl->stack;
        return;
      }
      if (pctx->ret_summaries && pl->overwritten_fields != 0 &&
          pl->init_call != DYN_NO_EXPR && pl->init_call < a->expression_count &&
          a->expressions[pl->init_call].kind == DYN_EXPR_CALL &&
          a->expressions[pl->init_call].integer < a->function_count) {
        const DynAstExpr *ce = &a->expressions[pl->init_call];
        const TieRetSummary *rs = &pctx->ret_summaries[ce->integer];
        if (rs->track_fields && pctx->ret_field_pool && rs->field_off != UINT32_MAX) {
          uint32_t d = pl->written_depth;
          uint32_t o = pl->written_owner;
          bool stk = pl->written_stack;
          const TieVal *rfs = &pctx->ret_field_pool[rs->field_off];
          for (uint8_t fi = 0; fi < rs->field_count && fi < 64; ++fi) {
            if (pl->overwritten_fields & (1ULL << fi)) continue;
            const TieVal *fv = &rfs[fi];
            if (fv->in_region && pl->init_depth > d) {
              d = pl->init_depth;
              o = pl->init_owner;
            }
            uint32_t all = fv->content | fv->addr;
            for (uint32_t p = 0; p < ce->item_count && p < 32; ++p) {
              if (!(all & (1u << p))) continue;
              bool addr_esc = (fv->addr & (1u << p)) != 0;
              uint32_t dd = 0, do_owner = UINT32_MAX;
              bool ds = false;
              post_expr_region_info(sema, a, pctx, a->items[ce->item_start + p].expression,
                                    &dd, &do_owner, &ds, addr_esc, guard + 1);
              if (dd > d) { d = dd; o = do_owner; }
              else if (o == UINT32_MAX && do_owner != UINT32_MAX) o = do_owner;
              if (ds && addr_esc) stk = true;
            }
          }
          if (d > *out_depth) { *out_depth = d; *out_owner = o; }
          if (stk && out_stack) *out_stack = true;
          return;
        }
      }
      if (pl->depth > *out_depth) {
        *out_depth = pl->depth;
        *out_owner = pl->owner;
      }
      if (pl->stack && out_stack) *out_stack = true;
    }
    return;
  }
  if (e->kind == DYN_EXPR_FIELD && e->left != DYN_NO_EXPR) {
    if (!tie_type_has_region_ptrs_cached(a, pctx ? pctx->tc : NULL, e->type, 0)) return;
    DynType bt = a->expressions[e->left].type;
    uint32_t rf = sema_struct_region_field(a, bt);
    if (rf != UINT32_MAX && e->integer != rf) {
      if (sema_global_storage(a, e->left)) return;
      uint32_t owner = sema_expr_root_local(a, e->left);
      for (uint32_t i = sema->region_depth; i > 0; --i) {
        if (owner != UINT32_MAX && sema->region_stack[i - 1].owner_local == owner) {
          *out_depth = sema->region_stack[i - 1].depth;
          *out_owner = owner;
          return;
        }
      }
      if (owner != UINT32_MAX && post_local_is_param(sema, a, owner)) {
        *out_depth = 0;
        *out_owner = owner;
        return;
      }
      *out_depth = sema->block_depth + 1000;
      *out_owner = owner;
      return;
    }
    if (pctx && pctx->ret_summaries && pctx->locals &&
        a->expressions[e->left].kind == DYN_EXPR_NAME) {
      uint32_t lid = (uint32_t)a->expressions[e->left].integer;
      if (lid >= pctx->local_start && lid < pctx->local_start + pctx->local_count) {
        const PostLocal *pl = &pctx->locals[lid - pctx->local_start];
        DynExprId cid = pl->init_call;
        if (cid != DYN_NO_EXPR && cid < a->expression_count &&
            a->expressions[cid].kind == DYN_EXPR_CALL &&
            a->expressions[cid].integer < a->function_count) {
          const DynAstExpr *ce = &a->expressions[cid];
          const TieRetSummary *rs = &pctx->ret_summaries[ce->integer];
          if (rs->track_fields && pctx->ret_field_pool && rs->field_off != UINT32_MAX &&
              e->integer < rs->field_count) {
            const TieVal *fv = &pctx->ret_field_pool[rs->field_off + e->integer];
            if (fv->in_region) {
              *out_depth = pl->init_depth;
              *out_owner = pl->init_owner;
            }
            uint32_t all = fv->content | fv->addr;
            for (uint32_t p = 0; p < ce->item_count && p < 32; ++p) {
              if (!(all & (1u << p))) continue;
              bool addr_esc = (fv->addr & (1u << p)) != 0;
              uint32_t dd = 0, do_owner = UINT32_MAX;
              bool ds = false;
              post_expr_region_info(sema, a, pctx, a->items[ce->item_start + p].expression,
                                    &dd, &do_owner, &ds, track_stack && addr_esc, guard + 1);
              if (dd > *out_depth) { *out_depth = dd; *out_owner = do_owner; }
              else if (*out_owner == UINT32_MAX && do_owner != UINT32_MAX) *out_owner = do_owner;
              if (ds && addr_esc && out_stack) *out_stack = true;
            }
            return;
          }
        }
      }
    }
    bool child_track = track_stack && !dyn_type_is_pointer(sema_underlying_type(a, bt));
    post_expr_region_info(sema, a, pctx, e->left, out_depth, out_owner, out_stack, child_track, guard + 1);
    return;
  }
  if (e->kind == DYN_EXPR_INDEX || e->kind == DYN_EXPR_SLICE ||
      e->kind == DYN_EXPR_CONVERT || e->kind == DYN_EXPR_CAST ||
      e->kind == DYN_EXPR_BITCAST || e->kind == DYN_EXPR_TRY || e->kind == DYN_EXPR_CATCH ||
      (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_DEREF)) {
    if ((e->kind == DYN_EXPR_INDEX || (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_DEREF)) &&
        !tie_type_has_region_ptrs_cached(a, pctx ? pctx->tc : NULL, e->type, 0))
      return;
    if (e->kind == DYN_EXPR_INDEX && pctx && pctx->ret_summaries && pctx->locals &&
        e->left != DYN_NO_EXPR && a->expressions[e->left].kind == DYN_EXPR_NAME) {
      uint32_t lid = (uint32_t)a->expressions[e->left].integer;
      if (lid >= pctx->local_start && lid < pctx->local_start + pctx->local_count) {
        const PostLocal *pl = &pctx->locals[lid - pctx->local_start];
        DynExprId cid = pl->init_call;
        if (!pl->reassigned && cid != DYN_NO_EXPR && cid < a->expression_count &&
            a->expressions[cid].kind == DYN_EXPR_CALL &&
            a->expressions[cid].integer < a->function_count) {
          const DynAstExpr *ce = &a->expressions[cid];
          const TieRetSummary *rs = &pctx->ret_summaries[ce->integer];
          if (rs->has_elem_info && !rs->ret_elem_in_region) {
            const DynAstFn *callee = &a->functions[ce->integer];
            for (uint8_t ti = 0; ti < callee->tie_count; ++ti) {
              if (callee->ties[ti].kind != 1) continue;
              uint8_t dep = callee->ties[ti].dep_param;
              if (dep >= ce->item_count) continue;
              uint8_t fl = callee->ties[ti].flags;
              bool addr_esc = (fl & DYN_TIE_FLAG_INFERRED) == 0 || (fl & DYN_TIE_FLAG_ADDR_ESCAPE) != 0;
              uint32_t dd = 0, do_owner = UINT32_MAX;
              bool ds = false;
              post_expr_region_info(sema, a, pctx, a->items[ce->item_start + dep].expression,
                                    &dd, &do_owner, &ds, track_stack && addr_esc, guard + 1);
              if (dd > *out_depth) { *out_depth = dd; *out_owner = do_owner; }
              else if (*out_owner == UINT32_MAX && do_owner != UINT32_MAX) *out_owner = do_owner;
              if (ds && addr_esc && out_stack) *out_stack = true;
            }
            return;
          }
        }
      }
    }
    bool child_track = track_stack && !(e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_DEREF);
    post_expr_region_info(sema, a, pctx, e->left, out_depth, out_owner, out_stack, child_track, guard + 1);
    return;
  }
  if (e->kind == DYN_EXPR_STRUCT || e->kind == DYN_EXPR_ARRAY) {
    for (uint32_t i = 0; i < e->item_count; ++i) {
      uint32_t d = 0, o = UINT32_MAX;
      bool ds = false;
      post_expr_region_info(sema, a, pctx, a->items[e->item_start + i].expression, &d, &o, &ds, track_stack, guard + 1);
      if (d > *out_depth) { *out_depth = d; *out_owner = o; }
      if (ds && out_stack) *out_stack = true;
    }
    return;
  }
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS && e->left != DYN_NO_EXPR) {
    post_expr_region_info(sema, a, pctx, e->left, out_depth, out_owner, NULL, false, guard + 1);
    if (track_stack && out_stack) {
      uint32_t d = 0, o = UINT32_MAX;
      bool sl = false;
      sema_thread_arg_lifetime(sema, a, id, &d, &o, &sl, 0);
      if (sl) *out_stack = true;
    }
  }
}

static void post_dep_lifetime(const Sema *sema, DynAstProgram *a, const PostTieCtx *pctx,
                              DynExprId dep_e, bool addr_esc, uint32_t *out_d,
                              uint32_t *out_o, bool *out_stack) {
  *out_d = 0;
  *out_o = UINT32_MAX;
  *out_stack = false;
  if (addr_esc) {
    sema_thread_arg_lifetime(sema, a, dep_e, out_d, out_o, out_stack, 0);
  }
  uint32_t pdd = 0, pdo = UINT32_MAX;
  bool pds = false;
  post_expr_region_info(sema, a, pctx, dep_e, &pdd, &pdo, &pds, addr_esc, 0);
  if (pdd > *out_d) { *out_d = pdd; *out_o = pdo; }
  else if (*out_o == UINT32_MAX && pdo != UINT32_MAX) *out_o = pdo;
  if (pds && addr_esc) *out_stack = true;
}

static void post_check_inferred_call(Sema *sema, DynAstProgram *a, const PostTieCtx *pctx,
                                     DynExprId id, const DynSource *s, unsigned *errors) {
  const DynAstExpr *ce = &a->expressions[id];
  if (ce->kind != DYN_EXPR_CALL || ce->integer >= a->function_count) return;
  const DynAstFn *fn = &a->functions[ce->integer];
  if (fn->tie_count == 0) return;

  uint32_t item_start = ce->item_start;
  uint32_t item_count = ce->item_count;
  DynSpan call_span = ce->span;
  bool in_reg = sema->region_depth > 0;
  uint32_t active_d = in_reg ? sema->region_stack[sema->region_depth - 1].depth : 0;
  uint32_t active_o = in_reg ? sema->region_stack[sema->region_depth - 1].owner_local : UINT32_MAX;

  uint8_t checked_owners[16];
  unsigned checked_owner_count = 0;

  for (unsigned ti = 0; ti < fn->tie_count; ++ti) {
    if ((fn->ties[ti].flags & DYN_TIE_FLAG_INFERRED) == 0) continue;
    uint8_t kind = fn->ties[ti].kind;
    uint8_t own_idx = fn->ties[ti].owner_param;
    uint8_t dep_idx = fn->ties[ti].dep_param;
    uint8_t flags = fn->ties[ti].flags;
    bool addr_esc = (flags & DYN_TIE_FLAG_ADDR_ESCAPE) != 0;

    if (kind == 0) {
      if (dep_idx >= item_count) continue;
      DynExprId dep_e = a->items[item_start + dep_idx].expression;
      uint32_t dd = 0, do_owner = UINT32_MAX;
      bool d_stack = false;
      post_dep_lifetime(sema, a, pctx, dep_e, addr_esc,
                        &dd, &do_owner, &d_stack);
      bool failed = false;
      if (d_stack) {
        sema_error_span(call_span, s, errors,
                   "retained argument references local stack storage that does not outlive the call");
        failed = true;
      } else if (dd > 0 && do_owner != UINT32_MAX) {
        sema_error_span(call_span, s, errors,
                   "retained argument borrows from a struct-owned region that may not outlive the call");
        failed = true;
      } else if (dd > 0) {
        sema_error_span(call_span, s, errors,
                   "retained argument escapes its enclosing region");
        failed = true;
      }
      if (failed) sema_emit_tie_note(a, fn, kind, own_idx, dep_idx, true, dep_e, s);
    } else if (kind == 1) {
      if (dep_idx >= item_count) continue;
      DynExprId dep_e = a->items[item_start + dep_idx].expression;
      if (post_expr_is_dangling(a, pctx, dep_e)) {
        sema_error_span(call_span, s, errors,
                   "retained argument references an inner-region allocation whose region has already ended");
        sema_emit_tie_note(a, fn, kind, own_idx, dep_idx, true, dep_e, s);
      }
      if (addr_esc) {
        uint32_t dd = 0, do_owner = UINT32_MAX;
        bool d_stack = false;
        post_dep_lifetime(sema, a, pctx, dep_e, true,
                          &dd, &do_owner, &d_stack);
        if (d_stack) a->expressions[id].thread_local_capture = true;
      }
    } else if ((kind == 2 || kind == 3) && own_idx < item_count) {
      DynExprId own_e = a->items[item_start + own_idx].expression;
      uint32_t scope_loc = sema_expr_root_local(a, own_e);
      uint32_t scope_d = 0;
      uint32_t scope_owner = UINT32_MAX;
      bool scope_is_param = false;
      bool own_is_global = tie_is_global_container(a, own_e);
      if (scope_loc != UINT32_MAX && scope_loc < a->local_count) {
        scope_d = a->locals[scope_loc].depth + 1;
        if (sema->current_function < a->function_count) {
          const DynAstFn *cf = &a->functions[sema->current_function];
          for (uint32_t k = 0; k < cf->param_count; ++k)
            if (a->params[cf->param_start + k].local_id == scope_loc) scope_is_param = true;
        }
        if (scope_is_param) {
          scope_d = a->functions[sema->current_function].in_region ? 1 : 0;
        } else {
          uint32_t rd = a->locals[scope_loc].region_depth;
          if (dyn_type_is_pointer(sema_underlying_type(a, a->locals[scope_loc].type)) &&
              rd > 0 && rd < scope_d)
            scope_d = rd;
          if (rd > 0) scope_owner = a->locals[scope_loc].region_owner;
          if (scope_owner == UINT32_MAX && pctx && pctx->locals &&
              scope_loc >= pctx->local_start && scope_loc < pctx->local_start + pctx->local_count)
            scope_owner = pctx->locals[scope_loc - pctx->local_start].owner;
        }
      }
      bool local_in_active = !scope_is_param && scope_loc != UINT32_MAX &&
                             scope_loc < a->local_count && scope_d >= active_d;
      if ((flags & DYN_TIE_FLAG_OWNER_REGION) && in_reg) {
        bool owner_seen = false;
        for (unsigned oi = 0; oi < checked_owner_count; ++oi)
          if (checked_owners[oi] == own_idx) owner_seen = true;
        if (!owner_seen && checked_owner_count < 16) {
          checked_owners[checked_owner_count++] = own_idx;
          if (own_is_global) {
            sema_error_span(call_span, s, errors,
                       "cannot store region-allocated value into a global");
          } else if (active_o != UINT32_MAX && scope_loc != active_o && scope_owner != active_o) {
            if (!local_in_active) {
              sema_error_span(call_span, s, errors,
                         "cannot retain into an outer owner from inside 'in x.mem'");
            } else if (pctx && pctx->locals &&
                       scope_loc >= pctx->local_start && scope_loc < pctx->local_start + pctx->local_count) {
              PostLocal *pl = &pctx->locals[scope_loc - pctx->local_start];
              pl->init_call = DYN_NO_EXPR;
              pl->overwritten_fields = 0;
              if (active_d > pl->depth || (active_d == pl->depth && pl->owner == UINT32_MAX)) {
                pl->depth = active_d;
                pl->owner = active_o;
              }
            }
          } else if (active_o == UINT32_MAX && scope_d > 0 && active_d > scope_d) {
            sema_error_span(call_span, s, errors,
                       "cannot call retaining function inside a shorter-lived inner region than its owner");
          }
        }
      } else if ((flags & DYN_TIE_FLAG_OWNER_FIELD_REGION) && in_reg) {
        if (own_is_global) {
          sema_error_span(call_span, s, errors,
                     "cannot store region-allocated value into a global");
        } else if (active_o != UINT32_MAX && scope_loc != active_o && scope_owner != active_o) {
          if (!local_in_active) {
            sema_error_span(call_span, s, errors,
                       "cannot retain into an outer owner from inside 'in x.mem'");
          } else if (pctx && pctx->locals &&
                     scope_loc >= pctx->local_start && scope_loc < pctx->local_start + pctx->local_count) {
            PostLocal *pl = &pctx->locals[scope_loc - pctx->local_start];
            pl->init_call = DYN_NO_EXPR;
            pl->overwritten_fields = 0;
            if (active_d > pl->depth || (active_d == pl->depth && pl->owner == UINT32_MAX)) {
              pl->depth = active_d;
              pl->owner = active_o;
            }
          }
        } else if (active_o == UINT32_MAX && scope_is_param && active_d > scope_d) {
          sema_error_span(call_span, s, errors,
                     "cannot store inner-region allocation into a caller's parameter");
        } else if (active_o == UINT32_MAX && scope_d > 0 && active_d > scope_d &&
                   pctx && pctx->locals && scope_loc != UINT32_MAX &&
                   scope_loc >= pctx->local_start && scope_loc < pctx->local_start + pctx->local_count) {
          PostLocal *pl = &pctx->locals[scope_loc - pctx->local_start];
          pl->init_call = DYN_NO_EXPR;
          pl->overwritten_fields = 0;
          if (active_d > pl->depth) {
            pl->depth = active_d;
            pl->owner = active_o;
          }
        }
      }
      if (kind == 2 && dep_idx < item_count) {
        DynExprId dep_e = a->items[item_start + dep_idx].expression;
        uint32_t dd = 0, do_owner = UINT32_MAX;
        bool d_stack = false;
        post_dep_lifetime(sema, a, pctx, dep_e, addr_esc,
                          &dd, &do_owner, &d_stack);
        bool failed = false;
        if (own_is_global) {
          if (d_stack) {
            sema_error_span(call_span, s, errors,
                       "retained argument references local stack storage that does not outlive the call");
            failed = true;
          } else if (dd > 0) {
            sema_error_span(call_span, s, errors,
                       "cannot store region-allocated value into a global");
            failed = true;
          }
        } else if (dd > 0 && do_owner != UINT32_MAX && do_owner != active_o &&
                   do_owner != scope_loc && do_owner != scope_owner) {
          sema_error_span(call_span, s, errors,
                     "retained argument borrows from a struct-owned region that may not outlive its owner");
          failed = true;
        } else if (scope_is_param && d_stack) {
          sema_error_span(call_span, s, errors,
                     "retained argument references function-local storage passed into a caller's owner");
          failed = true;
        } else if (scope_d > 0 && dd > scope_d &&
                   (do_owner == UINT32_MAX || (do_owner != scope_loc && do_owner != scope_owner))) {
          sema_error_span(call_span, s, errors,
                     "retained argument escapes its enclosing region or block into an outer owner");
          failed = true;
        }
        if (failed) sema_emit_tie_note(a, fn, kind, own_idx, dep_idx, true, dep_e, s);
      }
    }
  }
}

static void post_check_container_insert(Sema *sema, DynAstProgram *a, const PostTieCtx *pctx,
                                        DynExprId container_e, DynExprId val_e, DynSpan span,
                                        const char *msg, const DynSource *s, unsigned *errors) {
  uint32_t prev_d = 0, prev_o = UINT32_MAX;
  sema_expr_region_info(sema, a, val_e, &prev_d, &prev_o, 0);
  uint32_t vd = 0, vo = UINT32_MAX;
  post_expr_region_info(sema, a, pctx, val_e, &vd, &vo, NULL, false, 0);
  if (vd <= prev_d && (vd == 0 || vo == prev_o)) return;
  uint32_t src_loc = sema_expr_root_local(a, container_e);
  uint32_t td = 0;
  if (src_loc != UINT32_MAX && src_loc < a->local_count) {
    td = a->locals[src_loc].depth + 1;
    bool is_param = false;
    if (sema->current_function < a->function_count) {
      const DynAstFn *cf = &a->functions[sema->current_function];
      for (uint32_t k = 0; k < cf->param_count; ++k)
        if (a->params[cf->param_start + k].local_id == src_loc) is_param = true;
    }
    if (is_param) td = a->functions[sema->current_function].in_region ? 1 : 0;
  }
  uint32_t active_d = sema->region_depth > 0 ? sema->region_stack[sema->region_depth - 1].depth : 0;
  uint32_t active_o = sema->region_depth > 0 ? sema->region_stack[sema->region_depth - 1].owner_local : UINT32_MAX;
  bool local_in_active = src_loc != UINT32_MAX && src_loc < a->local_count && td >= active_d;
  if (vo != UINT32_MAX && src_loc != vo && !(vo == active_o && local_in_active))
    sema_error_span(span, s, errors, "cannot store value allocated in one entity's region into another container");
  else if (vo == UINT32_MAX && vd > td && td > 0)
    sema_error_span(span, s, errors, msg);
}

static void post_check_block(Sema *sema, DynAstProgram *a, PostTieCtx *pctx,
                             uint32_t start, uint32_t count,
                             const DynSource *s, unsigned *errors, unsigned depth);

static void post_check_expr(Sema *sema, DynAstProgram *a, PostTieCtx *pctx, DynExprId id,
                            const DynSource *s, unsigned *errors, unsigned depth, bool as_lvalue) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 64) return;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_CALL) {
    for (uint32_t i = 0; i < e->item_count; ++i)
      post_check_expr(sema, a, pctx, a->items[e->item_start + i].expression, s, errors, depth + 1, false);
    post_check_inferred_call(sema, a, pctx, id, s, errors);
    return;
  }
  if (e->kind == DYN_EXPR_PUSH) {
    post_check_expr(sema, a, pctx, e->left, s, errors, depth + 1, false);
    post_check_expr(sema, a, pctx, e->right, s, errors, depth + 1, false);
    post_check_container_insert(sema, a, pctx, e->left, e->right, e->span,
                                "#push value escapes its enclosing region into an outer array", s, errors);
    return;
  }
  if (e->kind == DYN_EXPR_UPSERT) {
    post_check_expr(sema, a, pctx, e->left, s, errors, depth + 1, false);
    post_check_expr(sema, a, pctx, e->right, s, errors, depth + 1, false);
    if (e->item_count > 0) {
      DynExprId init_e = a->items[e->item_start].expression;
      post_check_expr(sema, a, pctx, init_e, s, errors, depth + 1, false);
      post_check_container_insert(sema, a, pctx, e->left, init_e, e->span,
                                  "#upsert value escapes its enclosing region into an outer map", s, errors);
    }
    return;
  }
  if (!as_lvalue && e->kind == DYN_EXPR_FIELD && e->left != DYN_NO_EXPR) {
    if (tie_type_has_region_ptrs_cached(a, pctx ? pctx->tc : NULL, e->type, 0) &&
        post_expr_is_dangling(a, pctx, e->left)) {
      sema_error_span(e->span, s, errors,
                 "field references an inner-region allocation whose region has already ended");
    }
  }
  if (!as_lvalue && e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_DEREF && e->left != DYN_NO_EXPR) {
    if (tie_type_has_region_ptrs_cached(a, pctx ? pctx->tc : NULL, e->type, 0) &&
        post_expr_is_dangling(a, pctx, e->left)) {
      sema_error_span(e->span, s, errors,
                 "dereference reads an inner-region allocation whose region has already ended");
    }
  }
  if (dyn_expr_has_block(e)) {
    post_check_expr(sema, a, pctx, e->left, s, errors, depth + 1, false);
    post_check_block(sema, a, pctx, e->item_start, e->item_count, s, errors, depth + 1);
    return;
  }
  post_check_expr(sema, a, pctx, e->left, s, errors, depth + 1, as_lvalue && e->kind == DYN_EXPR_FIELD);
  if (e->kind != DYN_EXPR_IF && e->kind != DYN_EXPR_CASE)
    post_check_expr(sema, a, pctx, e->right, s, errors, depth + 1, false);
  if (e->kind != DYN_EXPR_OFFSET) {
    for (uint32_t i = 0; i < e->item_count; ++i)
      post_check_expr(sema, a, pctx, a->items[e->item_start + i].expression, s, errors, depth + 1, false);
  }
}

static void post_check_block(Sema *sema, DynAstProgram *a, PostTieCtx *pctx,
                             uint32_t start, uint32_t count,
                             const DynSource *s, unsigned *errors, unsigned depth) {
  if (depth > 96) return;
  for (uint32_t i = 0; i < count; ++i) {
    const DynAstStmt *st = &a->statements[a->children[start + i]];
    if (st->kind == DYN_STMT_REGION || st->kind == DYN_STMT_IN) {
      post_check_expr(sema, a, pctx, st->expression, s, errors, depth + 1, false);
      uint32_t rlid = st->local_id;
      bool pushed = false;
      if (rlid < a->local_count && sema->region_depth < 64) {
        sema->region_stack[sema->region_depth].local_id = rlid;
        sema->region_stack[sema->region_depth].depth = a->locals[rlid].region_depth;
        sema->region_stack[sema->region_depth].owner_local = a->locals[rlid].region_owner;
        sema->region_stack[sema->region_depth].is_caller_param = false;
        sema->region_stack[sema->region_depth].is_fixed_buffer = false;
        ++sema->region_depth;
        pushed = true;
      }
      ++sema->block_depth;
      post_check_block(sema, a, pctx, st->body_start, st->body_count, s, errors, depth + 1);
      --sema->block_depth;
      if (pushed) {
        uint32_t exited_d = sema->region_stack[sema->region_depth - 1].depth;
        uint32_t exited_o = sema->region_stack[sema->region_depth - 1].owner_local;
        --sema->region_depth;
        if (st->kind == DYN_STMT_REGION && exited_o == UINT32_MAX && pctx && pctx->locals) {
          for (uint32_t li = 0; li < pctx->local_count; ++li) {
            if (pctx->locals[li].owner == UINT32_MAX && pctx->locals[li].depth >= exited_d)
              pctx->locals[li].dangling_region = true;
          }
        }
      }
      continue;
    }
    if (st->kind == DYN_STMT_LOCAL) {
      if (st->expression != DYN_NO_EXPR) {
        post_check_expr(sema, a, pctx, st->expression, s, errors, depth + 1, false);
        if (st->expression < a->expression_count &&
            tie_type_has_region_ptrs_cached(a, pctx ? pctx->tc : NULL,
                                            a->expressions[st->expression].type, 0)) {
          uint32_t vd = 0, vo = UINT32_MAX;
          bool vs = false;
          post_expr_region_info(sema, a, pctx, st->expression, &vd, &vo, &vs, false, 0);
          if (pctx && pctx->locals &&
              st->local_id >= pctx->local_start && st->local_id < pctx->local_start + pctx->local_count) {
            PostLocal *pl = &pctx->locals[st->local_id - pctx->local_start];
            if (vd > pl->depth) {
              pl->depth = vd;
              pl->owner = vo;
            } else if (pl->owner == UINT32_MAX && vo != UINT32_MAX) {
              pl->owner = vo;
            }
            if (vs) pl->stack = true;
            DynExprId raw = tie_unwrap_value_expr(a, st->expression);
            if (pctx->ret_summaries && raw != DYN_NO_EXPR && raw < a->expression_count &&
                a->expressions[raw].kind == DYN_EXPR_CALL &&
                a->expressions[raw].integer < a->function_count &&
                (pctx->ret_summaries[a->expressions[raw].integer].track_fields ||
                 pctx->ret_summaries[a->expressions[raw].integer].has_elem_info)) {
              pl->init_call = raw;
              pl->init_depth = sema->region_depth > 0 ? sema->region_stack[sema->region_depth - 1].depth : 0;
              pl->init_owner = sema->region_depth > 0 ? sema->region_stack[sema->region_depth - 1].owner_local : UINT32_MAX;
            }
          }
        }
      }
      continue;
    }
    if (st->kind == DYN_STMT_ASSIGN) {
      post_check_expr(sema, a, pctx, st->target, s, errors, depth + 1, st->assignment_op == DYN_OP_NONE);
      post_check_expr(sema, a, pctx, st->expression, s, errors, depth + 1, false);
      if (st->target == DYN_NO_EXPR &&
          (st->local_id == UINT32_MAX ||
           (st->local_id < a->local_count && sema_discard_name(a->locals[st->local_id].name, s)))) {
        continue;
      }
      if (st->target != DYN_NO_EXPR && a->expressions[st->target].boolean &&
          sema_expr_map_index(a, st->target)) {
        post_check_container_insert(sema, a, pctx, a->expressions[st->target].left, st->expression,
                                    st->span, "map value escapes its enclosing region into an outer map",
                                    s, errors);
        continue;
      }
      if (st->expression == DYN_NO_EXPR || st->expression >= a->expression_count ||
          !tie_type_has_region_ptrs_cached(a, pctx ? pctx->tc : NULL,
                                           a->expressions[st->expression].type, 0)) {
        continue;
      }
      uint32_t prev_d = 0, prev_o = UINT32_MAX;
      sema_expr_region_info(sema, a, st->expression, &prev_d, &prev_o, 0);
      uint32_t vd = 0, vo = UINT32_MAX;
      bool vs = false;
      post_expr_region_info(sema, a, pctx, st->expression, &vd, &vo, &vs, false, 0);
      if (st->target == DYN_NO_EXPR && pctx && pctx->locals &&
          st->local_id >= pctx->local_start && st->local_id < pctx->local_start + pctx->local_count) {
        PostLocal *pl = &pctx->locals[st->local_id - pctx->local_start];
        pl->init_call = DYN_NO_EXPR;
        pl->overwritten_fields = 0;
        if (!pctx->in_branch) {
          pl->reassigned = true;
          pl->dangling_region = false;
          if (vd > prev_d || (vd > 0 && vo != UINT32_MAX)) { pl->depth = vd; pl->owner = vo; }
          else { pl->depth = 0; pl->owner = vo; }
          pl->stack = vs;
        } else {
          if (vd > prev_d && vd > pl->depth) { pl->depth = vd; pl->owner = vo; }
          else if (pl->owner == UINT32_MAX && vo != UINT32_MAX) { pl->owner = vo; }
          if (vs) pl->stack = true;
        }
      }
      if (st->target != DYN_NO_EXPR && pctx && pctx->locals &&
          a->expressions[st->target].kind == DYN_EXPR_FIELD &&
          a->expressions[st->target].left != DYN_NO_EXPR &&
          a->expressions[a->expressions[st->target].left].kind == DYN_EXPR_NAME) {
        uint32_t flid = (uint32_t)a->expressions[a->expressions[st->target].left].integer;
        uint64_t fidx = a->expressions[st->target].integer;
        if (flid >= pctx->local_start && flid < pctx->local_start + pctx->local_count && fidx < 64) {
          PostLocal *pl = &pctx->locals[flid - pctx->local_start];
          if (!pctx->in_branch) pl->overwritten_fields |= (1ULL << fidx);
          if (vd > pl->written_depth) {
            pl->written_depth = vd;
            pl->written_owner = vo;
          }
          if (vs) pl->written_stack = true;
        }
      }
      if (vd > prev_d || (vd > 0 && vo != prev_o)) {
        if (st->target != DYN_NO_EXPR && sema_global_storage(a, st->target)) {
          sema_error_span(st->span, s, errors, "cannot store region-allocated value into a global");
        } else {
          uint32_t t_local = st->target != DYN_NO_EXPR ? sema_expr_root_local(a, st->target) : st->local_id;
          uint32_t active_d = sema->region_depth > 0 ? sema->region_stack[sema->region_depth - 1].depth : 0;
          uint32_t active_o = sema->region_depth > 0 ? sema->region_stack[sema->region_depth - 1].owner_local : UINT32_MAX;
          uint32_t td = (t_local != UINT32_MAX && t_local < a->local_count)
                            ? (a->locals[t_local].depth + 1)
                            : 0;
          bool is_param = false;
          if (t_local != UINT32_MAX && sema->current_function < a->function_count) {
            const DynAstFn *cf = &a->functions[sema->current_function];
            for (uint32_t pi = 0; pi < cf->param_count; ++pi)
              if (a->params[cf->param_start + pi].local_id == t_local) is_param = true;
          }
          if (is_param) td = a->functions[sema->current_function].in_region ? 1 : 0;
          bool local_in_active = t_local != UINT32_MAX && t_local < a->local_count && !is_param && td >= active_d;
          bool local_outlived_by_vo = st->target == DYN_NO_EXPR && t_local != UINT32_MAX &&
                                      t_local < a->local_count && !is_param &&
                                      !tie_struct_has_any_region_field(a, a->locals[t_local].type) &&
                                      vo < a->local_count &&
                                      (post_local_is_param(sema, a, vo) ||
                                       a->locals[t_local].depth >= a->locals[vo].depth);
          if (vo != UINT32_MAX && t_local != vo && !(vo == active_o && local_in_active) && !local_outlived_by_vo) {
            sema_error_span(st->span, s, errors,
                       "cannot store value allocated in one entity's region into another target");
          } else if (vo == UINT32_MAX) {
            if (vd > td)
              sema_error_span(st->span, s, errors, "value escapes its enclosing region into an outer target");
          }
        }
      }
      continue;
    }
    if (st->kind == DYN_STMT_RETURN || st->kind == DYN_STMT_FAIL) {
      if (st->expression != DYN_NO_EXPR) {
        bool has_rptr = st->expression < a->expression_count &&
                        tie_type_has_region_ptrs_cached(a, pctx ? pctx->tc : NULL,
                                                        a->expressions[st->expression].type, 0);
        bool prev_tl = has_rptr ? sema_expr_captures_thread_local(a, st->expression, 0) : false;
        uint32_t prev_d = 0, prev_o = UINT32_MAX;
        if (has_rptr) sema_expr_region_info(sema, a, st->expression, &prev_d, &prev_o, 0);
        post_check_expr(sema, a, pctx, st->expression, s, errors, depth + 1, false);
        if (has_rptr) {
          uint32_t vd = 0, vo = UINT32_MAX;
          bool vs = false;
          post_expr_region_info(sema, a, pctx, st->expression, &vd, &vo, &vs, false, 0);
          uint32_t max_ret = a->functions[sema->current_function].in_region ? 1 : 0;
          if (vd > max_ret && prev_d <= max_ret) {
            sema_error_span(st->span, s, errors,
                       st->kind == DYN_STMT_FAIL ? "error value escapes its enclosing region"
                                                 : "value escapes its enclosing region");
            uint32_t loc = sema_expr_root_local(a, st->expression);
            if (loc != UINT32_MAX && loc < a->local_count &&
                a->locals[loc].name.end_byte > a->locals[loc].name.start_byte) {
              char note[256];
              DynSpan lspan = a->locals[loc].name;
              snprintf(note, sizeof(note), "escaping value originates from '%.*s' declared here",
                       (int)(lspan.end_byte - lspan.start_byte), s->text + lspan.start_byte);
              dyn_diagnostic_source("note", s, lspan.start_byte, lspan.end_byte, note);
            }
          } else if (vs && !prev_tl) {
            sema_error_span(st->span, s, errors,
                       "returned value escapes its enclosing scope (captures function-local stack storage)");
          }
        }
      }
      continue;
    }
    if (st->kind == DYN_STMT_EXPR || st->kind == DYN_STMT_BREAK || st->kind == DYN_STMT_PANIC) {
      post_check_expr(sema, a, pctx, st->expression, s, errors, depth + 1, false);
      continue;
    }
    if (st->kind == DYN_STMT_IF) {
      post_check_expr(sema, a, pctx, st->expression, s, errors, depth + 1, false);
      bool prev_br = pctx ? pctx->in_branch : false;
      if (pctx) pctx->in_branch = true;
      ++sema->block_depth;
      post_check_block(sema, a, pctx, st->body_start, st->body_count, s, errors, depth + 1);
      if (st->else_count > 0)
        post_check_block(sema, a, pctx, st->else_start, st->else_count, s, errors, depth + 1);
      --sema->block_depth;
      if (pctx) pctx->in_branch = prev_br;
      continue;
    }
    if (st->kind == DYN_STMT_FOR) {
      post_check_expr(sema, a, pctx, st->expression, s, errors, depth + 1, false);
      bool prev_br = pctx ? pctx->in_branch : false;
      if (pctx) pctx->in_branch = true;
      ++sema->block_depth;
      post_check_block(sema, a, pctx, st->body_start, st->body_count, s, errors, depth + 1);
      --sema->block_depth;
      if (pctx) pctx->in_branch = prev_br;
      continue;
    }
    if (st->kind == DYN_STMT_CASE) {
      post_check_expr(sema, a, pctx, st->expression, s, errors, depth + 1, false);
      bool prev_br = pctx ? pctx->in_branch : false;
      if (pctx) pctx->in_branch = true;
      ++sema->block_depth;
      for (uint32_t j = 0; j < st->case_arm_count; ++j)
        post_check_block(sema, a, pctx, a->case_arms[st->case_arm_start + j].body_start,
                         a->case_arms[st->case_arm_start + j].body_count, s, errors, depth + 1);
      --sema->block_depth;
      if (pctx) pctx->in_branch = prev_br;
      continue;
    }
    if (st->kind == DYN_STMT_DEFER || st->kind == DYN_STMT_ERRDEFER) {
      post_check_block(sema, a, pctx, st->body_start, st->body_count, s, errors, depth + 1);
      continue;
    }
  }
}

#ifndef _WIN32
typedef struct {
  DynAstProgram *a;
  TieTypeCache *tc;
  TieRetSummary *ret_summaries;
  TieVal *ret_field_pool;
  const TieRetSummary *ret_summaries_in;
  const TieVal *ret_field_pool_in;
  const uint8_t *dirty_mask;
  DynAstFn *tie_outs;
  uint8_t *changed;
  TieEdgeBuf worker_edges[16];
  uint32_t fn_count, max_locals, max_local_fields, if_cap, if_fcap;
  atomic_uint next;
  atomic_bool oom;
} TiePass0Wave;

static void tie_pass0_worker(void *raw, unsigned id, unsigned total) {
  (void)total;
  TiePass0Wave *w = raw;
  TieLocal *locals_buf = malloc(w->max_locals * sizeof(*locals_buf));
  TieVal *local_fields = malloc((w->max_local_fields ? w->max_local_fields : 1) * sizeof(*local_fields));
  TieLocal *if_scratch = malloc((size_t)w->if_cap * 2 * sizeof(*if_scratch));
  TieVal *if_field_scratch = malloc((size_t)w->if_fcap * 2 * sizeof(*if_field_scratch));
  if (!locals_buf || !local_fields || !if_scratch || !if_field_scratch) {
    atomic_store(&w->oom, true);
    free(if_field_scratch); free(if_scratch); free(local_fields); free(locals_buf);
    return;
  }
  TieEdgeBuf *eb = w->dirty_mask ? NULL : &w->worker_edges[id];
  for (;;) {
    uint32_t f = atomic_fetch_add(&w->next, 32);
    if (f >= w->fn_count) break;
    uint32_t end = f + 32 < w->fn_count ? f + 32 : w->fn_count;
    for (; f < end; ++f) {
      if (w->dirty_mask && !w->dirty_mask[f]) continue;
      if (sema_infer_fn_ties_ex(w->a, w->tc, eb, f, w->ret_summaries, w->ret_field_pool,
                                locals_buf, local_fields, if_scratch, if_field_scratch,
                                w->if_cap, w->if_fcap, &w->tie_outs[f],
                                w->ret_summaries_in, w->ret_field_pool_in))
        w->changed[f] = 1;
      if (eb && eb->oom) { atomic_store(&w->oom, true); break; }
    }
    if (eb && eb->oom) break;
  }
  free(if_field_scratch);
  free(if_scratch);
  free(local_fields);
  free(locals_buf);
}

static void tie_ignore_diag(const char *severity, const char *path, unsigned line,
                            unsigned column, unsigned end_line, unsigned end_column,
                            const char *message, void *data) {
  (void)severity; (void)path; (void)line; (void)column;
  (void)end_line; (void)end_column; (void)message; (void)data;
}

typedef struct {
  const Sema *base_sema;
  DynAstProgram *a;
  const DynSource *quiet_source;
  TieTypeCache *tc;
  const TieRetSummary *ret_summaries;
  const TieVal *ret_field_pool;
  const uint8_t *cur_dirty;
  uint8_t *failed;
  uint32_t fn_count, max_locals;
  atomic_uint next;
  atomic_bool oom;
} TiePass2Wave;

static void tie_pass2_worker(void *raw, unsigned id, unsigned total) {
  (void)id; (void)total;
  TiePass2Wave *w = raw;
  PostLocal *post_locals = malloc(w->max_locals * sizeof(*post_locals));
  if (!post_locals) { atomic_store(&w->oom, true); return; }
  Sema wsema = *w->base_sema;
  DynAstProgram *a = w->a;
  for (;;) {
    uint32_t f = atomic_fetch_add(&w->next, 32);
    if (f >= w->fn_count) break;
    uint32_t end = f + 32 < w->fn_count ? f + 32 : w->fn_count;
    for (; f < end; ++f) {
      if (!w->cur_dirty[f]) continue;
      const DynAstFn *fn = &a->functions[f];
      if (fn->foreign || fn->interface_only || fn->is_generic || fn->asm_only || fn->body_count == 0)
        continue;
      wsema.current_function = f;
      wsema.block_depth = 0;
      wsema.region_depth = 0;
      if (fn->in_region && fn->region_local_id < a->local_count) {
        wsema.region_stack[0].local_id = fn->region_local_id;
        wsema.region_stack[0].depth = 1;
        wsema.region_stack[0].owner_local = UINT32_MAX;
        wsema.region_stack[0].is_caller_param = true;
        wsema.region_stack[0].is_fixed_buffer = false;
        wsema.region_depth = 1;
      }
      PostTieCtx pctx = {
          .tc = w->tc,
          .ret_summaries = w->ret_summaries,
          .ret_field_pool = w->ret_field_pool,
          .local_start = fn->local_start,
          .local_count = fn->local_count,
          .locals = NULL,
      };
      if (fn->local_count > 0 && fn->local_start + fn->local_count <= a->local_count) {
        pctx.locals = post_locals;
        for (uint32_t li = 0; li < fn->local_count; ++li) {
          post_locals[li] = (PostLocal){
              .owner = UINT32_MAX,
              .init_call = DYN_NO_EXPR,
              .init_owner = UINT32_MAX,
              .written_owner = UINT32_MAX,
          };
        }
      }
      unsigned local_errors = 0;
      post_check_block(&wsema, a, &pctx, fn->body_start, fn->body_count,
                       w->quiet_source, &local_errors, 0);
      if (local_errors) w->failed[f] = 1;
    }
  }
  free(post_locals);
}
#endif

void sema_infer_and_check_ties(Sema *sema, DynAstProgram *a, const DynSource *s,
                                      unsigned *errors) {
  uint32_t fn_count = (uint32_t)a->function_count;
  if (fn_count == 0) return;

  TieTypeCache tc = {
      .struct_rptr = a->struct_count ? calloc(a->struct_count, 1) : NULL,
      .enum_rptr = a->enum_count ? calloc(a->enum_count, 1) : NULL,
  };
  if ((a->struct_count && !tc.struct_rptr) || (a->enum_count && !tc.enum_rptr)) {
    free(tc.struct_rptr);
    free(tc.enum_rptr);
    a->allocation_failed = true;
    sema_error_span((DynSpan){0}, s, errors, "out of memory analyzing region ties");
    return;
  }
  for (uint32_t i = 0; i < a->struct_count; ++i)
    (void)tie_type_has_region_ptrs_cached(a, &tc, DYN_TYPE_STRUCT_BASE + i, 0);
  for (uint32_t i = 0; i < a->enum_count; ++i)
    (void)tie_type_has_region_ptrs_cached(a, &tc, DYN_TYPE_ENUM_BASE + i, 0);

  TieRetSummary *ret_summaries = calloc(fn_count, sizeof(*ret_summaries));
  if (!ret_summaries) {
    free(tc.struct_rptr);
    free(tc.enum_rptr);
    a->allocation_failed = true;
    sema_error_span((DynSpan){0}, s, errors, "out of memory analyzing region ties");
    return;
  }

  uint32_t max_locals = 0;
  uint32_t max_local_fields = 0;
  uint32_t ret_field_total = 0;
  for (uint32_t f = 0; f < fn_count; ++f) {
    ret_summaries[f].field_off = UINT32_MAX;
    const DynAstFn *fn = &a->functions[f];
    if (fn->foreign || fn->interface_only || fn->is_generic || fn->asm_only || fn->body_count == 0)
      continue;
    if (fn->local_count > max_locals) max_locals = fn->local_count;
    if (fn->local_count > 0 && fn->local_start + fn->local_count <= a->local_count) {
      uint32_t lfields = 0;
      for (uint32_t i = 0; i < fn->local_count; ++i) {
        uint32_t sidx = tie_struct_for_type(a, &tc, a->locals[fn->local_start + i].type);
        if (sidx != UINT32_MAX) lfields += a->structs[sidx].field_count;
      }
      if (lfields > max_local_fields) max_local_fields = lfields;
    }
    uint32_t rsidx = tie_struct_for_type(a, &tc, fn->return_type);
    if (rsidx != UINT32_MAX) {
      ret_summaries[f].field_off = ret_field_total;
      ret_field_total += a->structs[rsidx].field_count;
    }
  }
  if (max_locals == 0) {
    free(ret_summaries);
    free(tc.struct_rptr);
    free(tc.enum_rptr);
    return;
  }

  TieVal *ret_field_pool = calloc(ret_field_total ? ret_field_total : 1, sizeof(*ret_field_pool));
  TieLocal *locals_buf = malloc(max_locals * sizeof(*locals_buf));
  TieVal *local_fields = malloc((max_local_fields ? max_local_fields : 1) * sizeof(*local_fields));
  uint32_t if_cap = max_locals <= 128 ? max_locals : 128;
  uint32_t if_fcap = max_local_fields <= 512 ? (max_local_fields ? max_local_fields : 1) : 512;
  TieLocal *if_scratch = malloc((size_t)if_cap * 2 * sizeof(*if_scratch));
  TieVal *if_field_scratch = malloc((size_t)if_fcap * 2 * sizeof(*if_field_scratch));
  uint8_t *changed_iter0 = calloc(fn_count, 1);
  if (!ret_field_pool || !locals_buf || !local_fields || !if_scratch || !if_field_scratch || !changed_iter0) {
    free(changed_iter0);
    free(if_field_scratch);
    free(if_scratch);
    free(local_fields);
    free(locals_buf);
    free(ret_field_pool);
    free(ret_summaries);
    free(tc.struct_rptr);
    free(tc.enum_rptr);
    a->allocation_failed = true;
    sema_error_span((DynSpan){0}, s, errors, "out of memory analyzing region ties");
    return;
  }

  TieEdgeBuf edges = {0};
  bool any_changed0 = false;
#ifndef _WIN32
  unsigned tie_workers = (!s || !s->context.work) && fn_count >= 128 ? dyn_pool_online() : 1;
  if (tie_workers > 16) tie_workers = 16;
  DynAstFn *tie_outs = NULL;
  if (tie_workers > 1) {
    tie_outs = calloc(fn_count, sizeof(*tie_outs));
    if (!tie_outs) {
      edges.oom = true;
    } else {
      TiePass0Wave wave = {
          .a = a, .tc = &tc, .ret_summaries = ret_summaries, .ret_field_pool = ret_field_pool,
          .tie_outs = tie_outs, .changed = changed_iter0,
          .fn_count = fn_count, .max_locals = max_locals, .max_local_fields = max_local_fields,
          .if_cap = if_cap, .if_fcap = if_fcap,
      };
      atomic_init(&wave.next, 0);
      atomic_init(&wave.oom, false);
      dyn_pool_run(tie_pass0_worker, &wave, tie_workers);
      if (atomic_load(&wave.oom)) {
        edges.oom = true;
      } else {
        uint32_t total_edges = 0;
        for (unsigned wi = 0; wi < tie_workers; ++wi) total_edges += wave.worker_edges[wi].count;
        if (total_edges) {
          edges.callee = malloc(total_edges * sizeof(*edges.callee));
          edges.caller = malloc(total_edges * sizeof(*edges.caller));
          if (!edges.callee || !edges.caller) {
            edges.oom = true;
          } else {
            uint32_t off = 0;
            for (unsigned wi = 0; wi < tie_workers; ++wi) {
              uint32_t cnt = wave.worker_edges[wi].count;
              if (!cnt) continue;
              memcpy(edges.callee + off, wave.worker_edges[wi].callee, cnt * sizeof(*edges.callee));
              memcpy(edges.caller + off, wave.worker_edges[wi].caller, cnt * sizeof(*edges.caller));
              off += cnt;
            }
            edges.count = total_edges;
            edges.cap = total_edges;
          }
        }
        for (uint32_t f = 0; f < fn_count; ++f) {
          if (!changed_iter0[f]) continue;
          any_changed0 = true;
          a->functions[f].tie_count = tie_outs[f].tie_count;
          if (tie_outs[f].tie_count)
            memcpy(a->functions[f].ties, tie_outs[f].ties,
                   tie_outs[f].tie_count * sizeof(a->functions[f].ties[0]));
        }
      }
      for (unsigned wi = 0; wi < tie_workers; ++wi) {
        free(wave.worker_edges[wi].callee);
        free(wave.worker_edges[wi].caller);
      }
    }
  } else
#endif
  {
    for (uint32_t f = 0; f < fn_count; ++f) {
      if (sema_infer_fn_ties(a, &tc, &edges, f, ret_summaries, ret_field_pool,
                             locals_buf, local_fields, if_scratch, if_field_scratch,
                             if_cap, if_fcap)) {
        changed_iter0[f] = 1;
        any_changed0 = true;
      }
      if (edges.oom) break;
    }
  }

  /* Build compact CSR reverse call graph (callee -> callers) for dirty worklist + Pass 2 filtering. */
  uint32_t *caller_off = NULL;
  uint32_t *caller_ids = NULL;
  uint8_t *cur_dirty = NULL;
  uint8_t *next_dirty = NULL;
  if (!edges.oom) {
    caller_off = calloc((size_t)fn_count + 1, sizeof(*caller_off));
    caller_ids = malloc((edges.count ? edges.count : 1) * sizeof(*caller_ids));
    cur_dirty = calloc(fn_count, 1);
    next_dirty = calloc(fn_count, 1);
  }
  if (edges.oom || !caller_off || !caller_ids || !cur_dirty || !next_dirty) {
#ifndef _WIN32
    free(tie_outs);
#endif
    free(next_dirty);
    free(cur_dirty);
    free(caller_ids);
    free(caller_off);
    free(edges.callee);
    free(edges.caller);
    free(changed_iter0);
    free(if_field_scratch);
    free(if_scratch);
    free(local_fields);
    free(locals_buf);
    free(ret_field_pool);
    free(ret_summaries);
    free(tc.struct_rptr);
    free(tc.enum_rptr);
    a->allocation_failed = true;
    sema_error_span((DynSpan){0}, s, errors, "out of memory analyzing region ties");
    return;
  }

  for (uint32_t i = 0; i < edges.count; ++i)
    ++caller_off[edges.callee[i] + 1];
  for (uint32_t f = 0; f < fn_count; ++f)
    caller_off[f + 1] += caller_off[f];
  {
    /* Reuse edges.callee as cursor during scatter, then free both edge arrays. */
    uint32_t *cursor = caller_off;
    /* Scatter in two passes using a temporary offset copy or decrementing from end. */
    for (uint32_t i = 0; i < edges.count; ++i) {
      uint32_t ce = edges.callee[i];
      uint32_t cr = edges.caller[i];
      caller_ids[cursor[ce]++] = cr;
    }
    for (uint32_t f = fn_count; f > 0; --f) caller_off[f] = caller_off[f - 1];
    caller_off[0] = 0;
  }
  free(edges.callee);
  free(edges.caller);

  if (any_changed0) {
    for (uint32_t f = 0; f < fn_count; ++f) {
      if (!changed_iter0[f]) continue;
      for (uint32_t e = caller_off[f]; e < caller_off[f + 1]; ++e)
        cur_dirty[caller_ids[e]] = 1;
    }
#ifndef _WIN32
    TieRetSummary *ret_snap = NULL;
    TieVal *field_snap = NULL;
    if (tie_workers > 1 && tie_outs) {
      ret_snap = malloc(fn_count * sizeof(*ret_snap));
      field_snap = malloc((ret_field_total ? ret_field_total : 1) * sizeof(*field_snap));
      if (!ret_snap || !field_snap) { free(ret_snap); free(field_snap); ret_snap = NULL; field_snap = NULL; }
    }
#endif
    for (unsigned iter = 1; iter < 8; ++iter) {
      bool changed = false;
      memset(next_dirty, 0, fn_count);
#ifndef _WIN32
      uint32_t dirty_n = 0;
      if (ret_snap) {
        for (uint32_t f = 0; f < fn_count; ++f) dirty_n += cur_dirty[f] != 0;
      }
      if (ret_snap && dirty_n >= 32) {
        memcpy(ret_snap, ret_summaries, fn_count * sizeof(*ret_snap));
        if (ret_field_total) memcpy(field_snap, ret_field_pool, ret_field_total * sizeof(*field_snap));
        memset(changed_iter0, 0, fn_count);
        TiePass0Wave wave = {
            .a = a, .tc = &tc, .ret_summaries = ret_summaries, .ret_field_pool = ret_field_pool,
            .ret_summaries_in = ret_snap, .ret_field_pool_in = field_snap,
            .dirty_mask = cur_dirty, .tie_outs = tie_outs, .changed = changed_iter0,
            .fn_count = fn_count, .max_locals = max_locals, .max_local_fields = max_local_fields,
            .if_cap = if_cap, .if_fcap = if_fcap,
        };
        atomic_init(&wave.next, 0);
        atomic_init(&wave.oom, false);
        dyn_pool_run(tie_pass0_worker, &wave, tie_workers);
        if (!atomic_load(&wave.oom)) {
          for (uint32_t f = 0; f < fn_count; ++f) {
            if (!changed_iter0[f]) continue;
            changed = true;
            a->functions[f].tie_count = tie_outs[f].tie_count;
            if (tie_outs[f].tie_count)
              memcpy(a->functions[f].ties, tie_outs[f].ties,
                     tie_outs[f].tie_count * sizeof(a->functions[f].ties[0]));
            for (uint32_t e = caller_off[f]; e < caller_off[f + 1]; ++e)
              next_dirty[caller_ids[e]] = 1;
          }
          if (!changed) break;
          uint8_t *tmp = cur_dirty; cur_dirty = next_dirty; next_dirty = tmp;
          continue;
        }
      }
#endif
      for (uint32_t f = 0; f < fn_count; ++f) {
        if (!cur_dirty[f]) continue;
        if (sema_infer_fn_ties(a, &tc, NULL, f, ret_summaries, ret_field_pool,
                               locals_buf, local_fields, if_scratch, if_field_scratch,
                               if_cap, if_fcap)) {
          changed = true;
          for (uint32_t e = caller_off[f]; e < caller_off[f + 1]; ++e)
            next_dirty[caller_ids[e]] = 1;
        }
      }
      if (!changed) break;
      uint8_t *tmp = cur_dirty;
      cur_dirty = next_dirty;
      next_dirty = tmp;
    }
#ifndef _WIN32
    free(ret_snap);
    free(field_snap);
#endif
  }
#ifndef _WIN32
  free(tie_outs);
#endif
  free(changed_iter0);
  free(if_field_scratch);
  free(if_scratch);
  free(local_fields);
  free(locals_buf);

  /* Reuse cur_dirty as `fn_needs_post`: only functions calling a callee with an inferred
     tie or return summary can observe new information beyond sema.c's pass. */
  memset(cur_dirty, 0, fn_count);
  for (uint32_t f = 0; f < fn_count; ++f) {
    const DynAstFn *fn = &a->functions[f];
    bool has_inf = ret_summaries[f].track_fields || ret_summaries[f].has_elem_info;
    for (uint8_t ti = 0; ti < fn->tie_count && !has_inf; ++ti)
      if (fn->ties[ti].flags & DYN_TIE_FLAG_INFERRED) has_inf = true;
    if (!has_inf) continue;
    for (uint32_t e = caller_off[f]; e < caller_off[f + 1]; ++e)
      cur_dirty[caller_ids[e]] = 1;
  }
  free(next_dirty);
  free(caller_ids);
  free(caller_off);

  uint8_t *post_check_mask = cur_dirty;
  uint8_t *post_failed = NULL;
#ifndef _WIN32
  uint32_t dirty_count = 0;
  for (uint32_t f = 0; f < fn_count; ++f) dirty_count += cur_dirty[f] != 0;
  if (tie_workers > 1 && dirty_count >= 64) {
    post_failed = calloc(fn_count, 1);
    if (post_failed) {
      DynSource quiet_source = *s;
      quiet_source.context.diagnostic = tie_ignore_diag;
      TiePass2Wave p2 = {
          .base_sema = sema, .a = a, .quiet_source = &quiet_source, .tc = &tc,
          .ret_summaries = ret_summaries, .ret_field_pool = ret_field_pool,
          .cur_dirty = cur_dirty, .failed = post_failed,
          .fn_count = fn_count, .max_locals = max_locals,
      };
      atomic_init(&p2.next, 0);
      atomic_init(&p2.oom, false);
      dyn_pool_run(tie_pass2_worker, &p2, tie_workers);
      if (!atomic_load(&p2.oom)) post_check_mask = post_failed;
    }
  }
#endif

  PostLocal *post_locals = NULL;
  bool any_post_serial = false;
  for (uint32_t f = 0; f < fn_count; ++f)
    if (post_check_mask[f]) { any_post_serial = true; break; }
  if (any_post_serial) {
    post_locals = malloc(max_locals * sizeof(*post_locals));
    if (!post_locals) {
      free(post_failed);
      free(cur_dirty);
      free(ret_field_pool);
      free(ret_summaries);
      free(tc.struct_rptr);
      free(tc.enum_rptr);
      a->allocation_failed = true;
      sema_error_span((DynSpan){0}, s, errors, "out of memory verifying region ties");
      return;
    }
  }

  for (uint32_t f = 0; f < fn_count; ++f) {
    if (!post_check_mask[f]) continue;
    const DynAstFn *fn = &a->functions[f];
    if (fn->foreign || fn->interface_only || fn->is_generic || fn->asm_only || fn->body_count == 0)
      continue;
    sema->current_function = f;
    sema->block_depth = 0;
    sema->region_depth = 0;
    if (fn->in_region && fn->region_local_id < a->local_count) {
      sema->region_stack[0].local_id = fn->region_local_id;
      sema->region_stack[0].depth = 1;
      sema->region_stack[0].owner_local = UINT32_MAX;
      sema->region_stack[0].is_caller_param = true;
      sema->region_stack[0].is_fixed_buffer = false;
      sema->region_depth = 1;
    }
    PostTieCtx pctx = {
        .tc = &tc,
        .ret_summaries = ret_summaries,
        .ret_field_pool = ret_field_pool,
        .local_start = fn->local_start,
        .local_count = fn->local_count,
        .locals = NULL,
    };
    if (fn->local_count > 0 && fn->local_start + fn->local_count <= a->local_count) {
      pctx.locals = post_locals;
      for (uint32_t li = 0; li < fn->local_count; ++li) {
        post_locals[li] = (PostLocal){
            .owner = UINT32_MAX,
            .init_call = DYN_NO_EXPR,
            .init_owner = UINT32_MAX,
            .written_owner = UINT32_MAX,
        };
      }
    }
    post_check_block(sema, a, &pctx, fn->body_start, fn->body_count, s, errors, 0);
  }
  free(post_failed);
  free(post_locals);
  free(cur_dirty);
  free(ret_field_pool);
  free(ret_summaries);
  free(tc.struct_rptr);
  free(tc.enum_rptr);
  sema->current_function = UINT32_MAX;
  sema->region_depth = 0;
  sema->block_depth = 0;
}

/* ---- Call-site exclusivity check for safe (non-#raw) code ----
   Prevents aliasing a mutable container ([..]T, map[K]V), region, region-owning
   struct, or payload enum with another borrow of the same root at a call site,
   closing indirect reallocation/invalidation UAF without lifetime annotations. */

typedef struct {
  uint8_t root_kind; /* 0=none, 1=local, 2=global */
  uint32_t root_id;
  uint32_t fields[8];
  uint8_t field_count;
  uint8_t index_depth; /* field_count at first [i]/[..], or 255 if none */
  uint8_t arg_idx;
  bool is_mut;
  bool can_invalidate;
  bool direct_invalidator; /* pointee itself is [..]T, map[K]V, region, or payload enum */
  bool owns_region;        /* pointee is or contains a region */
  bool through_dyn;        /* path traverses a [..]T or map[K]V index/slice */
} ExclPath;

typedef struct {
  DynExprId exprs[4];
  uint8_t count;
} ExclLocalBorrows;

typedef struct {
  uint32_t ids[8];
  uint8_t writes[8];
  uint8_t count;
} ExclFnGlobals;

static bool excl_type_is_direct_invalidator(DynAstProgram *a, DynType t) {
  t = sema_underlying_type(a, t);
  if (t == DYN_TYPE_REGION) return true;
  if (dyn_type_is_enum(t)) return a->enums[t - DYN_TYPE_ENUM_BASE].has_payload;
  if (dyn_type_is_struct(t)) {
    const DynAstStruct *st = &a->structs[t - DYN_TYPE_STRUCT_BASE];
    return st->is_dyn_array || st->is_map;
  }
  return false;
}

static bool excl_type_owns_region(DynAstProgram *a, DynType t, unsigned depth) {
  if (depth > 32 || t == DYN_TYPE_ERROR || t == DYN_TYPE_VOID) return false;
  t = sema_underlying_type(a, t);
  if (t == DYN_TYPE_REGION) return true;
  if (dyn_type_is_array(t))
    return excl_type_owns_region(a, a->arrays[t - DYN_TYPE_ARRAY_BASE].element, depth + 1);
  if (dyn_type_is_struct(t)) {
    const DynAstStruct *st = &a->structs[t - DYN_TYPE_STRUCT_BASE];
    for (uint32_t i = 0; i < st->field_count; ++i) {
      if (excl_type_owns_region(a, a->fields[st->field_start + i].type, depth + 1))
        return true;
    }
  }
  return false;
}

static bool excl_type_can_invalidate(DynAstProgram *a, DynType t, unsigned depth) {
  if (depth > 32 || t == DYN_TYPE_ERROR || t == DYN_TYPE_VOID) return false;
  t = sema_underlying_type(a, t);
  if (t == DYN_TYPE_REGION) return true;
  if (dyn_type_is_enum(t))
    return a->enums[t - DYN_TYPE_ENUM_BASE].has_payload;
  if (dyn_type_is_array(t))
    return excl_type_can_invalidate(a, a->arrays[t - DYN_TYPE_ARRAY_BASE].element, depth + 1);
  if (dyn_type_is_struct(t)) {
    const DynAstStruct *st = &a->structs[t - DYN_TYPE_STRUCT_BASE];
    if (st->is_dyn_array || st->is_map) return true;
    for (uint32_t i = 0; i < st->field_count; ++i) {
      if (excl_type_can_invalidate(a, a->fields[st->field_start + i].type, depth + 1))
        return true;
    }
  }
  return false;
}

static bool excl_type_is_borrow(DynAstProgram *a, DynType t) {
  t = sema_underlying_type(a, t);
  return dyn_type_is_pointer(t) || dyn_type_is_slice(t) || t == DYN_TYPE_STRING || t == DYN_TYPE_ANY;
}

static bool excl_extract_path(DynAstProgram *a, const ExclLocalBorrows *local_borrows,
                              uint32_t local_start, uint32_t local_count,
                              DynExprId id, ExclPath *out, bool saw_address, unsigned depth) {
  if (depth > 24 || id == DYN_NO_EXPR || id >= a->expression_count) return false;
  const DynAstExpr *e = &a->expressions[id];
  if (depth == 0) {
    memset(out, 0, sizeof(*out));
    out->index_depth = 255;
    DynType et = sema_underlying_type(a, e->type);
    if (!excl_type_is_borrow(a, et)) return false;
    if (dyn_type_is_pointer(et)) {
      const DynAstPointer *pi = &a->pointers[et - DYN_TYPE_POINTER_BASE];
      out->is_mut = !pi->is_const;
      out->direct_invalidator = excl_type_is_direct_invalidator(a, pi->pointee);
      out->owns_region = excl_type_owns_region(a, pi->pointee, 0);
      if (out->is_mut) out->can_invalidate = excl_type_can_invalidate(a, pi->pointee, 0);
    } else if (dyn_type_is_slice(et)) {
      out->is_mut = !a->slices[et - DYN_TYPE_SLICE_BASE].is_const;
    }
  }
  if (e->kind == DYN_EXPR_NAME) {
    uint32_t lid = (uint32_t)e->integer;
    if (local_borrows && lid >= local_start && lid < local_start + local_count) {
      const ExclLocalBorrows *lb = &local_borrows[lid - local_start];
      if (lb->count > 0 && lb->exprs[0] != DYN_NO_EXPR && lb->exprs[0] != id &&
          excl_type_is_borrow(a, sema_underlying_type(a, e->type))) {
        ExclPath inner;
        memset(&inner, 0, sizeof(inner));
        inner.index_depth = 255;
        if (excl_extract_path(a, local_borrows, local_start, local_count, lb->exprs[0], &inner, saw_address, depth + 1)) {
          out->root_kind = inner.root_kind;
          out->root_id = inner.root_id;
          uint8_t n = inner.field_count;
          if (n > 8) n = 8;
          memcpy(out->fields, inner.fields, n * sizeof(uint32_t));
          out->field_count = n;
          out->index_depth = inner.index_depth;
          if (inner.through_dyn) out->through_dyn = true;
          return true;
        }
      }
    }
    out->root_kind = 1;
    out->root_id = lid;
    return true;
  }
  if (e->kind == DYN_EXPR_GLOBAL) {
    out->root_kind = 2;
    out->root_id = (uint32_t)e->integer;
    return true;
  }
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS)
    return excl_extract_path(a, local_borrows, local_start, local_count, e->left, out, true, depth + 1);
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_DEREF)
    return excl_extract_path(a, local_borrows, local_start, local_count, e->left, out, saw_address, depth + 1);
  if (e->kind == DYN_EXPR_CONVERT || e->kind == DYN_EXPR_CAST)
    return excl_extract_path(a, local_borrows, local_start, local_count, e->left, out, saw_address, depth + 1);
  if (e->kind == DYN_EXPR_SLICE || e->kind == DYN_EXPR_INDEX) {
    bool is_dyn = false;
    if (e->left != DYN_NO_EXPR && e->left < a->expression_count) {
      DynType lt = sema_underlying_type(a, a->expressions[e->left].type);
      if (dyn_type_is_pointer(lt))
        lt = sema_underlying_type(a, a->pointers[lt - DYN_TYPE_POINTER_BASE].pointee);
      if (dyn_type_is_struct(lt)) {
        const DynAstStruct *st = &a->structs[lt - DYN_TYPE_STRUCT_BASE];
        if (st->is_dyn_array || st->is_map) is_dyn = true;
      }
    }
    /* Reading a str/slice/pointer element by value out of [..]T or map[K]V
       copies the header; reallocating the container only invalidates &xs[i]
       (saw_address) or a slice view xs[..] (DYN_EXPR_SLICE). */
    if (e->kind == DYN_EXPR_INDEX && !saw_address && !sema_type_has_region_drop(a, e->type, 0))
      return false;
    if (is_dyn) out->through_dyn = true;
    if (!excl_extract_path(a, local_borrows, local_start, local_count, e->left, out, saw_address, depth + 1))
      return false;
    if (out->index_depth == 255) out->index_depth = out->field_count;
    return true;
  }
  if (e->kind == DYN_EXPR_FIELD) {
    if (!excl_extract_path(a, local_borrows, local_start, local_count, e->left, out, saw_address, depth + 1))
      return false;
    if (out->field_count < 8) out->fields[out->field_count++] = (uint32_t)e->integer;
    return true;
  }
  return false;
}

static void excl_collect_paths(DynAstProgram *a, const ExclLocalBorrows *local_borrows,
                               uint32_t local_start, uint32_t local_count,
                               DynExprId id, uint8_t arg_idx, ExclPath *out,
                               uint32_t *out_count, uint32_t out_cap, unsigned depth) {
  if (depth > 16 || *out_count >= out_cap || id == DYN_NO_EXPR || id >= a->expression_count)
    return;
  const DynAstExpr *e = &a->expressions[id];
  DynType et = sema_underlying_type(a, e->type);
  if (!excl_type_is_borrow(a, et) && !sema_type_has_pointers(a, et, 0))
    return;
  ExclPath p;
  if (excl_extract_path(a, local_borrows, local_start, local_count, id, &p, false, 0)) {
    p.arg_idx = arg_idx;
    out[(*out_count)++] = p;
    return;
  }
  if (e->kind == DYN_EXPR_NAME) {
    uint32_t lid = (uint32_t)e->integer;
    if (local_borrows && lid >= local_start && lid < local_start + local_count) {
      const ExclLocalBorrows *lb = &local_borrows[lid - local_start];
      for (uint8_t i = 0; i < lb->count && *out_count < out_cap; ++i) {
        if (lb->exprs[i] != DYN_NO_EXPR && lb->exprs[i] != id)
          excl_collect_paths(a, local_borrows, local_start, local_count, lb->exprs[i],
                             arg_idx, out, out_count, out_cap, depth + 1);
      }
    }
    return;
  }
  if (e->kind == DYN_EXPR_STRUCT || e->kind == DYN_EXPR_ARRAY || e->kind == DYN_EXPR_ENUM) {
    if (e->kind == DYN_EXPR_ENUM && e->left != DYN_NO_EXPR)
      excl_collect_paths(a, local_borrows, local_start, local_count, e->left,
                         arg_idx, out, out_count, out_cap, depth + 1);
    for (uint32_t i = 0; i < e->item_count && *out_count < out_cap; ++i)
      excl_collect_paths(a, local_borrows, local_start, local_count,
                         a->items[e->item_start + i].expression,
                         arg_idx, out, out_count, out_cap, depth + 1);
    return;
  }
  if (e->kind == DYN_EXPR_CONVERT || e->kind == DYN_EXPR_CAST) {
    excl_collect_paths(a, local_borrows, local_start, local_count, e->left,
                       arg_idx, out, out_count, out_cap, depth + 1);
  }
}

static bool excl_paths_disjoint(const ExclPath *x, const ExclPath *y) {
  if (x->root_kind == 0 || y->root_kind == 0) return true;
  if (x->root_kind != y->root_kind || x->root_id != y->root_id) return true;
  uint8_t lim = x->field_count < y->field_count ? x->field_count : y->field_count;
  if (x->index_depth < lim) lim = x->index_depth;
  if (y->index_depth < lim) lim = y->index_depth;
  for (uint8_t k = 0; k < lim; ++k) {
    if (x->fields[k] != y->fields[k]) return true;
  }
  return false;
}

static bool excl_pair_conflicts(const ExclPath *x, const ExclPath *y) {
  if (excl_paths_disjoint(x, y)) return false;
  bool x_deeper = x->field_count > y->field_count ||
                  (x->field_count == y->field_count && x->index_depth < y->index_depth);
  bool y_deeper = y->field_count > x->field_count ||
                  (y->field_count == x->field_count && y->index_depth < x->index_depth);
  if (!x_deeper && !y_deeper) {
    /* Same path: conflict if either argument mutably borrows an invalidatable type. */
    return (x->is_mut && x->can_invalidate) || (y->is_mut && y->can_invalidate);
  }
  const ExclPath *parent = y_deeper ? x : y;
  const ExclPath *child = y_deeper ? y : x;
  if (child->is_mut && (child->direct_invalidator || child->owns_region)) return true;
  if (parent->is_mut && (parent->owns_region || parent->direct_invalidator ||
                         child->through_dyn || child->direct_invalidator))
    return true;
  return false;
}

static bool excl_fn_global_add(ExclFnGlobals *fg, uint32_t gid, uint8_t is_write) {
  for (uint8_t i = 0; i < fg->count; ++i) {
    if (fg->ids[i] == gid) {
      if (is_write && !fg->writes[i]) {
        fg->writes[i] = 1;
        return true;
      }
      return false;
    }
  }
  if (fg->count < 8) {
    fg->ids[fg->count] = gid;
    fg->writes[fg->count] = is_write;
    fg->count++;
    return true;
  }
  return false;
}

static uint32_t excl_expr_root_global(const DynAstProgram *a, DynExprId id) {
  for (unsigned d = 0; d < 32 && id != DYN_NO_EXPR && id < a->expression_count; ++d) {
    const DynAstExpr *e = &a->expressions[id];
    if (e->kind == DYN_EXPR_GLOBAL) return (uint32_t)e->integer;
    if (e->kind == DYN_EXPR_FIELD || e->kind == DYN_EXPR_INDEX || e->kind == DYN_EXPR_SLICE ||
        e->kind == DYN_EXPR_CONVERT || e->kind == DYN_EXPR_CAST ||
        (e->kind == DYN_EXPR_UNARY && (e->op == DYN_OP_ADDRESS || e->op == DYN_OP_DEREF))) {
      id = e->left;
      continue;
    }
    return UINT32_MAX;
  }
  return UINT32_MAX;
}

static void excl_scan_globals_block(DynAstProgram *a, uint32_t start, uint32_t count,
                                    ExclFnGlobals *fg, const uint8_t *inv_global,
                                    uint32_t caller_fn, TieEdgeBuf *edges, uint8_t *has_call,
                                    unsigned depth);

static void excl_scan_globals_expr(DynAstProgram *a, DynExprId id, ExclFnGlobals *fg,
                                   const uint8_t *inv_global, uint32_t caller_fn,
                                   TieEdgeBuf *edges, uint8_t *has_call,
                                   bool in_write, unsigned depth) {
  if (depth > 64 || id == DYN_NO_EXPR || id >= a->expression_count) return;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_GLOBAL && e->integer < a->global_count) {
    uint32_t gid = (uint32_t)e->integer;
    if (inv_global && inv_global[gid])
      excl_fn_global_add(fg, gid, in_write ? 1 : 0);
    return;
  }
  if (e->kind == DYN_EXPR_CALL) {
    if (has_call && e->item_count >= 1) *has_call = 1;
    if (edges && e->integer < a->function_count && (uint32_t)e->integer != caller_fn)
      tie_record_edge(edges, caller_fn, (uint32_t)e->integer, (uint32_t)a->function_count);
  }
  if (inv_global &&
      (e->kind == DYN_EXPR_PUSH || e->kind == DYN_EXPR_POP || e->kind == DYN_EXPR_CLEAR ||
       e->kind == DYN_EXPR_DELETE || e->kind == DYN_EXPR_RESERVE || e->kind == DYN_EXPR_UPSERT ||
       e->kind == DYN_EXPR_TAKE || e->kind == DYN_EXPR_INIT)) {
    uint32_t rg = excl_expr_root_global(a, e->left);
    if (rg != UINT32_MAX && rg < a->global_count && inv_global[rg])
      excl_fn_global_add(fg, rg, 1);
  }
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS) {
    DynType et = sema_underlying_type(a, e->type);
    bool mut_addr = dyn_type_is_pointer(et) && !a->pointers[et - DYN_TYPE_POINTER_BASE].is_const;
    excl_scan_globals_expr(a, e->left, fg, inv_global, caller_fn, edges, has_call, in_write || mut_addr, depth + 1);
    return;
  }
  if (dyn_expr_has_block(e)) {
    excl_scan_globals_expr(a, e->left, fg, inv_global, caller_fn, edges, has_call, false, depth + 1);
    excl_scan_globals_block(a, e->item_start, e->item_count, fg, inv_global, caller_fn, edges, has_call, depth + 1);
    return;
  }
  excl_scan_globals_expr(a, e->left, fg, inv_global, caller_fn, edges, has_call, in_write, depth + 1);
  if (e->kind != DYN_EXPR_IF && e->kind != DYN_EXPR_CASE)
    excl_scan_globals_expr(a, e->right, fg, inv_global, caller_fn, edges, has_call, false, depth + 1);
  if (e->kind != DYN_EXPR_OFFSET) {
    for (uint32_t i = 0; i < e->item_count; ++i)
      excl_scan_globals_expr(a, a->items[e->item_start + i].expression, fg, inv_global, caller_fn, edges, has_call, false, depth + 1);
  }
}

static void excl_scan_globals_block(DynAstProgram *a, uint32_t start, uint32_t count,
                                    ExclFnGlobals *fg, const uint8_t *inv_global,
                                    uint32_t caller_fn, TieEdgeBuf *edges, uint8_t *has_call,
                                    unsigned depth) {
  if (depth > 96) return;
  for (uint32_t i = 0; i < count; ++i) {
    const DynAstStmt *st = &a->statements[a->children[start + i]];
    if (st->kind == DYN_STMT_ASSIGN && st->target != DYN_NO_EXPR) {
      excl_scan_globals_expr(a, st->target, fg, inv_global, caller_fn, edges, has_call, true, depth + 1);
      excl_scan_globals_expr(a, st->expression, fg, inv_global, caller_fn, edges, has_call, false, depth + 1);
    } else {
      excl_scan_globals_expr(a, st->target, fg, inv_global, caller_fn, edges, has_call, false, depth + 1);
      excl_scan_globals_expr(a, st->expression, fg, inv_global, caller_fn, edges, has_call, false, depth + 1);
    }
    if (st->body_count)
      excl_scan_globals_block(a, st->body_start, st->body_count, fg, inv_global, caller_fn, edges, has_call, depth + 1);
    if (st->else_count)
      excl_scan_globals_block(a, st->else_start, st->else_count, fg, inv_global, caller_fn, edges, has_call, depth + 1);
    if (st->kind == DYN_STMT_CASE) {
      for (uint32_t j = 0; j < st->case_arm_count; ++j)
        excl_scan_globals_block(a, a->case_arms[st->case_arm_start + j].body_start,
                                a->case_arms[st->case_arm_start + j].body_count,
                                fg, inv_global, caller_fn, edges, has_call, depth + 1);
    }
  }
}

static void excl_check_block(DynAstProgram *a, ExclLocalBorrows *local_borrows,
                             uint32_t local_start, uint32_t local_count,
                             const ExclFnGlobals *fn_globals,
                             uint32_t start, uint32_t count,
                             const DynSource *s, unsigned *errors, unsigned depth);

static void excl_check_expr(DynAstProgram *a, ExclLocalBorrows *local_borrows,
                            uint32_t local_start, uint32_t local_count,
                            const ExclFnGlobals *fn_globals,
                            DynExprId id, const DynSource *s, unsigned *errors, unsigned depth) {
  if (depth > 64 || id == DYN_NO_EXPR || id >= a->expression_count) return;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_CALL && e->item_count >= 1 &&
      !dyn_source_span_is_raw(s, e->span.start_byte, e->span.end_byte)) {
    ExclPath paths[48];
    uint32_t path_count = 0;
    uint32_t n = e->item_count < 16 ? e->item_count : 16;
    bool any_inv = false;
    for (uint32_t i = 0; i < n && path_count < 48; ++i) {
      uint32_t before = path_count;
      excl_collect_paths(a, local_borrows, local_start, local_count,
                         a->items[e->item_start + i].expression, (uint8_t)i,
                         paths, &path_count, 48, 0);
      for (uint32_t k = before; k < path_count; ++k) {
        if (paths[k].is_mut && paths[k].can_invalidate) any_inv = true;
      }
    }
    if (any_inv && e->item_count >= 2) {
      bool reported = false;
      for (uint32_t i = 0; i < path_count && !reported; ++i) {
        for (uint32_t j = i + 1; j < path_count && !reported; ++j) {
          if (paths[i].arg_idx == paths[j].arg_idx) continue;
          if (excl_pair_conflicts(&paths[i], &paths[j])) {
            sema_error_span(e->span, s, errors,
                            "overlapping mutable borrow of the same variable in call arguments; cannot alias a mutable container, region, or payload enum");
            reported = true;
          }
        }
      }
    }
    if (fn_globals && e->integer < a->function_count && path_count > 0) {
      const ExclFnGlobals *cg = &fn_globals[e->integer];
      if (cg->count > 0) {
        bool reported_g = false;
        for (uint32_t i = 0; i < path_count && !reported_g; ++i) {
          if (paths[i].root_kind != 2) continue;
          uint32_t gid = paths[i].root_id;
          for (uint8_t k = 0; k < cg->count; ++k) {
            if (cg->ids[k] == gid &&
                (cg->writes[k] || (paths[i].is_mut && paths[i].can_invalidate))) {
              sema_error_span(e->span, s, errors,
                              "overlapping mutable borrow of global variable; cannot pass a borrow of a global to a function that also accesses that global directly");
              reported_g = true;
              break;
            }
          }
        }
      }
    }
  }
  if (dyn_expr_has_block(e)) {
    excl_check_expr(a, local_borrows, local_start, local_count, fn_globals, e->left, s, errors, depth + 1);
    excl_check_block(a, local_borrows, local_start, local_count, fn_globals, e->item_start, e->item_count, s, errors, depth + 1);
    return;
  }
  excl_check_expr(a, local_borrows, local_start, local_count, fn_globals, e->left, s, errors, depth + 1);
  if (e->kind != DYN_EXPR_IF && e->kind != DYN_EXPR_CASE)
    excl_check_expr(a, local_borrows, local_start, local_count, fn_globals, e->right, s, errors, depth + 1);
  if (e->kind != DYN_EXPR_OFFSET) {
    for (uint32_t i = 0; i < e->item_count; ++i)
      excl_check_expr(a, local_borrows, local_start, local_count, fn_globals,
                      a->items[e->item_start + i].expression, s, errors, depth + 1);
  }
}

static void excl_check_block(DynAstProgram *a, ExclLocalBorrows *local_borrows,
                             uint32_t local_start, uint32_t local_count,
                             const ExclFnGlobals *fn_globals,
                             uint32_t start, uint32_t count,
                             const DynSource *s, unsigned *errors, unsigned depth) {
  if (depth > 96) return;
  for (uint32_t i = 0; i < count; ++i) {
    const DynAstStmt *st = &a->statements[a->children[start + i]];
    if (st->kind == DYN_STMT_LOCAL) {
      excl_check_expr(a, local_borrows, local_start, local_count, fn_globals, st->expression, s, errors, depth + 1);
      if (local_borrows && st->local_id >= local_start && st->local_id < local_start + local_count &&
          st->expression != DYN_NO_EXPR && st->expression < a->expression_count &&
          (excl_type_is_borrow(a, a->expressions[st->expression].type) ||
           sema_type_has_pointers(a, a->expressions[st->expression].type, 0))) {
        ExclLocalBorrows *lb = &local_borrows[st->local_id - local_start];
        lb->exprs[0] = st->expression;
        lb->count = 1;
      }
      continue;
    }
    if (st->kind == DYN_STMT_ASSIGN) {
      excl_check_expr(a, local_borrows, local_start, local_count, fn_globals, st->target, s, errors, depth + 1);
      excl_check_expr(a, local_borrows, local_start, local_count, fn_globals, st->expression, s, errors, depth + 1);
      if (st->target == DYN_NO_EXPR && local_borrows &&
          st->local_id >= local_start && st->local_id < local_start + local_count) {
        ExclLocalBorrows *lb = &local_borrows[st->local_id - local_start];
        if (st->expression != DYN_NO_EXPR && st->expression < a->expression_count &&
            (excl_type_is_borrow(a, a->expressions[st->expression].type) ||
             sema_type_has_pointers(a, a->expressions[st->expression].type, 0))) {
          lb->exprs[0] = st->expression;
          lb->count = 1;
        } else {
          lb->count = 0;
        }
      } else if (st->target != DYN_NO_EXPR && local_borrows &&
                 st->expression != DYN_NO_EXPR && st->expression < a->expression_count &&
                 (excl_type_is_borrow(a, a->expressions[st->expression].type) ||
                  sema_type_has_pointers(a, a->expressions[st->expression].type, 0))) {
        uint32_t t_root = sema_expr_root_local(a, st->target);
        if (t_root != UINT32_MAX && t_root >= local_start && t_root < local_start + local_count) {
          ExclLocalBorrows *lb = &local_borrows[t_root - local_start];
          if (lb->count < 4) lb->exprs[lb->count++] = st->expression;
        }
      }
      continue;
    }
    excl_check_expr(a, local_borrows, local_start, local_count, fn_globals, st->target, s, errors, depth + 1);
    excl_check_expr(a, local_borrows, local_start, local_count, fn_globals, st->expression, s, errors, depth + 1);
    if (st->body_count)
      excl_check_block(a, local_borrows, local_start, local_count, fn_globals, st->body_start, st->body_count, s, errors, depth + 1);
    if (st->else_count)
      excl_check_block(a, local_borrows, local_start, local_count, fn_globals, st->else_start, st->else_count, s, errors, depth + 1);
    if (st->kind == DYN_STMT_CASE) {
      for (uint32_t j = 0; j < st->case_arm_count; ++j)
        excl_check_block(a, local_borrows, local_start, local_count, fn_globals,
                         a->case_arms[st->case_arm_start + j].body_start,
                         a->case_arms[st->case_arm_start + j].body_count, s, errors, depth + 1);
    }
  }
}

#ifndef _WIN32
typedef struct {
  DynAstProgram *a;
  ExclFnGlobals *fn_globals;
  const uint8_t *inv_global;
  uint8_t *fn_has_call;
  TieEdgeBuf worker_edges[16];
  uint32_t fn_count;
  atomic_uint next;
} ExclScanWave;

static void excl_scan_worker(void *raw, unsigned id, unsigned total) {
  (void)total;
  ExclScanWave *w = raw;
  DynAstProgram *a = w->a;
  TieEdgeBuf *eb = &w->worker_edges[id];
  for (;;) {
    uint32_t f = atomic_fetch_add(&w->next, 32);
    if (f >= w->fn_count) break;
    uint32_t end = f + 32 < w->fn_count ? f + 32 : w->fn_count;
    for (; f < end; ++f) {
      const DynAstFn *fn = &a->functions[f];
      if (fn->foreign || fn->interface_only || fn->is_generic || fn->asm_only || fn->body_count == 0)
        continue;
      excl_scan_globals_block(a, fn->body_start, fn->body_count, &w->fn_globals[f],
                              w->inv_global, f, eb, &w->fn_has_call[f], 0);
      if (eb->oom) break;
    }
    if (eb->oom) break;
  }
}

typedef struct {
  DynAstProgram *a;
  const DynSource *quiet_source;
  const ExclFnGlobals *fn_globals;
  const uint8_t *fn_has_call;
  uint8_t *failed;
  uint32_t fn_count;
  uint32_t max_locals;
  atomic_uint next;
  atomic_bool oom;
} ExclCheckWave;

static void excl_check_worker(void *raw, unsigned id, unsigned total) {
  (void)id; (void)total;
  ExclCheckWave *w = raw;
  ExclLocalBorrows stack_borrows[64];
  ExclLocalBorrows *heap_borrows = NULL;
  ExclLocalBorrows *local_borrows = NULL;
  if (w->max_locals > 64) {
    heap_borrows = malloc(w->max_locals * sizeof(*heap_borrows));
    if (!heap_borrows) { atomic_store(&w->oom, true); return; }
    local_borrows = heap_borrows;
  } else if (w->max_locals > 0) {
    local_borrows = stack_borrows;
  }
  DynAstProgram *a = w->a;
  for (;;) {
    uint32_t f = atomic_fetch_add(&w->next, 32);
    if (f >= w->fn_count) break;
    uint32_t end = f + 32 < w->fn_count ? f + 32 : w->fn_count;
    for (; f < end; ++f) {
      if (w->fn_has_call && !w->fn_has_call[f]) continue;
      const DynAstFn *fn = &a->functions[f];
      if (fn->foreign || fn->interface_only || fn->is_generic || fn->asm_only || fn->body_count == 0)
        continue;
      if (dyn_source_span_is_raw(w->quiet_source, fn->name.start_byte, fn->name.end_byte)) continue;
      if (local_borrows)
        memset(local_borrows, 0, fn->local_count * sizeof(*local_borrows));
      unsigned local_errors = 0;
      excl_check_block(a, local_borrows, fn->local_start, fn->local_count, w->fn_globals,
                       fn->body_start, fn->body_count, w->quiet_source, &local_errors, 0);
      if (local_errors) w->failed[f] = 1;
    }
  }
  free(heap_borrows);
}
#endif

void sema_check_call_exclusivity(DynAstProgram *a, const DynSource *s, unsigned *errors) {
  uint32_t fn_count = (uint32_t)a->function_count;
  if (fn_count == 0) return;
  uint32_t max_locals = 0;
  for (uint32_t f = 0; f < fn_count; ++f) {
    const DynAstFn *fn = &a->functions[f];
    if (fn->foreign || fn->interface_only || fn->is_generic || fn->asm_only || fn->body_count == 0)
      continue;
    if (dyn_source_span_is_raw(s, fn->name.start_byte, fn->name.end_byte)) continue;
    if (fn->local_count > max_locals) max_locals = fn->local_count;
  }
  ExclFnGlobals *fn_globals = NULL;
  uint8_t *fn_has_call = NULL;
  if (a->global_count > 0) {
    uint8_t *inv_global = calloc(a->global_count, 1);
    if (!inv_global) { ++*errors; return; }
    bool any_inv_global = false;
    for (uint32_t g = 0; g < a->global_count; ++g) {
      if (!a->globals[g].is_const && !a->globals[g].foreign &&
          excl_type_can_invalidate(a, a->globals[g].type, 0)) {
        inv_global[g] = 1;
        any_inv_global = true;
      }
    }
    if (any_inv_global) {
      fn_globals = calloc(fn_count, sizeof(*fn_globals));
      fn_has_call = calloc(fn_count, 1);
      if (!fn_globals || !fn_has_call) {
        free(inv_global); free(fn_has_call); free(fn_globals);
        ++*errors;
        return;
      }
      TieEdgeBuf edges = {0};
#ifndef _WIN32
      unsigned excl_workers = (!s || !s->context.work) && fn_count >= 128 ? dyn_pool_online() : 1;
      if (excl_workers > 16) excl_workers = 16;
      if (excl_workers > 1) {
        ExclScanWave wave = {
            .a = a, .fn_globals = fn_globals, .inv_global = inv_global,
            .fn_has_call = fn_has_call, .fn_count = fn_count,
        };
        atomic_init(&wave.next, 0);
        dyn_pool_run(excl_scan_worker, &wave, excl_workers);
        uint32_t total_edges = 0;
        for (unsigned wi = 0; wi < excl_workers; ++wi) {
          if (wave.worker_edges[wi].oom) edges.oom = true;
          total_edges += wave.worker_edges[wi].count;
        }
        if (!edges.oom && total_edges) {
          edges.callee = malloc(total_edges * sizeof(*edges.callee));
          edges.caller = malloc(total_edges * sizeof(*edges.caller));
          if (!edges.callee || !edges.caller) {
            edges.oom = true;
          } else {
            uint32_t off = 0;
            for (unsigned wi = 0; wi < excl_workers; ++wi) {
              uint32_t cnt = wave.worker_edges[wi].count;
              if (!cnt) continue;
              memcpy(edges.callee + off, wave.worker_edges[wi].callee, cnt * sizeof(*edges.callee));
              memcpy(edges.caller + off, wave.worker_edges[wi].caller, cnt * sizeof(*edges.caller));
              off += cnt;
            }
            edges.count = edges.cap = total_edges;
          }
        }
        for (unsigned wi = 0; wi < excl_workers; ++wi) {
          free(wave.worker_edges[wi].callee);
          free(wave.worker_edges[wi].caller);
        }
      } else
#endif
      {
        for (uint32_t f = 0; f < fn_count && !edges.oom; ++f) {
          const DynAstFn *fn = &a->functions[f];
          if (fn->foreign || fn->interface_only || fn->is_generic || fn->asm_only || fn->body_count == 0)
            continue;
          excl_scan_globals_block(a, fn->body_start, fn->body_count, &fn_globals[f],
                                  inv_global, f, &edges, &fn_has_call[f], 0);
        }
      }
      /* Propagate global access summaries along CSR reverse call graph (callee -> callers). */
      if (!edges.oom && edges.count) {
        uint32_t *rev_off = calloc((size_t)fn_count + 1, sizeof(*rev_off));
        uint32_t *rev_callers = malloc(edges.count * sizeof(*rev_callers));
        uint8_t *cur_dirty = calloc(fn_count, 1);
        uint8_t *next_dirty = calloc(fn_count, 1);
        if (!rev_off || !rev_callers || !cur_dirty || !next_dirty) {
          edges.oom = true;
        } else {
          for (uint32_t i = 0; i < edges.count; ++i) ++rev_off[edges.callee[i] + 1];
          for (uint32_t f = 0; f < fn_count; ++f) rev_off[f + 1] += rev_off[f];
          for (uint32_t i = 0; i < edges.count; ++i)
            rev_callers[rev_off[edges.callee[i]]++] = edges.caller[i];
          for (uint32_t f = fn_count; f > 0; --f) rev_off[f] = rev_off[f - 1];
          rev_off[0] = 0;
          bool any_dirty = false;
          for (uint32_t f = 0; f < fn_count; ++f) {
            if (fn_globals[f].count > 0) { cur_dirty[f] = 1; any_dirty = true; }
          }
          for (unsigned iter = 0; iter < 8 && any_dirty; ++iter) {
            any_dirty = false;
            memset(next_dirty, 0, fn_count);
            for (uint32_t callee = 0; callee < fn_count; ++callee) {
              if (!cur_dirty[callee]) continue;
              const ExclFnGlobals *cg = &fn_globals[callee];
              for (uint32_t ei = rev_off[callee]; ei < rev_off[callee + 1]; ++ei) {
                uint32_t caller = rev_callers[ei];
                bool c_changed = false;
                for (uint8_t k = 0; k < cg->count; ++k) {
                  if (excl_fn_global_add(&fn_globals[caller], cg->ids[k], cg->writes[k]))
                    c_changed = true;
                }
                if (c_changed) { next_dirty[caller] = 1; any_dirty = true; }
              }
            }
            uint8_t *tmp = cur_dirty; cur_dirty = next_dirty; next_dirty = tmp;
          }
        }
        free(next_dirty); free(cur_dirty); free(rev_callers); free(rev_off);
      }
      free(edges.callee); free(edges.caller);
      if (edges.oom) {
        free(inv_global); free(fn_has_call); free(fn_globals);
        ++*errors;
        return;
      }
    }
    free(inv_global);
  }
  const uint8_t *check_mask = fn_has_call;
#ifndef _WIN32
  uint8_t *excl_failed = NULL;
  unsigned check_workers = (!s || !s->context.work) && fn_count >= 128 ? dyn_pool_online() : 1;
  if (check_workers > 16) check_workers = 16;
  if (check_workers > 1 && s) {
    excl_failed = calloc(fn_count, 1);
    if (!excl_failed) {
      free(fn_has_call);
      free(fn_globals);
      a->allocation_failed = true;
      ++*errors;
      return;
    }
    DynSource quiet = *s;
    quiet.context.diagnostic = tie_ignore_diag;
    quiet.context.diagnostic_data = NULL;
    ExclCheckWave cw = {
        .a = a, .quiet_source = &quiet, .fn_globals = fn_globals,
        .fn_has_call = fn_has_call, .failed = excl_failed,
        .fn_count = fn_count, .max_locals = max_locals,
    };
    atomic_init(&cw.next, 0);
    atomic_init(&cw.oom, false);
    dyn_pool_run(excl_check_worker, &cw, check_workers);
    if (atomic_load(&cw.oom)) {
      free(excl_failed);
      free(fn_has_call);
      free(fn_globals);
      a->allocation_failed = true;
      ++*errors;
      return;
    }
    check_mask = excl_failed;
  }
#endif
  bool any_serial = (check_mask == NULL);
  if (!any_serial) {
    for (uint32_t f = 0; f < fn_count; ++f) {
      if (check_mask[f]) { any_serial = true; break; }
    }
  }
  if (any_serial) {
    ExclLocalBorrows stack_borrows[64];
    ExclLocalBorrows *heap_borrows = NULL;
    ExclLocalBorrows *local_borrows = NULL;
    if (max_locals > 64) {
      heap_borrows = malloc(max_locals * sizeof(*heap_borrows));
      if (!heap_borrows) {
#ifndef _WIN32
        free(excl_failed);
#endif
        free(fn_has_call);
        free(fn_globals);
        ++*errors;
        return;
      }
      local_borrows = heap_borrows;
    } else if (max_locals > 0) {
      local_borrows = stack_borrows;
    }
    for (uint32_t f = 0; f < fn_count; ++f) {
      if (check_mask && !check_mask[f]) continue;
      const DynAstFn *fn = &a->functions[f];
      if (fn->foreign || fn->interface_only || fn->is_generic || fn->asm_only || fn->body_count == 0)
        continue;
      if (dyn_source_span_is_raw(s, fn->name.start_byte, fn->name.end_byte)) continue;
      if (local_borrows) {
        memset(local_borrows, 0, fn->local_count * sizeof(*local_borrows));
      }
      excl_check_block(a, local_borrows, fn->local_start, fn->local_count, fn_globals,
                       fn->body_start, fn->body_count, s, errors, 0);
    }
    free(heap_borrows);
  }
#ifndef _WIN32
  free(excl_failed);
#endif
  free(fn_has_call);
  free(fn_globals);
}
