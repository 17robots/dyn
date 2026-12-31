#include "sema_internal.h"

/* Compile-time statement expansion (`#if`, `#for`, `#case`), `#type(...)`
   evaluation callback, and `case` pattern/exhaustiveness checking. */

static void error_missing_variants(DynAstProgram *a, DynSpan span, const DynSource *s, unsigned *errors,
                                   const char *m, DynType subject, const bool *seen);
static bool interval_overlap(const DynAstPattern *a, const DynAstPattern *b) {
  if (a->is_signed) {
    int64_t af = (int64_t)a->first_value, al = (int64_t)a->last_value,
            bf = (int64_t)b->first_value, bl = (int64_t)b->last_value;
    return af <= bl && bf <= al;
  }
  return a->first_value <= b->last_value && b->first_value <= a->last_value;
}
static bool sema_reserve_case_arms(DynAstProgram *a, size_t extra) {
  if (a->case_arm_count + extra <= a->case_arm_capacity) return true;
  size_t cap = a->case_arm_capacity ? a->case_arm_capacity * 2 : 32;
  while (cap < a->case_arm_count + extra) cap *= 2;
  DynAstCaseArm *p = realloc(a->case_arms, cap * sizeof(*p));
  if (!p) { a->allocation_failed = true; return false; }
  a->case_arms = p;
  a->case_arm_capacity = cap;
  return true;
}
static bool sema_reserve_patterns(DynAstProgram *a, size_t extra) {
  if (a->pattern_count + extra <= a->pattern_capacity) return true;
  size_t cap = a->pattern_capacity ? a->pattern_capacity * 2 : 32;
  while (cap < a->pattern_count + extra) cap *= 2;
  DynAstPattern *p = realloc(a->patterns, cap * sizeof(*p));
  if (!p) { a->allocation_failed = true; return false; }
  a->patterns = p;
  a->pattern_capacity = cap;
  return true;
}
static bool sema_charge_comptime_expansion(Sema *sema, DynAstProgram *a, DynSpan span,
                                           uint32_t delta, const DynSource *s, unsigned *errors) {
  if (sema->comptime_budget_exceeded) return false;
  if (sema->comptime_first_unroll_span.end_byte == 0)
    sema->comptime_first_unroll_span = span;
  if (delta == 0) delta = 1;
  if ((uint64_t)sema->comptime_expanded_stmts + delta > DYN_COMPTIME_MAX_EXPANDED_STMTS) {
    sema->comptime_budget_exceeded = true;
    const char *fname = "<function>";
    char fbuf[128];
    if (sema->current_function < a->function_count) {
      DynSpan fn = a->functions[sema->current_function].name;
      size_t off = dyn_module_prefix_length(s->text + fn.start_byte, fn.end_byte - fn.start_byte);
      size_t len = (fn.end_byte - fn.start_byte) - off;
      if (len >= sizeof(fbuf)) len = sizeof(fbuf) - 1;
      memcpy(fbuf, s->text + fn.start_byte + off, len);
      fbuf[len] = '\0';
      fname = fbuf;
    }
    sema_error_format(span, s, errors,
                 "compile-time expansion in `%s` exceeded %u statements; use a runtime `for` loop for large or nested iterations",
                 fname, DYN_COMPTIME_MAX_EXPANDED_STMTS);
    if (sema->comptime_for_depth > 1) {
      char note[160];
      snprintf(note, sizeof(note), "expanded inside outer `#for` here (at iteration %llu of %llu)",
               (unsigned long long)(sema->comptime_for_stack[0].iter + 1),
               (unsigned long long)sema->comptime_for_stack[0].total);
      sema_note_span(sema->comptime_for_stack[0].span, s, note);
    }
    return false;
  }
  sema->comptime_expanded_stmts += delta;
  return true;
}
static bool sema_expr_is_comptime_dependent(const Sema *sema, const DynAstProgram *a, DynExprId id,
                                            const DynSource *s, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 64) return false;
  const DynAstExpr *e = &a->expressions[id];
  if (e->boolean_reflection || e->kind == DYN_EXPR_TYPEOF || e->kind == DYN_EXPR_METAOF ||
      e->kind == DYN_EXPR_HAS_META || e->kind == DYN_EXPR_COMPTIME_MEMBER)
    return true;
  if (e->kind == DYN_EXPR_NAME) {
    if (sema_find_comptime_var(sema, e->span, s)) return true;
    if (e->integer < a->local_count &&
        (a->locals[e->integer].has_const_typeof ||
         (a->locals[e->integer].has_const_init &&
          sema_expr_is_comptime_dependent(sema, a, a->locals[e->integer].const_init, s, depth + 1))))
      return true;
  }
  if (e->kind == DYN_EXPR_GLOBAL && e->integer < a->global_count && a->globals[e->integer].is_const &&
      sema_expr_is_comptime_dependent(sema, a, a->globals[e->integer].initializer, s, depth + 1))
    return true;
  if (e->left != DYN_NO_EXPR && sema_expr_is_comptime_dependent(sema, a, e->left, s, depth + 1))
    return true;
  if (e->right != DYN_NO_EXPR && sema_expr_is_comptime_dependent(sema, a, e->right, s, depth + 1))
    return true;
  return false;
}
static uint32_t sema_expr_nonconst_typeof_local(const DynAstProgram *a, DynExprId id, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 64) return UINT32_MAX;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_NAME && e->integer < a->local_count &&
      a->locals[e->integer].from_static_typeof && !a->locals[e->integer].is_const)
    return (uint32_t)e->integer;
  uint32_t r = sema_expr_nonconst_typeof_local(a, e->left, depth + 1);
  if (r != UINT32_MAX) return r;
  return sema_expr_nonconst_typeof_local(a, e->right, depth + 1);
}
static bool sema_eval_comptime_bool(Sema *sema, DynAstProgram *a, DynExprId id,
                                    const DynSource *s, unsigned *errors,
                                    bool *out_val, bool *out_dep, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 64) return false;
  if (sema_expr_is_comptime_dependent(sema, a, id, s, 0)) *out_dep = true;
  DynAstExpr e = a->expressions[id];
  if (e.kind == DYN_EXPR_UNARY && e.op == DYN_OP_NOT) {
    bool inner = false;
    if (!sema_eval_comptime_bool(sema, a, e.left, s, errors, &inner, out_dep, depth + 1))
      return false;
    *out_val = !inner;
    return true;
  }
  if (e.kind == DYN_EXPR_BINARY && (e.op == DYN_OP_LOGICAL_AND || e.op == DYN_OP_LOGICAL_OR)) {
    bool lhs = false;
    if (!sema_eval_comptime_bool(sema, a, e.left, s, errors, &lhs, out_dep, depth + 1))
      return false;
    if (e.op == DYN_OP_LOGICAL_AND && !lhs) { *out_val = false; return true; }
    if (e.op == DYN_OP_LOGICAL_OR && lhs) { *out_val = true; return true; }
    bool rhs = false;
    if (!sema_eval_comptime_bool(sema, a, e.right, s, errors, &rhs, out_dep, depth + 1))
      return false;
    *out_val = rhs;
    return true;
  }
  DynType t = sema_check_expr(sema, a, id, s, errors, DYN_TYPE_BOOL);
  if (t == DYN_TYPE_ERROR) return false;
  if (t != DYN_TYPE_BOOL) {
    sema_error_span(a->expressions[id].span, s, errors, "#if condition must be bool");
    return false;
  }
  if (a->expressions[id].boolean_reflection) *out_dep = true;
  int v = sema_assert_value(a, id, 0);
  if (v < 0) {
    uint32_t ncl = sema_expr_nonconst_typeof_local(a, id, 0);
    if (ncl != UINT32_MAX) {
      DynSpan ln = a->locals[ncl].name;
      char msg[256];
      snprintf(msg, sizeof(msg),
               "#if condition uses '%.*s' which holds #typeof(...) without 'const'; declare 'const %.*s := #typeof(...)' to evaluate at compile time",
               (int)(ln.end_byte - ln.start_byte), s->text + ln.start_byte,
               (int)(ln.end_byte - ln.start_byte), s->text + ln.start_byte);
      sema_error_span(a->expressions[id].span, s, errors, msg);
    } else {
      sema_error_span(a->expressions[id].span, s, errors, "#if condition must be a compile-time constant bool");
    }
    return false;
  }
  *out_val = v != 0;
  return true;
}
static bool sema_valid_reflected_type(const DynAstProgram *a, DynType t) {
  if (t == DYN_TYPE_INFER || t == DYN_TYPE_ERROR || t == DYN_TYPE_VOID) return false;
  if (t < DYN_TYPE_STRUCT_BASE) return t <= DYN_TYPE_REGION;
  if (dyn_type_is_struct(t)) return (t - DYN_TYPE_STRUCT_BASE) < a->struct_count;
  if (dyn_type_is_enum(t)) return (t - DYN_TYPE_ENUM_BASE) < a->enum_count;
  if (dyn_type_is_pointer(t)) return (t - DYN_TYPE_POINTER_BASE) < a->pointer_count;
  if (dyn_type_is_array(t)) return (t - DYN_TYPE_ARRAY_BASE) < a->array_count;
  if (dyn_type_is_slice(t)) return (t - DYN_TYPE_SLICE_BASE) < a->slice_count;
  if (dyn_type_is_function(t)) return (t - DYN_TYPE_FN_BASE) < a->fn_type_count;
  return false;
}
DynType sema_eval_type_id_cb(void *ctx, void *prog, DynExprId expr,
                                    const DynSource *s, unsigned *errors) {
  Sema *sema = (Sema *)ctx;
  DynAstProgram *a = (DynAstProgram *)prog;
  if (expr == DYN_NO_EXPR || expr >= a->expression_count) return DYN_TYPE_ERROR;
  DynSpan sp = a->expressions[expr].span;
  DynType t = sema_check_expr(sema, a, expr, s, errors, DYN_TYPE_U64);
  if (t == DYN_TYPE_ERROR) return DYN_TYPE_ERROR;
  if (!sema_integer(sema, t)) {
    sema_error_span(sp, s, errors, "#type(...) requires a compile-time u64 type_id");
    return DYN_TYPE_ERROR;
  }
  ConstantUInt v = sema_constant_uint_at(a, expr, 64);
  if (!v.valid || v.overflow) {
    sema_error_span(sp, s, errors, "#type(...) requires a compile-time constant type_id");
    return DYN_TYPE_ERROR;
  }
  DynType resolved = (DynType)v.value;
  if ((uint64_t)resolved != v.value || !sema_valid_reflected_type(a, resolved)) {
    sema_error_span(sp, s, errors, "#type(...) received invalid or absent type_id");
    return DYN_TYPE_ERROR;
  }
  return resolved;
}
static bool sema_lower_comptime_block_ctx(Sema *sema, DynAstProgram *a, const DynSource *s,
                                          uint32_t fn_id, uint32_t ref_idx, uint32_t loop_depth,
                                          bool from_unroll, unsigned *errors,
                                          uint32_t *out_start, uint32_t *out_count) {
  DynType (*prev_fn)(void *, void *, DynExprId, const DynSource *, unsigned *) = a->eval_type_id;
  void *prev_ctx = a->eval_type_id_ctx;
  unsigned prev_ie = a->instance_errors;
  DynSpan saved_an[32];
  DynType saved_at[32];
  uint32_t saved_ac = a->local_alias_count;
  if (saved_ac) {
    memcpy(saved_an, a->local_alias_names, saved_ac * sizeof(*saved_an));
    memcpy(saved_at, a->local_alias_types, saved_ac * sizeof(*saved_at));
  }
  a->local_alias_count = sema->local_alias_count;
  for (uint32_t i = 0; i < sema->local_alias_count; ++i) {
    a->local_alias_names[i] = sema->local_aliases[i].name;
    a->local_alias_types[i] = sema->local_aliases[i].type;
  }
  a->eval_type_id = sema_eval_type_id_cb;
  a->eval_type_id_ctx = sema;
  bool ok = ast_lower_comptime_block(a, s, fn_id, ref_idx, loop_depth, from_unroll,
                                     errors, out_start, out_count);
  a->eval_type_id = prev_fn;
  a->eval_type_id_ctx = prev_ctx;
  a->local_alias_count = saved_ac;
  if (saved_ac) {
    memcpy(a->local_alias_names, saved_an, saved_ac * sizeof(*saved_an));
    memcpy(a->local_alias_types, saved_at, saved_ac * sizeof(*saved_at));
  }
  if (a->instance_errors > prev_ie && errors) *errors += (a->instance_errors - prev_ie);
  return ok;
}
static uint32_t sema_lower_comptime_if_ctx(Sema *sema, DynAstProgram *a, const DynSource *s,
                                           uint32_t fn_id, uint32_t ref_idx, bool take_then,
                                           uint32_t loop_depth, bool from_unroll, unsigned *errors,
                                           uint32_t *out_start, uint32_t *out_count) {
  DynType (*prev_fn)(void *, void *, DynExprId, const DynSource *, unsigned *) = a->eval_type_id;
  void *prev_ctx = a->eval_type_id_ctx;
  unsigned prev_ie = a->instance_errors;
  DynSpan saved_an[32];
  DynType saved_at[32];
  uint32_t saved_ac = a->local_alias_count;
  if (saved_ac) {
    memcpy(saved_an, a->local_alias_names, saved_ac * sizeof(*saved_an));
    memcpy(saved_at, a->local_alias_types, saved_ac * sizeof(*saved_at));
  }
  a->local_alias_count = sema->local_alias_count;
  for (uint32_t i = 0; i < sema->local_alias_count; ++i) {
    a->local_alias_names[i] = sema->local_aliases[i].name;
    a->local_alias_types[i] = sema->local_aliases[i].type;
  }
  a->eval_type_id = sema_eval_type_id_cb;
  a->eval_type_id_ctx = sema;
  uint32_t r = ast_lower_comptime_if_branch(a, s, fn_id, ref_idx, take_then, loop_depth,
                                            from_unroll, errors, out_start, out_count);
  a->eval_type_id = prev_fn;
  a->eval_type_id_ctx = prev_ctx;
  a->local_alias_count = saved_ac;
  if (saved_ac) {
    memcpy(a->local_alias_names, saved_an, saved_ac * sizeof(*saved_an));
    memcpy(a->local_alias_types, saved_at, saved_ac * sizeof(*saved_at));
  }
  if (a->instance_errors > prev_ie && errors) *errors += (a->instance_errors - prev_ie);
  return r;
}
bool sema_expand_comptime_if(Sema *sema, DynAstProgram *a, uint32_t stmt_id,
                                    const DynSource *s, unsigned *errors) {
  SEMA_SERIAL_ONLY(return false);
  DynAstStmt snap = a->statements[stmt_id];
  uint32_t ref_idx = snap.body_start;
  bool cond_val = false;
  bool dep = (sema->current_function < a->function_count && a->functions[sema->current_function].is_instance) ||
             sema->comptime_var_count > 0;
  bool ok = sema_eval_comptime_bool(sema, a, snap.expression, s, errors, &cond_val, &dep, 0);
  if (ok && !dep && s->context.vet) {
    ast_record_comptime_vet(a, (DynAstComptimeVet){
        .span = snap.span, .fn_id = sema->current_function,
        .kind = DYN_COMPTIME_VET_IF_CONSTANT, .taken_branch = cond_val});
  }
  uint32_t bstart = (uint32_t)a->child_count, bcount = 0;
  if (ok) {
    (void)sema_lower_comptime_if_ctx(sema, a, s, sema->current_function, ref_idx, cond_val,
                                     snap.loop_depth, snap.from_unroll, errors, &bstart, &bcount);
  }
  DynExprId true_e = sema_push_expr(a, (DynAstExpr){
      .kind = DYN_EXPR_BOOL, .type = DYN_TYPE_BOOL, .boolean = true,
      .span = snap.span, .left = DYN_NO_EXPR, .right = DYN_NO_EXPR});
  DynAstStmt *st = &a->statements[stmt_id];
  st->kind = DYN_STMT_IF;
  st->is_comptime = false;
  st->bare_block = true;
  st->expression = true_e;
  st->body_start = bstart;
  st->body_count = bcount;
  st->else_start = 0;
  st->else_count = 0;
  return ok && bcount > 0 ? sema_block(sema, a, bstart, bcount, s, errors, true) : false;
}
bool sema_expand_comptime_for(Sema *sema, DynAstProgram *a, uint32_t stmt_id,
                                     const DynSource *s, unsigned *errors) {
  SEMA_SERIAL_ONLY(return false);
  DynAstStmt snap = a->statements[stmt_id];
  uint32_t ref_idx = snap.body_start;
  bool discard_val = sema_discard_name(snap.name, s);
  bool has_idx = snap.for_index;
  bool discard_idx = has_idx && sema_discard_name(snap.index_name, s);
  if (!discard_val) {
    const char *conflict = sema_local_name_conflict(sema, a, snap.name, s, true);
    if (conflict) { sema_error_span(snap.name, s, errors, conflict); return false; }
  }
  if (has_idx && !discard_idx) {
    if (!discard_val && dyn_span_text_equal(snap.name, snap.index_name, s)) {
      sema_error_span(snap.index_name, s, errors, "duplicate '#for' binding name");
      return false;
    }
    const char *conflict = sema_local_name_conflict(sema, a, snap.index_name, s, true);
    if (conflict) { sema_error_span(snap.index_name, s, errors, conflict); return false; }
  }
  enum { CTFOR_NONE, CTFOR_RANGE, CTFOR_FIELDS, CTFOR_VARIANTS, CTFOR_ARRAY } mode = CTFOR_NONE;
  uint64_t count = 0;
  DynType elem_type = DYN_TYPE_ERROR;
  DynType owner_type = DYN_TYPE_ERROR;
  uint64_t range_start = 0;
  bool range_signed = false;
  DynExprId arr_expr = DYN_NO_EXPR;
  if (snap.for_range) {
    DynType rtype = DYN_TYPE_ERROR;
    bool fl = sema_range_bound_literal(sema, a, snap.target, s);
    bool ll = sema_range_bound_literal(sema, a, snap.expression, s);
    if (snap.declared_type != DYN_TYPE_INFER) {
      rtype = snap.declared_type;
      DynType lt = sema_check_expr(sema, a, snap.target, s, errors, rtype);
      DynType rt = sema_check_expr(sema, a, snap.expression, s, errors, rtype);
      if (lt != rtype && lt != DYN_TYPE_ERROR && sema_can_convert(sema, a, lt, rtype)) lt = rtype;
      if (rt != rtype && rt != DYN_TYPE_ERROR && sema_can_convert(sema, a, rt, rtype)) rt = rtype;
      if (lt != rtype || rt != rtype) rtype = DYN_TYPE_ERROR;
    } else if (fl && ll) {
      if (a->expressions[snap.target].kind == DYN_EXPR_UNARY ||
          a->expressions[snap.expression].kind == DYN_EXPR_UNARY) {
        sema_error_span(snap.span, s, errors,
                        "negative literal range needs a typed binding, such as '#for i: i32 in'");
        return false;
      }
      rtype = DYN_TYPE_USIZE;
      if (sema_check_expr(sema, a, snap.target, s, errors, rtype) != rtype ||
          sema_check_expr(sema, a, snap.expression, s, errors, rtype) != rtype)
        rtype = DYN_TYPE_ERROR;
    } else if (fl) {
      rtype = sema_check_expr(sema, a, snap.expression, s, errors, DYN_TYPE_INFER);
      DynType lt = sema_check_expr(sema, a, snap.target, s, errors, rtype);
      if (lt != rtype && lt != DYN_TYPE_ERROR && sema_can_convert(sema, a, lt, rtype)) lt = rtype;
      if (lt != rtype) rtype = DYN_TYPE_ERROR;
    } else {
      DynType lt = sema_check_expr(sema, a, snap.target, s, errors, DYN_TYPE_INFER);
      DynType rt = sema_check_expr(sema, a, snap.expression, s, errors, lt);
      if (lt == rt) rtype = lt;
      else if (lt != DYN_TYPE_ERROR && rt != DYN_TYPE_ERROR && sema_integer(sema, lt) && sema_integer(sema, rt)) {
        if (sema_lossless(sema, rt, lt)) rtype = lt;
        else if (sema_lossless(sema, lt, rt)) rtype = rt;
      }
    }
    if (rtype == DYN_TYPE_ERROR || !sema_integer(sema, rtype)) {
      if (rtype != DYN_TYPE_ERROR)
        sema_error_span(snap.span, s, errors, "#for range bounds must be integers");
      return false;
    }
    elem_type = rtype;
    range_signed = sema_signed_int(sema, rtype);
    if (range_signed) {
      ConstantInt lo = sema_constant_int_at(a, snap.target, 32);
      ConstantInt hi = sema_constant_int_at(a, snap.expression, 32);
      if (!lo.valid || !hi.valid) {
        sema_error_span(snap.span, s, errors, "#for range bounds must be compile-time integer constants");
        return false;
      }
      range_start = (uint64_t)lo.value;
      if (lo.value < hi.value || (snap.for_inclusive && lo.value == hi.value)) {
        uint64_t diff = (uint64_t)hi.value - (uint64_t)lo.value;
        count = snap.for_inclusive ? (diff == UINT64_MAX ? UINT64_MAX : diff + 1) : diff;
      }
    } else {
      ConstantUInt lo = sema_constant_uint_at(a, snap.target, 32);
      ConstantUInt hi = sema_constant_uint_at(a, snap.expression, 32);
      if (!lo.valid || !hi.valid) {
        sema_error_span(snap.span, s, errors, "#for range bounds must be compile-time integer constants");
        return false;
      }
      range_start = lo.value;
      if (lo.value < hi.value || (snap.for_inclusive && lo.value == hi.value)) {
        uint64_t diff = hi.value - lo.value;
        count = snap.for_inclusive ? (diff == UINT64_MAX ? UINT64_MAX : diff + 1) : diff;
      }
    }
    mode = CTFOR_RANGE;
  } else if (snap.target != DYN_NO_EXPR) {
    DynAstExpr te = a->expressions[snap.target];
    bool is_fields_or_variants =
        te.kind == DYN_EXPR_FIELD && te.left != DYN_NO_EXPR &&
        (sema_span_is(te.span, s, "fields") || sema_span_is(te.span, s, "variants"));
    DynType reflected_subj = DYN_TYPE_ERROR;
    if (is_fields_or_variants) {
      DynAstExpr base_e = a->expressions[te.left];
      if (base_e.kind == DYN_EXPR_TYPEOF) {
        reflected_subj = base_e.boolean ? (DynType)base_e.integer
                                        : sema_check_expr(sema, a, base_e.left, s, errors, DYN_TYPE_INFER);
        if (reflected_subj == DYN_TYPE_ERROR) return false;
      } else if (base_e.kind == DYN_EXPR_NAME) {
        uint32_t loc = sema_find_local(sema, a, base_e.span, s);
        if (loc != UINT32_MAX && a->locals[loc].has_const_typeof) {
          reflected_subj = a->locals[loc].const_typeof_type;
        } else if (loc != UINT32_MAX && a->locals[loc].from_static_typeof && !a->locals[loc].is_const) {
          DynSpan ln = a->locals[loc].name;
          char msg[256];
          snprintf(msg, sizeof(msg),
                   "local '%.*s' holds #typeof(...) but is not 'const'; declare 'const %.*s := #typeof(...)' to iterate at compile time",
                   (int)(ln.end_byte - ln.start_byte), s->text + ln.start_byte,
                   (int)(ln.end_byte - ln.start_byte), s->text + ln.start_byte);
          sema_error_span(base_e.span, s, errors, msg);
          return false;
        }
      }
    }
    if (is_fields_or_variants && reflected_subj != DYN_TYPE_ERROR) {
      /* Ensure the iterable expression and its base are typed so IR validation
         never sees an untyped orphan expression in a->expressions[]. */
      (void)sema_check_expr(sema, a, snap.target, s, errors, DYN_TYPE_INFER);
      bool want_fields = sema_span_is(te.span, s, "fields");
      DynType subj = sema_underlying_type(a, reflected_subj);
      if (want_fields) {
        if (!dyn_type_is_struct(subj) ||
            a->structs[subj - DYN_TYPE_STRUCT_BASE].is_dyn_array ||
            a->structs[subj - DYN_TYPE_STRUCT_BASE].is_map) {
          sema_error_span(snap.span, s, errors, "#for over #typeof(T).fields requires a struct type");
          return false;
        }
        owner_type = subj;
        count = a->structs[subj - DYN_TYPE_STRUCT_BASE].field_count;
        mode = CTFOR_FIELDS;
      } else {
        if (!dyn_type_is_enum(subj)) {
          sema_error_span(snap.span, s, errors, "#for over #typeof(E).variants requires an enum type");
          return false;
        }
        owner_type = subj;
        count = a->enums[subj - DYN_TYPE_ENUM_BASE].variant_count;
        mode = CTFOR_VARIANTS;
      }
    } else {
      DynType seq_t = sema_check_expr(sema, a, snap.target, s, errors, DYN_TYPE_INFER);
      if (seq_t == DYN_TYPE_ERROR) return false;
      DynExprId resolved = snap.target;
      while (resolved != DYN_NO_EXPR && a->expressions[resolved].kind == DYN_EXPR_CONVERT)
        resolved = a->expressions[resolved].left;
      if (resolved != DYN_NO_EXPR && a->expressions[resolved].kind == DYN_EXPR_GLOBAL &&
          a->expressions[resolved].integer < a->global_count &&
          a->globals[a->expressions[resolved].integer].is_const)
        resolved = a->globals[a->expressions[resolved].integer].initializer;
      else if (resolved != DYN_NO_EXPR && a->expressions[resolved].kind == DYN_EXPR_NAME &&
               a->expressions[resolved].integer < a->local_count &&
               a->locals[a->expressions[resolved].integer].has_const_init)
        resolved = a->locals[a->expressions[resolved].integer].const_init;
      if (dyn_type_is_array(seq_t) && resolved != DYN_NO_EXPR &&
          a->expressions[resolved].kind == DYN_EXPR_ARRAY) {
        DynAstArray *arr = &a->arrays[seq_t - DYN_TYPE_ARRAY_BASE];
        elem_type = arr->element;
        count = arr->length;
        arr_expr = resolved;
        mode = CTFOR_ARRAY;
      }
    }
  }
  if (mode == CTFOR_NONE) {
    sema_error_span(snap.span, s, errors,
                    "#for requires a constant range (a..b), #typeof(T).fields, #typeof(E).variants, or a constant array");
    return false;
  }
  if (sema->comptime_for_depth >= 32) {
    sema_error_span(snap.span, s, errors, "#for nesting limit exceeded (max 32)");
    return false;
  }
  uint32_t stack_idx = sema->comptime_for_depth++;
  sema->comptime_for_stack[stack_idx].span = snap.span;
  sema->comptime_for_stack[stack_idx].iter = 0;
  sema->comptime_for_stack[stack_idx].total = count;
  uint32_t *iter_stmts = count ? malloc((size_t)(count > DYN_COMPTIME_MAX_EXPANDED_STMTS ? DYN_COMPTIME_MAX_EXPANDED_STMTS : count) * sizeof(uint32_t)) : NULL;
  uint32_t iter_stmt_count = 0;
  bool any_terminated = false;
  for (uint64_t k = 0; k < count; ++k) {
    sema->comptime_for_stack[stack_idx].iter = k;
    if (sema->comptime_var_count + 2 > 64) {
      sema_error_span(snap.span, s, errors, "too many nested '#for' / '#case' compile-time variables (limit 64)");
      break;
    }
    if (!sema_charge_comptime_expansion(sema, a, snap.span, 1, s, errors)) break;
    uint32_t saved_cv = sema->comptime_var_count;
    if (!discard_val) {
      SemaComptimeVar cv = {0};
      cv.name = snap.name;
      if (mode == CTFOR_RANGE) {
        cv.kind = SEMA_CT_INT;
        cv.type = elem_type;
        cv.is_signed = range_signed;
        cv.int_value = range_signed ? (uint64_t)((int64_t)range_start + (int64_t)k) : (range_start + k);
      } else if (mode == CTFOR_FIELDS) {
        cv.kind = SEMA_CT_FIELD;
        cv.owner_type = owner_type;
        cv.member_index = a->structs[owner_type - DYN_TYPE_STRUCT_BASE].field_start + (uint32_t)k;
        cv.rel_index = (uint32_t)k;
      } else if (mode == CTFOR_VARIANTS) {
        cv.kind = SEMA_CT_VARIANT;
        cv.owner_type = owner_type;
        cv.member_index = a->enums[owner_type - DYN_TYPE_ENUM_BASE].variant_start + (uint32_t)k;
        cv.rel_index = (uint32_t)k;
      } else {
        cv.kind = SEMA_CT_EXPR;
        cv.type = elem_type;
        const DynAstExpr *ae = &a->expressions[arr_expr];
        if (k < ae->item_count) {
          cv.expr_id = a->items[ae->item_start + (uint32_t)k].expression;
        } else if (dyn_type_is_struct(elem_type)) {
          cv.expr_id = sema_fresh_struct(a, elem_type, snap.span);
        } else {
          cv.expr_id = sema_push_expr(a, (DynAstExpr){
              .kind = DYN_EXPR_INT, .type = elem_type, .boolean = true, .span = snap.span,
              .left = DYN_NO_EXPR, .right = DYN_NO_EXPR});
        }
      }
      sema->comptime_vars[sema->comptime_var_count++] = cv;
    }
    if (has_idx && !discard_idx) {
      sema->comptime_vars[sema->comptime_var_count++] = (SemaComptimeVar){
          .name = snap.index_name, .kind = SEMA_CT_INT,
          .type = DYN_TYPE_USIZE, .int_value = k, .is_signed = false};
    }
    uint32_t saved_report_depth = sema_report.comptime_depth;
    if (!sema_work && sema_report.comptime_depth < 16) {
      SemaComptimeFrame *cf = &sema_report.comptime_stack[sema_report.comptime_depth++];
      cf->span = snap.span;
      if (mode == CTFOR_FIELDS) {
        uint32_t fi = a->structs[owner_type - DYN_TYPE_STRUCT_BASE].field_start + (uint32_t)k;
        char oname[64], ftype[64];
        sema_display_type_name(a, owner_type, s, oname, sizeof(oname));
        sema_display_type_name(a, a->fields[fi].type, s, ftype, sizeof(ftype));
        DynSpan fnm = a->fields[fi].name;
        int fnm_len = (int)(fnm.end_byte - fnm.start_byte);
        if (fnm_len > 48) fnm_len = 48;
        snprintf(cf->desc, sizeof(cf->desc),
                 "while expanding #for: field %.48s.%.*s (%.48s), iteration %llu of %llu",
                 oname, fnm_len, s->text + fnm.start_byte,
                 ftype, (unsigned long long)(k + 1), (unsigned long long)count);
      } else if (mode == CTFOR_VARIANTS) {
        uint32_t vi = a->enums[owner_type - DYN_TYPE_ENUM_BASE].variant_start + (uint32_t)k;
        char oname[64];
        sema_display_type_name(a, owner_type, s, oname, sizeof(oname));
        DynSpan vnm = a->variants[vi].name;
        int vnm_len = (int)(vnm.end_byte - vnm.start_byte);
        if (vnm_len > 48) vnm_len = 48;
        snprintf(cf->desc, sizeof(cf->desc),
                 "while expanding #for: variant %.48s.%.*s, iteration %llu of %llu",
                 oname, vnm_len, s->text + vnm.start_byte,
                 (unsigned long long)(k + 1), (unsigned long long)count);
      } else if (mode == CTFOR_RANGE) {
        int nm_len = (int)(snap.name.end_byte - snap.name.start_byte);
        if (nm_len > 48) nm_len = 48;
        if (range_signed)
          snprintf(cf->desc, sizeof(cf->desc),
                   "while expanding #for: %.*s = %lld (iteration %llu of %llu)",
                   nm_len, s->text + snap.name.start_byte,
                   (long long)((int64_t)range_start + (int64_t)k),
                   (unsigned long long)(k + 1), (unsigned long long)count);
        else
          snprintf(cf->desc, sizeof(cf->desc),
                   "while expanding #for: %.*s = %llu (iteration %llu of %llu)",
                   nm_len, s->text + snap.name.start_byte,
                   (unsigned long long)(range_start + k),
                   (unsigned long long)(k + 1), (unsigned long long)count);
      } else {
        snprintf(cf->desc, sizeof(cf->desc),
                 "while expanding #for: iteration %llu of %llu",
                 (unsigned long long)(k + 1), (unsigned long long)count);
      }
    }
    size_t st_before = a->statement_count;
    uint32_t bstart = 0, bcount = 0;
    bool lowered = sema_lower_comptime_block_ctx(sema, a, s, sema->current_function, ref_idx,
                                                 snap.loop_depth, true, errors, &bstart, &bcount);
    uint32_t extra_stmts = (uint32_t)(a->statement_count - st_before);
    if (extra_stmts > 1 && !sema_charge_comptime_expansion(sema, a, snap.span, extra_stmts - 1, s, errors)) {
      sema_report.comptime_depth = saved_report_depth;
      sema->comptime_var_count = saved_cv;
      break;
    }
    if (lowered && el_reserve_stmt(a)) {
      DynExprId true_e = sema_push_expr(a, (DynAstExpr){
          .kind = DYN_EXPR_BOOL, .type = DYN_TYPE_BOOL, .boolean = true,
          .span = snap.span, .left = DYN_NO_EXPR, .right = DYN_NO_EXPR});
      uint32_t blk_id = (uint32_t)a->statement_count++;
      a->statements[blk_id] = (DynAstStmt){
          .kind = DYN_STMT_IF, .bare_block = true, .from_unroll = true,
          .span = snap.span, .expression = true_e, .target = DYN_NO_EXPR,
          .local_id = UINT32_MAX, .target_loop_id = UINT32_MAX,
          .loop_depth = snap.loop_depth, .body_start = bstart, .body_count = bcount};
      bool term = sema_block(sema, a, bstart, bcount, s, errors, true);
      if (term) any_terminated = true;
      if (iter_stmts) iter_stmts[iter_stmt_count++] = blk_id;
    }
    sema_report.comptime_depth = saved_report_depth;
    sema->comptime_var_count = saved_cv;
    if (sema->comptime_budget_exceeded) break;
  }
  --sema->comptime_for_depth;
  uint32_t combined_start = (uint32_t)a->child_count;
  if (iter_stmt_count && el_reserve_children(a, iter_stmt_count)) {
    for (uint32_t i = 0; i < iter_stmt_count; ++i)
      a->children[a->child_count++] = iter_stmts[i];
  } else {
    iter_stmt_count = 0;
  }
  free(iter_stmts);
  DynExprId true_e = sema_push_expr(a, (DynAstExpr){
      .kind = DYN_EXPR_BOOL, .type = DYN_TYPE_BOOL, .boolean = true,
      .span = snap.span, .left = DYN_NO_EXPR, .right = DYN_NO_EXPR});
  DynAstStmt *st = &a->statements[stmt_id];
  st->kind = DYN_STMT_IF;
  st->is_comptime = false;
  st->bare_block = true;
  st->from_unroll = true;
  st->for_range = false;
  st->for_index = false;
  st->target = DYN_NO_EXPR;
  st->expression = true_e;
  st->body_start = combined_start;
  st->body_count = iter_stmt_count;
  st->else_start = 0;
  st->else_count = 0;
  return any_terminated;
}
static bool sema_expand_comptime_case(Sema *sema, DynAstProgram *a, uint32_t stmt_id,
                                      DynType subject, const DynSource *s, unsigned *errors) {
  SEMA_SERIAL_ONLY(return false);
  DynAstEnum en = a->enums[subject - DYN_TYPE_ENUM_BASE];
  uint32_t orig_start = a->statements[stmt_id].case_arm_start;
  uint32_t orig_count = a->statements[stmt_id].case_arm_count;
  DynSpan case_span = a->statements[stmt_id].span;
  bool *covered = calloc(en.variant_count ? en.variant_count : 1, 1);
  if (!covered) { sema_error_out_of_memory(case_span, s, errors); return false; }
  /* First pass: resolve explicit enum variant patterns so wildcard expansion knows remaining variants. */
  for (uint32_t i = 0; i < orig_count; ++i) {
    DynAstCaseArm arm = a->case_arms[orig_start + i];
    if (arm.wildcard) continue;
    for (uint32_t j = 0; j < arm.pattern_count; ++j) {
      DynAstPattern *p = &a->patterns[arm.pattern_start + j];
      if (p->range || p->is_type || p->first == DYN_NO_EXPR) continue;
      sema->in_case_pattern = true;
      DynType t = sema_check_expr(sema, a, p->first, s, errors, subject);
      sema->in_case_pattern = false;
      p = &a->patterns[arm.pattern_start + j];
      DynAstExpr *pe = &a->expressions[p->first];
      if (t == subject && pe->kind == DYN_EXPR_ENUM) {
        p->is_enum = true;
        p->variant = (uint32_t)pe->integer;
        uint32_t rel = p->variant - en.variant_start;
        if (rel < en.variant_count) covered[rel] = true;
      }
    }
  }
  size_t cap = orig_count + en.variant_count + 8;
  DynAstCaseArm *expanded = malloc(cap * sizeof(*expanded));
  if (!expanded) { free(covered); sema_error_out_of_memory(case_span, s, errors); return false; }
  uint32_t exp_count = 0;
  bool saw_wildcard = false;
  bool any_comptime_expand = false;
  for (uint32_t i = 0; i < orig_count; ++i) {
    DynAstCaseArm arm = a->case_arms[orig_start + i];
    if (!arm.comptime_expand) {
      if (exp_count == cap) {
        cap *= 2;
        DynAstCaseArm *tmp = realloc(expanded, cap * sizeof(*expanded));
        if (!tmp) { free(expanded); free(covered); sema_error_out_of_memory(case_span, s, errors); return false; }
        expanded = tmp;
      }
      expanded[exp_count++] = arm;
      continue;
    }
    any_comptime_expand = true;
    if (arm.wildcard) {
      if (saw_wildcard) {
        sema_error_span(arm.span, s, errors, "duplicate _ case arm");
        continue;
      }
      saw_wildcard = true;
      uint32_t added = 0;
      for (uint32_t rv = 0; rv < en.variant_count; ++rv) {
        if (covered[rv]) continue;
        if (!sema_reserve_patterns(a, 1)) { free(expanded); free(covered); return false; }
        uint32_t pat_idx = (uint32_t)a->pattern_count++;
        a->patterns[pat_idx] = (DynAstPattern){
            .span = arm.span, .first = DYN_NO_EXPR, .last = DYN_NO_EXPR,
            .type = subject, .variant = en.variant_start + rv, .is_enum = true};
        DynAstCaseArm ea = arm;
        ea.wildcard = false;
        ea.pattern_start = pat_idx;
        ea.pattern_count = 1;
        ea.comptime_variant = en.variant_start + rv;
        if (exp_count == cap) {
          cap *= 2;
          DynAstCaseArm *tmp = realloc(expanded, cap * sizeof(*expanded));
          if (!tmp) { free(expanded); free(covered); sema_error_out_of_memory(case_span, s, errors); return false; }
          expanded = tmp;
        }
        expanded[exp_count++] = ea;
        ++added;
      }
      if (added == 0)
        sema_error_span(arm.span, s, errors, "_ case arm is unreachable because all cases are covered");
    } else {
      for (uint32_t j = 0; j < arm.pattern_count; ++j) {
        DynAstPattern pat = a->patterns[arm.pattern_start + j];
        if (!pat.is_enum) continue;
        if (!sema_reserve_patterns(a, 1)) { free(expanded); free(covered); return false; }
        uint32_t pat_idx = (uint32_t)a->pattern_count++;
        a->patterns[pat_idx] = (DynAstPattern){
            .span = pat.span, .first = DYN_NO_EXPR, .last = DYN_NO_EXPR,
            .type = subject, .variant = pat.variant, .is_enum = true};
        DynAstCaseArm ea = arm;
        ea.pattern_start = pat_idx;
        ea.pattern_count = 1;
        ea.comptime_variant = pat.variant;
        if (exp_count == cap) {
          cap *= 2;
          DynAstCaseArm *tmp = realloc(expanded, cap * sizeof(*expanded));
          if (!tmp) { free(expanded); free(covered); sema_error_out_of_memory(case_span, s, errors); return false; }
          expanded = tmp;
        }
        expanded[exp_count++] = ea;
      }
    }
  }
  free(covered);
  if (!any_comptime_expand && s->context.vet) {
    ast_record_comptime_vet(a, (DynAstComptimeVet){
        .span = case_span, .fn_id = sema->current_function,
        .kind = DYN_COMPTIME_VET_CASE_NO_EXPAND});
  }
  if (!sema_reserve_case_arms(a, exp_count)) {
    free(expanded);
    sema_error_out_of_memory(case_span, s, errors);
    return false;
  }
  uint32_t new_start = (uint32_t)a->case_arm_count;
  for (uint32_t i = 0; i < exp_count; ++i)
    a->case_arms[a->case_arm_count++] = expanded[i];
  free(expanded);
  a->statements[stmt_id].case_arm_start = new_start;
  a->statements[stmt_id].case_arm_count = exp_count;
  a->statements[stmt_id].is_comptime = false;
  return true;
}
static bool sema_prune_comptime_case(Sema *sema, DynAstProgram *a, uint32_t stmt_id,
                                     DynType subject, bool is_enum, uint32_t enum_variant,
                                     bool is_signed_int, int64_t sval, uint64_t uval,
                                     const DynSource *s, unsigned *errors) {
  SEMA_SERIAL_ONLY(return false);
  DynAstStmt snap = a->statements[stmt_id];
  bool dep = (sema->current_function < a->function_count && a->functions[sema->current_function].is_instance) ||
             sema->comptime_var_count > 0 ||
             sema_expr_is_comptime_dependent(sema, a, snap.expression, s, 0);
  if (!dep && s->context.vet) {
    ast_record_comptime_vet(a, (DynAstComptimeVet){
        .span = snap.span, .fn_id = sema->current_function,
        .kind = DYN_COMPTIME_VET_CASE_CONSTANT});
  }
  uint32_t orig_start = snap.case_arm_start;
  uint32_t orig_count = snap.case_arm_count;
  uint32_t matched_arm = UINT32_MAX;
  uint32_t wildcard_arm = UINT32_MAX;
  bool saw_wildcard = false;
  for (uint32_t i = 0; i < orig_count; ++i) {
    uint32_t arm_idx = orig_start + i;
    DynAstCaseArm arm = a->case_arms[arm_idx];
    if (arm.wildcard) {
      if (saw_wildcard)
        sema_error_span(arm.span, s, errors, "duplicate _ case arm");
      else
        wildcard_arm = arm_idx;
      saw_wildcard = true;
      continue;
    }
    bool arm_matched = false;
    for (uint32_t j = 0; j < arm.pattern_count; ++j) {
      uint32_t pat_idx = arm.pattern_start + j;
      DynAstPattern p = a->patterns[pat_idx];
      if (p.is_type) {
        sema_error_span(p.span, s, errors, "unexpected type pattern in compile-time #case");
        continue;
      }
      if (is_enum) {
        if (p.range || p.first == DYN_NO_EXPR) {
          sema_error_span(p.span, s, errors, "compile-time #case on enum requires enum variant patterns");
          continue;
        }
        sema->in_case_pattern = true;
        DynType pt = sema_check_expr(sema, a, p.first, s, errors, subject);
        sema->in_case_pattern = false;
        DynExprId pe_id = sema_assert_operand(a, p.first);
        if (pt == subject && pe_id != DYN_NO_EXPR && a->expressions[pe_id].kind == DYN_EXPR_ENUM) {
          if ((uint32_t)a->expressions[pe_id].integer == enum_variant)
            arm_matched = true;
        } else if (pt != DYN_TYPE_ERROR) {
          sema_error_span(p.span, s, errors, "case enum pattern type mismatch");
        }
      } else {
        if (p.first == DYN_NO_EXPR) continue;
        DynType pt = sema_check_expr(sema, a, p.first, s, errors, subject);
        if (pt == DYN_TYPE_ERROR) continue;
        if (p.range) {
          DynType lt = sema_check_expr(sema, a, p.last, s, errors, subject);
          if (lt == DYN_TYPE_ERROR) continue;
          if (is_signed_int) {
            ConstantInt lo = sema_constant_int_at(a, p.first, 64), hi = sema_constant_int_at(a, p.last, 64);
            if (!lo.valid || !hi.valid)
              sema_error_span(p.span, s, errors, "case range pattern must be compile-time constant");
            else if (sval >= lo.value && (p.inclusive ? sval <= hi.value : sval < hi.value))
              arm_matched = true;
          } else {
            ConstantUInt lo = sema_constant_uint_at(a, p.first, 64), hi = sema_constant_uint_at(a, p.last, 64);
            if (!lo.valid || !hi.valid)
              sema_error_span(p.span, s, errors, "case range pattern must be compile-time constant");
            else if (uval >= lo.value && (p.inclusive ? uval <= hi.value : uval < hi.value))
              arm_matched = true;
          }
        } else if (is_signed_int) {
          ConstantInt ci = sema_constant_int_at(a, p.first, 64);
          if (!ci.valid)
            sema_error_span(p.span, s, errors, "case integer pattern must be compile-time constant");
          else if (ci.value == sval)
            arm_matched = true;
        } else {
          ConstantUInt cu = sema_constant_uint_at(a, p.first, 64);
          if (!cu.valid)
            sema_error_span(p.span, s, errors, "case integer pattern must be compile-time constant");
          else if (cu.value == uval)
            arm_matched = true;
        }
      }
    }
    if (arm_matched && matched_arm == UINT32_MAX)
      matched_arm = arm_idx;
  }
  if (matched_arm == UINT32_MAX) matched_arm = wildcard_arm;
  uint32_t bstart = (uint32_t)a->child_count, bcount = 0;
  bool ok = true;
  if (matched_arm == UINT32_MAX) {
    sema_error_span(snap.span, s, errors,
                    "compile-time #case does not match any arm; handle the value or add '_'");
    ok = false;
  } else {
    DynAstCaseArm chosen = a->case_arms[matched_arm];
    if (chosen.deferred_body) {
      ok = sema_lower_comptime_block_ctx(sema, a, s, sema->current_function, chosen.body_start,
                                         snap.loop_depth, snap.from_unroll, errors, &bstart, &bcount);
    } else {
      bstart = chosen.body_start;
      bcount = chosen.body_count;
    }
  }
  DynExprId true_e = sema_push_expr(a, (DynAstExpr){
      .kind = DYN_EXPR_BOOL, .type = DYN_TYPE_BOOL, .boolean = true,
      .span = snap.span, .left = DYN_NO_EXPR, .right = DYN_NO_EXPR});
  DynAstStmt *st = &a->statements[stmt_id];
  st->kind = DYN_STMT_IF;
  st->is_comptime = false;
  st->bare_block = true;
  st->expression = true_e;
  st->body_start = bstart;
  st->body_count = bcount;
  st->else_start = 0;
  st->else_count = 0;
  return ok && bcount > 0 ? sema_block(sema, a, bstart, bcount, s, errors, true) : false;
}
bool sema_case_v2(Sema *sema, DynAstProgram *a, DynAstStmt *st,
                         const DynSource *s, unsigned *errors) {
  uint32_t stmt_id = (uint32_t)(st - a->statements);
  DynType subject =
      sema_check_expr(sema, a, st->expression, s, errors, DYN_TYPE_INFER);
  st = &a->statements[stmt_id];
  bool enum_case = dyn_type_is_enum(subject),
       integer_case = sema_integer(sema, subject);
  if (st->is_comptime) {
    bool any_arm_binds = false;
    for (uint32_t i = 0; i < st->case_arm_count; ++i) {
      const DynAstCaseArm *arm = &a->case_arms[st->case_arm_start + i];
      if (arm->binding.end_byte > arm->binding.start_byte ||
          arm->variant_binding.end_byte > arm->variant_binding.start_byte) {
        any_arm_binds = true;
        break;
      }
    }
    if (!any_arm_binds) {
      uint32_t ncl = sema_expr_nonconst_typeof_local(a, st->expression, 0);
      if (ncl != UINT32_MAX) {
        DynSpan ln = a->locals[ncl].name;
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "local '%.*s' holds #typeof(...) but is not 'const'; declare 'const %.*s := #typeof(...)' so '#case' evaluates at compile time",
                 (int)(ln.end_byte - ln.start_byte), s->text + ln.start_byte,
                 (int)(ln.end_byte - ln.start_byte), s->text + ln.start_byte);
        sema_error_span(st->expression < a->expression_count ? a->expressions[st->expression].span : st->span,
                        s, errors, msg);
        st->is_comptime = false;
        return false;
      }
      DynExprId csubj = sema_assert_operand(a, st->expression);
      if (enum_case && !sema_type_is_error_union(a, subject) &&
          csubj != DYN_NO_EXPR && a->expressions[csubj].kind == DYN_EXPR_ENUM &&
          !a->expressions[csubj].item_count) {
        return sema_prune_comptime_case(sema, a, stmt_id, subject, true,
                                        (uint32_t)a->expressions[csubj].integer,
                                        false, 0, 0, s, errors);
      }
      if (integer_case && csubj != DYN_NO_EXPR) {
        if (sema_signed_int(sema, subject)) {
          ConstantInt ci = sema_constant_int_at(a, csubj, 64);
          if (ci.valid && !ci.overflow)
            return sema_prune_comptime_case(sema, a, stmt_id, subject, false, 0,
                                            true, ci.value, 0, s, errors);
        } else {
          ConstantUInt cu = sema_constant_uint_at(a, csubj, 64);
          if (cu.valid && !cu.overflow)
            return sema_prune_comptime_case(sema, a, stmt_id, subject, false, 0,
                                            false, 0, cu.value, s, errors);
        }
      }
    }
    if (!enum_case || sema_type_is_error_union(a, subject)) {
      sema_error_span(st->span, s, errors, "#case requires an enum value or compile-time constant");
      st->is_comptime = false;
      return false;
    }
    if (!sema_expand_comptime_case(sema, a, stmt_id, subject, s, errors))
      return false;
    st = &a->statements[stmt_id];
  } else if (s->context.vet && ((enum_case && !sema_type_is_error_union(a, subject)) || integer_case) &&
             st->expression != DYN_NO_EXPR && st->expression < a->expression_count) {
    const DynAstExpr *se = &a->expressions[st->expression];
    bool reflect_subject = se->boolean_reflection;
    if (se->kind == DYN_EXPR_FIELD && se->left != DYN_NO_EXPR && se->left < a->expression_count) {
      const DynAstExpr *be = &a->expressions[se->left];
      if (be->boolean_reflection ||
          (be->kind == DYN_EXPR_NAME && be->integer < a->local_count && a->locals[be->integer].has_const_typeof) ||
          (be->kind == DYN_EXPR_GLOBAL && be->integer < a->global_count && a->globals[be->integer].is_const &&
           a->globals[be->integer].initializer < a->expression_count &&
           a->expressions[a->globals[be->integer].initializer].boolean_reflection))
        reflect_subject = true;
    }
    if (reflect_subject) {
      bool any_arm_binds = false;
      for (uint32_t i = 0; i < st->case_arm_count; ++i) {
        const DynAstCaseArm *arm = &a->case_arms[st->case_arm_start + i];
        if (arm->binding.end_byte > arm->binding.start_byte ||
            arm->variant_binding.end_byte > arm->variant_binding.start_byte) {
          any_arm_binds = true;
          break;
        }
      }
      if (!any_arm_binds) {
        ast_record_comptime_vet(a, (DynAstComptimeVet){
            .span = st->span, .fn_id = sema->current_function,
            .kind = DYN_COMPTIME_VET_CASE_REFLECT});
      }
    }
  }
  if (subject == DYN_TYPE_ANY) {
    bool wildcard = false, all_terminate = true;
    for (uint32_t i = 0; i < st->case_arm_count; ++i) {
      DynAstCaseArm *arm = &a->case_arms[st->case_arm_start + i];
      if (arm->wildcard) {
        if (wildcard)
          sema_error_span(arm->span, s, errors, "duplicate _ case arm");
        wildcard = true;
      } else if (!arm->pattern_count ||
                 !a->patterns[arm->pattern_start].is_type)
        sema_error_span(arm->span, s, errors,
                   "any case arm requires a type pattern, e.g. i64(n) =>");
      else {
        bool has_bind = arm->binding.end_byte > arm->binding.start_byte;
        if (has_bind && arm->pattern_count != 1)
          sema_error_span(arm->binding, s, errors, "grouped any type patterns cannot bind a value");
        for (uint32_t j = 0; j < arm->pattern_count; ++j) {
          DynAstPattern *p = &a->patterns[arm->pattern_start + j];
          if (!p->is_type) {
            sema_error_span(p->span, s, errors, "any case arm requires a type pattern, e.g. i64(n) =>");
            continue;
          }
          for (uint32_t q = 0; q <= i; ++q) {
            DynAstCaseArm *old = &a->case_arms[st->case_arm_start + q];
            uint32_t lim = q == i ? j : old->pattern_count;
            for (uint32_t m = 0; m < lim; ++m) {
              if (!old->wildcard && a->patterns[old->pattern_start + m].is_type &&
                  sema_reflection_type_id(a, a->patterns[old->pattern_start + m].type) ==
                      sema_reflection_type_id(a, p->type))
                sema_error_span(p->span, s, errors, "duplicate any type pattern");
            }
          }
        }
        DynAstPattern *p = &a->patterns[arm->pattern_start];
        if (has_bind && arm->pattern_count == 1) {
          const char *conflict = sema_local_name_conflict(sema, a, arm->binding, s, true);
          if (conflict)
            sema_error_span(arm->binding, s, errors, conflict);
          else if (sema_reserve_local(a)) {
            if (!arm->pointer_binding && sema_type_is_nocopy(a, p->type, 0)) {
              char pname[256];
              sema_display_type_name(a, p->type, s, pname, sizeof(pname));
              sema_error_format(arm->binding, s, errors,
                           "cannot copy nocopy type '%s' in any case binding", pname);
            }
            arm->local_id = (uint32_t)a->local_count;
            a->locals[a->local_count++] =
                (DynAstLocal){.name = arm->binding,
                              .depth = sema->block_depth + 1,
                              .type = p->type,
                              .active = true,
                              .owner_function = sema->current_function};
          }
        }
      }
      uint32_t arm_local_id = arm->local_id;
      all_terminate = sema_block(sema, a, arm->body_start, arm->body_count, s,
                                 errors, true) &&
                      all_terminate;
      st = &a->statements[stmt_id];
      if (arm_local_id != UINT32_MAX)
        a->locals[arm_local_id].active = false;
    }
    if (!wildcard)
      sema_error_span(st->span, s, errors, "any case requires _ arm");
    return all_terminate;
  }
  DynAstSlice *text = sema_slice_info(a, subject);
  if (text && text->element == DYN_TYPE_U8) {
    sema_error_span(st->span, s, errors, "case on []const u8 is not supported; use str (or #cast(str, bytes))");
    return false;
  }
  if (subject == DYN_TYPE_STRING) {
    /* A text case compares the subject's length and bytes against string
       literals; IR lowering turns it into that chain of comparisons. */
    DynType literal = DYN_TYPE_STRING;
    bool wildcard = false, all_terminate = true;
    uint32_t patterns = 0;
    for (uint32_t i = 0; i < st->case_arm_count; ++i) {
      DynAstCaseArm *arm = &a->case_arms[st->case_arm_start + i];
      if (arm->wildcard) {
        if (wildcard)
          sema_error_span(arm->span, s, errors, "duplicate _ case arm");
        wildcard = true;
      } else patterns += arm->pattern_count;
      if (arm->binding.end_byte > arm->binding.start_byte)
        sema_error_span(arm->binding, s, errors, "a text case arm takes no binding; use the subject");
      for (uint32_t j = 0; j < arm->pattern_count; ++j) {
        DynAstPattern *p = &a->patterns[arm->pattern_start + j];
        if (p->range || p->is_type || p->first == DYN_NO_EXPR) {
          sema_error_span(p->span, s, errors, "a text case pattern must be a string literal or const string");
          continue;
        }
        if (a->expressions[p->first].kind == DYN_EXPR_NAME) {
          uint32_t g = sema_find_global_name(sema, a, a->expressions[p->first].span, s);
          if (g != UINT32_MAX && a->globals[g].is_const &&
              a->globals[g].initializer != DYN_NO_EXPR &&
              a->expressions[a->globals[g].initializer].kind == DYN_EXPR_STRING) {
            a->expressions[p->first].kind = DYN_EXPR_STRING;
            a->expressions[p->first].integer = a->expressions[a->globals[g].initializer].integer;
          }
        }
        if (a->expressions[p->first].kind != DYN_EXPR_STRING) {
          sema_error_span(p->span, s, errors, "a text case pattern must be a string literal or const string");
          continue;
        }
        (void)sema_check_expr(sema, a, p->first, s, errors, literal);
        st = &a->statements[stmt_id];
        arm = &a->case_arms[st->case_arm_start + i];
        p = &a->patterns[arm->pattern_start + j];
        const DynAstString *mine = &a->strings[a->expressions[p->first].integer];
        bool duplicate = false;
        for (uint32_t k = 0; k <= i && !duplicate; ++k) {
          DynAstCaseArm *other = &a->case_arms[st->case_arm_start + k];
          for (uint32_t m = 0; m < other->pattern_count; ++m) {
            DynAstPattern *q = &a->patterns[other->pattern_start + m];
            if (q == p) break;
            if (q->first == DYN_NO_EXPR || a->expressions[q->first].kind != DYN_EXPR_STRING) continue;
            const DynAstString *theirs = &a->strings[a->expressions[q->first].integer];
            if (theirs->length == mine->length &&
                (!mine->length || memcmp(theirs->data, mine->data, mine->length) == 0)) {
              duplicate = true;
              break;
            }
          }
        }
        if (duplicate) sema_error_span(p->span, s, errors, "duplicate case pattern");
      }
      all_terminate = sema_block(sema, a, arm->body_start, arm->body_count, s, errors, true) &&
                      all_terminate;
      st = &a->statements[stmt_id];
    }
    if (!wildcard) {
      sema_error_span(st->span, s, errors, "a text case needs a _ arm");
      return false;
    }
    /* The subject is evaluated once into this unnamed local. */
    if (!sema_reserve_local(a)) {
      sema_error_out_of_memory(st->span, s, errors);
      return false;
    }
    st->local_id = (uint32_t)a->local_count;
    a->locals[a->local_count++] = (DynAstLocal){.type = subject,
                                                .depth = sema->block_depth,
                                                .owner_function = sema->current_function};
    if (patterns > DYN_TEXT_CASE_CHAIN_PATTERNS) {
      /* The matching arm's number, which IR lowering dispatches on. */
      if (!sema_reserve_local(a)) {
        sema_error_out_of_memory(st->span, s, errors);
        return false;
      }
      a->locals[a->local_count++] = (DynAstLocal){.type = DYN_TYPE_U32,
                                                  .depth = sema->block_depth,
                                                  .owner_function = sema->current_function};
    }
    return all_terminate;
  }
  if (sema_type_is_error_union(a, subject)) {
    DynAstEnum u = a->enums[subject - DYN_TYPE_ENUM_BASE];
    uint32_t mcount = u.variant_count;
    uint32_t mem_off[65];
    mem_off[0] = 0;
    for (uint32_t mi = 0; mi < mcount && mi < 64; ++mi) {
      DynType mt = a->variants[u.variant_start + mi].payload_type;
      mem_off[mi + 1] = mem_off[mi] + a->enums[mt - DYN_TYPE_ENUM_BASE].variant_count;
    }
    uint32_t total_vars = mem_off[mcount < 64 ? mcount : 64];
    bool *seen = calloc(total_vars ? total_vars : 1, 1);
    bool wildcard = false, all_terminate = true;
    for (uint32_t i = 0; i < st->case_arm_count; ++i) {
      DynAstCaseArm *arm = &a->case_arms[st->case_arm_start + i];
      if (arm->wildcard) {
        if (wildcard) sema_error_span(arm->span, s, errors, "duplicate _ case arm");
        wildcard = true;
      }
      for (uint32_t j = 0; j < arm->pattern_count; ++j) {
        DynAstPattern *p = &a->patterns[arm->pattern_start + j];
        if (p->range) {
          sema_error_span(p->span, s, errors, "enum case pattern cannot be a range");
          continue;
        }
        if (p->is_type) {
          uint32_t mi = UINT32_MAX;
          for (uint32_t k = 0; k < mcount; ++k)
            if (a->variants[u.variant_start + k].payload_type == p->type) { mi = k; break; }
          if (mi == UINT32_MAX) {
            sema_error_span(p->span, s, errors, "type is not a member of this error union");
            continue;
          }
          p->variant = u.variant_start + mi;
          bool dup = false;
          for (uint32_t v = mem_off[mi]; v < mem_off[mi + 1]; ++v) {
            if (seen[v]) dup = true;
            seen[v] = true;
          }
          if (dup) sema_error_span(p->span, s, errors, "duplicate or overlapping case pattern");
        } else {
          if (p->first == DYN_NO_EXPR ||
              (a->expressions[p->first].kind == DYN_EXPR_ENUM && a->expressions[p->first].left == DYN_NO_EXPR)) {
            sema_error_span(p->span, s, errors, "enum union case patterns must qualify the enum name, e.g. FsErr.NotFound");
            continue;
          }
          uint32_t qenum = sema_expr_enum(a, a->expressions[p->first].left, s);
          if (qenum == UINT32_MAX) {
            sema_error_span(p->span, s, errors, "case pattern must name an enum or enum variant from this union");
            continue;
          }
          DynType member_t = DYN_TYPE_ENUM_BASE + qenum;
          uint32_t mi = UINT32_MAX;
          for (uint32_t k = 0; k < mcount; ++k)
            if (a->variants[u.variant_start + k].payload_type == member_t) { mi = k; break; }
          if (mi == UINT32_MAX) {
            sema_error_span(p->span, s, errors, "enum is not a member of this error union");
            continue;
          }
          sema->union_pattern = true;
          sema->in_case_pattern = true;
          DynType t = sema_check_expr(sema, a, p->first, s, errors, member_t);
          sema->in_case_pattern = false;
          sema->union_pattern = false;
          st = &a->statements[stmt_id];
          arm = &a->case_arms[st->case_arm_start + i];
          p = &a->patterns[arm->pattern_start + j];
          DynAstExpr *pe = &a->expressions[p->first];
          if (t != member_t || pe->kind != DYN_EXPR_ENUM) {
            sema_error_span(p->span, s, errors, "case enum pattern type mismatch");
            continue;
          }
          p->is_enum = true;
          p->type = member_t;
          p->variant = (uint32_t)pe->integer;
          uint32_t rel = p->variant - a->enums[qenum].variant_start;
          if (seen[mem_off[mi] + rel])
            sema_error_span(p->span, s, errors, "duplicate or overlapping case pattern");
          seen[mem_off[mi] + rel] = true;
        }
      }
      bool binding = arm->binding.end_byte > arm->binding.start_byte;
      if (binding) {
        if (arm->wildcard || arm->pattern_count != 1) {
          sema_error_span(arm->binding, s, errors, "payload binding requires one enum or variant pattern");
        } else {
          DynAstPattern *p0 = &a->patterns[arm->pattern_start];
          DynType payload_t = DYN_TYPE_ERROR;
          if (p0->is_type) {
            payload_t = p0->type;
          } else if (p0->is_enum) {
            payload_t = a->variants[p0->variant].payload_type;
            if (payload_t == DYN_TYPE_VOID)
              sema_error_span(arm->binding, s, errors, "payloadless variant cannot bind payload");
          }
          if (payload_t != DYN_TYPE_ERROR && payload_t != DYN_TYPE_VOID) {
            const char *conflict = sema_local_name_conflict(sema, a, arm->binding, s, true);
            if (conflict)
              sema_error_span(arm->binding, s, errors, conflict);
            else if (sema_reserve_local(a)) {
              if (!arm->pointer_binding && sema_type_is_nocopy(a, payload_t, 0) &&
                  sema_expr_is_lvalue(a, st->expression)) {
                char pname[256];
                sema_display_type_name(a, payload_t, s, pname, sizeof(pname));
                sema_error_format(arm->binding, s, errors,
                             "cannot copy nocopy type '%s'; bind '*%.*s' or move with '#take(&x)'",
                             pname, (int)(arm->binding.end_byte - arm->binding.start_byte),
                             s->text + arm->binding.start_byte);
              }
              bool ptr_is_mut = arm->pointer_binding && sema_mutable_case_subject(a, st->expression);
              DynType btype = arm->pointer_binding ? sema_intern_pointer(a, payload_t, !ptr_is_mut) : payload_t;
              arm->local_id = (uint32_t)a->local_count;
              a->locals[a->local_count++] = (DynAstLocal){
                  .name = arm->binding, .depth = sema->block_depth + 1,
                  .type = btype, .active = true, .owner_function = sema->current_function};
            }
          }
        }
      }
      uint32_t arm_local_id = arm->local_id;
      bool arm_is_ptr_borrow = arm->pointer_binding && arm_local_id != UINT32_MAX;
      if (arm_is_ptr_borrow)
        sema_record_borrow_kind(sema, arm_local_id, sema_expr_root_local(a, st->expression),
                                sema_mutable_case_subject(a, st->expression));
      all_terminate = sema_block(sema, a, arm->body_start, arm->body_count, s, errors, true) && all_terminate;
      st = &a->statements[stmt_id];
      if (arm_is_ptr_borrow) sema_clear_borrows_for(sema, arm_local_id);
      if (arm_local_id != UINT32_MAX) a->locals[arm_local_id].active = false;
    }
    bool complete = true;
    uint32_t missing = 0;
    for (uint32_t v = 0; v < total_vars; ++v) {
      if (!seen[v]) { complete = false; ++missing; }
    }
    if (wildcard && complete) {
      sema_error_span(st->span, s, errors, "_ case arm is unreachable because all cases are covered");
    } else if (!wildcard && !complete) {
      char message[1024];
      int used = snprintf(message, sizeof(message), "case is not exhaustive: missing");
      uint32_t listed = 0;
      for (uint32_t mi = 0; mi < mcount && listed < 4; ++mi) {
        DynType mt = a->variants[u.variant_start + mi].payload_type;
        const DynAstEnum *men = &a->enums[mt - DYN_TYPE_ENUM_BASE];
        char mname[128];
        sema_display_type_name(a, mt, s, mname, sizeof(mname));
        for (uint32_t v = 0; v < men->variant_count && listed < 4; ++v) {
          if (seen[mem_off[mi] + v]) continue;
          DynSpan vn = a->variants[men->variant_start + v].name;
          const char *sep = !listed ? " " : listed + 1 == missing ? " and " : ", ";
          used += snprintf(message + used, sizeof(message) - (size_t)used, "%s%s.%.*s",
                           sep, mname, (int)(vn.end_byte - vn.start_byte), s->text + vn.start_byte);
          ++listed;
        }
      }
      if (missing > listed && used > 0 && (size_t)used < sizeof(message))
        snprintf(message + used, sizeof(message) - (size_t)used, " and %u more", missing - listed);
      sema_error_span(st->span, s, errors, message);
    }
    free(seen);
    return all_terminate;
  }
  if (!enum_case && !integer_case) {
    sema_error_span(st->span, s, errors, "case requires integer or enum value");
    return false;
  }
  bool wildcard = false, all_terminate = true;
  /* Copied: checking an arm may instantiate a generic and move the table. */
  DynAstEnum en_value = enum_case ? a->enums[subject - DYN_TYPE_ENUM_BASE] : (DynAstEnum){0};
  DynAstEnum *en = &en_value;
  bool *seen = enum_case ? calloc(en->variant_count, 1) : NULL;
  for (uint32_t i = 0; i < st->case_arm_count; ++i) {
    DynAstCaseArm *arm = &a->case_arms[st->case_arm_start + i];
    if (arm->wildcard) {
      if (wildcard)
        sema_error_span(arm->span, s, errors, "duplicate _ case arm");
      wildcard = true;
    }
    for (uint32_t j = 0; j < arm->pattern_count; ++j) {
      DynAstPattern *p = &a->patterns[arm->pattern_start + j];
      if (enum_case) {
        if (p->range) {
          sema_error_span(p->span, s, errors, "enum case pattern cannot be a range");
          continue;
        }
        if (!(p->is_enum && p->first == DYN_NO_EXPR)) {
          sema->in_case_pattern = true;
          DynType t = sema_check_expr(sema, a, p->first, s, errors, subject);
          sema->in_case_pattern = false;
          st = &a->statements[stmt_id];
          arm = &a->case_arms[st->case_arm_start + i];
          p = &a->patterns[arm->pattern_start + j];
          DynAstExpr *pe = &a->expressions[p->first];
          if (t != subject || pe->kind != DYN_EXPR_ENUM) {
            sema_error_span(p->span, s, errors, "case enum pattern type mismatch");
            continue;
          }
          p->is_enum = true;
          p->variant = (uint32_t)pe->integer;
        }
        uint32_t relative = p->variant - en->variant_start;
        if (seen[relative])
          sema_error_span(p->span, s, errors,
                     "duplicate or overlapping case pattern");
        seen[relative] = true;
      } else {
        p->is_signed = sema_signed_int(sema, subject);
        DynType t = sema_check_expr(sema, a, p->first, s, errors, subject);
        st = &a->statements[stmt_id];
        arm = &a->case_arms[st->case_arm_start + i];
        p = &a->patterns[arm->pattern_start + j];
        bool valid = t == subject;
        if (p->is_signed) {
          ConstantInt lo = sema_constant_int_at(a, p->first, 16);
          valid = valid && lo.valid;
          p->first_value = (uint64_t)lo.value;
          p->last_value = p->first_value;
          if (p->range) {
            DynType ht = sema_check_expr(sema, a, p->last, s, errors, subject);
            st = &a->statements[stmt_id];
            arm = &a->case_arms[st->case_arm_start + i];
            p = &a->patterns[arm->pattern_start + j];
            ConstantInt hi = sema_constant_int_at(a, p->last, 16);
            valid = valid && ht == subject && hi.valid;
            if (valid && (!p->inclusive && hi.value == INT64_MIN))
              valid = false;
            else if (valid)
              p->last_value = (uint64_t)(hi.value - (p->inclusive ? 0 : 1));
          }
        } else {
          ConstantUInt lo = sema_constant_uint_at(a, p->first, 16);
          valid = valid && lo.valid;
          p->first_value = lo.value;
          p->last_value = lo.value;
          if (p->range) {
            DynType ht = sema_check_expr(sema, a, p->last, s, errors, subject);
            st = &a->statements[stmt_id];
            arm = &a->case_arms[st->case_arm_start + i];
            p = &a->patterns[arm->pattern_start + j];
            ConstantUInt hi = sema_constant_uint_at(a, p->last, 16);
            valid = valid && ht == subject && hi.valid;
            if (valid && !p->inclusive && hi.value == 0)
              valid = false;
            else if (valid)
              p->last_value = hi.value - (p->inclusive ? 0 : 1);
          }
        }
        if (!valid) {
          sema_error_span(p->span, s, errors,
                     "case pattern must be compile-time integer constant");
          continue;
        }
        if ((p->is_signed &&
             (int64_t)p->last_value < (int64_t)p->first_value) ||
            (!p->is_signed && p->last_value < p->first_value)) {
          sema_error_span(p->span, s, errors, "case range is empty or reversed");
          continue;
        }
        for (uint32_t ai = 0; ai <= i; ++ai) {
          DynAstCaseArm *old = &a->case_arms[st->case_arm_start + ai];
          uint32_t limit = ai == i ? j : old->pattern_count;
          for (uint32_t q = 0; q < limit; ++q) {
            DynAstPattern *other = &a->patterns[old->pattern_start + q];
            if (interval_overlap(p, other))
              sema_error_span(p->span, s, errors,
                         "duplicate or overlapping case pattern");
          }
        }
      }
    }
    uint32_t arm_idx = st->case_arm_start + i;
    arm = &a->case_arms[arm_idx];
    uint32_t saved_cv = sema->comptime_var_count;
    uint32_t saved_case_depth = sema_report.comptime_depth;
    bool has_vbind = arm->variant_binding.end_byte > arm->variant_binding.start_byte;
    if (arm->comptime_variant != UINT32_MAX && !sema_work && sema_report.comptime_depth < 16) {
      SemaComptimeFrame *cf = &sema_report.comptime_stack[sema_report.comptime_depth++];
      cf->span = arm->span;
      char oname[64];
      sema_display_type_name(a, subject, s, oname, sizeof(oname));
      DynSpan vnm = a->variants[arm->comptime_variant].name;
      int vnm_len = (int)(vnm.end_byte - vnm.start_byte);
      if (vnm_len > 48) vnm_len = 48;
      snprintf(cf->desc, sizeof(cf->desc), "while expanding #case arm %.48s.%.*s",
               oname, vnm_len, s->text + vnm.start_byte);
    }
    if (has_vbind && arm->comptime_variant != UINT32_MAX) {
      if (sema->comptime_var_count < 64) {
        sema->comptime_vars[sema->comptime_var_count++] = (SemaComptimeVar){
            .name = arm->variant_binding, .kind = SEMA_CT_VARIANT,
            .owner_type = subject, .member_index = arm->comptime_variant,
            .rel_index = arm->comptime_variant - en->variant_start};
      }
    }
    if (arm->deferred_body || arm->comptime_expand) {
      uint32_t ref_idx = arm->body_start;
      uint32_t ld = a->statements[stmt_id].loop_depth;
      size_t st_before = a->statement_count;
      uint32_t bstart = 0, bcount = 0;
      if (sema_charge_comptime_expansion(sema, a, arm->span, 1, s, errors)) {
        (void)sema_lower_comptime_block_ctx(sema, a, s, sema->current_function, ref_idx, ld, true, errors, &bstart, &bcount);
        uint32_t extra = (uint32_t)(a->statement_count - st_before);
        if (extra > 1)
          (void)sema_charge_comptime_expansion(sema, a, a->case_arms[arm_idx].span, extra - 1, s, errors);
      }
      st = &a->statements[stmt_id];
      arm = &a->case_arms[arm_idx];
      arm->body_start = bstart;
      arm->body_count = bcount;
      arm->deferred_body = false;
      arm->comptime_expand = false;
    }
    bool binding = arm->binding.end_byte > arm->binding.start_byte;
    bool is_no_payload_sentinel = false;
    if (binding) {
      if (!enum_case || arm->wildcard || arm->pattern_count != 1 ||
          !a->patterns[arm->pattern_start].is_enum)
        sema_error_span(arm->binding, s, errors,
                   "payload binding requires one enum variant pattern");
      else {
        uint32_t v_abs = a->patterns[arm->pattern_start].variant;
        DynAstVariant *v = &a->variants[v_abs];
        if (v->payload_type == DYN_TYPE_VOID) {
          if (arm->comptime_variant != UINT32_MAX) {
            if (sema_local_name_conflict(sema, a, arm->binding, s, true))
              sema_error_span(arm->binding, s, errors,
                         sema_local_name_conflict(sema, a, arm->binding, s, true));
            else if (sema_reserve_local(a)) {
              arm->local_id = (uint32_t)a->local_count;
              a->locals[a->local_count++] =
                  (DynAstLocal){.name = arm->binding,
                                .depth = sema->block_depth + 1,
                                .type = DYN_TYPE_U8,
                                .active = true,
                                .used = true,
                                .no_payload_binding = true,
                                .no_payload_variant = v_abs,
                                .owner_function = sema->current_function};
              is_no_payload_sentinel = true;
            }
          } else {
            sema_error_span(arm->binding, s, errors,
                       "payloadless variant cannot bind payload");
          }
        } else if (sema_local_name_conflict(sema, a, arm->binding, s, true))
          sema_error_span(arm->binding, s, errors,
                     sema_local_name_conflict(sema, a, arm->binding, s, true));
        else if (sema_reserve_local(a)) {
          if (!arm->pointer_binding && sema_type_is_nocopy(a, v->payload_type, 0) &&
              sema_expr_is_lvalue(a, st->expression)) {
            char pname[256];
            sema_display_type_name(a, v->payload_type, s, pname, sizeof(pname));
            sema_error_format(arm->binding, s, errors,
                         "cannot copy nocopy type '%s'; bind '*%.*s' or move with '#take(&x)'",
                         pname, (int)(arm->binding.end_byte - arm->binding.start_byte),
                         s->text + arm->binding.start_byte);
          }
          bool ptr_is_mut = arm->pointer_binding && sema_mutable_case_subject(a, st->expression);
          DynType binding_type = arm->pointer_binding
                                     ? sema_intern_pointer(a, v->payload_type, !ptr_is_mut)
                                     : v->payload_type;
          arm->local_id = (uint32_t)a->local_count;
          a->locals[a->local_count++] =
              (DynAstLocal){.name = arm->binding,
                          .depth = sema->block_depth + 1,
                            .type = binding_type,
                            .active = true,
                            .owner_function = sema->current_function};
        }
      }
    }
    uint32_t arm_body_start = arm->body_start, arm_body_count = arm->body_count;
    uint32_t arm_local_id = arm->local_id;
    bool arm_is_ptr_borrow = arm->pointer_binding && arm_local_id != UINT32_MAX;
    if (arm_is_ptr_borrow)
      sema_record_borrow_kind(sema, arm_local_id, sema_expr_root_local(a, st->expression),
                              sema_mutable_case_subject(a, st->expression));
    all_terminate = sema_block(sema, a, arm_body_start, arm_body_count, s,
                               errors, true) &&
                    all_terminate;
    st = &a->statements[stmt_id];
    arm = &a->case_arms[arm_idx];
    sema_report.comptime_depth = saved_case_depth;
    sema->comptime_var_count = saved_cv;
    if (arm_is_ptr_borrow) sema_clear_borrows_for(sema, arm_local_id);
    if (arm_local_id != UINT32_MAX) {
      a->locals[arm_local_id].active = false;
      if (is_no_payload_sentinel) {
        arm->local_id = UINT32_MAX;
        arm->pointer_binding = false;
      }
    }
  }
  bool complete;
  if (enum_case) {
    complete = true;
    for (uint32_t i = 0; i < en->variant_count; ++i)
      complete = complete && seen[i];
  } else
    complete = false; /* an integer case always needs a _ arm */
  if (wildcard && complete)
    sema_error_span(st->span, s, errors,
               "_ case arm is unreachable because all cases are covered");
  else if (!wildcard && !complete && enum_case)
    error_missing_variants(a, st->span, s, errors, "case is not exhaustive", subject, seen);
  else if (!wildcard && !complete)
    sema_error_span(st->span, s, errors, "an integer or text case needs a _ arm");
  if (enum_case) free(seen);
  return all_terminate;
}
/* "case is not exhaustive: missing Shape.Rect and Shape.Line", naming at
   most four variants. */
static void error_missing_variants(DynAstProgram *a, DynSpan span, const DynSource *s, unsigned *errors,
                                   const char *m, DynType subject, const bool *seen) {
  const DynAstEnum *en = &a->enums[subject - DYN_TYPE_ENUM_BASE];
  char type[384], message[1024];
  sema_display_type_name(a, subject, s, type, sizeof(type));
  uint32_t missing = 0;
  for (uint32_t i = 0; i < en->variant_count; ++i) missing += !seen[i];
  int used = snprintf(message, sizeof(message), "%s: missing", m);
  uint32_t listed = 0;
  for (uint32_t i = 0; i < en->variant_count && listed < 4 && used > 0 && (size_t)used < sizeof(message); ++i) {
    if (seen[i]) continue;
    DynSpan name = a->variants[en->variant_start + i].name;
    const char *separator = !listed ? " " : listed + 1 == missing ? " and " : ", ";
    used += snprintf(message + used, sizeof(message) - (size_t)used, "%s%s.%.*s", separator, type,
                     (int)(name.end_byte - name.start_byte), s->text + name.start_byte);
    ++listed;
  }
  if (missing > listed && used > 0 && (size_t)used < sizeof(message))
    snprintf(message + used, sizeof(message) - (size_t)used, " and %u more", missing - listed);
  sema_error_span(span, s, errors, message);
}

void sema_comptime_emit_vets(const DynAstProgram *a, const DynSource *s) {
  for (size_t vi = 0; vi < a->comptime_vet_count; ++vi) {
    const DynAstComptimeVet *cv = &a->comptime_vets[vi];
    if (cv->kind == DYN_COMPTIME_VET_IF_CONSTANT) {
      if (cv->span.start_byte + 3 <= s->length && !memcmp(s->text + cv->span.start_byte, "#if", 3))
        dyn_diagnostic_fix(s, cv->span.start_byte, cv->span.start_byte, cv->span.start_byte + 3, "if", false);
      sema_vet_note(s, cv->span, false,
                    "#if condition does not depend on generics, #for, #typeof, #has_meta, or #target; use regular `if` so both branches stay typechecked");
    } else if (cv->kind == DYN_COMPTIME_VET_CASE_CONSTANT) {
      if (cv->span.start_byte + 5 <= s->length && !memcmp(s->text + cv->span.start_byte, "#case", 5))
        dyn_diagnostic_fix(s, cv->span.start_byte, cv->span.start_byte, cv->span.start_byte + 5, "case", false);
      sema_vet_note(s, cv->span, false,
                    "#case subject does not depend on generics, #for, #typeof, #has_meta, or #target; use regular `case` so all arms stay typechecked");
    } else if (cv->kind == DYN_COMPTIME_VET_CASE_NO_EXPAND) {
      if (cv->span.start_byte + 5 <= s->length && !memcmp(s->text + cv->span.start_byte, "#case", 5))
        dyn_diagnostic_fix(s, cv->span.start_byte, cv->span.start_byte, cv->span.start_byte + 5, "case", true);
      sema_vet_note(s, cv->span, false,
                    "#case on a runtime enum has no compile-time expanded arms; use regular `case` instead");
    } else if (cv->kind == DYN_COMPTIME_VET_CASE_REFLECT) {
      if (cv->span.start_byte + 4 <= s->length && !memcmp(s->text + cv->span.start_byte, "case", 4))
        dyn_diagnostic_fix(s, cv->span.start_byte, cv->span.start_byte, cv->span.start_byte + 4, "#case", true);
      sema_vet_note(s, cv->span, false,
                    "case subject is a compile-time reflection value; use `#case` to prune unmatched arms at compile time");
    } else if (cv->kind == DYN_COMPTIME_VET_EXPANSION && cv->expanded_stmts > DYN_COMPTIME_VET_THRESHOLD) {
      char msg[256];
      const char *fname = "function";
      char fbuf[96];
      if (cv->fn_id < a->function_count) {
        DynSpan fn = a->functions[cv->fn_id].name;
        size_t off = dyn_module_prefix_length(s->text + fn.start_byte, fn.end_byte - fn.start_byte);
        size_t len = (fn.end_byte - fn.start_byte) - off;
        if (len >= sizeof(fbuf)) len = sizeof(fbuf) - 1;
        memcpy(fbuf, s->text + fn.start_byte + off, len);
        fbuf[len] = '\0';
        fname = fbuf;
      }
      snprintf(msg, sizeof(msg),
               "`%s` expanded %u statements from `#for`/`#case` (threshold %u); consider a runtime `for` loop or a helper function to avoid instruction-cache bloat",
               fname, cv->expanded_stmts, DYN_COMPTIME_VET_THRESHOLD);
      sema_vet_note(s, cv->span, false, msg);
    }
  }
}
