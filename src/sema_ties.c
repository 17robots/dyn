#include "sema_internal.h"

/* Interprocedural `#tie` inference & cross-region escape verification now live in
   `std/region_check/region_check_checker.dyn`. This file retains only the core
   call-site container/borrow exclusivity check (`sema_check_call_exclusivity`). */

typedef struct {
  uint32_t *callee;
  uint32_t *caller;
  uint32_t count;
  uint32_t cap;
  bool oom;
} TieEdgeBuf;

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

#ifndef _WIN32
static void tie_ignore_diag(const char *severity, const char *path, unsigned line,
                            unsigned column, unsigned end_line, unsigned end_column,
                            const char *message, void *data) {
  (void)severity; (void)path; (void)line; (void)column;
  (void)end_line; (void)end_column; (void)message; (void)data;
}
#endif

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
  if (e->kind == DYN_EXPR_CONVERT || e->kind == DYN_EXPR_CAST ||
      e->kind == DYN_EXPR_TRY || e->kind == DYN_EXPR_CATCH)
    return excl_extract_path(a, local_borrows, local_start, local_count, e->left, out, saw_address, depth + 1);
  if (e->kind == DYN_EXPR_GET) {
    out->through_dyn = true;
    if (!excl_extract_path(a, local_borrows, local_start, local_count, e->left, out, true, depth + 1))
      return false;
    if (out->index_depth == 255) out->index_depth = out->field_count;
    return true;
  }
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
       e->kind == DYN_EXPR_DELETE || e->kind == DYN_EXPR_REMOVE || e->kind == DYN_EXPR_RESERVE || e->kind == DYN_EXPR_SET ||
       e->kind == DYN_EXPR_TAKE)) {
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
  excl_scan_globals_expr(a, e->right, fg, inv_global, caller_fn, edges, has_call, false, depth + 1);
  for (uint32_t i = 0; i < e->item_count; ++i)
    excl_scan_globals_expr(a, a->items[e->item_start + i].expression, fg, inv_global, caller_fn, edges, has_call, false, depth + 1);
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
  excl_check_expr(a, local_borrows, local_start, local_count, fn_globals, e->right, s, errors, depth + 1);
  for (uint32_t i = 0; i < e->item_count; ++i)
    excl_check_expr(a, local_borrows, local_start, local_count, fn_globals,
                    a->items[e->item_start + i].expression, s, errors, depth + 1);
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
