#include "sema_internal.h"

/* Stage 1 lowering pass for built-in regions (`region`, `in`, `in region`,
   `#alloc`, `#clear`, `#clone`, struct-owned `region` auto-release,
   and auto-pinning reads of `region`-owning structs).

   Runs after sema and before `sema_lower_errors_all`, rewriting every region
   construct into standard Dyn AST (`DYN_STMT_DEFER`, bare blocks, locals, and
   calls into `runtime/support/region.dyn`) so all 6 backends work unchanged. */


static bool rl_ensure_skip_cap(RegLower *rl, size_t need) {
  if (need <= rl->skip_auto_drop_cap) return true;
  size_t c = rl->skip_auto_drop_cap ? rl->skip_auto_drop_cap * 2 : 64;
  while (c < need) c *= 2;
  bool *p = realloc(rl->skip_auto_drop, c * sizeof(*p));
  if (!p) { rl->a->allocation_failed = true; rl->oom = true; return false; }
  memset(p + rl->skip_auto_drop_cap, 0, (c - rl->skip_auto_drop_cap) * sizeof(*p));
  rl->skip_auto_drop = p;
  rl->skip_auto_drop_cap = c;
  return true;
}

void rl_mark_skip_drop(RegLower *rl, uint32_t local_id) {
  if (local_id == UINT32_MAX) return;
  if (rl_ensure_skip_cap(rl, (size_t)local_id + 1))
    rl->skip_auto_drop[local_id] = true;
}

uint32_t rl_new_local(RegLower *rl, DynType type) {
  DynAstProgram *a = rl->a;
  if (!sema_reserve_local(a)) { rl->oom = true; return UINT32_MAX; }
  uint32_t id = (uint32_t)a->local_count;
  a->locals[a->local_count++] = (DynAstLocal){
      .type = type, .used = true, .owner_function = rl->fn_id};
  rl_mark_skip_drop(rl, id);
  return id;
}

DynExprId rl_push_expr(RegLower *rl, DynAstExpr e) {
  DynExprId id = sema_push_expr(rl->a, e);
  if (id == DYN_NO_EXPR) rl->oom = true;
  return id;
}

uint32_t rl_push_stmt(RegLower *rl, DynAstStmt st) {
  if (!el_reserve_stmt(rl->a)) { rl->oom = true; return UINT32_MAX; }
  uint32_t id = (uint32_t)rl->a->statement_count;
  rl->a->statements[rl->a->statement_count++] = st;
  return id;
}

void rl_commit_children(RegLower *rl, const ErrStmtBuf *buf, uint32_t *out_start, uint32_t *out_count) {
  *out_start = (uint32_t)rl->a->child_count;
  *out_count = buf->count;
  if (!buf->count) return;
  if (!el_reserve_children(rl->a, buf->count)) { rl->oom = true; *out_count = 0; return; }
  for (uint32_t i = 0; i < buf->count; ++i)
    rl->a->children[rl->a->child_count++] = buf->data[i];
}

DynExprId rl_name(RegLower *rl, uint32_t local_id, DynType type, DynSpan span) {
  return rl_push_expr(rl, (DynAstExpr){
      .kind = DYN_EXPR_NAME, .type = type, .span = span,
      .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .integer = local_id});
}

DynExprId rl_int(RegLower *rl, DynType type, uint64_t val, DynSpan span) {
  return rl_push_expr(rl, (DynAstExpr){
      .kind = DYN_EXPR_INT, .type = type, .span = span,
      .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .integer = val});
}

DynExprId rl_nil(RegLower *rl, DynType type, DynSpan span) {
  return rl_push_expr(rl, (DynAstExpr){
      .kind = DYN_EXPR_NIL, .type = type, .span = span,
      .left = DYN_NO_EXPR, .right = DYN_NO_EXPR});
}

DynExprId rl_bool(RegLower *rl, bool val, DynSpan span) {
  return rl_push_expr(rl, (DynAstExpr){
      .kind = DYN_EXPR_BOOL, .type = DYN_TYPE_BOOL, .span = span,
      .boolean = val, .left = DYN_NO_EXPR, .right = DYN_NO_EXPR});
}

DynExprId rl_cast(RegLower *rl, DynExprId value, DynType target, DynSpan span) {
  if (value == DYN_NO_EXPR) return DYN_NO_EXPR;
  if (rl->a->expressions[value].type == target) return value;
  return rl_push_expr(rl, (DynAstExpr){
      .kind = DYN_EXPR_CAST, .type = target, .span = span,
      .left = value, .right = DYN_NO_EXPR, .integer = target});
}

DynExprId rl_addr(RegLower *rl, DynExprId place, DynSpan span) {
  DynType pt = sema_intern_pointer(rl->a, rl->a->expressions[place].type, false);
  return rl_push_expr(rl, (DynAstExpr){
      .kind = DYN_EXPR_UNARY, .op = DYN_OP_ADDRESS, .type = pt, .span = span,
      .left = place, .right = DYN_NO_EXPR});
}

static DynExprId rl_deref(RegLower *rl, DynExprId ptr, DynType pointee, DynSpan span) {
  return rl_push_expr(rl, (DynAstExpr){
      .kind = DYN_EXPR_UNARY, .op = DYN_OP_DEREF, .type = pointee, .span = span,
      .left = ptr, .right = DYN_NO_EXPR});
}

DynExprId rl_len(RegLower *rl, DynExprId slice_or_str, DynSpan span) {
  return rl_push_expr(rl, (DynAstExpr){
      .kind = DYN_EXPR_LEN, .type = DYN_TYPE_USIZE, .span = span,
      .left = slice_or_str, .right = DYN_NO_EXPR});
}

DynExprId rl_index(RegLower *rl, DynExprId base, DynExprId idx, DynType elem, DynSpan span) {
  return rl_push_expr(rl, (DynAstExpr){
      .kind = DYN_EXPR_INDEX, .type = elem, .span = span,
      .left = base, .right = idx});
}

DynExprId rl_field(RegLower *rl, DynExprId base, uint32_t field_idx, DynType ftype, DynSpan span) {
  return rl_push_expr(rl, (DynAstExpr){
      .kind = DYN_EXPR_FIELD, .type = ftype, .span = span,
      .left = base, .right = DYN_NO_EXPR, .integer = field_idx});
}

DynExprId rl_call(RegLower *rl, uint32_t fn_id, const DynExprId *args, uint32_t argc, DynType ret, DynSpan span) {
  DynAstProgram *a = rl->a;
  uint32_t start = (uint32_t)a->item_count;
  for (uint32_t i = 0; i < argc; ++i) {
    if (!el_reserve_item(a)) { rl->oom = true; return DYN_NO_EXPR; }
    a->items[a->item_count++] = (DynAstItem){.expression = args[i]};
  }
  return rl_push_expr(rl, (DynAstExpr){
      .kind = DYN_EXPR_CALL, .type = ret, .span = span,
      .left = DYN_NO_EXPR, .right = DYN_NO_EXPR,
      .item_start = start, .item_count = argc, .integer = fn_id});
}

uint32_t rl_stmt_local(RegLower *rl, uint32_t local_id, DynType type, DynExprId init, DynSpan span) {
  return rl_push_stmt(rl, (DynAstStmt){
      .kind = DYN_STMT_LOCAL, .declared_type = type, .span = span,
      .expression = init, .target = DYN_NO_EXPR, .local_id = local_id});
}

uint32_t rl_stmt_assign_local(RegLower *rl, uint32_t local_id, DynExprId val, DynSpan span) {
  return rl_push_stmt(rl, (DynAstStmt){
      .kind = DYN_STMT_ASSIGN, .assignment_op = DYN_OP_NONE, .span = span,
      .expression = val, .target = DYN_NO_EXPR, .local_id = local_id});
}

uint32_t rl_stmt_assign_target(RegLower *rl, DynExprId target, DynExprId val, DynSpan span) {
  return rl_push_stmt(rl, (DynAstStmt){
      .kind = DYN_STMT_ASSIGN, .assignment_op = DYN_OP_NONE, .span = span,
      .expression = val, .target = target, .local_id = UINT32_MAX});
}

uint32_t rl_stmt_expr(RegLower *rl, DynExprId expr, DynSpan span) {
  return rl_push_stmt(rl, (DynAstStmt){
      .kind = DYN_STMT_EXPR, .span = span,
      .expression = expr, .target = DYN_NO_EXPR, .local_id = UINT32_MAX});
}

static uint32_t rl_stmt_defer(RegLower *rl, uint32_t inner_stmt, DynSpan span) {
  if (!el_reserve_children(rl->a, 1)) { rl->oom = true; return UINT32_MAX; }
  uint32_t start = (uint32_t)rl->a->child_count;
  rl->a->children[rl->a->child_count++] = inner_stmt;
  return rl_push_stmt(rl, (DynAstStmt){
      .kind = DYN_STMT_DEFER, .span = span,
      .expression = DYN_NO_EXPR, .target = DYN_NO_EXPR, .local_id = UINT32_MAX,
      .body_start = start, .body_count = 1});
}

static uint32_t rl_stmt_defer_block(RegLower *rl, const ErrStmtBuf *buf, DynSpan span) {
  uint32_t start = 0, count = 0;
  rl_commit_children(rl, buf, &start, &count);
  return rl_push_stmt(rl, (DynAstStmt){
      .kind = DYN_STMT_DEFER, .defer_block = true, .span = span,
      .expression = DYN_NO_EXPR, .target = DYN_NO_EXPR, .local_id = UINT32_MAX,
      .body_start = start, .body_count = count});
}

static uint32_t rl_bare_block(RegLower *rl, const ErrStmtBuf *buf, DynSpan span) {
  uint32_t start = 0, count = 0;
  rl_commit_children(rl, buf, &start, &count);
  DynExprId cond = rl_bool(rl, true, span);
  return rl_push_stmt(rl, (DynAstStmt){
      .kind = DYN_STMT_IF, .bare_block = true, .span = span,
      .expression = cond, .target = DYN_NO_EXPR, .local_id = UINT32_MAX,
      .body_start = start, .body_count = count});
}

DynExprId rl_active_reg(RegLower *rl, DynSpan span) {
  if (rl->active_depth == 0) return rl_nil(rl, DYN_TYPE_RAWPTR, span);
  uint32_t lid = rl->active[rl->active_depth - 1].local_id;
  return rl_cast(rl, rl_name(rl, lid, DYN_TYPE_REGION, span), DYN_TYPE_RAWPTR, span);
}

static DynExprId rl_make_string_lit(RegLower *rl, const char *text, size_t len, DynSpan span) {
  DynAstProgram *a = rl->a;
  if (a->string_count == a->string_capacity) {
    size_t c = a->string_capacity ? a->string_capacity * 2 : 16;
    DynAstString *p = realloc(a->strings, c * sizeof(*p));
    if (!p) { a->allocation_failed = true; rl->oom = true; return DYN_NO_EXPR; }
    a->strings = p;
    a->string_capacity = c;
  }
  unsigned char *copy = dyn_ast_string_alloc(a, len + 1);
  if (!copy) { a->allocation_failed = true; rl->oom = true; return DYN_NO_EXPR; }
  if (len) memcpy(copy, text, len);
  copy[len] = 0;
  uint32_t sid = (uint32_t)a->string_count;
  a->strings[a->string_count++] = (DynAstString){copy, len};
  return rl_push_expr(rl, (DynAstExpr){
      .kind = DYN_EXPR_STRING, .type = DYN_TYPE_STRING, .span = span,
      .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .integer = sid});
}

/* Extracts (ptr: *const u8, len: usize) from a str/[]const u8 expression,
   handling empty strings safely without OOB indexing. */
static void rl_emit_slice_parts(RegLower *rl, ErrStmtBuf *pre, DynExprId slice_expr,
                                DynType elem_type, bool is_const, DynSpan span,
                                DynExprId *out_ptr, DynExprId *out_len) {
  DynType slice_t = rl->a->expressions[slice_expr].type;
  DynType ptr_t = sema_intern_pointer(rl->a, elem_type, is_const);
  uint32_t sl_loc = rl_new_local(rl, slice_t);
  el_buf_push(pre, rl_stmt_local(rl, sl_loc, slice_t, slice_expr, span), rl->a);
  uint32_t len_loc = rl_new_local(rl, DYN_TYPE_USIZE);
  el_buf_push(pre, rl_stmt_local(rl, len_loc, DYN_TYPE_USIZE,
                                 rl_len(rl, rl_name(rl, sl_loc, slice_t, span), span), span), rl->a);
  uint32_t ptr_loc = rl_new_local(rl, ptr_t);
  el_buf_push(pre, rl_stmt_local(rl, ptr_loc, ptr_t, rl_nil(rl, ptr_t, span), span), rl->a);

  /* if len_loc > 0 { ptr_loc = &sl_loc[0] } */
  DynExprId cond = rl_push_expr(rl, (DynAstExpr){
      .kind = DYN_EXPR_BINARY, .op = DYN_OP_GT, .type = DYN_TYPE_BOOL, .span = span,
      .left = rl_name(rl, len_loc, DYN_TYPE_USIZE, span),
      .right = rl_int(rl, DYN_TYPE_USIZE, 0, span)});
  DynExprId elem0 = rl_index(rl, rl_name(rl, sl_loc, slice_t, span),
                             rl_int(rl, DYN_TYPE_USIZE, 0, span), elem_type, span);
  DynExprId addr0 = rl_cast(rl, rl_addr(rl, elem0, span), ptr_t, span);
  uint32_t set_ptr = rl_stmt_assign_local(rl, ptr_loc, addr0, span);
  ErrStmtBuf tb; el_buf_init(&tb);
  el_buf_push(&tb, set_ptr, rl->a);
  uint32_t bstart = 0, bcount = 0;
  rl_commit_children(rl, &tb, &bstart, &bcount);
  el_buf_free(&tb);
  el_buf_push(pre, rl_push_stmt(rl, (DynAstStmt){
      .kind = DYN_STMT_IF, .span = span, .expression = cond,
      .target = DYN_NO_EXPR, .local_id = UINT32_MAX,
      .body_start = bstart, .body_count = bcount}), rl->a);

  *out_ptr = rl_name(rl, ptr_loc, ptr_t, span);
  *out_len = rl_name(rl, len_loc, DYN_TYPE_USIZE, span);
}

static void rl_format_default_label(const RegLower *rl, DynSpan span, char *buf, size_t cap) {
  const char *path = NULL;
  unsigned line = 0, col = 0;
  dyn_source_location(rl->s, span.start_byte, &path, &line, &col);
  if (path) {
    const char *slash = strrchr(path, '/');
    if (slash && slash[1]) path = slash + 1;
  }
  const char *fname = NULL;
  size_t flen = 0;
  if (rl->fn_id < rl->a->function_count) {
    DynSpan fn_sp = rl->a->functions[rl->fn_id].name;
    if (fn_sp.end_byte > fn_sp.start_byte) {
      fname = rl->s->text + fn_sp.start_byte;
      flen = fn_sp.end_byte - fn_sp.start_byte;
      size_t pre = dyn_module_prefix_length(fname, flen);
      fname += pre;
      flen -= pre;
    }
  }
  if (fname && flen)
    snprintf(buf, cap, "%s:%u (%.*s)", path ? path : "region", line, (int)flen, fname);
  else
    snprintf(buf, cap, "%s:%u", path ? path : "region", line);
}
static void rl_emit_default_label(RegLower *rl, ErrStmtBuf *pre, const char *text, DynSpan span,
                                  DynExprId *out_ptr, DynExprId *out_len) {
  size_t n = text ? strlen(text) : 0;
  if (!n) {
    *out_ptr = rl_nil(rl, sema_intern_pointer(rl->a, DYN_TYPE_U8, true), span);
    *out_len = rl_int(rl, DYN_TYPE_USIZE, 0, span);
    return;
  }
  DynExprId lit = rl_make_string_lit(rl, text, n, span);
  DynExprId elem0 = rl_index(rl, lit, rl_int(rl, DYN_TYPE_USIZE, 0, span), DYN_TYPE_U8, span);
  DynType cptr = sema_intern_pointer(rl->a, DYN_TYPE_U8, true);
  *out_ptr = rl_cast(rl, rl_addr(rl, elem0, span), cptr, span);
  *out_len = rl_int(rl, DYN_TYPE_USIZE, n, span);
  (void)pre;
}

DynExprId rl_lower_expr(RegLower *rl, ErrStmtBuf *pre, DynExprId id);
void rl_lower_block(RegLower *rl, uint32_t start, uint32_t count, ErrStmtBuf *out);

/* Emits recursive `dyn_region_destroy` calls for a value of type `t` addressed
   by `ptr_expr` (`*T`). */
void rl_emit_destroy_place(RegLower *rl, ErrStmtBuf *out, DynExprId ptr_expr,
                                  DynType t, DynSpan span, unsigned depth) {
  if (depth > 32 || !sema_type_has_region_drop(rl->a, t, 0)) return;
  t = sema_underlying_type(rl->a, t);
  if (t == DYN_TYPE_REGION) {
    DynType rptr = sema_intern_pointer(rl->a, DYN_TYPE_RAWPTR, false);
    DynExprId arg = rl_cast(rl, ptr_expr, rptr, span);
    DynExprId call = rl_call(rl, rl->fn_destroy, &arg, 1, DYN_TYPE_VOID, span);
    el_buf_push(out, rl_stmt_expr(rl, call, span), rl->a);
    return;
  }
  if (dyn_type_is_struct(t)) {
    DynAstStruct st = rl->a->structs[t - DYN_TYPE_STRUCT_BASE];
    if (st.is_dyn_array) {
      if (!sema_type_has_region_drop(rl->a, st.elem_type, 0)) return;
      DynType p_type = rl->a->expressions[ptr_expr].type;
      uint32_t p_loc = rl_new_local(rl, p_type);
      el_buf_push(out, rl_stmt_local(rl, p_loc, p_type, ptr_expr, span), rl->a);
      DynExprId len_e = rl_field(rl, rl_name(rl, p_loc, p_type, span), 1, DYN_TYPE_USIZE, span);
      DynExprId cond = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_BINARY, .op = DYN_OP_GT, .type = DYN_TYPE_BOOL, .span = span,
          .left = len_e, .right = rl_int(rl, DYN_TYPE_USIZE, 0, span)});
      ErrStmtBuf tb; el_buf_init(&tb);
      DynType eptr = sema_intern_pointer(rl->a, st.elem_type, false);
      DynType sl_t = sema_intern_slice(rl->a, st.elem_type, false);
      DynExprId data_e = rl_field(rl, rl_name(rl, p_loc, p_type, span), 0, eptr, span);
      DynExprId len2 = rl_field(rl, rl_name(rl, p_loc, p_type, span), 1, DYN_TYPE_USIZE, span);
      DynExprId sl_e = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_SLICE, .type = sl_t, .boolean = true, .span = span,
          .left = data_e, .right = DYN_NO_EXPR, .integer = len2});
      uint32_t sl_loc = rl_new_local(rl, sl_t);
      el_buf_push(&tb, rl_stmt_local(rl, sl_loc, sl_t, sl_e, span), rl->a);
      uint32_t idx_loc = rl_new_local(rl, DYN_TYPE_USIZE);
      ErrStmtBuf lbody; el_buf_init(&lbody);
      DynExprId elem = rl_index(rl, rl_name(rl, sl_loc, sl_t, span),
                                rl_name(rl, idx_loc, DYN_TYPE_USIZE, span), st.elem_type, span);
      rl_emit_destroy_place(rl, &lbody, rl_addr(rl, elem, span), st.elem_type, span, depth + 1);
      uint32_t lbstart = 0, lbcount = 0;
      rl_commit_children(rl, &lbody, &lbstart, &lbcount);
      el_buf_free(&lbody);
      uint32_t lid = rl->a->loop_count++;
      el_buf_push(&tb, rl_push_stmt(rl, (DynAstStmt){
          .kind = DYN_STMT_FOR, .for_range = true, .span = span,
          .target = rl_int(rl, DYN_TYPE_USIZE, 0, span),
          .expression = rl_field(rl, rl_name(rl, p_loc, p_type, span), 1, DYN_TYPE_USIZE, span),
          .local_id = idx_loc, .loop_id = lid,
          .body_start = lbstart, .body_count = lbcount}), rl->a);
      uint32_t bstart = 0, bcount = 0;
      rl_commit_children(rl, &tb, &bstart, &bcount);
      el_buf_free(&tb);
      el_buf_push(out, rl_push_stmt(rl, (DynAstStmt){
          .kind = DYN_STMT_IF, .span = span, .expression = cond,
          .target = DYN_NO_EXPR, .local_id = UINT32_MAX,
          .body_start = bstart, .body_count = bcount}), rl->a);
      return;
    }
    if (st.is_map) {
      rl_map_destroy(rl, out, ptr_expr, &st, span, depth);
      return;
    }
    if (st.is_union) return;
    /* Evaluate pointer once if needed. */
    uint32_t p_loc = rl_new_local(rl, rl->a->expressions[ptr_expr].type);
    el_buf_push(out, rl_stmt_local(rl, p_loc, rl->a->expressions[ptr_expr].type, ptr_expr, span), rl->a);
    DynType p_type = rl->a->expressions[ptr_expr].type;
    for (uint32_t i = 0; i < st.field_count; ++i) {
      DynType ft = rl->a->fields[st.field_start + i].type;
      if (!sema_type_has_region_drop(rl->a, ft, 0)) continue;
      DynExprId fld = rl_field(rl, rl_name(rl, p_loc, p_type, span), i, ft, span);
      DynExprId fptr = rl_addr(rl, fld, span);
      rl_emit_destroy_place(rl, out, fptr, ft, span, depth + 1);
    }
    return;
  }
  if (dyn_type_is_array(t)) {
    DynAstArray ar = rl->a->arrays[t - DYN_TYPE_ARRAY_BASE];
    uint32_t p_loc = rl_new_local(rl, rl->a->expressions[ptr_expr].type);
    DynType p_type = rl->a->expressions[ptr_expr].type;
    el_buf_push(out, rl_stmt_local(rl, p_loc, p_type, ptr_expr, span), rl->a);
    uint32_t idx_loc = rl_new_local(rl, DYN_TYPE_USIZE);
    ErrStmtBuf body; el_buf_init(&body);
    DynExprId deref = rl_deref(rl, rl_name(rl, p_loc, p_type, span), t, span);
    DynExprId elem = rl_index(rl, deref, rl_name(rl, idx_loc, DYN_TYPE_USIZE, span), ar.element, span);
    rl_emit_destroy_place(rl, &body, rl_addr(rl, elem, span), ar.element, span, depth + 1);
    uint32_t bstart = 0, bcount = 0;
    rl_commit_children(rl, &body, &bstart, &bcount);
    el_buf_free(&body);
    uint32_t lid = rl->a->loop_count++;
    el_buf_push(out, rl_push_stmt(rl, (DynAstStmt){
        .kind = DYN_STMT_FOR, .for_range = true, .span = span,
        .target = rl_int(rl, DYN_TYPE_USIZE, 0, span),
        .expression = rl_int(rl, DYN_TYPE_USIZE, ar.length, span),
        .local_id = idx_loc, .loop_id = lid,
        .body_start = bstart, .body_count = bcount}), rl->a);
  }
}

/* Extracts named options (`block:`, `limit:`, `label:`, `from:`, `zero_on_exit:`)
   from a `DYN_EXPR_REGION_CONFIG` node. */
static void rl_extract_options(RegLower *rl, ErrStmtBuf *pre, DynExprId cfg_id,
                               const char *default_label, DynSpan span,
                               DynExprId *out_block, DynExprId *out_limit,
                               DynExprId *out_lptr, DynExprId *out_llen,
                               DynExprId *out_from, DynExprId *out_zero_on_exit) {
  if (out_block) *out_block = rl_int(rl, DYN_TYPE_USIZE, 0, span);
  if (out_limit) *out_limit = rl_int(rl, DYN_TYPE_USIZE, 0, span);
  if (out_from) *out_from = rl_nil(rl, DYN_TYPE_RAWPTR, span);
  if (out_zero_on_exit) *out_zero_on_exit = DYN_NO_EXPR;
  DynExprId label_expr = DYN_NO_EXPR;

  if (cfg_id != DYN_NO_EXPR && rl->a->expressions[cfg_id].kind == DYN_EXPR_REGION_CONFIG) {
    uint32_t start = rl->a->expressions[cfg_id].item_start;
    uint32_t count = rl->a->expressions[cfg_id].item_count;
    for (uint32_t i = 0; i < count; ++i) {
      DynAstItem item = rl->a->items[start + i];
      DynExprId val = rl_lower_expr(rl, pre, item.expression);
      if (sema_span_is(item.name, rl->s, "block")) {
        if (out_block) *out_block = val;
      } else if (sema_span_is(item.name, rl->s, "limit")) {
        if (out_limit) *out_limit = val;
      } else if (sema_span_is(item.name, rl->s, "label")) {
        label_expr = val;
      } else if (sema_span_is(item.name, rl->s, "zero_on_exit")) {
        if (out_zero_on_exit) *out_zero_on_exit = val;
      } else if (sema_span_is(item.name, rl->s, "from")) {
        /* val is `*region`: ensure parent header is initialized via dyn_region_ensure */
        DynType rptr = sema_intern_pointer(rl->a, DYN_TYPE_RAWPTR, false);
        DynExprId args[3] = {
            rl_cast(rl, val, rptr, span),
            rl_nil(rl, sema_intern_pointer(rl->a, DYN_TYPE_U8, true), span),
            rl_int(rl, DYN_TYPE_USIZE, 0, span),
        };
        if (out_from) *out_from = rl_call(rl, rl->fn_ensure, args, 3, DYN_TYPE_RAWPTR, span);
      }
    }
  }

  if (label_expr != DYN_NO_EXPR) {
    rl_emit_slice_parts(rl, pre, label_expr, DYN_TYPE_U8, true, span, out_lptr, out_llen);
  } else {
    rl_emit_default_label(rl, pre, default_label, span, out_lptr, out_llen);
  }
}

/* Recursively lowers `#clone(val)` for any cloneable type into the active region. */
DynExprId rl_emit_clone_value(RegLower *rl, ErrStmtBuf *pre, DynExprId src_expr,
                                     DynType t, DynSpan span, unsigned depth) {
  if (depth > 32) return src_expr;
  DynType plain = sema_underlying_type(rl->a, t);
  if (!sema_type_has_pointers(rl->a, plain, 0)) {
    return src_expr;
  }
  if (plain == DYN_TYPE_STRING) {
    DynExprId sptr = DYN_NO_EXPR, slen = DYN_NO_EXPR;
    rl_emit_slice_parts(rl, pre, src_expr, DYN_TYPE_U8, true, span, &sptr, &slen);
    uint32_t out_loc = rl_new_local(rl, t);
    el_buf_push(pre, rl_stmt_local(rl, out_loc, t, DYN_NO_EXPR, span), rl->a);
    DynExprId cond = rl_push_expr(rl, (DynAstExpr){
        .kind = DYN_EXPR_BINARY, .op = DYN_OP_GT, .type = DYN_TYPE_BOOL, .span = span,
        .left = slen, .right = rl_int(rl, DYN_TYPE_USIZE, 0, span)});
    DynExprId cargs[3] = {rl_active_reg(rl, span), sptr, slen};
    DynType u8ptr = sema_intern_pointer(rl->a, DYN_TYPE_U8, false);
    DynExprId raw = rl_call(rl, rl->fn_clone_bytes, cargs, 3, u8ptr, span);
    DynType u8slice = sema_intern_slice(rl->a, DYN_TYPE_U8, false);
    DynExprId sliced = rl_push_expr(rl, (DynAstExpr){
        .kind = DYN_EXPR_SLICE, .type = u8slice, .boolean = true, .span = span,
        .left = raw, .right = DYN_NO_EXPR, .integer = slen});
    DynExprId as_str = rl_cast(rl, sliced, t, span);
    ErrStmtBuf tb; el_buf_init(&tb);
    el_buf_push(&tb, rl_stmt_assign_local(rl, out_loc, as_str, span), rl->a);
    uint32_t bstart = 0, bcount = 0;
    rl_commit_children(rl, &tb, &bstart, &bcount);
    el_buf_free(&tb);
    el_buf_push(pre, rl_push_stmt(rl, (DynAstStmt){
        .kind = DYN_STMT_IF, .span = span, .expression = cond,
        .target = DYN_NO_EXPR, .local_id = UINT32_MAX,
        .body_start = bstart, .body_count = bcount}), rl->a);
    return rl_name(rl, out_loc, t, span);
  }
  if (dyn_type_is_slice(plain)) {
    DynAstSlice sl = rl->a->slices[plain - DYN_TYPE_SLICE_BASE];
    DynType res_slice = sema_intern_slice(rl->a, sl.element, false);
    uint32_t src_loc = rl_new_local(rl, plain);
    el_buf_push(pre, rl_stmt_local(rl, src_loc, plain, src_expr, span), rl->a);
    uint32_t len_loc = rl_new_local(rl, DYN_TYPE_USIZE);
    el_buf_push(pre, rl_stmt_local(rl, len_loc, DYN_TYPE_USIZE,
                                   rl_len(rl, rl_name(rl, src_loc, plain, span), span), span), rl->a);
    uint64_t esz = sema_type_layout(rl->sema, rl->a, sl.element, false);
    uint64_t eal = sema_type_layout(rl->sema, rl->a, sl.element, true);
    if (eal == 0) eal = 1;
    DynExprId bytes = rl_push_expr(rl, (DynAstExpr){
        .kind = DYN_EXPR_BINARY, .op = DYN_OP_MUL, .type = DYN_TYPE_USIZE, .span = span,
        .left = rl_name(rl, len_loc, DYN_TYPE_USIZE, span),
        .right = rl_int(rl, DYN_TYPE_USIZE, esz, span)});
    DynExprId aargs[3] = {rl_active_reg(rl, span), bytes, rl_int(rl, DYN_TYPE_USIZE, eal, span)};
    DynExprId raw = rl_call(rl, rl->fn_alloc, aargs, 3, DYN_TYPE_RAWPTR, span);
    DynType eptr = sema_intern_pointer(rl->a, sl.element, false);
    DynExprId dst_sl = rl_push_expr(rl, (DynAstExpr){
        .kind = DYN_EXPR_SLICE, .type = res_slice, .boolean = true, .span = span,
        .left = rl_cast(rl, raw, eptr, span), .right = DYN_NO_EXPR,
        .integer = rl_name(rl, len_loc, DYN_TYPE_USIZE, span)});
    uint32_t out_loc = rl_new_local(rl, res_slice);
    el_buf_push(pre, rl_stmt_local(rl, out_loc, res_slice, dst_sl, span), rl->a);
    uint32_t idx_loc = rl_new_local(rl, DYN_TYPE_USIZE);
    ErrStmtBuf body; el_buf_init(&body);
    DynExprId src_elem = rl_index(rl, rl_name(rl, src_loc, plain, span),
                                  rl_name(rl, idx_loc, DYN_TYPE_USIZE, span), sl.element, span);
    DynExprId cloned_elem = rl_emit_clone_value(rl, &body, src_elem, sl.element, span, depth + 1);
    DynExprId dst_elem = rl_index(rl, rl_name(rl, out_loc, res_slice, span),
                                  rl_name(rl, idx_loc, DYN_TYPE_USIZE, span), sl.element, span);
    el_buf_push(&body, rl_stmt_assign_target(rl, dst_elem, cloned_elem, span), rl->a);
    uint32_t bstart = 0, bcount = 0;
    rl_commit_children(rl, &body, &bstart, &bcount);
    el_buf_free(&body);
    uint32_t lid = rl->a->loop_count++;
    el_buf_push(pre, rl_push_stmt(rl, (DynAstStmt){
        .kind = DYN_STMT_FOR, .for_range = true, .span = span,
        .target = rl_int(rl, DYN_TYPE_USIZE, 0, span),
        .expression = rl_name(rl, len_loc, DYN_TYPE_USIZE, span),
        .local_id = idx_loc, .loop_id = lid,
        .body_start = bstart, .body_count = bcount}), rl->a);
    return rl_name(rl, out_loc, res_slice, span);
  }
  if (dyn_type_is_struct(plain)) {
    DynAstStruct st = rl->a->structs[plain - DYN_TYPE_STRUCT_BASE];
    uint32_t src_loc = rl_new_local(rl, t);
    el_buf_push(pre, rl_stmt_local(rl, src_loc, t, src_expr, span), rl->a);
    uint32_t out_loc = rl_new_local(rl, t);
    el_buf_push(pre, rl_stmt_local(rl, out_loc, t, rl_name(rl, src_loc, t, span), span), rl->a);
    for (uint32_t i = 0; i < st.field_count; ++i) {
      DynType ft = rl->a->fields[st.field_start + i].type;
      if (!sema_type_has_pointers(rl->a, ft, 0)) continue;
      DynExprId sf = rl_field(rl, rl_name(rl, src_loc, t, span), i, ft, span);
      DynExprId cf = rl_emit_clone_value(rl, pre, sf, ft, span, depth + 1);
      DynExprId df = rl_field(rl, rl_name(rl, out_loc, t, span), i, ft, span);
      el_buf_push(pre, rl_stmt_assign_target(rl, df, cf, span), rl->a);
    }
    return rl_name(rl, out_loc, t, span);
  }
  return src_expr;
}

/* Finds the field index of a direct `DYN_TYPE_REGION` field in struct `t`, or UINT32_MAX. */
static uint32_t rl_struct_region_field(DynAstProgram *a, DynType t) {
  t = sema_underlying_type(a, t);
  if (dyn_type_is_pointer(t)) t = sema_underlying_type(a, a->pointers[t - DYN_TYPE_POINTER_BASE].pointee);
  if (!dyn_type_is_struct(t)) return UINT32_MAX;
  DynAstStruct *st = &a->structs[t - DYN_TYPE_STRUCT_BASE];
  for (uint32_t i = 0; i < st->field_count; ++i) {
    if (sema_underlying_type(a, a->fields[st->field_start + i].type) == DYN_TYPE_REGION)
      return i;
  }
  return UINT32_MAX;
}

static uint32_t rl_root_local(const DynAstProgram *a, DynExprId id) {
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

static bool rl_owner_is_active(const RegLower *rl, uint32_t owner_local) {
  if (owner_local == UINT32_MAX) return false;
  for (uint32_t i = 0; i < rl->active_depth; ++i)
    if (rl->active[i].owner_local == owner_local) return true;
  for (uint32_t i = 0; i < rl->hoisted_count; ++i)
    if (rl->hoisted_owners[i] == owner_local) return true;
  return false;
}

static bool rl_expr_mutates_local(const DynAstProgram *a, DynExprId id, uint32_t loc, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 64) return false;
  const DynAstExpr *e = &a->expressions[id];
  if ((e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS) ||
      e->kind == DYN_EXPR_TAKE || e->kind == DYN_EXPR_CLEAR ||
      e->kind == DYN_EXPR_PUSH || e->kind == DYN_EXPR_POP || e->kind == DYN_EXPR_DELETE ||
      e->kind == DYN_EXPR_SWAP_DELETE ||
      e->kind == DYN_EXPR_RESERVE || e->kind == DYN_EXPR_UPSERT) {
    if (rl_root_local(a, e->left) == loc) return true;
  }
  if (e->kind == DYN_EXPR_CALL && e->item_count) {
    for (uint32_t i = 0; i < e->item_count; ++i)
      if (rl_expr_mutates_local(a, a->items[e->item_start + i].expression, loc, depth + 1)) return true;
    return rl_expr_mutates_local(a, e->left, loc, depth + 1);
  }
  if (rl_expr_mutates_local(a, e->left, loc, depth + 1)) return true;
  if (rl_expr_mutates_local(a, e->right, loc, depth + 1)) return true;
  if (e->kind == DYN_EXPR_SLICE && rl_expr_mutates_local(a, (DynExprId)e->integer, loc, depth + 1)) return true;
  if (e->kind != DYN_EXPR_OFFSET && e->kind != DYN_EXPR_REGION_CONFIG && !dyn_expr_has_block(e)) {
    for (uint32_t i = 0; i < e->item_count; ++i)
      if (rl_expr_mutates_local(a, a->items[e->item_start + i].expression, loc, depth + 1)) return true;
  }
  return false;
}

static bool rl_block_mutates_or_declares_local(const DynAstProgram *a, uint32_t start, uint32_t count,
                                               uint32_t loc, unsigned depth) {
  if (depth > 64) return true;
  for (uint32_t i = 0; i < count; ++i) {
    const DynAstStmt *st = &a->statements[a->children[start + i]];
    if (st->kind == DYN_STMT_LOCAL && st->local_id == loc) return true;
    if (st->kind == DYN_STMT_ASSIGN) {
      if (st->local_id == loc || (st->target != DYN_NO_EXPR && rl_root_local(a, st->target) == loc))
        return true;
    }
    if (st->kind == DYN_STMT_IN && rl_root_local(a, st->expression) == loc) return true;
    if (rl_expr_mutates_local(a, st->expression, loc, 0)) return true;
    if (rl_expr_mutates_local(a, st->target, loc, 0)) return true;
    if (st->body_count && rl_block_mutates_or_declares_local(a, st->body_start, st->body_count, loc, depth + 1))
      return true;
    if (st->else_count && rl_block_mutates_or_declares_local(a, st->else_start, st->else_count, loc, depth + 1))
      return true;
    if (st->kind == DYN_STMT_CASE) {
      for (uint32_t j = 0; j < st->case_arm_count; ++j)
        if (rl_block_mutates_or_declares_local(a, a->case_arms[st->case_arm_start + j].body_start,
                                               a->case_arms[st->case_arm_start + j].body_count, loc, depth + 1))
          return true;
    }
  }
  return false;
}

/* Collects base expressions whose direct `region` field should be auto-pinned
   while evaluating `id` (reads of pointer/slice/str fields from a region-owning struct). */
typedef struct {
  DynExprId bases[8];
  uint32_t rfields[8];
  uint32_t count;
} RegPinList;

static void rl_collect_pins(RegLower *rl, DynExprId id, RegPinList *pins, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= rl->a->expression_count || depth > 64 || pins->count >= 8) return;
  const DynAstExpr *e = &rl->a->expressions[id];
  if (e->kind == DYN_EXPR_FIELD && e->left != DYN_NO_EXPR) {
    DynType base_t = rl->a->expressions[e->left].type;
    uint32_t rf = rl_struct_region_field(rl->a, base_t);
    if (rf != UINT32_MAX && e->integer != rf && sema_type_has_pointers(rl->a, e->type, 0)) {
      uint32_t owner = rl_root_local(rl->a, e->left);
      if (!rl_owner_is_active(rl, owner) && sema_pure_operand(rl->a, e->left, 0)) {
        bool dup = false;
        for (uint32_t i = 0; i < pins->count; ++i)
          if (owner != UINT32_MAX && rl_root_local(rl->a, pins->bases[i]) == owner) dup = true;
        if (!dup) {
          pins->bases[pins->count] = e->left;
          pins->rfields[pins->count] = rf;
          ++pins->count;
        }
      }
    }
  }
  if (e->kind == DYN_EXPR_IF || e->kind == DYN_EXPR_CASE || (e->kind == DYN_EXPR_CATCH && e->boolean)) {
    rl_collect_pins(rl, e->left, pins, depth + 1);
    return;
  }
  rl_collect_pins(rl, e->left, pins, depth + 1);
  rl_collect_pins(rl, e->right, pins, depth + 1);
  if (e->kind == DYN_EXPR_SLICE && (DynExprId)e->integer != DYN_NO_EXPR)
    rl_collect_pins(rl, (DynExprId)e->integer, pins, depth + 1);
  if (e->kind != DYN_EXPR_OFFSET && e->kind != DYN_EXPR_REGION_CONFIG) {
    for (uint32_t i = 0; i < e->item_count; ++i)
      rl_collect_pins(rl, rl->a->items[e->item_start + i].expression, pins, depth + 1);
  }
}

static void rl_collect_loop_hoist_pins(RegLower *rl, uint32_t start, uint32_t count,
                                       uint32_t loop_loc, uint32_t loop_key_loc,
                                       uint32_t root_start, uint32_t root_count,
                                       RegPinList *pins, unsigned depth) {
  if (depth > 32 || pins->count >= 8) return;
  for (uint32_t i = 0; i < count && pins->count < 8; ++i) {
    const DynAstStmt *st = &rl->a->statements[rl->a->children[start + i]];
    if (st->kind == DYN_STMT_DEFER || st->kind == DYN_STMT_ERRDEFER) continue;
    RegPinList cand = {0};
    rl_collect_pins(rl, st->expression, &cand, 0);
    if (st->kind == DYN_STMT_ASSIGN || st->kind == DYN_STMT_FOR)
      rl_collect_pins(rl, st->target, &cand, 0);
    for (uint32_t k = 0; k < cand.count && pins->count < 8; ++k) {
      DynExprId b = cand.bases[k];
      if (b == DYN_NO_EXPR || rl->a->expressions[b].kind != DYN_EXPR_NAME) continue;
      uint32_t owner = (uint32_t)rl->a->expressions[b].integer;
      if (owner == loop_loc || owner == loop_key_loc) continue;
      if (rl_block_mutates_or_declares_local(rl->a, root_start, root_count, owner, 0)) continue;
      bool dup = false;
      for (uint32_t p = 0; p < pins->count; ++p)
        if (rl_root_local(rl->a, pins->bases[p]) == owner) dup = true;
      if (!dup) {
        pins->bases[pins->count] = b;
        pins->rfields[pins->count] = cand.rfields[k];
        ++pins->count;
      }
    }
    if (st->body_count)
      rl_collect_loop_hoist_pins(rl, st->body_start, st->body_count, loop_loc, loop_key_loc,
                                 root_start, root_count, pins, depth + 1);
    if (st->else_count)
      rl_collect_loop_hoist_pins(rl, st->else_start, st->else_count, loop_loc, loop_key_loc,
                                 root_start, root_count, pins, depth + 1);
  }
}

static DynExprId rl_dyn_array_slice(RegLower *rl, ErrStmtBuf *pre, DynExprId arr_expr,
                                    bool is_const, DynSpan span) {
  DynType at = rl->a->expressions[arr_expr].type;
  DynType arr_t = dyn_type_is_pointer(at) ? rl->a->pointers[at - DYN_TYPE_POINTER_BASE].pointee : at;
  DynAstStruct da = rl->a->structs[arr_t - DYN_TYPE_STRUCT_BASE];
  DynType ptr_t = sema_intern_pointer(rl->a, arr_t, is_const);
  DynExprId ptr_val = dyn_type_is_pointer(at) ? arr_expr : rl_addr(rl, arr_expr, span);
  uint32_t ploc = rl_new_local(rl, ptr_t);
  el_buf_push(pre, rl_stmt_local(rl, ploc, ptr_t, ptr_val, span), rl->a);

  DynType sl_t = sema_intern_slice(rl->a, da.elem_type, is_const);
  uint32_t sloc = rl_new_local(rl, sl_t);
  el_buf_push(pre, rl_stmt_local(rl, sloc, sl_t, DYN_NO_EXPR, span), rl->a);

  DynExprId len_e = rl_field(rl, rl_name(rl, ploc, ptr_t, span), 1, DYN_TYPE_USIZE, span);
  DynExprId cond = rl_push_expr(rl, (DynAstExpr){
      .kind = DYN_EXPR_BINARY, .op = DYN_OP_GT, .type = DYN_TYPE_BOOL, .span = span,
      .left = len_e, .right = rl_int(rl, DYN_TYPE_USIZE, 0, span)});
  DynType eptr_raw = sema_intern_pointer(rl->a, da.elem_type, false);
  DynType eptr_want = sema_intern_pointer(rl->a, da.elem_type, is_const);
  DynExprId data_e = rl_field(rl, rl_name(rl, ploc, ptr_t, span), 0, eptr_raw, span);
  if (is_const) data_e = rl_cast(rl, data_e, eptr_want, span);
  DynExprId len2 = rl_field(rl, rl_name(rl, ploc, ptr_t, span), 1, DYN_TYPE_USIZE, span);
  DynExprId sl_val = rl_push_expr(rl, (DynAstExpr){
      .kind = DYN_EXPR_SLICE, .type = sl_t, .boolean = true, .span = span,
      .left = data_e, .right = DYN_NO_EXPR, .integer = len2});
  ErrStmtBuf tb; el_buf_init(&tb);
  el_buf_push(&tb, rl_stmt_assign_local(rl, sloc, sl_val, span), rl->a);
  uint32_t bstart = 0, bcount = 0;
  rl_commit_children(rl, &tb, &bstart, &bcount);
  el_buf_free(&tb);
  el_buf_push(pre, rl_push_stmt(rl, (DynAstStmt){
      .kind = DYN_STMT_IF, .span = span, .expression = cond,
      .target = DYN_NO_EXPR, .local_id = UINT32_MAX,
      .body_start = bstart, .body_count = bcount}), rl->a);
  return rl_name(rl, sloc, sl_t, span);
}

/* Synthesizes `[]ColT` (or `[]const ColT`) for column `col_field` (>= 3) of `#soa(T)`. */
static DynExprId rl_soa_col_slice(RegLower *rl, ErrStmtBuf *pre, DynExprId soa_expr,
                                  uint32_t col_field, bool is_const, DynSpan span) {
  DynType at = rl->a->expressions[soa_expr].type;
  DynType soa_t = dyn_type_is_pointer(at) ? rl->a->pointers[at - DYN_TYPE_POINTER_BASE].pointee : at;
  DynAstStruct soa = rl->a->structs[soa_t - DYN_TYPE_STRUCT_BASE];
  DynType cptr_raw = rl->a->fields[soa.field_start + col_field].type;
  DynType col_elem = rl->a->pointers[cptr_raw - DYN_TYPE_POINTER_BASE].pointee;
  DynType ptr_t = sema_intern_pointer(rl->a, soa_t, is_const);
  DynExprId ptr_val = dyn_type_is_pointer(at) ? soa_expr : rl_addr(rl, soa_expr, span);
  uint32_t ploc = rl_new_local(rl, ptr_t);
  el_buf_push(pre, rl_stmt_local(rl, ploc, ptr_t, ptr_val, span), rl->a);

  DynType sl_t = sema_intern_slice(rl->a, col_elem, is_const);
  uint32_t sloc = rl_new_local(rl, sl_t);
  el_buf_push(pre, rl_stmt_local(rl, sloc, sl_t, DYN_NO_EXPR, span), rl->a);

  DynExprId len_e = rl_field(rl, rl_name(rl, ploc, ptr_t, span), 0, DYN_TYPE_USIZE, span);
  DynExprId cond = rl_push_expr(rl, (DynAstExpr){
      .kind = DYN_EXPR_BINARY, .op = DYN_OP_GT, .type = DYN_TYPE_BOOL, .span = span,
      .left = len_e, .right = rl_int(rl, DYN_TYPE_USIZE, 0, span)});
  DynType cptr_want = sema_intern_pointer(rl->a, col_elem, is_const);
  DynExprId data_e = rl_field(rl, rl_name(rl, ploc, ptr_t, span), col_field, cptr_raw, span);
  if (is_const) data_e = rl_cast(rl, data_e, cptr_want, span);
  DynExprId len2 = rl_field(rl, rl_name(rl, ploc, ptr_t, span), 0, DYN_TYPE_USIZE, span);
  DynExprId sl_val = rl_push_expr(rl, (DynAstExpr){
      .kind = DYN_EXPR_SLICE, .type = sl_t, .boolean = true, .span = span,
      .left = data_e, .right = DYN_NO_EXPR, .integer = len2});
  ErrStmtBuf tb; el_buf_init(&tb);
  el_buf_push(&tb, rl_stmt_assign_local(rl, sloc, sl_val, span), rl->a);
  uint32_t bstart = 0, bcount = 0;
  rl_commit_children(rl, &tb, &bstart, &bcount);
  el_buf_free(&tb);
  el_buf_push(pre, rl_push_stmt(rl, (DynAstStmt){
      .kind = DYN_STMT_IF, .span = span, .expression = cond,
      .target = DYN_NO_EXPR, .local_id = UINT32_MAX,
      .body_start = bstart, .body_count = bcount}), rl->a);
  return rl_name(rl, sloc, sl_t, span);
}

/* Reallocates every column of `*#soa(T)` to `nc_loc` elements with >= 16-byte SIMD alignment. */
static void rl_soa_grow_cols(RegLower *rl, ErrStmtBuf *tb, uint32_t ploc, DynType pt,
                             DynAstStruct soa, uint32_t nc_loc, DynSpan span) {
  /* if p.$reg == nil { p.$reg = active_reg } */
  {
    DynExprId rcond = rl_push_expr(rl, (DynAstExpr){
        .kind = DYN_EXPR_BINARY, .op = DYN_OP_EQ, .type = DYN_TYPE_BOOL, .span = span,
        .left = rl_field(rl, rl_name(rl, ploc, pt, span), 2, DYN_TYPE_RAWPTR, span),
        .right = rl_nil(rl, DYN_TYPE_RAWPTR, span)});
    ErrStmtBuf rb; el_buf_init(&rb);
    el_buf_push(&rb, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, ploc, pt, span), 2, DYN_TYPE_RAWPTR, span),
                                           rl_active_reg(rl, span), span), rl->a);
    uint32_t rs = 0, rc = 0; rl_commit_children(rl, &rb, &rs, &rc); el_buf_free(&rb);
    el_buf_push(tb, rl_push_stmt(rl, (DynAstStmt){
        .kind = DYN_STMT_IF, .span = span, .expression = rcond,
        .target = DYN_NO_EXPR, .local_id = UINT32_MAX, .body_start = rs, .body_count = rc}), rl->a);
  }
  for (uint32_t fi = 3; fi < soa.field_count; ++fi) {
    DynType cptr_t = rl->a->fields[soa.field_start + fi].type;
    DynType ft = rl->a->pointers[cptr_t - DYN_TYPE_POINTER_BASE].pointee;
    uint64_t fsz = sema_type_layout(rl->sema, rl->a, ft, false);
    uint64_t fal = sema_type_layout(rl->sema, rl->a, ft, true);
    if (fal < 16) fal = 16; /* 16-byte SIMD alignment for every SoA column */
    DynExprId old_bytes = rl_push_expr(rl, (DynAstExpr){
        .kind = DYN_EXPR_BINARY, .op = DYN_OP_MUL, .type = DYN_TYPE_USIZE, .span = span,
        .left = rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span),
        .right = rl_int(rl, DYN_TYPE_USIZE, fsz, span)});
    DynExprId new_bytes = rl_push_expr(rl, (DynAstExpr){
        .kind = DYN_EXPR_BINARY, .op = DYN_OP_MUL, .type = DYN_TYPE_USIZE, .span = span,
        .left = rl_name(rl, nc_loc, DYN_TYPE_USIZE, span),
        .right = rl_int(rl, DYN_TYPE_USIZE, fsz, span)});
    DynExprId rargs[6] = {
        rl_field(rl, rl_name(rl, ploc, pt, span), 2, DYN_TYPE_RAWPTR, span),
        rl_cast(rl, rl_field(rl, rl_name(rl, ploc, pt, span), fi, cptr_t, span), DYN_TYPE_RAWPTR, span),
        old_bytes, new_bytes, rl_int(rl, DYN_TYPE_USIZE, fal, span), rl_int(rl, DYN_TYPE_U64, 0, span)};
    DynExprId fresh = rl_cast(rl, rl_call(rl, rl->fn_realloc_buf, rargs, 6, DYN_TYPE_RAWPTR, span), cptr_t, span);
    el_buf_push(tb, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, ploc, pt, span), fi, cptr_t, span), fresh, span), rl->a);
  }
  el_buf_push(tb, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span),
                                        rl_name(rl, nc_loc, DYN_TYPE_USIZE, span), span), rl->a);
}

/* Gathers element `iloc` from `*#soa(T)` (`ploc`) into a newly allocated local of type `T`. */
static DynExprId rl_soa_gather(RegLower *rl, ErrStmtBuf *pre, uint32_t ploc, DynType pt,
                               DynAstStruct soa, uint32_t iloc, DynSpan span) {
  uint32_t vloc = rl_new_local(rl, soa.elem_type);
  el_buf_push(pre, rl_stmt_local(rl, vloc, soa.elem_type, DYN_NO_EXPR, span), rl->a);
  for (uint32_t fi = 3; fi < soa.field_count; ++fi) {
    uint32_t ef = fi - 3;
    DynType cptr_t = rl->a->fields[soa.field_start + fi].type;
    DynType ft = rl->a->pointers[cptr_t - DYN_TYPE_POINTER_BASE].pointee;
    DynType sl_t = sema_intern_slice(rl->a, ft, false);
    DynExprId sl = rl_push_expr(rl, (DynAstExpr){
        .kind = DYN_EXPR_SLICE, .type = sl_t, .boolean = true, .span = span,
        .left = rl_field(rl, rl_name(rl, ploc, pt, span), fi, cptr_t, span),
        .right = DYN_NO_EXPR,
        .integer = rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span)});
    DynExprId val = rl_index(rl, sl, rl_name(rl, iloc, DYN_TYPE_USIZE, span), ft, span);
    DynExprId dst = rl_field(rl, rl_name(rl, vloc, soa.elem_type, span), ef, ft, span);
    el_buf_push(pre, rl_stmt_assign_target(rl, dst, val, span), rl->a);
  }
  return rl_name(rl, vloc, soa.elem_type, span);
}

/* Emits `if idx >= p.len { #panic(msg) }` for `*#soa(T)`. */
static void rl_soa_bounds_check(RegLower *rl, ErrStmtBuf *pre, uint32_t ploc, DynType pt,
                                uint32_t iloc, const char *msg, DynSpan span) {
  DynExprId oob = rl_push_expr(rl, (DynAstExpr){
      .kind = DYN_EXPR_BINARY, .op = DYN_OP_GE, .type = DYN_TYPE_BOOL, .span = span,
      .left = rl_name(rl, iloc, DYN_TYPE_USIZE, span),
      .right = rl_field(rl, rl_name(rl, ploc, pt, span), 0, DYN_TYPE_USIZE, span)});
  DynExprId pmsg = rl_make_string_lit(rl, msg, strlen(msg), span);
  uint32_t pstmt = rl_push_stmt(rl, (DynAstStmt){
      .kind = DYN_STMT_PANIC, .span = span, .expression = pmsg,
      .target = DYN_NO_EXPR, .local_id = UINT32_MAX});
  ErrStmtBuf pb; el_buf_init(&pb); el_buf_push(&pb, pstmt, rl->a);
  uint32_t bs = 0, bc = 0; rl_commit_children(rl, &pb, &bs, &bc); el_buf_free(&pb);
  el_buf_push(pre, rl_push_stmt(rl, (DynAstStmt){
      .kind = DYN_STMT_IF, .span = span, .expression = oob,
      .target = DYN_NO_EXPR, .local_id = UINT32_MAX, .body_start = bs, .body_count = bc}), rl->a);
}


static void rl_emit_region_flag(RegLower *rl, ErrStmtBuf *pre, uint32_t fn_id,
                                DynExprId hdr_raw, DynExprId flag_expr, DynSpan span) {
  if (flag_expr == DYN_NO_EXPR || fn_id == UINT32_MAX) return;
  DynAstExpr se = rl->a->expressions[flag_expr];
  if (se.kind == DYN_EXPR_BOOL) {
    if (!se.boolean) return;
    el_buf_push(pre, rl_stmt_expr(rl, rl_call(rl, fn_id, &hdr_raw, 1, DYN_TYPE_VOID, span), span), rl->a);
    return;
  }
  ErrStmtBuf tb; el_buf_init(&tb);
  el_buf_push(&tb, rl_stmt_expr(rl, rl_call(rl, fn_id, &hdr_raw, 1, DYN_TYPE_VOID, span), span), rl->a);
  el_buf_push(pre, rl_if_stmt(rl, flag_expr, &tb, NULL, span), rl->a);
  el_buf_free(&tb);
}

DynExprId rl_lower_expr(RegLower *rl, ErrStmtBuf *pre, DynExprId id) {
  if (id == DYN_NO_EXPR || id >= rl->a->expression_count || rl->oom) return id;
  DynAstExpr e = rl->a->expressions[id];
  DynSpan span = e.span;

  if (e.kind == DYN_EXPR_REGION_CONFIG) {
    DynExprId blk, lim, lptr, llen, from, zoe;
    char default_lbl[160];
    rl_format_default_label(rl, span, default_lbl, sizeof(default_lbl));
    rl_extract_options(rl, pre, id, default_lbl, span, &blk, &lim, &lptr, &llen, &from, &zoe);
    DynExprId args[5] = {blk, lim, lptr, llen, from};
    DynExprId raw = rl_call(rl, rl->fn_new, args, 5, DYN_TYPE_RAWPTR, span);
    if (zoe != DYN_NO_EXPR) {
      uint32_t hloc = rl_new_local(rl, DYN_TYPE_RAWPTR);
      el_buf_push(pre, rl_stmt_local(rl, hloc, DYN_TYPE_RAWPTR, raw, span), rl->a);
      rl_emit_region_flag(rl, pre, rl->fn_set_zero_on_exit, rl_name(rl, hloc, DYN_TYPE_RAWPTR, span), zoe, span);
      return rl_cast(rl, rl_name(rl, hloc, DYN_TYPE_RAWPTR, span), DYN_TYPE_REGION, span);
    }
    return rl_cast(rl, raw, DYN_TYPE_REGION, span);
  }

  if (e.kind == DYN_EXPR_TRY_ALLOC) {
    DynExprId reg = rl_active_reg(rl, span);
    DynType res_t = e.type;
    DynAstEnum ren = rl->a->enums[res_t - DYN_TYPE_ENUM_BASE];
    uint32_t vstart = ren.variant_start;
    DynType ok_t = ren.ok_type;
    /* Initialize result local to Err (tag 1) so any failure leaves Err. */
    DynExprId err_val = rl_push_expr(rl, (DynAstExpr){
        .kind = DYN_EXPR_ENUM, .type = res_t, .span = span,
        .left = DYN_NO_EXPR, .right = DYN_NO_EXPR,
        .item_start = (uint32_t)rl->a->item_count, .item_count = 0, .integer = vstart + 1});
    uint32_t rloc = rl_new_local(rl, res_t);
    el_buf_push(pre, rl_stmt_local(rl, rloc, res_t, err_val, span), rl->a);
    if (e.boolean && e.right != DYN_NO_EXPR) {
      /* #try_alloc([]T, count) */
      DynType slice_t = (DynType)e.integer;
      DynAstSlice sl = rl->a->slices[slice_t - DYN_TYPE_SLICE_BASE];
      DynExprId cnt_val = rl_lower_expr(rl, pre, e.right);
      uint32_t cnt_loc = rl_new_local(rl, DYN_TYPE_USIZE);
      el_buf_push(pre, rl_stmt_local(rl, cnt_loc, DYN_TYPE_USIZE, cnt_val, span), rl->a);
      uint64_t esz = sema_type_layout(rl->sema, rl->a, sl.element, false);
      uint64_t eal = sema_type_layout(rl->sema, rl->a, sl.element, true);
      if (eal == 0) eal = 1;
      uint64_t max_usize = rl->sema->pointer_bytes == 4 ? UINT32_MAX : UINT64_MAX;
      uint64_t max_cnt = esz > 0 ? (max_usize / esz) : max_usize;
      DynExprId no_ovf = rl_bin(rl, DYN_OP_LE, DYN_TYPE_BOOL,
                                rl_name(rl, cnt_loc, DYN_TYPE_USIZE, span),
                                rl_int(rl, DYN_TYPE_USIZE, max_cnt, span), false, span);
      ErrStmtBuf outer_tb; el_buf_init(&outer_tb);
      DynExprId bytes = rl_bin(rl, DYN_OP_MUL, DYN_TYPE_USIZE,
                               rl_name(rl, cnt_loc, DYN_TYPE_USIZE, span),
                               rl_int(rl, DYN_TYPE_USIZE, esz, span), true, span);
      DynExprId args[3] = {reg, bytes, rl_int(rl, DYN_TYPE_USIZE, eal, span)};
      uint32_t raw_loc = rl_new_local(rl, DYN_TYPE_RAWPTR);
      el_buf_push(&outer_tb, rl_stmt_local(rl, raw_loc, DYN_TYPE_RAWPTR,
                                           rl_call(rl, rl->fn_try_alloc, args, 3, DYN_TYPE_RAWPTR, span), span), rl->a);
      DynExprId ok_cond = rl_bin(rl, DYN_OP_NE, DYN_TYPE_BOOL,
                                 rl_name(rl, raw_loc, DYN_TYPE_RAWPTR, span),
                                 rl_nil(rl, DYN_TYPE_RAWPTR, span), false, span);
      ErrStmtBuf tb; el_buf_init(&tb);
      DynType eptr = sema_intern_pointer(rl->a, sl.element, false);
      DynExprId sliced = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_SLICE, .type = slice_t, .boolean = true, .span = span,
          .left = rl_cast(rl, rl_name(rl, raw_loc, DYN_TYPE_RAWPTR, span), eptr, span),
          .right = DYN_NO_EXPR,
          .integer = rl_name(rl, cnt_loc, DYN_TYPE_USIZE, span)});
      uint32_t out_loc = rl_new_local(rl, slice_t);
      el_buf_push(&tb, rl_stmt_local(rl, out_loc, slice_t, sliced, span), rl->a);
      if (dyn_type_is_struct(sl.element) && sema_struct_has_defaults(rl->a, sl.element, 0)) {
        uint32_t idx_loc = rl_new_local(rl, DYN_TYPE_USIZE);
        ErrStmtBuf body; el_buf_init(&body);
        DynExprId def = sema_fresh_struct(rl->a, sl.element, span);
        if (def != DYN_NO_EXPR) {
          unsigned dummy_err = 0;
          (void)sema_check_expr(rl->sema, rl->a, def, rl->s, &dummy_err, sl.element);
          def = rl_lower_expr(rl, &body, def);
          DynExprId dst = rl_index(rl, rl_name(rl, out_loc, slice_t, span),
                                   rl_name(rl, idx_loc, DYN_TYPE_USIZE, span), sl.element, span);
          el_buf_push(&body, rl_stmt_assign_target(rl, dst, def, span), rl->a);
        }
        uint32_t bstart = 0, bcount = 0;
        rl_commit_children(rl, &body, &bstart, &bcount);
        el_buf_free(&body);
        uint32_t lid = rl->a->loop_count++;
        el_buf_push(&tb, rl_push_stmt(rl, (DynAstStmt){
            .kind = DYN_STMT_FOR, .for_range = true, .span = span,
            .target = rl_int(rl, DYN_TYPE_USIZE, 0, span),
            .expression = rl_name(rl, cnt_loc, DYN_TYPE_USIZE, span),
            .local_id = idx_loc, .loop_id = lid,
            .body_start = bstart, .body_count = bcount}), rl->a);
      }
      uint32_t istart = (uint32_t)rl->a->item_count;
      if (el_reserve_item(rl->a))
        rl->a->items[rl->a->item_count++] = (DynAstItem){.expression = rl_name(rl, out_loc, slice_t, span)};
      DynExprId ok_val = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_ENUM, .type = res_t, .span = span,
          .left = DYN_NO_EXPR, .right = DYN_NO_EXPR,
          .item_start = istart, .item_count = 1, .integer = vstart});
      el_buf_push(&tb, rl_stmt_assign_local(rl, rloc, ok_val, span), rl->a);
      el_buf_push(&outer_tb, rl_if_stmt(rl, ok_cond, &tb, NULL, span), rl->a);
      el_buf_free(&tb);
      el_buf_push(pre, rl_if_stmt(rl, no_ovf, &outer_tb, NULL, span), rl->a);
      el_buf_free(&outer_tb);
      return rl_name(rl, rloc, res_t, span);
    }
    if (e.boolean) {
      /* #try_alloc(T) */
      DynType target_t = (DynType)e.integer;
      uint64_t sz = sema_type_layout(rl->sema, rl->a, target_t, false);
      uint64_t al = sema_type_layout(rl->sema, rl->a, target_t, true);
      if (al == 0) al = 1;
      DynExprId args[3] = {reg, rl_int(rl, DYN_TYPE_USIZE, sz, span), rl_int(rl, DYN_TYPE_USIZE, al, span)};
      uint32_t raw_loc = rl_new_local(rl, DYN_TYPE_RAWPTR);
      el_buf_push(pre, rl_stmt_local(rl, raw_loc, DYN_TYPE_RAWPTR,
                                     rl_call(rl, rl->fn_try_alloc, args, 3, DYN_TYPE_RAWPTR, span), span), rl->a);
      DynExprId ok_cond = rl_bin(rl, DYN_OP_NE, DYN_TYPE_BOOL,
                                 rl_name(rl, raw_loc, DYN_TYPE_RAWPTR, span),
                                 rl_nil(rl, DYN_TYPE_RAWPTR, span), false, span);
      ErrStmtBuf tb; el_buf_init(&tb);
      uint32_t ploc = rl_new_local(rl, ok_t);
      el_buf_push(&tb, rl_stmt_local(rl, ploc, ok_t, rl_cast(rl, rl_name(rl, raw_loc, DYN_TYPE_RAWPTR, span), ok_t, span), span), rl->a);
      if (dyn_type_is_struct(target_t) && sema_struct_has_defaults(rl->a, target_t, 0)) {
        DynExprId def = sema_fresh_struct(rl->a, target_t, span);
        if (def != DYN_NO_EXPR) {
          unsigned dummy_err = 0;
          (void)sema_check_expr(rl->sema, rl->a, def, rl->s, &dummy_err, target_t);
          def = rl_lower_expr(rl, &tb, def);
          el_buf_push(&tb, rl_stmt_assign_target(rl, rl_deref(rl, rl_name(rl, ploc, ok_t, span), target_t, span),
                                                 def, span), rl->a);
        }
      }
      uint32_t istart = (uint32_t)rl->a->item_count;
      if (el_reserve_item(rl->a))
        rl->a->items[rl->a->item_count++] = (DynAstItem){.expression = rl_name(rl, ploc, ok_t, span)};
      DynExprId ok_val = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_ENUM, .type = res_t, .span = span,
          .left = DYN_NO_EXPR, .right = DYN_NO_EXPR,
          .item_start = istart, .item_count = 1, .integer = vstart});
      el_buf_push(&tb, rl_stmt_assign_local(rl, rloc, ok_val, span), rl->a);
      el_buf_push(pre, rl_if_stmt(rl, ok_cond, &tb, NULL, span), rl->a);
      el_buf_free(&tb);
      return rl_name(rl, rloc, res_t, span);
    }
    /* #try_alloc(val) */
    DynExprId val = rl_lower_expr(rl, pre, e.left);
    DynType val_t = rl->a->expressions[val].type;
    uint32_t vloc = rl_new_local(rl, val_t);
    el_buf_push(pre, rl_stmt_local(rl, vloc, val_t, val, span), rl->a);
    uint64_t sz = sema_type_layout(rl->sema, rl->a, val_t, false);
    uint64_t al = sema_type_layout(rl->sema, rl->a, val_t, true);
    if (al == 0) al = 1;
    DynExprId args[3] = {reg, rl_int(rl, DYN_TYPE_USIZE, sz, span), rl_int(rl, DYN_TYPE_USIZE, al, span)};
    uint32_t raw_loc = rl_new_local(rl, DYN_TYPE_RAWPTR);
    el_buf_push(pre, rl_stmt_local(rl, raw_loc, DYN_TYPE_RAWPTR,
                                   rl_call(rl, rl->fn_try_alloc, args, 3, DYN_TYPE_RAWPTR, span), span), rl->a);
    DynExprId ok_cond = rl_bin(rl, DYN_OP_NE, DYN_TYPE_BOOL,
                               rl_name(rl, raw_loc, DYN_TYPE_RAWPTR, span),
                               rl_nil(rl, DYN_TYPE_RAWPTR, span), false, span);
    ErrStmtBuf tb; el_buf_init(&tb);
    uint32_t ploc = rl_new_local(rl, ok_t);
    el_buf_push(&tb, rl_stmt_local(rl, ploc, ok_t, rl_cast(rl, rl_name(rl, raw_loc, DYN_TYPE_RAWPTR, span), ok_t, span), span), rl->a);
    el_buf_push(&tb, rl_stmt_assign_target(rl, rl_deref(rl, rl_name(rl, ploc, ok_t, span), val_t, span),
                                           rl_name(rl, vloc, val_t, span), span), rl->a);
    uint32_t istart = (uint32_t)rl->a->item_count;
    if (el_reserve_item(rl->a))
      rl->a->items[rl->a->item_count++] = (DynAstItem){.expression = rl_name(rl, ploc, ok_t, span)};
    DynExprId ok_val = rl_push_expr(rl, (DynAstExpr){
        .kind = DYN_EXPR_ENUM, .type = res_t, .span = span,
        .left = DYN_NO_EXPR, .right = DYN_NO_EXPR,
        .item_start = istart, .item_count = 1, .integer = vstart});
    el_buf_push(&tb, rl_stmt_assign_local(rl, rloc, ok_val, span), rl->a);
    el_buf_push(pre, rl_if_stmt(rl, ok_cond, &tb, NULL, span), rl->a);
    el_buf_free(&tb);
    return rl_name(rl, rloc, res_t, span);
  }

  if (e.kind == DYN_EXPR_ALLOC) {
    DynExprId reg = rl_active_reg(rl, span);
    if (e.boolean && e.right != DYN_NO_EXPR) {
      /* #alloc([]T, count) */
      DynType slice_t = (DynType)e.integer;
      DynAstSlice sl = rl->a->slices[slice_t - DYN_TYPE_SLICE_BASE];
      DynExprId cnt_val = rl_lower_expr(rl, pre, e.right);
      uint32_t cnt_loc = rl_new_local(rl, DYN_TYPE_USIZE);
      el_buf_push(pre, rl_stmt_local(rl, cnt_loc, DYN_TYPE_USIZE, cnt_val, span), rl->a);
      uint64_t esz = sema_type_layout(rl->sema, rl->a, sl.element, false);
      uint64_t eal = sema_type_layout(rl->sema, rl->a, sl.element, true);
      if (eal == 0) eal = 1;
      DynExprId bytes = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_BINARY, .op = DYN_OP_MUL, .type = DYN_TYPE_USIZE, .span = span,
          .left = rl_name(rl, cnt_loc, DYN_TYPE_USIZE, span),
          .right = rl_int(rl, DYN_TYPE_USIZE, esz, span)});
      DynExprId args[3] = {reg, bytes, rl_int(rl, DYN_TYPE_USIZE, eal, span)};
      DynExprId raw = rl_call(rl, rl->fn_alloc, args, 3, DYN_TYPE_RAWPTR, span);
      DynType eptr = sema_intern_pointer(rl->a, sl.element, false);
      DynExprId sliced = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_SLICE, .type = slice_t, .boolean = true, .span = span,
          .left = rl_cast(rl, raw, eptr, span), .right = DYN_NO_EXPR,
          .integer = rl_name(rl, cnt_loc, DYN_TYPE_USIZE, span)});
      uint32_t out_loc = rl_new_local(rl, slice_t);
      el_buf_push(pre, rl_stmt_local(rl, out_loc, slice_t, sliced, span), rl->a);
      if (dyn_type_is_struct(sl.element) && sema_struct_has_defaults(rl->a, sl.element, 0)) {
        uint32_t idx_loc = rl_new_local(rl, DYN_TYPE_USIZE);
        ErrStmtBuf body; el_buf_init(&body);
        DynExprId def = sema_fresh_struct(rl->a, sl.element, span);
        if (def != DYN_NO_EXPR) {
          unsigned dummy_err = 0;
          (void)sema_check_expr(rl->sema, rl->a, def, rl->s, &dummy_err, sl.element);
          def = rl_lower_expr(rl, &body, def);
          DynExprId dst = rl_index(rl, rl_name(rl, out_loc, slice_t, span),
                                   rl_name(rl, idx_loc, DYN_TYPE_USIZE, span), sl.element, span);
          el_buf_push(&body, rl_stmt_assign_target(rl, dst, def, span), rl->a);
        }
        uint32_t bstart = 0, bcount = 0;
        rl_commit_children(rl, &body, &bstart, &bcount);
        el_buf_free(&body);
        uint32_t lid = rl->a->loop_count++;
        el_buf_push(pre, rl_push_stmt(rl, (DynAstStmt){
            .kind = DYN_STMT_FOR, .for_range = true, .span = span,
            .target = rl_int(rl, DYN_TYPE_USIZE, 0, span),
            .expression = rl_name(rl, cnt_loc, DYN_TYPE_USIZE, span),
            .local_id = idx_loc, .loop_id = lid,
            .body_start = bstart, .body_count = bcount}), rl->a);
      }
      return rl_name(rl, out_loc, slice_t, span);
    }
    if (e.boolean) {
      /* #alloc(T) */
      DynType target_t = (DynType)e.integer;
      uint64_t sz = sema_type_layout(rl->sema, rl->a, target_t, false);
      uint64_t al = sema_type_layout(rl->sema, rl->a, target_t, true);
      if (al == 0) al = 1;
      DynExprId args[3] = {reg, rl_int(rl, DYN_TYPE_USIZE, sz, span), rl_int(rl, DYN_TYPE_USIZE, al, span)};
      DynExprId raw = rl_call(rl, rl->fn_alloc, args, 3, DYN_TYPE_RAWPTR, span);
      DynExprId ptr = rl_cast(rl, raw, e.type, span);
      if (dyn_type_is_struct(target_t) && sema_struct_has_defaults(rl->a, target_t, 0)) {
        uint32_t ploc = rl_new_local(rl, e.type);
        el_buf_push(pre, rl_stmt_local(rl, ploc, e.type, ptr, span), rl->a);
        DynExprId def = sema_fresh_struct(rl->a, target_t, span);
        if (def != DYN_NO_EXPR) {
          unsigned dummy_err = 0;
          (void)sema_check_expr(rl->sema, rl->a, def, rl->s, &dummy_err, target_t);
          def = rl_lower_expr(rl, pre, def);
          el_buf_push(pre, rl_stmt_assign_target(rl, rl_deref(rl, rl_name(rl, ploc, e.type, span), target_t, span),
                                                 def, span), rl->a);
        }
        return rl_name(rl, ploc, e.type, span);
      }
      return ptr;
    }
    /* #alloc(val) */
    DynExprId val = rl_lower_expr(rl, pre, e.left);
    DynType val_t = rl->a->expressions[val].type;
    uint32_t vloc = rl_new_local(rl, val_t);
    el_buf_push(pre, rl_stmt_local(rl, vloc, val_t, val, span), rl->a);
    uint64_t sz = sema_type_layout(rl->sema, rl->a, val_t, false);
    uint64_t al = sema_type_layout(rl->sema, rl->a, val_t, true);
    if (al == 0) al = 1;
    DynExprId args[3] = {reg, rl_int(rl, DYN_TYPE_USIZE, sz, span), rl_int(rl, DYN_TYPE_USIZE, al, span)};
    DynExprId raw = rl_call(rl, rl->fn_alloc, args, 3, DYN_TYPE_RAWPTR, span);
    uint32_t ploc = rl_new_local(rl, e.type);
    el_buf_push(pre, rl_stmt_local(rl, ploc, e.type, rl_cast(rl, raw, e.type, span), span), rl->a);
    el_buf_push(pre, rl_stmt_assign_target(rl, rl_deref(rl, rl_name(rl, ploc, e.type, span), val_t, span),
                                           rl_name(rl, vloc, val_t, span), span), rl->a);
    return rl_name(rl, ploc, e.type, span);
  }

  if (e.kind == DYN_EXPR_CLEAR) {
    DynExprId target = rl_lower_expr(rl, pre, e.left);
    DynType tt = rl->a->expressions[target].type;
    DynType pt = dyn_type_is_pointer(tt) ? rl->a->pointers[tt - DYN_TYPE_POINTER_BASE].pointee : DYN_TYPE_ERROR;
    if (sema_dyn_array_info(rl->a, pt)) {
      uint32_t ploc = rl_new_local(rl, tt);
      el_buf_push(pre, rl_stmt_local(rl, ploc, tt, target, span), rl->a);
      if (sema_type_has_region_drop(rl->a, pt, 0))
        rl_emit_destroy_place(rl, pre, rl_name(rl, ploc, tt, span), pt, span, 0);
      DynExprId len_f = rl_field(rl, rl_name(rl, ploc, tt, span), 1, DYN_TYPE_USIZE, span);
      el_buf_push(pre, rl_stmt_assign_target(rl, len_f, rl_int(rl, DYN_TYPE_USIZE, 0, span), span), rl->a);
      return rl_bool(rl, true, span);
    }
    if (sema_soa_info(rl->a, pt)) {
      uint32_t ploc = rl_new_local(rl, tt);
      el_buf_push(pre, rl_stmt_local(rl, ploc, tt, target, span), rl->a);
      DynExprId len_f = rl_field(rl, rl_name(rl, ploc, tt, span), 0, DYN_TYPE_USIZE, span);
      el_buf_push(pre, rl_stmt_assign_target(rl, len_f, rl_int(rl, DYN_TYPE_USIZE, 0, span), span), rl->a);
      return rl_bool(rl, true, span);
    }
    if (sema_map_info(rl->a, pt)) {
      return rl_map_clear(rl, pre, target, span);
    }
    DynExprId hdr = rl_cast(rl, rl_deref(rl, target, DYN_TYPE_REGION, span), DYN_TYPE_RAWPTR, span);
    return rl_call(rl, rl->fn_clear, &hdr, 1, DYN_TYPE_VOID, span);
  }

  if (e.kind == DYN_EXPR_PUSH) {
    DynExprId ptr_e = rl_lower_expr(rl, pre, e.left);
    DynExprId val_e = rl_lower_expr(rl, pre, e.right);
    DynType pt = rl->a->expressions[ptr_e].type;
    DynType arr_t = rl->a->pointers[pt - DYN_TYPE_POINTER_BASE].pointee;
    if (sema_soa_info(rl->a, arr_t)) {
      DynAstStruct soa = rl->a->structs[arr_t - DYN_TYPE_STRUCT_BASE];
      DynType elem_t = soa.elem_type;
      uint32_t ploc = rl_new_local(rl, pt);
      el_buf_push(pre, rl_stmt_local(rl, ploc, pt, ptr_e, span), rl->a);
      uint32_t vloc = rl_new_local(rl, elem_t);
      el_buf_push(pre, rl_stmt_local(rl, vloc, elem_t, val_e, span), rl->a);
      /* if p.len == p.cap { grow all columns } */
      {
        DynExprId cond = rl_push_expr(rl, (DynAstExpr){
            .kind = DYN_EXPR_BINARY, .op = DYN_OP_EQ, .type = DYN_TYPE_BOOL, .span = span,
            .left = rl_field(rl, rl_name(rl, ploc, pt, span), 0, DYN_TYPE_USIZE, span),
            .right = rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span)});
        ErrStmtBuf tb; el_buf_init(&tb);
        uint32_t nc_loc = rl_new_local(rl, DYN_TYPE_USIZE);
        el_buf_push(&tb, rl_stmt_local(rl, nc_loc, DYN_TYPE_USIZE, rl_int(rl, DYN_TYPE_USIZE, 8, span), span), rl->a);
        {
          DynExprId c2 = rl_push_expr(rl, (DynAstExpr){
              .kind = DYN_EXPR_BINARY, .op = DYN_OP_GT, .type = DYN_TYPE_BOOL, .span = span,
              .left = rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span),
              .right = rl_int(rl, DYN_TYPE_USIZE, 0, span)});
          DynExprId doubled = rl_push_expr(rl, (DynAstExpr){
              .kind = DYN_EXPR_BINARY, .op = DYN_OP_MUL, .type = DYN_TYPE_USIZE, .span = span,
              .left = rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span),
              .right = rl_int(rl, DYN_TYPE_USIZE, 2, span)});
          ErrStmtBuf b2; el_buf_init(&b2);
          el_buf_push(&b2, rl_stmt_assign_local(rl, nc_loc, doubled, span), rl->a);
          uint32_t s2 = 0, k2 = 0; rl_commit_children(rl, &b2, &s2, &k2); el_buf_free(&b2);
          el_buf_push(&tb, rl_push_stmt(rl, (DynAstStmt){
              .kind = DYN_STMT_IF, .span = span, .expression = c2,
              .target = DYN_NO_EXPR, .local_id = UINT32_MAX, .body_start = s2, .body_count = k2}), rl->a);
        }
        rl_soa_grow_cols(rl, &tb, ploc, pt, soa, nc_loc, span);
        uint32_t bs = 0, bc = 0; rl_commit_children(rl, &tb, &bs, &bc); el_buf_free(&tb);
        el_buf_push(pre, rl_push_stmt(rl, (DynAstStmt){
            .kind = DYN_STMT_IF, .span = span, .expression = cond,
            .target = DYN_NO_EXPR, .local_id = UINT32_MAX, .body_start = bs, .body_count = bc}), rl->a);
      }
      /* Scatter every field into its column at p.len */
      for (uint32_t fi = 3; fi < soa.field_count; ++fi) {
        uint32_t ef = fi - 3;
        DynType cptr_t = rl->a->fields[soa.field_start + fi].type;
        DynType ft = rl->a->pointers[cptr_t - DYN_TYPE_POINTER_BASE].pointee;
        DynType sl_t = sema_intern_slice(rl->a, ft, false);
        DynExprId sl = rl_push_expr(rl, (DynAstExpr){
            .kind = DYN_EXPR_SLICE, .type = sl_t, .boolean = true, .span = span,
            .left = rl_field(rl, rl_name(rl, ploc, pt, span), fi, cptr_t, span),
            .right = DYN_NO_EXPR,
            .integer = rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span)});
        DynExprId dst = rl_index(rl, sl, rl_field(rl, rl_name(rl, ploc, pt, span), 0, DYN_TYPE_USIZE, span), ft, span);
        DynExprId src = rl_field(rl, rl_name(rl, vloc, elem_t, span), ef, ft, span);
        el_buf_push(pre, rl_stmt_assign_target(rl, dst, src, span), rl->a);
      }
      DynExprId next_len = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_BINARY, .op = DYN_OP_ADD, .type = DYN_TYPE_USIZE, .span = span,
          .left = rl_field(rl, rl_name(rl, ploc, pt, span), 0, DYN_TYPE_USIZE, span),
          .right = rl_int(rl, DYN_TYPE_USIZE, 1, span)});
      el_buf_push(pre, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, ploc, pt, span), 0, DYN_TYPE_USIZE, span), next_len, span), rl->a);
      return rl_bool(rl, true, span);
    }
    DynAstStruct da = rl->a->structs[arr_t - DYN_TYPE_STRUCT_BASE];
    DynType elem_t = da.elem_type;
    DynType eptr_t = sema_intern_pointer(rl->a, elem_t, false);
    uint64_t esz = sema_type_layout(rl->sema, rl->a, elem_t, false);
    uint64_t eal = sema_type_layout(rl->sema, rl->a, elem_t, true);
    if (eal == 0) eal = 1;

    uint32_t ploc = rl_new_local(rl, pt);
    el_buf_push(pre, rl_stmt_local(rl, ploc, pt, ptr_e, span), rl->a);
    uint32_t vloc = rl_new_local(rl, elem_t);
    el_buf_push(pre, rl_stmt_local(rl, vloc, elem_t, val_e, span), rl->a);

    /* if p.reg == nil { p.reg = active_reg } */
    {
      DynExprId reg_f = rl_field(rl, rl_name(rl, ploc, pt, span), 3, DYN_TYPE_RAWPTR, span);
      DynExprId cond = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_BINARY, .op = DYN_OP_EQ, .type = DYN_TYPE_BOOL, .span = span,
          .left = reg_f, .right = rl_nil(rl, DYN_TYPE_RAWPTR, span)});
      ErrStmtBuf tb; el_buf_init(&tb);
      DynExprId reg_f2 = rl_field(rl, rl_name(rl, ploc, pt, span), 3, DYN_TYPE_RAWPTR, span);
      el_buf_push(&tb, rl_stmt_assign_target(rl, reg_f2, rl_active_reg(rl, span), span), rl->a);
      uint32_t bs = 0, bc = 0; rl_commit_children(rl, &tb, &bs, &bc); el_buf_free(&tb);
      el_buf_push(pre, rl_push_stmt(rl, (DynAstStmt){
          .kind = DYN_STMT_IF, .span = span, .expression = cond,
          .target = DYN_NO_EXPR, .local_id = UINT32_MAX, .body_start = bs, .body_count = bc}), rl->a);
    }

    /* if p.len == p.cap { grow } */
    {
      DynExprId cond = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_BINARY, .op = DYN_OP_EQ, .type = DYN_TYPE_BOOL, .span = span,
          .left = rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span),
          .right = rl_field(rl, rl_name(rl, ploc, pt, span), 2, DYN_TYPE_USIZE, span)});
      ErrStmtBuf tb; el_buf_init(&tb);
      uint32_t nc_loc = rl_new_local(rl, DYN_TYPE_USIZE);
      el_buf_push(&tb, rl_stmt_local(rl, nc_loc, DYN_TYPE_USIZE, rl_int(rl, DYN_TYPE_USIZE, 8, span), span), rl->a);
      /* if p.cap > 0 { nc = p.cap * 2 } */
      {
        DynExprId c2 = rl_push_expr(rl, (DynAstExpr){
            .kind = DYN_EXPR_BINARY, .op = DYN_OP_GT, .type = DYN_TYPE_BOOL, .span = span,
            .left = rl_field(rl, rl_name(rl, ploc, pt, span), 2, DYN_TYPE_USIZE, span),
            .right = rl_int(rl, DYN_TYPE_USIZE, 0, span)});
        DynExprId doubled = rl_push_expr(rl, (DynAstExpr){
            .kind = DYN_EXPR_BINARY, .op = DYN_OP_MUL, .type = DYN_TYPE_USIZE, .span = span,
            .left = rl_field(rl, rl_name(rl, ploc, pt, span), 2, DYN_TYPE_USIZE, span),
            .right = rl_int(rl, DYN_TYPE_USIZE, 2, span)});
        ErrStmtBuf b2; el_buf_init(&b2);
        el_buf_push(&b2, rl_stmt_assign_local(rl, nc_loc, doubled, span), rl->a);
        uint32_t s2 = 0, k2 = 0; rl_commit_children(rl, &b2, &s2, &k2); el_buf_free(&b2);
        el_buf_push(&tb, rl_push_stmt(rl, (DynAstStmt){
            .kind = DYN_STMT_IF, .span = span, .expression = c2,
            .target = DYN_NO_EXPR, .local_id = UINT32_MAX, .body_start = s2, .body_count = k2}), rl->a);
      }
      DynExprId old_bytes = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_BINARY, .op = DYN_OP_MUL, .type = DYN_TYPE_USIZE, .span = span,
          .left = rl_field(rl, rl_name(rl, ploc, pt, span), 2, DYN_TYPE_USIZE, span),
          .right = rl_int(rl, DYN_TYPE_USIZE, esz, span)});
      DynExprId new_bytes = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_BINARY, .op = DYN_OP_MUL, .type = DYN_TYPE_USIZE, .span = span,
          .left = rl_name(rl, nc_loc, DYN_TYPE_USIZE, span),
          .right = rl_int(rl, DYN_TYPE_USIZE, esz, span)});
      DynExprId rargs[6] = {
          rl_field(rl, rl_name(rl, ploc, pt, span), 3, DYN_TYPE_RAWPTR, span),
          rl_cast(rl, rl_field(rl, rl_name(rl, ploc, pt, span), 0, eptr_t, span), DYN_TYPE_RAWPTR, span),
          old_bytes, new_bytes, rl_int(rl, DYN_TYPE_USIZE, eal, span), rl_int(rl, DYN_TYPE_U64, 0, span)};
      DynExprId fresh = rl_cast(rl, rl_call(rl, rl->fn_realloc_buf, rargs, 6, DYN_TYPE_RAWPTR, span), eptr_t, span);
      el_buf_push(&tb, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, ploc, pt, span), 0, eptr_t, span), fresh, span), rl->a);
      el_buf_push(&tb, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, ploc, pt, span), 2, DYN_TYPE_USIZE, span),
                                             rl_name(rl, nc_loc, DYN_TYPE_USIZE, span), span), rl->a);
      uint32_t bs = 0, bc = 0; rl_commit_children(rl, &tb, &bs, &bc); el_buf_free(&tb);
      el_buf_push(pre, rl_push_stmt(rl, (DynAstStmt){
          .kind = DYN_STMT_IF, .span = span, .expression = cond,
          .target = DYN_NO_EXPR, .local_id = UINT32_MAX, .body_start = bs, .body_count = bc}), rl->a);
    }

    /* (#slice(p.data, p.cap))[p.len] = v; p.len += 1 */
    DynType sl_t = sema_intern_slice(rl->a, elem_t, false);
    DynExprId sl = rl_push_expr(rl, (DynAstExpr){
        .kind = DYN_EXPR_SLICE, .type = sl_t, .boolean = true, .span = span,
        .left = rl_field(rl, rl_name(rl, ploc, pt, span), 0, eptr_t, span),
        .right = DYN_NO_EXPR,
        .integer = rl_field(rl, rl_name(rl, ploc, pt, span), 2, DYN_TYPE_USIZE, span)});
    DynExprId dst = rl_index(rl, sl, rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span), elem_t, span);
    el_buf_push(pre, rl_stmt_assign_target(rl, dst, rl_name(rl, vloc, elem_t, span), span), rl->a);
    DynExprId next_len = rl_push_expr(rl, (DynAstExpr){
        .kind = DYN_EXPR_BINARY, .op = DYN_OP_ADD, .type = DYN_TYPE_USIZE, .span = span,
        .left = rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span),
        .right = rl_int(rl, DYN_TYPE_USIZE, 1, span)});
    el_buf_push(pre, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span), next_len, span), rl->a);
    return rl_bool(rl, true, span);
  }

  if (e.kind == DYN_EXPR_RESERVE) {
    DynExprId ptr_e = rl_lower_expr(rl, pre, e.left);
    DynExprId cnt_e = rl_lower_expr(rl, pre, e.right);
    DynType pt = rl->a->expressions[ptr_e].type;
    DynType arr_t = rl->a->pointers[pt - DYN_TYPE_POINTER_BASE].pointee;
    if (sema_map_info(rl->a, arr_t)) {
      DynAstStruct mp = rl->a->structs[arr_t - DYN_TYPE_STRUCT_BASE];
      uint32_t ploc = rl_new_local(rl, pt);
      el_buf_push(pre, rl_stmt_local(rl, ploc, pt, ptr_e, span), rl->a);
      uint32_t cloc = rl_new_local(rl, DYN_TYPE_USIZE);
      el_buf_push(pre, rl_stmt_local(rl, cloc, DYN_TYPE_USIZE, cnt_e, span), rl->a);
      DynExprId c = rl_bin(rl, DYN_OP_GT, DYN_TYPE_BOOL,
                           rl_name(rl, cloc, DYN_TYPE_USIZE, span),
                           rl_int(rl, DYN_TYPE_USIZE, 0, span), false, span);
      ErrStmtBuf tb; el_buf_init(&tb);
      rl_map_ensure_cap(rl, &tb, ploc, pt, &mp, rl_name(rl, cloc, DYN_TYPE_USIZE, span), span);
      el_buf_push(pre, rl_if_stmt(rl, c, &tb, NULL, span), rl->a);
      el_buf_free(&tb);
      return rl_bool(rl, true, span);
    }
    if (sema_soa_info(rl->a, arr_t)) {
      DynAstStruct soa = rl->a->structs[arr_t - DYN_TYPE_STRUCT_BASE];
      uint32_t ploc = rl_new_local(rl, pt);
      el_buf_push(pre, rl_stmt_local(rl, ploc, pt, ptr_e, span), rl->a);
      uint32_t cloc = rl_new_local(rl, DYN_TYPE_USIZE);
      el_buf_push(pre, rl_stmt_local(rl, cloc, DYN_TYPE_USIZE, cnt_e, span), rl->a);
      DynExprId cond = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_BINARY, .op = DYN_OP_GT, .type = DYN_TYPE_BOOL, .span = span,
          .left = rl_name(rl, cloc, DYN_TYPE_USIZE, span),
          .right = rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span)});
      ErrStmtBuf tb; el_buf_init(&tb);
      rl_soa_grow_cols(rl, &tb, ploc, pt, soa, cloc, span);
      uint32_t bs = 0, bc = 0; rl_commit_children(rl, &tb, &bs, &bc); el_buf_free(&tb);
      el_buf_push(pre, rl_push_stmt(rl, (DynAstStmt){
          .kind = DYN_STMT_IF, .span = span, .expression = cond,
          .target = DYN_NO_EXPR, .local_id = UINT32_MAX, .body_start = bs, .body_count = bc}), rl->a);
      return rl_bool(rl, true, span);
    }
    DynAstStruct da = rl->a->structs[arr_t - DYN_TYPE_STRUCT_BASE];
    DynType elem_t = da.elem_type;
    DynType eptr_t = sema_intern_pointer(rl->a, elem_t, false);
    uint64_t esz = sema_type_layout(rl->sema, rl->a, elem_t, false);
    uint64_t eal = sema_type_layout(rl->sema, rl->a, elem_t, true);
    if (eal == 0) eal = 1;

    uint32_t ploc = rl_new_local(rl, pt);
    el_buf_push(pre, rl_stmt_local(rl, ploc, pt, ptr_e, span), rl->a);
    uint32_t cloc = rl_new_local(rl, DYN_TYPE_USIZE);
    el_buf_push(pre, rl_stmt_local(rl, cloc, DYN_TYPE_USIZE, cnt_e, span), rl->a);

    DynExprId cond = rl_push_expr(rl, (DynAstExpr){
        .kind = DYN_EXPR_BINARY, .op = DYN_OP_GT, .type = DYN_TYPE_BOOL, .span = span,
        .left = rl_name(rl, cloc, DYN_TYPE_USIZE, span),
        .right = rl_field(rl, rl_name(rl, ploc, pt, span), 2, DYN_TYPE_USIZE, span)});
    ErrStmtBuf tb; el_buf_init(&tb);
    /* if p.reg == nil { p.reg = active_reg } */
    {
      DynExprId rcond = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_BINARY, .op = DYN_OP_EQ, .type = DYN_TYPE_BOOL, .span = span,
          .left = rl_field(rl, rl_name(rl, ploc, pt, span), 3, DYN_TYPE_RAWPTR, span),
          .right = rl_nil(rl, DYN_TYPE_RAWPTR, span)});
      ErrStmtBuf rb; el_buf_init(&rb);
      el_buf_push(&rb, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, ploc, pt, span), 3, DYN_TYPE_RAWPTR, span),
                                             rl_active_reg(rl, span), span), rl->a);
      uint32_t rs = 0, rc = 0; rl_commit_children(rl, &rb, &rs, &rc); el_buf_free(&rb);
      el_buf_push(&tb, rl_push_stmt(rl, (DynAstStmt){
          .kind = DYN_STMT_IF, .span = span, .expression = rcond,
          .target = DYN_NO_EXPR, .local_id = UINT32_MAX, .body_start = rs, .body_count = rc}), rl->a);
    }
    DynExprId old_bytes = rl_push_expr(rl, (DynAstExpr){
        .kind = DYN_EXPR_BINARY, .op = DYN_OP_MUL, .type = DYN_TYPE_USIZE, .span = span,
        .left = rl_field(rl, rl_name(rl, ploc, pt, span), 2, DYN_TYPE_USIZE, span),
        .right = rl_int(rl, DYN_TYPE_USIZE, esz, span)});
    DynExprId new_bytes = rl_push_expr(rl, (DynAstExpr){
        .kind = DYN_EXPR_BINARY, .op = DYN_OP_MUL, .type = DYN_TYPE_USIZE, .span = span,
        .left = rl_name(rl, cloc, DYN_TYPE_USIZE, span),
        .right = rl_int(rl, DYN_TYPE_USIZE, esz, span)});
    DynExprId rargs[6] = {
        rl_field(rl, rl_name(rl, ploc, pt, span), 3, DYN_TYPE_RAWPTR, span),
        rl_cast(rl, rl_field(rl, rl_name(rl, ploc, pt, span), 0, eptr_t, span), DYN_TYPE_RAWPTR, span),
        old_bytes, new_bytes, rl_int(rl, DYN_TYPE_USIZE, eal, span), rl_int(rl, DYN_TYPE_U64, 0, span)};
    DynExprId fresh = rl_cast(rl, rl_call(rl, rl->fn_realloc_buf, rargs, 6, DYN_TYPE_RAWPTR, span), eptr_t, span);
    el_buf_push(&tb, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, ploc, pt, span), 0, eptr_t, span), fresh, span), rl->a);
    el_buf_push(&tb, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, ploc, pt, span), 2, DYN_TYPE_USIZE, span),
                                           rl_name(rl, cloc, DYN_TYPE_USIZE, span), span), rl->a);
    uint32_t bs = 0, bc = 0; rl_commit_children(rl, &tb, &bs, &bc); el_buf_free(&tb);
    el_buf_push(pre, rl_push_stmt(rl, (DynAstStmt){
        .kind = DYN_STMT_IF, .span = span, .expression = cond,
        .target = DYN_NO_EXPR, .local_id = UINT32_MAX, .body_start = bs, .body_count = bc}), rl->a);
    return rl_bool(rl, true, span);
  }

  if (e.kind == DYN_EXPR_POP) {
    DynExprId ptr_e = rl_lower_expr(rl, pre, e.left);
    DynType pt = rl->a->expressions[ptr_e].type;
    DynType arr_t = rl->a->pointers[pt - DYN_TYPE_POINTER_BASE].pointee;
    if (sema_soa_info(rl->a, arr_t)) {
      DynAstStruct soa = rl->a->structs[arr_t - DYN_TYPE_STRUCT_BASE];
      DynType res_t = e.type;
      uint32_t vstart = rl->a->enums[res_t - DYN_TYPE_ENUM_BASE].variant_start;
      uint32_t ploc = rl_new_local(rl, pt);
      el_buf_push(pre, rl_stmt_local(rl, ploc, pt, ptr_e, span), rl->a);
      uint32_t rloc = rl_new_local(rl, res_t);
      DynExprId err_val = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_ENUM, .type = res_t, .span = span,
          .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .integer = vstart + 1});
      el_buf_push(pre, rl_stmt_local(rl, rloc, res_t, err_val, span), rl->a);
      DynExprId cond = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_BINARY, .op = DYN_OP_GT, .type = DYN_TYPE_BOOL, .span = span,
          .left = rl_field(rl, rl_name(rl, ploc, pt, span), 0, DYN_TYPE_USIZE, span),
          .right = rl_int(rl, DYN_TYPE_USIZE, 0, span)});
      ErrStmtBuf tb; el_buf_init(&tb);
      uint32_t lloc = rl_new_local(rl, DYN_TYPE_USIZE);
      DynExprId dec = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_BINARY, .op = DYN_OP_SUB, .type = DYN_TYPE_USIZE, .span = span,
          .left = rl_field(rl, rl_name(rl, ploc, pt, span), 0, DYN_TYPE_USIZE, span),
          .right = rl_int(rl, DYN_TYPE_USIZE, 1, span)});
      el_buf_push(&tb, rl_stmt_local(rl, lloc, DYN_TYPE_USIZE, dec, span), rl->a);
      el_buf_push(&tb, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, ploc, pt, span), 0, DYN_TYPE_USIZE, span),
                                             rl_name(rl, lloc, DYN_TYPE_USIZE, span), span), rl->a);
      DynExprId gathered = rl_soa_gather(rl, &tb, ploc, pt, soa, lloc, span);
      for (uint32_t fi = 3; fi < soa.field_count; ++fi) {
        DynType cptr_t = rl->a->fields[soa.field_start + fi].type;
        DynType ft = rl->a->pointers[cptr_t - DYN_TYPE_POINTER_BASE].pointee;
        DynType sl_t = sema_intern_slice(rl->a, ft, false);
        DynExprId sl = rl_push_expr(rl, (DynAstExpr){
            .kind = DYN_EXPR_SLICE, .type = sl_t, .boolean = true, .span = span,
            .left = rl_field(rl, rl_name(rl, ploc, pt, span), fi, cptr_t, span),
            .right = DYN_NO_EXPR,
            .integer = rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span)});
        uint32_t zloc = rl_new_local(rl, ft);
        el_buf_push(&tb, rl_stmt_local(rl, zloc, ft, DYN_NO_EXPR, span), rl->a);
        el_buf_push(&tb, rl_stmt_assign_target(rl, rl_index(rl, sl, rl_name(rl, lloc, DYN_TYPE_USIZE, span), ft, span),
                                               rl_name(rl, zloc, ft, span), span), rl->a);
      }
      uint32_t is_start = (uint32_t)rl->a->item_count;
      if (el_reserve_item(rl->a)) {
        rl->a->items[rl->a->item_count++] = (DynAstItem){.expression = gathered};
        DynExprId ok_val = rl_push_expr(rl, (DynAstExpr){
            .kind = DYN_EXPR_ENUM, .type = res_t, .span = span,
            .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .integer = vstart,
            .item_start = is_start, .item_count = 1});
        el_buf_push(&tb, rl_stmt_assign_local(rl, rloc, ok_val, span), rl->a);
      }
      uint32_t bs = 0, bc = 0; rl_commit_children(rl, &tb, &bs, &bc); el_buf_free(&tb);
      el_buf_push(pre, rl_push_stmt(rl, (DynAstStmt){
          .kind = DYN_STMT_IF, .span = span, .expression = cond,
          .target = DYN_NO_EXPR, .local_id = UINT32_MAX, .body_start = bs, .body_count = bc}), rl->a);
      return rl_name(rl, rloc, res_t, span);
    }
    DynAstStruct da = rl->a->structs[arr_t - DYN_TYPE_STRUCT_BASE];
    DynType elem_t = da.elem_type;
    DynType eptr_t = sema_intern_pointer(rl->a, elem_t, false);
    DynType sl_t = sema_intern_slice(rl->a, elem_t, false);
    DynType res_t = e.type; /* synthetic fallible enum T! (variant 0 = Ok(T), variant 1 = Err) */
    uint32_t vstart = rl->a->enums[res_t - DYN_TYPE_ENUM_BASE].variant_start;

    uint32_t ploc = rl_new_local(rl, pt);
    el_buf_push(pre, rl_stmt_local(rl, ploc, pt, ptr_e, span), rl->a);
    uint32_t rloc = rl_new_local(rl, res_t);
    DynExprId err_val = rl_push_expr(rl, (DynAstExpr){
        .kind = DYN_EXPR_ENUM, .type = res_t, .span = span,
        .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .integer = vstart + 1});
    el_buf_push(pre, rl_stmt_local(rl, rloc, res_t, err_val, span), rl->a);

    DynExprId cond = rl_push_expr(rl, (DynAstExpr){
        .kind = DYN_EXPR_BINARY, .op = DYN_OP_GT, .type = DYN_TYPE_BOOL, .span = span,
        .left = rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span),
        .right = rl_int(rl, DYN_TYPE_USIZE, 0, span)});
    ErrStmtBuf tb; el_buf_init(&tb);
    DynExprId dec = rl_push_expr(rl, (DynAstExpr){
        .kind = DYN_EXPR_BINARY, .op = DYN_OP_SUB, .type = DYN_TYPE_USIZE, .span = span,
        .left = rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span),
        .right = rl_int(rl, DYN_TYPE_USIZE, 1, span)});
    el_buf_push(&tb, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span), dec, span), rl->a);
    DynExprId sl = rl_push_expr(rl, (DynAstExpr){
        .kind = DYN_EXPR_SLICE, .type = sl_t, .boolean = true, .span = span,
        .left = rl_field(rl, rl_name(rl, ploc, pt, span), 0, eptr_t, span),
        .right = DYN_NO_EXPR,
        .integer = rl_field(rl, rl_name(rl, ploc, pt, span), 2, DYN_TYPE_USIZE, span)});
    uint32_t sloc = rl_new_local(rl, sl_t);
    el_buf_push(&tb, rl_stmt_local(rl, sloc, sl_t, sl, span), rl->a);
    DynExprId popped = rl_index(rl, rl_name(rl, sloc, sl_t, span),
                                rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span), elem_t, span);
    uint32_t vloc = rl_new_local(rl, elem_t);
    el_buf_push(&tb, rl_stmt_local(rl, vloc, elem_t, popped, span), rl->a);
    uint32_t zloc = rl_new_local(rl, elem_t);
    el_buf_push(&tb, rl_stmt_local(rl, zloc, elem_t, DYN_NO_EXPR, span), rl->a);
    DynExprId slot = rl_index(rl, rl_name(rl, sloc, sl_t, span),
                              rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span), elem_t, span);
    el_buf_push(&tb, rl_stmt_assign_target(rl, slot, rl_name(rl, zloc, elem_t, span), span), rl->a);
    uint32_t istart = (uint32_t)rl->a->item_count;
    if (el_reserve_item(rl->a))
      rl->a->items[rl->a->item_count++] = (DynAstItem){.expression = rl_name(rl, vloc, elem_t, span)};
    DynExprId ok_val = rl_push_expr(rl, (DynAstExpr){
        .kind = DYN_EXPR_ENUM, .type = res_t, .span = span,
        .left = DYN_NO_EXPR, .right = DYN_NO_EXPR,
        .item_start = istart, .item_count = 1, .integer = vstart});
    el_buf_push(&tb, rl_stmt_assign_local(rl, rloc, ok_val, span), rl->a);
    uint32_t bs = 0, bc = 0; rl_commit_children(rl, &tb, &bs, &bc); el_buf_free(&tb);
    el_buf_push(pre, rl_push_stmt(rl, (DynAstStmt){
        .kind = DYN_STMT_IF, .span = span, .expression = cond,
        .target = DYN_NO_EXPR, .local_id = UINT32_MAX, .body_start = bs, .body_count = bc}), rl->a);
    return rl_name(rl, rloc, res_t, span);
  }

  if (e.kind == DYN_EXPR_DELETE) {
    DynExprId ptr_e = rl_lower_expr(rl, pre, e.left);
    DynExprId idx_e = rl_lower_expr(rl, pre, e.right);
    DynType pt = rl->a->expressions[ptr_e].type;
    DynType arr_t = rl->a->pointers[pt - DYN_TYPE_POINTER_BASE].pointee;
    if (sema_map_info(rl->a, arr_t)) {
      return rl_map_delete(rl, pre, ptr_e, idx_e, span);
    }
    DynAstStruct da = rl->a->structs[arr_t - DYN_TYPE_STRUCT_BASE];
    DynType elem_t = da.elem_type;
    DynType eptr_t = sema_intern_pointer(rl->a, elem_t, false);
    DynType sl_t = sema_intern_slice(rl->a, elem_t, false);
    uint64_t esz = sema_type_layout(rl->sema, rl->a, elem_t, false);

    uint32_t ploc = rl_new_local(rl, pt);
    el_buf_push(pre, rl_stmt_local(rl, ploc, pt, ptr_e, span), rl->a);
    uint32_t iloc = rl_new_local(rl, DYN_TYPE_USIZE);
    el_buf_push(pre, rl_stmt_local(rl, iloc, DYN_TYPE_USIZE, idx_e, span), rl->a);

    /* if idx >= p.len { #panic("index out of bounds") } */
    {
      DynExprId oob = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_BINARY, .op = DYN_OP_GE, .type = DYN_TYPE_BOOL, .span = span,
          .left = rl_name(rl, iloc, DYN_TYPE_USIZE, span),
          .right = rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span)});
      DynExprId pmsg = rl_make_string_lit(rl, "#delete: index out of bounds", 28, span);
      uint32_t pstmt = rl_push_stmt(rl, (DynAstStmt){
          .kind = DYN_STMT_PANIC, .span = span, .expression = pmsg,
          .target = DYN_NO_EXPR, .local_id = UINT32_MAX});
      ErrStmtBuf pb; el_buf_init(&pb); el_buf_push(&pb, pstmt, rl->a);
      uint32_t bs = 0, bc = 0; rl_commit_children(rl, &pb, &bs, &bc); el_buf_free(&pb);
      el_buf_push(pre, rl_push_stmt(rl, (DynAstStmt){
          .kind = DYN_STMT_IF, .span = span, .expression = oob,
          .target = DYN_NO_EXPR, .local_id = UINT32_MAX, .body_start = bs, .body_count = bc}), rl->a);
    }

    DynExprId sl = rl_push_expr(rl, (DynAstExpr){
        .kind = DYN_EXPR_SLICE, .type = sl_t, .boolean = true, .span = span,
        .left = rl_field(rl, rl_name(rl, ploc, pt, span), 0, eptr_t, span),
        .right = DYN_NO_EXPR,
        .integer = rl_field(rl, rl_name(rl, ploc, pt, span), 2, DYN_TYPE_USIZE, span)});
    uint32_t sloc = rl_new_local(rl, sl_t);
    el_buf_push(pre, rl_stmt_local(rl, sloc, sl_t, sl, span), rl->a);

    if (sema_type_has_region_drop(rl->a, elem_t, 0)) {
      DynExprId doomed = rl_index(rl, rl_name(rl, sloc, sl_t, span),
                                  rl_name(rl, iloc, DYN_TYPE_USIZE, span), elem_t, span);
      rl_emit_destroy_place(rl, pre, rl_addr(rl, doomed, span), elem_t, span, 0);
    }

    /* if idx + 1 < p.len { memmove(&sl[idx], &sl[idx+1], (p.len - idx - 1) * esz) } */
    {
      DynExprId ip1 = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_BINARY, .op = DYN_OP_ADD, .type = DYN_TYPE_USIZE, .span = span,
          .left = rl_name(rl, iloc, DYN_TYPE_USIZE, span),
          .right = rl_int(rl, DYN_TYPE_USIZE, 1, span)});
      DynExprId scond = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_BINARY, .op = DYN_OP_LT, .type = DYN_TYPE_BOOL, .span = span,
          .left = ip1,
          .right = rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span)});
      ErrStmtBuf sb; el_buf_init(&sb);
      DynExprId dst_e = rl_cast(rl, rl_addr(rl, rl_index(rl, rl_name(rl, sloc, sl_t, span),
                                                         rl_name(rl, iloc, DYN_TYPE_USIZE, span), elem_t, span), span),
                                DYN_TYPE_RAWPTR, span);
      DynExprId ip1_b = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_BINARY, .op = DYN_OP_ADD, .type = DYN_TYPE_USIZE, .span = span,
          .left = rl_name(rl, iloc, DYN_TYPE_USIZE, span),
          .right = rl_int(rl, DYN_TYPE_USIZE, 1, span)});
      DynExprId src_e = rl_cast(rl, rl_addr(rl, rl_index(rl, rl_name(rl, sloc, sl_t, span), ip1_b, elem_t, span), span),
                                DYN_TYPE_RAWPTR, span);
      DynExprId rem = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_BINARY, .op = DYN_OP_SUB, .type = DYN_TYPE_USIZE, .span = span,
          .left = rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span),
          .right = rl_push_expr(rl, (DynAstExpr){
              .kind = DYN_EXPR_BINARY, .op = DYN_OP_ADD, .type = DYN_TYPE_USIZE, .span = span,
              .left = rl_name(rl, iloc, DYN_TYPE_USIZE, span),
              .right = rl_int(rl, DYN_TYPE_USIZE, 1, span)})});
      DynExprId mbytes = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_BINARY, .op = DYN_OP_MUL, .type = DYN_TYPE_USIZE, .span = span,
          .left = rem, .right = rl_int(rl, DYN_TYPE_USIZE, esz, span)});
      DynExprId margs[3] = {dst_e, src_e, mbytes};
      el_buf_push(&sb, rl_stmt_expr(rl, rl_call(rl, rl->fn_memmove, margs, 3, DYN_TYPE_VOID, span), span), rl->a);
      uint32_t bs = 0, bc = 0; rl_commit_children(rl, &sb, &bs, &bc); el_buf_free(&sb);
      el_buf_push(pre, rl_push_stmt(rl, (DynAstStmt){
          .kind = DYN_STMT_IF, .span = span, .expression = scond,
          .target = DYN_NO_EXPR, .local_id = UINT32_MAX, .body_start = bs, .body_count = bc}), rl->a);
    }

    DynExprId dec = rl_push_expr(rl, (DynAstExpr){
        .kind = DYN_EXPR_BINARY, .op = DYN_OP_SUB, .type = DYN_TYPE_USIZE, .span = span,
        .left = rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span),
        .right = rl_int(rl, DYN_TYPE_USIZE, 1, span)});
    el_buf_push(pre, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span), dec, span), rl->a);
    uint32_t zloc = rl_new_local(rl, elem_t);
    el_buf_push(pre, rl_stmt_local(rl, zloc, elem_t, DYN_NO_EXPR, span), rl->a);
    DynExprId tail_slot = rl_index(rl, rl_name(rl, sloc, sl_t, span),
                                   rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span), elem_t, span);
    el_buf_push(pre, rl_stmt_assign_target(rl, tail_slot, rl_name(rl, zloc, elem_t, span), span), rl->a);
    return rl_bool(rl, true, span);
  }

  if (e.kind == DYN_EXPR_SWAP_DELETE) {
    DynExprId ptr_e = rl_lower_expr(rl, pre, e.left);
    DynExprId idx_e = rl_lower_expr(rl, pre, e.right);
    DynType pt = rl->a->expressions[ptr_e].type;
    DynType arr_t = rl->a->pointers[pt - DYN_TYPE_POINTER_BASE].pointee;
    if (sema_soa_info(rl->a, arr_t)) {
      DynAstStruct soa = rl->a->structs[arr_t - DYN_TYPE_STRUCT_BASE];
      uint32_t ploc = rl_new_local(rl, pt);
      el_buf_push(pre, rl_stmt_local(rl, ploc, pt, ptr_e, span), rl->a);
      uint32_t iloc = rl_new_local(rl, DYN_TYPE_USIZE);
      el_buf_push(pre, rl_stmt_local(rl, iloc, DYN_TYPE_USIZE, idx_e, span), rl->a);
      rl_soa_bounds_check(rl, pre, ploc, pt, iloc, "#swap_delete: index out of bounds", span);
      uint32_t lloc = rl_new_local(rl, DYN_TYPE_USIZE);
      DynExprId dec = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_BINARY, .op = DYN_OP_SUB, .type = DYN_TYPE_USIZE, .span = span,
          .left = rl_field(rl, rl_name(rl, ploc, pt, span), 0, DYN_TYPE_USIZE, span),
          .right = rl_int(rl, DYN_TYPE_USIZE, 1, span)});
      el_buf_push(pre, rl_stmt_local(rl, lloc, DYN_TYPE_USIZE, dec, span), rl->a);
      for (uint32_t fi = 3; fi < soa.field_count; ++fi) {
        DynType cptr_t = rl->a->fields[soa.field_start + fi].type;
        DynType ft = rl->a->pointers[cptr_t - DYN_TYPE_POINTER_BASE].pointee;
        DynType sl_t = sema_intern_slice(rl->a, ft, false);
        uint64_t fsz = sema_type_layout(rl->sema, rl->a, ft, false);
        DynExprId sl = rl_push_expr(rl, (DynAstExpr){
            .kind = DYN_EXPR_SLICE, .type = sl_t, .boolean = true, .span = span,
            .left = rl_field(rl, rl_name(rl, ploc, pt, span), fi, cptr_t, span),
            .right = DYN_NO_EXPR,
            .integer = rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span)});
        uint32_t sloc = rl_new_local(rl, sl_t);
        el_buf_push(pre, rl_stmt_local(rl, sloc, sl_t, sl, span), rl->a);
        {
          DynExprId scond = rl_push_expr(rl, (DynAstExpr){
              .kind = DYN_EXPR_BINARY, .op = DYN_OP_LT, .type = DYN_TYPE_BOOL, .span = span,
              .left = rl_name(rl, iloc, DYN_TYPE_USIZE, span),
              .right = rl_name(rl, lloc, DYN_TYPE_USIZE, span)});
          ErrStmtBuf sb; el_buf_init(&sb);
          DynExprId dst_e = rl_cast(rl, rl_addr(rl, rl_index(rl, rl_name(rl, sloc, sl_t, span),
                                                             rl_name(rl, iloc, DYN_TYPE_USIZE, span), ft, span), span),
                                    DYN_TYPE_RAWPTR, span);
          DynExprId src_e = rl_cast(rl, rl_addr(rl, rl_index(rl, rl_name(rl, sloc, sl_t, span),
                                                             rl_name(rl, lloc, DYN_TYPE_USIZE, span), ft, span), span),
                                    DYN_TYPE_RAWPTR, span);
          DynExprId margs[3] = {dst_e, src_e, rl_int(rl, DYN_TYPE_USIZE, fsz, span)};
          el_buf_push(&sb, rl_stmt_expr(rl, rl_call(rl, rl->fn_memmove, margs, 3, DYN_TYPE_VOID, span), span), rl->a);
          uint32_t bs = 0, bc = 0; rl_commit_children(rl, &sb, &bs, &bc); el_buf_free(&sb);
          el_buf_push(pre, rl_push_stmt(rl, (DynAstStmt){
              .kind = DYN_STMT_IF, .span = span, .expression = scond,
              .target = DYN_NO_EXPR, .local_id = UINT32_MAX, .body_start = bs, .body_count = bc}), rl->a);
        }
        uint32_t zloc = rl_new_local(rl, ft);
        el_buf_push(pre, rl_stmt_local(rl, zloc, ft, DYN_NO_EXPR, span), rl->a);
        el_buf_push(pre, rl_stmt_assign_target(rl, rl_index(rl, rl_name(rl, sloc, sl_t, span),
                                                            rl_name(rl, lloc, DYN_TYPE_USIZE, span), ft, span),
                                               rl_name(rl, zloc, ft, span), span), rl->a);
      }
      el_buf_push(pre, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, ploc, pt, span), 0, DYN_TYPE_USIZE, span),
                                             rl_name(rl, lloc, DYN_TYPE_USIZE, span), span), rl->a);
      return rl_bool(rl, true, span);
    }
    DynAstStruct da = rl->a->structs[arr_t - DYN_TYPE_STRUCT_BASE];
    DynType elem_t = da.elem_type;
    DynType eptr_t = sema_intern_pointer(rl->a, elem_t, false);
    DynType sl_t = sema_intern_slice(rl->a, elem_t, false);
    uint64_t esz = sema_type_layout(rl->sema, rl->a, elem_t, false);

    uint32_t ploc = rl_new_local(rl, pt);
    el_buf_push(pre, rl_stmt_local(rl, ploc, pt, ptr_e, span), rl->a);
    uint32_t iloc = rl_new_local(rl, DYN_TYPE_USIZE);
    el_buf_push(pre, rl_stmt_local(rl, iloc, DYN_TYPE_USIZE, idx_e, span), rl->a);

    /* if idx >= p.len { #panic("#swap_delete: index out of bounds") } */
    {
      DynExprId oob = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_BINARY, .op = DYN_OP_GE, .type = DYN_TYPE_BOOL, .span = span,
          .left = rl_name(rl, iloc, DYN_TYPE_USIZE, span),
          .right = rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span)});
      DynExprId pmsg = rl_make_string_lit(rl, "#swap_delete: index out of bounds", 33, span);
      uint32_t pstmt = rl_push_stmt(rl, (DynAstStmt){
          .kind = DYN_STMT_PANIC, .span = span, .expression = pmsg,
          .target = DYN_NO_EXPR, .local_id = UINT32_MAX});
      ErrStmtBuf pb; el_buf_init(&pb); el_buf_push(&pb, pstmt, rl->a);
      uint32_t bs = 0, bc = 0; rl_commit_children(rl, &pb, &bs, &bc); el_buf_free(&pb);
      el_buf_push(pre, rl_push_stmt(rl, (DynAstStmt){
          .kind = DYN_STMT_IF, .span = span, .expression = oob,
          .target = DYN_NO_EXPR, .local_id = UINT32_MAX, .body_start = bs, .body_count = bc}), rl->a);
    }

    DynExprId sl = rl_push_expr(rl, (DynAstExpr){
        .kind = DYN_EXPR_SLICE, .type = sl_t, .boolean = true, .span = span,
        .left = rl_field(rl, rl_name(rl, ploc, pt, span), 0, eptr_t, span),
        .right = DYN_NO_EXPR,
        .integer = rl_field(rl, rl_name(rl, ploc, pt, span), 2, DYN_TYPE_USIZE, span)});
    uint32_t sloc = rl_new_local(rl, sl_t);
    el_buf_push(pre, rl_stmt_local(rl, sloc, sl_t, sl, span), rl->a);

    if (sema_type_has_region_drop(rl->a, elem_t, 0)) {
      DynExprId doomed = rl_index(rl, rl_name(rl, sloc, sl_t, span),
                                  rl_name(rl, iloc, DYN_TYPE_USIZE, span), elem_t, span);
      rl_emit_destroy_place(rl, pre, rl_addr(rl, doomed, span), elem_t, span, 0);
    }

    /* last := p.len - 1; if idx < last { memmove(&sl[idx], &sl[last], esz) } */
    uint32_t lloc = rl_new_local(rl, DYN_TYPE_USIZE);
    DynExprId dec = rl_push_expr(rl, (DynAstExpr){
        .kind = DYN_EXPR_BINARY, .op = DYN_OP_SUB, .type = DYN_TYPE_USIZE, .span = span,
        .left = rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span),
        .right = rl_int(rl, DYN_TYPE_USIZE, 1, span)});
    el_buf_push(pre, rl_stmt_local(rl, lloc, DYN_TYPE_USIZE, dec, span), rl->a);
    {
      DynExprId scond = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_BINARY, .op = DYN_OP_LT, .type = DYN_TYPE_BOOL, .span = span,
          .left = rl_name(rl, iloc, DYN_TYPE_USIZE, span),
          .right = rl_name(rl, lloc, DYN_TYPE_USIZE, span)});
      ErrStmtBuf sb; el_buf_init(&sb);
      DynExprId dst_e = rl_cast(rl, rl_addr(rl, rl_index(rl, rl_name(rl, sloc, sl_t, span),
                                                         rl_name(rl, iloc, DYN_TYPE_USIZE, span), elem_t, span), span),
                                DYN_TYPE_RAWPTR, span);
      DynExprId src_e = rl_cast(rl, rl_addr(rl, rl_index(rl, rl_name(rl, sloc, sl_t, span),
                                                         rl_name(rl, lloc, DYN_TYPE_USIZE, span), elem_t, span), span),
                                DYN_TYPE_RAWPTR, span);
      DynExprId margs[3] = {dst_e, src_e, rl_int(rl, DYN_TYPE_USIZE, esz, span)};
      el_buf_push(&sb, rl_stmt_expr(rl, rl_call(rl, rl->fn_memmove, margs, 3, DYN_TYPE_VOID, span), span), rl->a);
      uint32_t bs = 0, bc = 0; rl_commit_children(rl, &sb, &bs, &bc); el_buf_free(&sb);
      el_buf_push(pre, rl_push_stmt(rl, (DynAstStmt){
          .kind = DYN_STMT_IF, .span = span, .expression = scond,
          .target = DYN_NO_EXPR, .local_id = UINT32_MAX, .body_start = bs, .body_count = bc}), rl->a);
    }

    el_buf_push(pre, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span),
                                           rl_name(rl, lloc, DYN_TYPE_USIZE, span), span), rl->a);
    uint32_t zloc = rl_new_local(rl, elem_t);
    el_buf_push(pre, rl_stmt_local(rl, zloc, elem_t, DYN_NO_EXPR, span), rl->a);
    DynExprId tail_slot = rl_index(rl, rl_name(rl, sloc, sl_t, span),
                                   rl_name(rl, lloc, DYN_TYPE_USIZE, span), elem_t, span);
    el_buf_push(pre, rl_stmt_assign_target(rl, tail_slot, rl_name(rl, zloc, elem_t, span), span), rl->a);
    return rl_bool(rl, true, span);
  }

  if (e.kind == DYN_EXPR_UPSERT) {
    DynExprId ptr_e = rl_lower_expr(rl, pre, e.left);
    DynExprId key_e = rl_lower_expr(rl, pre, e.right);
    DynExprId init_e = rl_lower_expr(rl, pre, rl->a->items[e.item_start].expression);
    return rl_map_insert_or_upsert(rl, pre, ptr_e, key_e, init_e, true, span);
  }

  if (e.kind == DYN_EXPR_CLONE) {
    DynExprId src = rl_lower_expr(rl, pre, e.left);
    if (sema_dyn_array_info(rl->a, e.type)) {
      DynType arr_t = e.type;
      DynAstStruct da = rl->a->structs[arr_t - DYN_TYPE_STRUCT_BASE];
      DynType elem_t = da.elem_type;
      DynType eptr_t = sema_intern_pointer(rl->a, elem_t, false);
      DynType sl_t = sema_intern_slice(rl->a, elem_t, false);
      DynType src_pt = rl->a->expressions[src].type;
      uint64_t esz = sema_type_layout(rl->sema, rl->a, elem_t, false);
      uint64_t eal = sema_type_layout(rl->sema, rl->a, elem_t, true);
      if (eal == 0) eal = 1;

      uint32_t sloc_p = rl_new_local(rl, src_pt);
      el_buf_push(pre, rl_stmt_local(rl, sloc_p, src_pt, src, span), rl->a);
      uint32_t out_loc = rl_new_local(rl, arr_t);
      el_buf_push(pre, rl_stmt_local(rl, out_loc, arr_t, DYN_NO_EXPR, span), rl->a);
      DynExprId n_e = rl_field(rl, rl_name(rl, sloc_p, src_pt, span), 1, DYN_TYPE_USIZE, span);
      DynExprId cond = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_BINARY, .op = DYN_OP_GT, .type = DYN_TYPE_BOOL, .span = span,
          .left = n_e, .right = rl_int(rl, DYN_TYPE_USIZE, 0, span)});
      ErrStmtBuf tb; el_buf_init(&tb);
      uint32_t nloc = rl_new_local(rl, DYN_TYPE_USIZE);
      el_buf_push(&tb, rl_stmt_local(rl, nloc, DYN_TYPE_USIZE,
                                     rl_field(rl, rl_name(rl, sloc_p, src_pt, span), 1, DYN_TYPE_USIZE, span), span), rl->a);
      DynExprId bytes = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_BINARY, .op = DYN_OP_MUL, .type = DYN_TYPE_USIZE, .span = span,
          .left = rl_name(rl, nloc, DYN_TYPE_USIZE, span), .right = rl_int(rl, DYN_TYPE_USIZE, esz, span)});
      DynExprId aargs[3] = {rl_active_reg(rl, span), bytes, rl_int(rl, DYN_TYPE_USIZE, eal, span)};
      DynExprId fresh = rl_cast(rl, rl_call(rl, rl->fn_alloc_buf, aargs, 3, DYN_TYPE_RAWPTR, span), eptr_t, span);
      el_buf_push(&tb, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, out_loc, arr_t, span), 0, eptr_t, span), fresh, span), rl->a);
      el_buf_push(&tb, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, out_loc, arr_t, span), 1, DYN_TYPE_USIZE, span),
                                             rl_name(rl, nloc, DYN_TYPE_USIZE, span), span), rl->a);
      el_buf_push(&tb, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, out_loc, arr_t, span), 2, DYN_TYPE_USIZE, span),
                                             rl_name(rl, nloc, DYN_TYPE_USIZE, span), span), rl->a);
      el_buf_push(&tb, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, out_loc, arr_t, span), 3, DYN_TYPE_RAWPTR, span),
                                             rl_active_reg(rl, span), span), rl->a);
      DynExprId src_sl = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_SLICE, .type = sl_t, .boolean = true, .span = span,
          .left = rl_field(rl, rl_name(rl, sloc_p, src_pt, span), 0, eptr_t, span),
          .right = DYN_NO_EXPR, .integer = rl_name(rl, nloc, DYN_TYPE_USIZE, span)});
      DynExprId dst_sl = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_SLICE, .type = sl_t, .boolean = true, .span = span,
          .left = rl_field(rl, rl_name(rl, out_loc, arr_t, span), 0, eptr_t, span),
          .right = DYN_NO_EXPR, .integer = rl_name(rl, nloc, DYN_TYPE_USIZE, span)});
      uint32_t s_sl = rl_new_local(rl, sl_t), d_sl = rl_new_local(rl, sl_t);
      el_buf_push(&tb, rl_stmt_local(rl, s_sl, sl_t, src_sl, span), rl->a);
      el_buf_push(&tb, rl_stmt_local(rl, d_sl, sl_t, dst_sl, span), rl->a);
      uint32_t idx_loc = rl_new_local(rl, DYN_TYPE_USIZE);
      ErrStmtBuf lb; el_buf_init(&lb);
      DynExprId se = rl_index(rl, rl_name(rl, s_sl, sl_t, span), rl_name(rl, idx_loc, DYN_TYPE_USIZE, span), elem_t, span);
      DynExprId ce = rl_emit_clone_value(rl, &lb, se, elem_t, span, 0);
      DynExprId de = rl_index(rl, rl_name(rl, d_sl, sl_t, span), rl_name(rl, idx_loc, DYN_TYPE_USIZE, span), elem_t, span);
      el_buf_push(&lb, rl_stmt_assign_target(rl, de, ce, span), rl->a);
      uint32_t ls = 0, lc = 0; rl_commit_children(rl, &lb, &ls, &lc); el_buf_free(&lb);
      uint32_t lid = rl->a->loop_count++;
      el_buf_push(&tb, rl_push_stmt(rl, (DynAstStmt){
          .kind = DYN_STMT_FOR, .for_range = true, .span = span,
          .target = rl_int(rl, DYN_TYPE_USIZE, 0, span),
          .expression = rl_name(rl, nloc, DYN_TYPE_USIZE, span),
          .local_id = idx_loc, .loop_id = lid, .body_start = ls, .body_count = lc}), rl->a);
      uint32_t bs = 0, bc = 0; rl_commit_children(rl, &tb, &bs, &bc); el_buf_free(&tb);
      el_buf_push(pre, rl_push_stmt(rl, (DynAstStmt){
          .kind = DYN_STMT_IF, .span = span, .expression = cond,
          .target = DYN_NO_EXPR, .local_id = UINT32_MAX, .body_start = bs, .body_count = bc}), rl->a);
      return rl_name(rl, out_loc, arr_t, span);
    }
    if (sema_map_info(rl->a, e.type)) {
      return rl_map_clone(rl, pre, src, e.type, span);
    }
    return rl_emit_clone_value(rl, pre, src, e.type, span, 0);
  }

  /* Lower `k in m` (map membership test). */
  if (e.kind == DYN_EXPR_BINARY && e.op == DYN_OP_IN) {
    DynExprId key_e = rl_lower_expr(rl, pre, e.left);
    DynExprId map_e = rl_lower_expr(rl, pre, e.right);
    DynType mt = rl->a->expressions[map_e].type;
    bool is_const = (dyn_type_is_pointer(mt) && rl->a->pointers[mt - DYN_TYPE_POINTER_BASE].is_const) ||
                    sema_lvalue_const(rl->a, map_e);
    return rl_map_lookup(rl, pre, map_e, key_e, DYN_TYPE_BOOL, 2, is_const, span);
  }

  /* Lower `&m[k]` on `map[K]V` -> `*V!` or `*const V!`. */
  if (e.kind == DYN_EXPR_UNARY && e.op == DYN_OP_ADDRESS && e.left != DYN_NO_EXPR &&
      rl->a->expressions[e.left].boolean && sema_expr_map_index(rl->a, e.left)) {
    DynAstExpr idx = rl->a->expressions[e.left];
    DynExprId map_e = rl_lower_expr(rl, pre, idx.left);
    DynExprId key_e = rl_lower_expr(rl, pre, idx.right);
    DynType mt = rl->a->expressions[map_e].type;
    bool is_const = (dyn_type_is_pointer(mt) && rl->a->pointers[mt - DYN_TYPE_POINTER_BASE].is_const) ||
                    sema_lvalue_const(rl->a, map_e);
    return rl_map_lookup(rl, pre, map_e, key_e, e.type, 1, is_const, span);
  }

  /* Lower `#soa(T)` column field access (`xs.field` -> `[]ColT` / `[]const ColT`). */
  if (e.kind == DYN_EXPR_FIELD && e.left != DYN_NO_EXPR && e.integer >= 3) {
    DynType lt = rl->a->expressions[e.left].type;
    bool is_const = false;
    DynType bt = lt;
    if (dyn_type_is_pointer(bt)) {
      is_const = rl->a->pointers[bt - DYN_TYPE_POINTER_BASE].is_const;
      bt = rl->a->pointers[bt - DYN_TYPE_POINTER_BASE].pointee;
    }
    if (sema_soa_info(rl->a, bt)) {
      DynExprId nl = rl_lower_expr(rl, pre, e.left);
      return rl_soa_col_slice(rl, pre, nl, (uint32_t)e.integer, is_const || sema_lvalue_const(rl->a, nl), span);
    }
  }

  /* Lower indexing / slicing on `[..]T` (or `*[..]T`), `#soa(T)`, and lookup `m[k]` on `map[K]V`. */
  if ((e.kind == DYN_EXPR_INDEX || e.kind == DYN_EXPR_SLICE) && e.left != DYN_NO_EXPR) {
    DynType lt = rl->a->expressions[e.left].type;
    bool is_const = false;
    DynType bt = lt;
    if (dyn_type_is_pointer(bt)) {
      is_const = rl->a->pointers[bt - DYN_TYPE_POINTER_BASE].is_const;
      bt = rl->a->pointers[bt - DYN_TYPE_POINTER_BASE].pointee;
    }
    if (e.kind == DYN_EXPR_INDEX && sema_soa_info(rl->a, bt)) {
      DynAstStruct soa = rl->a->structs[bt - DYN_TYPE_STRUCT_BASE];
      DynExprId nl = rl_lower_expr(rl, pre, e.left);
      DynExprId ni = rl_lower_expr(rl, pre, e.right);
      DynType pt = sema_intern_pointer(rl->a, bt, is_const || sema_lvalue_const(rl->a, nl));
      DynExprId ptr_val = dyn_type_is_pointer(rl->a->expressions[nl].type) ? nl : rl_addr(rl, nl, span);
      uint32_t ploc = rl_new_local(rl, pt);
      el_buf_push(pre, rl_stmt_local(rl, ploc, pt, ptr_val, span), rl->a);
      uint32_t iloc = rl_new_local(rl, DYN_TYPE_USIZE);
      el_buf_push(pre, rl_stmt_local(rl, iloc, DYN_TYPE_USIZE, ni, span), rl->a);
      rl_soa_bounds_check(rl, pre, ploc, pt, iloc, "#soa index out of bounds", span);
      return rl_soa_gather(rl, pre, ploc, pt, soa, iloc, span);
    }
    if (e.kind == DYN_EXPR_INDEX && sema_map_info(rl->a, bt)) {
      DynExprId map_e = rl_lower_expr(rl, pre, e.left);
      DynExprId key_e = rl_lower_expr(rl, pre, e.right);
      return rl_map_lookup(rl, pre, map_e, key_e, e.type, 0, is_const || sema_lvalue_const(rl->a, map_e), span);
    }
    if (sema_dyn_array_info(rl->a, bt)) {
      DynExprId nl = rl_lower_expr(rl, pre, e.left);
      DynExprId sl = rl_dyn_array_slice(rl, pre, nl, is_const || sema_lvalue_const(rl->a, nl), span);
      DynAstExpr copy = rl->a->expressions[id];
      copy.left = sl;
      if (e.right != DYN_NO_EXPR) copy.right = rl_lower_expr(rl, pre, e.right);
      if (e.kind == DYN_EXPR_SLICE && (DynExprId)e.integer != DYN_NO_EXPR)
        copy.integer = rl_lower_expr(rl, pre, (DynExprId)e.integer);
      return rl_push_expr(rl, copy);
    }
  }

  /* Lower subexpressions first. */
  if (e.left != DYN_NO_EXPR) {
    DynExprId nl = rl_lower_expr(rl, pre, e.left);
    rl->a->expressions[id].left = nl;
  }
  if (e.right != DYN_NO_EXPR && e.kind != DYN_EXPR_IF && e.kind != DYN_EXPR_CASE) {
    DynExprId nr = rl_lower_expr(rl, pre, e.right);
    rl->a->expressions[id].right = nr;
  }
  if (e.kind == DYN_EXPR_SLICE && (DynExprId)e.integer != DYN_NO_EXPR) {
    DynExprId ns = rl_lower_expr(rl, pre, (DynExprId)e.integer);
    rl->a->expressions[id].integer = ns;
  }
  if (dyn_expr_has_block(&e)) {
    ErrStmtBuf b; el_buf_init(&b);
    rl_lower_block(rl, e.item_start, e.item_count, &b);
    uint32_t s0 = 0, c0 = 0;
    rl_commit_children(rl, &b, &s0, &c0);
    el_buf_free(&b);
    rl->a->expressions[id].item_start = s0;
    rl->a->expressions[id].item_count = c0;
    return id;
  }
  if (e.kind != DYN_EXPR_OFFSET) {
    uint32_t istart = rl->a->expressions[id].item_start;
    uint32_t icount = rl->a->expressions[id].item_count;
    for (uint32_t i = 0; i < icount; ++i) {
      DynExprId arg = rl->a->items[istart + i].expression;
      DynExprId narg = rl_lower_expr(rl, pre, arg);
      rl->a->items[istart + i].expression = narg;
    }
  }

  /* Prepend hidden active region argument on calls to `in region` functions. */
  e = rl->a->expressions[id];
  bool needs_region_arg = false;
  if (e.kind == DYN_EXPR_CALL && e.integer < rl->a->function_count) {
    needs_region_arg = rl->a->functions[e.integer].in_region;
  } else if (e.kind == DYN_EXPR_INDIRECT_CALL && e.integer < rl->a->fn_type_count) {
    needs_region_arg = rl->a->fn_types[e.integer].in_region;
  }
  if (needs_region_arg) {
    DynExprId reg_arg = rl_cast(rl, rl_active_reg(rl, span), DYN_TYPE_REGION, span);
    uint32_t old_start = rl->a->expressions[id].item_start;
    uint32_t old_count = rl->a->expressions[id].item_count;
    uint32_t new_start = (uint32_t)rl->a->item_count;
    if (!el_reserve_item(rl->a)) { rl->oom = true; return id; }
    rl->a->items[rl->a->item_count++] = (DynAstItem){.expression = reg_arg};
    for (uint32_t i = 0; i < old_count; ++i) {
      if (!el_reserve_item(rl->a)) { rl->oom = true; return id; }
      rl->a->items[rl->a->item_count++] = rl->a->items[old_start + i];
    }
    rl->a->expressions[id].item_start = new_start;
    rl->a->expressions[id].item_count = old_count + 1;
  }
  return id;
}

/* Deep-clones an expression subtree so lowered auto-pins never share AST
   node IDs with the main statement (later passes like --race rewrite child
   links in place). */
static DynExprId rl_clone_expr(RegLower *rl, DynExprId id) {
  if (id == DYN_NO_EXPR || rl->oom) return DYN_NO_EXPR;
  DynAstExpr e = rl->a->expressions[id];
  if (e.left != DYN_NO_EXPR) e.left = rl_clone_expr(rl, e.left);
  if (e.right != DYN_NO_EXPR && e.kind != DYN_EXPR_IF && e.kind != DYN_EXPR_CASE)
    e.right = rl_clone_expr(rl, e.right);
  if (e.kind == DYN_EXPR_SLICE && (DynExprId)e.integer != DYN_NO_EXPR)
    e.integer = rl_clone_expr(rl, (DynExprId)e.integer);
  if (!dyn_expr_has_block(&e) && e.kind != DYN_EXPR_OFFSET && e.item_count > 0) {
    uint32_t old_start = e.item_start;
    uint32_t count = e.item_count;
    DynAstItem *cloned = (DynAstItem *)malloc(count * sizeof(DynAstItem));
    if (!cloned) { rl->oom = true; return DYN_NO_EXPR; }
    for (uint32_t i = 0; i < count; ++i) {
      cloned[i] = rl->a->items[old_start + i];
      cloned[i].expression = rl_clone_expr(rl, cloned[i].expression);
    }
    uint32_t new_start = (uint32_t)rl->a->item_count;
    for (uint32_t i = 0; i < count; ++i) {
      if (!el_reserve_item(rl->a)) { free(cloned); rl->oom = true; return DYN_NO_EXPR; }
      rl->a->items[rl->a->item_count++] = cloned[i];
    }
    free(cloned);
    e.item_start = new_start;
  }
  return rl_push_expr(rl, e);
}

/* Whether evaluating expr `id` could call any function, release/clear a region,
   or execute an arbitrary block. If false, statement-level dyn_region_pin/unpin
   around `id` is provably unobservable and can be elided. */
static bool rl_expr_may_release(const DynAstProgram *a, DynExprId id, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count) return false;
  if (depth > 64) return true;
  const DynAstExpr *e = &a->expressions[id];
  switch (e->kind) {
  case DYN_EXPR_CALL:
  case DYN_EXPR_INDIRECT_CALL:
  case DYN_EXPR_CLEAR:
  case DYN_EXPR_TAKE:
  case DYN_EXPR_TRY:
  case DYN_EXPR_CATCH:
  case DYN_EXPR_ASM:
  case DYN_EXPR_IF:
  case DYN_EXPR_CASE:
    return true;
  default:
    break;
  }
  if (dyn_expr_has_block(e)) return true;
  if (e->left != DYN_NO_EXPR && rl_expr_may_release(a, e->left, depth + 1)) return true;
  if (e->right != DYN_NO_EXPR && rl_expr_may_release(a, e->right, depth + 1)) return true;
  if (e->kind == DYN_EXPR_SLICE && (DynExprId)e->integer != DYN_NO_EXPR &&
      rl_expr_may_release(a, (DynExprId)e->integer, depth + 1)) return true;
  if (e->kind != DYN_EXPR_OFFSET && e->item_count > 0) {
    for (uint32_t i = 0; i < e->item_count; ++i) {
      if (rl_expr_may_release(a, a->items[e->item_start + i].expression, depth + 1)) return true;
    }
  }
  return false;
}

static bool rl_expr_uses_local(const DynAstProgram *a, DynExprId id, uint32_t lid, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 64) return true;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_NAME) return (uint32_t)e->integer == lid;
  if (e->left != DYN_NO_EXPR && rl_expr_uses_local(a, e->left, lid, depth + 1)) return true;
  if (e->right != DYN_NO_EXPR && e->kind != DYN_EXPR_IF && e->kind != DYN_EXPR_CASE &&
      rl_expr_uses_local(a, e->right, lid, depth + 1)) return true;
  if (e->kind == DYN_EXPR_SLICE && (DynExprId)e->integer != DYN_NO_EXPR &&
      rl_expr_uses_local(a, (DynExprId)e->integer, lid, depth + 1)) return true;
  if (dyn_expr_has_block(e)) return true;
  if (e->kind != DYN_EXPR_OFFSET && e->item_count > 0) {
    for (uint32_t i = 0; i < e->item_count; ++i) {
      if (rl_expr_uses_local(a, a->items[e->item_start + i].expression, lid, depth + 1)) return true;
    }
  }
  return false;
}

/* Lowers `for elem in src { #push(&dst, elem) }` into one capacity ensure +
   bulk copy loop (which SSA lowers to SO_COPYN / rep movsb) + length bump. */
static bool rl_try_bulk_push_for(RegLower *rl, uint32_t stmt_id, ErrStmtBuf *dst) {
  DynAstStmt st = rl->a->statements[stmt_id];
  if (st.kind != DYN_STMT_FOR || st.for_range || st.for_pointer ||
      st.for_index || st.for_broken || st.body_count != 1 || st.target == DYN_NO_EXPR ||
      st.local_id == UINT32_MAX)
    return false;
  uint32_t body_sid = rl->a->children[st.body_start];
  DynAstStmt bs = rl->a->statements[body_sid];
  if (bs.kind != DYN_STMT_EXPR || bs.expression == DYN_NO_EXPR) return false;
  DynAstExpr pe = rl->a->expressions[bs.expression];
  if (pe.kind != DYN_EXPR_PUSH || pe.left == DYN_NO_EXPR || pe.right == DYN_NO_EXPR) return false;
  DynAstExpr val = rl->a->expressions[pe.right];
  if (val.kind != DYN_EXPR_NAME || (uint32_t)val.integer != st.local_id) return false;
  if (rl_expr_uses_local(rl->a, pe.left, st.local_id, 0)) return false;

  DynType pt = rl->a->expressions[pe.left].type;
  if (!dyn_type_is_pointer(pt)) return false;
  DynType arr_t = rl->a->pointers[pt - DYN_TYPE_POINTER_BASE].pointee;
  if (!sema_dyn_array_info(rl->a, arr_t)) return false;
  DynAstStruct da = rl->a->structs[arr_t - DYN_TYPE_STRUCT_BASE];
  DynType elem_t = da.elem_type;

  /* Verify iterable is []T, []const T, str (for u8), or [..]T / *[..]T. */
  DynType src_t = rl->a->expressions[st.target].type;
  DynType src_bt = src_t;
  bool src_is_ptr = false;
  if (dyn_type_is_pointer(src_bt)) {
    src_is_ptr = true;
    src_bt = rl->a->pointers[src_bt - DYN_TYPE_POINTER_BASE].pointee;
  }
  bool ok_src = false;
  if (!src_is_ptr && src_t == DYN_TYPE_STRING && elem_t == DYN_TYPE_U8) ok_src = true;
  else if (!src_is_ptr && dyn_type_is_slice(src_t) &&
           rl->a->slices[src_t - DYN_TYPE_SLICE_BASE].element == elem_t) ok_src = true;
  else if (sema_dyn_array_info(rl->a, src_bt) &&
           rl->a->structs[src_bt - DYN_TYPE_STRUCT_BASE].elem_type == elem_t) ok_src = true;
  if (!ok_src) return false;

  DynSpan span = st.span;
  DynType eptr_t = sema_intern_pointer(rl->a, elem_t, false);
  DynType sl_mut_t = sema_intern_slice(rl->a, elem_t, false);
  DynType sl_const_t = sema_intern_slice(rl->a, elem_t, true);
  uint64_t esz = sema_type_layout(rl->sema, rl->a, elem_t, false);
  uint64_t eal = sema_type_layout(rl->sema, rl->a, elem_t, true);
  if (esz == 0) return false;
  if (eal == 0) eal = 1;

  DynExprId src_low = rl_lower_expr(rl, dst, st.target);
  if (src_t == DYN_TYPE_STRING) {
    src_low = rl_cast(rl, src_low, sl_const_t, span);
  } else if (sema_dyn_array_info(rl->a, src_bt)) {
    src_low = rl_dyn_array_slice(rl, dst, src_low, true, span);
  } else if (src_t != sl_const_t) {
    src_low = rl_push_expr(rl, (DynAstExpr){
        .kind = DYN_EXPR_CONVERT, .type = sl_const_t, .span = span,
        .left = src_low, .right = DYN_NO_EXPR});
  }
  uint32_t sloc = rl_new_local(rl, sl_const_t);
  el_buf_push(dst, rl_stmt_local(rl, sloc, sl_const_t, src_low, span), rl->a);
  DynExprId n_expr = rl_push_expr(rl, (DynAstExpr){
      .kind = DYN_EXPR_LEN, .type = DYN_TYPE_USIZE, .span = span,
      .left = rl_name(rl, sloc, sl_const_t, span), .right = DYN_NO_EXPR});
  uint32_t nloc = rl_new_local(rl, DYN_TYPE_USIZE);
  el_buf_push(dst, rl_stmt_local(rl, nloc, DYN_TYPE_USIZE, n_expr, span), rl->a);

  /* if n > 0 { ... } */
  ErrStmtBuf tb; el_buf_init(&tb);
  DynExprId ptr_low = rl_lower_expr(rl, &tb, pe.left);
  uint32_t ploc = rl_new_local(rl, pt);
  el_buf_push(&tb, rl_stmt_local(rl, ploc, pt, ptr_low, span), rl->a);

  /* if p.reg == nil { p.reg = active_reg } */
  {
    DynExprId rcond = rl_bin(rl, DYN_OP_EQ, DYN_TYPE_BOOL,
                             rl_field(rl, rl_name(rl, ploc, pt, span), 3, DYN_TYPE_RAWPTR, span),
                             rl_nil(rl, DYN_TYPE_RAWPTR, span), false, span);
    ErrStmtBuf rb; el_buf_init(&rb);
    el_buf_push(&rb, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, ploc, pt, span), 3, DYN_TYPE_RAWPTR, span),
                                           rl_active_reg(rl, span), span), rl->a);
    el_buf_push(&tb, rl_if_stmt(rl, rcond, &rb, NULL, span), rl->a);
    el_buf_free(&rb);
  }

  uint32_t old_loc = rl_new_local(rl, DYN_TYPE_USIZE);
  el_buf_push(&tb, rl_stmt_local(rl, old_loc, DYN_TYPE_USIZE,
                                 rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span), span), rl->a);
  uint32_t req_loc = rl_new_local(rl, DYN_TYPE_USIZE);
  DynExprId req_e = rl_bin(rl, DYN_OP_ADD, DYN_TYPE_USIZE,
                           rl_name(rl, old_loc, DYN_TYPE_USIZE, span),
                           rl_name(rl, nloc, DYN_TYPE_USIZE, span), false, span);
  el_buf_push(&tb, rl_stmt_local(rl, req_loc, DYN_TYPE_USIZE, req_e, span), rl->a);

  /* if req > p.cap { self-alias check + realloc } */
  {
    DynExprId gcond = rl_bin(rl, DYN_OP_GT, DYN_TYPE_BOOL,
                             rl_name(rl, req_loc, DYN_TYPE_USIZE, span),
                             rl_field(rl, rl_name(rl, ploc, pt, span), 2, DYN_TYPE_USIZE, span), false, span);
    ErrStmtBuf gb; el_buf_init(&gb);
    /* Self-alias guard if old_len > 0: copy src into p.reg before realloc if src overlaps p.data[0..old_len]. */
    {
      DynExprId ocond = rl_bin(rl, DYN_OP_GT, DYN_TYPE_BOOL,
                               rl_name(rl, old_loc, DYN_TYPE_USIZE, span),
                               rl_int(rl, DYN_TYPE_USIZE, 0, span), false, span);
      ErrStmtBuf ob; el_buf_init(&ob);
      uint32_t base_loc = rl_new_local(rl, DYN_TYPE_USIZE);
      el_buf_push(&ob, rl_stmt_local(rl, base_loc, DYN_TYPE_USIZE,
                                     rl_cast(rl, rl_field(rl, rl_name(rl, ploc, pt, span), 0, eptr_t, span), DYN_TYPE_USIZE, span),
                                     span), rl->a);
      DynExprId old_bytes_e = rl_bin(rl, DYN_OP_MUL, DYN_TYPE_USIZE,
                                     rl_name(rl, old_loc, DYN_TYPE_USIZE, span),
                                     rl_int(rl, DYN_TYPE_USIZE, esz, span), false, span);
      uint32_t end_loc = rl_new_local(rl, DYN_TYPE_USIZE);
      el_buf_push(&ob, rl_stmt_local(rl, end_loc, DYN_TYPE_USIZE,
                                     rl_bin(rl, DYN_OP_ADD, DYN_TYPE_USIZE,
                                            rl_name(rl, base_loc, DYN_TYPE_USIZE, span), old_bytes_e, false, span),
                                     span), rl->a);
      DynExprId s0_addr = rl_addr(rl, rl_index(rl, rl_name(rl, sloc, sl_const_t, span),
                                               rl_int(rl, DYN_TYPE_USIZE, 0, span), elem_t, span), span);
      uint32_t sbase_loc = rl_new_local(rl, DYN_TYPE_USIZE);
      el_buf_push(&ob, rl_stmt_local(rl, sbase_loc, DYN_TYPE_USIZE,
                                     rl_cast(rl, s0_addr, DYN_TYPE_USIZE, span), span), rl->a);
      DynExprId ov_cond = rl_bin(rl, DYN_OP_LOGICAL_AND, DYN_TYPE_BOOL,
                                 rl_bin(rl, DYN_OP_GE, DYN_TYPE_BOOL,
                                        rl_name(rl, sbase_loc, DYN_TYPE_USIZE, span),
                                        rl_name(rl, base_loc, DYN_TYPE_USIZE, span), false, span),
                                 rl_bin(rl, DYN_OP_LT, DYN_TYPE_BOOL,
                                        rl_name(rl, sbase_loc, DYN_TYPE_USIZE, span),
                                        rl_name(rl, end_loc, DYN_TYPE_USIZE, span), false, span), false, span);
      ErrStmtBuf cb; el_buf_init(&cb);
      DynExprId nbytes = rl_bin(rl, DYN_OP_MUL, DYN_TYPE_USIZE,
                                rl_name(rl, nloc, DYN_TYPE_USIZE, span),
                                rl_int(rl, DYN_TYPE_USIZE, esz, span), false, span);
      DynExprId aargs[3] = {rl_field(rl, rl_name(rl, ploc, pt, span), 3, DYN_TYPE_RAWPTR, span),
                            nbytes, rl_int(rl, DYN_TYPE_USIZE, eal, span)};
      DynExprId tmp_raw = rl_call(rl, rl->fn_alloc, aargs, 3, DYN_TYPE_RAWPTR, span);
      DynExprId tmp_sl_e = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_SLICE, .type = sl_mut_t, .boolean = true, .span = span,
          .left = rl_cast(rl, tmp_raw, eptr_t, span), .right = DYN_NO_EXPR,
          .integer = rl_name(rl, nloc, DYN_TYPE_USIZE, span)});
      uint32_t tsl = rl_new_local(rl, sl_mut_t);
      el_buf_push(&cb, rl_stmt_local(rl, tsl, sl_mut_t, tmp_sl_e, span), rl->a);
      uint32_t jloc = rl_new_local(rl, DYN_TYPE_USIZE);
      ErrStmtBuf clb; el_buf_init(&clb);
      el_buf_push(&clb, rl_stmt_assign_target(rl,
          rl_index(rl, rl_name(rl, tsl, sl_mut_t, span), rl_name(rl, jloc, DYN_TYPE_USIZE, span), elem_t, span),
          rl_index(rl, rl_name(rl, sloc, sl_const_t, span), rl_name(rl, jloc, DYN_TYPE_USIZE, span), elem_t, span),
          span), rl->a);
      uint32_t cls = 0, clc = 0; rl_commit_children(rl, &clb, &cls, &clc); el_buf_free(&clb);
      el_buf_push(&cb, rl_push_stmt(rl, (DynAstStmt){
          .kind = DYN_STMT_FOR, .for_range = true, .span = span,
          .target = rl_int(rl, DYN_TYPE_USIZE, 0, span),
          .expression = rl_name(rl, nloc, DYN_TYPE_USIZE, span),
          .local_id = jloc, .loop_id = rl->a->loop_count++, .body_start = cls, .body_count = clc}), rl->a);
      DynExprId tsl_const = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_CONVERT, .type = sl_const_t, .span = span,
          .left = rl_name(rl, tsl, sl_mut_t, span), .right = DYN_NO_EXPR});
      el_buf_push(&cb, rl_stmt_assign_local(rl, sloc, tsl_const, span), rl->a);
      el_buf_push(&ob, rl_if_stmt(rl, ov_cond, &cb, NULL, span), rl->a);
      el_buf_free(&cb);
      el_buf_push(&gb, rl_if_stmt(rl, ocond, &ob, NULL, span), rl->a);
      el_buf_free(&ob);
    }
    uint32_t nc_loc = rl_new_local(rl, DYN_TYPE_USIZE);
    uint64_t init_cap = esz == 1 ? 64 : 8;
    uint64_t half_max = sema_type_layout(rl->sema, rl->a, DYN_TYPE_USIZE, false) == 4
                        ? UINT64_C(0x7fffffff) : UINT64_C(0x7fffffffffffffff);
    el_buf_push(&gb, rl_stmt_local(rl, nc_loc, DYN_TYPE_USIZE, rl_int(rl, DYN_TYPE_USIZE, init_cap, span), span), rl->a);
    {
      DynExprId cap_e1 = rl_field(rl, rl_name(rl, ploc, pt, span), 2, DYN_TYPE_USIZE, span);
      DynExprId cap_e2 = rl_field(rl, rl_name(rl, ploc, pt, span), 2, DYN_TYPE_USIZE, span);
      DynExprId c2 = rl_bin(rl, DYN_OP_LOGICAL_AND, DYN_TYPE_BOOL,
                            rl_bin(rl, DYN_OP_GT, DYN_TYPE_BOOL, cap_e1, rl_int(rl, DYN_TYPE_USIZE, 0, span), false, span),
                            rl_bin(rl, DYN_OP_LE, DYN_TYPE_BOOL, cap_e2, rl_int(rl, DYN_TYPE_USIZE, half_max, span), false, span),
                            false, span);
      ErrStmtBuf b2; el_buf_init(&b2);
      el_buf_push(&b2, rl_stmt_assign_local(rl, nc_loc,
          rl_bin(rl, DYN_OP_MUL, DYN_TYPE_USIZE,
                 rl_field(rl, rl_name(rl, ploc, pt, span), 2, DYN_TYPE_USIZE, span),
                 rl_int(rl, DYN_TYPE_USIZE, 2, span), false, span), span), rl->a);
      el_buf_push(&gb, rl_if_stmt(rl, c2, &b2, NULL, span), rl->a);
      el_buf_free(&b2);
    }
    {
      DynExprId c3 = rl_bin(rl, DYN_OP_LT, DYN_TYPE_BOOL,
                            rl_name(rl, nc_loc, DYN_TYPE_USIZE, span),
                            rl_name(rl, req_loc, DYN_TYPE_USIZE, span), false, span);
      ErrStmtBuf b3; el_buf_init(&b3);
      el_buf_push(&b3, rl_stmt_assign_local(rl, nc_loc, rl_name(rl, req_loc, DYN_TYPE_USIZE, span), span), rl->a);
      el_buf_push(&gb, rl_if_stmt(rl, c3, &b3, NULL, span), rl->a);
      el_buf_free(&b3);
    }
    DynExprId old_bytes = rl_bin(rl, DYN_OP_MUL, DYN_TYPE_USIZE,
                                 rl_field(rl, rl_name(rl, ploc, pt, span), 2, DYN_TYPE_USIZE, span),
                                 rl_int(rl, DYN_TYPE_USIZE, esz, span), false, span);
    DynExprId new_bytes = rl_bin(rl, DYN_OP_MUL, DYN_TYPE_USIZE,
                                 rl_name(rl, nc_loc, DYN_TYPE_USIZE, span),
                                 rl_int(rl, DYN_TYPE_USIZE, esz, span), false, span);
    DynExprId rargs[6] = {
        rl_field(rl, rl_name(rl, ploc, pt, span), 3, DYN_TYPE_RAWPTR, span),
        rl_cast(rl, rl_field(rl, rl_name(rl, ploc, pt, span), 0, eptr_t, span), DYN_TYPE_RAWPTR, span),
        old_bytes, new_bytes, rl_int(rl, DYN_TYPE_USIZE, eal, span), rl_int(rl, DYN_TYPE_U64, 0, span)};
    DynExprId fresh = rl_cast(rl, rl_call(rl, rl->fn_realloc_buf, rargs, 6, DYN_TYPE_RAWPTR, span), eptr_t, span);
    el_buf_push(&gb, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, ploc, pt, span), 0, eptr_t, span), fresh, span), rl->a);
    el_buf_push(&gb, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, ploc, pt, span), 2, DYN_TYPE_USIZE, span),
                                           rl_name(rl, nc_loc, DYN_TYPE_USIZE, span), span), rl->a);
    el_buf_push(&tb, rl_if_stmt(rl, gcond, &gb, NULL, span), rl->a);
    el_buf_free(&gb);
  }

  /* dst_sl := (#slice(p.data, p.cap))[old_len..req]; for i in 0..n { dst_sl[i] = src[i] }; p.len = req */
  DynExprId full_sl = rl_push_expr(rl, (DynAstExpr){
      .kind = DYN_EXPR_SLICE, .type = sl_mut_t, .boolean = true, .span = span,
      .left = rl_field(rl, rl_name(rl, ploc, pt, span), 0, eptr_t, span),
      .right = DYN_NO_EXPR,
      .integer = rl_field(rl, rl_name(rl, ploc, pt, span), 2, DYN_TYPE_USIZE, span)});
  DynExprId sub_sl = rl_push_expr(rl, (DynAstExpr){
      .kind = DYN_EXPR_SLICE, .type = sl_mut_t, .boolean = false, .span = span,
      .left = full_sl,
      .right = rl_name(rl, old_loc, DYN_TYPE_USIZE, span),
      .integer = rl_name(rl, req_loc, DYN_TYPE_USIZE, span)});
  uint32_t dloc = rl_new_local(rl, sl_mut_t);
  el_buf_push(&tb, rl_stmt_local(rl, dloc, sl_mut_t, sub_sl, span), rl->a);
  uint32_t iloc = rl_new_local(rl, DYN_TYPE_USIZE);
  ErrStmtBuf lb; el_buf_init(&lb);
  el_buf_push(&lb, rl_stmt_assign_target(rl,
      rl_index(rl, rl_name(rl, dloc, sl_mut_t, span), rl_name(rl, iloc, DYN_TYPE_USIZE, span), elem_t, span),
      rl_index(rl, rl_name(rl, sloc, sl_const_t, span), rl_name(rl, iloc, DYN_TYPE_USIZE, span), elem_t, span),
      span), rl->a);
  uint32_t ls = 0, lc = 0; rl_commit_children(rl, &lb, &ls, &lc); el_buf_free(&lb);
  el_buf_push(&tb, rl_push_stmt(rl, (DynAstStmt){
      .kind = DYN_STMT_FOR, .for_range = true, .span = span,
      .target = rl_int(rl, DYN_TYPE_USIZE, 0, span),
      .expression = rl_name(rl, nloc, DYN_TYPE_USIZE, span),
      .local_id = iloc, .loop_id = rl->a->loop_count++, .body_start = ls, .body_count = lc}), rl->a);
  el_buf_push(&tb, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span),
                                         rl_name(rl, req_loc, DYN_TYPE_USIZE, span), span), rl->a);

  DynExprId ncond = rl_bin(rl, DYN_OP_GT, DYN_TYPE_BOOL,
                           rl_name(rl, nloc, DYN_TYPE_USIZE, span),
                           rl_int(rl, DYN_TYPE_USIZE, 0, span), false, span);
  el_buf_push(dst, rl_if_stmt(rl, ncond, &tb, NULL, span), rl->a);
  el_buf_free(&tb);
  return true;
}

static void rl_lower_stmt(RegLower *rl, uint32_t stmt_id, ErrStmtBuf *out) {
  if (stmt_id >= rl->a->statement_count || rl->oom) return;
  DynAstStmt st = rl->a->statements[stmt_id];
  DynSpan span = st.span;

  if (st.kind == DYN_STMT_REGION) {
    ErrStmtBuf block; el_buf_init(&block);
    /* Stack-allocated [32]u64 (256-byte) RegionHeader */
    DynType hdr_arr = sema_intern_array(rl->a, DYN_TYPE_U64, 32);
    uint32_t hdr_loc = rl_new_local(rl, hdr_arr);
    el_buf_push(&block, rl_stmt_local(rl, hdr_loc, hdr_arr, DYN_NO_EXPR, span), rl->a);
    DynExprId hdr0 = rl_index(rl, rl_name(rl, hdr_loc, hdr_arr, span),
                              rl_int(rl, DYN_TYPE_USIZE, 0, span), DYN_TYPE_U64, span);
    DynExprId hdr_ptr = rl_cast(rl, rl_addr(rl, hdr0, span), DYN_TYPE_REGION, span);
    rl_mark_skip_drop(rl, st.local_id);
    el_buf_push(&block, rl_stmt_local(rl, st.local_id, DYN_TYPE_REGION, hdr_ptr, span), rl->a);

    char default_lbl[160];
    if (st.name.end_byte > st.name.start_byte) {
      size_t n = st.name.end_byte - st.name.start_byte;
      if (n >= sizeof(default_lbl)) n = sizeof(default_lbl) - 1;
      memcpy(default_lbl, rl->s->text + st.name.start_byte, n);
      default_lbl[n] = 0;
    } else {
      rl_format_default_label(rl, span, default_lbl, sizeof(default_lbl));
    }

    DynExprId reg_raw = rl_cast(rl, rl_name(rl, st.local_id, DYN_TYPE_REGION, span), DYN_TYPE_RAWPTR, span);
    bool is_fixed_expr = st.expression != DYN_NO_EXPR &&
        (rl->a->expressions[st.expression].kind != DYN_EXPR_REGION_CONFIG ||
         rl->a->expressions[st.expression].left != DYN_NO_EXPR);
    if (is_fixed_expr) {
      /* Fixed caller/stack buffer: region buf[..] { ... } or region buf[..], zero_on_exit: true, label: "..." { ... } */
      DynExprId raw_buf = rl->a->expressions[st.expression].kind == DYN_EXPR_REGION_CONFIG
                              ? rl->a->expressions[st.expression].left
                              : st.expression;
      DynExprId buf_expr = rl_lower_expr(rl, &block, raw_buf);
      DynExprId bptr, blen, lptr, llen, zoe = DYN_NO_EXPR;
      rl_emit_slice_parts(rl, &block, buf_expr, DYN_TYPE_U8, false, span, &bptr, &blen);
      if (rl->a->expressions[st.expression].kind == DYN_EXPR_REGION_CONFIG) {
        rl_extract_options(rl, &block, st.expression, default_lbl, span,
                           NULL, NULL, &lptr, &llen, NULL, &zoe);
      } else {
        rl_emit_default_label(rl, &block, default_lbl, span, &lptr, &llen);
      }
      DynExprId args[5] = {reg_raw, bptr, blen, lptr, llen};
      el_buf_push(&block, rl_stmt_expr(rl, rl_call(rl, rl->fn_init_buffer, args, 5, DYN_TYPE_VOID, span), span), rl->a);
      if (zoe != DYN_NO_EXPR) {
        DynExprId z_hdr = rl_cast(rl, rl_name(rl, st.local_id, DYN_TYPE_REGION, span), DYN_TYPE_RAWPTR, span);
        rl_emit_region_flag(rl, &block, rl->fn_set_zero_on_exit, z_hdr, zoe, span);
      }
    } else {
      DynExprId blk, lim, lptr, llen, from, zoe;
      rl_extract_options(rl, &block, st.expression, default_lbl, span, &blk, &lim, &lptr, &llen, &from, &zoe);
      DynExprId args[6] = {reg_raw, blk, lim, lptr, llen, from};
      el_buf_push(&block, rl_stmt_expr(rl, rl_call(rl, rl->fn_init, args, 6, DYN_TYPE_VOID, span), span), rl->a);
      if (zoe != DYN_NO_EXPR) {
        DynExprId z_hdr = rl_cast(rl, rl_name(rl, st.local_id, DYN_TYPE_REGION, span), DYN_TYPE_RAWPTR, span);
        rl_emit_region_flag(rl, &block, rl->fn_set_zero_on_exit, z_hdr, zoe, span);
      }
    }

    /* defer dyn_region_leave(r) */
    DynExprId leave_arg = rl_cast(rl, rl_name(rl, st.local_id, DYN_TYPE_REGION, span), DYN_TYPE_RAWPTR, span);
    uint32_t leave_stmt = rl_stmt_expr(rl, rl_call(rl, rl->fn_leave, &leave_arg, 1, DYN_TYPE_VOID, span), span);
    el_buf_push(&block, rl_stmt_defer(rl, leave_stmt, span), rl->a);

    if (rl->active_depth < 64) {
      rl->active[rl->active_depth].local_id = st.local_id;
      rl->active[rl->active_depth].owner_local = UINT32_MAX;
      ++rl->active_depth;
    }
    rl_lower_block(rl, st.body_start, st.body_count, &block);
    if (rl->active_depth > 0) --rl->active_depth;

    el_buf_push(out, rl_bare_block(rl, &block, span), rl->a);
    el_buf_free(&block);
    return;
  }

  if (st.kind == DYN_STMT_IN) {
    ErrStmtBuf block; el_buf_init(&block);
    DynExprId orig_target = st.expression;
    uint32_t owner_local = UINT32_MAX;
    if (orig_target != DYN_NO_EXPR && rl->a->expressions[orig_target].kind == DYN_EXPR_FIELD)
      owner_local = rl_root_local(rl->a, rl->a->expressions[orig_target].left);
    else if (orig_target != DYN_NO_EXPR && rl->a->expressions[orig_target].kind == DYN_EXPR_UNARY &&
             rl->a->expressions[orig_target].op == DYN_OP_ADDRESS &&
             rl->a->expressions[rl->a->expressions[orig_target].left].kind == DYN_EXPR_FIELD)
      owner_local = rl_root_local(rl->a, rl->a->expressions[rl->a->expressions[orig_target].left].left);

    DynExprId target = rl_lower_expr(rl, &block, orig_target);
    DynType tt = rl->a->expressions[target].type;
    DynType rptr = sema_intern_pointer(rl->a, DYN_TYPE_RAWPTR, false);
    DynExprId slot_ptr = dyn_type_is_pointer(tt) ? rl_cast(rl, target, rptr, span)
                                                 : rl_cast(rl, rl_addr(rl, target, span), rptr, span);
    DynExprId lptr, llen;
    char in_lbl[160];
    rl_format_default_label(rl, span, in_lbl, sizeof(in_lbl));
    rl_emit_default_label(rl, &block, in_lbl, span, &lptr, &llen);
    DynExprId eargs[3] = {slot_ptr, lptr, llen};
    DynExprId ensured = rl_cast(rl, rl_call(rl, rl->fn_ensure, eargs, 3, DYN_TYPE_RAWPTR, span), DYN_TYPE_REGION, span);
    rl_mark_skip_drop(rl, st.local_id);
    el_buf_push(&block, rl_stmt_local(rl, st.local_id, DYN_TYPE_REGION, ensured, span), rl->a);

    DynExprId pin_arg = rl_cast(rl, rl_name(rl, st.local_id, DYN_TYPE_REGION, span), DYN_TYPE_RAWPTR, span);
    el_buf_push(&block, rl_stmt_expr(rl, rl_call(rl, rl->fn_pin, &pin_arg, 1, DYN_TYPE_VOID, span), span), rl->a);
    DynExprId unpin_arg = rl_cast(rl, rl_name(rl, st.local_id, DYN_TYPE_REGION, span), DYN_TYPE_RAWPTR, span);
    uint32_t unpin_stmt = rl_stmt_expr(rl, rl_call(rl, rl->fn_unpin, &unpin_arg, 1, DYN_TYPE_VOID, span), span);
    el_buf_push(&block, rl_stmt_defer(rl, unpin_stmt, span), rl->a);

    if (rl->active_depth < 64) {
      rl->active[rl->active_depth].local_id = st.local_id;
      rl->active[rl->active_depth].owner_local = owner_local;
      ++rl->active_depth;
    }
    rl_lower_block(rl, st.body_start, st.body_count, &block);
    if (rl->active_depth > 0) --rl->active_depth;

    el_buf_push(out, rl_bare_block(rl, &block, span), rl->a);
    el_buf_free(&block);
    return;
  }

  /* Collect auto-pins for reads of region-owning struct pointer/slice fields. */
  RegPinList pins = {0};
  uint32_t hoisted_before = rl->hoisted_count;
  if (st.kind == DYN_STMT_FOR) {
    if (!st.for_range && st.target != DYN_NO_EXPR)
      rl_collect_pins(rl, st.target, &pins, 0);
    rl_collect_loop_hoist_pins(rl, st.body_start, st.body_count, st.local_id,
                               st.local_id != UINT32_MAX ? st.local_id + 1 : UINT32_MAX,
                               st.body_start, st.body_count, &pins, 0);
  } else if (st.kind != DYN_STMT_IF && st.kind != DYN_STMT_CASE &&
             st.kind != DYN_STMT_DEFER && st.kind != DYN_STMT_ERRDEFER) {
    bool may_rel = rl_expr_may_release(rl->a, st.expression, 0) ||
                   (st.kind == DYN_STMT_ASSIGN && rl_expr_may_release(rl->a, st.target, 0));
    if (may_rel) {
      rl_collect_pins(rl, st.expression, &pins, 0);
      if (st.kind == DYN_STMT_ASSIGN) rl_collect_pins(rl, st.target, &pins, 0);
    }
  }

  ErrStmtBuf *dst = out;
  ErrStmtBuf pinned_block;
  ErrStmtBuf inline_unpins;
  el_buf_init(&inline_unpins);
  if (pins.count > 0) {
    el_buf_init(&pinned_block);
    dst = &pinned_block;
    for (uint32_t i = 0; i < pins.count; ++i) {
      DynExprId base_low = rl_lower_expr(rl, dst, rl_clone_expr(rl, pins.bases[i]));
      DynExprId rfield = rl_field(rl, base_low, pins.rfields[i], DYN_TYPE_REGION, span);
      uint32_t ploc = rl_new_local(rl, DYN_TYPE_RAWPTR);
      el_buf_push(dst, rl_stmt_local(rl, ploc, DYN_TYPE_RAWPTR,
                                     rl_cast(rl, rfield, DYN_TYPE_RAWPTR, span), span), rl->a);
      DynExprId parg = rl_name(rl, ploc, DYN_TYPE_RAWPTR, span);
      el_buf_push(dst, rl_stmt_expr(rl, rl_call(rl, rl->fn_pin, &parg, 1, DYN_TYPE_VOID, span), span), rl->a);
      DynExprId uarg = rl_name(rl, ploc, DYN_TYPE_RAWPTR, span);
      uint32_t ustmt = rl_stmt_expr(rl, rl_call(rl, rl->fn_unpin, &uarg, 1, DYN_TYPE_VOID, span), span);
      if (rl->in_defer > 0)
        el_buf_push(&inline_unpins, ustmt, rl->a);
      else
        el_buf_push(dst, rl_stmt_defer(rl, ustmt, span), rl->a);
      if (st.kind == DYN_STMT_FOR && rl->hoisted_count < 32) {
        uint32_t owner = rl_root_local(rl->a, pins.bases[i]);
        if (owner != UINT32_MAX) rl->hoisted_owners[rl->hoisted_count++] = owner;
      }
    }
  }

  /* Lower statement expressions and child blocks. */
  if (st.kind == DYN_STMT_LOCAL) {
    if (st.expression != DYN_NO_EXPR) {
      DynExprId ne = rl_lower_expr(rl, dst, st.expression);
      rl->a->statements[stmt_id].expression = ne;
    }
    el_buf_push(dst, stmt_id, rl->a);
    /* Auto-release owned `region` fields on scope exit. */
    uint32_t lid = rl->a->statements[stmt_id].local_id;
    bool skip = lid >= rl->skip_auto_drop_cap ? false : rl->skip_auto_drop[lid];
    if (lid < rl->a->local_count && !skip && sema_type_has_region_drop(rl->a, rl->a->locals[lid].type, 0)) {
      ErrStmtBuf dbuf; el_buf_init(&dbuf);
      DynType lt = rl->a->locals[lid].type;
      rl_emit_destroy_place(rl, &dbuf, rl_addr(rl, rl_name(rl, lid, lt, span), span), lt, span, 0);
      if (dbuf.count) {
        /* Note: push auto-release defer directly to `out` (the local's enclosing scope),
           never inside a statement-level `pinned_block`! */
        el_buf_push(out, rl_stmt_defer_block(rl, &dbuf, span), rl->a);
      }
      el_buf_free(&dbuf);
    }
    if (pins.count > 0) {
      for (uint32_t u = inline_unpins.count; u > 0; --u)
        el_buf_push(dst, inline_unpins.data[u - 1], rl->a);
      el_buf_push(out, rl_bare_block(rl, &pinned_block, span), rl->a);
      el_buf_free(&pinned_block);
    }
    el_buf_free(&inline_unpins);
    return;
  }

  if (st.kind == DYN_STMT_ASSIGN && st.assignment_op == DYN_OP_NONE) {
    /* Map assignment `m[k] = v`: */
    if (st.target != DYN_NO_EXPR && rl->a->expressions[st.target].boolean &&
        sema_expr_map_index(rl->a, st.target)) {
      DynAstExpr idx = rl->a->expressions[st.target];
      DynExprId map_e = rl_lower_expr(rl, dst, idx.left);
      DynExprId key_e = rl_lower_expr(rl, dst, idx.right);
      DynExprId val_e = rl_lower_expr(rl, dst, st.expression);
      (void)rl_map_insert_or_upsert(rl, dst, map_e, key_e, val_e, false, span);
      if (pins.count > 0) {
        for (uint32_t u = inline_unpins.count; u > 0; --u)
          el_buf_push(dst, inline_unpins.data[u - 1], rl->a);
        el_buf_push(out, rl_bare_block(rl, &pinned_block, span), rl->a);
        el_buf_free(&pinned_block);
      }
      el_buf_free(&inline_unpins);
      return;
    }
    /* SoA scatter assignment `ps[i] = v`: */
    if (st.target != DYN_NO_EXPR && sema_expr_soa_index(rl->a, st.target)) {
      DynAstExpr idx = rl->a->expressions[st.target];
      DynExprId nl = rl_lower_expr(rl, dst, idx.left);
      DynExprId ni = rl_lower_expr(rl, dst, idx.right);
      DynExprId nv = rl_lower_expr(rl, dst, st.expression);
      DynType lt = rl->a->expressions[nl].type;
      DynType bt = dyn_type_is_pointer(lt) ? rl->a->pointers[lt - DYN_TYPE_POINTER_BASE].pointee : lt;
      DynAstStruct soa = rl->a->structs[bt - DYN_TYPE_STRUCT_BASE];
      DynType pt = sema_intern_pointer(rl->a, bt, false);
      DynExprId ptr_val = dyn_type_is_pointer(lt) ? nl : rl_addr(rl, nl, span);
      uint32_t ploc = rl_new_local(rl, pt);
      el_buf_push(dst, rl_stmt_local(rl, ploc, pt, ptr_val, span), rl->a);
      uint32_t iloc = rl_new_local(rl, DYN_TYPE_USIZE);
      el_buf_push(dst, rl_stmt_local(rl, iloc, DYN_TYPE_USIZE, ni, span), rl->a);
      uint32_t vloc = rl_new_local(rl, soa.elem_type);
      el_buf_push(dst, rl_stmt_local(rl, vloc, soa.elem_type, nv, span), rl->a);
      rl_soa_bounds_check(rl, dst, ploc, pt, iloc, "#soa index out of bounds", span);
      for (uint32_t fi = 3; fi < soa.field_count; ++fi) {
        uint32_t ef = fi - 3;
        DynType cptr_t = rl->a->fields[soa.field_start + fi].type;
        DynType ft = rl->a->pointers[cptr_t - DYN_TYPE_POINTER_BASE].pointee;
        DynType sl_t = sema_intern_slice(rl->a, ft, false);
        DynExprId sl = rl_push_expr(rl, (DynAstExpr){
            .kind = DYN_EXPR_SLICE, .type = sl_t, .boolean = true, .span = span,
            .left = rl_field(rl, rl_name(rl, ploc, pt, span), fi, cptr_t, span),
            .right = DYN_NO_EXPR,
            .integer = rl_field(rl, rl_name(rl, ploc, pt, span), 1, DYN_TYPE_USIZE, span)});
        DynExprId col_dst = rl_index(rl, sl, rl_name(rl, iloc, DYN_TYPE_USIZE, span), ft, span);
        DynExprId col_src = rl_field(rl, rl_name(rl, vloc, soa.elem_type, span), ef, ft, span);
        el_buf_push(dst, rl_stmt_assign_target(rl, col_dst, col_src, span), rl->a);
      }
      if (pins.count > 0) {
        for (uint32_t u = inline_unpins.count; u > 0; --u)
          el_buf_push(dst, inline_unpins.data[u - 1], rl->a);
        el_buf_push(out, rl_bare_block(rl, &pinned_block, span), rl->a);
        el_buf_free(&pinned_block);
      }
      el_buf_free(&inline_unpins);
      return;
    }
    /* Check if overwriting a place with `has_region_drop` (destroy old before overwrite). */
    DynType lhs_t = DYN_TYPE_VOID;
    if (st.target != DYN_NO_EXPR) lhs_t = rl->a->expressions[st.target].type;
    else if (st.local_id < rl->a->local_count) lhs_t = rl->a->locals[st.local_id].type;
    if (sema_type_has_region_drop(rl->a, lhs_t, 0)) {
      DynExprId rhs = rl_lower_expr(rl, dst, st.expression);
      uint32_t tmp_loc = rl_new_local(rl, lhs_t);
      el_buf_push(dst, rl_stmt_local(rl, tmp_loc, lhs_t, rhs, span), rl->a);
      if (st.target != DYN_NO_EXPR) {
        DynExprId lhs = rl_lower_expr(rl, dst, st.target);
        DynType p_type = sema_intern_pointer(rl->a, lhs_t, false);
        uint32_t lhs_ptr = rl_new_local(rl, p_type);
        el_buf_push(dst, rl_stmt_local(rl, lhs_ptr, p_type, rl_addr(rl, lhs, span), span), rl->a);
        rl_emit_destroy_place(rl, dst, rl_name(rl, lhs_ptr, p_type, span), lhs_t, span, 0);
        el_buf_push(dst, rl_stmt_assign_target(rl, rl_deref(rl, rl_name(rl, lhs_ptr, p_type, span), lhs_t, span),
                                               rl_name(rl, tmp_loc, lhs_t, span), span), rl->a);
      } else {
        rl_emit_destroy_place(rl, dst, rl_addr(rl, rl_name(rl, st.local_id, lhs_t, span), span), lhs_t, span, 0);
        el_buf_push(dst, rl_stmt_assign_local(rl, st.local_id, rl_name(rl, tmp_loc, lhs_t, span), span), rl->a);
      }
      if (pins.count > 0) {
        for (uint32_t u = inline_unpins.count; u > 0; --u)
          el_buf_push(dst, inline_unpins.data[u - 1], rl->a);
        el_buf_push(out, rl_bare_block(rl, &pinned_block, span), rl->a);
        el_buf_free(&pinned_block);
      }
      el_buf_free(&inline_unpins);
      return;
    }
  }

  if (st.kind == DYN_STMT_FOR && !st.for_range && st.target != DYN_NO_EXPR) {
    if (rl_try_bulk_push_for(rl, stmt_id, dst)) {
      rl->hoisted_count = hoisted_before;
      if (pins.count > 0) {
        for (uint32_t u = inline_unpins.count; u > 0; --u)
          el_buf_push(dst, inline_unpins.data[u - 1], rl->a);
        el_buf_push(out, rl_bare_block(rl, &pinned_block, span), rl->a);
        el_buf_free(&pinned_block);
      }
      el_buf_free(&inline_unpins);
      return;
    }
    DynType tt = rl->a->expressions[st.target].type;
    DynType bt = dyn_type_is_pointer(tt) ? rl->a->pointers[tt - DYN_TYPE_POINTER_BASE].pointee : tt;
    if (sema_map_info(rl->a, bt)) {
      rl_map_for(rl, stmt_id, dst);
      rl->hoisted_count = hoisted_before;
      if (pins.count > 0) {
        for (uint32_t u = inline_unpins.count; u > 0; --u)
          el_buf_push(dst, inline_unpins.data[u - 1], rl->a);
        el_buf_push(out, rl_bare_block(rl, &pinned_block, span), rl->a);
        el_buf_free(&pinned_block);
      }
      el_buf_free(&inline_unpins);
      return;
    }
  }

  if (st.expression != DYN_NO_EXPR) {
    DynExprId ne = rl_lower_expr(rl, dst, st.expression);
    rl->a->statements[stmt_id].expression = ne;
  }
  bool lowered_soa_for = false;
  if (st.target != DYN_NO_EXPR) {
    DynExprId nt = rl_lower_expr(rl, dst, st.target);
    if (st.kind == DYN_STMT_FOR && !st.for_range) {
      DynType tt = rl->a->expressions[nt].type;
      bool is_const = false;
      DynType bt = tt;
      if (dyn_type_is_pointer(bt)) {
        is_const = rl->a->pointers[bt - DYN_TYPE_POINTER_BASE].is_const;
        bt = rl->a->pointers[bt - DYN_TYPE_POINTER_BASE].pointee;
      }
      if (sema_dyn_array_info(rl->a, bt))
        nt = rl_dyn_array_slice(rl, dst, nt, is_const || sema_lvalue_const(rl->a, nt), span);
      else if (sema_soa_info(rl->a, bt)) {
        DynAstStruct soa = *sema_soa_info(rl->a, bt);
        DynType pt = sema_intern_pointer(rl->a, bt, is_const);
        DynExprId ptr_e = dyn_type_is_pointer(tt) ? nt : rl_addr(rl, nt, span);
        uint32_t ploc = rl_new_local(rl, pt);
        el_buf_push(dst, rl_stmt_local(rl, ploc, pt, ptr_e, span), rl->a);
        uint32_t nloc = rl_new_local(rl, DYN_TYPE_USIZE);
        el_buf_push(dst, rl_stmt_local(rl, nloc, DYN_TYPE_USIZE,
                                       rl_field(rl, rl_name(rl, ploc, pt, span), 0, DYN_TYPE_USIZE, span), span), rl->a);
        uint32_t iloc = rl_new_local(rl, DYN_TYPE_USIZE);
        uint32_t orig_elem_loc = st.local_id;
        bool has_idx = st.for_index;
        ErrStmtBuf b; el_buf_init(&b);
        DynExprId gathered = rl_soa_gather(rl, &b, ploc, pt, soa, iloc, span);
        el_buf_push(&b, rl_stmt_local(rl, orig_elem_loc, soa.elem_type, gathered, span), rl->a);
        if (has_idx)
          el_buf_push(&b, rl_stmt_local(rl, orig_elem_loc + 1, DYN_TYPE_USIZE,
                                        rl_name(rl, iloc, DYN_TYPE_USIZE, span), span), rl->a);
        if (st.body_count) rl_lower_block(rl, st.body_start, st.body_count, &b);
        uint32_t s0 = 0, c0 = 0;
        rl_commit_children(rl, &b, &s0, &c0);
        el_buf_free(&b);
        rl->a->statements[stmt_id].for_range = true;
        rl->a->statements[stmt_id].for_inclusive = false;
        rl->a->statements[stmt_id].for_index = false;
        rl->a->statements[stmt_id].for_pointer = false;
        rl->a->statements[stmt_id].local_id = iloc;
        rl->a->statements[stmt_id].target = rl_int(rl, DYN_TYPE_USIZE, 0, span);
        rl->a->statements[stmt_id].expression = rl_name(rl, nloc, DYN_TYPE_USIZE, span);
        rl->a->statements[stmt_id].body_start = s0;
        rl->a->statements[stmt_id].body_count = c0;
        lowered_soa_for = true;
      }
    }
    if (!lowered_soa_for) rl->a->statements[stmt_id].target = nt;
  }
  st = rl->a->statements[stmt_id];
  if (st.body_count && !lowered_soa_for) {
    bool is_def = (st.kind == DYN_STMT_DEFER || st.kind == DYN_STMT_ERRDEFER);
    if (is_def) ++rl->in_defer;
    ErrStmtBuf b; el_buf_init(&b);
    rl_lower_block(rl, st.body_start, st.body_count, &b);
    if (is_def) --rl->in_defer;
    uint32_t s0 = 0, c0 = 0;
    rl_commit_children(rl, &b, &s0, &c0);
    el_buf_free(&b);
    rl->a->statements[stmt_id].body_start = s0;
    rl->a->statements[stmt_id].body_count = c0;
  }
  if (st.else_count) {
    ErrStmtBuf eb; el_buf_init(&eb);
    rl_lower_block(rl, st.else_start, st.else_count, &eb);
    uint32_t s0 = 0, c0 = 0;
    rl_commit_children(rl, &eb, &s0, &c0);
    el_buf_free(&eb);
    rl->a->statements[stmt_id].else_start = s0;
    rl->a->statements[stmt_id].else_count = c0;
  }
  if (st.kind == DYN_STMT_CASE) {
    for (uint32_t i = 0; i < st.case_arm_count; ++i) {
      DynAstCaseArm arm = rl->a->case_arms[st.case_arm_start + i];
      ErrStmtBuf ab; el_buf_init(&ab);
      rl_lower_block(rl, arm.body_start, arm.body_count, &ab);
      uint32_t s0 = 0, c0 = 0;
      rl_commit_children(rl, &ab, &s0, &c0);
      el_buf_free(&ab);
      rl->a->case_arms[st.case_arm_start + i].body_start = s0;
      rl->a->case_arms[st.case_arm_start + i].body_count = c0;
    }
  }

  el_buf_push(dst, stmt_id, rl->a);
  rl->hoisted_count = hoisted_before;
  if (pins.count > 0) {
    for (uint32_t u = inline_unpins.count; u > 0; --u)
      el_buf_push(dst, inline_unpins.data[u - 1], rl->a);
    el_buf_push(out, rl_bare_block(rl, &pinned_block, span), rl->a);
    el_buf_free(&pinned_block);
  }
  el_buf_free(&inline_unpins);
}

void rl_lower_block(RegLower *rl, uint32_t start, uint32_t count, ErrStmtBuf *out) {
  for (uint32_t i = 0; i < count && !rl->oom; ++i) {
    uint32_t sid = rl->a->children[start + i];
    /* Special-case: DYN_STMT_LOCAL with auto-pinned RHS must keep the local visible
       in the enclosing scope (`out`), so evaluate RHS inside a bare block first! */
    DynAstStmt st = rl->a->statements[sid];
    if (st.kind == DYN_STMT_LOCAL && st.expression != DYN_NO_EXPR &&
        rl_expr_may_release(rl->a, st.expression, 0)) {
      RegPinList pins = {0};
      rl_collect_pins(rl, st.expression, &pins, 0);
      if (pins.count > 0) {
        DynSpan span = st.span;
        uint32_t lid = st.local_id;
        DynType lt = rl->a->locals[lid].type;
        el_buf_push(out, rl_stmt_local(rl, lid, lt, DYN_NO_EXPR, span), rl->a);
        ErrStmtBuf pb; el_buf_init(&pb);
        ErrStmtBuf iu; el_buf_init(&iu);
        for (uint32_t k = 0; k < pins.count; ++k) {
          DynExprId base_low = rl_lower_expr(rl, &pb, rl_clone_expr(rl, pins.bases[k]));
          DynExprId rfield = rl_field(rl, base_low, pins.rfields[k], DYN_TYPE_REGION, span);
          uint32_t ploc = rl_new_local(rl, DYN_TYPE_RAWPTR);
          el_buf_push(&pb, rl_stmt_local(rl, ploc, DYN_TYPE_RAWPTR,
                                         rl_cast(rl, rfield, DYN_TYPE_RAWPTR, span), span), rl->a);
          DynExprId parg = rl_name(rl, ploc, DYN_TYPE_RAWPTR, span);
          el_buf_push(&pb, rl_stmt_expr(rl, rl_call(rl, rl->fn_pin, &parg, 1, DYN_TYPE_VOID, span), span), rl->a);
          DynExprId uarg = rl_name(rl, ploc, DYN_TYPE_RAWPTR, span);
          uint32_t ustmt = rl_stmt_expr(rl, rl_call(rl, rl->fn_unpin, &uarg, 1, DYN_TYPE_VOID, span), span);
          if (rl->in_defer > 0)
            el_buf_push(&iu, ustmt, rl->a);
          else
            el_buf_push(&pb, rl_stmt_defer(rl, ustmt, span), rl->a);
        }
        DynExprId rhs = rl_lower_expr(rl, &pb, st.expression);
        el_buf_push(&pb, rl_stmt_assign_local(rl, lid, rhs, span), rl->a);
        for (uint32_t u = iu.count; u > 0; --u)
          el_buf_push(&pb, iu.data[u - 1], rl->a);
        el_buf_free(&iu);
        el_buf_push(out, rl_bare_block(rl, &pb, span), rl->a);
        el_buf_free(&pb);
        bool skip = lid >= rl->skip_auto_drop_cap ? false : rl->skip_auto_drop[lid];
        if (!skip && sema_type_has_region_drop(rl->a, lt, 0)) {
          ErrStmtBuf dbuf; el_buf_init(&dbuf);
          rl_emit_destroy_place(rl, &dbuf, rl_addr(rl, rl_name(rl, lid, lt, span), span), lt, span, 0);
          if (dbuf.count) el_buf_push(out, rl_stmt_defer_block(rl, &dbuf, span), rl->a);
          el_buf_free(&dbuf);
        }
        continue;
      }
    }
    rl_lower_stmt(rl, sid, out);
  }
}

typedef struct {
  uint8_t *struct_region_field; /* 1 = has direct DYN_TYPE_REGION field */
  uint8_t *struct_region_drop;  /* 1 = sema_type_has_region_drop(struct) */
  uint8_t *enum_region_drop;    /* 1 = sema_type_has_region_drop(enum) */
  size_t struct_count, enum_count;
} RlLowerCache;

static bool rl_type_has_drop_cached(DynAstProgram *a, const RlLowerCache *c, DynType t) {
  if (t < DYN_TYPE_STRUCT_BASE) return t == DYN_TYPE_REGION;
  if (t == DYN_TYPE_REGION) return true;
  if (dyn_type_is_struct(t)) {
    size_t idx = t - DYN_TYPE_STRUCT_BASE;
    if (c && idx < c->struct_count) return c->struct_region_drop[idx] != 0;
    return sema_type_has_region_drop(a, t, 0);
  }
  if (dyn_type_is_enum(t)) {
    size_t idx = t - DYN_TYPE_ENUM_BASE;
    if (c && idx < c->enum_count) return c->enum_region_drop[idx] != 0;
    return sema_type_has_region_drop(a, t, 0);
  }
  if (dyn_type_is_array(t)) return rl_type_has_drop_cached(a, c, a->arrays[t - DYN_TYPE_ARRAY_BASE].element);
  return false;
}

static bool rl_has_region_field_cached(DynAstProgram *a, const RlLowerCache *c, DynType t) {
  if (t < DYN_TYPE_STRUCT_BASE) return false;
  t = sema_underlying_type(a, t);
  if (dyn_type_is_pointer(t)) t = sema_underlying_type(a, a->pointers[t - DYN_TYPE_POINTER_BASE].pointee);
  if (!dyn_type_is_struct(t)) return false;
  size_t idx = t - DYN_TYPE_STRUCT_BASE;
  if (c && idx < c->struct_count) return c->struct_region_field[idx] != 0;
  return rl_struct_region_field(a, t) != UINT32_MAX;
}

static bool rl_block_needs_lowering(const DynAstProgram *a, const RlLowerCache *c, uint32_t start, uint32_t count, unsigned depth);

static bool rl_expr_needs_lowering(const DynAstProgram *a, const RlLowerCache *c, DynExprId id, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 256) return false;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_REGION_CONFIG || e->kind == DYN_EXPR_ALLOC || e->kind == DYN_EXPR_TRY_ALLOC ||
      e->kind == DYN_EXPR_CLEAR || e->kind == DYN_EXPR_CLONE ||
      e->kind == DYN_EXPR_PUSH || e->kind == DYN_EXPR_POP || e->kind == DYN_EXPR_DELETE ||
      e->kind == DYN_EXPR_SWAP_DELETE ||
      e->kind == DYN_EXPR_RESERVE || e->kind == DYN_EXPR_UPSERT ||
      (e->kind == DYN_EXPR_BINARY && e->op == DYN_OP_IN))
    return true;
  if ((e->kind == DYN_EXPR_INDEX || e->kind == DYN_EXPR_SLICE) && e->left != DYN_NO_EXPR) {
    DynType bt = a->expressions[e->left].type;
    if (dyn_type_is_pointer(bt)) bt = a->pointers[bt - DYN_TYPE_POINTER_BASE].pointee;
    if (sema_dyn_array_info((DynAstProgram *)a, bt) || sema_soa_info((DynAstProgram *)a, bt) || sema_map_info((DynAstProgram *)a, bt)) return true;
  }
  if (e->kind == DYN_EXPR_FIELD && e->left != DYN_NO_EXPR && e->integer >= 3) {
    DynType bt = a->expressions[e->left].type;
    if (dyn_type_is_pointer(bt)) bt = a->pointers[bt - DYN_TYPE_POINTER_BASE].pointee;
    if (sema_soa_info((DynAstProgram *)a, bt)) return true;
  }
  if (e->kind == DYN_EXPR_CALL && e->integer < a->function_count && a->functions[e->integer].in_region)
    return true;
  if (e->kind == DYN_EXPR_INDIRECT_CALL && e->integer < a->fn_type_count && a->fn_types[e->integer].in_region)
    return true;
  if (e->kind == DYN_EXPR_FIELD && e->left != DYN_NO_EXPR &&
      rl_has_region_field_cached((DynAstProgram *)a, c, a->expressions[e->left].type))
    return true;
  if (e->left != DYN_NO_EXPR && rl_expr_needs_lowering(a, c, e->left, depth + 1)) return true;
  if (e->right != DYN_NO_EXPR && e->kind != DYN_EXPR_IF && e->kind != DYN_EXPR_CASE &&
      rl_expr_needs_lowering(a, c, e->right, depth + 1))
    return true;
  if (e->kind == DYN_EXPR_SLICE && (DynExprId)e->integer != DYN_NO_EXPR &&
      rl_expr_needs_lowering(a, c, (DynExprId)e->integer, depth + 1))
    return true;
  if (dyn_expr_has_block(e)) {
    return e->item_count && rl_block_needs_lowering(a, c, e->item_start, e->item_count, depth + 1);
  }
  if (e->item_count && e->kind != DYN_EXPR_OFFSET) {
    for (uint32_t i = 0; i < e->item_count; ++i) {
      DynExprId sub = a->items[e->item_start + i].expression;
      if (sub != DYN_NO_EXPR && rl_expr_needs_lowering(a, c, sub, depth + 1)) return true;
    }
  }
  return false;
}

static bool rl_block_needs_lowering(const DynAstProgram *a, const RlLowerCache *c, uint32_t start, uint32_t count, unsigned depth) {
  if (!count || depth > 256) return false;
  for (uint32_t i = 0; i < count; ++i) {
    const DynAstStmt *st = &a->statements[a->children[start + i]];
    if (st->kind == DYN_STMT_REGION || st->kind == DYN_STMT_IN) return true;
    if (st->kind == DYN_STMT_LOCAL && st->local_id < a->local_count &&
        rl_type_has_drop_cached((DynAstProgram *)a, c, a->locals[st->local_id].type))
      return true;
    if (st->kind == DYN_STMT_ASSIGN &&
        ((st->target != DYN_NO_EXPR && rl_type_has_drop_cached((DynAstProgram *)a, c, a->expressions[st->target].type)) ||
         (st->local_id < a->local_count && rl_type_has_drop_cached((DynAstProgram *)a, c, a->locals[st->local_id].type))))
      return true;
    if (st->kind == DYN_STMT_FOR && !st->for_range && st->target != DYN_NO_EXPR) {
      DynType bt = a->expressions[st->target].type;
      if (dyn_type_is_pointer(bt)) bt = a->pointers[bt - DYN_TYPE_POINTER_BASE].pointee;
      if (sema_dyn_array_info((DynAstProgram *)a, bt) || sema_soa_info((DynAstProgram *)a, bt) ||
          sema_map_info((DynAstProgram *)a, bt)) return true;
    }
    if ((st->expression != DYN_NO_EXPR && rl_expr_needs_lowering(a, c, st->expression, 0)) ||
        (st->target != DYN_NO_EXPR && rl_expr_needs_lowering(a, c, st->target, 0)))
      return true;
    if (st->body_count && rl_block_needs_lowering(a, c, st->body_start, st->body_count, depth + 1)) return true;
    if (st->else_count && rl_block_needs_lowering(a, c, st->else_start, st->else_count, depth + 1)) return true;
    if (st->kind == DYN_STMT_CASE && st->case_arm_count) {
      for (uint32_t j = 0; j < st->case_arm_count; ++j)
        if (a->case_arms[st->case_arm_start + j].body_count &&
            rl_block_needs_lowering(a, c, a->case_arms[st->case_arm_start + j].body_start,
                                    a->case_arms[st->case_arm_start + j].body_count, depth + 1))
          return true;
    }
  }
  return false;
}

#ifndef _WIN32
typedef struct {
  const DynAstProgram *a;
  const RlLowerCache *cache;
  uint8_t *needs;
  atomic_uint next;
} RlScanWave;
static void rl_scan_worker(void *raw, unsigned id, unsigned total) {
  (void)id; (void)total;
  RlScanWave *w = raw;
  uint32_t fn_count = (uint32_t)w->a->function_count;
  for (;;) {
    uint32_t f = atomic_fetch_add(&w->next, 32);
    if (f >= fn_count) return;
    uint32_t end = f + 32 < fn_count ? f + 32 : fn_count;
    for (; f < end; ++f) {
      const DynAstFn *fn = &w->a->functions[f];
      if (fn->foreign || fn->interface_only || fn->is_generic) continue;
      if (fn->in_region || rl_block_needs_lowering(w->a, w->cache, fn->body_start, fn->body_count, 0))
        w->needs[f] = 1;
    }
  }
}
#endif

void sema_lower_regions_all(Sema *sema, DynAstProgram *a, const DynSource *s) {
  RlLowerCache cache = {.struct_count = a->struct_count, .enum_count = a->enum_count};
  if (a->struct_count) {
    cache.struct_region_field = calloc(a->struct_count, 1);
    cache.struct_region_drop = calloc(a->struct_count, 1);
  }
  if (a->enum_count) cache.enum_region_drop = calloc(a->enum_count, 1);
  uint8_t *needs_reg = a->function_count ? calloc(a->function_count, 1) : NULL;
  if ((a->struct_count && (!cache.struct_region_field || !cache.struct_region_drop)) ||
      (a->enum_count && !cache.enum_region_drop) || (a->function_count && !needs_reg)) {
    free(needs_reg);
    free(cache.struct_region_field);
    free(cache.struct_region_drop);
    free(cache.enum_region_drop);
    a->allocation_failed = true;
    return;
  }
  const RlLowerCache *cp = &cache;
  for (size_t i = 0; i < a->struct_count; ++i) {
    DynType t = (DynType)(DYN_TYPE_STRUCT_BASE + i);
    cache.struct_region_field[i] = rl_struct_region_field(a, t) != UINT32_MAX ? 1 : 0;
    cache.struct_region_drop[i] = sema_type_has_region_drop(a, t, 0) ? 1 : 0;
  }
  for (size_t i = 0; i < a->enum_count; ++i) {
    DynType t = (DynType)(DYN_TYPE_ENUM_BASE + i);
    cache.enum_region_drop[i] = sema_type_has_region_drop(a, t, 0) ? 1 : 0;
  }
#ifndef _WIN32
  unsigned rl_workers = (!s || !s->context.work) && a->function_count >= 128 ? dyn_pool_online() : 1;
  if (rl_workers > 12) rl_workers = 12;
  if (rl_workers > 1) {
    RlScanWave wave = {.a = a, .cache = cp, .needs = needs_reg};
    atomic_init(&wave.next, 0);
    dyn_pool_run(rl_scan_worker, &wave, rl_workers);
  } else
#endif
  {
    for (uint32_t f = 0; f < a->function_count; ++f) {
      const DynAstFn *fn = &a->functions[f];
      if (fn->foreign || fn->interface_only || fn->is_generic) continue;
      if (fn->in_region || rl_block_needs_lowering(a, cp, fn->body_start, fn->body_count, 0))
        needs_reg[f] = 1;
    }
  }
  bool any_regions = false;
  for (uint32_t f = 0; f < a->function_count && !any_regions; ++f)
    if (needs_reg[f]) any_regions = true;
  for (uint32_t i = 0; i < a->fn_type_count && !any_regions; ++i)
    if (a->fn_types[i].in_region) any_regions = true;
  if (!any_regions) {
    free(needs_reg);
    free(cache.struct_region_field);
    free(cache.struct_region_drop);
    free(cache.enum_region_drop);
    return;
  }

  RegLower rl = {
      .sema = sema, .a = a, .s = s,
      .fn_init = sema_prelude_function(a, s, "dyn_region_init"),
      .fn_init_buffer = sema_prelude_function(a, s, "dyn_region_init_buffer"),
      .fn_leave = sema_prelude_function(a, s, "dyn_region_leave"),
      .fn_new = sema_prelude_function(a, s, "dyn_region_new"),
      .fn_ensure = sema_prelude_function(a, s, "dyn_region_ensure"),
      .fn_destroy = sema_prelude_function(a, s, "dyn_region_destroy"),
      .fn_pin = sema_prelude_function(a, s, "dyn_region_pin"),
      .fn_unpin = sema_prelude_function(a, s, "dyn_region_unpin"),
      .fn_alloc = sema_prelude_function(a, s, "dyn_region_alloc"),
      .fn_try_alloc = sema_prelude_function(a, s, "dyn_region_try_alloc"),
      .fn_set_zero_on_exit = sema_prelude_function(a, s, "dyn_region_set_zero_on_exit"),
      .fn_alloc_buf = sema_prelude_function(a, s, "dyn_region_alloc_buf"),
      .fn_realloc_buf = sema_prelude_function(a, s, "dyn_region_realloc_buf"),
      .fn_free_buf = sema_prelude_function(a, s, "dyn_region_free_buf"),
      .fn_clear = sema_prelude_function(a, s, "dyn_region_clear"),
      .fn_clone_bytes = sema_prelude_function(a, s, "dyn_region_clone_bytes"),
      .fn_memmove = sema_prelude_function(a, s, "dyn_region_memmove"),
      .fn_map_seed = sema_prelude_function(a, s, "dyn_region_map_seed"),
      .fn_hash_bytes = sema_prelude_function(a, s, "dyn_region_hash_bytes"),
      .fn_bytes_eq = sema_prelude_function(a, s, "dyn_region_bytes_eq"),
  };
  if (rl.fn_init == UINT32_MAX || rl.fn_alloc == UINT32_MAX) {
    free(needs_reg);
    free(cache.struct_region_field);
    free(cache.struct_region_drop);
    free(cache.enum_region_drop);
    return;
  }

  /* 1. Lower every function body that uses regions, auto-drop, auto-pin, or calls `in region`. */
  for (uint32_t f = 0; f < a->function_count && !a->allocation_failed && !rl.oom; ++f) {
    if (!needs_reg[f]) continue;
    DynAstFn *fn = &a->functions[f];
    if (!el_relocate_fn_locals(a, f)) {
      free(needs_reg);
      free(rl.skip_auto_drop);
      free(cache.struct_region_field);
      free(cache.struct_region_drop);
      free(cache.enum_region_drop);
      return;
    }
    fn = &a->functions[f];
    rl.fn_id = f;
    rl.active_depth = 0;
    if (rl.skip_auto_drop_cap) memset(rl.skip_auto_drop, 0, rl.skip_auto_drop_cap * sizeof(bool));
    /* Parameters are never auto-dropped by callee. */
    for (uint32_t p = 0; p < fn->param_count; ++p)
      rl_mark_skip_drop(&rl, a->params[fn->param_start + p].local_id);
    if (fn->in_region && fn->region_local_id != UINT32_MAX) {
      rl_mark_skip_drop(&rl, fn->region_local_id);
      rl.active[0].local_id = fn->region_local_id;
      rl.active[0].owner_local = UINT32_MAX;
      rl.active_depth = 1;
    }

    ErrStmtBuf out; el_buf_init(&out);
    rl_lower_block(&rl, fn->body_start, fn->body_count, &out);
    uint32_t nstart = 0, ncount = 0;
    rl_commit_children(&rl, &out, &nstart, &ncount);
    el_buf_free(&out);

    fn = &a->functions[f];
    fn->body_start = nstart;
    fn->body_count = ncount;
    fn->local_count = (uint32_t)a->local_count - fn->local_start;
    if (fn->is_main) {
      a->body_start = fn->body_start;
      a->body_count = fn->body_count;
    }
  }
  free(needs_reg);
  free(rl.skip_auto_drop);
  free(cache.struct_region_field);
  free(cache.struct_region_drop);
  free(cache.enum_region_drop);

  /* 2. Rewrite `in region` function signatures & function pointer types to prepend
     their hidden `DYN_TYPE_REGION` (rawptr in IR) first parameter. */
  for (uint32_t f = 0; f < a->function_count && !a->allocation_failed; ++f) {
    DynAstFn *fn = &a->functions[f];
    if (!fn->in_region || fn->foreign || fn->is_generic) continue;
    uint32_t old_start = fn->param_start;
    uint32_t old_count = fn->param_count;
    size_t need = a->param_count + old_count + 1;
    if (need > a->param_capacity) {
      size_t cap = a->param_capacity ? a->param_capacity * 2 : 32;
      while (cap < need) cap *= 2;
      DynAstParam *p = realloc(a->params, cap * sizeof(*p));
      if (!p) { a->allocation_failed = true; return; }
      a->params = p;
      a->param_capacity = cap;
    }
    uint32_t new_start = (uint32_t)a->param_count;
    a->params[a->param_count++] = (DynAstParam){
        .name = fn->region_name, .type = DYN_TYPE_REGION, .local_id = fn->region_local_id};
    for (uint32_t i = 0; i < old_count; ++i)
      a->params[a->param_count++] = a->params[old_start + i];
    fn->param_start = new_start;
    fn->param_count = old_count + 1;
  }

  for (uint32_t i = 0; i < a->fn_type_count && !a->allocation_failed; ++i) {
    DynAstFnType *ft = &a->fn_types[i];
    if (!ft->in_region) continue;
    uint32_t old_start = ft->param_start;
    uint32_t old_count = ft->param_count;
    size_t need = a->fn_type_param_count + old_count + 1;
    if (need > a->fn_type_param_capacity) {
      size_t cap = a->fn_type_param_capacity ? a->fn_type_param_capacity * 2 : 32;
      while (cap < need) cap *= 2;
      DynType *p = realloc(a->fn_type_params, cap * sizeof(*p));
      if (!p) { a->allocation_failed = true; return; }
      a->fn_type_params = p;
      a->fn_type_param_capacity = cap;
    }
    uint32_t new_start = (uint32_t)a->fn_type_param_count;
    a->fn_type_params[a->fn_type_param_count++] = DYN_TYPE_REGION;
    for (uint32_t j = 0; j < old_count; ++j)
      a->fn_type_params[a->fn_type_param_count++] = a->fn_type_params[old_start + j];
    ft->param_start = new_start;
    ft->param_count = old_count + 1;
  }
}
