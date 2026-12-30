#include "sema_internal.h"

/* Lowering pass for Phase 3 error handling (T!E, A | B, try, catch, fail,
   errdefer). Runs at the end of sema_check_function before fn->local_count
   is finalized, rewriting all Phase 3 constructs into standard Dyn AST
   (payload enums, case, if, defer, return, locals) so all backends work
   unchanged. */


void el_buf_init(ErrStmtBuf *b) {
  b->data = b->stack;
  b->count = 0;
  b->cap = 16;
}
void el_buf_free(ErrStmtBuf *b) {
  if (b->data != b->stack) free(b->data);
}
bool el_buf_push(ErrStmtBuf *b, uint32_t stmt_id, DynAstProgram *a) {
  if (b->count == b->cap) {
    uint32_t next = b->cap * 2;
    uint32_t *grown = malloc(next * sizeof(*grown));
    if (!grown) { a->allocation_failed = true; return false; }
    memcpy(grown, b->data, b->count * sizeof(*grown));
    if (b->data != b->stack) free(b->data);
    b->data = grown;
    b->cap = next;
  }
  b->data[b->count++] = stmt_id;
  return true;
}

typedef struct {
  uint32_t val_local;
  DynType out_t;
  uint32_t loop_id;
} ElYieldTarget;

typedef struct {
  DynAstProgram *a;
  uint32_t fn_id;
  DynType fn_ret;
  bool fn_fallible;
  bool fn_is_fallible_main;
  DynType fn_ok;
  DynType fn_err;
  uint32_t failed_local;
  bool instrument_race;
  bool in_addr;
  uint32_t race_read_fn;
  uint32_t race_write_fn;
  uint32_t race_sync_fn;
  uint32_t str_eq_fn;
  uint8_t *scan_memo;
  uint32_t scan_len;
  ElYieldTarget yield_stack[32];
  uint32_t yield_depth;
  bool oom;
} ErrLower;

bool el_reserve_stmt(DynAstProgram *a) {
  if (a->statement_count < a->statement_capacity) return true;
  size_t c = a->statement_capacity ? a->statement_capacity * 2 : 32;
  void *p = realloc(a->statements, c * sizeof(*a->statements));
  if (!p) { a->allocation_failed = true; return false; }
  a->statements = p;
  a->statement_capacity = c;
  return true;
}
bool el_reserve_children(DynAstProgram *a, size_t extra) {
  if (a->child_count + extra <= a->child_capacity) return true;
  size_t c = a->child_capacity ? a->child_capacity * 2 : 32;
  while (c < a->child_count + extra) c *= 2;
  void *p = realloc(a->children, c * sizeof(*a->children));
  if (!p) { a->allocation_failed = true; return false; }
  a->children = p;
  a->child_capacity = c;
  return true;
}
static bool el_reserve_arms(DynAstProgram *a, size_t extra) {
  if (a->case_arm_count + extra <= a->case_arm_capacity) return true;
  size_t c = a->case_arm_capacity ? a->case_arm_capacity * 2 : 16;
  while (c < a->case_arm_count + extra) c *= 2;
  void *p = realloc(a->case_arms, c * sizeof(*a->case_arms));
  if (!p) { a->allocation_failed = true; return false; }
  a->case_arms = p;
  a->case_arm_capacity = c;
  return true;
}
static bool el_reserve_patterns(DynAstProgram *a, size_t extra) {
  if (a->pattern_count + extra <= a->pattern_capacity) return true;
  size_t c = a->pattern_capacity ? a->pattern_capacity * 2 : 16;
  while (c < a->pattern_count + extra) c *= 2;
  void *p = realloc(a->patterns, c * sizeof(*a->patterns));
  if (!p) { a->allocation_failed = true; return false; }
  a->patterns = p;
  a->pattern_capacity = c;
  return true;
}
bool el_reserve_item(DynAstProgram *a) {
  if (a->item_count < a->item_capacity) return true;
  size_t c = a->item_capacity ? a->item_capacity * 2 : 32;
  void *p = realloc(a->items, c * sizeof(*a->items));
  if (!p) { a->allocation_failed = true; return false; }
  a->items = p;
  a->item_capacity = c;
  return true;
}

static uint32_t el_new_local(ErrLower *el, DynType type) {
  DynAstProgram *a = el->a;
  if (!sema_reserve_local(a)) { el->oom = true; return UINT32_MAX; }
  uint32_t id = (uint32_t)a->local_count;
  a->locals[a->local_count++] = (DynAstLocal){
      .type = type, .used = true, .owner_function = el->fn_id};
  return id;
}
static DynExprId el_expr_name(ErrLower *el, uint32_t local_id, DynType type, DynSpan span) {
  DynExprId id = sema_push_expr(el->a, (DynAstExpr){
      .kind = DYN_EXPR_NAME, .type = type, .span = span,
      .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .integer = local_id});
  if (id == DYN_NO_EXPR) el->oom = true;
  return id;
}
static DynExprId el_expr_bool(ErrLower *el, bool val, DynSpan span) {
  DynExprId id = sema_push_expr(el->a, (DynAstExpr){
      .kind = DYN_EXPR_BOOL, .type = DYN_TYPE_BOOL, .span = span,
      .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .boolean = val});
  if (id == DYN_NO_EXPR) el->oom = true;
  return id;
}
static DynExprId el_expr_u32(ErrLower *el, uint64_t val, DynSpan span) {
  DynExprId id = sema_push_expr(el->a, (DynAstExpr){
      .kind = DYN_EXPR_INT, .type = DYN_TYPE_U32, .span = span,
      .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .integer = val});
  if (id == DYN_NO_EXPR) el->oom = true;
  return id;
}
static DynExprId el_expr_enum(ErrLower *el, DynType enum_type, uint32_t variant_id,
                              DynExprId payload, DynSpan span) {
  DynAstProgram *a = el->a;
  uint32_t item_start = 0, item_count = 0;
  if (payload != DYN_NO_EXPR) {
    if (!el_reserve_item(a)) { el->oom = true; return DYN_NO_EXPR; }
    item_start = (uint32_t)a->item_count;
    a->items[a->item_count++] = (DynAstItem){.expression = payload, .field_index = UINT32_MAX};
    item_count = 1;
  }
  DynExprId id = sema_push_expr(a, (DynAstExpr){
      .kind = DYN_EXPR_ENUM, .type = enum_type, .span = span,
      .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .integer = variant_id,
      .boolean = payload != DYN_NO_EXPR, .item_start = item_start, .item_count = item_count});
  if (id == DYN_NO_EXPR) el->oom = true;
  return id;
}
static uint32_t el_push_stmt(ErrLower *el, DynAstStmt st) {
  DynAstProgram *a = el->a;
  if (!el_reserve_stmt(a)) { el->oom = true; return UINT32_MAX; }
  uint32_t id = (uint32_t)a->statement_count;
  a->statements[a->statement_count++] = st;
  return id;
}
static void el_commit_children(ErrLower *el, const ErrStmtBuf *buf, uint32_t *out_start, uint32_t *out_count) {
  DynAstProgram *a = el->a;
  *out_count = buf->count;
  if (!buf->count) { *out_start = (uint32_t)a->child_count; return; }
  if (!el_reserve_children(a, buf->count)) { el->oom = true; *out_start = 0; *out_count = 0; return; }
  *out_start = (uint32_t)a->child_count;
  memcpy(a->children + a->child_count, buf->data, buf->count * sizeof(uint32_t));
  a->child_count += buf->count;
}
static uint32_t el_stmt_local(ErrLower *el, uint32_t local_id, DynType type, DynExprId init,
                              DynSpan span, uint32_t loop_depth) {
  return el_push_stmt(el, (DynAstStmt){
      .kind = DYN_STMT_LOCAL, .span = span, .declared_type = type,
      .expression = init, .target = DYN_NO_EXPR, .local_id = local_id,
      .loop_depth = loop_depth, .target_loop_id = UINT32_MAX});
}
static uint32_t el_stmt_assign_local(ErrLower *el, uint32_t local_id, DynExprId value,
                                     DynSpan span, uint32_t loop_depth) {
  return el_push_stmt(el, (DynAstStmt){
      .kind = DYN_STMT_ASSIGN, .span = span, .expression = value,
      .target = DYN_NO_EXPR, .assignment_op = DYN_OP_NONE, .local_id = local_id,
      .loop_depth = loop_depth, .target_loop_id = UINT32_MAX});
}
static uint32_t el_stmt_return(ErrLower *el, DynExprId value, DynSpan span, uint32_t loop_depth) {
  return el_push_stmt(el, (DynAstStmt){
      .kind = DYN_STMT_RETURN, .span = span, .expression = value,
      .target = DYN_NO_EXPR, .local_id = UINT32_MAX,
      .loop_depth = loop_depth, .target_loop_id = UINT32_MAX});
}
static DynExprId el_expr_addr_of(ErrLower *el, DynExprId lval, DynType pointee, bool is_const, DynSpan span) {
  DynType pt = sema_intern_pointer(el->a, pointee, is_const);
  DynExprId id = sema_push_expr(el->a, (DynAstExpr){
      .kind = DYN_EXPR_UNARY, .op = DYN_OP_ADDRESS, .type = pt, .span = span,
      .left = lval, .right = DYN_NO_EXPR});
  if (id == DYN_NO_EXPR) el->oom = true;
  return id;
}
static void el_emit_race_call(ErrLower *el, bool is_write, DynExprId ptr_expr, DynSpan span,
                              ErrStmtBuf *pre, uint32_t loop_depth) {
  uint32_t fn = is_write ? el->race_write_fn : el->race_read_fn;
  if (fn == UINT32_MAX || ptr_expr == DYN_NO_EXPR || el->oom) return;
  DynAstProgram *a = el->a;
  DynExprId as_usize = sema_push_expr(a, (DynAstExpr){
      .kind = DYN_EXPR_CAST, .type = DYN_TYPE_USIZE, .span = span,
      .left = ptr_expr, .right = DYN_NO_EXPR});
  DynExprId as_u64 = sema_push_expr(a, (DynAstExpr){
      .kind = DYN_EXPR_CAST, .type = DYN_TYPE_U64, .span = span,
      .left = as_usize, .right = DYN_NO_EXPR});
  DynExprId sz = sema_push_expr(a, (DynAstExpr){
      .kind = DYN_EXPR_INT, .type = DYN_TYPE_U64, .span = span,
      .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .integer = 8});
  if (as_usize == DYN_NO_EXPR || as_u64 == DYN_NO_EXPR || sz == DYN_NO_EXPR ||
      !el_reserve_item(a)) { el->oom = true; return; }
  uint32_t istart = (uint32_t)a->item_count;
  a->items[a->item_count++] = (DynAstItem){.expression = as_u64, .field_index = UINT32_MAX};
  if (!el_reserve_item(a)) { el->oom = true; return; }
  a->items[a->item_count++] = (DynAstItem){.expression = sz, .field_index = UINT32_MAX};
  DynExprId call = sema_push_expr(a, (DynAstExpr){
      .kind = DYN_EXPR_CALL, .type = DYN_TYPE_VOID, .span = span,
      .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .integer = fn,
      .item_start = istart, .item_count = 2});
  if (call == DYN_NO_EXPR) { el->oom = true; return; }
  uint32_t st = el_push_stmt(el, (DynAstStmt){
      .kind = DYN_STMT_EXPR, .span = span, .expression = call,
      .target = DYN_NO_EXPR, .local_id = UINT32_MAX,
      .loop_depth = loop_depth, .target_loop_id = UINT32_MAX});
  el_buf_push(pre, st, a);
}
static bool el_field_is_packed(DynAstProgram *a, DynType ptr_type) {
  const DynAstPointer *p = sema_pointer_info(a, ptr_type);
  if (!p || !dyn_type_is_struct(p->pointee)) return false;
  return a->structs[p->pointee - DYN_TYPE_STRUCT_BASE].packed;
}
static bool el_skip_race_span(const DynSource *s, DynSpan span) {
  if (!s) return true;
  if (dyn_reflection_prelude_span(span, s)) return true;
  for (size_t i = 0; i < s->map_count; ++i) {
    if (span.start_byte >= s->maps[i].start && span.start_byte < s->maps[i].end)
      return s->maps[i].no_race_check;
  }
  return false;
}

/* Scan whether an expression or statement tree needs error lowering or has errdefer. */
static bool el_expr_scan(const DynAstProgram *a, DynExprId id, bool *has_errdefer,
                         bool instrument_race, unsigned depth);
static bool el_block_scan(const DynAstProgram *a, uint32_t start, uint32_t count,
                          bool *has_errdefer, bool instrument_race, unsigned depth) {
  if (depth > 512) return false;
  bool needs = false;
  for (uint32_t i = 0; i < count; ++i) {
    const DynAstStmt *st = &a->statements[a->children[start + i]];
    if (st->kind == DYN_STMT_FAIL) needs = true;
    else if (st->kind == DYN_STMT_ERRDEFER) {
      needs = true;
      if (has_errdefer) *has_errdefer = true;
    } else if (st->kind == DYN_STMT_CASE && st->expression != DYN_NO_EXPR &&
               sema_type_is_error_union(a, a->expressions[st->expression].type)) {
      needs = true;
    }
    if (needs && (!has_errdefer || *has_errdefer)) return true;
    if (st->expression != DYN_NO_EXPR &&
        el_expr_scan(a, st->expression, has_errdefer, instrument_race, depth + 1)) {
      needs = true;
      if (!has_errdefer || *has_errdefer) return true;
    }
    if (st->target != DYN_NO_EXPR &&
        el_expr_scan(a, st->target, has_errdefer, instrument_race, depth + 1)) {
      needs = true;
      if (!has_errdefer || *has_errdefer) return true;
    }
    if (st->body_count &&
        el_block_scan(a, st->body_start, st->body_count, has_errdefer, instrument_race, depth + 1)) {
      needs = true;
      if (!has_errdefer || *has_errdefer) return true;
    }
    if (st->else_count &&
        el_block_scan(a, st->else_start, st->else_count, has_errdefer, instrument_race, depth + 1)) {
      needs = true;
      if (!has_errdefer || *has_errdefer) return true;
    }
    if (st->kind == DYN_STMT_CASE) {
      for (uint32_t j = 0; j < st->case_arm_count; ++j) {
        const DynAstCaseArm *arm = &a->case_arms[st->case_arm_start + j];
        if (arm->body_count &&
            el_block_scan(a, arm->body_start, arm->body_count, has_errdefer, instrument_race, depth + 1)) {
          needs = true;
          if (!has_errdefer || *has_errdefer) return true;
        }
      }
    }
  }
  return needs;
}
static bool el_is_mixed_sign_cmp(const DynAstProgram *a, const DynAstExpr *e) {
  if (e->kind != DYN_EXPR_BINARY || e->op < DYN_OP_EQ || e->op > DYN_OP_GE ||
      e->left == DYN_NO_EXPR || e->right == DYN_NO_EXPR)
    return false;
  DynType lt = a->expressions[e->left].type, rt = a->expressions[e->right].type;
  return (lt == DYN_TYPE_I64 && rt == DYN_TYPE_U64) ||
         (lt == DYN_TYPE_U64 && rt == DYN_TYPE_I64);
}
static bool el_is_struct_cmp(const DynAstProgram *a, const DynAstExpr *e) {
  if (e->kind != DYN_EXPR_BINARY || (e->op != DYN_OP_EQ && e->op != DYN_OP_NE) ||
      e->left == DYN_NO_EXPR || e->right == DYN_NO_EXPR)
    return false;
  return dyn_type_is_struct(sema_underlying_type((DynAstProgram *)a, a->expressions[e->left].type));
}
static bool el_is_array_cmp(const DynAstProgram *a, const DynAstExpr *e) {
  if (e->kind != DYN_EXPR_BINARY || (e->op != DYN_OP_EQ && e->op != DYN_OP_NE) ||
      e->left == DYN_NO_EXPR || e->right == DYN_NO_EXPR)
    return false;
  return dyn_type_is_array(sema_underlying_type((DynAstProgram *)a, a->expressions[e->left].type));
}
static bool el_is_trivial(const DynAstProgram *a, DynExprId id) {
  if (id == DYN_NO_EXPR) return true;
  const DynAstExpr *e = &a->expressions[id];
  return e->kind == DYN_EXPR_INT || e->kind == DYN_EXPR_FLOAT ||
         e->kind == DYN_EXPR_BOOL || e->kind == DYN_EXPR_CHAR ||
         e->kind == DYN_EXPR_NIL || e->kind == DYN_EXPR_STRING;
}
static DynExprId el_hoist_val(ErrLower *el, DynExprId expr, ErrStmtBuf *pre, uint32_t loop_depth) {
  if (expr == DYN_NO_EXPR || el->oom || el_is_trivial(el->a, expr)) return expr;
  DynAstProgram *a = el->a;
  DynType t = a->expressions[expr].type;
  if (t == DYN_TYPE_VOID || t == DYN_TYPE_ERROR || t == DYN_TYPE_ANY) return expr;
  DynSpan sp = a->expressions[expr].span;
  uint32_t loc = el_new_local(el, t);
  if (el->oom) return expr;
  el_buf_push(pre, el_stmt_local(el, loc, t, expr, sp, loop_depth), a);
  return el_expr_name(el, loc, t, sp);
}
static bool el_expr_scan(const DynAstProgram *a, DynExprId id, bool *has_errdefer,
                         bool instrument_race, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 512) return false;
  const DynAstExpr *e = &a->expressions[id];
  bool needs = false;
  switch (e->kind) {
  case DYN_EXPR_TRY:
  case DYN_EXPR_CATCH:
  case DYN_EXPR_IF:
  case DYN_EXPR_CASE:
  case DYN_EXPR_TAKE:
  case DYN_EXPR_TIE:
  case DYN_EXPR_RACE_SYNC:
    needs = true;
    break;
  case DYN_EXPR_BINARY:
    if (e->enum_match ||
        ((e->op == DYN_OP_EQ || e->op == DYN_OP_NE) &&
         e->left != DYN_NO_EXPR && a->expressions[e->left].type == DYN_TYPE_STRING) ||
        el_is_mixed_sign_cmp(a, e) || el_is_struct_cmp(a, e) || el_is_array_cmp(a, e))
      needs = true;
    break;
  case DYN_EXPR_CONVERT:
    if (sema_type_is_error_union(a, e->type)) needs = true;
    break;
  case DYN_EXPR_GLOBAL:
    if (instrument_race && e->integer < a->global_count &&
        !a->globals[e->integer].is_const && e->type != DYN_TYPE_ERROR)
      needs = true;
    break;
  case DYN_EXPR_UNARY:
    if (instrument_race && e->op == DYN_OP_DEREF && e->left != DYN_NO_EXPR) needs = true;
    break;
  case DYN_EXPR_FIELD:
    if (instrument_race && e->left != DYN_NO_EXPR &&
        dyn_type_is_pointer(a->expressions[e->left].type))
      needs = true;
    break;
  case DYN_EXPR_INDEX:
    if (instrument_race && e->left != DYN_NO_EXPR && e->right != DYN_NO_EXPR &&
        dyn_type_is_slice(a->expressions[e->left].type))
      needs = true;
    break;
  default:
    break;
  }
  if (needs && (!has_errdefer || *has_errdefer)) return true;
  if (e->left != DYN_NO_EXPR &&
      el_expr_scan(a, e->left, has_errdefer, instrument_race, depth + 1)) {
    needs = true;
    if (!has_errdefer || *has_errdefer) return true;
  }
  if (e->right != DYN_NO_EXPR &&
      el_expr_scan(a, e->right, has_errdefer, instrument_race, depth + 1)) {
    needs = true;
    if (!has_errdefer || *has_errdefer) return true;
  }
  if (e->kind == DYN_EXPR_SLICE && (DynExprId)e->integer != DYN_NO_EXPR &&
      el_expr_scan(a, (DynExprId)e->integer, has_errdefer, instrument_race, depth + 1)) {
    needs = true;
    if (!has_errdefer || *has_errdefer) return true;
  }
  if (dyn_expr_has_block(e)) {
    if (e->item_count &&
        el_block_scan(a, e->item_start, e->item_count, has_errdefer, instrument_race, depth + 1)) {
      needs = true;
      if (!has_errdefer || *has_errdefer) return true;
    }
  } else {
    for (uint32_t i = 0; i < e->item_count; ++i)
      if (el_expr_scan(a, a->items[e->item_start + i].expression, has_errdefer, instrument_race, depth + 1)) {
        needs = true;
        if (!has_errdefer || *has_errdefer) return true;
      }
  }
  return needs;
}

static bool el_expr_scan_memo(const DynAstProgram *a, DynExprId id, uint8_t *memo,
                              uint32_t memo_len, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 512) return false;
  if (memo && id < memo_len && memo[id]) return memo[id] == 2u;
  const DynAstExpr *e = &a->expressions[id];
  bool needs = false;
  switch (e->kind) {
  case DYN_EXPR_TRY:
  case DYN_EXPR_CATCH:
  case DYN_EXPR_IF:
  case DYN_EXPR_CASE:
  case DYN_EXPR_TAKE:
  case DYN_EXPR_TIE:
  case DYN_EXPR_RACE_SYNC:
    needs = true;
    break;
  case DYN_EXPR_BINARY:
    if (e->enum_match ||
        ((e->op == DYN_OP_EQ || e->op == DYN_OP_NE) &&
         e->left != DYN_NO_EXPR && a->expressions[e->left].type == DYN_TYPE_STRING) ||
        el_is_mixed_sign_cmp(a, e) || el_is_struct_cmp(a, e) || el_is_array_cmp(a, e))
      needs = true;
    break;
  case DYN_EXPR_CONVERT:
    if (sema_type_is_error_union(a, e->type)) needs = true;
    break;
  default:
    break;
  }
  if (!needs && e->left != DYN_NO_EXPR &&
      el_expr_scan_memo(a, e->left, memo, memo_len, depth + 1))
    needs = true;
  if (!needs && e->right != DYN_NO_EXPR &&
      el_expr_scan_memo(a, e->right, memo, memo_len, depth + 1))
    needs = true;
  if (!needs && e->kind == DYN_EXPR_SLICE && (DynExprId)e->integer != DYN_NO_EXPR &&
      el_expr_scan_memo(a, (DynExprId)e->integer, memo, memo_len, depth + 1))
    needs = true;
  if (!needs) {
    if (dyn_expr_has_block(e)) {
      if (e->item_count && el_block_scan(a, e->item_start, e->item_count, NULL, false, depth + 1))
        needs = true;
    } else {
      for (uint32_t i = 0; i < e->item_count; ++i)
        if (el_expr_scan_memo(a, a->items[e->item_start + i].expression, memo, memo_len, depth + 1)) {
          needs = true;
          break;
        }
    }
  }
  if (memo && id < memo_len) memo[id] = needs ? 2u : 1u;
  return needs;
}
static inline bool el_needs_expr(const ErrLower *el, DynExprId id) {
  if (id == DYN_NO_EXPR) return false;
  if (!el->instrument_race && el->scan_memo)
    return el_expr_scan_memo(el->a, id, el->scan_memo, el->scan_len, 0);
  return el_expr_scan(el->a, id, NULL, el->instrument_race, 0);
}

static DynExprId el_lower_expr(ErrLower *el, DynExprId id, ErrStmtBuf *pre, uint32_t loop_depth);
static void el_lower_block(ErrLower *el, uint32_t *start, uint32_t *count, uint32_t loop_depth);

/* Find the variant index in error-union `u_type` holding constituent enum `member`. */
static uint32_t el_union_variant(const DynAstProgram *a, DynType u_type, DynType member) {
  const DynAstEnum *u = &a->enums[u_type - DYN_TYPE_ENUM_BASE];
  for (uint32_t i = 0; i < u->variant_count; ++i)
    if (a->variants[u->variant_start + i].payload_type == member)
      return u->variant_start + i;
  return UINT32_MAX;
}

/* Widen `expr` of type `from` to `to` (where `to` is an error union or equal to `from`). */
static DynExprId el_widen_error(ErrLower *el, DynExprId expr, DynType from, DynType to,
                                DynSpan span, ErrStmtBuf *pre, uint32_t loop_depth) {
  if (from == to || to == DYN_TYPE_VOID || from == DYN_TYPE_ERROR || to == DYN_TYPE_ERROR)
    return expr;
  DynAstProgram *a = el->a;
  if (!sema_type_is_error_union(a, to)) return expr;
  if (!sema_type_is_error_union(a, from)) {
    uint32_t v = el_union_variant(a, to, from);
    if (v == UINT32_MAX) return expr;
    return el_expr_enum(el, to, v, expr, span);
  }
  /* Smaller error union -> larger error union: dispatch per constituent enum. */
  uint32_t tmp = el_new_local(el, to);
  if (tmp == UINT32_MAX) return expr;
  uint32_t decl = el_stmt_local(el, tmp, to, DYN_NO_EXPR, span, loop_depth);
  el_buf_push(pre, decl, a);
  DynAstEnum from_en = a->enums[from - DYN_TYPE_ENUM_BASE];
  uint32_t mcount = from_en.variant_count;
  if (!el_reserve_arms(a, mcount) || !el_reserve_patterns(a, mcount)) { el->oom = true; return expr; }
  uint32_t arm_start = (uint32_t)a->case_arm_count;
  a->case_arm_count += mcount;
  for (uint32_t i = 0; i < mcount; ++i) {
    DynType mem = a->variants[from_en.variant_start + i].payload_type;
    uint32_t bind = el_new_local(el, mem);
    uint32_t dst_v = el_union_variant(a, to, mem);
    DynExprId b_expr = el_expr_name(el, bind, mem, span);
    DynExprId wrapped = el_expr_enum(el, to, dst_v, b_expr, span);
    uint32_t assign = el_stmt_assign_local(el, tmp, wrapped, span, loop_depth);
    ErrStmtBuf body;
    el_buf_init(&body);
    el_buf_push(&body, assign, a);
    uint32_t bstart = 0, bcount = 0;
    el_commit_children(el, &body, &bstart, &bcount);
    el_buf_free(&body);
    uint32_t pstart = (uint32_t)a->pattern_count;
    a->patterns[a->pattern_count++] = (DynAstPattern){
        .span = span, .first = DYN_NO_EXPR, .last = DYN_NO_EXPR,
        .variant = from_en.variant_start + i, .is_enum = true};
    a->case_arms[arm_start + i] = (DynAstCaseArm){
        .span = span, .pattern_start = pstart, .pattern_count = 1,
        .body_start = bstart, .body_count = bcount, .local_id = bind};
  }
  uint32_t cstmt = el_push_stmt(el, (DynAstStmt){
      .kind = DYN_STMT_CASE, .span = span, .expression = expr, .target = DYN_NO_EXPR,
      .local_id = UINT32_MAX, .case_arm_start = arm_start, .case_arm_count = mcount,
      .loop_depth = loop_depth, .target_loop_id = UINT32_MAX});
  el_buf_push(pre, cstmt, a);
  return el_expr_name(el, tmp, to, span);
}

static DynExprId el_lower_expr(ErrLower *el, DynExprId id, ErrStmtBuf *pre, uint32_t loop_depth) {
  if (id == DYN_NO_EXPR || el->oom) return id;
  if (!el->instrument_race && el->scan_memo && !el_expr_scan_memo(el->a, id, el->scan_memo, el->scan_len, 0))
    return id;
  DynAstProgram *a = el->a;
  DynAstExpr copy = a->expressions[id];
  if (copy.kind == DYN_EXPR_BINARY && (copy.op == DYN_OP_EQ || copy.op == DYN_OP_NE) &&
      copy.left != DYN_NO_EXPR && a->expressions[copy.left].type == DYN_TYPE_STRING) {
    DynExprId lhs = el_lower_expr(el, copy.left, pre, loop_depth);
    if (el_needs_expr(el, copy.right)) lhs = el_hoist_val(el, lhs, pre, loop_depth);
    DynExprId rhs = el_lower_expr(el, copy.right, pre, loop_depth);
    DynSpan sp = copy.span;
    if (el->oom) return id;
    if (el->str_eq_fn != UINT32_MAX) {
      if (!el_reserve_item(a)) { el->oom = true; return id; }
      uint32_t istart = (uint32_t)a->item_count;
      a->items[a->item_count++] = (DynAstItem){.expression = lhs, .field_index = UINT32_MAX};
      if (!el_reserve_item(a)) { el->oom = true; return id; }
      a->items[a->item_count++] = (DynAstItem){.expression = rhs, .field_index = UINT32_MAX};
      DynExprId call = sema_push_expr(a, (DynAstExpr){
          .kind = DYN_EXPR_CALL, .type = DYN_TYPE_BOOL, .span = sp,
          .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .integer = el->str_eq_fn,
          .item_start = istart, .item_count = 2});
      if (call == DYN_NO_EXPR) { el->oom = true; return id; }
      if (copy.op == DYN_OP_NE) {
        call = sema_push_expr(a, (DynAstExpr){
            .kind = DYN_EXPR_UNARY, .op = DYN_OP_NOT, .type = DYN_TYPE_BOOL,
            .left = call, .right = DYN_NO_EXPR, .span = sp});
        if (call == DYN_NO_EXPR) { el->oom = true; return id; }
      }
      return call;
    }
    uint32_t la = el_new_local(el, DYN_TYPE_STRING);
    uint32_t lb = el_new_local(el, DYN_TYPE_STRING);
    uint32_t eq = el_new_local(el, DYN_TYPE_BOOL);
    uint32_t idx = el_new_local(el, DYN_TYPE_USIZE);
    if (el->oom) return id;
    el_buf_push(pre, el_stmt_local(el, la, DYN_TYPE_STRING, lhs, sp, loop_depth), a);
    el_buf_push(pre, el_stmt_local(el, lb, DYN_TYPE_STRING, rhs, sp, loop_depth), a);
    DynExprId false_e = sema_push_expr(a, (DynAstExpr){
        .kind = DYN_EXPR_BOOL, .type = DYN_TYPE_BOOL, .boolean = false,
        .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .span = sp});
    DynExprId true_e = sema_push_expr(a, (DynAstExpr){
        .kind = DYN_EXPR_BOOL, .type = DYN_TYPE_BOOL, .boolean = true,
        .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .span = sp});
    el_buf_push(pre, el_stmt_local(el, eq, DYN_TYPE_BOOL, false_e, sp, loop_depth), a);
    /* Build loop body: if la[idx] != lb[idx] { eq = false; break }; idx += 1 */
    DynExprId la_ref1 = el_expr_name(el, la, DYN_TYPE_STRING, sp);
    DynExprId lb_ref1 = el_expr_name(el, lb, DYN_TYPE_STRING, sp);
    DynExprId idx_ref1 = el_expr_name(el, idx, DYN_TYPE_USIZE, sp);
    DynExprId idx_ref2 = el_expr_name(el, idx, DYN_TYPE_USIZE, sp);
    DynExprId la_at = sema_push_expr(a, (DynAstExpr){
        .kind = DYN_EXPR_INDEX, .type = DYN_TYPE_U8, .boolean = true,
        .left = la_ref1, .right = idx_ref1, .span = sp});
    DynExprId lb_at = sema_push_expr(a, (DynAstExpr){
        .kind = DYN_EXPR_INDEX, .type = DYN_TYPE_U8, .boolean = true,
        .left = lb_ref1, .right = idx_ref2, .span = sp});
    DynExprId byte_ne = sema_push_expr(a, (DynAstExpr){
        .kind = DYN_EXPR_BINARY, .op = DYN_OP_NE, .type = DYN_TYPE_BOOL,
        .left = la_at, .right = lb_at, .span = sp});
    uint32_t loop_id = a->loop_count++;
    ErrStmtBuf mismatch_body;
    el_buf_init(&mismatch_body);
    DynExprId false_e2 = sema_push_expr(a, (DynAstExpr){
        .kind = DYN_EXPR_BOOL, .type = DYN_TYPE_BOOL, .boolean = false,
        .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .span = sp});
    el_buf_push(&mismatch_body, el_stmt_assign_local(el, eq, false_e2, sp, loop_depth + 1), a);
    uint32_t brk_stmt = el_push_stmt(el, (DynAstStmt){
        .kind = DYN_STMT_BREAK, .span = sp, .expression = DYN_NO_EXPR, .target = DYN_NO_EXPR,
        .local_id = UINT32_MAX, .loop_depth = loop_depth + 1, .target_loop_id = loop_id});
    el_buf_push(&mismatch_body, brk_stmt, a);
    uint32_t mstart = 0, mcount = 0;
    el_commit_children(el, &mismatch_body, &mstart, &mcount);
    el_buf_free(&mismatch_body);
    uint32_t if_ne = el_push_stmt(el, (DynAstStmt){
        .kind = DYN_STMT_IF, .span = sp, .expression = byte_ne, .target = DYN_NO_EXPR,
        .local_id = UINT32_MAX, .body_start = mstart, .body_count = mcount,
        .loop_depth = loop_depth + 1, .target_loop_id = UINT32_MAX});
    DynExprId one_e = sema_push_expr(a, (DynAstExpr){
        .kind = DYN_EXPR_INT, .type = DYN_TYPE_USIZE, .integer = 1,
        .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .span = sp});
    uint32_t inc_stmt = el_push_stmt(el, (DynAstStmt){
        .kind = DYN_STMT_ASSIGN, .span = sp, .local_id = idx, .target = DYN_NO_EXPR,
        .expression = one_e, .assignment_op = DYN_OP_ADD,
        .loop_depth = loop_depth + 1, .target_loop_id = UINT32_MAX});
    ErrStmtBuf loop_body;
    el_buf_init(&loop_body);
    el_buf_push(&loop_body, if_ne, a);
    el_buf_push(&loop_body, inc_stmt, a);
    uint32_t lstart = 0, lcount = 0;
    el_commit_children(el, &loop_body, &lstart, &lcount);
    el_buf_free(&loop_body);
    DynExprId la_len_loop = sema_push_expr(a, (DynAstExpr){
        .kind = DYN_EXPR_LEN, .type = DYN_TYPE_USIZE,
        .left = el_expr_name(el, la, DYN_TYPE_STRING, sp), .right = DYN_NO_EXPR, .span = sp});
    DynExprId loop_cond = sema_push_expr(a, (DynAstExpr){
        .kind = DYN_EXPR_BINARY, .op = DYN_OP_LT, .type = DYN_TYPE_BOOL,
        .left = el_expr_name(el, idx, DYN_TYPE_USIZE, sp), .right = la_len_loop, .span = sp});
    uint32_t for_id = el_push_stmt(el, (DynAstStmt){
        .kind = DYN_STMT_FOR, .span = sp, .declared_type = DYN_TYPE_INFER,
        .expression = loop_cond, .target = DYN_NO_EXPR,
        .local_id = UINT32_MAX, .body_start = lstart, .body_count = lcount,
        .loop_depth = loop_depth, .loop_id = loop_id, .target_loop_id = UINT32_MAX});
    /* Outer if la.len == lb.len { eq = true; idx := 0; for idx < la.len { ... } } */
    ErrStmtBuf outer_body;
    el_buf_init(&outer_body);
    el_buf_push(&outer_body, el_stmt_assign_local(el, eq, true_e, sp, loop_depth), a);
    DynExprId zero_e = sema_push_expr(a, (DynAstExpr){
        .kind = DYN_EXPR_INT, .type = DYN_TYPE_USIZE, .integer = 0,
        .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .span = sp});
    el_buf_push(&outer_body, el_stmt_local(el, idx, DYN_TYPE_USIZE, zero_e, sp, loop_depth), a);
    el_buf_push(&outer_body, for_id, a);
    uint32_t ostart = 0, ocount = 0;
    el_commit_children(el, &outer_body, &ostart, &ocount);
    el_buf_free(&outer_body);
    DynExprId la_len = sema_push_expr(a, (DynAstExpr){
        .kind = DYN_EXPR_LEN, .type = DYN_TYPE_USIZE,
        .left = el_expr_name(el, la, DYN_TYPE_STRING, sp), .right = DYN_NO_EXPR, .span = sp});
    DynExprId lb_len = sema_push_expr(a, (DynAstExpr){
        .kind = DYN_EXPR_LEN, .type = DYN_TYPE_USIZE,
        .left = el_expr_name(el, lb, DYN_TYPE_STRING, sp), .right = DYN_NO_EXPR, .span = sp});
    DynExprId len_eq = sema_push_expr(a, (DynAstExpr){
        .kind = DYN_EXPR_BINARY, .op = DYN_OP_EQ, .type = DYN_TYPE_BOOL,
        .left = la_len, .right = lb_len, .span = sp});
    uint32_t if_len = el_push_stmt(el, (DynAstStmt){
        .kind = DYN_STMT_IF, .span = sp, .expression = len_eq, .target = DYN_NO_EXPR,
        .local_id = UINT32_MAX, .body_start = ostart, .body_count = ocount,
        .loop_depth = loop_depth, .target_loop_id = UINT32_MAX});
    el_buf_push(pre, if_len, a);
    DynExprId res = el_expr_name(el, eq, DYN_TYPE_BOOL, sp);
    if (copy.op == DYN_OP_NE) {
      res = sema_push_expr(a, (DynAstExpr){
          .kind = DYN_EXPR_UNARY, .op = DYN_OP_NOT, .type = DYN_TYPE_BOOL,
          .left = res, .right = DYN_NO_EXPR, .span = sp});
    }
    return res;
  }
  if (copy.kind == DYN_EXPR_BINARY &&
      (copy.op == DYN_OP_LOGICAL_AND || copy.op == DYN_OP_LOGICAL_OR)) {
    DynExprId lhs = el_lower_expr(el, copy.left, pre, loop_depth);
    a->expressions[id].left = lhs;
    if (!el_needs_expr(el, copy.right)) return id;
    /* Preserve short-circuiting when RHS has try/catch/error-widening. */
    uint32_t res = el_new_local(el, DYN_TYPE_BOOL);
    if (res == UINT32_MAX) return id;
    el_buf_push(pre, el_stmt_local(el, res, DYN_TYPE_BOOL, lhs, copy.span, loop_depth), a);
    ErrStmtBuf rhs_buf;
    el_buf_init(&rhs_buf);
    DynExprId rhs = el_lower_expr(el, copy.right, &rhs_buf, loop_depth);
    el_buf_push(&rhs_buf, el_stmt_assign_local(el, res, rhs, copy.span, loop_depth), a);
    uint32_t bstart = 0, bcount = 0;
    el_commit_children(el, &rhs_buf, &bstart, &bcount);
    el_buf_free(&rhs_buf);
    DynExprId cond = el_expr_name(el, res, DYN_TYPE_BOOL, copy.span);
    if (copy.op == DYN_OP_LOGICAL_OR) {
      cond = sema_push_expr(a, (DynAstExpr){
          .kind = DYN_EXPR_UNARY, .op = DYN_OP_NOT, .type = DYN_TYPE_BOOL,
          .span = copy.span, .left = cond, .right = DYN_NO_EXPR});
    }
    uint32_t if_id = el_push_stmt(el, (DynAstStmt){
        .kind = DYN_STMT_IF, .span = copy.span, .expression = cond, .target = DYN_NO_EXPR,
        .local_id = UINT32_MAX, .body_start = bstart, .body_count = bcount,
        .loop_depth = loop_depth, .target_loop_id = UINT32_MAX});
    el_buf_push(pre, if_id, a);
    return el_expr_name(el, res, DYN_TYPE_BOOL, copy.span);
  }
  if (copy.kind == DYN_EXPR_CONVERT && sema_type_is_error_union(a, copy.type)) {
    DynExprId inner = el_lower_expr(el, copy.left, pre, loop_depth);
    DynType from = a->expressions[inner].type;
    return el_widen_error(el, inner, from, copy.type, copy.span, pre, loop_depth);
  }
  if (copy.kind == DYN_EXPR_TAKE) {
    DynExprId ptr_expr = el_lower_expr(el, copy.left, pre, loop_depth);
    DynType ptr_t = a->expressions[ptr_expr].type;
    DynType pointee = copy.type;
    uint32_t ptr_local = el_new_local(el, ptr_t);
    uint32_t tmp_local = el_new_local(el, pointee);
    if (el->oom) return id;
    el_buf_push(pre, el_stmt_local(el, ptr_local, ptr_t, ptr_expr, copy.span, loop_depth), a);
    DynExprId deref_read = sema_push_expr(a, (DynAstExpr){
        .kind = DYN_EXPR_UNARY, .op = DYN_OP_DEREF, .type = pointee, .span = copy.span,
        .left = el_expr_name(el, ptr_local, ptr_t, copy.span), .right = DYN_NO_EXPR});
    el_buf_push(pre, el_stmt_local(el, tmp_local, pointee, deref_read, copy.span, loop_depth), a);
    DynExprId reset_val = DYN_NO_EXPR;
    if (copy.right != DYN_NO_EXPR) {
      reset_val = el_lower_expr(el, copy.right, pre, loop_depth);
    } else {
      uint32_t zero_local = el_new_local(el, pointee);
      if (el->oom) return id;
      el_buf_push(pre, el_stmt_local(el, zero_local, pointee, DYN_NO_EXPR, copy.span, loop_depth), a);
      reset_val = el_expr_name(el, zero_local, pointee, copy.span);
    }
    DynExprId deref_write = sema_push_expr(a, (DynAstExpr){
        .kind = DYN_EXPR_UNARY, .op = DYN_OP_DEREF, .type = pointee, .span = copy.span,
        .left = el_expr_name(el, ptr_local, ptr_t, copy.span), .right = DYN_NO_EXPR});
    uint32_t write_stmt = el_push_stmt(el, (DynAstStmt){
        .kind = DYN_STMT_ASSIGN, .span = copy.span, .expression = reset_val,
        .target = deref_write, .assignment_op = DYN_OP_NONE, .local_id = UINT32_MAX,
        .loop_depth = loop_depth, .target_loop_id = UINT32_MAX});
    el_buf_push(pre, write_stmt, a);
    return el_expr_name(el, tmp_local, pointee, copy.span);
  }
  if (copy.kind == DYN_EXPR_TRY) {
    DynExprId operand = el_lower_expr(el, copy.left, pre, loop_depth);
    DynType op_t = a->expressions[operand].type;
    if (!sema_type_is_fallible(a, op_t)) return operand;
    DynAstEnum in_en = a->enums[op_t - DYN_TYPE_ENUM_BASE];
    DynAstEnum out_en = a->enums[el->fn_ret - DYN_TYPE_ENUM_BASE];
    uint32_t val_local = UINT32_MAX;
    if (in_en.ok_type != DYN_TYPE_VOID) {
      val_local = el_new_local(el, in_en.ok_type);
      el_buf_push(pre, el_stmt_local(el, val_local, in_en.ok_type, DYN_NO_EXPR, copy.span, loop_depth), a);
    }
    /* Arm 0: Ok */
    ErrStmtBuf ok_buf;
    el_buf_init(&ok_buf);
    uint32_t ok_bind = UINT32_MAX;
    if (in_en.ok_type != DYN_TYPE_VOID) {
      ok_bind = el_new_local(el, in_en.ok_type);
      DynExprId b_ref = el_expr_name(el, ok_bind, in_en.ok_type, copy.span);
      el_buf_push(&ok_buf, el_stmt_assign_local(el, val_local, b_ref, copy.span, loop_depth), a);
    }
    uint32_t ok_start = 0, ok_count = 0;
    el_commit_children(el, &ok_buf, &ok_start, &ok_count);
    el_buf_free(&ok_buf);
    /* Arm 1: Err */
    ErrStmtBuf err_buf;
    el_buf_init(&err_buf);
    uint32_t err_bind = UINT32_MAX;
    if (el->failed_local != UINT32_MAX) {
      DynExprId tval = el_expr_bool(el, true, copy.span);
      el_buf_push(&err_buf, el_stmt_assign_local(el, el->failed_local, tval, copy.span, loop_depth), a);
    }
    if (el->fn_is_fallible_main) {
      DynExprId one = sema_push_expr(a, (DynAstExpr){
          .kind = DYN_EXPR_INT, .type = DYN_TYPE_I32, .span = copy.span,
          .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .integer = 1});
      el_buf_push(&err_buf, el_stmt_return(el, one, copy.span, loop_depth), a);
    } else {
      DynExprId ret_payload = DYN_NO_EXPR;
      if (out_en.err_type != DYN_TYPE_VOID) {
        err_bind = el_new_local(el, in_en.err_type);
        DynExprId e_ref = el_expr_name(el, err_bind, in_en.err_type, copy.span);
        ret_payload = el_widen_error(el, e_ref, in_en.err_type, out_en.err_type, copy.span, &err_buf, loop_depth);
      }
      DynExprId ret_val = el_expr_enum(el, el->fn_ret, out_en.variant_start + 1, ret_payload, copy.span);
      el_buf_push(&err_buf, el_stmt_return(el, ret_val, copy.span, loop_depth), a);
    }
    uint32_t err_start = 0, err_count = 0;
    el_commit_children(el, &err_buf, &err_start, &err_count);
    el_buf_free(&err_buf);
    if (!el_reserve_arms(a, 2) || !el_reserve_patterns(a, 2)) { el->oom = true; return id; }
    uint32_t p0 = (uint32_t)a->pattern_count;
    a->patterns[a->pattern_count++] = (DynAstPattern){
        .span = copy.span, .first = DYN_NO_EXPR, .last = DYN_NO_EXPR,
        .variant = in_en.variant_start + 0, .is_enum = true};
    uint32_t p1 = (uint32_t)a->pattern_count;
    a->patterns[a->pattern_count++] = (DynAstPattern){
        .span = copy.span, .first = DYN_NO_EXPR, .last = DYN_NO_EXPR,
        .variant = in_en.variant_start + 1, .is_enum = true};
    uint32_t astart = (uint32_t)a->case_arm_count;
    a->case_arms[a->case_arm_count++] = (DynAstCaseArm){
        .span = copy.span, .pattern_start = p0, .pattern_count = 1,
        .body_start = ok_start, .body_count = ok_count, .local_id = ok_bind};
    a->case_arms[a->case_arm_count++] = (DynAstCaseArm){
        .span = copy.span, .pattern_start = p1, .pattern_count = 1,
        .body_start = err_start, .body_count = err_count, .local_id = err_bind};
    uint32_t cstmt = el_push_stmt(el, (DynAstStmt){
        .kind = DYN_STMT_CASE, .span = copy.span, .expression = operand, .target = DYN_NO_EXPR,
        .local_id = UINT32_MAX, .case_arm_start = astart, .case_arm_count = 2,
        .loop_depth = loop_depth, .target_loop_id = UINT32_MAX});
    el_buf_push(pre, cstmt, a);
    return val_local != UINT32_MAX ? el_expr_name(el, val_local, in_en.ok_type, copy.span)
                                   : el_expr_bool(el, true, copy.span);
  }
  if (copy.kind == DYN_EXPR_CATCH) {
    DynExprId operand = el_lower_expr(el, copy.left, pre, loop_depth);
    DynType op_t = a->expressions[operand].type;
    if (!sema_type_is_fallible(a, op_t)) return operand;
    DynAstEnum in_en = a->enums[op_t - DYN_TYPE_ENUM_BASE];
    DynType out_t = ((!copy.boolean || copy.catch_break) && copy.type != DYN_TYPE_ERROR && copy.type != DYN_TYPE_VOID)
                        ? copy.type : in_en.ok_type;
    uint32_t val_local = UINT32_MAX;
    if (in_en.ok_type != DYN_TYPE_VOID) {
      val_local = el_new_local(el, out_t);
      el_buf_push(pre, el_stmt_local(el, val_local, out_t, DYN_NO_EXPR, copy.span, loop_depth), a);
    }
    /* Arm 0: Ok */
    ErrStmtBuf ok_buf;
    el_buf_init(&ok_buf);
    uint32_t ok_bind = UINT32_MAX;
    if (in_en.ok_type != DYN_TYPE_VOID) {
      ok_bind = el_new_local(el, in_en.ok_type);
      DynExprId b_ref = el_expr_name(el, ok_bind, in_en.ok_type, copy.span);
      if (out_t != in_en.ok_type) b_ref = sema_convert_expr(a, b_ref, out_t);
      el_buf_push(&ok_buf, el_stmt_assign_local(el, val_local, b_ref, copy.span, loop_depth), a);
    }
    uint32_t ok_start = 0, ok_count = 0;
    el_commit_children(el, &ok_buf, &ok_start, &ok_count);
    el_buf_free(&ok_buf);
    /* Arm 1: Err */
    uint32_t err_start = 0, err_count = 0;
    uint32_t err_bind = UINT32_MAX;
    if (copy.boolean) {
      err_bind = copy.catch_local;
      err_start = copy.item_start;
      err_count = copy.item_count;
      if (copy.catch_break && el->yield_depth < 32) {
        uint32_t yloop_id = a->loop_count++;
        el->yield_stack[el->yield_depth++] = (ElYieldTarget){
            .val_local = val_local, .out_t = out_t, .loop_id = yloop_id};
        el_lower_block(el, &err_start, &err_count, loop_depth + 1);
        --el->yield_depth;
        uint32_t yfor = el_push_stmt(el, (DynAstStmt){
            .kind = DYN_STMT_FOR, .span = copy.span, .declared_type = DYN_TYPE_INFER,
            .expression = DYN_NO_EXPR, .target = DYN_NO_EXPR, .local_id = UINT32_MAX,
            .body_start = err_start, .body_count = err_count, .loop_depth = loop_depth,
            .loop_id = yloop_id, .target_loop_id = UINT32_MAX, .for_broken = true});
        ErrStmtBuf wbuf;
        el_buf_init(&wbuf);
        el_buf_push(&wbuf, yfor, a);
        el_commit_children(el, &wbuf, &err_start, &err_count);
        el_buf_free(&wbuf);
      } else {
        el_lower_block(el, &err_start, &err_count, loop_depth);
      }
    } else {
      ErrStmtBuf fb_buf;
      el_buf_init(&fb_buf);
      DynExprId fb = el_lower_expr(el, copy.right, &fb_buf, loop_depth);
      if (val_local != UINT32_MAX)
        el_buf_push(&fb_buf, el_stmt_assign_local(el, val_local, fb, copy.span, loop_depth), a);
      el_commit_children(el, &fb_buf, &err_start, &err_count);
      el_buf_free(&fb_buf);
    }
    if (!el_reserve_arms(a, 2) || !el_reserve_patterns(a, 2)) { el->oom = true; return id; }
    uint32_t p0 = (uint32_t)a->pattern_count;
    a->patterns[a->pattern_count++] = (DynAstPattern){
        .span = copy.span, .first = DYN_NO_EXPR, .last = DYN_NO_EXPR,
        .variant = in_en.variant_start + 0, .is_enum = true};
    uint32_t p1 = (uint32_t)a->pattern_count;
    a->patterns[a->pattern_count++] = (DynAstPattern){
        .span = copy.span, .first = DYN_NO_EXPR, .last = DYN_NO_EXPR,
        .variant = in_en.variant_start + 1, .is_enum = true};
    uint32_t astart = (uint32_t)a->case_arm_count;
    a->case_arms[a->case_arm_count++] = (DynAstCaseArm){
        .span = copy.span, .pattern_start = p0, .pattern_count = 1,
        .body_start = ok_start, .body_count = ok_count, .local_id = ok_bind};
    a->case_arms[a->case_arm_count++] = (DynAstCaseArm){
        .span = copy.span, .pattern_start = p1, .pattern_count = 1,
        .body_start = err_start, .body_count = err_count, .local_id = err_bind};
    uint32_t cstmt = el_push_stmt(el, (DynAstStmt){
        .kind = DYN_STMT_CASE, .span = copy.span, .expression = operand, .target = DYN_NO_EXPR,
        .local_id = UINT32_MAX, .case_arm_start = astart, .case_arm_count = 2,
        .loop_depth = loop_depth, .target_loop_id = UINT32_MAX});
    el_buf_push(pre, cstmt, a);
    return val_local != UINT32_MAX ? el_expr_name(el, val_local, out_t, copy.span)
                                   : el_expr_bool(el, true, copy.span);
  }
  if (copy.kind == DYN_EXPR_IF || copy.kind == DYN_EXPR_CASE) {
    DynType out_t = copy.type;
    uint32_t val_local = UINT32_MAX;
    if (out_t != DYN_TYPE_VOID && out_t != DYN_TYPE_ERROR) {
      val_local = el_new_local(el, out_t);
      el_buf_push(pre, el_stmt_local(el, val_local, out_t, DYN_NO_EXPR, copy.span, loop_depth), a);
    }
    uint32_t yloop_id = a->loop_count++;
    uint32_t bstart = copy.item_start, bcount = copy.item_count;
    if (el->yield_depth < 32) {
      el->yield_stack[el->yield_depth++] = (ElYieldTarget){
          .val_local = val_local, .out_t = out_t, .loop_id = yloop_id};
      el_lower_block(el, &bstart, &bcount, loop_depth + 1);
      --el->yield_depth;
    } else {
      el_lower_block(el, &bstart, &bcount, loop_depth + 1);
    }
    uint32_t yfor = el_push_stmt(el, (DynAstStmt){
        .kind = DYN_STMT_FOR, .span = copy.span, .declared_type = DYN_TYPE_INFER,
        .expression = DYN_NO_EXPR, .target = DYN_NO_EXPR, .local_id = UINT32_MAX,
        .body_start = bstart, .body_count = bcount, .loop_depth = loop_depth,
        .loop_id = yloop_id, .target_loop_id = UINT32_MAX, .for_broken = true});
    el_buf_push(pre, yfor, a);
    return val_local != UINT32_MAX ? el_expr_name(el, val_local, out_t, copy.span)
                                   : el_expr_bool(el, true, copy.span);
  }
  if (copy.kind == DYN_EXPR_BINARY && copy.enum_match && copy.catch_local == UINT32_MAX) {
    /* Standalone tag check `x == .Unit`, `x != .Unit`, `x == .Payload(_)`. */
    DynExprId subj = el_hoist_val(el, el_lower_expr(el, copy.left, pre, loop_depth), pre, loop_depth);
    uint32_t res = el_new_local(el, DYN_TYPE_BOOL);
    if (el->oom) return id;
    bool is_eq = copy.op == DYN_OP_EQ;
    el_buf_push(pre, el_stmt_local(el, res, DYN_TYPE_BOOL, el_expr_bool(el, !is_eq, copy.span), copy.span, loop_depth), a);
    ErrStmtBuf match_buf;
    el_buf_init(&match_buf);
    el_buf_push(&match_buf, el_stmt_assign_local(el, res, el_expr_bool(el, is_eq, copy.span), copy.span, loop_depth), a);
    uint32_t mstart = 0, mcount = 0;
    el_commit_children(el, &match_buf, &mstart, &mcount);
    el_buf_free(&match_buf);
    if (!el_reserve_arms(a, 2) || !el_reserve_patterns(a, 1)) { el->oom = true; return id; }
    uint32_t p0 = (uint32_t)a->pattern_count;
    a->patterns[a->pattern_count++] = (DynAstPattern){
        .span = copy.span, .first = DYN_NO_EXPR, .last = DYN_NO_EXPR,
        .variant = (uint32_t)copy.integer, .is_enum = true};
    uint32_t astart = (uint32_t)a->case_arm_count;
    a->case_arms[a->case_arm_count++] = (DynAstCaseArm){
        .span = copy.span, .pattern_start = p0, .pattern_count = 1,
        .body_start = mstart, .body_count = mcount, .local_id = UINT32_MAX};
    a->case_arms[a->case_arm_count++] = (DynAstCaseArm){
        .span = copy.span, .pattern_start = (uint32_t)a->pattern_count, .pattern_count = 0,
        .body_start = (uint32_t)a->child_count, .body_count = 0, .local_id = UINT32_MAX, .wildcard = true};
    uint32_t cstmt = el_push_stmt(el, (DynAstStmt){
        .kind = DYN_STMT_CASE, .span = copy.span, .expression = subj, .target = DYN_NO_EXPR,
        .local_id = UINT32_MAX, .case_arm_start = astart, .case_arm_count = 2,
        .loop_depth = loop_depth, .target_loop_id = UINT32_MAX});
    el_buf_push(pre, cstmt, a);
    return el_expr_name(el, res, DYN_TYPE_BOOL, copy.span);
  }
  /* Ordinary expression: handle address-of and optional --race read hooks. */
  if (copy.kind == DYN_EXPR_UNARY && copy.op == DYN_OP_ADDRESS) {
    bool prev_addr = el->in_addr;
    el->in_addr = true;
    DynExprId l = el_lower_expr(el, copy.left, pre, loop_depth);
    el->in_addr = prev_addr;
    a->expressions[id].left = l;
    return id;
  }
  if (el->instrument_race && !el->in_addr) {
    if (copy.kind == DYN_EXPR_GLOBAL && copy.integer < a->global_count &&
        !a->globals[copy.integer].is_const && copy.type != DYN_TYPE_ERROR) {
      DynExprId g2 = sema_push_expr(a, copy);
      DynExprId addr = el_expr_addr_of(el, g2, copy.type, true, copy.span);
      el_emit_race_call(el, false, addr, copy.span, pre, loop_depth);
      return id;
    }
    if (copy.kind == DYN_EXPR_UNARY && copy.op == DYN_OP_DEREF && copy.left != DYN_NO_EXPR) {
      DynExprId p_expr = el_lower_expr(el, copy.left, pre, loop_depth);
      DynType p_t = a->expressions[p_expr].type;
      uint32_t p_loc = el_new_local(el, p_t);
      if (!el->oom) {
        el_buf_push(pre, el_stmt_local(el, p_loc, p_t, p_expr, copy.span, loop_depth), a);
        el_emit_race_call(el, false, el_expr_name(el, p_loc, p_t, copy.span), copy.span, pre, loop_depth);
        DynExprId name_e = el_expr_name(el, p_loc, p_t, copy.span);
        a->expressions[id].left = name_e;
      }
      return id;
    }
    if (copy.kind == DYN_EXPR_FIELD && copy.left != DYN_NO_EXPR &&
        dyn_type_is_pointer(a->expressions[copy.left].type)) {
      DynExprId p_expr = el_lower_expr(el, copy.left, pre, loop_depth);
      DynType p_t = a->expressions[p_expr].type;
      uint32_t p_loc = el_new_local(el, p_t);
      if (!el->oom) {
        el_buf_push(pre, el_stmt_local(el, p_loc, p_t, p_expr, copy.span, loop_depth), a);
        DynExprId addr;
        if (el_field_is_packed(a, p_t)) {
          addr = el_expr_name(el, p_loc, p_t, copy.span);
        } else {
          DynAstExpr fc = copy;
          fc.left = el_expr_name(el, p_loc, p_t, copy.span);
          DynExprId f2 = sema_push_expr(a, fc);
          addr = el_expr_addr_of(el, f2, copy.type, true, copy.span);
        }
        el_emit_race_call(el, false, addr, copy.span, pre, loop_depth);
        DynExprId name_e = el_expr_name(el, p_loc, p_t, copy.span);
        a->expressions[id].left = name_e;
      }
      return id;
    }
    if (copy.kind == DYN_EXPR_INDEX && copy.left != DYN_NO_EXPR && copy.right != DYN_NO_EXPR &&
        dyn_type_is_slice(a->expressions[copy.left].type)) {
      DynExprId s_expr = el_lower_expr(el, copy.left, pre, loop_depth);
      DynExprId i_expr = el_lower_expr(el, copy.right, pre, loop_depth);
      DynType s_t = a->expressions[s_expr].type, i_t = a->expressions[i_expr].type;
      uint32_t s_loc = el_new_local(el, s_t);
      uint32_t i_loc = el_new_local(el, i_t);
      if (!el->oom) {
        el_buf_push(pre, el_stmt_local(el, s_loc, s_t, s_expr, copy.span, loop_depth), a);
        el_buf_push(pre, el_stmt_local(el, i_loc, i_t, i_expr, copy.span, loop_depth), a);
        DynAstExpr ic = copy;
        ic.left = el_expr_name(el, s_loc, s_t, copy.span);
        ic.right = el_expr_name(el, i_loc, i_t, copy.span);
        DynExprId idx2 = sema_push_expr(a, ic);
        DynExprId addr = el_expr_addr_of(el, idx2, copy.type, true, copy.span);
        el_emit_race_call(el, false, addr, copy.span, pre, loop_depth);
        DynExprId s_name = el_expr_name(el, s_loc, s_t, copy.span);
        DynExprId i_name = el_expr_name(el, i_loc, i_t, copy.span);
        a->expressions[id].left = s_name;
        a->expressions[id].right = i_name;
      }
      return id;
    }
  }
  if (el_is_struct_cmp(a, &copy)) {
    DynExprId lhs = el_lower_expr(el, copy.left, pre, loop_depth);
    lhs = el_hoist_val(el, lhs, pre, loop_depth);
    DynExprId rhs = el_lower_expr(el, copy.right, pre, loop_depth);
    rhs = el_hoist_val(el, rhs, pre, loop_depth);
    if (el->oom) return id;
    DynType st_type = sema_underlying_type(a, a->expressions[lhs].type);
    DynExprId expanded = sema_struct_compare_fields(a, st_type, lhs, rhs, copy.op == DYN_OP_EQ, copy.span, 0);
    if (expanded == DYN_NO_EXPR) {
      el->oom = true; return id;
    }
    a->expressions[id] = a->expressions[expanded];
    return el_lower_expr(el, id, pre, loop_depth);
  }
  if (el_is_array_cmp(a, &copy)) {
    DynSpan sp = copy.span;
    bool is_eq = (copy.op == DYN_OP_EQ);
    DynExprId lhs = el_lower_expr(el, copy.left, pre, loop_depth);
    lhs = el_hoist_val(el, lhs, pre, loop_depth);
    DynExprId rhs = el_lower_expr(el, copy.right, pre, loop_depth);
    rhs = el_hoist_val(el, rhs, pre, loop_depth);
    if (el->oom) return id;
    DynType arr_t = sema_underlying_type(a, a->expressions[lhs].type);
    DynAstArray arr = a->arrays[arr_t - DYN_TYPE_ARRAY_BASE];
    if (arr.length == 0) {
      a->expressions[id] = (DynAstExpr){.kind = DYN_EXPR_BOOL, .type = DYN_TYPE_BOOL,
                                        .boolean = is_eq, .left = DYN_NO_EXPR,
                                        .right = DYN_NO_EXPR, .span = sp};
      return id;
    }
    uint32_t res = el_new_local(el, DYN_TYPE_BOOL);
    uint32_t idx = el_new_local(el, DYN_TYPE_USIZE);
    if (el->oom) return id;
    el_buf_push(pre, el_stmt_local(el, res, DYN_TYPE_BOOL, el_expr_bool(el, is_eq, sp), sp, loop_depth), a);
    DynExprId zero_e = sema_push_expr(a, (DynAstExpr){
        .kind = DYN_EXPR_INT, .type = DYN_TYPE_USIZE, .integer = 0,
        .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .span = sp});
    el_buf_push(pre, el_stmt_local(el, idx, DYN_TYPE_USIZE, zero_e, sp, loop_depth), a);

    uint32_t loop_id = a->loop_count++;
    ErrStmtBuf loop_body;
    el_buf_init(&loop_body);
    DynExprId lhs_at = sema_push_expr(a, (DynAstExpr){
        .kind = DYN_EXPR_INDEX, .type = arr.element, .boolean = true,
        .left = el_expr_name(el, (uint32_t)a->expressions[lhs].integer, arr_t, sp),
        .right = el_expr_name(el, idx, DYN_TYPE_USIZE, sp), .span = sp});
    DynExprId rhs_at = sema_push_expr(a, (DynAstExpr){
        .kind = DYN_EXPR_INDEX, .type = arr.element, .boolean = true,
        .left = el_expr_name(el, (uint32_t)a->expressions[rhs].integer, arr_t, sp),
        .right = el_expr_name(el, idx, DYN_TYPE_USIZE, sp), .span = sp});
    DynExprId elem_ne = sema_push_expr(a, (DynAstExpr){
        .kind = DYN_EXPR_BINARY, .op = DYN_OP_NE, .type = DYN_TYPE_BOOL,
        .left = lhs_at, .right = rhs_at, .span = sp});
    elem_ne = el_lower_expr(el, elem_ne, &loop_body, loop_depth + 1);
    ErrStmtBuf mismatch_body;
    el_buf_init(&mismatch_body);
    el_buf_push(&mismatch_body, el_stmt_assign_local(el, res, el_expr_bool(el, !is_eq, sp), sp, loop_depth + 1), a);
    uint32_t brk_stmt = el_push_stmt(el, (DynAstStmt){
        .kind = DYN_STMT_BREAK, .span = sp, .expression = DYN_NO_EXPR, .target = DYN_NO_EXPR,
        .local_id = UINT32_MAX, .loop_depth = loop_depth + 1, .target_loop_id = loop_id});
    el_buf_push(&mismatch_body, brk_stmt, a);
    uint32_t mstart = 0, mcount = 0;
    el_commit_children(el, &mismatch_body, &mstart, &mcount);
    el_buf_free(&mismatch_body);
    uint32_t if_ne = el_push_stmt(el, (DynAstStmt){
        .kind = DYN_STMT_IF, .span = sp, .expression = elem_ne, .target = DYN_NO_EXPR,
        .local_id = UINT32_MAX, .body_start = mstart, .body_count = mcount,
        .loop_depth = loop_depth + 1, .target_loop_id = UINT32_MAX});
    el_buf_push(&loop_body, if_ne, a);
    DynExprId one_e = sema_push_expr(a, (DynAstExpr){
        .kind = DYN_EXPR_INT, .type = DYN_TYPE_USIZE, .integer = 1,
        .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .span = sp});
    uint32_t inc_stmt = el_push_stmt(el, (DynAstStmt){
        .kind = DYN_STMT_ASSIGN, .span = sp, .local_id = idx, .target = DYN_NO_EXPR,
        .expression = one_e, .assignment_op = DYN_OP_ADD,
        .loop_depth = loop_depth + 1, .target_loop_id = UINT32_MAX});
    el_buf_push(&loop_body, inc_stmt, a);
    uint32_t lstart = 0, lcount = 0;
    el_commit_children(el, &loop_body, &lstart, &lcount);
    el_buf_free(&loop_body);
    DynExprId len_e = sema_push_expr(a, (DynAstExpr){
        .kind = DYN_EXPR_INT, .type = DYN_TYPE_USIZE, .integer = arr.length,
        .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .span = sp});
    DynExprId loop_cond = sema_push_expr(a, (DynAstExpr){
        .kind = DYN_EXPR_BINARY, .op = DYN_OP_LT, .type = DYN_TYPE_BOOL,
        .left = el_expr_name(el, idx, DYN_TYPE_USIZE, sp), .right = len_e, .span = sp});
    uint32_t for_id = el_push_stmt(el, (DynAstStmt){
        .kind = DYN_STMT_FOR, .span = sp, .declared_type = DYN_TYPE_INFER,
        .expression = loop_cond, .target = DYN_NO_EXPR,
        .local_id = UINT32_MAX, .body_start = lstart, .body_count = lcount,
        .loop_depth = loop_depth, .loop_id = loop_id, .target_loop_id = UINT32_MAX});
    el_buf_push(pre, for_id, a);
    return el_expr_name(el, res, DYN_TYPE_BOOL, sp);
  }
  if (el_is_mixed_sign_cmp(a, &copy)) {
    DynExprId lhs = el_lower_expr(el, copy.left, pre, loop_depth);
    lhs = el_hoist_val(el, lhs, pre, loop_depth);
    DynExprId rhs = el_lower_expr(el, copy.right, pre, loop_depth);
    rhs = el_hoist_val(el, rhs, pre, loop_depth);
    if (el->oom) return id;
    bool left_signed = a->expressions[lhs].type == DYN_TYPE_I64;
    DynExprId s64 = left_signed ? lhs : rhs;
    DynExprId u64 = left_signed ? rhs : lhs;
    DynOperator op = copy.op;
    if (!left_signed) {
      op = op == DYN_OP_LT ? DYN_OP_GT : op == DYN_OP_GT ? DYN_OP_LT :
           op == DYN_OP_LE ? DYN_OP_GE : op == DYN_OP_GE ? DYN_OP_LE : op;
    }
    bool below_wins = op == DYN_OP_LT || op == DYN_OP_LE || op == DYN_OP_NE;
    DynSpan sp = copy.span;
    DynExprId zero = sema_typed_int(a, DYN_TYPE_I64, 0, sp);
    DynExprId guard = sema_typed_binary(a, below_wins ? DYN_OP_LT : DYN_OP_GE, DYN_TYPE_BOOL, s64, zero, sp);
    DynExprId s_as_u = sema_typed_cast(a, s64, DYN_TYPE_U64, sp);
    DynExprId cmp = sema_typed_binary(a, op, DYN_TYPE_BOOL, s_as_u, u64, sp);
    if (zero == DYN_NO_EXPR || guard == DYN_NO_EXPR || s_as_u == DYN_NO_EXPR || cmp == DYN_NO_EXPR) {
      el->oom = true; return id;
    }
    a->expressions[id].op = below_wins ? DYN_OP_LOGICAL_OR : DYN_OP_LOGICAL_AND;
    a->expressions[id].left = guard;
    a->expressions[id].right = cmp;
    a->expressions[id].type = DYN_TYPE_BOOL;
    return id;
  }
  bool saved_addr = el->in_addr;
  el->in_addr = false;
  bool right_needs = copy.left != DYN_NO_EXPR && copy.right != DYN_NO_EXPR &&
                     el_needs_expr(el, copy.right);
  bool slice_hi_needs = copy.kind == DYN_EXPR_SLICE &&
                        (copy.left != DYN_NO_EXPR || copy.right != DYN_NO_EXPR) &&
                        (DynExprId)copy.integer != DYN_NO_EXPR &&
                        el_needs_expr(el, (DynExprId)copy.integer);
  uint32_t last_item_need = 0;
  if (copy.item_count) {
    for (uint32_t i = copy.item_count; i-- > 0;)
      if (el_needs_expr(el, a->items[copy.item_start + i].expression)) {
        last_item_need = i + 1; break;
      }
  }
  bool any_item_needs = last_item_need > 0;
  if (copy.left != DYN_NO_EXPR) {
    DynExprId l = el_lower_expr(el, copy.left, pre, loop_depth);
    if (!saved_addr && (right_needs || slice_hi_needs || any_item_needs) &&
        !((copy.kind == DYN_EXPR_INDEX || copy.kind == DYN_EXPR_SLICE) &&
          dyn_type_is_array(a->expressions[l].type)))
      l = el_hoist_val(el, l, pre, loop_depth);
    a->expressions[id].left = l;
  }
  if (copy.right != DYN_NO_EXPR) {
    DynExprId r = el_lower_expr(el, copy.right, pre, loop_depth);
    if (slice_hi_needs || any_item_needs)
      r = el_hoist_val(el, r, pre, loop_depth);
    a->expressions[id].right = r;
  }
  if (copy.kind == DYN_EXPR_SLICE && (DynExprId)copy.integer != DYN_NO_EXPR) {
    DynExprId h = el_lower_expr(el, (DynExprId)copy.integer, pre, loop_depth);
    a->expressions[id].integer = h;
  }
  if (copy.item_count) {
    for (uint32_t i = 0; i < copy.item_count; ++i) {
      DynExprId it = el_lower_expr(el, a->items[copy.item_start + i].expression, pre, loop_depth);
      if (i + 1 < last_item_need)
        it = el_hoist_val(el, it, pre, loop_depth);
      a->items[copy.item_start + i].expression = it;
    }
  }
  el->in_addr = saved_addr;
  return id;
}

/* Lower `case err { ... }` where `err` is a closed enum union `A | B`. */
static void el_lower_union_case(ErrLower *el, uint32_t stmt_id, ErrStmtBuf *out, uint32_t loop_depth) {
  DynAstProgram *a = el->a;
  DynAstStmt orig = a->statements[stmt_id];
  DynExprId subj = el_lower_expr(el, orig.expression, out, loop_depth);
  DynType u_type = a->expressions[subj].type;
  DynAstEnum u = a->enums[u_type - DYN_TYPE_ENUM_BASE];
  uint32_t mcount = u.variant_count;
  uint32_t acount = orig.case_arm_count;

  /* First lower every original arm's body once (never duplicated). */
  uint32_t *arm_bstart = malloc((acount + 1) * sizeof(uint32_t));
  uint32_t *arm_bcount = malloc((acount + 1) * sizeof(uint32_t));
  bool *arm_shared = calloc(acount + 1, sizeof(bool));
  if (!arm_bstart || !arm_bcount || !arm_shared) {
    free(arm_bstart); free(arm_bcount); free(arm_shared);
    el->oom = true; a->allocation_failed = true; return;
  }
  for (uint32_t ai = 0; ai < acount; ++ai) {
    DynAstCaseArm arm = a->case_arms[orig.case_arm_start + ai];
    arm_bstart[ai] = arm.body_start;
    arm_bcount[ai] = arm.body_count;
    el_lower_block(el, &arm_bstart[ai], &arm_bcount[ai], loop_depth);
    if (arm.wildcard) {
      arm_shared[ai] = true;
    } else if (arm.pattern_count > 1) {
      /* Check if patterns span more than one constituent enum. */
      DynType first_mem = DYN_TYPE_ERROR;
      for (uint32_t pi = 0; pi < arm.pattern_count; ++pi) {
        DynAstPattern p = a->patterns[arm.pattern_start + pi];
        DynType mem = p.type;
        if (first_mem == DYN_TYPE_ERROR) first_mem = mem;
        else if (mem != first_mem) { arm_shared[ai] = true; break; }
      }
    }
  }
  bool needs_dispatch = false;
  for (uint32_t ai = 0; ai < acount; ++ai) needs_dispatch |= arm_shared[ai];

  uint32_t which_local = UINT32_MAX;
  if (needs_dispatch) {
    which_local = el_new_local(el, DYN_TYPE_U32);
    el_buf_push(out, el_stmt_local(el, which_local, DYN_TYPE_U32, DYN_NO_EXPR, orig.span, loop_depth), a);
  }

  /* Build outer case with one arm per constituent enum E_mi. */
  if (!el_reserve_arms(a, mcount) || !el_reserve_patterns(a, mcount)) {
    free(arm_bstart); free(arm_bcount); free(arm_shared);
    el->oom = true; return;
  }
  uint32_t outer_arm_start = (uint32_t)a->case_arm_count;
  a->case_arm_count += mcount;
  uint32_t outer_pat_start = (uint32_t)a->pattern_count;
  a->pattern_count += mcount;

  for (uint32_t mi = 0; mi < mcount; ++mi) {
    DynType mem = a->variants[u.variant_start + mi].payload_type;
    a->patterns[outer_pat_start + mi] = (DynAstPattern){
        .span = orig.span, .first = DYN_NO_EXPR, .last = DYN_NO_EXPR,
        .variant = u.variant_start + mi, .is_enum = true};

    /* Check if a single whole-enum arm covers E_mi directly. */
    uint32_t whole_arm = UINT32_MAX;
    bool any_ptr = false;
    uint32_t wildcard_arm = UINT32_MAX;
    for (uint32_t ai = 0; ai < acount; ++ai) {
      DynAstCaseArm arm = a->case_arms[orig.case_arm_start + ai];
      if (arm.wildcard) { wildcard_arm = ai; continue; }
      for (uint32_t pi = 0; pi < arm.pattern_count; ++pi) {
        DynAstPattern p = a->patterns[arm.pattern_start + pi];
        if (p.type != mem) continue;
        if (arm.pointer_binding) any_ptr = true;
        if (p.is_type) whole_arm = ai;
      }
    }
    if (whole_arm != UINT32_MAX) {
      DynAstCaseArm warm = a->case_arms[orig.case_arm_start + whole_arm];
      if (!arm_shared[whole_arm]) {
        /* Direct 1-level outer arm! */
        a->case_arms[outer_arm_start + mi] = (DynAstCaseArm){
            .span = warm.span, .pattern_start = outer_pat_start + mi, .pattern_count = 1,
            .body_start = arm_bstart[whole_arm], .body_count = arm_bcount[whole_arm],
            .local_id = warm.local_id, .pointer_binding = warm.pointer_binding};
      } else {
        /* Whole-enum pattern in a multi-enum grouped arm: set which = whole_arm + 1. */
        ErrStmtBuf b;
        el_buf_init(&b);
        el_buf_push(&b, el_stmt_assign_local(el, which_local, el_expr_u32(el, whole_arm + 1, warm.span), warm.span, loop_depth), a);
        uint32_t bs = 0, bc = 0;
        el_commit_children(el, &b, &bs, &bc);
        el_buf_free(&b);
        a->case_arms[outer_arm_start + mi] = (DynAstCaseArm){
            .span = warm.span, .pattern_start = outer_pat_start + mi, .pattern_count = 1,
            .body_start = bs, .body_count = bc, .local_id = UINT32_MAX};
      }
      continue;
    }

    /* Count how many original arms have specific variant patterns for E_mi. */
    uint32_t inner_arm_count = 0;
    for (uint32_t ai = 0; ai < acount; ++ai) {
      DynAstCaseArm arm = a->case_arms[orig.case_arm_start + ai];
      if (arm.wildcard) continue;
      bool matches = false;
      for (uint32_t pi = 0; pi < arm.pattern_count; ++pi)
        if (a->patterns[arm.pattern_start + pi].type == mem) { matches = true; break; }
      if (matches) ++inner_arm_count;
    }
    if (!inner_arm_count && wildcard_arm != UINT32_MAX) {
      /* Entire E_mi falls into wildcard _. */
      ErrStmtBuf b;
      el_buf_init(&b);
      el_buf_push(&b, el_stmt_assign_local(el, which_local, el_expr_u32(el, wildcard_arm + 1, orig.span), orig.span, loop_depth), a);
      uint32_t bs = 0, bc = 0;
      el_commit_children(el, &b, &bs, &bc);
      el_buf_free(&b);
      a->case_arms[outer_arm_start + mi] = (DynAstCaseArm){
          .span = orig.span, .pattern_start = outer_pat_start + mi, .pattern_count = 1,
          .body_start = bs, .body_count = bc, .local_id = UINT32_MAX};
      continue;
    }

    /* Inner dispatch on sub_local (of type E_mi, or *E_mi if any_ptr). */
    DynType sub_type = any_ptr ? sema_intern_pointer(a, mem, false) : mem;
    uint32_t sub_local = el_new_local(el, sub_type);
    DynExprId sub_subj = el_expr_name(el, sub_local, sub_type, orig.span);
    if (any_ptr) {
      sub_subj = sema_push_expr(a, (DynAstExpr){
          .kind = DYN_EXPR_UNARY, .op = DYN_OP_DEREF, .type = mem,
          .span = orig.span, .left = sub_subj, .right = DYN_NO_EXPR});
    }
    bool has_wc = wildcard_arm != UINT32_MAX;
    uint32_t total_inner = inner_arm_count + (has_wc ? 1 : 0);
    if (!el_reserve_arms(a, total_inner)) { el->oom = true; break; }
    uint32_t i_arm_start = (uint32_t)a->case_arm_count;
    a->case_arm_count += total_inner;
    uint32_t idx = 0;
    for (uint32_t ai = 0; ai < acount; ++ai) {
      DynAstCaseArm arm = a->case_arms[orig.case_arm_start + ai];
      if (arm.wildcard) continue;
      uint32_t pcnt = 0;
      for (uint32_t pi = 0; pi < arm.pattern_count; ++pi)
        if (a->patterns[arm.pattern_start + pi].type == mem) ++pcnt;
      if (!pcnt) continue;
      if (!el_reserve_patterns(a, pcnt)) { el->oom = true; break; }
      uint32_t ipstart = (uint32_t)a->pattern_count;
      for (uint32_t pi = 0; pi < arm.pattern_count; ++pi) {
        DynAstPattern p = a->patterns[arm.pattern_start + pi];
        if (p.type != mem) continue;
        a->patterns[a->pattern_count++] = (DynAstPattern){
            .span = p.span, .first = DYN_NO_EXPR, .last = DYN_NO_EXPR,
            .variant = p.variant, .is_enum = true};
      }
      if (!arm_shared[ai]) {
        a->case_arms[i_arm_start + idx++] = (DynAstCaseArm){
            .span = arm.span, .pattern_start = ipstart, .pattern_count = pcnt,
            .body_start = arm_bstart[ai], .body_count = arm_bcount[ai],
            .local_id = arm.local_id, .pointer_binding = arm.pointer_binding};
      } else {
        ErrStmtBuf b;
        el_buf_init(&b);
        el_buf_push(&b, el_stmt_assign_local(el, which_local, el_expr_u32(el, ai + 1, arm.span), arm.span, loop_depth), a);
        uint32_t bs = 0, bc = 0;
        el_commit_children(el, &b, &bs, &bc);
        el_buf_free(&b);
        a->case_arms[i_arm_start + idx++] = (DynAstCaseArm){
            .span = arm.span, .pattern_start = ipstart, .pattern_count = pcnt,
            .body_start = bs, .body_count = bc, .local_id = UINT32_MAX};
      }
    }
    if (has_wc) {
      ErrStmtBuf b;
      el_buf_init(&b);
      el_buf_push(&b, el_stmt_assign_local(el, which_local, el_expr_u32(el, wildcard_arm + 1, orig.span), orig.span, loop_depth), a);
      uint32_t bs = 0, bc = 0;
      el_commit_children(el, &b, &bs, &bc);
      el_buf_free(&b);
      a->case_arms[i_arm_start + idx++] = (DynAstCaseArm){
          .span = orig.span, .pattern_start = (uint32_t)a->pattern_count, .pattern_count = 0,
          .body_start = bs, .body_count = bc, .local_id = UINT32_MAX, .wildcard = true};
    }
    uint32_t inner_case = el_push_stmt(el, (DynAstStmt){
        .kind = DYN_STMT_CASE, .span = orig.span, .expression = sub_subj, .target = DYN_NO_EXPR,
        .local_id = UINT32_MAX, .case_arm_start = i_arm_start, .case_arm_count = idx,
        .loop_depth = loop_depth, .target_loop_id = UINT32_MAX});
    ErrStmtBuf ob;
    el_buf_init(&ob);
    el_buf_push(&ob, inner_case, a);
    uint32_t obs = 0, obc = 0;
    el_commit_children(el, &ob, &obs, &obc);
    el_buf_free(&ob);
    a->case_arms[outer_arm_start + mi] = (DynAstCaseArm){
        .span = orig.span, .pattern_start = outer_pat_start + mi, .pattern_count = 1,
        .body_start = obs, .body_count = obc, .local_id = sub_local, .pointer_binding = any_ptr};
  }

  /* Rewrite the original statement to be the outer case. */
  a->statements[stmt_id] = (DynAstStmt){
      .kind = DYN_STMT_CASE, .span = orig.span, .expression = subj, .target = DYN_NO_EXPR,
      .local_id = UINT32_MAX, .case_arm_start = outer_arm_start, .case_arm_count = mcount,
      .loop_depth = loop_depth, .target_loop_id = UINT32_MAX};
  el_buf_push(out, stmt_id, a);

  /* If any shared/wildcard arm was used, emit the single dispatch case on which_local. */
  if (needs_dispatch) {
    bool non_shared_terminates = true;
    for (uint32_t ai = 0; ai < acount; ++ai) {
      if (arm_shared[ai]) continue;
      bool term = false;
      for (uint32_t k = 0; k < arm_bcount[ai]; ++k) {
        DynStmtKind sk = a->statements[a->children[arm_bstart[ai] + k]].kind;
        if (sk == DYN_STMT_RETURN || sk == DYN_STMT_PANIC || sk == DYN_STMT_BREAK || sk == DYN_STMT_CONTINUE)
          term = true;
        else if (sk == DYN_STMT_CASE) {
          /* Nested exhaustive case where every arm ends in return/panic/break/continue. */
          DynAstStmt *cs = &a->statements[a->children[arm_bstart[ai] + k]];
          bool all_t = cs->case_arm_count > 0;
          for (uint32_t ci = 0; ci < cs->case_arm_count && all_t; ++ci) {
            DynAstCaseArm *ca = &a->case_arms[cs->case_arm_start + ci];
            bool ct = false;
            for (uint32_t ck = 0; ck < ca->body_count; ++ck) {
              DynStmtKind csk = a->statements[a->children[ca->body_start + ck]].kind;
              if (csk == DYN_STMT_RETURN || csk == DYN_STMT_PANIC || csk == DYN_STMT_BREAK || csk == DYN_STMT_CONTINUE)
                ct = true;
            }
            all_t = ct;
          }
          if (all_t) term = true;
        }
      }
      if (!term) { non_shared_terminates = false; break; }
    }
    uint32_t scount = 0;
    for (uint32_t ai = 0; ai < acount; ++ai) if (arm_shared[ai]) ++scount;
    if (el_reserve_arms(a, scount + 1) && el_reserve_patterns(a, scount)) {
      uint32_t d_arm_start = (uint32_t)a->case_arm_count;
      for (uint32_t ai = 0; ai < acount; ++ai) {
        if (!arm_shared[ai]) continue;
        uint32_t ps = (uint32_t)a->pattern_count;
        a->patterns[a->pattern_count++] = (DynAstPattern){
            .span = orig.span, .first = DYN_NO_EXPR, .last = DYN_NO_EXPR,
            .first_value = ai + 1, .last_value = ai + 1};
        a->case_arms[a->case_arm_count++] = (DynAstCaseArm){
            .span = orig.span, .pattern_start = ps, .pattern_count = 1,
            .body_start = arm_bstart[ai], .body_count = arm_bcount[ai], .local_id = UINT32_MAX};
      }
      uint32_t wc_start = (uint32_t)a->child_count, wc_count = 0;
      if (non_shared_terminates) {
        /* Unreachable: every outer non-shared arm exited, so which is always nonzero. */
        if (a->string_count == a->string_capacity) {
          size_t cap = a->string_capacity ? a->string_capacity * 2 : 8;
          void *mem = realloc(a->strings, cap * sizeof(*a->strings));
          if (mem) { a->strings = mem; a->string_capacity = cap; }
        }
        unsigned char *empty = dyn_ast_string_alloc(a, 1);
        if (empty && a->string_count < a->string_capacity) {
          empty[0] = 0;
          uint32_t sid = (uint32_t)a->string_count;
          a->strings[a->string_count++] = (DynAstString){empty, 0};
          DynType str_t = sema_intern_slice(a, DYN_TYPE_U8, true);
          DynExprId msg = sema_push_expr(a, (DynAstExpr){
              .kind = DYN_EXPR_STRING, .type = str_t, .span = orig.span,
              .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .integer = sid});
          uint32_t p_id = el_push_stmt(el, (DynAstStmt){
              .kind = DYN_STMT_PANIC, .span = orig.span, .expression = msg,
              .target = DYN_NO_EXPR, .local_id = UINT32_MAX,
              .loop_depth = loop_depth, .target_loop_id = UINT32_MAX});
          ErrStmtBuf wb;
          el_buf_init(&wb);
          el_buf_push(&wb, p_id, a);
          el_commit_children(el, &wb, &wc_start, &wc_count);
          el_buf_free(&wb);
        } else {
          free(empty);
        }
      }
      a->case_arms[a->case_arm_count++] = (DynAstCaseArm){
          .span = orig.span, .pattern_start = (uint32_t)a->pattern_count, .pattern_count = 0,
          .body_start = wc_start, .body_count = wc_count, .local_id = UINT32_MAX, .wildcard = true};
      uint32_t dstmt = el_push_stmt(el, (DynAstStmt){
          .kind = DYN_STMT_CASE, .span = orig.span,
          .expression = el_expr_name(el, which_local, DYN_TYPE_U32, orig.span),
          .target = DYN_NO_EXPR, .local_id = UINT32_MAX,
          .case_arm_start = d_arm_start, .case_arm_count = scount + 1,
          .loop_depth = loop_depth, .target_loop_id = UINT32_MAX});
      el_buf_push(out, dstmt, a);
    } else {
      el->oom = true;
    }
  }
  free(arm_bstart);
  free(arm_bcount);
  free(arm_shared);
}

static bool el_cond_has_enum_binding(const DynAstProgram *a, DynExprId id) {
  if (id == DYN_NO_EXPR || id >= a->expression_count) return false;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_BINARY && e->enum_match && e->catch_local != UINT32_MAX) return true;
  if (e->kind == DYN_EXPR_BINARY && e->op == DYN_OP_LOGICAL_AND)
    return el_cond_has_enum_binding(a, e->left) || el_cond_has_enum_binding(a, e->right);
  return false;
}
static void el_flatten_and(const DynAstProgram *a, DynExprId id, DynExprId *terms, uint32_t *count, uint32_t cap) {
  if (id == DYN_NO_EXPR || *count >= cap) return;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_BINARY && e->op == DYN_OP_LOGICAL_AND) {
    el_flatten_and(a, e->left, terms, count, cap);
    el_flatten_and(a, e->right, terms, count, cap);
  } else {
    terms[(*count)++] = id;
  }
}
static void el_wrap_cond_chain(ErrLower *el, const DynExprId *terms, uint32_t count,
                               uint32_t inner_start, uint32_t inner_count,
                               uint32_t fail_start, uint32_t fail_count,
                               DynSpan span, uint32_t loop_depth, ErrStmtBuf *out) {
  DynAstProgram *a = el->a;
  uint32_t cur_start = inner_start, cur_count = inner_count;
  for (uint32_t i = count; i > 0 && !el->oom; --i) {
    DynExprId t = terms[i - 1];
    DynAstExpr te = a->expressions[t];
    ErrStmtBuf step;
    el_buf_init(&step);
    if (te.kind == DYN_EXPR_BINARY && te.enum_match && te.catch_local != UINT32_MAX) {
      DynExprId subj = el_lower_expr(el, te.left, &step, loop_depth);
      if (!te.pointer_binding) subj = el_hoist_val(el, subj, &step, loop_depth);
      if (!el_reserve_arms(a, 2) || !el_reserve_patterns(a, 1)) {
        el->oom = true; el_buf_free(&step); return;
      }
      uint32_t p0 = (uint32_t)a->pattern_count;
      a->patterns[a->pattern_count++] = (DynAstPattern){
          .span = te.span, .first = DYN_NO_EXPR, .last = DYN_NO_EXPR,
          .variant = (uint32_t)te.integer, .is_enum = true};
      uint32_t astart = (uint32_t)a->case_arm_count;
      a->case_arms[a->case_arm_count++] = (DynAstCaseArm){
          .span = te.span, .pattern_start = p0, .pattern_count = 1,
          .body_start = cur_start, .body_count = cur_count,
          .local_id = te.catch_local, .pointer_binding = te.pointer_binding};
      a->case_arms[a->case_arm_count++] = (DynAstCaseArm){
          .span = te.span, .pattern_start = (uint32_t)a->pattern_count, .pattern_count = 0,
          .body_start = fail_start, .body_count = fail_count,
          .local_id = UINT32_MAX, .wildcard = true};
      uint32_t cstmt = el_push_stmt(el, (DynAstStmt){
          .kind = DYN_STMT_CASE, .span = te.span, .expression = subj, .target = DYN_NO_EXPR,
          .local_id = UINT32_MAX, .case_arm_start = astart, .case_arm_count = 2,
          .loop_depth = loop_depth, .target_loop_id = UINT32_MAX});
      el_buf_push(&step, cstmt, a);
    } else {
      DynExprId cond = el_lower_expr(el, t, &step, loop_depth);
      uint32_t if_id = el_push_stmt(el, (DynAstStmt){
          .kind = DYN_STMT_IF, .span = span, .expression = cond, .target = DYN_NO_EXPR,
          .local_id = UINT32_MAX, .body_start = cur_start, .body_count = cur_count,
          .else_start = fail_start, .else_count = fail_count,
          .loop_depth = loop_depth, .target_loop_id = UINT32_MAX});
      el_buf_push(&step, if_id, a);
    }
    if (i == 1) {
      for (uint32_t k = 0; k < step.count; ++k) el_buf_push(out, step.data[k], a);
    } else {
      el_commit_children(el, &step, &cur_start, &cur_count);
    }
    el_buf_free(&step);
  }
}

static bool el_is_enum_ne_bind(const DynAstProgram *a, DynExprId id) {
  if (id == DYN_NO_EXPR || id >= a->expression_count) return false;
  const DynAstExpr *e = &a->expressions[id];
  return e->kind == DYN_EXPR_BINARY && e->op == DYN_OP_NE && e->enum_match && e->catch_local != UINT32_MAX;
}
static void el_emit_enum_ne_case(ErrLower *el, DynExprId cond_id, uint32_t ok_start, uint32_t ok_count,
                                 uint32_t fail_start, uint32_t fail_count, uint32_t loop_depth,
                                 ErrStmtBuf *out) {
  DynAstProgram *a = el->a;
  DynAstExpr te = a->expressions[cond_id];
  DynExprId subj = el_lower_expr(el, te.left, out, loop_depth);
  if (!te.pointer_binding) subj = el_hoist_val(el, subj, out, loop_depth);
  if (!el_reserve_arms(a, 2) || !el_reserve_patterns(a, 1)) {
    el->oom = true;
    return;
  }
  uint32_t p0 = (uint32_t)a->pattern_count;
  a->patterns[a->pattern_count++] = (DynAstPattern){
      .span = te.span, .first = DYN_NO_EXPR, .last = DYN_NO_EXPR,
      .variant = (uint32_t)te.integer, .is_enum = true};
  uint32_t astart = (uint32_t)a->case_arm_count;
  a->case_arms[a->case_arm_count++] = (DynAstCaseArm){
      .span = te.span, .pattern_start = p0, .pattern_count = 1,
      .body_start = ok_start, .body_count = ok_count,
      .local_id = te.catch_local, .pointer_binding = te.pointer_binding};
  a->case_arms[a->case_arm_count++] = (DynAstCaseArm){
      .span = te.span, .pattern_start = (uint32_t)a->pattern_count, .pattern_count = 0,
      .body_start = fail_start, .body_count = fail_count,
      .local_id = UINT32_MAX, .wildcard = true};
  uint32_t cstmt = el_push_stmt(el, (DynAstStmt){
      .kind = DYN_STMT_CASE, .span = te.span, .expression = subj, .target = DYN_NO_EXPR,
      .local_id = UINT32_MAX, .case_arm_start = astart, .case_arm_count = 2,
      .loop_depth = loop_depth, .target_loop_id = UINT32_MAX});
  el_buf_push(out, cstmt, a);
}
static void el_lower_stmt(ErrLower *el, uint32_t stmt_id, ErrStmtBuf *out, uint32_t loop_depth) {
  if (el->oom) return;
  DynAstProgram *a = el->a;
  DynAstStmt st = a->statements[stmt_id];
  if (st.kind == DYN_STMT_FAIL) {
    DynExprId err_e = st.expression != DYN_NO_EXPR ? el_lower_expr(el, st.expression, out, loop_depth) : DYN_NO_EXPR;
    if (el->failed_local != UINT32_MAX) {
      el_buf_push(out, el_stmt_assign_local(el, el->failed_local, el_expr_bool(el, true, st.span), st.span, loop_depth), a);
    }
    if (el->fn_is_fallible_main) {
      DynExprId one = sema_push_expr(a, (DynAstExpr){
          .kind = DYN_EXPR_INT, .type = DYN_TYPE_I32, .span = st.span,
          .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .integer = 1});
      a->statements[stmt_id].kind = DYN_STMT_RETURN;
      a->statements[stmt_id].expression = one;
      el_buf_push(out, stmt_id, a);
      return;
    }
    DynAstEnum fn_en = a->enums[el->fn_ret - DYN_TYPE_ENUM_BASE];
    DynExprId ret_val = el_expr_enum(el, el->fn_ret, fn_en.variant_start + 1, err_e, st.span);
    a->statements[stmt_id].kind = DYN_STMT_RETURN;
    a->statements[stmt_id].expression = ret_val;
    el_buf_push(out, stmt_id, a);
    return;
  }
  if (st.kind == DYN_STMT_RETURN) {
    DynExprId val = st.expression != DYN_NO_EXPR ? el_lower_expr(el, st.expression, out, loop_depth) : DYN_NO_EXPR;
    if (el->fn_is_fallible_main) {
      if (el->fn_ok == DYN_TYPE_VOID)
        val = sema_push_expr(a, (DynAstExpr){
            .kind = DYN_EXPR_INT, .type = DYN_TYPE_I32, .span = st.span,
            .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .integer = 0});
    } else if (el->fn_fallible) {
      DynAstEnum fn_en = a->enums[el->fn_ret - DYN_TYPE_ENUM_BASE];
      val = el_expr_enum(el, el->fn_ret, fn_en.variant_start + 0, val, st.span);
    }
    a->statements[stmt_id].expression = val;
    el_buf_push(out, stmt_id, a);
    return;
  }
  if (st.kind == DYN_STMT_ERRDEFER) {
    uint32_t bs = st.body_start, bc = st.body_count;
    el_lower_block(el, &bs, &bc, loop_depth);
    DynExprId cond = el_expr_name(el, el->failed_local, DYN_TYPE_BOOL, st.span);
    uint32_t if_id = el_push_stmt(el, (DynAstStmt){
        .kind = DYN_STMT_IF, .span = st.span, .expression = cond, .target = DYN_NO_EXPR,
        .local_id = UINT32_MAX, .body_start = bs, .body_count = bc,
        .loop_depth = loop_depth, .target_loop_id = UINT32_MAX});
    ErrStmtBuf dbuf;
    el_buf_init(&dbuf);
    el_buf_push(&dbuf, if_id, a);
    uint32_t dstart = 0, dcount = 0;
    el_commit_children(el, &dbuf, &dstart, &dcount);
    el_buf_free(&dbuf);
    a->statements[stmt_id].kind = DYN_STMT_DEFER;
    a->statements[stmt_id].defer_block = true;
    a->statements[stmt_id].body_start = dstart;
    a->statements[stmt_id].body_count = dcount;
    el_buf_push(out, stmt_id, a);
    return;
  }
  if (st.kind == DYN_STMT_DEFER) {
    uint32_t bs = st.body_start, bc = st.body_count;
    el_lower_block(el, &bs, &bc, loop_depth);
    a->statements[stmt_id].body_start = bs;
    a->statements[stmt_id].body_count = bc;
    el_buf_push(out, stmt_id, a);
    return;
  }
  if (st.kind == DYN_STMT_CASE && st.expression != DYN_NO_EXPR &&
      sema_type_is_error_union(a, a->expressions[st.expression].type)) {
    el_lower_union_case(el, stmt_id, out, loop_depth);
    return;
  }
  if (st.kind == DYN_STMT_CASE) {
    DynExprId subj = el_lower_expr(el, st.expression, out, loop_depth);
    a->statements[stmt_id].expression = subj;
    for (uint32_t i = 0; i < st.case_arm_count; ++i) {
      uint32_t ai = st.case_arm_start + i;
      uint32_t bs = a->case_arms[ai].body_start, bc = a->case_arms[ai].body_count;
      el_lower_block(el, &bs, &bc, loop_depth);
      a->case_arms[ai].body_start = bs;
      a->case_arms[ai].body_count = bc;
    }
    el_buf_push(out, stmt_id, a);
    return;
  }
  if (st.kind == DYN_STMT_IF) {
    if (!st.bare_block && el_is_enum_ne_bind(a, st.expression)) {
      uint32_t fs = st.body_start, fc = st.body_count;
      uint32_t os = st.else_start, oc = st.else_count;
      el_lower_block(el, &fs, &fc, loop_depth);
      el_lower_block(el, &os, &oc, loop_depth);
      el_emit_enum_ne_case(el, st.expression, os, oc, fs, fc, loop_depth, out);
      return;
    }
    if (!st.bare_block && el_cond_has_enum_binding(a, st.expression)) {
      DynExprId terms[64];
      uint32_t nterms = 0;
      el_flatten_and(a, st.expression, terms, &nterms, 64);
      uint32_t bs = st.body_start, bc = st.body_count;
      uint32_t es = st.else_start, ec = st.else_count;
      el_lower_block(el, &bs, &bc, loop_depth);
      el_lower_block(el, &es, &ec, loop_depth);
      if (ec > 0) {
        uint32_t matched = el_new_local(el, DYN_TYPE_BOOL);
        if (el->oom) return;
        el_buf_push(out, el_stmt_local(el, matched, DYN_TYPE_BOOL, el_expr_bool(el, false, st.span), st.span, loop_depth), a);
        ErrStmtBuf tb;
        el_buf_init(&tb);
        el_buf_push(&tb, el_stmt_assign_local(el, matched, el_expr_bool(el, true, st.span), st.span, loop_depth), a);
        for (uint32_t k = 0; k < bc; ++k) el_buf_push(&tb, a->children[bs + k], a);
        uint32_t tbs = 0, tbc = 0;
        el_commit_children(el, &tb, &tbs, &tbc);
        el_buf_free(&tb);
        el_wrap_cond_chain(el, terms, nterms, tbs, tbc, (uint32_t)a->child_count, 0, st.span, loop_depth, out);
        DynExprId not_m = sema_push_expr(a, (DynAstExpr){
            .kind = DYN_EXPR_UNARY, .op = DYN_OP_NOT, .type = DYN_TYPE_BOOL,
            .span = st.span, .left = el_expr_name(el, matched, DYN_TYPE_BOOL, st.span), .right = DYN_NO_EXPR});
        uint32_t else_if = el_push_stmt(el, (DynAstStmt){
            .kind = DYN_STMT_IF, .span = st.span, .expression = not_m, .target = DYN_NO_EXPR,
            .local_id = UINT32_MAX, .body_start = es, .body_count = ec,
            .loop_depth = loop_depth, .target_loop_id = UINT32_MAX});
        el_buf_push(out, else_if, a);
      } else {
        el_wrap_cond_chain(el, terms, nterms, bs, bc, (uint32_t)a->child_count, 0, st.span, loop_depth, out);
      }
      return;
    }
    DynExprId cond = el_lower_expr(el, st.expression, out, loop_depth);
    a->statements[stmt_id].expression = cond;
    uint32_t bs = st.body_start, bc = st.body_count;
    uint32_t es = st.else_start, ec = st.else_count;
    el_lower_block(el, &bs, &bc, loop_depth);
    el_lower_block(el, &es, &ec, loop_depth);
    a->statements[stmt_id].body_start = bs;
    a->statements[stmt_id].body_count = bc;
    a->statements[stmt_id].else_start = es;
    a->statements[stmt_id].else_count = ec;
    el_buf_push(out, stmt_id, a);
    return;
  }
  if (st.kind == DYN_STMT_FOR) {
    bool has_bind = !st.for_range && st.target == DYN_NO_EXPR &&
                    st.expression != DYN_NO_EXPR && el_cond_has_enum_binding(a, st.expression);
    if (has_bind) {
      DynExprId terms[64];
      uint32_t nterms = 0;
      el_flatten_and(a, st.expression, terms, &nterms, 64);
      uint32_t obs = st.body_start, obc = st.body_count;
      el_lower_block(el, &obs, &obc, loop_depth + 1);
      uint32_t brk = el_push_stmt(el, (DynAstStmt){
          .kind = DYN_STMT_BREAK, .span = st.span, .expression = DYN_NO_EXPR,
          .target = DYN_NO_EXPR, .local_id = UINT32_MAX,
          .loop_depth = loop_depth + 1, .target_loop_id = st.loop_id});
      ErrStmtBuf bblk;
      el_buf_init(&bblk);
      el_buf_push(&bblk, brk, a);
      uint32_t bbs = 0, bbc = 0;
      el_commit_children(el, &bblk, &bbs, &bbc);
      el_buf_free(&bblk);
      ErrStmtBuf body;
      el_buf_init(&body);
      el_wrap_cond_chain(el, terms, nterms, obs, obc, bbs, bbc, st.span, loop_depth + 1, &body);
      uint32_t nbs = 0, nbc = 0;
      el_commit_children(el, &body, &nbs, &nbc);
      el_buf_free(&body);
      a->statements[stmt_id].expression = DYN_NO_EXPR;
      a->statements[stmt_id].body_start = nbs;
      a->statements[stmt_id].body_count = nbc;
      el_buf_push(out, stmt_id, a);
      return;
    }
    bool cond_needs = !st.for_range && st.target == DYN_NO_EXPR &&
                      st.expression != DYN_NO_EXPR && el_needs_expr(el, st.expression);
    if (!cond_needs) {
      if (st.target != DYN_NO_EXPR) {
        DynExprId t = el_lower_expr(el, st.target, out, loop_depth);
        a->statements[stmt_id].target = t;
      }
      if (st.expression != DYN_NO_EXPR) {
        DynExprId e = el_lower_expr(el, st.expression, out, loop_depth);
        a->statements[stmt_id].expression = e;
      }
      uint32_t bs = st.body_start, bc = st.body_count;
      el_lower_block(el, &bs, &bc, loop_depth + 1);
      a->statements[stmt_id].body_start = bs;
      a->statements[stmt_id].body_count = bc;
    } else {
      /* Rewrite `for cond { body }` into `for { <cond_pre>; if !cond { break }; <body...> }`. */
      ErrStmtBuf body;
      el_buf_init(&body);
      DynExprId cond = el_lower_expr(el, st.expression, &body, loop_depth + 1);
      DynExprId ncond = sema_push_expr(a, (DynAstExpr){
          .kind = DYN_EXPR_UNARY, .op = DYN_OP_NOT, .type = DYN_TYPE_BOOL,
          .span = st.span, .left = cond, .right = DYN_NO_EXPR});
      uint32_t brk = el_push_stmt(el, (DynAstStmt){
          .kind = DYN_STMT_BREAK, .span = st.span, .expression = DYN_NO_EXPR,
          .target = DYN_NO_EXPR, .local_id = UINT32_MAX,
          .loop_depth = loop_depth + 1, .target_loop_id = st.loop_id});
      ErrStmtBuf bblk;
      el_buf_init(&bblk);
      el_buf_push(&bblk, brk, a);
      uint32_t bbs = 0, bbc = 0;
      el_commit_children(el, &bblk, &bbs, &bbc);
      el_buf_free(&bblk);
      uint32_t if_brk = el_push_stmt(el, (DynAstStmt){
          .kind = DYN_STMT_IF, .span = st.span, .expression = ncond, .target = DYN_NO_EXPR,
          .local_id = UINT32_MAX, .body_start = bbs, .body_count = bbc,
          .loop_depth = loop_depth + 1, .target_loop_id = UINT32_MAX});
      el_buf_push(&body, if_brk, a);
      uint32_t obs = st.body_start, obc = st.body_count;
      el_lower_block(el, &obs, &obc, loop_depth + 1);
      for (uint32_t k = 0; k < obc; ++k) el_buf_push(&body, a->children[obs + k], a);
      uint32_t nbs = 0, nbc = 0;
      el_commit_children(el, &body, &nbs, &nbc);
      el_buf_free(&body);
      a->statements[stmt_id].expression = DYN_NO_EXPR;
      a->statements[stmt_id].for_broken = true;
      a->statements[stmt_id].body_start = nbs;
      a->statements[stmt_id].body_count = nbc;
    }
    el_buf_push(out, stmt_id, a);
    return;
  }
  if (st.kind == DYN_STMT_YIELD) {
    if (el->yield_depth == 0) return;
    ElYieldTarget y = el->yield_stack[el->yield_depth - 1];
    DynExprId val = el_lower_expr(el, st.expression, out, loop_depth);
    if (y.val_local != UINT32_MAX) {
      DynType vt = a->expressions[val].type;
      if (vt != y.out_t && vt != DYN_TYPE_ERROR && y.out_t != DYN_TYPE_ERROR)
        val = sema_convert_expr(a, val, y.out_t);
      el_buf_push(out, el_stmt_assign_local(el, y.val_local, val, st.span, loop_depth), a);
    }
    uint32_t brk = el_push_stmt(el, (DynAstStmt){
        .kind = DYN_STMT_BREAK, .span = st.span, .expression = DYN_NO_EXPR,
        .target = DYN_NO_EXPR, .local_id = UINT32_MAX,
        .loop_depth = loop_depth, .target_loop_id = y.loop_id});
    el_buf_push(out, brk, a);
    return;
  }
  if (st.kind == DYN_STMT_EXPR && st.expression != DYN_NO_EXPR) {
    DynExprKind ek = a->expressions[st.expression].kind;
    DynType et = a->expressions[st.expression].type;
    if (ek == DYN_EXPR_TIE) return;
    if (ek == DYN_EXPR_RACE_SYNC) {
      if (el->race_sync_fn != UINT32_MAX) {
        DynExprId call = sema_push_expr(a, (DynAstExpr){
            .kind = DYN_EXPR_CALL, .type = DYN_TYPE_VOID, .span = st.span,
            .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .integer = el->race_sync_fn,
            .item_start = (uint32_t)a->item_count, .item_count = 0});
        if (call != DYN_NO_EXPR) {
          a->statements[stmt_id].expression = call;
          el_buf_push(out, stmt_id, a);
        }
      }
      return;
    }
    DynExprId lowered = el_lower_expr(el, st.expression, out, loop_depth);
    if ((ek == DYN_EXPR_TRY || ek == DYN_EXPR_CATCH) && et == DYN_TYPE_VOID)
      return; /* Lowered case statement already emitted into `out`. */
    a->statements[stmt_id].expression = lowered;
    el_buf_push(out, stmt_id, a);
    return;
  }
  if (st.target != DYN_NO_EXPR) {
    if (el->instrument_race && st.kind == DYN_STMT_ASSIGN) {
      DynAstExpr tcopy = a->expressions[st.target];
      if (tcopy.kind == DYN_EXPR_GLOBAL && tcopy.integer < a->global_count &&
          !a->globals[tcopy.integer].is_const) {
        DynExprId g2 = sema_push_expr(a, tcopy);
        el_emit_race_call(el, true, el_expr_addr_of(el, g2, tcopy.type, true, st.span), st.span, out, loop_depth);
      } else if (tcopy.kind == DYN_EXPR_UNARY && tcopy.op == DYN_OP_DEREF && tcopy.left != DYN_NO_EXPR) {
        DynExprId p_expr = el_lower_expr(el, tcopy.left, out, loop_depth);
        DynType p_t = a->expressions[p_expr].type;
        uint32_t p_loc = el_new_local(el, p_t);
        if (!el->oom) {
          el_buf_push(out, el_stmt_local(el, p_loc, p_t, p_expr, st.span, loop_depth), a);
          el_emit_race_call(el, true, el_expr_name(el, p_loc, p_t, st.span), st.span, out, loop_depth);
          DynExprId name_e = el_expr_name(el, p_loc, p_t, st.span);
          a->expressions[st.target].left = name_e;
        }
      } else if (tcopy.kind == DYN_EXPR_FIELD && tcopy.left != DYN_NO_EXPR &&
                 dyn_type_is_pointer(a->expressions[tcopy.left].type)) {
        DynExprId p_expr = el_lower_expr(el, tcopy.left, out, loop_depth);
        DynType p_t = a->expressions[p_expr].type;
        uint32_t p_loc = el_new_local(el, p_t);
        if (!el->oom) {
          el_buf_push(out, el_stmt_local(el, p_loc, p_t, p_expr, st.span, loop_depth), a);
          DynExprId addr;
          if (el_field_is_packed(a, p_t)) {
            addr = el_expr_name(el, p_loc, p_t, st.span);
          } else {
            DynAstExpr fc = tcopy;
            fc.left = el_expr_name(el, p_loc, p_t, st.span);
            DynExprId f2 = sema_push_expr(a, fc);
            addr = el_expr_addr_of(el, f2, tcopy.type, true, st.span);
          }
          el_emit_race_call(el, true, addr, st.span, out, loop_depth);
          DynExprId name_e = el_expr_name(el, p_loc, p_t, st.span);
          a->expressions[st.target].left = name_e;
        }
      } else if (tcopy.kind == DYN_EXPR_INDEX && tcopy.left != DYN_NO_EXPR && tcopy.right != DYN_NO_EXPR &&
                 dyn_type_is_slice(a->expressions[tcopy.left].type)) {
        DynExprId s_expr = el_lower_expr(el, tcopy.left, out, loop_depth);
        DynExprId i_expr = el_lower_expr(el, tcopy.right, out, loop_depth);
        DynType s_t = a->expressions[s_expr].type, i_t = a->expressions[i_expr].type;
        uint32_t s_loc = el_new_local(el, s_t);
        uint32_t i_loc = el_new_local(el, i_t);
        if (!el->oom) {
          el_buf_push(out, el_stmt_local(el, s_loc, s_t, s_expr, st.span, loop_depth), a);
          el_buf_push(out, el_stmt_local(el, i_loc, i_t, i_expr, st.span, loop_depth), a);
          DynAstExpr ic = tcopy;
          ic.left = el_expr_name(el, s_loc, s_t, st.span);
          ic.right = el_expr_name(el, i_loc, i_t, st.span);
          DynExprId idx2 = sema_push_expr(a, ic);
          el_emit_race_call(el, true, el_expr_addr_of(el, idx2, tcopy.type, true, st.span), st.span, out, loop_depth);
          DynExprId s_name = el_expr_name(el, s_loc, s_t, st.span);
          DynExprId i_name = el_expr_name(el, i_loc, i_t, st.span);
          a->expressions[st.target].left = s_name;
          a->expressions[st.target].right = i_name;
        }
      } else {
        bool prev_addr = el->in_addr;
        el->in_addr = true;
        DynExprId t = el_lower_expr(el, st.target, out, loop_depth);
        el->in_addr = prev_addr;
        a->statements[stmt_id].target = t;
      }
    } else {
      bool rhs_needs = st.expression != DYN_NO_EXPR && el_needs_expr(el, st.expression);
      bool prev_addr = el->in_addr;
      el->in_addr = true;
      DynExprId t = el_lower_expr(el, st.target, out, loop_depth);
      el->in_addr = prev_addr;
      /* Rule 15: assignment target subexpressions evaluate before RHS. */
      if (rhs_needs && t != DYN_NO_EXPR && !el->oom) {
        DynAstExpr tc = a->expressions[t];
        if (tc.kind == DYN_EXPR_INDEX) {
          if (tc.left != DYN_NO_EXPR && dyn_type_is_slice(a->expressions[tc.left].type)) {
            DynExprId hl = el_hoist_val(el, tc.left, out, loop_depth);
            a->expressions[t].left = hl;
          }
          if (tc.right != DYN_NO_EXPR) {
            DynExprId hr = el_hoist_val(el, tc.right, out, loop_depth);
            a->expressions[t].right = hr;
          }
        } else if (tc.kind == DYN_EXPR_FIELD && tc.left != DYN_NO_EXPR &&
                   dyn_type_is_pointer(a->expressions[tc.left].type)) {
          DynExprId hl = el_hoist_val(el, tc.left, out, loop_depth);
          a->expressions[t].left = hl;
        } else if (tc.kind == DYN_EXPR_UNARY && tc.op == DYN_OP_DEREF && tc.left != DYN_NO_EXPR) {
          DynExprId hl = el_hoist_val(el, tc.left, out, loop_depth);
          a->expressions[t].left = hl;
        }
      }
      a->statements[stmt_id].target = t;
    }
  }
  if (st.kind == DYN_STMT_ASSIGN && st.target == DYN_NO_EXPR && st.local_id == UINT32_MAX &&
      st.expression != DYN_NO_EXPR &&
      a->expressions[st.expression].kind == DYN_EXPR_CATCH &&
      a->expressions[st.expression].boolean) {
    /* Discarded block-catch (`_ = expr catch { ... }`): lower as void without copying the ok payload.
       (Any region-owning ok payload was already rewritten by sema_regions into a local + destroy.) */
    DynAstExpr copy = a->expressions[st.expression];
    DynExprId operand = el_lower_expr(el, copy.left, out, loop_depth);
    DynType op_t = a->expressions[operand].type;
    if (!sema_type_is_fallible(a, op_t)) return;
    DynAstEnum in_en = a->enums[op_t - DYN_TYPE_ENUM_BASE];
    uint32_t err_start = copy.item_start, err_count = copy.item_count;
    el_lower_block(el, &err_start, &err_count, loop_depth);
    if (!el_reserve_arms(a, 2) || !el_reserve_patterns(a, 2)) { el->oom = true; return; }
    uint32_t p0 = (uint32_t)a->pattern_count;
    a->patterns[a->pattern_count++] = (DynAstPattern){
        .span = copy.span, .first = DYN_NO_EXPR, .last = DYN_NO_EXPR,
        .variant = in_en.variant_start + 0, .is_enum = true};
    uint32_t p1 = (uint32_t)a->pattern_count;
    a->patterns[a->pattern_count++] = (DynAstPattern){
        .span = copy.span, .first = DYN_NO_EXPR, .last = DYN_NO_EXPR,
        .variant = in_en.variant_start + 1, .is_enum = true};
    uint32_t astart = (uint32_t)a->case_arm_count;
    a->case_arms[a->case_arm_count++] = (DynAstCaseArm){
        .span = copy.span, .pattern_start = p0, .pattern_count = 1,
        .body_start = 0, .body_count = 0, .local_id = UINT32_MAX};
    a->case_arms[a->case_arm_count++] = (DynAstCaseArm){
        .span = copy.span, .pattern_start = p1, .pattern_count = 1,
        .body_start = err_start, .body_count = err_count, .local_id = copy.catch_local};
    uint32_t cstmt = el_push_stmt(el, (DynAstStmt){
        .kind = DYN_STMT_CASE, .span = copy.span, .expression = operand, .target = DYN_NO_EXPR,
        .local_id = UINT32_MAX, .case_arm_start = astart, .case_arm_count = 2,
        .loop_depth = loop_depth, .target_loop_id = UINT32_MAX});
    el_buf_push(out, cstmt, a);
    return;
  }
  if (st.expression != DYN_NO_EXPR) {
    DynExprId e = el_lower_expr(el, st.expression, out, loop_depth);
    a->statements[stmt_id].expression = e;
  }
  el_buf_push(out, stmt_id, a);
}

static void el_lower_stmt_list(ErrLower *el, const uint32_t *ids, uint32_t count,
                               uint32_t *out_start, uint32_t *out_count, uint32_t loop_depth) {
  ErrStmtBuf out;
  el_buf_init(&out);
  for (uint32_t i = 0; i < count && !el->oom; ++i) {
    DynAstStmt st = el->a->statements[ids[i]];
    if (st.kind == DYN_STMT_IF && !st.bare_block && st.else_count == 0 &&
        el_is_enum_ne_bind(el->a, st.expression)) {
      uint32_t fs = st.body_start, fc = st.body_count;
      el_lower_block(el, &fs, &fc, loop_depth);
      uint32_t rs = (uint32_t)el->a->child_count, rc = 0;
      if (i + 1 < count)
        el_lower_stmt_list(el, ids + i + 1, count - (i + 1), &rs, &rc, loop_depth);
      el_emit_enum_ne_case(el, st.expression, rs, rc, fs, fc, loop_depth, &out);
      break;
    }
    el_lower_stmt(el, ids[i], &out, loop_depth);
  }
  el_commit_children(el, &out, out_start, out_count);
  el_buf_free(&out);
}

static void el_lower_block(ErrLower *el, uint32_t *start, uint32_t *count, uint32_t loop_depth) {
  if (!*count || el->oom) return;
  uint32_t orig_start = *start, orig_count = *count;
  uint32_t local_ids[32];
  uint32_t *ids = orig_count <= 32 ? local_ids : malloc(orig_count * sizeof(uint32_t));
  if (!ids) { el->oom = true; el->a->allocation_failed = true; return; }
  memcpy(ids, el->a->children + orig_start, orig_count * sizeof(uint32_t));
  el_lower_stmt_list(el, ids, orig_count, start, count, loop_depth);
  if (ids != local_ids) free(ids);
}

static bool sema_fn_needs_error_lowering(const DynAstProgram *a, const DynAstFn *fn, bool *has_errdefer) {
  *has_errdefer = false;
  bool needs = sema_type_is_fallible(a, fn->return_type);
  if (el_block_scan(a, fn->body_start, fn->body_count, has_errdefer, false, 0)) needs = true;
  return needs;
}

/* --check-memory: each call keeps the locals whose address it takes in a
   debug frame of fresh pages instead of on the stack, and gives the pages
   back when it returns without ever handing their addresses out again. An
   address that outlives its call then faults at its first use. Only the
   program's own functions on systems with page protection get one; the
   locals are declared with `name := value` or `name: T` and are not
   parameters, constants or loop variables. */
typedef struct {
  uint32_t frame_fn, frame_end_fn, zero_fn;
  uint32_t local_start, local_count;
  /* Per local of the function: 1 address taken, 2 declared by a statement. */
  unsigned char *flags;
  /* Per local: its pointer into the frame, or UINT32_MAX, and its size. */
  uint32_t *slot;
  uint64_t *sizes;
} ElFrame;

static uint32_t el_address_root(const DynAstProgram *a, DynExprId id, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 64) return UINT32_MAX;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_NAME) return (uint32_t)e->integer;
  if (e->kind == DYN_EXPR_FIELD && e->left != DYN_NO_EXPR &&
      !dyn_type_is_pointer(sema_underlying_type((DynAstProgram *)a, a->expressions[e->left].type)))
    return el_address_root(a, e->left, depth + 1);
  if (e->kind == DYN_EXPR_INDEX && e->left != DYN_NO_EXPR &&
      dyn_type_is_array(sema_underlying_type((DynAstProgram *)a, a->expressions[e->left].type)))
    return el_address_root(a, e->left, depth + 1);
  return UINT32_MAX;
}
static void el_frame_mark(ElFrame *f, uint32_t local, unsigned char flag) {
  if (local != UINT32_MAX && local >= f->local_start && local - f->local_start < f->local_count)
    f->flags[local - f->local_start] |= flag;
}
static void el_frame_scan_block(const DynAstProgram *a, ElFrame *f, uint32_t start, uint32_t count, unsigned depth);
static void el_frame_scan_expr(const DynAstProgram *a, ElFrame *f, DynExprId id, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 512) return;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS)
    el_frame_mark(f, el_address_root(a, e->left, 0), 1);
  if (e->kind == DYN_EXPR_SLICE && e->left != DYN_NO_EXPR &&
      dyn_type_is_array(sema_underlying_type((DynAstProgram *)a, a->expressions[e->left].type)))
    el_frame_mark(f, el_address_root(a, e->left, 0), 1);
  el_frame_scan_expr(a, f, e->left, depth + 1);
  el_frame_scan_expr(a, f, e->right, depth + 1);
  if (e->kind == DYN_EXPR_SLICE) el_frame_scan_expr(a, f, (DynExprId)e->integer, depth + 1);
  if (dyn_expr_has_block(e))
    el_frame_scan_block(a, f, e->item_start, e->item_count, depth + 1);
  else
    for (uint32_t i = 0; i < e->item_count; ++i)
      el_frame_scan_expr(a, f, a->items[e->item_start + i].expression, depth + 1);
}
static void el_frame_scan_block(const DynAstProgram *a, ElFrame *f, uint32_t start, uint32_t count, unsigned depth) {
  if (depth > 512) return;
  for (uint32_t i = 0; i < count; ++i) {
    const DynAstStmt *st = &a->statements[a->children[start + i]];
    if (st->kind == DYN_STMT_LOCAL) el_frame_mark(f, st->local_id, 2);
    el_frame_scan_expr(a, f, st->expression, depth + 1);
    el_frame_scan_expr(a, f, st->target, depth + 1);
    el_frame_scan_block(a, f, st->body_start, st->body_count, depth + 1);
    el_frame_scan_block(a, f, st->else_start, st->else_count, depth + 1);
    if (st->kind == DYN_STMT_CASE)
      for (uint32_t j = 0; j < st->case_arm_count; ++j) {
        const DynAstCaseArm *arm = &a->case_arms[st->case_arm_start + j];
        el_frame_scan_block(a, f, arm->body_start, arm->body_count, depth + 1);
      }
  }
}
/* *slot, read as the local it stands for. */
static DynExprId el_frame_deref(ErrLower *el, uint32_t pointer, DynType type, DynSpan span) {
  DynExprId name = el_expr_name(el, pointer, sema_intern_pointer(el->a, type, false), span);
  if (name == DYN_NO_EXPR) return DYN_NO_EXPR;
  DynExprId id = sema_push_expr(el->a, (DynAstExpr){
      .kind = DYN_EXPR_UNARY, .op = DYN_OP_DEREF, .type = type, .span = span,
      .left = name, .right = DYN_NO_EXPR});
  if (id == DYN_NO_EXPR) el->oom = true;
  return id;
}
static DynExprId el_frame_usize(ErrLower *el, uint64_t value, DynSpan span) {
  DynExprId id = sema_push_expr(el->a, (DynAstExpr){
      .kind = DYN_EXPR_INT, .type = DYN_TYPE_USIZE, .span = span,
      .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .integer = value});
  if (id == DYN_NO_EXPR) el->oom = true;
  return id;
}
static DynExprId el_frame_call(ErrLower *el, uint32_t fn, const DynExprId *args, uint32_t count,
                               DynType type, DynSpan span) {
  DynAstProgram *a = el->a;
  uint32_t start = (uint32_t)a->item_count;
  for (uint32_t i = 0; i < count; ++i) {
    if (args[i] == DYN_NO_EXPR || !el_reserve_item(a)) { el->oom = true; return DYN_NO_EXPR; }
    a->items[a->item_count++] = (DynAstItem){.expression = args[i], .field_index = UINT32_MAX};
  }
  DynExprId id = sema_push_expr(a, (DynAstExpr){
      .kind = DYN_EXPR_CALL, .type = type, .span = span, .left = DYN_NO_EXPR,
      .right = DYN_NO_EXPR, .integer = fn, .item_start = start, .item_count = count});
  if (id == DYN_NO_EXPR) el->oom = true;
  return id;
}
static void el_frame_rewrite_block(ErrLower *el, ElFrame *f, uint32_t start, uint32_t count, unsigned depth);
static void el_frame_rewrite_expr(ErrLower *el, ElFrame *f, DynExprId id, unsigned depth) {
  DynAstProgram *a = el->a;
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 512 || el->oom) return;
  if (a->expressions[id].kind == DYN_EXPR_NAME) {
    uint64_t local = a->expressions[id].integer;
    if (local >= f->local_start && local - f->local_start < f->local_count &&
        f->slot[local - f->local_start] != UINT32_MAX) {
      DynType type = a->expressions[id].type;
      DynExprId name = el_expr_name(el, f->slot[local - f->local_start],
                                    sema_intern_pointer(a, type, false), a->expressions[id].span);
      if (name == DYN_NO_EXPR) return;
      DynAstExpr *e = &a->expressions[id];
      e->kind = DYN_EXPR_UNARY;
      e->op = DYN_OP_DEREF;
      e->left = name;
      e->right = DYN_NO_EXPR;
    }
    return;
  }
  DynExprId left = a->expressions[id].left, right = a->expressions[id].right;
  DynExprKind kind = a->expressions[id].kind;
  bool block = dyn_expr_has_block(&a->expressions[id]);
  uint32_t item_start = a->expressions[id].item_start, item_count = a->expressions[id].item_count;
  uint64_t upper = a->expressions[id].integer;
  el_frame_rewrite_expr(el, f, left, depth + 1);
  el_frame_rewrite_expr(el, f, right, depth + 1);
  if (kind == DYN_EXPR_SLICE) el_frame_rewrite_expr(el, f, (DynExprId)upper, depth + 1);
  if (block)
    el_frame_rewrite_block(el, f, item_start, item_count, depth + 1);
  else
    for (uint32_t i = 0; i < item_count; ++i)
      el_frame_rewrite_expr(el, f, a->items[item_start + i].expression, depth + 1);
}
static void el_frame_rewrite_block(ErrLower *el, ElFrame *f, uint32_t start, uint32_t count, unsigned depth) {
  DynAstProgram *a = el->a;
  if (depth > 512) return;
  for (uint32_t i = 0; i < count && !el->oom; ++i) {
    uint32_t sid = a->children[start + i];
    el_frame_rewrite_expr(el, f, a->statements[sid].expression, depth + 1);
    el_frame_rewrite_expr(el, f, a->statements[sid].target, depth + 1);
    DynAstStmt st = a->statements[sid];
    uint32_t local = st.local_id;
    bool framed = local != UINT32_MAX && local >= f->local_start && local - f->local_start < f->local_count &&
                  f->slot[local - f->local_start] != UINT32_MAX &&
                  (st.kind == DYN_STMT_LOCAL || st.kind == DYN_STMT_ASSIGN);
    if (framed) {
      DynType type = a->locals[local].type;
      uint32_t pointer = f->slot[local - f->local_start];
      if (st.kind == DYN_STMT_LOCAL && st.expression == DYN_NO_EXPR) {
        /* name: T zeroes the local each time the declaration runs. */
        DynExprId address = sema_push_expr(a, (DynAstExpr){
            .kind = DYN_EXPR_CAST, .type = DYN_TYPE_USIZE, .span = st.span,
            .left = el_expr_name(el, pointer, sema_intern_pointer(a, type, false), st.span),
            .right = DYN_NO_EXPR});
        DynExprId args[2] = {address, el_frame_usize(el, f->sizes[local - f->local_start], st.span)};
        DynExprId call = el_frame_call(el, f->zero_fn, args, 2, DYN_TYPE_VOID, st.span);
        DynAstStmt *out = &a->statements[sid];
        out->kind = DYN_STMT_EXPR;
        out->expression = call;
        out->target = DYN_NO_EXPR;
        out->local_id = UINT32_MAX;
      } else {
        DynExprId target = el_frame_deref(el, pointer, type, st.span);
        DynAstStmt *out = &a->statements[sid];
        if (st.kind == DYN_STMT_LOCAL) out->assignment_op = DYN_OP_NONE;
        out->kind = DYN_STMT_ASSIGN;
        out->target = target;
        out->local_id = UINT32_MAX;
      }
    }
    el_frame_rewrite_block(el, f, st.body_start, st.body_count, depth + 1);
    el_frame_rewrite_block(el, f, st.else_start, st.else_count, depth + 1);
    if (st.kind == DYN_STMT_CASE)
      for (uint32_t j = 0; j < st.case_arm_count; ++j) {
        DynAstCaseArm arm = a->case_arms[st.case_arm_start + j];
        el_frame_rewrite_block(el, f, arm.body_start, arm.body_count, depth + 1);
      }
  }
}
/* Moves the function's address-taken locals into a debug frame and pushes
   the statements that open and close it onto prefix. */
static void el_debug_frame(ErrLower *el, Sema *sema, ElFrame *f, ErrStmtBuf *prefix) {
  DynAstProgram *a = el->a;
  DynAstFn *fn = &a->functions[el->fn_id];
  f->local_start = fn->local_start;
  f->local_count = fn->local_count;
  if (!f->local_count) return;
  f->flags = calloc(f->local_count, 1);
  f->slot = malloc(f->local_count * sizeof(*f->slot));
  if (!f->flags || !f->slot) { el->oom = true; return; }
  el_frame_scan_block(a, f, fn->body_start, fn->body_count, 0);
  uint64_t total = 0;
  bool any = false;
  uint64_t *offsets = calloc(f->local_count, sizeof(*offsets));
  uint64_t *sizes = f->sizes = calloc(f->local_count, sizeof(*sizes));
  if (!offsets || !sizes) { free(offsets); el->oom = true; return; }
  for (uint32_t i = 0; i < f->local_count; ++i) {
    f->slot[i] = UINT32_MAX;
    if (f->flags[i] != 3) continue;
    uint32_t local = f->local_start + i;
    if (local < fn->local_start + fn->param_count) continue;
    const DynAstLocal *l = &a->locals[local];
    if (l->is_const || l->loop_variable || l->type == DYN_TYPE_ERROR || l->type == DYN_TYPE_VOID) continue;
    uint64_t size = sema_type_layout(sema, a, l->type, false);
    uint64_t align = sema_type_layout(sema, a, l->type, true);
    if (!size || !align) continue;
    total = (total + align - 1) / align * align;
    offsets[i] = total;
    sizes[i] = size;
    total += size;
    any = true;
  }
  if (!any) { free(offsets); return; }
  DynSpan span = fn->span;
  uint32_t base = el_new_local(el, DYN_TYPE_USIZE);
  if (el->oom) { free(offsets); return; }
  DynExprId size_arg = el_frame_usize(el, total, span);
  DynExprId open = el_frame_call(el, f->frame_fn, &size_arg, 1, DYN_TYPE_USIZE, span);
  el_buf_push(prefix, el_stmt_local(el, base, DYN_TYPE_USIZE, open, span, 0), a);
  /* defer dyn_debug_frame_end(base, total): first in, so it runs last. */
  DynExprId end_args[2] = {el_expr_name(el, base, DYN_TYPE_USIZE, span), el_frame_usize(el, total, span)};
  DynExprId close = el_frame_call(el, f->frame_end_fn, end_args, 2, DYN_TYPE_VOID, span);
  uint32_t close_stmt = el_push_stmt(el, (DynAstStmt){
      .kind = DYN_STMT_EXPR, .span = span, .expression = close, .target = DYN_NO_EXPR,
      .local_id = UINT32_MAX, .loop_depth = 0, .target_loop_id = UINT32_MAX});
  ErrStmtBuf body;
  el_buf_init(&body);
  el_buf_push(&body, close_stmt, a);
  uint32_t body_start = 0, body_count = 0;
  el_commit_children(el, &body, &body_start, &body_count);
  el_buf_free(&body);
  el_buf_push(prefix, el_push_stmt(el, (DynAstStmt){
      .kind = DYN_STMT_DEFER, .span = span, .expression = DYN_NO_EXPR, .target = DYN_NO_EXPR,
      .local_id = UINT32_MAX, .body_start = body_start, .body_count = body_count,
      .loop_depth = 0, .target_loop_id = UINT32_MAX}), a);
  for (uint32_t i = 0; i < f->local_count && !el->oom; ++i) {
    if (!sizes[i]) continue;
    uint32_t local = f->local_start + i;
    DynType type = a->locals[local].type;
    DynType pointer_type = sema_intern_pointer(a, type, false);
    uint32_t pointer = el_new_local(el, pointer_type);
    if (el->oom) break;
    f->slot[i] = pointer;
    DynExprId sum = sema_push_expr(a, (DynAstExpr){
        .kind = DYN_EXPR_BINARY, .op = DYN_OP_ADD, .type = DYN_TYPE_USIZE, .span = span,
        .left = el_expr_name(el, base, DYN_TYPE_USIZE, span), .right = el_frame_usize(el, offsets[i], span)});
    DynExprId cast = sema_push_expr(a, (DynAstExpr){
        .kind = DYN_EXPR_CAST, .type = pointer_type, .span = span, .left = sum, .right = DYN_NO_EXPR});
    if (sum == DYN_NO_EXPR || cast == DYN_NO_EXPR) { el->oom = true; break; }
    el_buf_push(prefix, el_stmt_local(el, pointer, pointer_type, cast, span, 0), a);
  }
  free(offsets);
  if (!el->oom) el_frame_rewrite_block(el, f, fn->body_start, fn->body_count, 0);
}

static void sema_lower_errors_function(Sema *sema, DynAstProgram *a, uint32_t fn_id, bool has_errdefer,
                                       bool instrument_race, uint32_t race_read_fn,
                                       uint32_t race_write_fn, uint32_t race_sync_fn,
                                       uint32_t str_eq_fn,
                                       uint32_t set_memory_checks_fn,
                                       uint32_t memory_exit_fn, uint32_t set_region_stats_fn,
                                       uint32_t report_region_stats_fn, const uint32_t *frame_fns,
                                       uint8_t *scan_memo, uint32_t scan_len) {
  DynAstFn *fn = &a->functions[fn_id];
  bool is_fall = sema_type_is_fallible(a, fn->return_type);
  bool is_fall_main = fn->is_main && is_fall;
  ErrLower el = {
      .a = a, .fn_id = fn_id, .fn_ret = fn->return_type, .fn_fallible = is_fall,
      .fn_is_fallible_main = is_fall_main,
      .fn_ok = is_fall ? a->enums[fn->return_type - DYN_TYPE_ENUM_BASE].ok_type : DYN_TYPE_VOID,
      .fn_err = is_fall ? a->enums[fn->return_type - DYN_TYPE_ENUM_BASE].err_type : DYN_TYPE_VOID,
      .failed_local = UINT32_MAX,
      .instrument_race = instrument_race,
      .race_read_fn = race_read_fn,
      .race_write_fn = race_write_fn,
      .race_sync_fn = race_sync_fn,
      .str_eq_fn = str_eq_fn,
      .scan_memo = scan_memo,
      .scan_len = scan_len};
  if (has_errdefer) {
    el.failed_local = el_new_local(&el, DYN_TYPE_BOOL);
    if (el.oom) return;
  }
  ErrStmtBuf frame_prefix;
  el_buf_init(&frame_prefix);
  if (frame_fns) {
    ElFrame frame = {.frame_fn = frame_fns[0], .frame_end_fn = frame_fns[1], .zero_fn = frame_fns[2]};
    el_debug_frame(&el, sema, &frame, &frame_prefix);
    free(frame.flags);
    free(frame.slot);
    free(frame.sizes);
    fn = &a->functions[fn_id];
    if (el.oom) { el_buf_free(&frame_prefix); return; }
  }
  uint32_t bs = fn->body_start, bc = fn->body_count;
  el_lower_block(&el, &bs, &bc, 0);
  if (el.oom) { el_buf_free(&frame_prefix); return; }
  bool prepend_failed = el.failed_local != UINT32_MAX;
  bool prepend_memory_checks = fn->is_main && set_memory_checks_fn != UINT32_MAX;
  bool prepend_region_stats = fn->is_main && set_region_stats_fn != UINT32_MAX;
  bool append_ok = is_fall && el.fn_ok == DYN_TYPE_VOID;
  if (prepend_failed || prepend_memory_checks || prepend_region_stats || append_ok || frame_prefix.count) {
    ErrStmtBuf full;
    el_buf_init(&full);
    DynSpan fspan = a->functions[fn_id].span;
    if (prepend_region_stats) {
      DynExprId one = sema_push_expr(a, (DynAstExpr){
          .kind = DYN_EXPR_INT, .type = DYN_TYPE_U64, .span = fspan,
          .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .integer = 1});
      if (one != DYN_NO_EXPR && el_reserve_item(a)) {
        uint32_t istart = (uint32_t)a->item_count;
        a->items[a->item_count++] = (DynAstItem){.expression = one, .field_index = UINT32_MAX};
        DynExprId call = sema_push_expr(a, (DynAstExpr){
            .kind = DYN_EXPR_CALL, .type = DYN_TYPE_VOID, .span = fspan,
            .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .integer = set_region_stats_fn,
            .item_start = istart, .item_count = 1});
        if (call != DYN_NO_EXPR)
          el_buf_push(&full, el_push_stmt(&el, (DynAstStmt){
              .kind = DYN_STMT_EXPR, .span = fspan, .expression = call,
              .target = DYN_NO_EXPR, .local_id = UINT32_MAX,
              .loop_depth = 0, .target_loop_id = UINT32_MAX}), a);
      }
      if (report_region_stats_fn != UINT32_MAX) {
        DynExprId report = sema_push_expr(a, (DynAstExpr){
            .kind = DYN_EXPR_CALL, .type = DYN_TYPE_VOID, .span = fspan,
            .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .integer = report_region_stats_fn,
            .item_start = (uint32_t)a->item_count, .item_count = 0});
        uint32_t report_stmt = report == DYN_NO_EXPR ? UINT32_MAX : el_push_stmt(&el, (DynAstStmt){
            .kind = DYN_STMT_EXPR, .span = fspan, .expression = report,
            .target = DYN_NO_EXPR, .local_id = UINT32_MAX,
            .loop_depth = 0, .target_loop_id = UINT32_MAX});
        if (report_stmt != UINT32_MAX) {
          ErrStmtBuf body;
          el_buf_init(&body);
          el_buf_push(&body, report_stmt, a);
          uint32_t body_start = 0, body_count = 0;
          el_commit_children(&el, &body, &body_start, &body_count);
          el_buf_free(&body);
          el_buf_push(&full, el_push_stmt(&el, (DynAstStmt){
              .kind = DYN_STMT_DEFER, .span = fspan, .expression = DYN_NO_EXPR,
              .target = DYN_NO_EXPR, .local_id = UINT32_MAX, .body_start = body_start,
              .body_count = body_count, .loop_depth = 0, .target_loop_id = UINT32_MAX}), a);
        }
      }
    }
    if (prepend_memory_checks) {
      DynExprId one = sema_push_expr(a, (DynAstExpr){
          .kind = DYN_EXPR_INT, .type = DYN_TYPE_U64, .span = fspan,
          .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .integer = 1});
      if (one != DYN_NO_EXPR && el_reserve_item(a)) {
        uint32_t istart = (uint32_t)a->item_count;
        a->items[a->item_count++] = (DynAstItem){.expression = one, .field_index = UINT32_MAX};
        DynExprId call = sema_push_expr(a, (DynAstExpr){
            .kind = DYN_EXPR_CALL, .type = DYN_TYPE_VOID, .span = fspan,
            .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .integer = set_memory_checks_fn,
            .item_start = istart, .item_count = 1});
        if (call != DYN_NO_EXPR)
          el_buf_push(&full, el_push_stmt(&el, (DynAstStmt){
              .kind = DYN_STMT_EXPR, .span = fspan, .expression = call,
              .target = DYN_NO_EXPR, .local_id = UINT32_MAX,
              .loop_depth = 0, .target_loop_id = UINT32_MAX}), a);
      }
      /* defer dyn_memory_exit(): the unreleased-arena report runs on every
         return from main. */
      if (memory_exit_fn != UINT32_MAX) {
        DynExprId report = sema_push_expr(a, (DynAstExpr){
            .kind = DYN_EXPR_CALL, .type = DYN_TYPE_VOID, .span = fspan,
            .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .integer = memory_exit_fn,
            .item_start = (uint32_t)a->item_count, .item_count = 0});
        uint32_t report_stmt = report == DYN_NO_EXPR ? UINT32_MAX : el_push_stmt(&el, (DynAstStmt){
            .kind = DYN_STMT_EXPR, .span = fspan, .expression = report,
            .target = DYN_NO_EXPR, .local_id = UINT32_MAX,
            .loop_depth = 0, .target_loop_id = UINT32_MAX});
        if (report_stmt != UINT32_MAX) {
          ErrStmtBuf body;
          el_buf_init(&body);
          el_buf_push(&body, report_stmt, a);
          uint32_t body_start = 0, body_count = 0;
          el_commit_children(&el, &body, &body_start, &body_count);
          el_buf_free(&body);
          el_buf_push(&full, el_push_stmt(&el, (DynAstStmt){
              .kind = DYN_STMT_DEFER, .span = fspan, .expression = DYN_NO_EXPR,
              .target = DYN_NO_EXPR, .local_id = UINT32_MAX, .body_start = body_start,
              .body_count = body_count, .loop_depth = 0, .target_loop_id = UINT32_MAX}), a);
        }
      }
    }
    for (uint32_t i = 0; i < frame_prefix.count; ++i)
      el_buf_push(&full, frame_prefix.data[i], a);
    if (prepend_failed)
      el_buf_push(&full, el_stmt_local(&el, el.failed_local, DYN_TYPE_BOOL, DYN_NO_EXPR, fspan, 0), a);
    for (uint32_t i = 0; i < bc; ++i)
      el_buf_push(&full, a->children[bs + i], a);
    if (append_ok) {
      if (is_fall_main) {
        DynExprId zero = sema_push_expr(a, (DynAstExpr){
            .kind = DYN_EXPR_INT, .type = DYN_TYPE_I32, .span = fspan,
            .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .integer = 0});
        el_buf_push(&full, el_stmt_return(&el, zero, fspan, 0), a);
      } else {
        DynAstEnum fn_en = a->enums[el.fn_ret - DYN_TYPE_ENUM_BASE];
        DynExprId ok_val = el_expr_enum(&el, el.fn_ret, fn_en.variant_start + 0, DYN_NO_EXPR, fspan);
        el_buf_push(&full, el_stmt_return(&el, ok_val, fspan, 0), a);
      }
    }
    el_commit_children(&el, &full, &bs, &bc);
    el_buf_free(&full);
  }
  el_buf_free(&frame_prefix);
  if (is_fall_main) a->functions[fn_id].return_type = DYN_TYPE_I32;
  a->functions[fn_id].body_start = bs;
  a->functions[fn_id].body_count = bc;
}

static void el_shift_expr_locals(DynAstProgram *a, DynExprId id, uint32_t old_start, uint32_t old_count, uint32_t new_start, unsigned depth);
static void el_shift_block_locals(DynAstProgram *a, uint32_t start, uint32_t count, uint32_t old_start, uint32_t old_count, uint32_t new_start, unsigned depth) {
  if (!count || depth > 512) return;
  for (uint32_t i = 0; i < count; ++i) {
    DynAstStmt *st = &a->statements[a->children[start + i]];
    if (st->local_id != UINT32_MAX && st->local_id >= old_start && st->local_id - old_start < old_count)
      st->local_id = st->local_id - old_start + new_start;
    if (st->expression != DYN_NO_EXPR)
      el_shift_expr_locals(a, st->expression, old_start, old_count, new_start, depth + 1);
    if (st->target != DYN_NO_EXPR)
      el_shift_expr_locals(a, st->target, old_start, old_count, new_start, depth + 1);
    if (st->body_count)
      el_shift_block_locals(a, st->body_start, st->body_count, old_start, old_count, new_start, depth + 1);
    if (st->else_count)
      el_shift_block_locals(a, st->else_start, st->else_count, old_start, old_count, new_start, depth + 1);
    if (st->kind == DYN_STMT_CASE) {
      for (uint32_t j = 0; j < st->case_arm_count; ++j) {
        DynAstCaseArm *arm = &a->case_arms[st->case_arm_start + j];
        if (arm->local_id != UINT32_MAX && arm->local_id >= old_start && arm->local_id - old_start < old_count)
          arm->local_id = arm->local_id - old_start + new_start;
        if (arm->body_count)
          el_shift_block_locals(a, arm->body_start, arm->body_count, old_start, old_count, new_start, depth + 1);
      }
    }
  }
}
static void el_shift_expr_locals(DynAstProgram *a, DynExprId id, uint32_t old_start, uint32_t old_count, uint32_t new_start, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 512) return;
  DynAstExpr *e = &a->expressions[id];
  switch (e->kind) {
  case DYN_EXPR_INT: case DYN_EXPR_FLOAT: case DYN_EXPR_BOOL: case DYN_EXPR_CHAR:
  case DYN_EXPR_STRING: case DYN_EXPR_NIL: case DYN_EXPR_GLOBAL:
  case DYN_EXPR_FUNCTION: case DYN_EXPR_INT128:
    return;
  case DYN_EXPR_NAME:
    if (e->integer >= old_start && e->integer - old_start < old_count)
      e->integer = e->integer - old_start + new_start;
    return;
  default:
    break;
  }
  if (((e->kind == DYN_EXPR_CATCH && e->boolean) ||
       (e->kind == DYN_EXPR_BINARY && e->enum_match)) &&
      e->catch_local != UINT32_MAX && e->catch_local >= old_start && e->catch_local - old_start < old_count)
    e->catch_local = e->catch_local - old_start + new_start;
  if (e->left != DYN_NO_EXPR)
    el_shift_expr_locals(a, e->left, old_start, old_count, new_start, depth + 1);
  if (e->right != DYN_NO_EXPR)
    el_shift_expr_locals(a, e->right, old_start, old_count, new_start, depth + 1);
  if (e->kind == DYN_EXPR_SLICE && (DynExprId)e->integer != DYN_NO_EXPR)
    el_shift_expr_locals(a, (DynExprId)e->integer, old_start, old_count, new_start, depth + 1);
  if (e->item_count) {
    if (dyn_expr_has_block(e)) {
      el_shift_block_locals(a, e->item_start, e->item_count, old_start, old_count, new_start, depth + 1);
    } else {
      for (uint32_t i = 0; i < e->item_count; ++i) {
        DynExprId sub = a->items[e->item_start + i].expression;
        if (sub != DYN_NO_EXPR)
          el_shift_expr_locals(a, sub, old_start, old_count, new_start, depth + 1);
      }
    }
  }
}
bool el_relocate_fn_locals(DynAstProgram *a, uint32_t fn_id) {
  DynAstFn *fn = &a->functions[fn_id];
  if (fn->local_start + fn->local_count == a->local_count) return true;
  uint32_t old_start = fn->local_start, old_count = fn->local_count;
  uint32_t new_start = (uint32_t)a->local_count;
  for (uint32_t i = 0; i < old_count; ++i) {
    if (!sema_reserve_local(a)) return false;
    a->locals[a->local_count++] = a->locals[old_start + i];
    a->locals[old_start + i] = (DynAstLocal){0};
  }
  fn->local_start = new_start;
  if (old_count) {
    for (uint32_t i = 0; i < fn->param_count; ++i) {
      DynAstParam *p = &a->params[fn->param_start + i];
      if (p->local_id != UINT32_MAX && p->local_id >= old_start && p->local_id - old_start < old_count)
        p->local_id = p->local_id - old_start + new_start;
    }
    if (fn->variadic && fn->variadic_local_id != UINT32_MAX &&
        fn->variadic_local_id >= old_start && fn->variadic_local_id - old_start < old_count)
      fn->variadic_local_id = fn->variadic_local_id - old_start + new_start;
    if (fn->in_region && fn->region_local_id != UINT32_MAX &&
        fn->region_local_id >= old_start && fn->region_local_id - old_start < old_count)
      fn->region_local_id = fn->region_local_id - old_start + new_start;
    for (size_t i = 0; i < a->expansion_count; ++i) {
      if (!a->expansions[i].global && a->expansions[i].target >= old_start &&
          a->expansions[i].target - old_start < old_count)
        a->expansions[i].target = a->expansions[i].target - old_start + new_start;
    }
    el_shift_block_locals(a, fn->body_start, fn->body_count, old_start, old_count, new_start, 0);
  }
  return true;
}

/* A function of the program's own, not std, vendor or the prelude. */
static bool el_program_function(const DynSource *s, DynSpan span) {
  if (!s || dyn_reflection_prelude_span(span, s) || dyn_source_in_prelude(s, span.start_byte)) return false;
  const char *path, *text; size_t length, at;
  dyn_source_position(s, span.start_byte, &path, &text, &length, &at);
  return path && !dyn_path_in_library(path) && !strstr(path, "/runtime/");
}
#ifndef _WIN32
typedef struct {
  const DynAstProgram *a;
  uint8_t *flags; /* bit 1: needs lowering, bit 2: has_errdefer */
  atomic_uint next;
} ElScanWave;
static void el_scan_worker(void *raw, unsigned id, unsigned total) {
  (void)id; (void)total;
  ElScanWave *w = raw;
  uint32_t fn_count = (uint32_t)w->a->function_count;
  for (;;) {
    uint32_t f = atomic_fetch_add(&w->next, 32);
    if (f >= fn_count) return;
    uint32_t end = f + 32 < fn_count ? f + 32 : fn_count;
    for (; f < end; ++f) {
      const DynAstFn *fn = &w->a->functions[f];
      if (fn->foreign || fn->interface_only || fn->is_generic) continue;
      bool has_errdefer = false;
      bool needs = sema_fn_needs_error_lowering(w->a, fn, &has_errdefer);
      w->flags[f] = (uint8_t)((needs ? 1u : 0u) | (has_errdefer ? 2u : 0u));
    }
  }
}
#endif
static uint32_t el_make_fuzz_hit_stmt(DynAstProgram *a, uint32_t cov_fn, uint32_t edge_id) {
  DynExprId arg = sema_push_expr(a, (DynAstExpr){
      .kind = DYN_EXPR_INT, .type = DYN_TYPE_U32, .integer = edge_id,
      .left = DYN_NO_EXPR, .right = DYN_NO_EXPR});
  if (arg == DYN_NO_EXPR) return UINT32_MAX;
  if (a->item_count == a->item_capacity) {
    size_t c = a->item_capacity ? a->item_capacity * 2 : 64;
    void *p = realloc(a->items, c * sizeof(*a->items));
    if (!p) { a->allocation_failed = true; return UINT32_MAX; }
    a->items = p; a->item_capacity = c;
  }
  uint32_t item_idx = (uint32_t)a->item_count++;
  a->items[item_idx] = (DynAstItem){.expression = arg};
  DynExprId call = sema_push_expr(a, (DynAstExpr){
      .kind = DYN_EXPR_CALL, .type = DYN_TYPE_VOID, .integer = cov_fn,
      .left = DYN_NO_EXPR, .right = DYN_NO_EXPR,
      .item_start = item_idx, .item_count = 1});
  if (call == DYN_NO_EXPR) return UINT32_MAX;
  if (!el_reserve_stmt(a)) { a->allocation_failed = true; return UINT32_MAX; }
  uint32_t sid = (uint32_t)a->statement_count++;
  a->statements[sid] = (DynAstStmt){
      .kind = DYN_STMT_EXPR, .expression = call, .target = DYN_NO_EXPR,
      .local_id = UINT32_MAX, .target_loop_id = UINT32_MAX};
  return sid;
}

static bool el_prepend_fuzz_hit(DynAstProgram *a, uint32_t cov_fn, uint32_t *edge_seq,
                                uint32_t *start, uint32_t *count) {
  uint32_t edge_id = (*edge_seq)++;
  uint32_t hit = el_make_fuzz_hit_stmt(a, cov_fn, edge_id);
  if (hit == UINT32_MAX) return false;
  uint32_t old_start = *start, old_count = *count;
  uint32_t new_count = old_count + 1;
  if (!el_reserve_children(a, new_count)) return false;
  uint32_t new_start = (uint32_t)a->child_count;
  a->children[a->child_count++] = hit;
  for (uint32_t i = 0; i < old_count; ++i)
    a->children[a->child_count++] = a->children[old_start + i];
  *start = new_start;
  *count = new_count;
  return true;
}

static void el_fuzz_cov_block(DynAstProgram *a, uint32_t cov_fn, uint32_t *edge_seq,
                              uint32_t start, uint32_t count, unsigned depth) {
  if (depth > 96 || a->allocation_failed) return;
  for (uint32_t i = 0; i < count && !a->allocation_failed; ++i) {
    uint32_t sid = a->children[start + i];
    DynStmtKind k = a->statements[sid].kind;
    if (k == DYN_STMT_IF) {
      if (a->statements[sid].body_count) {
        el_fuzz_cov_block(a, cov_fn, edge_seq, a->statements[sid].body_start, a->statements[sid].body_count, depth + 1);
        uint32_t bs = a->statements[sid].body_start, bc = a->statements[sid].body_count;
        if (el_prepend_fuzz_hit(a, cov_fn, edge_seq, &bs, &bc)) {
          a->statements[sid].body_start = bs;
          a->statements[sid].body_count = bc;
        }
      }
      if (a->statements[sid].else_count) {
        el_fuzz_cov_block(a, cov_fn, edge_seq, a->statements[sid].else_start, a->statements[sid].else_count, depth + 1);
        uint32_t es = a->statements[sid].else_start, ec = a->statements[sid].else_count;
        if (el_prepend_fuzz_hit(a, cov_fn, edge_seq, &es, &ec)) {
          a->statements[sid].else_start = es;
          a->statements[sid].else_count = ec;
        }
      }
    } else if (k == DYN_STMT_FOR || k == DYN_STMT_REGION || k == DYN_STMT_IN) {
      if (a->statements[sid].body_count) {
        el_fuzz_cov_block(a, cov_fn, edge_seq, a->statements[sid].body_start, a->statements[sid].body_count, depth + 1);
        if (k == DYN_STMT_FOR) {
          uint32_t bs = a->statements[sid].body_start, bc = a->statements[sid].body_count;
          if (el_prepend_fuzz_hit(a, cov_fn, edge_seq, &bs, &bc)) {
            a->statements[sid].body_start = bs;
            a->statements[sid].body_count = bc;
          }
        }
      }
    } else if (k == DYN_STMT_CASE) {
      uint32_t astart = a->statements[sid].case_arm_start;
      uint32_t acount = a->statements[sid].case_arm_count;
      for (uint32_t j = 0; j < acount && !a->allocation_failed; ++j) {
        uint32_t bs = a->case_arms[astart + j].body_start;
        uint32_t bc = a->case_arms[astart + j].body_count;
        if (bc) {
          el_fuzz_cov_block(a, cov_fn, edge_seq, bs, bc, depth + 1);
          if (el_prepend_fuzz_hit(a, cov_fn, edge_seq, &bs, &bc)) {
            a->case_arms[astart + j].body_start = bs;
            a->case_arms[astart + j].body_count = bc;
          }
        }
      }
    }
  }
}

static void el_instrument_fuzz_cov(DynAstProgram *a, const DynSource *s) {
  if (!s || !s->context.optimization || !s->context.optimization->fuzz_cov) return;
  uint32_t cov_fn = UINT32_MAX;
  for (uint32_t f = 0; f < a->function_count; ++f) {
    const DynAstFn *fn = &a->functions[f];
    DynSpan n = fn->name;
    if (n.end_byte > n.start_byte) {
      size_t len = n.end_byte - n.start_byte;
      if (len >= 18 && !memcmp(s->text + n.end_byte - 18, "__dyn_fuzz_cov_hit", 18)) {
        cov_fn = f;
        break;
      }
    }
  }
  if (cov_fn == UINT32_MAX) return;
  uint32_t edge_seq = 1;
  for (uint32_t f = 0; f < a->function_count && !a->allocation_failed; ++f) {
    DynAstFn *fn = &a->functions[f];
    if (fn->foreign || fn->interface_only || fn->is_generic || fn->asm_only || fn->is_main || fn->body_count == 0)
      continue;
    if (f == cov_fn) continue;
    const char *path = NULL, *text = NULL; size_t length = 0, at = 0;
    dyn_source_position(s, fn->name.start_byte, &path, &text, &length, &at);
    if (!path || dyn_path_in_library(path) || strstr(path, "__dyn_harness.dyn")) continue;
    el_fuzz_cov_block(a, cov_fn, &edge_seq, fn->body_start, fn->body_count, 0);
    uint32_t bs = fn->body_start, bc = fn->body_count;
    if (el_prepend_fuzz_hit(a, cov_fn, &edge_seq, &bs, &bc)) {
      a->functions[f].body_start = bs;
      a->functions[f].body_count = bc;
    }
  }
}

void sema_lower_errors_all(Sema *sema, DynAstProgram *a, const DynSource *s) {
  const DynOptimization *opt = s ? s->context.optimization : NULL;
  bool check_memory = opt && opt->check_memory && !s->context.runtime_support;
  /* Debug frames need page protection: Linux, macOS and Windows. */
  const char *kernel = s ? dyn_context_target(&s->context)->kernel : NULL;
  bool frames = check_memory && kernel &&
                (!strcmp(kernel, "linux") || !strcmp(kernel, "darwin") || !strcmp(kernel, "windows"));
  uint32_t frame_fns[3] = {
      frames ? sema_prelude_function(a, s, "dyn_debug_frame") : UINT32_MAX,
      frames ? sema_prelude_function(a, s, "dyn_debug_frame_end") : UINT32_MAX,
      frames ? sema_prelude_function(a, s, "dyn_debug_zero") : UINT32_MAX};
  frames = frames && frame_fns[0] != UINT32_MAX && frame_fns[1] != UINT32_MAX && frame_fns[2] != UINT32_MAX;
  bool race = opt && opt->race && !s->context.runtime_support;
  bool region_stats = opt && opt->region_stats && !s->context.runtime_support;
  uint32_t set_memory_checks_fn = check_memory ? sema_prelude_function(a, s, "dyn_set_memory_checks") : UINT32_MAX;
  uint32_t memory_exit_fn = check_memory ? sema_prelude_function(a, s, "dyn_memory_exit") : UINT32_MAX;
  uint32_t set_region_stats_fn = region_stats ? sema_prelude_function(a, s, "dyn_region_set_stats") : UINT32_MAX;
  uint32_t report_region_stats_fn = region_stats ? sema_prelude_function(a, s, "dyn_region_report_stats") : UINT32_MAX;
  uint32_t race_read_fn = race ? sema_prelude_function(a, s, "dyn_race_read") : UINT32_MAX;
  uint32_t race_write_fn = race ? sema_prelude_function(a, s, "dyn_race_write") : UINT32_MAX;
  uint32_t race_sync_fn = race ? sema_prelude_function(a, s, "dyn_race_sync") : UINT32_MAX;
  uint32_t str_eq_fn = sema_prelude_function(a, s, "dyn_builtin_str_eq");
  uint8_t *err_flags = NULL;
#ifndef _WIN32
  unsigned el_workers = (!s || !s->context.work) && a->function_count >= 128 ? dyn_pool_online() : 1;
  if (el_workers > 12) el_workers = 12;
  if (el_workers > 1 && a->function_count) {
    err_flags = calloc(a->function_count, 1);
    if (!err_flags) { a->allocation_failed = true; return; }
    ElScanWave wave = {.a = a, .flags = err_flags};
    atomic_init(&wave.next, 0);
    dyn_pool_run(el_scan_worker, &wave, el_workers);
  }
#endif
  uint32_t scan_len = (!race && !frames) ? (uint32_t)a->expression_count : 0;
  uint8_t *scan_memo = NULL;
  for (uint32_t f = 0; f < a->function_count && !a->allocation_failed; ++f) {
    DynAstFn *fn = &a->functions[f];
    if (fn->foreign || fn->interface_only || fn->is_generic) continue;
    bool has_errdefer = false;
    bool fn_race = race && race_read_fn != UINT32_MAX && race_write_fn != UINT32_MAX &&
                   !el_skip_race_span(s, fn->span);
    bool fn_memory_checks = fn->is_main && set_memory_checks_fn != UINT32_MAX;
    bool fn_region_stats = fn->is_main && set_region_stats_fn != UINT32_MAX;
    bool fn_frame = frames && fn->local_count && !fn->asm_only && el_program_function(s, fn->span);
    bool needs_err;
    if (err_flags) {
      needs_err = (err_flags[f] & 1u) != 0;
      has_errdefer = (err_flags[f] & 2u) != 0;
    } else {
      needs_err = sema_fn_needs_error_lowering(a, fn, &has_errdefer);
    }
    if (!needs_err && !fn_race && !fn_memory_checks && !fn_region_stats && !fn_frame) continue;
    if (scan_len && !scan_memo && !fn_frame && !fn_race) {
      scan_memo = calloc(scan_len, 1);
      if (!scan_memo) { free(err_flags); a->allocation_failed = true; return; }
    }
    if (!el_relocate_fn_locals(a, f)) { free(scan_memo); free(err_flags); return; }
    sema_lower_errors_function(sema, a, f, has_errdefer, fn_race, race_read_fn, race_write_fn, race_sync_fn,
                               str_eq_fn,
                               fn_memory_checks ? set_memory_checks_fn : UINT32_MAX,
                               fn_memory_checks ? memory_exit_fn : UINT32_MAX,
                               fn_region_stats ? set_region_stats_fn : UINT32_MAX,
                               fn_region_stats ? report_region_stats_fn : UINT32_MAX,
                               fn_frame ? frame_fns : NULL,
                               fn_frame || fn_race ? NULL : scan_memo, scan_len);
    fn = &a->functions[f];
    fn->local_count = (uint32_t)a->local_count - fn->local_start;
    if (fn->is_main) {
      a->body_start = fn->body_start;
      a->body_count = fn->body_count;
    }
  }
  free(scan_memo);
  free(err_flags);
  el_instrument_fuzz_cov(a, s);
  /* Lowering gave every reachable `break value` its loop. One left over is
     in a branch a compile-time condition dropped: keep its checked value as
     an inert statement so no break without a target remains. */
  for (size_t i = 0; i < a->statement_count; ++i)
    if (a->statements[i].kind == DYN_STMT_BREAK && a->statements[i].expression != DYN_NO_EXPR)
      a->statements[i].kind = DYN_STMT_EXPR;
}
