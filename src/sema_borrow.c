#include "sema_internal.h"

/* Local borrow tracking, container iteration-mutation locking, region lifetime
   and escape checking, thread-spawn escape checks, and stack-storage escape
   detection. */

uint32_t sema_expr_root_local(const DynAstProgram *a, DynExprId id) {
  for (unsigned d = 0; d < 32 && id != DYN_NO_EXPR && id < a->expression_count; ++d) {
    const DynAstExpr *e = &a->expressions[id];
    if (e->kind == DYN_EXPR_NAME) return (uint32_t)e->integer;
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
bool sema_type_has_region_drop(DynAstProgram *a, DynType t, unsigned depth);
static uint32_t sema_expr_borrow_source(DynAstProgram *a, DynExprId id) {
  bool saw_address = false;
  bool orig_has_ptrs = id != DYN_NO_EXPR && id < a->expression_count &&
                       sema_type_has_pointers(a, a->expressions[id].type, 0);
  for (unsigned d = 0; d < 32 && id != DYN_NO_EXPR && id < a->expression_count; ++d) {
    const DynAstExpr *e = &a->expressions[id];
    if (e->kind == DYN_EXPR_CONVERT && e->type == DYN_TYPE_ANY && e->boolean && e->left != DYN_NO_EXPR)
      return sema_expr_root_local(a, e->left);
    if ((e->kind == DYN_EXPR_GET || e->kind == DYN_EXPR_SET) && e->left != DYN_NO_EXPR)
      return sema_expr_root_local(a, e->left);
    if (e->kind == DYN_EXPR_SLICE && e->left != DYN_NO_EXPR) {
      DynType bt = a->expressions[e->left].type;
      if (dyn_type_is_pointer(bt)) bt = a->pointers[bt - DYN_TYPE_POINTER_BASE].pointee;
      if (sema_dyn_array_info(a, bt) || sema_map_info(a, bt)) return sema_expr_root_local(a, e->left);
      id = e->left;
      continue;
    }
    if (e->kind == DYN_EXPR_INDEX && e->left != DYN_NO_EXPR) {
      DynType bt = a->expressions[e->left].type;
      if (dyn_type_is_pointer(bt)) bt = a->pointers[bt - DYN_TYPE_POINTER_BASE].pointee;
      if (sema_dyn_array_info(a, bt) || sema_map_info(a, bt)) {
        if (saw_address || sema_type_has_region_drop(a, e->type, 0))
          return sema_expr_root_local(a, e->left);
        break;
      }
      id = e->left;
      continue;
    }
    if (e->kind == DYN_EXPR_FIELD && e->left != DYN_NO_EXPR) {
      DynType bt = a->expressions[e->left].type;
      uint32_t rf = sema_struct_region_field(a, bt);
      if (orig_has_ptrs && rf != UINT32_MAX && e->integer != rf)
        return sema_expr_root_local(a, e->left);
      id = e->left;
      continue;
    }
    if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS) {
      saw_address = true;
      id = e->left;
      continue;
    }
    if (e->kind == DYN_EXPR_CONVERT || e->kind == DYN_EXPR_CAST ||
        e->kind == DYN_EXPR_TRY || e->kind == DYN_EXPR_CATCH ||
        (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_DEREF)) {
      id = e->left;
      continue;
    }
    break;
  }
  return UINT32_MAX;
}
void sema_invalidate_borrows(Sema *sema, uint32_t source_local) {
  if (source_local == UINT32_MAX) return;
  for (uint32_t i = 0; i < sema->borrow_count; ++i)
    if (sema->borrows[i].source_local == source_local)
      sema->borrows[i].invalidated = true;
}
static DynExprId sema_unwrap_place(const DynAstProgram *a, DynExprId id) {
  for (unsigned d = 0; d < 32 && id != DYN_NO_EXPR && id < a->expression_count; ++d) {
    const DynAstExpr *e = &a->expressions[id];
    if (e->kind == DYN_EXPR_CONVERT || e->kind == DYN_EXPR_CAST || e->kind == DYN_EXPR_SLICE ||
        (e->kind == DYN_EXPR_UNARY && (e->op == DYN_OP_ADDRESS || e->op == DYN_OP_DEREF))) {
      id = e->left;
      continue;
    }
    break;
  }
  return id;
}
static bool sema_place_equal(const DynAstProgram *a, const DynSource *s, DynExprId x, DynExprId y, unsigned depth) {
  if (depth > 24) return false;
  x = sema_unwrap_place(a, x);
  y = sema_unwrap_place(a, y);
  if (x == DYN_NO_EXPR || y == DYN_NO_EXPR || x >= a->expression_count || y >= a->expression_count)
    return false;
  const DynAstExpr *ex = &a->expressions[x], *ey = &a->expressions[y];
  if (ex->kind != ey->kind) return false;
  if (ex->kind == DYN_EXPR_NAME || ex->kind == DYN_EXPR_GLOBAL) return ex->integer == ey->integer;
  if (ex->kind == DYN_EXPR_FIELD)
    return dyn_span_text_equal(ex->span, ey->span, s) &&
           sema_place_equal(a, s, ex->left, ey->left, depth + 1);
  return false;
}
static bool sema_place_mutates_iter(const DynAstProgram *a, const DynSource *s,
                                    DynExprId iter_target, DynExprId mut_target) {
  DynExprId cur = sema_unwrap_place(a, iter_target);
  for (unsigned d = 0; d < 24 && cur != DYN_NO_EXPR && cur < a->expression_count; ++d) {
    if (sema_place_equal(a, s, cur, mut_target, 0)) return true;
    const DynAstExpr *e = &a->expressions[cur];
    if (e->kind == DYN_EXPR_FIELD || e->kind == DYN_EXPR_INDEX) {
      cur = sema_unwrap_place(a, e->left);
      continue;
    }
    break;
  }
  return false;
}
static bool sema_root_mutates_iter(const DynAstProgram *a, DynExprId iter_target,
                                   uint32_t local_id, uint32_t global_id) {
  DynExprId cur = sema_unwrap_place(a, iter_target);
  for (unsigned d = 0; d < 24 && cur != DYN_NO_EXPR && cur < a->expression_count; ++d) {
    const DynAstExpr *e = &a->expressions[cur];
    if (local_id != UINT32_MAX && e->kind == DYN_EXPR_NAME && (uint32_t)e->integer == local_id)
      return true;
    if (global_id != UINT32_MAX && e->kind == DYN_EXPR_GLOBAL && (uint32_t)e->integer == global_id)
      return true;
    if (e->kind == DYN_EXPR_FIELD || e->kind == DYN_EXPR_INDEX) {
      cur = sema_unwrap_place(a, e->left);
      continue;
    }
    break;
  }
  return false;
}
void sema_check_iter_mutation(const Sema *sema, const DynAstProgram *a, const DynSource *s,
                                     DynExprId mut_target, DynSpan span, unsigned *errors) {
  for (uint32_t i = 0; i < sema->iter_lock_depth; ++i) {
    if (sema_place_mutates_iter(a, s, sema->iter_locks[i].target, mut_target)) {
      sema_error_span(span, s, errors,
                 sema->iter_locks[i].is_map
                     ? "cannot modify a map while iterating over it"
                     : "cannot modify a dynamic array while iterating over it");
      return;
    }
  }
}
void sema_check_iter_mutation_root(const Sema *sema, const DynAstProgram *a, const DynSource *s,
                                          uint32_t local_id, uint32_t global_id, DynSpan span, unsigned *errors) {
  for (uint32_t i = 0; i < sema->iter_lock_depth; ++i) {
    if (sema_root_mutates_iter(a, sema->iter_locks[i].target, local_id, global_id)) {
      sema_error_span(span, s, errors,
                 sema->iter_locks[i].is_map
                     ? "cannot modify a map while iterating over it"
                     : "cannot modify a dynamic array while iterating over it");
      return;
    }
  }
}
void sema_clear_borrows_for(Sema *sema, uint32_t borrow_local) {
  if (borrow_local == UINT32_MAX) return;
  uint32_t out = 0;
  for (uint32_t i = 0; i < sema->borrow_count; ++i) {
    if (sema->borrows[i].borrow_local != borrow_local)
      sema->borrows[out++] = sema->borrows[i];
  }
  sema->borrow_count = out;
}
bool sema_returns_local_address(Sema *sema, DynAstProgram *a, DynExprId id);
void sema_record_borrow_kind(Sema *sema, uint32_t borrow_local, uint32_t source_local, bool is_enum) {
  if (borrow_local == UINT32_MAX || source_local == UINT32_MAX || borrow_local == source_local) return;
  for (uint32_t i = 0; i < sema->borrow_count; ++i) {
    if (sema->borrows[i].borrow_local == borrow_local &&
        sema->borrows[i].source_local == source_local) {
      sema->borrows[i].invalidated = false;
      sema->borrows[i].is_enum = is_enum;
      return;
    }
  }
  if (sema->borrow_count < 64) {
    sema->borrows[sema->borrow_count].borrow_local = borrow_local;
    sema->borrows[sema->borrow_count].source_local = source_local;
    sema->borrows[sema->borrow_count].invalidated = false;
    sema->borrows[sema->borrow_count].is_enum = is_enum;
    ++sema->borrow_count;
  }
}
void sema_record_borrow(Sema *sema, uint32_t borrow_local, uint32_t source_local) {
  sema_record_borrow_kind(sema, borrow_local, source_local, false);
}
bool sema_type_invalidates_borrows(DynAstProgram *a, DynType t, unsigned depth) {
  if (depth > 16) return false;
  t = sema_underlying_type(a, t);
  if (t == DYN_TYPE_REGION) return true;
  if (sema_dyn_array_info(a, t) || sema_map_info(a, t)) return true;
  if (dyn_type_is_enum(t) && a->enums[t - DYN_TYPE_ENUM_BASE].has_payload) return true;
  if (dyn_type_is_array(t))
    return sema_type_invalidates_borrows(a, a->arrays[t - DYN_TYPE_ARRAY_BASE].element, depth + 1);
  if (dyn_type_is_struct(t)) {
    const DynAstStruct *st = &a->structs[t - DYN_TYPE_STRUCT_BASE];
    for (uint32_t i = 0; i < st->field_count; ++i)
      if (sema_type_invalidates_borrows(a, a->fields[st->field_start + i].type, depth + 1)) return true;
  }
  return false;
}
void sema_record_expr_borrows(Sema *sema, DynAstProgram *a, uint32_t borrow_local,
                                     DynExprId id, unsigned depth) {
  if (depth > 24 || borrow_local == UINT32_MAX || id == DYN_NO_EXPR || id >= a->expression_count)
    return;
  uint32_t bsrc = sema_expr_borrow_source(a, id);
  if (bsrc != UINT32_MAX) {
    sema_record_borrow(sema, borrow_local, bsrc);
    return;
  }
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_NAME) {
    uint32_t src_l = (uint32_t)e->integer;
    uint32_t n = sema->borrow_count;
    for (uint32_t i = 0; i < n; ++i) {
      if (sema->borrows[i].borrow_local == src_l && !sema->borrows[i].invalidated)
        sema_record_borrow_kind(sema, borrow_local, sema->borrows[i].source_local, sema->borrows[i].is_enum);
    }
    return;
  }
  if (e->kind == DYN_EXPR_STRUCT || e->kind == DYN_EXPR_ARRAY || e->kind == DYN_EXPR_ENUM) {
    if (e->kind == DYN_EXPR_ENUM && e->left != DYN_NO_EXPR)
      sema_record_expr_borrows(sema, a, borrow_local, e->left, depth + 1);
    for (uint32_t i = 0; i < e->item_count; ++i)
      sema_record_expr_borrows(sema, a, borrow_local, a->items[e->item_start + i].expression, depth + 1);
    return;
  }
  if (e->kind == DYN_EXPR_CONVERT || e->kind == DYN_EXPR_CAST || e->kind == DYN_EXPR_TRY ||
      e->kind == DYN_EXPR_CATCH || e->kind == DYN_EXPR_FIELD ||
      (e->kind == DYN_EXPR_UNARY && (e->op == DYN_OP_ADDRESS || e->op == DYN_OP_DEREF))) {
    sema_record_expr_borrows(sema, a, borrow_local, e->left, depth + 1);
    if (e->kind == DYN_EXPR_CATCH && !e->boolean && e->right != DYN_NO_EXPR)
      sema_record_expr_borrows(sema, a, borrow_local, e->right, depth + 1);
  }
}
bool sema_expr_borrows_local(const Sema *sema, DynAstProgram *a, DynExprId id,
                                    uint32_t source_local, unsigned depth) {
  if (depth > 24 || source_local == UINT32_MAX || id == DYN_NO_EXPR || id >= a->expression_count)
    return false;
  if (sema_expr_borrow_source(a, id) == source_local) return true;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_NAME) {
    uint32_t lid = (uint32_t)e->integer;
    for (uint32_t i = 0; i < sema->borrow_count; ++i) {
      if (sema->borrows[i].borrow_local == lid && sema->borrows[i].source_local == source_local)
        return true;
    }
    return false;
  }
  if (e->kind == DYN_EXPR_STRUCT || e->kind == DYN_EXPR_ARRAY || e->kind == DYN_EXPR_ENUM) {
    if (e->kind == DYN_EXPR_ENUM && e->left != DYN_NO_EXPR &&
        sema_expr_borrows_local(sema, a, e->left, source_local, depth + 1))
      return true;
    for (uint32_t i = 0; i < e->item_count; ++i) {
      if (sema_expr_borrows_local(sema, a, a->items[e->item_start + i].expression, source_local, depth + 1))
        return true;
    }
    return false;
  }
  if (e->kind == DYN_EXPR_CONVERT || e->kind == DYN_EXPR_CAST || e->kind == DYN_EXPR_TRY ||
      e->kind == DYN_EXPR_CATCH || e->kind == DYN_EXPR_FIELD ||
      (e->kind == DYN_EXPR_UNARY && (e->op == DYN_OP_ADDRESS || e->op == DYN_OP_DEREF))) {
    if (sema_expr_borrows_local(sema, a, e->left, source_local, depth + 1)) return true;
    if (e->kind == DYN_EXPR_CATCH && !e->boolean && e->right != DYN_NO_EXPR)
      return sema_expr_borrows_local(sema, a, e->right, source_local, depth + 1);
    return false;
  }
  return false;
}
void sema_check_call_borrows(Sema *sema, DynAstProgram *a, DynExprId id, uint32_t fn,
                                    uint32_t count, const DynSource *s, unsigned *errors) {
  uint32_t item_start = a->expressions[id].item_start;
  uint32_t param_start = a->functions[fn].param_start;
  bool call_is_raw = dyn_source_span_is_raw(s, a->expressions[id].span.start_byte, a->expressions[id].span.end_byte);
  for (uint32_t i = 0; i < count; ++i) {
    DynType pt = a->params[param_start + i].type;
    DynAstPointer *pi = sema_pointer_info(a, pt);
    if (!pi || pi->is_const) continue;
    DynExprId iarg = a->items[item_start + i].expression;
    if (!sema_type_invalidates_borrows(a, pi->pointee, 0)) continue;
    sema_check_iter_mutation(sema, a, s, iarg, a->expressions[id].span, errors);
    uint32_t mroot = sema_expr_root_local(a, iarg);
    if (mroot == UINT32_MAX) continue;
    for (uint32_t j = 0; j < count; ++j) {
      if (j == i) continue;
      DynExprId jarg = a->items[item_start + j].expression;
      if (!call_is_raw && (sema_expr_borrow_source(a, jarg) == mroot ||
          sema_expr_borrows_local(sema, a, jarg, mroot, 0))) {
        sema_error_span(a->expressions[id].span, s, errors,
                   "cannot pass a mutable container and a borrow from it in the same call");
        break;
      }
    }
    sema_invalidate_borrows(sema, mroot);
  }
}
bool sema_type_has_region_drop(DynAstProgram *a, DynType t, unsigned depth) {
  if (depth > 64 || t == DYN_TYPE_ERROR || t == DYN_TYPE_VOID) return false;
  if (t == DYN_TYPE_REGION) return true;
  if (dyn_type_is_struct(t)) {
    DynAstStruct *st = &a->structs[t - DYN_TYPE_STRUCT_BASE];
    if (st->is_dyn_array) return sema_type_has_region_drop(a, st->elem_type, depth + 1);
    if (st->is_map) return sema_type_has_region_drop(a, st->val_type, depth + 1);
    if (st->is_union) return false;
    for (uint32_t i = 0; i < st->field_count; ++i)
      if (sema_type_has_region_drop(a, a->fields[st->field_start + i].type, depth + 1)) return true;
    return false;
  }
  if (dyn_type_is_array(t))
    return sema_type_has_region_drop(a, a->arrays[t - DYN_TYPE_ARRAY_BASE].element, depth + 1);
  if (dyn_type_is_enum(t)) {
    DynAstEnum *en = &a->enums[t - DYN_TYPE_ENUM_BASE];
    for (uint32_t i = 0; i < en->variant_count; ++i) {
      DynType pt = a->variants[en->variant_start + i].payload_type;
      if (pt != DYN_TYPE_VOID && sema_type_has_region_drop(a, pt, depth + 1)) return true;
    }
  }
  return false;
}
uint32_t sema_struct_region_field(DynAstProgram *a, DynType t) {
  t = sema_underlying_type(a, t);
  if (dyn_type_is_pointer(t)) t = sema_underlying_type(a, a->pointers[t - DYN_TYPE_POINTER_BASE].pointee);
  if (!dyn_type_is_struct(t)) return UINT32_MAX;
  DynAstStruct *st = &a->structs[t - DYN_TYPE_STRUCT_BASE];
  for (uint32_t i = 0; i < st->field_count; ++i)
    if (sema_underlying_type(a, a->fields[st->field_start + i].type) == DYN_TYPE_REGION) return i;
  return UINT32_MAX;
}
void sema_check_region_options(Sema *sema, DynAstProgram *a, DynExprId cfg_id,
                                 const DynSource *s, unsigned *errors) {
  DynExprId buf_id = a->expressions[cfg_id].left;
  bool is_fixed = buf_id != DYN_NO_EXPR;
  if (is_fixed) {
    DynType bt = sema_check_expr(sema, a, buf_id, s, errors, DYN_TYPE_INFER);
    DynAstSlice *sl = sema_slice_info(a, bt);
    if (bt != DYN_TYPE_ERROR && (!sl || sl->is_const || sl->element != DYN_TYPE_U8))
      sema_error_span(a->expressions[buf_id].span, s, errors,
                 "fixed-buffer region requires a mutable []u8 slice (such as buf[..])");
  }
  uint32_t start = a->expressions[cfg_id].item_start;
  uint32_t count = a->expressions[cfg_id].item_count;
  bool seen_block = false, seen_limit = false, seen_label = false, seen_from = false;
  bool seen_zero_on_exit = false;
  for (uint32_t i = 0; i < count; ++i) {
    DynAstItem *item = &a->items[start + i];
    DynSpan name = item->name;
    if (sema_span_is(name, s, "block")) {
      if (is_fixed) sema_error_span(name, s, errors, "region option 'block' cannot be used with a fixed buffer");
      if (seen_block) sema_error_span(name, s, errors, "duplicate region option 'block'");
      seen_block = true;
      DynType vt = sema_check_expr(sema, a, item->expression, s, errors, DYN_TYPE_USIZE);
      if (vt != DYN_TYPE_USIZE && vt != DYN_TYPE_ERROR) {
        if (sema_can_convert(sema, a, vt, DYN_TYPE_USIZE))
          item->expression = sema_convert_expr(a, item->expression, DYN_TYPE_USIZE);
        else
          sema_error_span(name, s, errors, "region option 'block' requires usize");
      }
    } else if (sema_span_is(name, s, "limit")) {
      if (is_fixed) sema_error_span(name, s, errors, "region option 'limit' cannot be used with a fixed buffer");
      if (seen_limit) sema_error_span(name, s, errors, "duplicate region option 'limit'");
      seen_limit = true;
      DynType vt = sema_check_expr(sema, a, item->expression, s, errors, DYN_TYPE_USIZE);
      if (vt != DYN_TYPE_USIZE && vt != DYN_TYPE_ERROR) {
        if (sema_can_convert(sema, a, vt, DYN_TYPE_USIZE))
          item->expression = sema_convert_expr(a, item->expression, DYN_TYPE_USIZE);
        else
          sema_error_span(name, s, errors, "region option 'limit' requires usize");
      }
    } else if (sema_span_is(name, s, "label")) {
      if (seen_label) sema_error_span(name, s, errors, "duplicate region option 'label'");
      seen_label = true;
      DynType vt = sema_check_expr(sema, a, item->expression, s, errors, DYN_TYPE_STRING);
      DynAstSlice *sl = sema_slice_info(a, vt);
      bool ok_lbl = vt == DYN_TYPE_STRING || vt == DYN_TYPE_ERROR ||
                    (sl && sl->element == DYN_TYPE_U8);
      if (!ok_lbl) sema_error_span(name, s, errors, "region option 'label' requires str or []const u8");
    } else if (sema_span_is(name, s, "from")) {
      if (is_fixed) sema_error_span(name, s, errors, "region option 'from' cannot be used with a fixed buffer");
      if (seen_from) sema_error_span(name, s, errors, "duplicate region option 'from'");
      seen_from = true;
      DynType vt = sema_check_expr(sema, a, item->expression, s, errors, DYN_TYPE_INFER);
      DynAstPointer *pi = sema_pointer_info(a, vt);
      if (vt != DYN_TYPE_ERROR && (!pi || pi->is_const || sema_underlying_type(a, pi->pointee) != DYN_TYPE_REGION))
        sema_error_span(name, s, errors, "region option 'from' requires *region (such as &parent)");
    } else if (sema_span_is(name, s, "zero_on_exit")) {
      if (seen_zero_on_exit) sema_error_span(name, s, errors, "duplicate region option 'zero_on_exit'");
      seen_zero_on_exit = true;
      DynType vt = sema_check_expr(sema, a, item->expression, s, errors, DYN_TYPE_BOOL);
      if (vt != DYN_TYPE_BOOL && vt != DYN_TYPE_ERROR)
        sema_error_span(name, s, errors, "region option 'zero_on_exit' requires bool");
    } else {
      sema_error_format(name, s, errors, "unknown region option '%.*s' (valid options: block, limit, label, from, zero_on_exit)",
                   (int)(name.end_byte - name.start_byte), s->text + name.start_byte);
      (void)sema_check_expr(sema, a, item->expression, s, errors, DYN_TYPE_INFER);
    }
  }
}

/* Diagnose syntactically proven escapes only. Borrowed pointer/slice parameters
 * are safe here; their referents are not the parameter's own stack slot. */
static bool function_storage(Sema *sema, DynAstProgram *a, DynExprId id) {
  if (id == DYN_NO_EXPR || id >= a->expression_count)
    return false;
  DynAstExpr *e = &a->expressions[id];
  if (e->type == DYN_TYPE_ERROR)
    return false;
  if (e->kind == DYN_EXPR_NAME)
    return e->integer < a->local_count &&
           a->locals[e->integer].owner_function == sema->current_function;
  /* &T{...} takes the literal's own storage in this function's frame. */
  if (e->kind == DYN_EXPR_STRUCT)
    return true;
  if (e->kind == DYN_EXPR_FIELD)
    return !dyn_type_is_pointer(
               sema_underlying_type(a, a->expressions[e->left].type)) &&
           function_storage(sema, a, e->left);
  if (e->kind == DYN_EXPR_INDEX)
    return dyn_type_is_array(
               sema_underlying_type(a, a->expressions[e->left].type)) &&
           function_storage(sema, a, e->left);
  return false;
}

static bool stmt_returns_local_address(Sema *sema, DynAstProgram *a, uint32_t sid, unsigned depth) {
  if (sid >= a->statement_count || depth > 32) return false;
  const DynAstStmt *st = &a->statements[sid];
  if (st->kind == DYN_STMT_YIELD) return sema_returns_local_address(sema, a, st->expression);
  if (st->kind == DYN_STMT_IF || st->kind == DYN_STMT_FOR || st->kind == DYN_STMT_REGION || st->kind == DYN_STMT_IN) {
    for (uint32_t i = 0; i < st->body_count; ++i)
      if (stmt_returns_local_address(sema, a, a->children[st->body_start + i], depth + 1)) return true;
    for (uint32_t i = 0; i < st->else_count; ++i)
      if (stmt_returns_local_address(sema, a, a->children[st->else_start + i], depth + 1)) return true;
  }
  if (st->kind == DYN_STMT_CASE) {
    for (uint32_t j = 0; j < st->case_arm_count; ++j) {
      const DynAstCaseArm *arm = &a->case_arms[st->case_arm_start + j];
      for (uint32_t i = 0; i < arm->body_count; ++i)
        if (stmt_returns_local_address(sema, a, a->children[arm->body_start + i], depth + 1)) return true;
    }
  }
  return false;
}

bool sema_returns_local_address(Sema *sema, DynAstProgram *a, DynExprId id) {
  if (id == DYN_NO_EXPR || id >= a->expression_count)
    return false;
  DynAstExpr *e = &a->expressions[id];
  if (e->type == DYN_TYPE_ERROR)
    return false;
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS)
    return function_storage(sema, a, e->left);
  if (e->kind == DYN_EXPR_SLICE) {
    DynType base = sema_underlying_type(a, a->expressions[e->left].type);
    return (dyn_type_is_array(base) && function_storage(sema, a, e->left)) ||
           sema_returns_local_address(sema, a, e->left);
  }
  if (e->kind == DYN_EXPR_CONVERT || e->kind == DYN_EXPR_CAST ||
      e->kind == DYN_EXPR_BITCAST) {
    DynType type = sema_underlying_type(a, e->type);
    if (e->kind == DYN_EXPR_CONVERT && type == DYN_TYPE_ANY)
      return true;
    if (dyn_type_is_pointer(type) || dyn_type_is_slice(type) ||
        type == DYN_TYPE_RAWPTR || type == DYN_TYPE_CSTR)
      return sema_returns_local_address(sema, a, e->left);
  }
  if (e->kind == DYN_EXPR_CATCH) {
    if (sema_returns_local_address(sema, a, e->left)) return true;
    if (!e->boolean && e->right != DYN_NO_EXPR && sema_returns_local_address(sema, a, e->right)) return true;
    if (e->boolean && e->catch_break) {
      for (uint32_t i = 0; i < e->item_count; ++i)
        if (stmt_returns_local_address(sema, a, a->children[e->item_start + i], 0)) return true;
    }
    return false;
  }
  if (e->kind == DYN_EXPR_IF || e->kind == DYN_EXPR_CASE) {
    for (uint32_t i = 0; i < e->item_count; ++i)
      if (stmt_returns_local_address(sema, a, a->children[e->item_start + i], 0)) return true;
    return false;
  }
  if (e->kind == DYN_EXPR_STRUCT || e->kind == DYN_EXPR_ARRAY)
    for (uint32_t i = 0; i < e->item_count; ++i)
      if (sema_returns_local_address(sema, a, a->items[e->item_start + i].expression))
        return true;
  return false;
}

static bool inner_local_storage(Sema *sema, DynAstProgram *a, DynExprId id, uint32_t outer_depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count) return false;
  DynAstExpr *e = &a->expressions[id];
  if (e->type == DYN_TYPE_ERROR) return false;
  if (e->kind == DYN_EXPR_NAME)
    return e->integer < a->local_count &&
           a->locals[e->integer].owner_function == sema->current_function &&
           a->locals[e->integer].depth > outer_depth;
  if (e->kind == DYN_EXPR_STRUCT) return true;
  if (e->kind == DYN_EXPR_FIELD)
    return !dyn_type_is_pointer(sema_underlying_type(a, a->expressions[e->left].type)) &&
           inner_local_storage(sema, a, e->left, outer_depth);
  if (e->kind == DYN_EXPR_INDEX)
    return dyn_type_is_array(sema_underlying_type(a, a->expressions[e->left].type)) &&
           inner_local_storage(sema, a, e->left, outer_depth);
  return false;
}

bool sema_yields_inner_local_address(Sema *sema, DynAstProgram *a, DynExprId id, uint32_t outer_depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count) return false;
  DynAstExpr *e = &a->expressions[id];
  if (e->type == DYN_TYPE_ERROR) return false;
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS)
    return inner_local_storage(sema, a, e->left, outer_depth);
  if (e->kind == DYN_EXPR_SLICE) {
    DynType base = sema_underlying_type(a, a->expressions[e->left].type);
    return (dyn_type_is_array(base) && inner_local_storage(sema, a, e->left, outer_depth)) ||
           sema_yields_inner_local_address(sema, a, e->left, outer_depth);
  }
  if (e->kind == DYN_EXPR_CONVERT || e->kind == DYN_EXPR_CAST || e->kind == DYN_EXPR_BITCAST) {
    DynType type = sema_underlying_type(a, e->type);
    if (dyn_type_is_pointer(type) || dyn_type_is_slice(type) ||
        type == DYN_TYPE_RAWPTR || type == DYN_TYPE_CSTR)
      return sema_yields_inner_local_address(sema, a, e->left, outer_depth);
  }
  if (e->kind == DYN_EXPR_STRUCT || e->kind == DYN_EXPR_ARRAY)
    for (uint32_t i = 0; i < e->item_count; ++i)
      if (sema_yields_inner_local_address(sema, a, a->items[e->item_start + i].expression, outer_depth))
        return true;
  return false;
}



/* vet: target = &local (or a slice of a local array) where target is
   reached through a pointer the caller gave, or one a call returned, such
   as mem.push<T>(arena). That memory outlives the function, so the address
   goes stale when it returns. Pointers to this function's own storage are
   not followed: only a parameter or a local declared from a call counts. */
void sema_vet_local_escape(Sema *sema, DynAstProgram *a, const DynSource *s, const DynAstStmt *st) {
  if (sema->current_function == UINT32_MAX) return;
  const DynAstFn *fn = &a->functions[sema->current_function];
  if (fn->is_instance) return;
  bool through_pointer = false;
  DynExprId id = st->target;
  for (unsigned depth = 0; id != DYN_NO_EXPR && depth < 64; ++depth) {
    const DynAstExpr *e = &a->expressions[id];
    if (e->kind == DYN_EXPR_FIELD || e->kind == DYN_EXPR_INDEX) {
      DynType base = sema_underlying_type(a, a->expressions[e->left].type);
      if (dyn_type_is_pointer(base) || dyn_type_is_slice(base)) through_pointer = true;
      id = e->left;
    } else if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_DEREF) {
      through_pointer = true;
      id = e->left;
    } else {
      break;
    }
  }
  if (!through_pointer || id == DYN_NO_EXPR) return;
  const DynAstExpr *root = &a->expressions[id];
  if (root->kind != DYN_EXPR_NAME || root->integer >= a->local_count) return;
  uint64_t local = root->integer;
  if (local >= fn->local_start && local < (uint64_t)fn->local_start + fn->param_count)
    sema_correctness_warn(s, st->span,
                          "stores a local's address through a parameter; it goes stale when the function returns");
  else if (a->locals[local].from_call && a->locals[local].owner_function == sema->current_function)
    sema_correctness_warn(s, st->span,
                          "stores a local's address in memory a call returned, such as a region's; it goes stale when "
                          "the function returns");
}
/* Storage a global owns: the global itself, or a field or array element of
   it reached without going through a pointer. */
bool sema_global_storage(DynAstProgram *a, DynExprId id) {
  if (id == DYN_NO_EXPR || id >= a->expression_count)
    return false;
  DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_GLOBAL)
    return true;
  if (e->kind == DYN_EXPR_FIELD)
    return !dyn_type_is_pointer(sema_underlying_type(a, a->expressions[e->left].type)) && sema_global_storage(a, e->left);
  if (e->kind == DYN_EXPR_INDEX)
    return dyn_type_is_array(sema_underlying_type(a, a->expressions[e->left].type)) && sema_global_storage(a, e->left);
  return false;
}
