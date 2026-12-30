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
bool sema_region_is_active_local(const Sema *sema, const DynAstProgram *a, DynExprId id, bool *is_fixed) {
  if (is_fixed) *is_fixed = false;
  if (id == DYN_NO_EXPR || id >= a->expression_count) return false;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS) id = e->left;
  if (id == DYN_NO_EXPR || id >= a->expression_count) return false;
  e = &a->expressions[id];
  if (e->kind == DYN_EXPR_NAME) {
    uint32_t lid = (uint32_t)e->integer;
    for (uint32_t i = 0; i < sema->region_depth; ++i) {
      if (sema->region_stack[i].local_id == lid) {
        if (is_fixed) *is_fixed = sema->region_stack[i].is_fixed_buffer;
        return true;
      }
    }
  } else if (e->kind == DYN_EXPR_FIELD && e->left != DYN_NO_EXPR) {
    uint32_t owner = sema_expr_root_local(a, e->left);
    if (owner != UINT32_MAX) {
      for (uint32_t i = 0; i < sema->region_depth; ++i) {
        if (sema->region_stack[i].owner_local == owner) return true;
      }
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
/* Computes the region escape depth (0 = global/param/literal, 1 = caller `in region`,
   2+ = internal lexical region or stack local) and optional struct owner local_id. */
void sema_expr_region_info(const Sema *sema, DynAstProgram *a, DynExprId id,
                             uint32_t *out_depth, uint32_t *out_owner, unsigned guard) {
  *out_depth = 0;
  *out_owner = UINT32_MAX;
  if (id == DYN_NO_EXPR || id >= a->expression_count || guard > 48) return;
  const DynAstExpr *e = &a->expressions[id];
  if (e->type == DYN_TYPE_ERROR || !sema_type_has_pointers(a, e->type, 0)) return;

  if (e->kind == DYN_EXPR_ALLOC || e->kind == DYN_EXPR_ALLOC_MANY) {
    if (sema->region_depth > 0) {
      *out_depth = sema->region_stack[sema->region_depth - 1].depth;
      *out_owner = sema->region_stack[sema->region_depth - 1].owner_local;
    }
    return;
  }
  if (e->kind == DYN_EXPR_CALL && e->integer < a->function_count && a->functions[e->integer].in_region) {
    if (sema->region_depth > 0) {
      *out_depth = sema->region_stack[sema->region_depth - 1].depth;
      *out_owner = sema->region_stack[sema->region_depth - 1].owner_local;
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
    return;
  }
  if (e->kind == DYN_EXPR_FIELD && e->left != DYN_NO_EXPR) {
    DynType bt = a->expressions[e->left].type;
    uint32_t rf = sema_struct_region_field(a, bt);
    if (rf != UINT32_MAX && e->integer != rf) {
      /* Reading a pointer/slice/str field from a struct owning `mem: region`. */
      uint32_t owner = sema_expr_root_local(a, e->left);
      for (uint32_t i = sema->region_depth; i > 0; --i) {
        if (owner != UINT32_MAX && sema->region_stack[i - 1].owner_local == owner) {
          *out_depth = sema->region_stack[i - 1].depth;
          *out_owner = owner;
          return;
        }
      }
      /* Outside `in x.mem`: if owned by a named local, tie to that local's lifetime
         (tracked via sema->borrows so #take/#clear/reassignment invalidates it);
         unnamed temporaries remain pinned to this statement only. */
      if (owner != UINT32_MAX && owner < a->local_count) {
        *out_depth = a->locals[owner].depth + 2;
        *out_owner = owner;
        return;
      }
      *out_depth = sema->block_depth + 1000;
      *out_owner = owner;
      return;
    }
    sema_expr_region_info(sema, a, e->left, out_depth, out_owner, guard + 1);
    return;
  }
  if ((e->kind == DYN_EXPR_GET || e->kind == DYN_EXPR_SET) && e->left != DYN_NO_EXPR) {
    uint32_t root = sema_expr_root_local(a, e->left);
    if (root != UINT32_MAX && root < a->local_count) {
      *out_depth = a->locals[root].region_depth;
      *out_owner = a->locals[root].region_depth > 0 ? a->locals[root].region_owner : UINT32_MAX;
    } else if (e->kind == DYN_EXPR_SET && sema->region_depth > 0) {
      *out_depth = sema->region_stack[sema->region_depth - 1].depth;
      *out_owner = sema->region_stack[sema->region_depth - 1].owner_local;
    }
    return;
  }
  if (e->kind == DYN_EXPR_INDEX || e->kind == DYN_EXPR_SLICE ||
      e->kind == DYN_EXPR_CONVERT || e->kind == DYN_EXPR_CAST ||
      e->kind == DYN_EXPR_BITCAST || e->kind == DYN_EXPR_TRY || e->kind == DYN_EXPR_CATCH ||
      (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_DEREF)) {
    sema_expr_region_info(sema, a, e->left, out_depth, out_owner, guard + 1);
    if (e->kind == DYN_EXPR_CATCH && !e->boolean && e->right != DYN_NO_EXPR) {
      uint32_t d = 0, o = UINT32_MAX;
      sema_expr_region_info(sema, a, e->right, &d, &o, guard + 1);
      if (d > *out_depth) { *out_depth = d; *out_owner = o; }
    }
    return;
  }
  if ((e->kind == DYN_EXPR_IF || e->kind == DYN_EXPR_CASE) && e->item_count > 0) {
    /* Conservative: scan yielded expressions in the statement for region depth. */
    const DynAstStmt *st = &a->statements[a->children[e->item_start]];
    if (st->kind == DYN_STMT_IF) {
      for (uint32_t i = 0; i < st->body_count; ++i) {
        const DynAstStmt *cs = &a->statements[a->children[st->body_start + i]];
        if (cs->kind == DYN_STMT_YIELD && cs->expression != DYN_NO_EXPR) {
          uint32_t d = 0, o = UINT32_MAX;
          sema_expr_region_info(sema, a, cs->expression, &d, &o, guard + 1);
          if (d > *out_depth) { *out_depth = d; *out_owner = o; }
        }
      }
      for (uint32_t i = 0; i < st->else_count; ++i) {
        const DynAstStmt *cs = &a->statements[a->children[st->else_start + i]];
        if (cs->kind == DYN_STMT_YIELD && cs->expression != DYN_NO_EXPR) {
          uint32_t d = 0, o = UINT32_MAX;
          sema_expr_region_info(sema, a, cs->expression, &d, &o, guard + 1);
          if (d > *out_depth) { *out_depth = d; *out_owner = o; }
        }
      }
    } else if (st->kind == DYN_STMT_CASE) {
      for (uint32_t j = 0; j < st->case_arm_count; ++j) {
        const DynAstCaseArm *arm = &a->case_arms[st->case_arm_start + j];
        for (uint32_t i = 0; i < arm->body_count; ++i) {
          const DynAstStmt *cs = &a->statements[a->children[arm->body_start + i]];
          if (cs->kind == DYN_STMT_YIELD && cs->expression != DYN_NO_EXPR) {
            uint32_t d = 0, o = UINT32_MAX;
            sema_expr_region_info(sema, a, cs->expression, &d, &o, guard + 1);
            if (d > *out_depth) { *out_depth = d; *out_owner = o; }
          }
        }
      }
    }
    return;
  }
  if (e->kind == DYN_EXPR_STRUCT || e->kind == DYN_EXPR_ARRAY) {
    for (uint32_t i = 0; i < e->item_count; ++i) {
      uint32_t d = 0, o = UINT32_MAX;
      sema_expr_region_info(sema, a, a->items[e->item_start + i].expression, &d, &o, guard + 1);
      if (d > *out_depth) { *out_depth = d; *out_owner = o; }
    }
  }
}
bool sema_expr_captures_thread_local(const DynAstProgram *a, DynExprId id, unsigned guard) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || guard > 48) return false;
  const DynAstExpr *e = &a->expressions[id];
  if (e->thread_local_capture) return true;
  if (e->kind == DYN_EXPR_NAME && e->type != DYN_TYPE_ERROR && e->integer < a->local_count)
    return a->locals[e->integer].thread_local_capture;
  if (e->kind == DYN_EXPR_CONVERT || e->kind == DYN_EXPR_CAST ||
      e->kind == DYN_EXPR_BITCAST || e->kind == DYN_EXPR_TRY ||
      e->kind == DYN_EXPR_CATCH || e->kind == DYN_EXPR_FIELD ||
      e->kind == DYN_EXPR_INDEX || e->kind == DYN_EXPR_SLICE)
    return sema_expr_captures_thread_local(a, e->left, guard + 1);
  if (e->kind == DYN_EXPR_STRUCT || e->kind == DYN_EXPR_ARRAY) {
    for (uint32_t i = 0; i < e->item_count; ++i)
      if (sema_expr_captures_thread_local(a, a->items[e->item_start + i].expression, guard + 1)) return true;
  }
  return false;
}
void sema_thread_arg_lifetime(const Sema *sema, DynAstProgram *a, DynExprId id,
                                uint32_t *out_depth, uint32_t *out_owner,
                                bool *out_stack_local, unsigned guard) {
  *out_depth = 0;
  *out_owner = UINT32_MAX;
  if (out_stack_local) *out_stack_local = false;
  if (id == DYN_NO_EXPR || id >= a->expression_count || guard > 48) return;
  const DynAstExpr *e = &a->expressions[id];
  sema_expr_region_info(sema, a, id, out_depth, out_owner, 0);
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS && e->left != DYN_NO_EXPR) {
    DynExprId cur = e->left;
    bool through_ptr = false;
    for (unsigned step = 0; cur != DYN_NO_EXPR && step < 48; ++step) {
      const DynAstExpr *ce = &a->expressions[cur];
      if (ce->kind == DYN_EXPR_FIELD) {
        DynType bt = sema_underlying_type(a, a->expressions[ce->left].type);
        if (dyn_type_is_pointer(bt)) { through_ptr = true; cur = ce->left; break; }
        cur = ce->left;
      } else if (ce->kind == DYN_EXPR_INDEX) {
        DynType bt = sema_underlying_type(a, a->expressions[ce->left].type);
        if (dyn_type_is_pointer(bt) || dyn_type_is_slice(bt) ||
            (dyn_type_is_struct(bt) && a->structs[bt - DYN_TYPE_STRUCT_BASE].is_dyn_array)) {
          through_ptr = true; cur = ce->left; break;
        }
        cur = ce->left;
      } else if (ce->kind == DYN_EXPR_UNARY && ce->op == DYN_OP_DEREF) {
        through_ptr = true; cur = ce->left; break;
      } else {
        break;
      }
    }
    if (through_ptr) {
      uint32_t d = 0, o = UINT32_MAX;
      bool sl = false;
      sema_thread_arg_lifetime(sema, a, cur, &d, &o, &sl, guard + 1);
      if (d > *out_depth) { *out_depth = d; *out_owner = o; }
      else if (*out_owner == UINT32_MAX && o != UINT32_MAX) *out_owner = o;
      if (sl && out_stack_local) *out_stack_local = true;
    } else if (cur != DYN_NO_EXPR && a->expressions[cur].kind == DYN_EXPR_NAME &&
               a->expressions[cur].integer < a->local_count) {
      uint32_t lid = (uint32_t)a->expressions[cur].integer;
      bool is_param = false;
      if (sema->current_function < a->function_count) {
        const DynAstFn *cf = &a->functions[sema->current_function];
        for (uint32_t k = 0; k < cf->param_count; ++k)
          if (a->params[cf->param_start + k].local_id == lid) is_param = true;
      }
      const DynAstLocal *l = &a->locals[lid];
      uint32_t sd = is_param ? 0 : (l->depth + 1);
      if (!is_param && out_stack_local) *out_stack_local = true;
      if (sd > *out_depth) *out_depth = sd;
      if (l->region_depth > *out_depth) {
        *out_depth = l->region_depth;
        *out_owner = l->region_owner;
      } else if (l->region_depth > 0 && *out_owner == UINT32_MAX && l->region_owner != UINT32_MAX) {
        *out_owner = l->region_owner;
      }
    }
    return;
  }
  if (e->kind == DYN_EXPR_SLICE && e->left != DYN_NO_EXPR) {
    DynType bt = sema_underlying_type(a, a->expressions[e->left].type);
    if (dyn_type_is_array(bt)) {
      DynExprId cur = e->left;
      for (unsigned step = 0; cur != DYN_NO_EXPR && step < 48; ++step) {
        const DynAstExpr *ce = &a->expressions[cur];
        if (ce->kind == DYN_EXPR_FIELD || ce->kind == DYN_EXPR_INDEX) {
          DynType pbt = sema_underlying_type(a, a->expressions[ce->left].type);
          if (dyn_type_is_pointer(pbt) || dyn_type_is_slice(pbt) ||
              (dyn_type_is_struct(pbt) && a->structs[pbt - DYN_TYPE_STRUCT_BASE].is_dyn_array)) {
            uint32_t d = 0, o = UINT32_MAX;
            bool sl = false;
            sema_thread_arg_lifetime(sema, a, ce->left, &d, &o, &sl, guard + 1);
            if (d > *out_depth) { *out_depth = d; *out_owner = o; }
            if (sl && out_stack_local) *out_stack_local = true;
            return;
          }
          cur = ce->left;
        } else {
          break;
        }
      }
      if (cur != DYN_NO_EXPR && a->expressions[cur].kind == DYN_EXPR_NAME &&
          a->expressions[cur].integer < a->local_count) {
        uint32_t lid = (uint32_t)a->expressions[cur].integer;
        bool is_param = false;
        if (sema->current_function < a->function_count) {
          const DynAstFn *cf = &a->functions[sema->current_function];
          for (uint32_t k = 0; k < cf->param_count; ++k)
            if (a->params[cf->param_start + k].local_id == lid) is_param = true;
        }
        const DynAstLocal *l = &a->locals[lid];
        uint32_t sd = is_param ? 0 : (l->depth + 1);
        if (!is_param && out_stack_local) *out_stack_local = true;
        if (sd > *out_depth) *out_depth = sd;
      }
    } else {
      uint32_t d = 0, o = UINT32_MAX;
      bool sl = false;
      sema_thread_arg_lifetime(sema, a, e->left, &d, &o, &sl, guard + 1);
      if (d > *out_depth) { *out_depth = d; *out_owner = o; }
      else if (*out_owner == UINT32_MAX && o != UINT32_MAX) *out_owner = o;
      if (sl && out_stack_local) *out_stack_local = true;
    }
    return;
  }
  if (e->kind == DYN_EXPR_STRUCT || e->kind == DYN_EXPR_ARRAY) {
    for (uint32_t i = 0; i < e->item_count; ++i) {
      uint32_t d = 0, o = UINT32_MAX;
      bool sl = false;
      sema_thread_arg_lifetime(sema, a, a->items[e->item_start + i].expression, &d, &o, &sl, guard + 1);
      if (d > *out_depth) { *out_depth = d; *out_owner = o; }
      else if (*out_owner == UINT32_MAX && o != UINT32_MAX) *out_owner = o;
      if (sl && out_stack_local) *out_stack_local = true;
    }
    return;
  }
  if (e->kind == DYN_EXPR_CONVERT || e->kind == DYN_EXPR_CAST ||
      e->kind == DYN_EXPR_BITCAST || e->kind == DYN_EXPR_FIELD ||
      e->kind == DYN_EXPR_INDEX || e->kind == DYN_EXPR_TRY || e->kind == DYN_EXPR_CATCH ||
      (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_DEREF && sema_type_has_pointers(a, e->type, 0))) {
    if (e->kind == DYN_EXPR_CONVERT && sema_underlying_type(a, e->type) == DYN_TYPE_ANY) {
      if (out_stack_local) *out_stack_local = true;
      if (sema->block_depth + 1 > *out_depth) *out_depth = sema->block_depth + 1;
    }
    uint32_t d = 0, o = UINT32_MAX;
    bool sl = false;
    sema_thread_arg_lifetime(sema, a, e->left, &d, &o, &sl, guard + 1);
    if (d > *out_depth) { *out_depth = d; *out_owner = o; }
    else if (*out_owner == UINT32_MAX && o != UINT32_MAX) *out_owner = o;
    if (sl && out_stack_local) *out_stack_local = true;
  }
}
void sema_emit_tie_note(const DynAstProgram *a, const DynAstFn *fn, uint8_t kind,
                               uint8_t own_idx, uint8_t dep_idx, bool inferred,
                               DynExprId dep_e, const DynSource *s) {
  if (!fn || sema_work) return;
  const char *fname = s->text + fn->name.start_byte;
  size_t flen = fn->name.end_byte - fn->name.start_byte;
  size_t fpre = dyn_module_prefix_length(fname, flen);
  fname += fpre; flen -= fpre;
  const char *inferred_tag = inferred ? "inferred " : "";
  char note[320];
  if (kind == 0 && dep_idx < fn->param_count) {
    DynSpan dp = a->params[fn->param_start + dep_idx].name;
    int dlen = (int)(dp.end_byte - dp.start_byte);
    snprintf(note, sizeof(note), "'%.*s' retains parameter '%.*s' (%s#tie(%.*s))",
             (int)flen, fname, dlen, s->text + dp.start_byte, inferred_tag, dlen, s->text + dp.start_byte);
    dyn_diagnostic_source("note", s, fn->name.start_byte, fn->name.end_byte, note);
  } else if (kind == 1 && dep_idx < fn->param_count) {
    DynSpan dp = a->params[fn->param_start + dep_idx].name;
    int dlen = (int)(dp.end_byte - dp.start_byte);
    snprintf(note, sizeof(note), "'%.*s' ties its return value to parameter '%.*s' (%s#tie(return, %.*s))",
             (int)flen, fname, dlen, s->text + dp.start_byte, inferred_tag, dlen, s->text + dp.start_byte);
    dyn_diagnostic_source("note", s, fn->name.start_byte, fn->name.end_byte, note);
  } else if (kind == 2 && own_idx < fn->param_count && dep_idx < fn->param_count) {
    DynSpan op = a->params[fn->param_start + own_idx].name;
    DynSpan dp = a->params[fn->param_start + dep_idx].name;
    int olen = (int)(op.end_byte - op.start_byte);
    int dlen = (int)(dp.end_byte - dp.start_byte);
    snprintf(note, sizeof(note), "'%.*s' retains parameter '%.*s' into '%.*s' (%s#tie(%.*s, %.*s))",
             (int)flen, fname, dlen, s->text + dp.start_byte, olen, s->text + op.start_byte,
             inferred_tag, olen, s->text + op.start_byte, dlen, s->text + dp.start_byte);
    dyn_diagnostic_source("note", s, fn->name.start_byte, fn->name.end_byte, note);
  } else if (kind == 3 && own_idx < fn->param_count) {
    DynSpan op = a->params[fn->param_start + own_idx].name;
    int olen = (int)(op.end_byte - op.start_byte);
    snprintf(note, sizeof(note), "'%.*s' allocates from the active region into '%.*s'",
             (int)flen, fname, olen, s->text + op.start_byte);
    dyn_diagnostic_source("note", s, fn->name.start_byte, fn->name.end_byte, note);
  }
  if (dep_e != DYN_NO_EXPR && dep_e < a->expression_count) {
    uint32_t loc = sema_expr_root_local(a, dep_e);
    if (loc != UINT32_MAX && loc < a->local_count && a->locals[loc].name.end_byte > a->locals[loc].name.start_byte) {
      DynSpan lspan = a->locals[loc].name;
      snprintf(note, sizeof(note), "escaping value originates from '%.*s' declared here",
               (int)(lspan.end_byte - lspan.start_byte), s->text + lspan.start_byte);
      dyn_diagnostic_source("note", s, lspan.start_byte, lspan.end_byte, note);
    }
  }
}
void sema_check_thread_spawn_escape(Sema *sema, DynAstProgram *a, DynExprId id,
                                      uint32_t fn_id, const DynSource *s,
                                      unsigned *errors) {
  if (fn_id >= a->function_count) return;
  const DynAstFn *fn = &a->functions[fn_id];
  if (fn->tie_count == 0) return;
  uint32_t item_start = a->expressions[id].item_start;
  uint32_t item_count = a->expressions[id].item_count;
  DynSpan call_span = a->expressions[id].span;
  bool in_reg = sema->region_depth > 0;
  uint32_t active_d = in_reg ? sema->region_stack[sema->region_depth - 1].depth : 0;
  uint32_t active_o = in_reg ? sema->region_stack[sema->region_depth - 1].owner_local : UINT32_MAX;
  uint8_t checked_owners[16];
  unsigned checked_owner_count = 0;

  for (unsigned ti = 0; ti < fn->tie_count; ++ti) {
    uint8_t kind = fn->ties[ti].kind;
    uint8_t own_idx = fn->ties[ti].owner_param;
    uint8_t dep_idx = fn->ties[ti].dep_param;
    if (dep_idx >= item_count) continue;
    uint32_t dd = 0, do_owner = UINT32_MAX;
    bool d_stack = false;
    sema_thread_arg_lifetime(sema, a, a->items[item_start + dep_idx].expression, &dd, &do_owner, &d_stack, 0);

    if (kind == 0) {
      /* #tie(dep): argument escapes caller permanently (global / background / DMA). */
      DynExprId dep_e = a->items[item_start + dep_idx].expression;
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
      if (failed) sema_emit_tie_note(a, fn, kind, own_idx, dep_idx, false, dep_e, s);
    } else if (kind == 1) {
      /* #tie(return, dep): returned value retains dep. */
      DynExprId dep_e = a->items[item_start + dep_idx].expression;
      if (in_reg) {
        bool failed = false;
        if (dd > 0 && do_owner != UINT32_MAX && do_owner != active_o) {
          sema_error_span(call_span, s, errors,
                     "retained argument borrows from a struct-owned region that may not outlive the returned value");
          failed = true;
        } else if (dd > active_d) {
          sema_error_span(call_span, s, errors,
                     "retained argument escapes its enclosing region or block");
          failed = true;
        }
        if (failed) sema_emit_tie_note(a, fn, kind, own_idx, dep_idx, false, dep_e, s);
      }
      if (d_stack) a->expressions[id].thread_local_capture = true;
    } else if (kind == 2 && own_idx < item_count) {
      /* #tie(owner, dep): owner parameter retains dep. */
      uint32_t scope_loc = sema_expr_root_local(a, a->items[item_start + own_idx].expression);
      uint32_t scope_d = 0;
      bool scope_is_param = false;
      if (scope_loc != UINT32_MAX && scope_loc < a->local_count) {
        scope_d = a->locals[scope_loc].depth + 1;
        if (sema->current_function < a->function_count) {
          const DynAstFn *cf = &a->functions[sema->current_function];
          for (uint32_t k = 0; k < cf->param_count; ++k)
            if (a->params[cf->param_start + k].local_id == scope_loc) scope_is_param = true;
        }
        if (scope_is_param) scope_d = a->functions[sema->current_function].in_region ? 1 : 0;
      }
      bool owner_seen = false;
      for (unsigned oi = 0; oi < checked_owner_count; ++oi)
        if (checked_owners[oi] == own_idx) owner_seen = true;
      if (!owner_seen && checked_owner_count < 16) {
        checked_owners[checked_owner_count++] = own_idx;
        if (in_reg && fn->in_region) {
          if (active_o != UINT32_MAX && scope_loc != active_o) {
            sema_error_span(call_span, s, errors,
                       "cannot retain into an outer owner from inside 'in x.mem'");
            sema_emit_tie_note(a, fn, kind, own_idx, dep_idx, false, a->items[item_start + dep_idx].expression, s);
          } else if (active_o == UINT32_MAX && scope_d > 0 && active_d > scope_d) {
            sema_error_span(call_span, s, errors,
                       "cannot call retaining function inside a shorter-lived inner region than its owner");
            sema_emit_tie_note(a, fn, kind, own_idx, dep_idx, false, a->items[item_start + dep_idx].expression, s);
          }
        }
      }
      bool failed = false;
      if (dd > 0 && do_owner != UINT32_MAX && do_owner != active_o && do_owner != scope_loc) {
        sema_error_span(call_span, s, errors,
                   "retained argument borrows from a struct-owned region that may not outlive its owner");
        failed = true;
      } else if (scope_is_param && d_stack) {
        sema_error_span(call_span, s, errors,
                   "retained argument references function-local storage passed into a caller's owner");
        failed = true;
      } else if ((in_reg && dd > active_d) || (scope_d > 0 && dd > scope_d)) {
        sema_error_span(call_span, s, errors,
                   "retained argument escapes its enclosing region or block into an outer owner");
        failed = true;
      }
      if (failed) sema_emit_tie_note(a, fn, kind, own_idx, dep_idx, false, a->items[item_start + dep_idx].expression, s);
    }
  }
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
