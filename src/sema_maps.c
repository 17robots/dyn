#include "sema_internal.h"

/* Stage 3 lowering helpers for built-in hash maps (`map[K]V` and `map[K, hash_fn, eq_fn]V`).
   Included inside `sema_regions.inc`. */

DynExprId rl_bin(RegLower *rl, DynOperator op, DynType type,
                        DynExprId left, DynExprId right, bool wrap, DynSpan span) {
  return rl_push_expr(rl, (DynAstExpr){
      .kind = DYN_EXPR_BINARY, .op = op, .type = type, .wrap = wrap, .span = span,
      .left = left, .right = right});
}

uint32_t rl_if_stmt(RegLower *rl, DynExprId cond,
                           const ErrStmtBuf *then_buf, const ErrStmtBuf *else_buf, DynSpan span) {
  uint32_t ts = 0, tc = 0, es = 0, ec = 0;
  if (then_buf && then_buf->count) rl_commit_children(rl, then_buf, &ts, &tc);
  if (else_buf && else_buf->count) rl_commit_children(rl, else_buf, &es, &ec);
  return rl_push_stmt(rl, (DynAstStmt){
      .kind = DYN_STMT_IF, .span = span, .expression = cond,
      .target = DYN_NO_EXPR, .local_id = UINT32_MAX,
      .body_start = ts, .body_count = tc, .else_start = es, .else_count = ec});
}

static uint32_t rl_for_range_stmt(RegLower *rl, uint32_t idx_loc, DynExprId start_e, DynExprId end_e,
                                  uint32_t loop_id, const ErrStmtBuf *body_buf, DynSpan span) {
  uint32_t bs = 0, bc = 0;
  if (body_buf && body_buf->count) rl_commit_children(rl, body_buf, &bs, &bc);
  return rl_push_stmt(rl, (DynAstStmt){
      .kind = DYN_STMT_FOR, .for_range = true, .span = span,
      .target = start_e, .expression = end_e, .local_id = idx_loc,
      .loop_id = loop_id, .target_loop_id = UINT32_MAX,
      .body_start = bs, .body_count = bc});
}

static uint32_t rl_for_loop_stmt(RegLower *rl, DynExprId cond_e, uint32_t loop_id,
                                 const ErrStmtBuf *body_buf, DynSpan span) {
  uint32_t bs = 0, bc = 0;
  if (body_buf && body_buf->count) rl_commit_children(rl, body_buf, &bs, &bc);
  return rl_push_stmt(rl, (DynAstStmt){
      .kind = DYN_STMT_FOR, .for_range = false, .span = span,
      .target = DYN_NO_EXPR, .expression = cond_e, .local_id = UINT32_MAX,
      .loop_id = loop_id, .target_loop_id = UINT32_MAX,
      .body_start = bs, .body_count = bc});
}

static uint32_t rl_break_stmt(RegLower *rl, uint32_t loop_id, DynSpan span) {
  return rl_push_stmt(rl, (DynAstStmt){
      .kind = DYN_STMT_BREAK, .span = span, .expression = DYN_NO_EXPR,
      .target = DYN_NO_EXPR, .local_id = UINT32_MAX, .target_loop_id = loop_id});
}

static uint32_t rl_continue_stmt(RegLower *rl, uint32_t loop_id, DynSpan span) {
  return rl_push_stmt(rl, (DynAstStmt){
      .kind = DYN_STMT_CONTINUE, .span = span, .expression = DYN_NO_EXPR,
      .target = DYN_NO_EXPR, .local_id = UINT32_MAX, .target_loop_id = loop_id});
}

static DynExprId rl_make_slice_raw(RegLower *rl, DynExprId ptr_e, DynExprId len_e,
                                   DynType slice_t, DynSpan span) {
  return rl_push_expr(rl, (DynAstExpr){
      .kind = DYN_EXPR_SLICE, .type = slice_t, .boolean = true, .span = span,
      .left = ptr_e, .right = DYN_NO_EXPR, .integer = len_e});
}

/* Recursively hashes any default-hashable value of type `kt` using `seed_expr`. */
static DynExprId rl_hash_value(RegLower *rl, ErrStmtBuf *pre, DynType kt,
                               DynExprId val_expr, DynExprId seed_expr, DynSpan span, unsigned depth) {
  DynType ku = sema_underlying_type(rl->a, kt);
  uint32_t kloc = rl_new_local(rl, kt);
  el_buf_push(pre, rl_stmt_local(rl, kloc, kt, val_expr, span), rl->a);
  uint32_t sloc = rl_new_local(rl, DYN_TYPE_U64);
  el_buf_push(pre, rl_stmt_local(rl, sloc, DYN_TYPE_U64, seed_expr, span), rl->a);

  /* String or []u8 / []const u8: call dyn_region_hash_bytes(seed, ptr, len). */
  bool is_u8_slice = dyn_type_is_slice(ku) &&
                     sema_underlying_type(rl->a, rl->a->slices[ku - DYN_TYPE_SLICE_BASE].element) == DYN_TYPE_U8;
  if (ku == DYN_TYPE_STRING || is_u8_slice) {
    uint32_t ptr_loc = rl_new_local(rl, DYN_TYPE_RAWPTR);
    el_buf_push(pre, rl_stmt_local(rl, ptr_loc, DYN_TYPE_RAWPTR, rl_nil(rl, DYN_TYPE_RAWPTR, span), span), rl->a);
    uint32_t len_loc = rl_new_local(rl, DYN_TYPE_USIZE);
    el_buf_push(pre, rl_stmt_local(rl, len_loc, DYN_TYPE_USIZE,
                                   rl_len(rl, rl_name(rl, kloc, kt, span), span), span), rl->a);
    DynExprId cond = rl_bin(rl, DYN_OP_GT, DYN_TYPE_BOOL,
                            rl_name(rl, len_loc, DYN_TYPE_USIZE, span),
                            rl_int(rl, DYN_TYPE_USIZE, 0, span), false, span);
    ErrStmtBuf tb; el_buf_init(&tb);
    DynExprId b0 = rl_index(rl, rl_name(rl, kloc, kt, span), rl_int(rl, DYN_TYPE_USIZE, 0, span), DYN_TYPE_U8, span);
    el_buf_push(&tb, rl_stmt_assign_local(rl, ptr_loc, rl_cast(rl, rl_addr(rl, b0, span), DYN_TYPE_RAWPTR, span), span), rl->a);
    el_buf_push(pre, rl_if_stmt(rl, cond, &tb, NULL, span), rl->a);
    el_buf_free(&tb);
    DynExprId hargs[3] = {rl_name(rl, sloc, DYN_TYPE_U64, span),
                          rl_name(rl, ptr_loc, DYN_TYPE_RAWPTR, span),
                          rl_name(rl, len_loc, DYN_TYPE_USIZE, span)};
    return rl_call(rl, rl->fn_hash_bytes, hargs, 3, DYN_TYPE_U64, span);
  }

  /* Fast inline splitmix64 for 1..8 byte integers, bools, and pointers. */
  bool is_fast_int = sema_integer(rl->sema, ku) && ku != DYN_TYPE_I128 && ku != DYN_TYPE_U128;
  bool is_ptr = dyn_type_is_pointer(ku) || ku == DYN_TYPE_RAWPTR || ku == DYN_TYPE_CSTR;
  if (is_fast_int || ku == DYN_TYPE_BOOL || is_ptr) {
    uint32_t xloc = rl_new_local(rl, DYN_TYPE_U64);
    if (ku == DYN_TYPE_BOOL) {
      el_buf_push(pre, rl_stmt_local(rl, xloc, DYN_TYPE_U64, rl_int(rl, DYN_TYPE_U64, 0, span), span), rl->a);
      ErrStmtBuf tb; el_buf_init(&tb);
      el_buf_push(&tb, rl_stmt_assign_local(rl, xloc, rl_int(rl, DYN_TYPE_U64, 1, span), span), rl->a);
      el_buf_push(pre, rl_if_stmt(rl, rl_name(rl, kloc, kt, span), &tb, NULL, span), rl->a);
      el_buf_free(&tb);
    } else if (is_ptr) {
      DynExprId as_usize = rl_cast(rl, rl_name(rl, kloc, kt, span), DYN_TYPE_USIZE, span);
      el_buf_push(pre, rl_stmt_local(rl, xloc, DYN_TYPE_U64, rl_cast(rl, as_usize, DYN_TYPE_U64, span), span), rl->a);
    } else {
      el_buf_push(pre, rl_stmt_local(rl, xloc, DYN_TYPE_U64,
                                     rl_cast(rl, rl_name(rl, kloc, kt, span), DYN_TYPE_U64, span), span), rl->a);
    }
    DynExprId s1 = rl_bin(rl, DYN_OP_MUL, DYN_TYPE_U64,
                          rl_bin(rl, DYN_OP_BIT_XOR, DYN_TYPE_U64,
                                 rl_name(rl, xloc, DYN_TYPE_U64, span),
                                 rl_name(rl, sloc, DYN_TYPE_U64, span), false, span),
                          rl_int(rl, DYN_TYPE_U64, 0x9e3779b97f4a7c15ULL, span), true, span);
    el_buf_push(pre, rl_stmt_assign_local(rl, xloc, s1, span), rl->a);
    DynExprId s2 = rl_bin(rl, DYN_OP_MUL, DYN_TYPE_U64,
                          rl_bin(rl, DYN_OP_BIT_XOR, DYN_TYPE_U64,
                                 rl_name(rl, xloc, DYN_TYPE_U64, span),
                                 rl_bin(rl, DYN_OP_SHR, DYN_TYPE_U64,
                                        rl_name(rl, xloc, DYN_TYPE_U64, span),
                                        rl_int(rl, DYN_TYPE_U64, 30, span), false, span),
                                 false, span),
                          rl_int(rl, DYN_TYPE_U64, 0xbf58476d1ce4e5b9ULL, span), true, span);
    el_buf_push(pre, rl_stmt_assign_local(rl, xloc, s2, span), rl->a);
    DynExprId s3 = rl_bin(rl, DYN_OP_BIT_XOR, DYN_TYPE_U64,
                          rl_name(rl, xloc, DYN_TYPE_U64, span),
                          rl_bin(rl, DYN_OP_SHR, DYN_TYPE_U64,
                                 rl_name(rl, xloc, DYN_TYPE_U64, span),
                                 rl_int(rl, DYN_TYPE_U64, 27, span), false, span),
                          false, span);
    el_buf_push(pre, rl_stmt_assign_local(rl, xloc, s3, span), rl->a);
    return rl_name(rl, xloc, DYN_TYPE_U64, span);
  }

  /* Padded structs / arrays: hash field-by-field or element-by-element to avoid padding bytes. */
  if (depth < 32 && !sema_type_unique_bytes(rl->sema, rl->a, ku, 0)) {
    if (dyn_type_is_struct(ku)) {
      uint32_t sid = ku - DYN_TYPE_STRUCT_BASE;
      uint32_t fstart = rl->a->structs[sid].field_start;
      uint32_t fcount = rl->a->structs[sid].field_count;
      uint32_t hloc = rl_new_local(rl, DYN_TYPE_U64);
      el_buf_push(pre, rl_stmt_local(rl, hloc, DYN_TYPE_U64, rl_name(rl, sloc, DYN_TYPE_U64, span), span), rl->a);
      for (uint32_t fi = 0; fi < fcount; ++fi) {
        DynType ft = rl->a->fields[fstart + fi].type;
        DynExprId fexpr = rl_field(rl, rl_name(rl, kloc, kt, span), fi, ft, span);
        DynExprId fh = rl_hash_value(rl, pre, ft, fexpr, rl_name(rl, hloc, DYN_TYPE_U64, span), span, depth + 1);
        el_buf_push(pre, rl_stmt_assign_local(rl, hloc, fh, span), rl->a);
      }
      return rl_name(rl, hloc, DYN_TYPE_U64, span);
    }
    if (dyn_type_is_array(ku)) {
      DynAstArray ar = rl->a->arrays[ku - DYN_TYPE_ARRAY_BASE];
      uint32_t hloc = rl_new_local(rl, DYN_TYPE_U64);
      el_buf_push(pre, rl_stmt_local(rl, hloc, DYN_TYPE_U64, rl_name(rl, sloc, DYN_TYPE_U64, span), span), rl->a);
      uint32_t iloc = rl_new_local(rl, DYN_TYPE_USIZE);
      uint32_t lid = rl->a->loop_count++;
      ErrStmtBuf body; el_buf_init(&body);
      DynExprId elem_e = rl_index(rl, rl_name(rl, kloc, kt, span), rl_name(rl, iloc, DYN_TYPE_USIZE, span), ar.element, span);
      DynExprId eh = rl_hash_value(rl, &body, ar.element, elem_e, rl_name(rl, hloc, DYN_TYPE_U64, span), span, depth + 1);
      el_buf_push(&body, rl_stmt_assign_local(rl, hloc, eh, span), rl->a);
      el_buf_push(pre, rl_for_range_stmt(rl, iloc, rl_int(rl, DYN_TYPE_USIZE, 0, span),
                                         rl_int(rl, DYN_TYPE_USIZE, ar.length, span), lid, &body, span), rl->a);
      el_buf_free(&body);
      return rl_name(rl, hloc, DYN_TYPE_U64, span);
    }
  }

  /* Enums, 128-bit ints, and unique-bytes structs/arrays: hash raw bytes of kloc. */
  uint64_t ksz = sema_type_layout(rl->sema, rl->a, kt, false);
  DynExprId hargs[3] = {rl_name(rl, sloc, DYN_TYPE_U64, span),
                        rl_cast(rl, rl_addr(rl, rl_name(rl, kloc, kt, span), span), DYN_TYPE_RAWPTR, span),
                        rl_int(rl, DYN_TYPE_USIZE, ksz, span)};
  return rl_call(rl, rl->fn_hash_bytes, hargs, 3, DYN_TYPE_U64, span);
}

/* Computes keyed 64-bit hash for a map key `key_expr` (evaluated once) with `seed_expr`. */
static DynExprId rl_map_hash(RegLower *rl, ErrStmtBuf *pre, const DynAstStruct *mp,
                             DynExprId key_expr, DynExprId seed_expr, DynSpan span) {
  DynType kt = mp->key_type;
  if (mp->map_hash_fn != UINT32_MAX) {
    uint32_t kloc = rl_new_local(rl, kt);
    el_buf_push(pre, rl_stmt_local(rl, kloc, kt, key_expr, span), rl->a);
    uint32_t sloc = rl_new_local(rl, DYN_TYPE_U64);
    el_buf_push(pre, rl_stmt_local(rl, sloc, DYN_TYPE_U64, seed_expr, span), rl->a);
    DynAstFn *hf = &rl->a->functions[mp->map_hash_fn];
    if (hf->param_count == 2) {
      DynExprId args[2] = {rl_name(rl, sloc, DYN_TYPE_U64, span), rl_name(rl, kloc, kt, span)};
      return rl_call(rl, mp->map_hash_fn, args, 2, DYN_TYPE_U64, span);
    }
    DynExprId arg = rl_name(rl, kloc, kt, span);
    DynExprId raw = rl_call(rl, mp->map_hash_fn, &arg, 1, DYN_TYPE_U64, span);
    DynExprId mixed = rl_bin(rl, DYN_OP_BIT_XOR, DYN_TYPE_U64, raw, rl_name(rl, sloc, DYN_TYPE_U64, span), false, span);
    return rl_bin(rl, DYN_OP_MUL, DYN_TYPE_U64, mixed, rl_int(rl, DYN_TYPE_U64, 0x9e3779b97f4a7c15ULL, span), true, span);
  }
  return rl_hash_value(rl, pre, kt, key_expr, seed_expr, span, 0);
}

/* Recursively compares two default-hashable values of type `kt`. */
static DynExprId rl_eq_value(RegLower *rl, ErrStmtBuf *pre, DynType kt,
                             DynExprId a_expr, DynExprId b_expr, DynSpan span, unsigned depth) {
  DynType ku = sema_underlying_type(rl->a, kt);
  if (ku == DYN_TYPE_STRING || ku == DYN_TYPE_BOOL || ku == DYN_TYPE_RAWPTR || ku == DYN_TYPE_CSTR ||
      sema_integer(rl->sema, ku) || dyn_type_is_pointer(ku) || dyn_type_is_enum(ku)) {
    return rl_bin(rl, DYN_OP_EQ, DYN_TYPE_BOOL, a_expr, b_expr, false, span);
  }
  bool is_u8_slice = dyn_type_is_slice(ku) &&
                     sema_underlying_type(rl->a, rl->a->slices[ku - DYN_TYPE_SLICE_BASE].element) == DYN_TYPE_U8;
  if (is_u8_slice) {
    uint32_t aloc = rl_new_local(rl, kt), bloc = rl_new_local(rl, kt);
    el_buf_push(pre, rl_stmt_local(rl, aloc, kt, a_expr, span), rl->a);
    el_buf_push(pre, rl_stmt_local(rl, bloc, kt, b_expr, span), rl->a);
    uint32_t rloc = rl_new_local(rl, DYN_TYPE_BOOL);
    el_buf_push(pre, rl_stmt_local(rl, rloc, DYN_TYPE_BOOL, rl_bool(rl, false, span), span), rl->a);
    DynExprId len_eq = rl_bin(rl, DYN_OP_EQ, DYN_TYPE_BOOL,
                              rl_len(rl, rl_name(rl, aloc, kt, span), span),
                              rl_len(rl, rl_name(rl, bloc, kt, span), span), false, span);
    ErrStmtBuf tb; el_buf_init(&tb);
    DynExprId is_empty = rl_bin(rl, DYN_OP_EQ, DYN_TYPE_BOOL,
                                rl_len(rl, rl_name(rl, aloc, kt, span), span),
                                rl_int(rl, DYN_TYPE_USIZE, 0, span), false, span);
    ErrStmtBuf eb1, eb2; el_buf_init(&eb1); el_buf_init(&eb2);
    el_buf_push(&eb1, rl_stmt_assign_local(rl, rloc, rl_bool(rl, true, span), span), rl->a);
    DynExprId a0 = rl_index(rl, rl_name(rl, aloc, kt, span), rl_int(rl, DYN_TYPE_USIZE, 0, span), DYN_TYPE_U8, span);
    DynExprId b0 = rl_index(rl, rl_name(rl, bloc, kt, span), rl_int(rl, DYN_TYPE_USIZE, 0, span), DYN_TYPE_U8, span);
    DynExprId eargs[3] = {rl_cast(rl, rl_addr(rl, a0, span), DYN_TYPE_RAWPTR, span),
                          rl_cast(rl, rl_addr(rl, b0, span), DYN_TYPE_RAWPTR, span),
                          rl_len(rl, rl_name(rl, aloc, kt, span), span)};
    el_buf_push(&eb2, rl_stmt_assign_local(rl, rloc, rl_call(rl, rl->fn_bytes_eq, eargs, 3, DYN_TYPE_BOOL, span), span), rl->a);
    el_buf_push(&tb, rl_if_stmt(rl, is_empty, &eb1, &eb2, span), rl->a);
    el_buf_free(&eb1); el_buf_free(&eb2);
    el_buf_push(pre, rl_if_stmt(rl, len_eq, &tb, NULL, span), rl->a);
    el_buf_free(&tb);
    return rl_name(rl, rloc, DYN_TYPE_BOOL, span);
  }
  uint32_t aloc = rl_new_local(rl, kt), bloc = rl_new_local(rl, kt);
  el_buf_push(pre, rl_stmt_local(rl, aloc, kt, a_expr, span), rl->a);
  el_buf_push(pre, rl_stmt_local(rl, bloc, kt, b_expr, span), rl->a);
  if (depth < 32 && !sema_type_unique_bytes(rl->sema, rl->a, ku, 0)) {
    if (dyn_type_is_struct(ku)) {
      uint32_t sid = ku - DYN_TYPE_STRUCT_BASE;
      uint32_t fstart = rl->a->structs[sid].field_start;
      uint32_t fcount = rl->a->structs[sid].field_count;
      uint32_t rloc = rl_new_local(rl, DYN_TYPE_BOOL);
      el_buf_push(pre, rl_stmt_local(rl, rloc, DYN_TYPE_BOOL, rl_bool(rl, true, span), span), rl->a);
      for (uint32_t fi = 0; fi < fcount; ++fi) {
        DynType ft = rl->a->fields[fstart + fi].type;
        ErrStmtBuf check_b; el_buf_init(&check_b);
        DynExprId fa = rl_field(rl, rl_name(rl, aloc, kt, span), fi, ft, span);
        DynExprId fb = rl_field(rl, rl_name(rl, bloc, kt, span), fi, ft, span);
        DynExprId feq = rl_eq_value(rl, &check_b, ft, fa, fb, span, depth + 1);
        el_buf_push(&check_b, rl_stmt_assign_local(rl, rloc, feq, span), rl->a);
        el_buf_push(pre, rl_if_stmt(rl, rl_name(rl, rloc, DYN_TYPE_BOOL, span), &check_b, NULL, span), rl->a);
        el_buf_free(&check_b);
      }
      return rl_name(rl, rloc, DYN_TYPE_BOOL, span);
    }
    if (dyn_type_is_array(ku)) {
      DynAstArray ar = rl->a->arrays[ku - DYN_TYPE_ARRAY_BASE];
      uint32_t rloc = rl_new_local(rl, DYN_TYPE_BOOL);
      el_buf_push(pre, rl_stmt_local(rl, rloc, DYN_TYPE_BOOL, rl_bool(rl, true, span), span), rl->a);
      uint32_t iloc = rl_new_local(rl, DYN_TYPE_USIZE);
      uint32_t lid = rl->a->loop_count++;
      ErrStmtBuf body; el_buf_init(&body);
      DynExprId ea = rl_index(rl, rl_name(rl, aloc, kt, span), rl_name(rl, iloc, DYN_TYPE_USIZE, span), ar.element, span);
      DynExprId eb = rl_index(rl, rl_name(rl, bloc, kt, span), rl_name(rl, iloc, DYN_TYPE_USIZE, span), ar.element, span);
      DynExprId eeq = rl_eq_value(rl, &body, ar.element, ea, eb, span, depth + 1);
      ErrStmtBuf neq_b; el_buf_init(&neq_b);
      el_buf_push(&neq_b, rl_stmt_assign_local(rl, rloc, rl_bool(rl, false, span), span), rl->a);
      el_buf_push(&neq_b, rl_break_stmt(rl, lid, span), rl->a);
      DynExprId not_eq = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_UNARY, .op = DYN_OP_NOT, .type = DYN_TYPE_BOOL, .span = span, .left = eeq});
      el_buf_push(&body, rl_if_stmt(rl, not_eq, &neq_b, NULL, span), rl->a);
      el_buf_free(&neq_b);
      el_buf_push(pre, rl_for_range_stmt(rl, iloc, rl_int(rl, DYN_TYPE_USIZE, 0, span),
                                         rl_int(rl, DYN_TYPE_USIZE, ar.length, span), lid, &body, span), rl->a);
      el_buf_free(&body);
      return rl_name(rl, rloc, DYN_TYPE_BOOL, span);
    }
  }
  /* Unique-bytes struct / array. */
  uint64_t ksz = sema_type_layout(rl->sema, rl->a, kt, false);
  DynExprId eargs[3] = {rl_cast(rl, rl_addr(rl, rl_name(rl, aloc, kt, span), span), DYN_TYPE_RAWPTR, span),
                        rl_cast(rl, rl_addr(rl, rl_name(rl, bloc, kt, span), span), DYN_TYPE_RAWPTR, span),
                        rl_int(rl, DYN_TYPE_USIZE, ksz, span)};
  return rl_call(rl, rl->fn_bytes_eq, eargs, 3, DYN_TYPE_BOOL, span);
}

/* Computes key equality for map keys `a_expr` and `b_expr`. */
static DynExprId rl_map_key_eq(RegLower *rl, ErrStmtBuf *pre, const DynAstStruct *mp,
                               DynExprId a_expr, DynExprId b_expr, DynSpan span) {
  if (mp->map_eq_fn != UINT32_MAX) {
    DynExprId args[2] = {a_expr, b_expr};
    return rl_call(rl, mp->map_eq_fn, args, 2, DYN_TYPE_BOOL, span);
  }
  return rl_eq_value(rl, pre, mp->key_type, a_expr, b_expr, span, 0);
}

static DynExprId rl_map_tag(RegLower *rl, DynExprId hash_e, DynSpan span) {
  DynExprId shifted = rl_bin(rl, DYN_OP_SHR, DYN_TYPE_U64, hash_e, rl_int(rl, DYN_TYPE_U64, 57, span), false, span);
  DynExprId marked = rl_bin(rl, DYN_OP_BIT_OR, DYN_TYPE_U64, shifted, rl_int(rl, DYN_TYPE_U64, 0x80, span), false, span);
  return rl_cast(rl, marked, DYN_TYPE_U8, span);
}

/* Clones a str / []u8 / []const u8 key into `reg_expr` (the map's own region); other keys pass through. */
static DynExprId rl_map_clone_key(RegLower *rl, ErrStmtBuf *pre, DynExprId reg_expr,
                                  DynExprId key_expr, DynType kt, DynSpan span) {
  DynType ku = sema_underlying_type(rl->a, kt);
  bool is_u8_slice = dyn_type_is_slice(ku) &&
                     sema_underlying_type(rl->a, rl->a->slices[ku - DYN_TYPE_SLICE_BASE].element) == DYN_TYPE_U8;
  if (ku != DYN_TYPE_STRING && !is_u8_slice) return key_expr;

  uint32_t kloc = rl_new_local(rl, kt);
  el_buf_push(pre, rl_stmt_local(rl, kloc, kt, key_expr, span), rl->a);
  uint32_t out_loc = rl_new_local(rl, kt);
  el_buf_push(pre, rl_stmt_local(rl, out_loc, kt, DYN_NO_EXPR, span), rl->a);
  uint32_t len_loc = rl_new_local(rl, DYN_TYPE_USIZE);
  el_buf_push(pre, rl_stmt_local(rl, len_loc, DYN_TYPE_USIZE,
                                 rl_len(rl, rl_name(rl, kloc, kt, span), span), span), rl->a);
  DynExprId cond = rl_bin(rl, DYN_OP_GT, DYN_TYPE_BOOL,
                          rl_name(rl, len_loc, DYN_TYPE_USIZE, span),
                          rl_int(rl, DYN_TYPE_USIZE, 0, span), false, span);
  ErrStmtBuf tb; el_buf_init(&tb);
  DynType cu8p = sema_intern_pointer(rl->a, DYN_TYPE_U8, true);
  DynType u8p = sema_intern_pointer(rl->a, DYN_TYPE_U8, false);
  DynExprId b0 = rl_index(rl, rl_name(rl, kloc, kt, span), rl_int(rl, DYN_TYPE_USIZE, 0, span), DYN_TYPE_U8, span);
  DynExprId cargs[3] = {reg_expr, rl_cast(rl, rl_addr(rl, b0, span), cu8p, span),
                        rl_name(rl, len_loc, DYN_TYPE_USIZE, span)};
  DynExprId fresh = rl_call(rl, rl->fn_clone_bytes, cargs, 3, u8p, span);
  if (ku == DYN_TYPE_STRING) {
    DynType u8sl = sema_intern_slice(rl->a, DYN_TYPE_U8, false);
    DynExprId sl = rl_make_slice_raw(rl, fresh, rl_name(rl, len_loc, DYN_TYPE_USIZE, span), u8sl, span);
    el_buf_push(&tb, rl_stmt_assign_local(rl, out_loc, rl_cast(rl, sl, DYN_TYPE_STRING, span), span), rl->a);
  } else {
    bool is_c = rl->a->slices[ku - DYN_TYPE_SLICE_BASE].is_const;
    DynExprId fp = is_c ? rl_cast(rl, fresh, cu8p, span) : fresh;
    DynExprId sl = rl_make_slice_raw(rl, fp, rl_name(rl, len_loc, DYN_TYPE_USIZE, span), kt, span);
    el_buf_push(&tb, rl_stmt_assign_local(rl, out_loc, sl, span), rl->a);
  }
  el_buf_push(pre, rl_if_stmt(rl, cond, &tb, NULL, span), rl->a);
  el_buf_free(&tb);
  return rl_name(rl, out_loc, kt, span);
}

/* Rehashes map at `mptr_loc` (of type `*map[K]V`) to `new_cap_loc` (power of 2 >= 8). */
static void rl_map_rehash(RegLower *rl, ErrStmtBuf *pre, uint32_t mptr_loc, DynType mptr_t,
                          const DynAstStruct *mp, uint32_t new_cap_loc, DynSpan span) {
  DynType ent_t = mp->entry_type;
  DynType u8p = sema_intern_pointer(rl->a, DYN_TYPE_U8, false);
  DynType entp = sema_intern_pointer(rl->a, ent_t, false);
  DynType u8sl = sema_intern_slice(rl->a, DYN_TYPE_U8, false);
  DynType entsl = sema_intern_slice(rl->a, ent_t, false);
  uint64_t esz = sema_type_layout(rl->sema, rl->a, ent_t, false);
  uint64_t eal = sema_type_layout(rl->sema, rl->a, ent_t, true);
  if (eal == 0) eal = 1;

  /* if m.reg == nil { m.reg = active_reg } */
  {
    DynExprId c = rl_bin(rl, DYN_OP_EQ, DYN_TYPE_BOOL,
                         rl_field(rl, rl_name(rl, mptr_loc, mptr_t, span), 5, DYN_TYPE_RAWPTR, span),
                         rl_nil(rl, DYN_TYPE_RAWPTR, span), false, span);
    ErrStmtBuf tb; el_buf_init(&tb);
    el_buf_push(&tb, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, mptr_loc, mptr_t, span), 5, DYN_TYPE_RAWPTR, span),
                                           rl_active_reg(rl, span), span), rl->a);
    el_buf_push(pre, rl_if_stmt(rl, c, &tb, NULL, span), rl->a);
    el_buf_free(&tb);
  }
  /* if m.seed == 0 { m.seed = dyn_region_map_seed() } */
  {
    DynExprId c = rl_bin(rl, DYN_OP_EQ, DYN_TYPE_BOOL,
                         rl_field(rl, rl_name(rl, mptr_loc, mptr_t, span), 4, DYN_TYPE_U64, span),
                         rl_int(rl, DYN_TYPE_U64, 0, span), false, span);
    ErrStmtBuf tb; el_buf_init(&tb);
    el_buf_push(&tb, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, mptr_loc, mptr_t, span), 4, DYN_TYPE_U64, span),
                                           rl_call(rl, rl->fn_map_seed, NULL, 0, DYN_TYPE_U64, span), span), rl->a);
    el_buf_push(pre, rl_if_stmt(rl, c, &tb, NULL, span), rl->a);
    el_buf_free(&tb);
  }

  /* Allocate new_tags (zeroed) and new_entries. */
  DynExprId targs[3] = {rl_field(rl, rl_name(rl, mptr_loc, mptr_t, span), 5, DYN_TYPE_RAWPTR, span),
                        rl_name(rl, new_cap_loc, DYN_TYPE_USIZE, span), rl_int(rl, DYN_TYPE_USIZE, 1, span)};
  uint32_t nt_loc = rl_new_local(rl, u8p);
  el_buf_push(pre, rl_stmt_local(rl, nt_loc, u8p,
                                 rl_cast(rl, rl_call(rl, rl->fn_alloc_buf, targs, 3, DYN_TYPE_RAWPTR, span), u8p, span), span), rl->a);
  DynExprId ebytes = rl_bin(rl, DYN_OP_MUL, DYN_TYPE_USIZE,
                            rl_name(rl, new_cap_loc, DYN_TYPE_USIZE, span),
                            rl_int(rl, DYN_TYPE_USIZE, esz, span), false, span);
  DynExprId eargs[3] = {rl_field(rl, rl_name(rl, mptr_loc, mptr_t, span), 5, DYN_TYPE_RAWPTR, span),
                        ebytes, rl_int(rl, DYN_TYPE_USIZE, eal, span)};
  uint32_t ne_loc = rl_new_local(rl, entp);
  el_buf_push(pre, rl_stmt_local(rl, ne_loc, entp,
                                 rl_cast(rl, rl_call(rl, rl->fn_alloc_buf, eargs, 3, DYN_TYPE_RAWPTR, span), entp, span), span), rl->a);

  /* if m.cap > 0 { reinsert live entries; free old tables } */
  {
    DynExprId has_old = rl_bin(rl, DYN_OP_GT, DYN_TYPE_BOOL,
                               rl_field(rl, rl_name(rl, mptr_loc, mptr_t, span), 3, DYN_TYPE_USIZE, span),
                               rl_int(rl, DYN_TYPE_USIZE, 0, span), false, span);
    ErrStmtBuf tb; el_buf_init(&tb);
    uint32_t oc_loc = rl_new_local(rl, DYN_TYPE_USIZE);
    el_buf_push(&tb, rl_stmt_local(rl, oc_loc, DYN_TYPE_USIZE,
                                   rl_field(rl, rl_name(rl, mptr_loc, mptr_t, span), 3, DYN_TYPE_USIZE, span), span), rl->a);
    uint32_t ots_loc = rl_new_local(rl, u8sl);
    el_buf_push(&tb, rl_stmt_local(rl, ots_loc, u8sl,
                                   rl_make_slice_raw(rl, rl_field(rl, rl_name(rl, mptr_loc, mptr_t, span), 0, u8p, span),
                                                     rl_name(rl, oc_loc, DYN_TYPE_USIZE, span), u8sl, span), span), rl->a);
    uint32_t oes_loc = rl_new_local(rl, entsl);
    el_buf_push(&tb, rl_stmt_local(rl, oes_loc, entsl,
                                   rl_make_slice_raw(rl, rl_field(rl, rl_name(rl, mptr_loc, mptr_t, span), 1, entp, span),
                                                     rl_name(rl, oc_loc, DYN_TYPE_USIZE, span), entsl, span), span), rl->a);
    uint32_t nts_loc = rl_new_local(rl, u8sl);
    el_buf_push(&tb, rl_stmt_local(rl, nts_loc, u8sl,
                                   rl_make_slice_raw(rl, rl_name(rl, nt_loc, u8p, span),
                                                     rl_name(rl, new_cap_loc, DYN_TYPE_USIZE, span), u8sl, span), span), rl->a);
    uint32_t nes_loc = rl_new_local(rl, entsl);
    el_buf_push(&tb, rl_stmt_local(rl, nes_loc, entsl,
                                   rl_make_slice_raw(rl, rl_name(rl, ne_loc, entp, span),
                                                     rl_name(rl, new_cap_loc, DYN_TYPE_USIZE, span), entsl, span), span), rl->a);
    uint32_t mask_loc = rl_new_local(rl, DYN_TYPE_USIZE);
    el_buf_push(&tb, rl_stmt_local(rl, mask_loc, DYN_TYPE_USIZE,
                                   rl_bin(rl, DYN_OP_SUB, DYN_TYPE_USIZE,
                                          rl_name(rl, new_cap_loc, DYN_TYPE_USIZE, span),
                                          rl_int(rl, DYN_TYPE_USIZE, 1, span), false, span), span), rl->a);

    uint32_t i_loc = rl_new_local(rl, DYN_TYPE_USIZE);
    ErrStmtBuf lb; el_buf_init(&lb);
    uint32_t tag_loc = rl_new_local(rl, DYN_TYPE_U8);
    el_buf_push(&lb, rl_stmt_local(rl, tag_loc, DYN_TYPE_U8,
                                   rl_index(rl, rl_name(rl, ots_loc, u8sl, span),
                                            rl_name(rl, i_loc, DYN_TYPE_USIZE, span), DYN_TYPE_U8, span), span), rl->a);
    DynExprId live = rl_bin(rl, DYN_OP_NE, DYN_TYPE_BOOL,
                            rl_name(rl, tag_loc, DYN_TYPE_U8, span),
                            rl_int(rl, DYN_TYPE_U8, 0, span), false, span);
    ErrStmtBuf ib; el_buf_init(&ib);
    DynExprId old_ent = rl_index(rl, rl_name(rl, oes_loc, entsl, span),
                                 rl_name(rl, i_loc, DYN_TYPE_USIZE, span), ent_t, span);
    DynExprId old_key = rl_field(rl, old_ent, 0, mp->key_type, span);
    DynExprId h_e = rl_map_hash(rl, &ib, mp, old_key,
                                rl_field(rl, rl_name(rl, mptr_loc, mptr_t, span), 4, DYN_TYPE_U64, span), span);
    uint32_t dst_loc = rl_new_local(rl, DYN_TYPE_USIZE);
    el_buf_push(&ib, rl_stmt_local(rl, dst_loc, DYN_TYPE_USIZE,
                                   rl_bin(rl, DYN_OP_BIT_AND, DYN_TYPE_USIZE,
                                          rl_cast(rl, h_e, DYN_TYPE_USIZE, span),
                                          rl_name(rl, mask_loc, DYN_TYPE_USIZE, span), false, span), span), rl->a);
    /* for nts[dst] != 0 { dst = (dst + 1) & mask } */
    uint32_t plid = rl->a->loop_count++;
    DynExprId pcond = rl_bin(rl, DYN_OP_NE, DYN_TYPE_BOOL,
                             rl_index(rl, rl_name(rl, nts_loc, u8sl, span),
                                      rl_name(rl, dst_loc, DYN_TYPE_USIZE, span), DYN_TYPE_U8, span),
                             rl_int(rl, DYN_TYPE_U8, 0, span), false, span);
    ErrStmtBuf pb; el_buf_init(&pb);
    el_buf_push(&pb, rl_stmt_assign_local(rl, dst_loc,
                                          rl_bin(rl, DYN_OP_BIT_AND, DYN_TYPE_USIZE,
                                                 rl_bin(rl, DYN_OP_ADD, DYN_TYPE_USIZE,
                                                        rl_name(rl, dst_loc, DYN_TYPE_USIZE, span),
                                                        rl_int(rl, DYN_TYPE_USIZE, 1, span), false, span),
                                                 rl_name(rl, mask_loc, DYN_TYPE_USIZE, span), false, span), span), rl->a);
    el_buf_push(&ib, rl_for_loop_stmt(rl, pcond, plid, &pb, span), rl->a);
    el_buf_free(&pb);
    el_buf_push(&ib, rl_stmt_assign_target(rl, rl_index(rl, rl_name(rl, nts_loc, u8sl, span),
                                                        rl_name(rl, dst_loc, DYN_TYPE_USIZE, span), DYN_TYPE_U8, span),
                                           rl_name(rl, tag_loc, DYN_TYPE_U8, span), span), rl->a);
    el_buf_push(&ib, rl_stmt_assign_target(rl, rl_index(rl, rl_name(rl, nes_loc, entsl, span),
                                                        rl_name(rl, dst_loc, DYN_TYPE_USIZE, span), ent_t, span),
                                           rl_index(rl, rl_name(rl, oes_loc, entsl, span),
                                                    rl_name(rl, i_loc, DYN_TYPE_USIZE, span), ent_t, span), span), rl->a);
    el_buf_push(&lb, rl_if_stmt(rl, live, &ib, NULL, span), rl->a);
    el_buf_free(&ib);

    uint32_t flid = rl->a->loop_count++;
    el_buf_push(&tb, rl_for_range_stmt(rl, i_loc, rl_int(rl, DYN_TYPE_USIZE, 0, span),
                                       rl_name(rl, oc_loc, DYN_TYPE_USIZE, span), flid, &lb, span), rl->a);
    el_buf_free(&lb);

    /* Free old tags and old entries back to region Stream B. */
    DynExprId ft_args[3] = {rl_field(rl, rl_name(rl, mptr_loc, mptr_t, span), 5, DYN_TYPE_RAWPTR, span),
                            rl_cast(rl, rl_field(rl, rl_name(rl, mptr_loc, mptr_t, span), 0, u8p, span), DYN_TYPE_RAWPTR, span),
                            rl_name(rl, oc_loc, DYN_TYPE_USIZE, span)};
    el_buf_push(&tb, rl_stmt_expr(rl, rl_call(rl, rl->fn_free_buf, ft_args, 3, DYN_TYPE_VOID, span), span), rl->a);
    DynExprId fe_args[3] = {rl_field(rl, rl_name(rl, mptr_loc, mptr_t, span), 5, DYN_TYPE_RAWPTR, span),
                            rl_cast(rl, rl_field(rl, rl_name(rl, mptr_loc, mptr_t, span), 1, entp, span), DYN_TYPE_RAWPTR, span),
                            rl_bin(rl, DYN_OP_MUL, DYN_TYPE_USIZE,
                                   rl_name(rl, oc_loc, DYN_TYPE_USIZE, span),
                                   rl_int(rl, DYN_TYPE_USIZE, esz, span), false, span)};
    el_buf_push(&tb, rl_stmt_expr(rl, rl_call(rl, rl->fn_free_buf, fe_args, 3, DYN_TYPE_VOID, span), span), rl->a);
    el_buf_push(pre, rl_if_stmt(rl, has_old, &tb, NULL, span), rl->a);
    el_buf_free(&tb);
  }

  el_buf_push(pre, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, mptr_loc, mptr_t, span), 0, u8p, span),
                                         rl_name(rl, nt_loc, u8p, span), span), rl->a);
  el_buf_push(pre, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, mptr_loc, mptr_t, span), 1, entp, span),
                                         rl_name(rl, ne_loc, entp, span), span), rl->a);
  el_buf_push(pre, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, mptr_loc, mptr_t, span), 3, DYN_TYPE_USIZE, span),
                                         rl_name(rl, new_cap_loc, DYN_TYPE_USIZE, span), span), rl->a);
}

/* Ensures map at `mptr_loc` can hold `want_len_e` entries at <= 70% load factor. */
void rl_map_ensure_cap(RegLower *rl, ErrStmtBuf *pre, uint32_t mptr_loc, DynType mptr_t,
                              const DynAstStruct *mp, DynExprId want_len_e, DynSpan span) {
  uint32_t wloc = rl_new_local(rl, DYN_TYPE_USIZE);
  el_buf_push(pre, rl_stmt_local(rl, wloc, DYN_TYPE_USIZE, want_len_e, span), rl->a);
  DynExprId need_grow = rl_bin(rl, DYN_OP_LOGICAL_OR, DYN_TYPE_BOOL,
                               rl_bin(rl, DYN_OP_EQ, DYN_TYPE_BOOL,
                                      rl_field(rl, rl_name(rl, mptr_loc, mptr_t, span), 3, DYN_TYPE_USIZE, span),
                                      rl_int(rl, DYN_TYPE_USIZE, 0, span), false, span),
                               rl_bin(rl, DYN_OP_GT, DYN_TYPE_BOOL,
                                      rl_bin(rl, DYN_OP_MUL, DYN_TYPE_USIZE,
                                             rl_name(rl, wloc, DYN_TYPE_USIZE, span),
                                             rl_int(rl, DYN_TYPE_USIZE, 10, span), false, span),
                                      rl_bin(rl, DYN_OP_MUL, DYN_TYPE_USIZE,
                                             rl_field(rl, rl_name(rl, mptr_loc, mptr_t, span), 3, DYN_TYPE_USIZE, span),
                                             rl_int(rl, DYN_TYPE_USIZE, 7, span), false, span),
                                      false, span),
                               false, span);
  ErrStmtBuf tb; el_buf_init(&tb);
  uint32_t nc_loc = rl_new_local(rl, DYN_TYPE_USIZE);
  el_buf_push(&tb, rl_stmt_local(rl, nc_loc, DYN_TYPE_USIZE, rl_int(rl, DYN_TYPE_USIZE, 8, span), span), rl->a);
  {
    DynExprId hc = rl_bin(rl, DYN_OP_GT, DYN_TYPE_BOOL,
                          rl_field(rl, rl_name(rl, mptr_loc, mptr_t, span), 3, DYN_TYPE_USIZE, span),
                          rl_int(rl, DYN_TYPE_USIZE, 0, span), false, span);
    ErrStmtBuf hb; el_buf_init(&hb);
    el_buf_push(&hb, rl_stmt_assign_local(rl, nc_loc,
                                          rl_field(rl, rl_name(rl, mptr_loc, mptr_t, span), 3, DYN_TYPE_USIZE, span), span), rl->a);
    el_buf_push(&tb, rl_if_stmt(rl, hc, &hb, NULL, span), rl->a);
    el_buf_free(&hb);
  }
  uint32_t glid = rl->a->loop_count++;
  DynExprId gcond = rl_bin(rl, DYN_OP_LT, DYN_TYPE_BOOL,
                           rl_bin(rl, DYN_OP_MUL, DYN_TYPE_USIZE,
                                  rl_name(rl, nc_loc, DYN_TYPE_USIZE, span),
                                  rl_int(rl, DYN_TYPE_USIZE, 7, span), false, span),
                           rl_bin(rl, DYN_OP_MUL, DYN_TYPE_USIZE,
                                  rl_name(rl, wloc, DYN_TYPE_USIZE, span),
                                  rl_int(rl, DYN_TYPE_USIZE, 10, span), false, span),
                           false, span);
  ErrStmtBuf gb; el_buf_init(&gb);
  el_buf_push(&gb, rl_stmt_assign_local(rl, nc_loc,
                                        rl_bin(rl, DYN_OP_MUL, DYN_TYPE_USIZE,
                                               rl_name(rl, nc_loc, DYN_TYPE_USIZE, span),
                                               rl_int(rl, DYN_TYPE_USIZE, 2, span), false, span), span), rl->a);
  el_buf_push(&tb, rl_for_loop_stmt(rl, gcond, glid, &gb, span), rl->a);
  el_buf_free(&gb);
  rl_map_rehash(rl, &tb, mptr_loc, mptr_t, mp, nc_loc, span);
  el_buf_push(pre, rl_if_stmt(rl, need_grow, &tb, NULL, span), rl->a);
  el_buf_free(&tb);
}

/* Helper to obtain a pointer local to a map from either a map value or a *map / *const map expr. */
static uint32_t rl_map_ptr_local(RegLower *rl, ErrStmtBuf *pre, DynExprId map_e,
                                 bool is_const, DynType *out_ptr_t, DynType *out_map_t, DynSpan span) {
  DynType mt = rl->a->expressions[map_e].type;
  DynType map_t = dyn_type_is_pointer(mt) ? rl->a->pointers[mt - DYN_TYPE_POINTER_BASE].pointee : mt;
  DynType ptr_t = dyn_type_is_pointer(mt) ? mt : sema_intern_pointer(rl->a, map_t, is_const);
  DynExprId ptr_val = dyn_type_is_pointer(mt) ? map_e : rl_addr(rl, map_e, span);
  uint32_t ploc = rl_new_local(rl, ptr_t);
  el_buf_push(pre, rl_stmt_local(rl, ploc, ptr_t, ptr_val, span), rl->a);
  *out_ptr_t = ptr_t;
  *out_map_t = map_t;
  return ploc;
}

/* mode 0 = `m[k]` -> `V!`; mode 1 = `&m[k]` -> `*V!` or `*const V!`; mode 2 = `k in m` -> `bool`. */
DynExprId rl_map_lookup(RegLower *rl, ErrStmtBuf *pre, DynExprId map_e, DynExprId key_e,
                               DynType result_t, int mode, bool is_const, DynSpan span) {
  DynType ptr_t, map_t;
  uint32_t mloc = rl_map_ptr_local(rl, pre, map_e, is_const, &ptr_t, &map_t, span);
  DynAstStruct mp = rl->a->structs[map_t - DYN_TYPE_STRUCT_BASE];
  DynType key_t = mp.key_type, val_t = mp.val_type, ent_t = mp.entry_type;
  DynType u8p = sema_intern_pointer(rl->a, DYN_TYPE_U8, false);
  DynType entp = sema_intern_pointer(rl->a, ent_t, false);
  DynType u8sl = sema_intern_slice(rl->a, DYN_TYPE_U8, false);
  DynType entsl = sema_intern_slice(rl->a, ent_t, false);

  uint32_t kloc = rl_new_local(rl, key_t);
  el_buf_push(pre, rl_stmt_local(rl, kloc, key_t, key_e, span), rl->a);

  uint32_t rloc = rl_new_local(rl, result_t);
  if (mode == 2) {
    el_buf_push(pre, rl_stmt_local(rl, rloc, DYN_TYPE_BOOL, rl_bool(rl, false, span), span), rl->a);
  } else {
    uint32_t eid = result_t - DYN_TYPE_ENUM_BASE;
    uint32_t err_v = rl->a->enums[eid].variant_start + 1;
    DynExprId err_e = rl_push_expr(rl, (DynAstExpr){
        .kind = DYN_EXPR_ENUM, .type = result_t, .span = span,
        .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .integer = err_v});
    el_buf_push(pre, rl_stmt_local(rl, rloc, result_t, err_e, span), rl->a);
  }

  DynExprId has_cap = rl_bin(rl, DYN_OP_GT, DYN_TYPE_BOOL,
                             rl_field(rl, rl_name(rl, mloc, ptr_t, span), 3, DYN_TYPE_USIZE, span),
                             rl_int(rl, DYN_TYPE_USIZE, 0, span), false, span);
  ErrStmtBuf tb; el_buf_init(&tb);
  uint32_t cap_loc = rl_new_local(rl, DYN_TYPE_USIZE);
  el_buf_push(&tb, rl_stmt_local(rl, cap_loc, DYN_TYPE_USIZE,
                                 rl_field(rl, rl_name(rl, mloc, ptr_t, span), 3, DYN_TYPE_USIZE, span), span), rl->a);
  uint32_t mask_loc = rl_new_local(rl, DYN_TYPE_USIZE);
  el_buf_push(&tb, rl_stmt_local(rl, mask_loc, DYN_TYPE_USIZE,
                                 rl_bin(rl, DYN_OP_SUB, DYN_TYPE_USIZE,
                                        rl_name(rl, cap_loc, DYN_TYPE_USIZE, span),
                                        rl_int(rl, DYN_TYPE_USIZE, 1, span), false, span), span), rl->a);
  DynExprId h_e = rl_map_hash(rl, &tb, &mp, rl_name(rl, kloc, key_t, span),
                              rl_field(rl, rl_name(rl, mloc, ptr_t, span), 4, DYN_TYPE_U64, span), span);
  uint32_t hloc = rl_new_local(rl, DYN_TYPE_U64);
  el_buf_push(&tb, rl_stmt_local(rl, hloc, DYN_TYPE_U64, h_e, span), rl->a);
  uint32_t want_tag = rl_new_local(rl, DYN_TYPE_U8);
  el_buf_push(&tb, rl_stmt_local(rl, want_tag, DYN_TYPE_U8,
                                 rl_map_tag(rl, rl_name(rl, hloc, DYN_TYPE_U64, span), span), span), rl->a);
  uint32_t ts_loc = rl_new_local(rl, u8sl);
  el_buf_push(&tb, rl_stmt_local(rl, ts_loc, u8sl,
                                 rl_make_slice_raw(rl, rl_field(rl, rl_name(rl, mloc, ptr_t, span), 0, u8p, span),
                                                   rl_name(rl, cap_loc, DYN_TYPE_USIZE, span), u8sl, span), span), rl->a);
  uint32_t es_loc = rl_new_local(rl, entsl);
  el_buf_push(&tb, rl_stmt_local(rl, es_loc, entsl,
                                 rl_make_slice_raw(rl, rl_field(rl, rl_name(rl, mloc, ptr_t, span), 1, entp, span),
                                                   rl_name(rl, cap_loc, DYN_TYPE_USIZE, span), entsl, span), span), rl->a);
  uint32_t idx_loc = rl_new_local(rl, DYN_TYPE_USIZE);
  el_buf_push(&tb, rl_stmt_local(rl, idx_loc, DYN_TYPE_USIZE,
                                 rl_bin(rl, DYN_OP_BIT_AND, DYN_TYPE_USIZE,
                                        rl_cast(rl, rl_name(rl, hloc, DYN_TYPE_U64, span), DYN_TYPE_USIZE, span),
                                        rl_name(rl, mask_loc, DYN_TYPE_USIZE, span), false, span), span), rl->a);

  uint32_t plid = rl->a->loop_count++;
  ErrStmtBuf pb; el_buf_init(&pb);
  uint32_t tloc = rl_new_local(rl, DYN_TYPE_U8);
  el_buf_push(&pb, rl_stmt_local(rl, tloc, DYN_TYPE_U8,
                                 rl_index(rl, rl_name(rl, ts_loc, u8sl, span),
                                          rl_name(rl, idx_loc, DYN_TYPE_USIZE, span), DYN_TYPE_U8, span), span), rl->a);
  /* if t == 0 { break } */
  {
    ErrStmtBuf brk; el_buf_init(&brk);
    el_buf_push(&brk, rl_break_stmt(rl, plid, span), rl->a);
    el_buf_push(&pb, rl_if_stmt(rl, rl_bin(rl, DYN_OP_EQ, DYN_TYPE_BOOL,
                                           rl_name(rl, tloc, DYN_TYPE_U8, span),
                                           rl_int(rl, DYN_TYPE_U8, 0, span), false, span),
                                &brk, NULL, span), rl->a);
    el_buf_free(&brk);
  }
  /* if t == want_tag { if key_eq(...) { res = ...; break } } */
  {
    ErrStmtBuf mb; el_buf_init(&mb);
    DynExprId ent_i = rl_index(rl, rl_name(rl, es_loc, entsl, span),
                               rl_name(rl, idx_loc, DYN_TYPE_USIZE, span), ent_t, span);
    DynExprId eq_e = rl_map_key_eq(rl, &mb, &mp, rl_field(rl, ent_i, 0, key_t, span),
                                   rl_name(rl, kloc, key_t, span), span);
    ErrStmtBuf hit; el_buf_init(&hit);
    if (mode == 2) {
      el_buf_push(&hit, rl_stmt_assign_local(rl, rloc, rl_bool(rl, true, span), span), rl->a);
    } else {
      DynExprId ent_hit = rl_index(rl, rl_name(rl, es_loc, entsl, span),
                                   rl_name(rl, idx_loc, DYN_TYPE_USIZE, span), ent_t, span);
      DynExprId val_e = rl_field(rl, ent_hit, 1, val_t, span);
      DynExprId payload = val_e;
      if (mode == 1) {
        DynType want_p = rl->a->enums[result_t - DYN_TYPE_ENUM_BASE].ok_type;
        payload = rl_cast(rl, rl_addr(rl, val_e, span), want_p, span);
      }
      uint32_t ok_v = rl->a->enums[result_t - DYN_TYPE_ENUM_BASE].variant_start;
      uint32_t ok_item = (uint32_t)rl->a->item_count;
      if (el_reserve_item(rl->a))
        rl->a->items[rl->a->item_count++] = (DynAstItem){.expression = payload};
      DynExprId ok_e = rl_push_expr(rl, (DynAstExpr){
          .kind = DYN_EXPR_ENUM, .type = result_t, .boolean = true, .span = span,
          .left = DYN_NO_EXPR, .right = DYN_NO_EXPR,
          .item_start = ok_item, .item_count = 1, .integer = ok_v});
      el_buf_push(&hit, rl_stmt_assign_local(rl, rloc, ok_e, span), rl->a);
    }
    el_buf_push(&hit, rl_break_stmt(rl, plid, span), rl->a);
    el_buf_push(&mb, rl_if_stmt(rl, eq_e, &hit, NULL, span), rl->a);
    el_buf_free(&hit);
    el_buf_push(&pb, rl_if_stmt(rl, rl_bin(rl, DYN_OP_EQ, DYN_TYPE_BOOL,
                                           rl_name(rl, tloc, DYN_TYPE_U8, span),
                                           rl_name(rl, want_tag, DYN_TYPE_U8, span), false, span),
                                &mb, NULL, span), rl->a);
    el_buf_free(&mb);
  }
  el_buf_push(&pb, rl_stmt_assign_local(rl, idx_loc,
                                        rl_bin(rl, DYN_OP_BIT_AND, DYN_TYPE_USIZE,
                                               rl_bin(rl, DYN_OP_ADD, DYN_TYPE_USIZE,
                                                      rl_name(rl, idx_loc, DYN_TYPE_USIZE, span),
                                                      rl_int(rl, DYN_TYPE_USIZE, 1, span), false, span),
                                               rl_name(rl, mask_loc, DYN_TYPE_USIZE, span), false, span), span), rl->a);
  el_buf_push(&tb, rl_for_loop_stmt(rl, DYN_NO_EXPR, plid, &pb, span), rl->a);
  el_buf_free(&pb);
  el_buf_push(pre, rl_if_stmt(rl, has_cap, &tb, NULL, span), rl->a);
  el_buf_free(&tb);
  return rl_name(rl, rloc, result_t, span);
}

/* `is_upsert == false`: `m[k] = v` (overwrites existing, returns bool dummy).
   `is_upsert == true`: `#upsert(&m, k, init)` (preserves existing, returns `*V`). */
DynExprId rl_map_insert_or_upsert(RegLower *rl, ErrStmtBuf *pre, DynExprId map_e,
                                         DynExprId key_e, DynExprId val_e, bool is_upsert, DynSpan span) {
  DynType ptr_t, map_t;
  uint32_t mloc = rl_map_ptr_local(rl, pre, map_e, false, &ptr_t, &map_t, span);
  DynAstStruct mp = rl->a->structs[map_t - DYN_TYPE_STRUCT_BASE];
  DynType key_t = mp.key_type, val_t = mp.val_type, ent_t = mp.entry_type;
  DynType vptr_t = sema_intern_pointer(rl->a, val_t, false);
  DynType u8p = sema_intern_pointer(rl->a, DYN_TYPE_U8, false);
  DynType entp = sema_intern_pointer(rl->a, ent_t, false);
  DynType u8sl = sema_intern_slice(rl->a, DYN_TYPE_U8, false);
  DynType entsl = sema_intern_slice(rl->a, ent_t, false);

  uint32_t kloc = rl_new_local(rl, key_t);
  el_buf_push(pre, rl_stmt_local(rl, kloc, key_t, key_e, span), rl->a);
  uint32_t vloc = rl_new_local(rl, val_t);
  el_buf_push(pre, rl_stmt_local(rl, vloc, val_t, val_e, span), rl->a);

  DynExprId want = rl_bin(rl, DYN_OP_ADD, DYN_TYPE_USIZE,
                          rl_field(rl, rl_name(rl, mloc, ptr_t, span), 2, DYN_TYPE_USIZE, span),
                          rl_int(rl, DYN_TYPE_USIZE, 1, span), false, span);
  rl_map_ensure_cap(rl, pre, mloc, ptr_t, &mp, want, span);

  uint32_t cap_loc = rl_new_local(rl, DYN_TYPE_USIZE);
  el_buf_push(pre, rl_stmt_local(rl, cap_loc, DYN_TYPE_USIZE,
                                 rl_field(rl, rl_name(rl, mloc, ptr_t, span), 3, DYN_TYPE_USIZE, span), span), rl->a);
  uint32_t mask_loc = rl_new_local(rl, DYN_TYPE_USIZE);
  el_buf_push(pre, rl_stmt_local(rl, mask_loc, DYN_TYPE_USIZE,
                                 rl_bin(rl, DYN_OP_SUB, DYN_TYPE_USIZE,
                                        rl_name(rl, cap_loc, DYN_TYPE_USIZE, span),
                                        rl_int(rl, DYN_TYPE_USIZE, 1, span), false, span), span), rl->a);
  DynExprId h_e = rl_map_hash(rl, pre, &mp, rl_name(rl, kloc, key_t, span),
                              rl_field(rl, rl_name(rl, mloc, ptr_t, span), 4, DYN_TYPE_U64, span), span);
  uint32_t hloc = rl_new_local(rl, DYN_TYPE_U64);
  el_buf_push(pre, rl_stmt_local(rl, hloc, DYN_TYPE_U64, h_e, span), rl->a);
  uint32_t want_tag = rl_new_local(rl, DYN_TYPE_U8);
  el_buf_push(pre, rl_stmt_local(rl, want_tag, DYN_TYPE_U8,
                                 rl_map_tag(rl, rl_name(rl, hloc, DYN_TYPE_U64, span), span), span), rl->a);
  uint32_t ts_loc = rl_new_local(rl, u8sl);
  el_buf_push(pre, rl_stmt_local(rl, ts_loc, u8sl,
                                 rl_make_slice_raw(rl, rl_field(rl, rl_name(rl, mloc, ptr_t, span), 0, u8p, span),
                                                   rl_name(rl, cap_loc, DYN_TYPE_USIZE, span), u8sl, span), span), rl->a);
  uint32_t es_loc = rl_new_local(rl, entsl);
  el_buf_push(pre, rl_stmt_local(rl, es_loc, entsl,
                                 rl_make_slice_raw(rl, rl_field(rl, rl_name(rl, mloc, ptr_t, span), 1, entp, span),
                                                   rl_name(rl, cap_loc, DYN_TYPE_USIZE, span), entsl, span), span), rl->a);
  uint32_t idx_loc = rl_new_local(rl, DYN_TYPE_USIZE);
  el_buf_push(pre, rl_stmt_local(rl, idx_loc, DYN_TYPE_USIZE,
                                 rl_bin(rl, DYN_OP_BIT_AND, DYN_TYPE_USIZE,
                                        rl_cast(rl, rl_name(rl, hloc, DYN_TYPE_U64, span), DYN_TYPE_USIZE, span),
                                        rl_name(rl, mask_loc, DYN_TYPE_USIZE, span), false, span), span), rl->a);
  uint32_t out_ptr = is_upsert ? rl_new_local(rl, vptr_t) : UINT32_MAX;
  if (is_upsert)
    el_buf_push(pre, rl_stmt_local(rl, out_ptr, vptr_t, rl_nil(rl, vptr_t, span), span), rl->a);

  uint32_t plid = rl->a->loop_count++;
  ErrStmtBuf pb; el_buf_init(&pb);
  uint32_t tloc = rl_new_local(rl, DYN_TYPE_U8);
  el_buf_push(&pb, rl_stmt_local(rl, tloc, DYN_TYPE_U8,
                                 rl_index(rl, rl_name(rl, ts_loc, u8sl, span),
                                          rl_name(rl, idx_loc, DYN_TYPE_USIZE, span), DYN_TYPE_U8, span), span), rl->a);

  /* Empty slot: insert new entry! */
  {
    ErrStmtBuf ins; el_buf_init(&ins);
    DynExprId stored_k = rl_map_clone_key(rl, &ins,
                                          rl_field(rl, rl_name(rl, mloc, ptr_t, span), 5, DYN_TYPE_RAWPTR, span),
                                          rl_name(rl, kloc, key_t, span), key_t, span);
    el_buf_push(&ins, rl_stmt_assign_target(rl, rl_index(rl, rl_name(rl, ts_loc, u8sl, span),
                                                         rl_name(rl, idx_loc, DYN_TYPE_USIZE, span), DYN_TYPE_U8, span),
                                            rl_name(rl, want_tag, DYN_TYPE_U8, span), span), rl->a);
    DynExprId ent_d = rl_index(rl, rl_name(rl, es_loc, entsl, span),
                               rl_name(rl, idx_loc, DYN_TYPE_USIZE, span), ent_t, span);
    el_buf_push(&ins, rl_stmt_assign_target(rl, rl_field(rl, ent_d, 0, key_t, span), stored_k, span), rl->a);
    DynExprId ent_d2 = rl_index(rl, rl_name(rl, es_loc, entsl, span),
                                rl_name(rl, idx_loc, DYN_TYPE_USIZE, span), ent_t, span);
    el_buf_push(&ins, rl_stmt_assign_target(rl, rl_field(rl, ent_d2, 1, val_t, span),
                                            rl_name(rl, vloc, val_t, span), span), rl->a);
    el_buf_push(&ins, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, mloc, ptr_t, span), 2, DYN_TYPE_USIZE, span),
                                            rl_bin(rl, DYN_OP_ADD, DYN_TYPE_USIZE,
                                                   rl_field(rl, rl_name(rl, mloc, ptr_t, span), 2, DYN_TYPE_USIZE, span),
                                                   rl_int(rl, DYN_TYPE_USIZE, 1, span), false, span), span), rl->a);
    if (is_upsert) {
      DynExprId ent_d3 = rl_index(rl, rl_name(rl, es_loc, entsl, span),
                                  rl_name(rl, idx_loc, DYN_TYPE_USIZE, span), ent_t, span);
      el_buf_push(&ins, rl_stmt_assign_local(rl, out_ptr, rl_addr(rl, rl_field(rl, ent_d3, 1, val_t, span), span), span), rl->a);
    }
    el_buf_push(&ins, rl_break_stmt(rl, plid, span), rl->a);
    el_buf_push(&pb, rl_if_stmt(rl, rl_bin(rl, DYN_OP_EQ, DYN_TYPE_BOOL,
                                           rl_name(rl, tloc, DYN_TYPE_U8, span),
                                           rl_int(rl, DYN_TYPE_U8, 0, span), false, span),
                                &ins, NULL, span), rl->a);
    el_buf_free(&ins);
  }

  /* Matching slot: update value (for m[k] = v) or return existing pointer (for #upsert). */
  {
    ErrStmtBuf mb; el_buf_init(&mb);
    DynExprId ent_i = rl_index(rl, rl_name(rl, es_loc, entsl, span),
                               rl_name(rl, idx_loc, DYN_TYPE_USIZE, span), ent_t, span);
    DynExprId eq_e = rl_map_key_eq(rl, &mb, &mp, rl_field(rl, ent_i, 0, key_t, span),
                                   rl_name(rl, kloc, key_t, span), span);
    ErrStmtBuf hit; el_buf_init(&hit);
    if (is_upsert) {
      if (sema_type_has_region_drop(rl->a, val_t, 0))
        rl_emit_destroy_place(rl, &hit, rl_addr(rl, rl_name(rl, vloc, val_t, span), span), val_t, span, 0);
      DynExprId ent_h = rl_index(rl, rl_name(rl, es_loc, entsl, span),
                                 rl_name(rl, idx_loc, DYN_TYPE_USIZE, span), ent_t, span);
      el_buf_push(&hit, rl_stmt_assign_local(rl, out_ptr, rl_addr(rl, rl_field(rl, ent_h, 1, val_t, span), span), span), rl->a);
    } else {
      if (sema_type_has_region_drop(rl->a, val_t, 0)) {
        DynExprId ent_h0 = rl_index(rl, rl_name(rl, es_loc, entsl, span),
                                    rl_name(rl, idx_loc, DYN_TYPE_USIZE, span), ent_t, span);
        rl_emit_destroy_place(rl, &hit, rl_addr(rl, rl_field(rl, ent_h0, 1, val_t, span), span), val_t, span, 0);
      }
      DynExprId ent_h1 = rl_index(rl, rl_name(rl, es_loc, entsl, span),
                                  rl_name(rl, idx_loc, DYN_TYPE_USIZE, span), ent_t, span);
      el_buf_push(&hit, rl_stmt_assign_target(rl, rl_field(rl, ent_h1, 1, val_t, span),
                                              rl_name(rl, vloc, val_t, span), span), rl->a);
    }
    el_buf_push(&hit, rl_break_stmt(rl, plid, span), rl->a);
    el_buf_push(&mb, rl_if_stmt(rl, eq_e, &hit, NULL, span), rl->a);
    el_buf_free(&hit);
    el_buf_push(&pb, rl_if_stmt(rl, rl_bin(rl, DYN_OP_EQ, DYN_TYPE_BOOL,
                                           rl_name(rl, tloc, DYN_TYPE_U8, span),
                                           rl_name(rl, want_tag, DYN_TYPE_U8, span), false, span),
                                &mb, NULL, span), rl->a);
    el_buf_free(&mb);
  }

  el_buf_push(&pb, rl_stmt_assign_local(rl, idx_loc,
                                        rl_bin(rl, DYN_OP_BIT_AND, DYN_TYPE_USIZE,
                                               rl_bin(rl, DYN_OP_ADD, DYN_TYPE_USIZE,
                                                      rl_name(rl, idx_loc, DYN_TYPE_USIZE, span),
                                                      rl_int(rl, DYN_TYPE_USIZE, 1, span), false, span),
                                               rl_name(rl, mask_loc, DYN_TYPE_USIZE, span), false, span), span), rl->a);
  el_buf_push(pre, rl_for_loop_stmt(rl, DYN_NO_EXPR, plid, &pb, span), rl->a);
  el_buf_free(&pb);
  return is_upsert ? rl_name(rl, out_ptr, vptr_t, span) : rl_bool(rl, true, span);
}

/* `#delete(&m, k) -> bool` with backward-shift deletion (no tombstones) and value auto-release. */
DynExprId rl_map_delete(RegLower *rl, ErrStmtBuf *pre, DynExprId map_ptr_e,
                               DynExprId key_e, DynSpan span) {
  DynType ptr_t, map_t;
  uint32_t mloc = rl_map_ptr_local(rl, pre, map_ptr_e, false, &ptr_t, &map_t, span);
  DynAstStruct mp = rl->a->structs[map_t - DYN_TYPE_STRUCT_BASE];
  DynType key_t = mp.key_type, val_t = mp.val_type, ent_t = mp.entry_type;
  DynType u8p = sema_intern_pointer(rl->a, DYN_TYPE_U8, false);
  DynType entp = sema_intern_pointer(rl->a, ent_t, false);
  DynType u8sl = sema_intern_slice(rl->a, DYN_TYPE_U8, false);
  DynType entsl = sema_intern_slice(rl->a, ent_t, false);

  uint32_t kloc = rl_new_local(rl, key_t);
  el_buf_push(pre, rl_stmt_local(rl, kloc, key_t, key_e, span), rl->a);
  uint32_t rem_loc = rl_new_local(rl, DYN_TYPE_BOOL);
  el_buf_push(pre, rl_stmt_local(rl, rem_loc, DYN_TYPE_BOOL, rl_bool(rl, false, span), span), rl->a);

  DynExprId has_cap = rl_bin(rl, DYN_OP_GT, DYN_TYPE_BOOL,
                             rl_field(rl, rl_name(rl, mloc, ptr_t, span), 3, DYN_TYPE_USIZE, span),
                             rl_int(rl, DYN_TYPE_USIZE, 0, span), false, span);
  ErrStmtBuf tb; el_buf_init(&tb);
  uint32_t cap_loc = rl_new_local(rl, DYN_TYPE_USIZE);
  el_buf_push(&tb, rl_stmt_local(rl, cap_loc, DYN_TYPE_USIZE,
                                 rl_field(rl, rl_name(rl, mloc, ptr_t, span), 3, DYN_TYPE_USIZE, span), span), rl->a);
  uint32_t mask_loc = rl_new_local(rl, DYN_TYPE_USIZE);
  el_buf_push(&tb, rl_stmt_local(rl, mask_loc, DYN_TYPE_USIZE,
                                 rl_bin(rl, DYN_OP_SUB, DYN_TYPE_USIZE,
                                        rl_name(rl, cap_loc, DYN_TYPE_USIZE, span),
                                        rl_int(rl, DYN_TYPE_USIZE, 1, span), false, span), span), rl->a);
  DynExprId h_e = rl_map_hash(rl, &tb, &mp, rl_name(rl, kloc, key_t, span),
                              rl_field(rl, rl_name(rl, mloc, ptr_t, span), 4, DYN_TYPE_U64, span), span);
  uint32_t hloc = rl_new_local(rl, DYN_TYPE_U64);
  el_buf_push(&tb, rl_stmt_local(rl, hloc, DYN_TYPE_U64, h_e, span), rl->a);
  uint32_t want_tag = rl_new_local(rl, DYN_TYPE_U8);
  el_buf_push(&tb, rl_stmt_local(rl, want_tag, DYN_TYPE_U8,
                                 rl_map_tag(rl, rl_name(rl, hloc, DYN_TYPE_U64, span), span), span), rl->a);
  uint32_t ts_loc = rl_new_local(rl, u8sl);
  el_buf_push(&tb, rl_stmt_local(rl, ts_loc, u8sl,
                                 rl_make_slice_raw(rl, rl_field(rl, rl_name(rl, mloc, ptr_t, span), 0, u8p, span),
                                                   rl_name(rl, cap_loc, DYN_TYPE_USIZE, span), u8sl, span), span), rl->a);
  uint32_t es_loc = rl_new_local(rl, entsl);
  el_buf_push(&tb, rl_stmt_local(rl, es_loc, entsl,
                                 rl_make_slice_raw(rl, rl_field(rl, rl_name(rl, mloc, ptr_t, span), 1, entp, span),
                                                   rl_name(rl, cap_loc, DYN_TYPE_USIZE, span), entsl, span), span), rl->a);
  uint32_t idx_loc = rl_new_local(rl, DYN_TYPE_USIZE);
  el_buf_push(&tb, rl_stmt_local(rl, idx_loc, DYN_TYPE_USIZE,
                                 rl_bin(rl, DYN_OP_BIT_AND, DYN_TYPE_USIZE,
                                        rl_cast(rl, rl_name(rl, hloc, DYN_TYPE_U64, span), DYN_TYPE_USIZE, span),
                                        rl_name(rl, mask_loc, DYN_TYPE_USIZE, span), false, span), span), rl->a);

  uint32_t plid = rl->a->loop_count++;
  ErrStmtBuf pb; el_buf_init(&pb);
  uint32_t tloc = rl_new_local(rl, DYN_TYPE_U8);
  el_buf_push(&pb, rl_stmt_local(rl, tloc, DYN_TYPE_U8,
                                 rl_index(rl, rl_name(rl, ts_loc, u8sl, span),
                                          rl_name(rl, idx_loc, DYN_TYPE_USIZE, span), DYN_TYPE_U8, span), span), rl->a);
  {
    ErrStmtBuf brk; el_buf_init(&brk);
    el_buf_push(&brk, rl_break_stmt(rl, plid, span), rl->a);
    el_buf_push(&pb, rl_if_stmt(rl, rl_bin(rl, DYN_OP_EQ, DYN_TYPE_BOOL,
                                           rl_name(rl, tloc, DYN_TYPE_U8, span),
                                           rl_int(rl, DYN_TYPE_U8, 0, span), false, span),
                                &brk, NULL, span), rl->a);
    el_buf_free(&brk);
  }
  {
    ErrStmtBuf mb; el_buf_init(&mb);
    DynExprId ent_i = rl_index(rl, rl_name(rl, es_loc, entsl, span),
                               rl_name(rl, idx_loc, DYN_TYPE_USIZE, span), ent_t, span);
    DynExprId eq_e = rl_map_key_eq(rl, &mb, &mp, rl_field(rl, ent_i, 0, key_t, span),
                                   rl_name(rl, kloc, key_t, span), span);
    ErrStmtBuf hit; el_buf_init(&hit);
    el_buf_push(&hit, rl_stmt_assign_local(rl, rem_loc, rl_bool(rl, true, span), span), rl->a);
    if (sema_type_has_region_drop(rl->a, val_t, 0)) {
      DynExprId ent_d = rl_index(rl, rl_name(rl, es_loc, entsl, span),
                                 rl_name(rl, idx_loc, DYN_TYPE_USIZE, span), ent_t, span);
      rl_emit_destroy_place(rl, &hit, rl_addr(rl, rl_field(rl, ent_d, 1, val_t, span), span), val_t, span, 0);
    }
    /* Backward-shift deletion loop. */
    uint32_t hole_loc = rl_new_local(rl, DYN_TYPE_USIZE);
    el_buf_push(&hit, rl_stmt_local(rl, hole_loc, DYN_TYPE_USIZE, rl_name(rl, idx_loc, DYN_TYPE_USIZE, span), span), rl->a);
    uint32_t cur_loc = rl_new_local(rl, DYN_TYPE_USIZE);
    el_buf_push(&hit, rl_stmt_local(rl, cur_loc, DYN_TYPE_USIZE,
                                    rl_bin(rl, DYN_OP_BIT_AND, DYN_TYPE_USIZE,
                                           rl_bin(rl, DYN_OP_ADD, DYN_TYPE_USIZE,
                                                  rl_name(rl, idx_loc, DYN_TYPE_USIZE, span),
                                                  rl_int(rl, DYN_TYPE_USIZE, 1, span), false, span),
                                           rl_name(rl, mask_loc, DYN_TYPE_USIZE, span), false, span), span), rl->a);
    uint32_t slid = rl->a->loop_count++;
    ErrStmtBuf sb; el_buf_init(&sb);
    uint32_t ct_loc = rl_new_local(rl, DYN_TYPE_U8);
    el_buf_push(&sb, rl_stmt_local(rl, ct_loc, DYN_TYPE_U8,
                                   rl_index(rl, rl_name(rl, ts_loc, u8sl, span),
                                            rl_name(rl, cur_loc, DYN_TYPE_USIZE, span), DYN_TYPE_U8, span), span), rl->a);
    {
      ErrStmtBuf sbrk; el_buf_init(&sbrk);
      el_buf_push(&sbrk, rl_break_stmt(rl, slid, span), rl->a);
      el_buf_push(&sb, rl_if_stmt(rl, rl_bin(rl, DYN_OP_EQ, DYN_TYPE_BOOL,
                                             rl_name(rl, ct_loc, DYN_TYPE_U8, span),
                                             rl_int(rl, DYN_TYPE_U8, 0, span), false, span),
                                  &sbrk, NULL, span), rl->a);
      el_buf_free(&sbrk);
    }
    DynExprId cur_ent = rl_index(rl, rl_name(rl, es_loc, entsl, span),
                                 rl_name(rl, cur_loc, DYN_TYPE_USIZE, span), ent_t, span);
    DynExprId ch_e = rl_map_hash(rl, &sb, &mp, rl_field(rl, cur_ent, 0, key_t, span),
                                 rl_field(rl, rl_name(rl, mloc, ptr_t, span), 4, DYN_TYPE_U64, span), span);
    uint32_t ideal_loc = rl_new_local(rl, DYN_TYPE_USIZE);
    el_buf_push(&sb, rl_stmt_local(rl, ideal_loc, DYN_TYPE_USIZE,
                                   rl_bin(rl, DYN_OP_BIT_AND, DYN_TYPE_USIZE,
                                          rl_cast(rl, ch_e, DYN_TYPE_USIZE, span),
                                          rl_name(rl, mask_loc, DYN_TYPE_USIZE, span), false, span), span), rl->a);
    /* if ((hole - ideal) & mask) < ((cur - ideal) & mask) { move cur -> hole; hole = cur } */
    DynExprId d_hole = rl_bin(rl, DYN_OP_BIT_AND, DYN_TYPE_USIZE,
                              rl_bin(rl, DYN_OP_SUB, DYN_TYPE_USIZE,
                                     rl_name(rl, hole_loc, DYN_TYPE_USIZE, span),
                                     rl_name(rl, ideal_loc, DYN_TYPE_USIZE, span), true, span),
                              rl_name(rl, mask_loc, DYN_TYPE_USIZE, span), false, span);
    DynExprId d_cur = rl_bin(rl, DYN_OP_BIT_AND, DYN_TYPE_USIZE,
                             rl_bin(rl, DYN_OP_SUB, DYN_TYPE_USIZE,
                                    rl_name(rl, cur_loc, DYN_TYPE_USIZE, span),
                                    rl_name(rl, ideal_loc, DYN_TYPE_USIZE, span), true, span),
                             rl_name(rl, mask_loc, DYN_TYPE_USIZE, span), false, span);
    ErrStmtBuf mv; el_buf_init(&mv);
    el_buf_push(&mv, rl_stmt_assign_target(rl, rl_index(rl, rl_name(rl, ts_loc, u8sl, span),
                                                        rl_name(rl, hole_loc, DYN_TYPE_USIZE, span), DYN_TYPE_U8, span),
                                           rl_name(rl, ct_loc, DYN_TYPE_U8, span), span), rl->a);
    el_buf_push(&mv, rl_stmt_assign_target(rl, rl_index(rl, rl_name(rl, es_loc, entsl, span),
                                                        rl_name(rl, hole_loc, DYN_TYPE_USIZE, span), ent_t, span),
                                           rl_index(rl, rl_name(rl, es_loc, entsl, span),
                                                    rl_name(rl, cur_loc, DYN_TYPE_USIZE, span), ent_t, span), span), rl->a);
    el_buf_push(&mv, rl_stmt_assign_local(rl, hole_loc, rl_name(rl, cur_loc, DYN_TYPE_USIZE, span), span), rl->a);
    el_buf_push(&sb, rl_if_stmt(rl, rl_bin(rl, DYN_OP_LT, DYN_TYPE_BOOL, d_hole, d_cur, false, span), &mv, NULL, span), rl->a);
    el_buf_free(&mv);
    el_buf_push(&sb, rl_stmt_assign_local(rl, cur_loc,
                                          rl_bin(rl, DYN_OP_BIT_AND, DYN_TYPE_USIZE,
                                                 rl_bin(rl, DYN_OP_ADD, DYN_TYPE_USIZE,
                                                        rl_name(rl, cur_loc, DYN_TYPE_USIZE, span),
                                                        rl_int(rl, DYN_TYPE_USIZE, 1, span), false, span),
                                                 rl_name(rl, mask_loc, DYN_TYPE_USIZE, span), false, span), span), rl->a);
    el_buf_push(&hit, rl_for_loop_stmt(rl, DYN_NO_EXPR, slid, &sb, span), rl->a);
    el_buf_free(&sb);

    /* Clear final hole and decrement len. */
    el_buf_push(&hit, rl_stmt_assign_target(rl, rl_index(rl, rl_name(rl, ts_loc, u8sl, span),
                                                         rl_name(rl, hole_loc, DYN_TYPE_USIZE, span), DYN_TYPE_U8, span),
                                            rl_int(rl, DYN_TYPE_U8, 0, span), span), rl->a);
    uint32_t zent = rl_new_local(rl, ent_t);
    el_buf_push(&hit, rl_stmt_local(rl, zent, ent_t, DYN_NO_EXPR, span), rl->a);
    el_buf_push(&hit, rl_stmt_assign_target(rl, rl_index(rl, rl_name(rl, es_loc, entsl, span),
                                                         rl_name(rl, hole_loc, DYN_TYPE_USIZE, span), ent_t, span),
                                            rl_name(rl, zent, ent_t, span), span), rl->a);
    el_buf_push(&hit, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, mloc, ptr_t, span), 2, DYN_TYPE_USIZE, span),
                                            rl_bin(rl, DYN_OP_SUB, DYN_TYPE_USIZE,
                                                   rl_field(rl, rl_name(rl, mloc, ptr_t, span), 2, DYN_TYPE_USIZE, span),
                                                   rl_int(rl, DYN_TYPE_USIZE, 1, span), false, span), span), rl->a);
    el_buf_push(&hit, rl_break_stmt(rl, plid, span), rl->a);

    el_buf_push(&mb, rl_if_stmt(rl, eq_e, &hit, NULL, span), rl->a);
    el_buf_free(&hit);
    el_buf_push(&pb, rl_if_stmt(rl, rl_bin(rl, DYN_OP_EQ, DYN_TYPE_BOOL,
                                           rl_name(rl, tloc, DYN_TYPE_U8, span),
                                           rl_name(rl, want_tag, DYN_TYPE_U8, span), false, span),
                                &mb, NULL, span), rl->a);
    el_buf_free(&mb);
  }
  el_buf_push(&pb, rl_stmt_assign_local(rl, idx_loc,
                                        rl_bin(rl, DYN_OP_BIT_AND, DYN_TYPE_USIZE,
                                               rl_bin(rl, DYN_OP_ADD, DYN_TYPE_USIZE,
                                                      rl_name(rl, idx_loc, DYN_TYPE_USIZE, span),
                                                      rl_int(rl, DYN_TYPE_USIZE, 1, span), false, span),
                                               rl_name(rl, mask_loc, DYN_TYPE_USIZE, span), false, span), span), rl->a);
  el_buf_push(&tb, rl_for_loop_stmt(rl, DYN_NO_EXPR, plid, &pb, span), rl->a);
  el_buf_free(&pb);
  el_buf_push(pre, rl_if_stmt(rl, has_cap, &tb, NULL, span), rl->a);
  el_buf_free(&tb);
  return rl_name(rl, rem_loc, DYN_TYPE_BOOL, span);
}

/* Destroys all live values in a `map[K]V` when `sema_type_has_region_drop(V)`. */
void rl_map_destroy(RegLower *rl, ErrStmtBuf *out, DynExprId ptr_expr,
                           const DynAstStruct *mp, DynSpan span, unsigned depth) {
  if (!sema_type_has_region_drop(rl->a, mp->val_type, 0)) return;
  DynType ptr_t = rl->a->expressions[ptr_expr].type;
  DynType val_t = mp->val_type, ent_t = mp->entry_type;
  DynType u8p = sema_intern_pointer(rl->a, DYN_TYPE_U8, false);
  DynType entp = sema_intern_pointer(rl->a, ent_t, false);
  DynType u8sl = sema_intern_slice(rl->a, DYN_TYPE_U8, false);
  DynType entsl = sema_intern_slice(rl->a, ent_t, false);

  uint32_t mloc = rl_new_local(rl, ptr_t);
  el_buf_push(out, rl_stmt_local(rl, mloc, ptr_t, ptr_expr, span), rl->a);
  DynExprId has_cap = rl_bin(rl, DYN_OP_GT, DYN_TYPE_BOOL,
                             rl_field(rl, rl_name(rl, mloc, ptr_t, span), 3, DYN_TYPE_USIZE, span),
                             rl_int(rl, DYN_TYPE_USIZE, 0, span), false, span);
  ErrStmtBuf tb; el_buf_init(&tb);
  uint32_t cap_loc = rl_new_local(rl, DYN_TYPE_USIZE);
  el_buf_push(&tb, rl_stmt_local(rl, cap_loc, DYN_TYPE_USIZE,
                                 rl_field(rl, rl_name(rl, mloc, ptr_t, span), 3, DYN_TYPE_USIZE, span), span), rl->a);
  uint32_t ts_loc = rl_new_local(rl, u8sl);
  el_buf_push(&tb, rl_stmt_local(rl, ts_loc, u8sl,
                                 rl_make_slice_raw(rl, rl_field(rl, rl_name(rl, mloc, ptr_t, span), 0, u8p, span),
                                                   rl_name(rl, cap_loc, DYN_TYPE_USIZE, span), u8sl, span), span), rl->a);
  uint32_t es_loc = rl_new_local(rl, entsl);
  el_buf_push(&tb, rl_stmt_local(rl, es_loc, entsl,
                                 rl_make_slice_raw(rl, rl_field(rl, rl_name(rl, mloc, ptr_t, span), 1, entp, span),
                                                   rl_name(rl, cap_loc, DYN_TYPE_USIZE, span), entsl, span), span), rl->a);
  uint32_t i_loc = rl_new_local(rl, DYN_TYPE_USIZE);
  ErrStmtBuf lb; el_buf_init(&lb);
  DynExprId live = rl_bin(rl, DYN_OP_NE, DYN_TYPE_BOOL,
                          rl_index(rl, rl_name(rl, ts_loc, u8sl, span),
                                   rl_name(rl, i_loc, DYN_TYPE_USIZE, span), DYN_TYPE_U8, span),
                          rl_int(rl, DYN_TYPE_U8, 0, span), false, span);
  ErrStmtBuf db; el_buf_init(&db);
  DynExprId ent_i = rl_index(rl, rl_name(rl, es_loc, entsl, span),
                             rl_name(rl, i_loc, DYN_TYPE_USIZE, span), ent_t, span);
  rl_emit_destroy_place(rl, &db, rl_addr(rl, rl_field(rl, ent_i, 1, val_t, span), span), val_t, span, depth + 1);
  el_buf_push(&lb, rl_if_stmt(rl, live, &db, NULL, span), rl->a);
  el_buf_free(&db);
  uint32_t flid = rl->a->loop_count++;
  el_buf_push(&tb, rl_for_range_stmt(rl, i_loc, rl_int(rl, DYN_TYPE_USIZE, 0, span),
                                     rl_name(rl, cap_loc, DYN_TYPE_USIZE, span), flid, &lb, span), rl->a);
  el_buf_free(&lb);
  el_buf_push(out, rl_if_stmt(rl, has_cap, &tb, NULL, span), rl->a);
  el_buf_free(&tb);
}

/* `#clear(&m)` on `*map[K]V`. */
DynExprId rl_map_clear(RegLower *rl, ErrStmtBuf *pre, DynExprId map_ptr_e, DynSpan span) {
  DynType ptr_t, map_t;
  uint32_t mloc = rl_map_ptr_local(rl, pre, map_ptr_e, false, &ptr_t, &map_t, span);
  DynAstStruct mp = rl->a->structs[map_t - DYN_TYPE_STRUCT_BASE];
  DynType u8p = sema_intern_pointer(rl->a, DYN_TYPE_U8, false);
  DynType u8sl = sema_intern_slice(rl->a, DYN_TYPE_U8, false);
  if (sema_type_has_region_drop(rl->a, mp.val_type, 0))
    rl_map_destroy(rl, pre, rl_name(rl, mloc, ptr_t, span), &mp, span, 0);
  DynExprId has_cap = rl_bin(rl, DYN_OP_GT, DYN_TYPE_BOOL,
                             rl_field(rl, rl_name(rl, mloc, ptr_t, span), 3, DYN_TYPE_USIZE, span),
                             rl_int(rl, DYN_TYPE_USIZE, 0, span), false, span);
  ErrStmtBuf tb; el_buf_init(&tb);
  uint32_t cap_loc = rl_new_local(rl, DYN_TYPE_USIZE);
  el_buf_push(&tb, rl_stmt_local(rl, cap_loc, DYN_TYPE_USIZE,
                                 rl_field(rl, rl_name(rl, mloc, ptr_t, span), 3, DYN_TYPE_USIZE, span), span), rl->a);
  uint32_t ts_loc = rl_new_local(rl, u8sl);
  el_buf_push(&tb, rl_stmt_local(rl, ts_loc, u8sl,
                                 rl_make_slice_raw(rl, rl_field(rl, rl_name(rl, mloc, ptr_t, span), 0, u8p, span),
                                                   rl_name(rl, cap_loc, DYN_TYPE_USIZE, span), u8sl, span), span), rl->a);
  uint32_t i_loc = rl_new_local(rl, DYN_TYPE_USIZE);
  ErrStmtBuf lb; el_buf_init(&lb);
  el_buf_push(&lb, rl_stmt_assign_target(rl, rl_index(rl, rl_name(rl, ts_loc, u8sl, span),
                                                      rl_name(rl, i_loc, DYN_TYPE_USIZE, span), DYN_TYPE_U8, span),
                                         rl_int(rl, DYN_TYPE_U8, 0, span), span), rl->a);
  uint32_t flid = rl->a->loop_count++;
  el_buf_push(&tb, rl_for_range_stmt(rl, i_loc, rl_int(rl, DYN_TYPE_USIZE, 0, span),
                                     rl_name(rl, cap_loc, DYN_TYPE_USIZE, span), flid, &lb, span), rl->a);
  el_buf_free(&lb);
  el_buf_push(pre, rl_if_stmt(rl, has_cap, &tb, NULL, span), rl->a);
  el_buf_free(&tb);
  el_buf_push(pre, rl_stmt_assign_target(rl, rl_field(rl, rl_name(rl, mloc, ptr_t, span), 2, DYN_TYPE_USIZE, span),
                                         rl_int(rl, DYN_TYPE_USIZE, 0, span), span), rl->a);
  return rl_bool(rl, true, span);
}

/* `#clone(&m)` on `*map[K]V` or `*const map[K]V` -> fresh `map[K]V` in active region. */
DynExprId rl_map_clone(RegLower *rl, ErrStmtBuf *pre, DynExprId src_ptr_e,
                              DynType map_t, DynSpan span) {
  DynType src_pt = rl->a->expressions[src_ptr_e].type;
  DynAstStruct mp = rl->a->structs[map_t - DYN_TYPE_STRUCT_BASE];
  DynType key_t = mp.key_type, val_t = mp.val_type, ent_t = mp.entry_type;
  DynType u8p = sema_intern_pointer(rl->a, DYN_TYPE_U8, false);
  DynType entp = sema_intern_pointer(rl->a, ent_t, false);
  DynType u8sl = sema_intern_slice(rl->a, DYN_TYPE_U8, false);
  DynType entsl = sema_intern_slice(rl->a, ent_t, false);

  uint32_t sloc = rl_new_local(rl, src_pt);
  el_buf_push(pre, rl_stmt_local(rl, sloc, src_pt, src_ptr_e, span), rl->a);
  uint32_t out_loc = rl_new_local(rl, map_t);
  el_buf_push(pre, rl_stmt_local(rl, out_loc, map_t, DYN_NO_EXPR, span), rl->a);

  DynExprId has_items = rl_bin(rl, DYN_OP_GT, DYN_TYPE_BOOL,
                               rl_field(rl, rl_name(rl, sloc, src_pt, span), 2, DYN_TYPE_USIZE, span),
                               rl_int(rl, DYN_TYPE_USIZE, 0, span), false, span);
  ErrStmtBuf tb; el_buf_init(&tb);
  DynType out_pt = sema_intern_pointer(rl->a, map_t, false);
  uint32_t op_loc = rl_new_local(rl, out_pt);
  el_buf_push(&tb, rl_stmt_local(rl, op_loc, out_pt, rl_addr(rl, rl_name(rl, out_loc, map_t, span), span), span), rl->a);
  rl_map_ensure_cap(rl, &tb, op_loc, out_pt, &mp,
                    rl_field(rl, rl_name(rl, sloc, src_pt, span), 2, DYN_TYPE_USIZE, span), span);

  uint32_t scap = rl_new_local(rl, DYN_TYPE_USIZE);
  el_buf_push(&tb, rl_stmt_local(rl, scap, DYN_TYPE_USIZE,
                                 rl_field(rl, rl_name(rl, sloc, src_pt, span), 3, DYN_TYPE_USIZE, span), span), rl->a);
  uint32_t sts = rl_new_local(rl, u8sl);
  el_buf_push(&tb, rl_stmt_local(rl, sts, u8sl,
                                 rl_make_slice_raw(rl, rl_field(rl, rl_name(rl, sloc, src_pt, span), 0, u8p, span),
                                                   rl_name(rl, scap, DYN_TYPE_USIZE, span), u8sl, span), span), rl->a);
  uint32_t ses = rl_new_local(rl, entsl);
  el_buf_push(&tb, rl_stmt_local(rl, ses, entsl,
                                 rl_make_slice_raw(rl, rl_field(rl, rl_name(rl, sloc, src_pt, span), 1, entp, span),
                                                   rl_name(rl, scap, DYN_TYPE_USIZE, span), entsl, span), span), rl->a);
  uint32_t i_loc = rl_new_local(rl, DYN_TYPE_USIZE);
  ErrStmtBuf lb; el_buf_init(&lb);
  DynExprId live = rl_bin(rl, DYN_OP_NE, DYN_TYPE_BOOL,
                          rl_index(rl, rl_name(rl, sts, u8sl, span),
                                   rl_name(rl, i_loc, DYN_TYPE_USIZE, span), DYN_TYPE_U8, span),
                          rl_int(rl, DYN_TYPE_U8, 0, span), false, span);
  ErrStmtBuf cb; el_buf_init(&cb);
  DynExprId se_k = rl_field(rl, rl_index(rl, rl_name(rl, ses, entsl, span),
                                         rl_name(rl, i_loc, DYN_TYPE_USIZE, span), ent_t, span), 0, key_t, span);
  DynExprId se_v = rl_field(rl, rl_index(rl, rl_name(rl, ses, entsl, span),
                                         rl_name(rl, i_loc, DYN_TYPE_USIZE, span), ent_t, span), 1, val_t, span);
  DynExprId cv = rl_emit_clone_value(rl, &cb, se_v, val_t, span, 0);
  (void)rl_map_insert_or_upsert(rl, &cb, rl_name(rl, op_loc, out_pt, span), se_k, cv, false, span);
  el_buf_push(&lb, rl_if_stmt(rl, live, &cb, NULL, span), rl->a);
  el_buf_free(&cb);
  uint32_t flid = rl->a->loop_count++;
  el_buf_push(&tb, rl_for_range_stmt(rl, i_loc, rl_int(rl, DYN_TYPE_USIZE, 0, span),
                                     rl_name(rl, scap, DYN_TYPE_USIZE, span), flid, &lb, span), rl->a);
  el_buf_free(&lb);
  el_buf_push(pre, rl_if_stmt(rl, has_items, &tb, NULL, span), rl->a);
  el_buf_free(&tb);
  return rl_name(rl, out_loc, map_t, span);
}

/* Lowers `for k in m`, `for k, v in m`, and `for k, *v in m` into a range loop over `0..m.cap`. */
void rl_map_for(RegLower *rl, uint32_t stmt_id, ErrStmtBuf *dst) {
  DynAstStmt st = rl->a->statements[stmt_id];
  DynSpan span = st.span;
  DynExprId map_e = rl_lower_expr(rl, dst, st.target);
  DynType mt = rl->a->expressions[map_e].type;
  bool is_const = (dyn_type_is_pointer(mt) && rl->a->pointers[mt - DYN_TYPE_POINTER_BASE].is_const) ||
                  sema_lvalue_const(rl->a, map_e);
  DynType ptr_t, map_t;
  uint32_t mloc = rl_map_ptr_local(rl, dst, map_e, is_const, &ptr_t, &map_t, span);
  DynAstStruct mp = rl->a->structs[map_t - DYN_TYPE_STRUCT_BASE];
  DynType key_t = mp.key_type, val_t = mp.val_type, ent_t = mp.entry_type;
  DynType u8p = sema_intern_pointer(rl->a, DYN_TYPE_U8, false);
  DynType entp = sema_intern_pointer(rl->a, ent_t, false);
  DynType u8sl = sema_intern_slice(rl->a, DYN_TYPE_U8, false);
  DynType entsl = sema_intern_slice(rl->a, ent_t, false);

  DynExprId has_cap = rl_bin(rl, DYN_OP_GT, DYN_TYPE_BOOL,
                             rl_field(rl, rl_name(rl, mloc, ptr_t, span), 3, DYN_TYPE_USIZE, span),
                             rl_int(rl, DYN_TYPE_USIZE, 0, span), false, span);
  ErrStmtBuf tb; el_buf_init(&tb);
  uint32_t cap_loc = rl_new_local(rl, DYN_TYPE_USIZE);
  el_buf_push(&tb, rl_stmt_local(rl, cap_loc, DYN_TYPE_USIZE,
                                 rl_field(rl, rl_name(rl, mloc, ptr_t, span), 3, DYN_TYPE_USIZE, span), span), rl->a);
  uint32_t ts_loc = rl_new_local(rl, u8sl);
  el_buf_push(&tb, rl_stmt_local(rl, ts_loc, u8sl,
                                 rl_make_slice_raw(rl, rl_field(rl, rl_name(rl, mloc, ptr_t, span), 0, u8p, span),
                                                   rl_name(rl, cap_loc, DYN_TYPE_USIZE, span), u8sl, span), span), rl->a);
  uint32_t es_loc = rl_new_local(rl, entsl);
  el_buf_push(&tb, rl_stmt_local(rl, es_loc, entsl,
                                 rl_make_slice_raw(rl, rl_field(rl, rl_name(rl, mloc, ptr_t, span), 1, entp, span),
                                                   rl_name(rl, cap_loc, DYN_TYPE_USIZE, span), entsl, span), span), rl->a);
  uint32_t slot_loc = rl_new_local(rl, DYN_TYPE_USIZE);
  ErrStmtBuf lb; el_buf_init(&lb);
  /* if ts[slot] == 0 { continue } */
  {
    ErrStmtBuf cont; el_buf_init(&cont);
    el_buf_push(&cont, rl_continue_stmt(rl, st.loop_id, span), rl->a);
    el_buf_push(&lb, rl_if_stmt(rl, rl_bin(rl, DYN_OP_EQ, DYN_TYPE_BOOL,
                                           rl_index(rl, rl_name(rl, ts_loc, u8sl, span),
                                                    rl_name(rl, slot_loc, DYN_TYPE_USIZE, span), DYN_TYPE_U8, span),
                                           rl_int(rl, DYN_TYPE_U8, 0, span), false, span),
                                &cont, NULL, span), rl->a);
    el_buf_free(&cont);
  }
  /* Bind key local (`st.local_id`) and optional value local (`st.local_id + 1`). */
  DynExprId ent_s = rl_index(rl, rl_name(rl, es_loc, entsl, span),
                             rl_name(rl, slot_loc, DYN_TYPE_USIZE, span), ent_t, span);
  rl_mark_skip_drop(rl, st.local_id);
  el_buf_push(&lb, rl_stmt_local(rl, st.local_id, key_t, rl_field(rl, ent_s, 0, key_t, span), span), rl->a);
  if (st.for_index) {
    uint32_t v_lid = st.local_id + 1;
    DynType vbind_t = rl->a->locals[v_lid].type;
    rl_mark_skip_drop(rl, v_lid);
    DynExprId ent_s2 = rl_index(rl, rl_name(rl, es_loc, entsl, span),
                                rl_name(rl, slot_loc, DYN_TYPE_USIZE, span), ent_t, span);
    DynExprId val_e = rl_field(rl, ent_s2, 1, val_t, span);
    if (st.for_pointer)
      val_e = rl_cast(rl, rl_addr(rl, val_e, span), vbind_t, span);
    el_buf_push(&lb, rl_stmt_local(rl, v_lid, vbind_t, val_e, span), rl->a);
  }
  rl_lower_block(rl, st.body_start, st.body_count, &lb);
  el_buf_push(&tb, rl_for_range_stmt(rl, slot_loc, rl_int(rl, DYN_TYPE_USIZE, 0, span),
                                     rl_name(rl, cap_loc, DYN_TYPE_USIZE, span), st.loop_id, &lb, span), rl->a);
  el_buf_free(&lb);
  el_buf_push(dst, rl_if_stmt(rl, has_cap, &tb, NULL, span), rl->a);
  el_buf_free(&tb);
}
