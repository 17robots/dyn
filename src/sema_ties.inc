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
    return global_storage(a, e->left);
  return global_storage(a, id);
}

/* Whether `t` contains typed region-allocatable pointers (excludes bare FFI `rawptr`
   handles so opaque C handles stored in scratch arrays do not inherit scratch lifetimes). */
static bool tie_type_has_region_ptrs(DynAstProgram *a, DynType t, unsigned depth) {
  if (depth > 64 || t == DYN_TYPE_ERROR || t == DYN_TYPE_VOID) return false;
  while (dyn_type_is_distinct(t) && t - DYN_TYPE_DISTINCT_BASE < a->alias_count)
    t = a->aliases[t - DYN_TYPE_DISTINCT_BASE].target;
  if (dyn_type_is_pointer(t) || dyn_type_is_slice(t) || t == DYN_TYPE_ANY ||
      t == DYN_TYPE_STRING || t == DYN_TYPE_CSTR || t == DYN_TYPE_REGION)
    return true;
  if (dyn_type_is_struct(t)) {
    DynAstStruct *st = &a->structs[t - DYN_TYPE_STRUCT_BASE];
    for (uint32_t i = 0; i < st->field_count; ++i)
      if (tie_type_has_region_ptrs(a, a->fields[st->field_start + i].type, depth + 1)) return true;
    return false;
  }
  if (dyn_type_is_array(t))
    return tie_type_has_region_ptrs(a, a->arrays[t - DYN_TYPE_ARRAY_BASE].element, depth + 1);
  if (dyn_type_is_enum(t)) {
    DynAstEnum *en = &a->enums[t - DYN_TYPE_ENUM_BASE];
    for (uint32_t i = 0; i < en->variant_count; ++i) {
      DynType pt = a->variants[en->variant_start + i].payload_type;
      if (pt != DYN_TYPE_VOID && tie_type_has_region_ptrs(a, pt, depth + 1)) return true;
    }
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
        !dyn_type_is_pointer(underlying_type(a, a->expressions[e->left].type))) { id = e->left; continue; }
    if (e->kind == DYN_EXPR_INDEX && e->left != DYN_NO_EXPR &&
        dyn_type_is_array(underlying_type(a, a->expressions[e->left].type))) { id = e->left; continue; }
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
  bool track_fields;
  bool has_elem_info;
  bool ret_elem_in_region;
  uint8_t field_count;
  TieVal fields[DYN_TIE_MAX_FIELDS];
} TieRetSummary;

typedef struct {
  TieVal whole;
  uint32_t alias_params;
  uint32_t struct_idx;
  uint8_t field_count;
  bool track_fields;
  TieVal fields[DYN_TIE_MAX_FIELDS];
} TieLocal;

typedef struct {
  DynAstProgram *a;
  const DynAstFn *fn;
  uint32_t fn_id;
  uint32_t local_start;
  uint32_t local_count;
  TieLocal *locals;
  TieLocal *if_scratch; /* reusable 2*cap scratch for top-level if/else join (zero per-if malloc) */
  uint32_t if_scratch_cap;
  TieRetSummary *ret_summaries;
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
} TieCtx;

static DynType tie_unwrap_ok_type(DynAstProgram *a, DynType t) {
  if (type_is_fallible(a, t)) {
    DynType ok = a->enums[t - DYN_TYPE_ENUM_BASE].ok_type;
    if (ok != DYN_TYPE_VOID) return ok;
  }
  return t;
}

static uint32_t tie_struct_for_type(DynAstProgram *a, DynType t) {
  t = underlying_type(a, tie_unwrap_ok_type(a, t));
  if (dyn_type_is_pointer(t))
    t = underlying_type(a, a->pointers[t - DYN_TYPE_POINTER_BASE].pointee);
  if (!dyn_type_is_struct(t)) return UINT32_MAX;
  uint32_t idx = (uint32_t)(t - DYN_TYPE_STRUCT_BASE);
  const DynAstStruct *st = &a->structs[idx];
  if (st->is_union || st->is_dyn_array || st->is_map || st->is_map_entry) return UINT32_MAX;
  if (st->field_count == 0 || st->field_count > DYN_TIE_MAX_FIELDS) return UINT32_MAX;
  return idx;
}

static bool tie_local_idx(const TieCtx *ctx, uint32_t lid, uint32_t *out_idx) {
  if (lid < ctx->local_start || lid >= ctx->local_start + ctx->local_count) return false;
  *out_idx = lid - ctx->local_start;
  return true;
}

static TieVal tie_local_total_taint(const TieLocal *tl) {
  TieVal t = tl->whole;
  if (tl->track_fields) {
    for (uint8_t i = 0; i < tl->field_count; ++i) t = tie_val_or(t, tl->fields[i]);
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
    TieVal t = tie_val_drop_param(tie_local_total_taint(&ctx->locals[idx]), k);
    ctx->owner_taint[k] = tie_val_or(ctx->owner_taint[k], t);
  }
}

static void tie_taint_local_whole(TieCtx *ctx, uint32_t lid, TieVal t, bool strong) {
  uint32_t idx = 0;
  if (!tie_local_idx(ctx, lid, &idx)) return;
  TieLocal *tl = &ctx->locals[idx];
  if (strong) {
    tl->whole = t;
    if (tl->track_fields) memset(tl->fields, 0, sizeof(tl->fields));
  } else {
    tl->whole = tie_val_or(tl->whole, t);
  }
}

static void tie_taint_struct_copy(TieCtx *ctx, uint32_t lid, TieVal rhs_t, bool strong) {
  uint32_t idx = 0;
  if (!tie_local_idx(ctx, lid, &idx)) return;
  TieLocal *tl = &ctx->locals[idx];
  if (tl->track_fields && tl->struct_idx != UINT32_MAX) {
    const DynAstStruct *st = &ctx->a->structs[tl->struct_idx];
    TieVal field_v = {rhs_t.content, rhs_t.addr, false, false};
    if (strong) {
      tl->whole = (TieVal){0, 0, tl->whole.in_region || rhs_t.in_region, tl->whole.elem_in_region || rhs_t.elem_in_region};
    } else {
      tl->whole.in_region = tl->whole.in_region || rhs_t.in_region;
      tl->whole.elem_in_region = tl->whole.elem_in_region || rhs_t.elem_in_region;
    }
    for (uint8_t i = 0; i < tl->field_count && i < st->field_count; ++i) {
      DynType ft = ctx->a->fields[st->field_start + i].type;
      if (tie_type_has_region_ptrs(ctx->a, ft, 0)) {
        if (strong) tl->fields[i] = field_v;
        else tl->fields[i] = tie_val_or(tl->fields[i], field_v);
      } else if (strong) {
        tl->fields[i] = tie_val_zero();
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
    if (strong) tl->fields[field_idx] = rhs_t;
    else tl->fields[field_idx] = tie_val_or(tl->fields[field_idx], rhs_t);
  } else {
    tl->whole = tie_val_or(tl->whole, rhs_t);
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
      for (uint8_t fi = 0; fi < fcount; ++fi)
        out_fields[fi] = tie_val_or(ctx->locals[idx].whole, ctx->locals[idx].fields[fi]);
      return true;
    }
    return false;
  }
  if (e->kind == DYN_EXPR_CALL && e->integer < a->function_count && ctx->ret_summaries) {
    const TieRetSummary *rs = &ctx->ret_summaries[e->integer];
    if (!rs->track_fields || rs->field_count != fcount) return false;
    const DynAstFn *callee = &a->functions[e->integer];
    TieVal arg_t[32];
    uint32_t argc = e->item_count < 32 ? e->item_count : 32;
    for (uint32_t i = 0; i < e->item_count; ++i) {
      TieVal at = tie_eval_expr(ctx, a->items[e->item_start + i].expression, in_branch, depth + 1);
      if (i < 32) arg_t[i] = at;
    }
    bool at1 = ctx->fn->in_region && ctx->region_depth == 1;
    for (uint8_t fi = 0; fi < fcount; ++fi)
      out_fields[fi] = tie_map_summary_val(&rs->fields[fi], arg_t, argc, callee->in_region, at1);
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
    DynType kt = e->right != DYN_NO_EXPR ? underlying_type(a, a->expressions[e->right].type) : DYN_TYPE_ERROR;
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
    if (e->type == DYN_TYPE_ERROR || !tie_type_has_region_ptrs(a, e->type, 0)) return tie_val_zero();
    return ret;
  }

  if (e->kind == DYN_EXPR_INDIRECT_CALL) {
    (void)tie_eval_expr(ctx, e->left, in_branch, depth + 1);
    for (uint32_t i = 0; i < e->item_count; ++i)
      (void)tie_eval_expr(ctx, a->items[e->item_start + i].expression, in_branch, depth + 1);
    if (e->type == DYN_TYPE_ERROR || !tie_type_has_region_ptrs(a, e->type, 0)) return tie_val_zero();
    if (e->integer < a->fn_type_count && a->fn_types[e->integer].in_region &&
        ctx->fn->in_region && ctx->region_depth == 1)
      return (TieVal){0, 0, true, true};
    return tie_val_zero();
  }

  if (e->kind == DYN_EXPR_IF || e->kind == DYN_EXPR_CASE) {
    TieVal yielded = tie_val_zero();
    tie_walk_block(ctx, e->item_start, e->item_count, true, &yielded, depth + 1);
    if (e->type == DYN_TYPE_ERROR || !tie_type_has_region_ptrs(a, e->type, 0)) return tie_val_zero();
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
    if (e->type == DYN_TYPE_ERROR || !tie_type_has_region_ptrs(a, e->type, 0)) return tie_val_zero();
    return t;
  }

  if (e->kind == DYN_EXPR_NAME && e->integer < a->local_count) {
    if (e->type == DYN_TYPE_ERROR || !type_has_pointers(a, e->type, 0)) return tie_val_zero();
    uint32_t idx = 0;
    if (tie_local_idx(ctx, (uint32_t)e->integer, &idx))
      return tie_local_total_taint(&ctx->locals[idx]);
    return tie_val_zero();
  }

  if (e->kind == DYN_EXPR_FIELD && e->left != DYN_NO_EXPR) {
    const DynAstExpr *base = &a->expressions[e->left];
    TieVal t = tie_eval_expr(ctx, e->left, in_branch, depth + 1);
    if (e->type == DYN_TYPE_ERROR || !tie_type_has_region_ptrs(a, e->type, 0)) return tie_val_zero();
    if (dyn_type_is_pointer(underlying_type(a, base->type))) {
      t.addr = 0;
    }
    if (base->kind == DYN_EXPR_NAME && base->integer < a->local_count) {
      uint32_t idx = 0;
      if (tie_local_idx(ctx, (uint32_t)base->integer, &idx)) {
        const TieLocal *tl = &ctx->locals[idx];
        if (tl->track_fields && e->integer < tl->field_count) {
          TieVal f = tie_val_or(tl->whole, tl->fields[e->integer]);
          if (dyn_type_is_pointer(underlying_type(a, base->type))) f.addr = 0;
          return f;
        }
      }
    }
    return t;
  }

  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_DEREF && e->left != DYN_NO_EXPR) {
    TieVal t = tie_eval_expr(ctx, e->left, in_branch, depth + 1);
    if (e->type == DYN_TYPE_ERROR || !tie_type_has_region_ptrs(a, e->type, 0)) return tie_val_zero();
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
    if (e->type == DYN_TYPE_ERROR || !type_has_pointers(a, e->type, 0)) return tie_val_zero();
    return t;
  }

  if (e->kind == DYN_EXPR_INDEX || e->kind == DYN_EXPR_SLICE) {
    TieVal t = tie_eval_expr(ctx, e->left, in_branch, depth + 1);
    if (e->right != DYN_NO_EXPR) (void)tie_eval_expr(ctx, e->right, in_branch, depth + 1);
    if (e->kind == DYN_EXPR_SLICE && (DynExprId)e->integer != DYN_NO_EXPR)
      (void)tie_eval_expr(ctx, (DynExprId)e->integer, in_branch, depth + 1);
    if (e->type == DYN_TYPE_ERROR || !tie_type_has_region_ptrs(a, e->type, 0)) return tie_val_zero();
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
    if (e->type == DYN_TYPE_ERROR || !type_has_pointers(a, e->type, 0)) return tie_val_zero();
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
          if (!in_branch) {
            tl->whole = (TieVal){0, 0, alloc_in_reg, alloc_in_reg};
            memcpy(tl->fields, fbuf, tl->field_count * sizeof(*fbuf));
          } else {
            tl->whole.in_region = tl->whole.in_region || alloc_in_reg;
            tl->whole.elem_in_region = tl->whole.elem_in_region || alloc_in_reg;
            for (uint8_t fi = 0; fi < tl->field_count; ++fi)
              tl->fields[fi] = tie_val_or(tl->fields[fi], fbuf[fi]);
          }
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
            if (!in_branch) {
              tl->whole = tie_val_zero();
              memcpy(tl->fields, fbuf, tl->field_count * sizeof(*fbuf));
            } else {
              for (uint8_t fi = 0; fi < tl->field_count; ++fi)
                tl->fields[fi] = tie_val_or(tl->fields[fi], fbuf[fi]);
            }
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
      if (global_storage(a, st->target)) {
        uint32_t gid = tie_non_tls_global_id(a, st->target);
        bool direct_global = a->expressions[st->target].kind == DYN_EXPR_GLOBAL;
        if (gid != UINT32_MAX)
          tie_record_global_write(ctx, gid, rhs_t, !in_branch && direct_global);
        continue;
      }
      const DynAstExpr *te = &a->expressions[st->target];
      bool is_map_set = te->boolean && expr_map_index(a, st->target);
      if (is_map_set) {
        bool at_caller_reg = ctx->fn->in_region && ctx->region_depth == 1;
        TieVal elem_t = rhs_t;
        elem_t.elem_in_region = rhs_t.in_region || rhs_t.elem_in_region;
        if (at_caller_reg) elem_t.in_region = true;
        if (global_storage(a, te->left)) {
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
          if (!in_branch) {
            tl->whole = (TieVal){0, 0, tl->whole.in_region || rhs_t.in_region,
                                 tl->whole.elem_in_region || rhs_t.elem_in_region};
            memcpy(tl->fields, fbuf, tl->field_count * sizeof(*fbuf));
          } else {
            tl->whole.in_region = tl->whole.in_region || rhs_t.in_region;
            tl->whole.elem_in_region = tl->whole.elem_in_region || rhs_t.elem_in_region;
            for (uint8_t fi = 0; fi < tl->field_count; ++fi)
              tl->fields[fi] = tie_val_or(tl->fields[fi], fbuf[fi]);
          }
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
          ctx->local_count <= ctx->if_scratch_cap) {
        TieLocal *saved = ctx->if_scratch;
        TieLocal *then_out = ctx->if_scratch + ctx->if_scratch_cap;
        memcpy(saved, ctx->locals, ctx->local_count * sizeof(*saved));
        tie_walk_block(ctx, st->body_start, st->body_count, false, yield_taint, depth + 1);
        memcpy(then_out, ctx->locals, ctx->local_count * sizeof(*then_out));
        memcpy(ctx->locals, saved, ctx->local_count * sizeof(*saved));
        tie_walk_block(ctx, st->else_start, st->else_count, false, yield_taint, depth + 1);
        for (uint32_t li = 0; li < ctx->local_count; ++li) {
          ctx->locals[li].whole = tie_val_or(ctx->locals[li].whole, then_out[li].whole);
          ctx->locals[li].alias_params |= then_out[li].alias_params;
          if (ctx->locals[li].track_fields) {
            for (uint8_t fi = 0; fi < ctx->locals[li].field_count; ++fi)
              ctx->locals[li].fields[fi] = tie_val_or(ctx->locals[li].fields[fi], then_out[li].fields[fi]);
          }
        }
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
      tie_walk_block(ctx, st->body_start, st->body_count, true, yield_taint, depth + 1);
      tie_walk_block(ctx, st->body_start, st->body_count, true, yield_taint, depth + 1);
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

static bool sema_infer_fn_ties(DynAstProgram *a, uint32_t fn_id, TieRetSummary *ret_summaries,
                               TieLocal *locals_buf, TieLocal *if_scratch, uint32_t if_cap) {
  DynAstFn *fn = &a->functions[fn_id];
  if (fn->foreign || fn->interface_only || fn->is_generic || fn->asm_only || fn->body_count == 0)
    return false;
  if (fn->local_count == 0 || fn->local_start + fn->local_count > a->local_count)
    return false;

  memset(locals_buf, 0, fn->local_count * sizeof(*locals_buf));
  for (uint32_t i = 0; i < fn->local_count; ++i) {
    uint32_t lid = fn->local_start + i;
    uint32_t sidx = tie_struct_for_type(a, a->locals[lid].type);
    locals_buf[i].struct_idx = sidx;
    if (sidx != UINT32_MAX) {
      locals_buf[i].track_fields = true;
      locals_buf[i].field_count = (uint8_t)a->structs[sidx].field_count;
    }
  }

  uint32_t pcount = fn->param_count < 32 ? fn->param_count : 32;
  for (uint32_t k = 0; k < pcount; ++k) {
    DynAstParam *p = &a->params[fn->param_start + k];
    if (p->local_id < fn->local_start || p->local_id >= fn->local_start + fn->local_count) continue;
    uint32_t idx = p->local_id - fn->local_start;
    if (tie_type_has_region_ptrs(a, p->type, 0)) {
      locals_buf[idx].whole.content = (1u << k);
      locals_buf[idx].whole.addr = (1u << k);
    }
    if (dyn_type_is_pointer(underlying_type(a, p->type))) {
      locals_buf[idx].alias_params = (1u << k);
    }
  }

  uint32_t ret_sidx = tie_struct_for_type(a, fn->return_type);
  TieCtx ctx = {
      .a = a,
      .fn = fn,
      .fn_id = fn_id,
      .local_start = fn->local_start,
      .local_count = fn->local_count,
      .locals = locals_buf,
      .if_scratch = if_scratch,
      .if_scratch_cap = if_cap,
      .ret_summaries = ret_summaries,
      .ret_has_fields = ret_sidx != UINT32_MAX,
      .ret_field_count = ret_sidx != UINT32_MAX ? (uint8_t)a->structs[ret_sidx].field_count : 0,
      .region_depth = fn->in_region ? 1 : 0,
  };
  tie_walk_block(&ctx, fn->body_start, fn->body_count, false, NULL, 0);
  tie_record_owners(&ctx);

  bool changed = false;
  if (ret_summaries) {
    TieRetSummary *rs = &ret_summaries[fn_id];
    DynType rt_ok = underlying_type(a, tie_unwrap_ok_type(a, fn->return_type));
    if (fn->in_region && (dyn_type_is_slice(rt_ok) || dyn_array_info(a, rt_ok))) {
      if (!rs->has_elem_info) {
        rs->has_elem_info = true;
        rs->ret_elem_in_region = ctx.ret_taint.elem_in_region;
        changed = true;
      } else if (ctx.ret_taint.elem_in_region && !rs->ret_elem_in_region) {
        rs->ret_elem_in_region = true;
        changed = true;
      }
    }
    if (ctx.ret_has_fields) {
      if (!rs->track_fields) {
        rs->track_fields = true;
        rs->field_count = ctx.ret_field_count;
        changed = true;
      }
      for (uint8_t fi = 0; fi < ctx.ret_field_count; ++fi) {
        TieVal merged = tie_val_or(rs->fields[fi], ctx.ret_fields[fi]);
        if (!tie_val_eq(merged, rs->fields[fi])) {
          rs->fields[fi] = merged;
          changed = true;
        }
      }
    }
  }

  for (uint32_t k = 0; k < pcount; ++k) {
    if ((ctx.global_taint.content | ctx.global_taint.addr) & (1u << k)) {
      uint8_t fl = (uint8_t)(DYN_TIE_FLAG_INFERRED |
                             ((ctx.global_taint.addr & (1u << k)) ? DYN_TIE_FLAG_ADDR_ESCAPE : 0));
      changed |= sema_fn_add_tie(fn, 0, 0, (uint8_t)k, fl);
    }
    if ((ctx.ret_taint.content | ctx.ret_taint.addr) & (1u << k)) {
      uint8_t fl = (uint8_t)(DYN_TIE_FLAG_INFERRED |
                             ((ctx.ret_taint.addr & (1u << k)) ? DYN_TIE_FLAG_ADDR_ESCAPE : 0));
      changed |= sema_fn_add_tie(fn, 1, 0, (uint8_t)k, fl);
    }
  }
  for (uint32_t own = 0; own < pcount; ++own) {
    DynType pt = underlying_type(a, a->params[fn->param_start + own].type);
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
        changed |= sema_fn_add_tie(fn, 2, (uint8_t)own, (uint8_t)dep,
                                   (uint8_t)(DYN_TIE_FLAG_INFERRED | reg_fl | addr_fl));
        added_dep = true;
      }
    }
    if ((grows_container || writes_field_reg) && !added_dep) {
      changed |= sema_fn_add_tie(fn, 3, (uint8_t)own, 0,
                                 (uint8_t)(DYN_TIE_FLAG_INFERRED | reg_fl));
    }
  }

  return changed;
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
  const TieRetSummary *ret_summaries;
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
  t = underlying_type(a, t);
  if (dyn_type_is_pointer(t)) t = underlying_type(a, a->pointers[t - DYN_TYPE_POINTER_BASE].pointee);
  if (!dyn_type_is_struct(t)) return false;
  DynAstStruct *st = &a->structs[t - DYN_TYPE_STRUCT_BASE];
  for (uint32_t i = 0; i < st->field_count; ++i) {
    DynType ft = underlying_type(a, a->fields[st->field_start + i].type);
    if (ft == DYN_TYPE_REGION) return true;
    if (dyn_type_is_pointer(ft)) {
      DynType pt = underlying_type(a, a->pointers[ft - DYN_TYPE_POINTER_BASE].pointee);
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
  if (e->type == DYN_TYPE_ERROR || !type_has_pointers(a, e->type, 0)) return;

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
        if (rs->track_fields) {
          uint32_t d = pl->written_depth;
          uint32_t o = pl->written_owner;
          bool stk = pl->written_stack;
          for (uint8_t fi = 0; fi < rs->field_count && fi < 64; ++fi) {
            if (pl->overwritten_fields & (1ULL << fi)) continue;
            const TieVal *fv = &rs->fields[fi];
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
    if (!tie_type_has_region_ptrs(a, e->type, 0)) return;
    DynType bt = a->expressions[e->left].type;
    uint32_t rf = sema_struct_region_field(a, bt);
    if (rf != UINT32_MAX && e->integer != rf) {
      if (global_storage(a, e->left)) return;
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
          if (rs->track_fields && e->integer < rs->field_count) {
            const TieVal *fv = &rs->fields[e->integer];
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
    bool child_track = track_stack && !dyn_type_is_pointer(underlying_type(a, bt));
    post_expr_region_info(sema, a, pctx, e->left, out_depth, out_owner, out_stack, child_track, guard + 1);
    return;
  }
  if (e->kind == DYN_EXPR_INDEX || e->kind == DYN_EXPR_SLICE ||
      e->kind == DYN_EXPR_CONVERT || e->kind == DYN_EXPR_CAST ||
      e->kind == DYN_EXPR_BITCAST || e->kind == DYN_EXPR_TRY || e->kind == DYN_EXPR_CATCH ||
      (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_DEREF)) {
    if ((e->kind == DYN_EXPR_INDEX || (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_DEREF)) &&
        !tie_type_has_region_ptrs(a, e->type, 0))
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
      thread_arg_lifetime(sema, a, id, &d, &o, &sl, 0);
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
    thread_arg_lifetime(sema, a, dep_e, out_d, out_o, out_stack, 0);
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
      uint32_t dd = 0, do_owner = UINT32_MAX;
      bool d_stack = false;
      post_dep_lifetime(sema, a, pctx, a->items[item_start + dep_idx].expression, addr_esc,
                        &dd, &do_owner, &d_stack);
      if (d_stack)
        error_span(call_span, s, errors,
                   "retained argument references local stack storage that does not outlive the call");
      else if (dd > 0 && do_owner != UINT32_MAX)
        error_span(call_span, s, errors,
                   "retained argument borrows from a struct-owned region that may not outlive the call");
      else if (dd > 0)
        error_span(call_span, s, errors,
                   "retained argument escapes its enclosing region");
    } else if (kind == 1) {
      if (dep_idx >= item_count) continue;
      DynExprId dep_e = a->items[item_start + dep_idx].expression;
      if (post_expr_is_dangling(a, pctx, dep_e)) {
        error_span(call_span, s, errors,
                   "retained argument references an inner-region allocation whose region has already ended");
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
          if (dyn_type_is_pointer(underlying_type(a, a->locals[scope_loc].type)) &&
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
            error_span(call_span, s, errors,
                       "cannot store region-allocated value into a global");
          } else if (active_o != UINT32_MAX && scope_loc != active_o && scope_owner != active_o) {
            if (!local_in_active) {
              error_span(call_span, s, errors,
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
            error_span(call_span, s, errors,
                       "cannot call retaining function inside a shorter-lived inner region than its owner");
          }
        }
      } else if ((flags & DYN_TIE_FLAG_OWNER_FIELD_REGION) && in_reg) {
        if (own_is_global) {
          error_span(call_span, s, errors,
                     "cannot store region-allocated value into a global");
        } else if (active_o != UINT32_MAX && scope_loc != active_o && scope_owner != active_o) {
          if (!local_in_active) {
            error_span(call_span, s, errors,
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
          error_span(call_span, s, errors,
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
        uint32_t dd = 0, do_owner = UINT32_MAX;
        bool d_stack = false;
        post_dep_lifetime(sema, a, pctx, a->items[item_start + dep_idx].expression, addr_esc,
                          &dd, &do_owner, &d_stack);
        if (own_is_global) {
          if (d_stack)
            error_span(call_span, s, errors,
                       "retained argument references local stack storage that does not outlive the call");
          else if (dd > 0)
            error_span(call_span, s, errors,
                       "cannot store region-allocated value into a global");
        } else if (dd > 0 && do_owner != UINT32_MAX && do_owner != active_o &&
                   do_owner != scope_loc && do_owner != scope_owner) {
          error_span(call_span, s, errors,
                     "retained argument borrows from a struct-owned region that may not outlive its owner");
        } else if (scope_is_param && d_stack) {
          error_span(call_span, s, errors,
                     "retained argument references function-local storage passed into a caller's owner");
        } else if (scope_d > 0 && dd > scope_d) {
          error_span(call_span, s, errors,
                     "retained argument escapes its enclosing region or block into an outer owner");
        }
      }
    }
  }
}

static void post_check_container_insert(Sema *sema, DynAstProgram *a, const PostTieCtx *pctx,
                                        DynExprId container_e, DynExprId val_e, DynSpan span,
                                        const char *msg, const DynSource *s, unsigned *errors) {
  uint32_t prev_d = 0, prev_o = UINT32_MAX;
  expr_region_info(sema, a, val_e, &prev_d, &prev_o, 0);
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
    error_span(span, s, errors, "cannot store value allocated in one entity's region into another container");
  else if (vo == UINT32_MAX && vd > td && td > 0)
    error_span(span, s, errors, msg);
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
    if (tie_type_has_region_ptrs(a, e->type, 0) && post_expr_is_dangling(a, pctx, e->left)) {
      error_span(e->span, s, errors,
                 "field references an inner-region allocation whose region has already ended");
    }
  }
  if (!as_lvalue && e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_DEREF && e->left != DYN_NO_EXPR) {
    if (tie_type_has_region_ptrs(a, e->type, 0) && post_expr_is_dangling(a, pctx, e->left)) {
      error_span(e->span, s, errors,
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
      continue;
    }
    if (st->kind == DYN_STMT_ASSIGN) {
      post_check_expr(sema, a, pctx, st->target, s, errors, depth + 1, st->assignment_op == DYN_OP_NONE);
      post_check_expr(sema, a, pctx, st->expression, s, errors, depth + 1, false);
      if (st->target == DYN_NO_EXPR &&
          (st->local_id == UINT32_MAX ||
           (st->local_id < a->local_count && discard_name(a->locals[st->local_id].name, s)))) {
        continue;
      }
      if (st->target != DYN_NO_EXPR && a->expressions[st->target].boolean &&
          expr_map_index(a, st->target)) {
        post_check_container_insert(sema, a, pctx, a->expressions[st->target].left, st->expression,
                                    st->span, "map value escapes its enclosing region into an outer map",
                                    s, errors);
        continue;
      }
      uint32_t prev_d = 0, prev_o = UINT32_MAX;
      expr_region_info(sema, a, st->expression, &prev_d, &prev_o, 0);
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
        if (st->target != DYN_NO_EXPR && global_storage(a, st->target)) {
          error_span(st->span, s, errors, "cannot store region-allocated value into a global");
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
            error_span(st->span, s, errors,
                       "cannot store value allocated in one entity's region into another target");
          } else if (vo == UINT32_MAX) {
            if (vd > td)
              error_span(st->span, s, errors, "value escapes its enclosing region into an outer target");
          }
        }
      }
      continue;
    }
    if (st->kind == DYN_STMT_RETURN || st->kind == DYN_STMT_FAIL) {
      if (st->expression != DYN_NO_EXPR) {
        bool prev_tl = expr_captures_thread_local(a, st->expression, 0);
        uint32_t prev_d = 0, prev_o = UINT32_MAX;
        expr_region_info(sema, a, st->expression, &prev_d, &prev_o, 0);
        post_check_expr(sema, a, pctx, st->expression, s, errors, depth + 1, false);
        uint32_t vd = 0, vo = UINT32_MAX;
        bool vs = false;
        post_expr_region_info(sema, a, pctx, st->expression, &vd, &vo, &vs, false, 0);
        uint32_t max_ret = a->functions[sema->current_function].in_region ? 1 : 0;
        if (vd > max_ret && prev_d <= max_ret) {
          error_span(st->span, s, errors,
                     st->kind == DYN_STMT_FAIL ? "error value escapes its enclosing region"
                                               : "value escapes its enclosing region");
        } else if (vs && !prev_tl) {
          error_span(st->span, s, errors,
                     "returned value escapes its enclosing scope (captures function-local stack storage)");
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

static void sema_infer_and_check_ties(Sema *sema, DynAstProgram *a, const DynSource *s,
                                      unsigned *errors) {
  if (a->function_count == 0) return;

  uint32_t max_locals = 0;
  for (uint32_t f = 0; f < a->function_count; ++f) {
    const DynAstFn *fn = &a->functions[f];
    if (fn->foreign || fn->interface_only || fn->is_generic || fn->asm_only || fn->body_count == 0)
      continue;
    if (fn->local_count > max_locals) max_locals = fn->local_count;
  }
  if (max_locals == 0) return;

  TieRetSummary *ret_summaries = calloc(a->function_count, sizeof(*ret_summaries));
  TieLocal *locals_buf = malloc(max_locals * sizeof(*locals_buf));
  uint32_t if_cap = max_locals <= 128 ? max_locals : 128;
  TieLocal *if_scratch = malloc((size_t)if_cap * 2 * sizeof(*if_scratch));
  if (!ret_summaries || !locals_buf || !if_scratch) {
    free(ret_summaries);
    free(locals_buf);
    free(if_scratch);
    a->allocation_failed = true;
    error_span((DynSpan){0}, s, errors, "out of memory analyzing region ties");
    return;
  }

  for (unsigned iter = 0; iter < 8; ++iter) {
    bool changed = false;
    for (uint32_t f = 0; f < a->function_count; ++f) {
      if (sema_infer_fn_ties(a, f, ret_summaries, locals_buf, if_scratch, if_cap)) changed = true;
    }
    if (!changed) break;
  }
  free(locals_buf);
  free(if_scratch);

  PostLocal *post_locals = malloc(max_locals * sizeof(*post_locals));
  if (!post_locals) {
    free(ret_summaries);
    a->allocation_failed = true;
    error_span((DynSpan){0}, s, errors, "out of memory verifying region ties");
    return;
  }

  for (uint32_t f = 0; f < a->function_count; ++f) {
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
        .ret_summaries = ret_summaries,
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
  free(post_locals);
  free(ret_summaries);
  sema->current_function = UINT32_MAX;
  sema->region_depth = 0;
  sema->block_depth = 0;
}
