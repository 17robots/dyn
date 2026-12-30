#include "sema_internal.h"

/* Post-sema static analysis passes (`dyn vet`) and safe multi-threaded global
   concurrency enforcement (`sema_vet_concurrency`). */

typedef enum { SPEC_TEXT, SPEC_HOLE, SPEC_HEX, SPEC_BAD, SPEC_STRAY, SPEC_CHAR } SpecKind;
typedef struct {
  SpecKind kind;
  size_t end;
  bool precision, zero;
} SpecPiece;
static bool spec_byte(unsigned char c) {
  return c > ' ' && c != '{' && c != '}' && c != '"' && c < 127;
}
static bool spec_digit(unsigned char c) { return c >= '0' && c <= '9'; }
/* The spec between the braces of {spec}, as fmt's spec_piece reads it. */
static SpecKind spec_kind(const unsigned char *spec, size_t n, SpecPiece *piece) {
  if (n == 0) return SPEC_HOLE;
  if (n == 1 && (spec[0] == 'x' || spec[0] == 'X')) return SPEC_HEX;
  if (n == 1 && spec[0] == 'c') return SPEC_CHAR;
  if (spec[0] != ':') return SPEC_BAD;
  size_t i = 1;
  bool align = false;
  if (i < n && (spec[i] == '<' || spec[i] == '>')) { align = true; ++i; }
  if (i < n && spec[i] == '0' && !align) { piece->zero = true; ++i; }
  unsigned width = 0, width_digits = 0;
  while (i < n && spec_digit(spec[i])) {
    width = width * 10 + (unsigned)(spec[i] - '0');
    if (++width_digits > 5 || width > 65535) return SPEC_BAD;
    ++i;
  }
  if ((align || piece->zero) && width == 0) return SPEC_BAD;
  if (width_digits && !width) return SPEC_BAD;
  if (i < n && spec[i] == '.') {
    ++i;
    unsigned precision = 0, precision_digits = 0;
    while (i < n && spec_digit(spec[i])) {
      precision = precision * 10 + (unsigned)(spec[i] - '0');
      if (++precision_digits > 2 || precision > 15) return SPEC_BAD;
      ++i;
    }
    if (!precision_digits) return SPEC_BAD;
    piece->precision = true;
  }
  SpecKind kind = SPEC_HOLE;
  if (i < n && (spec[i] == 'x' || spec[i] == 'X') && !piece->precision && width) { kind = SPEC_HEX; ++i; }
  else if (i < n && spec[i] == 'c' && !piece->precision && !piece->zero && width) { kind = SPEC_CHAR; ++i; }
  if (i != n || (!width && !piece->precision)) return SPEC_BAD;
  return kind;
}
static SpecPiece spec_piece_at(const unsigned char *t, size_t n, size_t at) {
  SpecPiece piece = {SPEC_TEXT, at, false, false};
  while (piece.end < n && t[piece.end] != '{' && t[piece.end] != '}') ++piece.end;
  if (piece.end > at) return piece;
  unsigned char c = t[at];
  if (at + 1 < n && t[at + 1] == c) { piece.end = at + 2; return piece; }
  size_t close = at + 1;
  if (c == '{')
    while (close < n && close - at <= 33 && spec_byte(t[close])) ++close;
  if (c != '{' || close >= n || close - at > 33 || t[close] != '}') {
    piece.kind = SPEC_STRAY;
    piece.end = at + 1;
    return piece;
  }
  piece.kind = spec_kind(t + at + 1, close - at - 1, &piece);
  piece.end = close + 1;
  return piece;
}
/* The bytes of a template's text in the source, when the literal is
   written as is, with no escape: diagnostics then point at the spec. */
static DynSpan template_text_span(const DynAstString *text, DynSpan literal, size_t from, size_t to, const DynSource *s) {
  size_t start = literal.start_byte;
  if (literal.end_byte - start != text->length + 2 || s->text[start] != '"' ||
      memcmp(s->text + start + 1, text->data, text->length) != 0)
    return literal;
  DynSpan span = literal;
  span.start_byte = (uint32_t)(start + 1 + from);
  span.end_byte = (uint32_t)(start + 1 + to);
  return span;
}
/* A correctness warning with a note at the same place, in the program's own code. */
static void vet_note_with(const DynSource *s, DynSpan span, const char *message, const char *note) {
  if (dyn_source_in_prelude(s, span.start_byte)) return;
  const char *path, *text;
  size_t length, at;
  dyn_source_position(s, span.start_byte, &path, &text, &length, &at);
  if (path && sema_vet_path_skipped(path)) return;
  sema_correctness_warn(s, span, message);
  if (note) dyn_diagnostic_source("note", s, span.start_byte, span.end_byte, note);
}
/* A call to a template function whose template, at parameter template_at,
   is a string literal and whose values are its ...any pack: a spec
   fmt.template_piece does not know, a lone brace, a hole count that differs
   from the values, and a spec the value's type cannot take. */
static void vet_template_call(DynAstProgram *a, const DynSource *s, DynExprId call, uint32_t template_at) {
  const DynAstFn *callee = &a->functions[a->expressions[call].integer];
  uint32_t item_count = a->expressions[call].item_count;
  if (item_count < callee->param_count || template_at >= callee->param_count) return;
  DynExprId template = a->items[a->expressions[call].item_start + template_at].expression;
  while (template != DYN_NO_EXPR && a->expressions[template].kind == DYN_EXPR_CONVERT)
    template = a->expressions[template].left;
  if (template == DYN_NO_EXPR || a->expressions[template].kind != DYN_EXPR_STRING) return;
  const DynAstString *text = &a->strings[a->expressions[template].integer];
  DynSpan literal = a->expressions[template].span;
  const unsigned char *t = (const unsigned char *)text->data;
  uint32_t values = item_count - callee->param_count, holes = 0;
  bool wrong = false;
  char message[256];
  for (size_t at = 0; at < text->length;) {
    SpecPiece piece = spec_piece_at(t, text->length, at);
    DynSpan span = template_text_span(text, literal, at, piece.end, s);
    int length = (int)(piece.end - at);
    if (piece.kind == SPEC_STRAY) {
      wrong = true;
      snprintf(message, sizeof(message), "lone '%c' in format template; write %s for a brace",
               t[at], t[at] == '{' ? "{{" : "}}");
      vet_note_with(s, span, message, NULL);
    } else if (piece.kind == SPEC_BAD) {
      wrong = true;
      snprintf(message, sizeof(message), "unknown format spec '%.*s'", length, (const char *)t + at);
      vet_note_with(s, span, message,
                    "specs: {} {x} {X} {c} {:N} {:<N} {:>N} {:0N} {:.P} {:N.P} {:08x} {:3c}; {{ and }} write a "
                    "brace");
    } else if (piece.kind == SPEC_HOLE || piece.kind == SPEC_HEX || piece.kind == SPEC_CHAR) {
      if (holes < values) {
        DynExprId value = a->items[a->expressions[call].item_start + callee->param_count + holes].expression;
        while (value != DYN_NO_EXPR && a->expressions[value].kind == DYN_EXPR_CONVERT &&
               a->expressions[value].left != DYN_NO_EXPR)
          value = a->expressions[value].left;
        DynType type = value == DYN_NO_EXPR ? DYN_TYPE_ANY : a->expressions[value].type;
        bool is_integer = type >= DYN_TYPE_I8 && type <= DYN_TYPE_USIZE;
        bool is_float = type == DYN_TYPE_F32 || type == DYN_TYPE_F64;
        const char *needs = NULL;
        if (type == DYN_TYPE_ANY || type == DYN_TYPE_ERROR) needs = NULL;
        else if ((piece.kind == SPEC_HEX || piece.kind == SPEC_CHAR) && !is_integer) needs = "an integer";
        else if (piece.precision && !is_float) needs = "an f32 or f64";
        else if (piece.zero && !is_integer && !is_float) needs = "a number";
        if (needs) {
          char found[128];
          sema_display_type_name(a, type, s, found, sizeof(found));
          snprintf(message, sizeof(message), "format spec '%.*s' needs %s, but the value is %s", length,
                   (const char *)t + at, needs, found);
          vet_note_with(s, a->expressions[value].span, message, NULL);
        } else if (piece.kind == SPEC_HOLE && (dyn_type_is_pointer(type) || type == DYN_TYPE_RAWPTR)) {
          /* A pointer has no text form: it prints {!no text: *Node}. */
          char found[128];
          sema_display_type_name(a, type, s, found, sizeof(found));
          snprintf(message, sizeof(message), "%.100s has no text form and prints {!no text: %.100s}", found, found);
          vet_note_with(s, a->expressions[value].span, message,
                        "print what it points at, such as p.*, or a field of it");
        }
      }
      ++holes;
    }
    at = piece.end;
  }
  if (wrong || holes == values) return;
  snprintf(message, sizeof(message), "format template has %u hole%s but the call passes %u value%s",
           (unsigned)holes, holes == 1 ? "" : "s", (unsigned)values, values == 1 ? "" : "s");
  vet_note_with(s, a->expressions[call].span, message,
                "each {} or {:spec} takes the next value; {{ and }} write a brace");
}

/* dyn vet: a struct local copied from another with `copy := original`, and
   then both passed by mutable pointer to the same function, as in
   fs.close(&original) and fs.close(&copy). Whatever that function releases
   would be released twice. No function or type is known by name. */
struct VetPassed { uint32_t function, local; DynSpan span; };
/* dyn vet, by shape: a nocopy local initialized by a call that is read only
   through *const pointers (never moved with #take, never passed by mutable *T
   pointer) can never be released. No function or type is known by name. */
static bool vet_base_local(const DynAstProgram *a, DynExprId id, uint32_t *local) {
  for (unsigned depth = 0; depth < 32 && id < a->expression_count; ++depth) {
    const DynAstExpr *e = &a->expressions[id];
    if (e->kind == DYN_EXPR_NAME && e->integer < a->local_count) {
      *local = (uint32_t)e->integer;
      return true;
    }
    if (e->kind == DYN_EXPR_FIELD || e->kind == DYN_EXPR_INDEX || e->kind == DYN_EXPR_CONVERT ||
        (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS)) {
      id = e->left;
      continue;
    }
    return false;
  }
  return false;
}
static bool vet_expr_from_call(const DynAstProgram *a, DynExprId id) {
  for (unsigned depth = 0; depth < 16 && id < a->expression_count; ++depth) {
    const DynAstExpr *e = &a->expressions[id];
    if (e->kind == DYN_EXPR_CALL || e->kind == DYN_EXPR_INDIRECT_CALL) return true;
    if (e->kind == DYN_EXPR_CONVERT || e->kind == DYN_EXPR_TRY || e->kind == DYN_EXPR_CATCH) {
      id = e->left;
      continue;
    }
    return false;
  }
  return false;
}
/* True when t is an explicit `nocopy` handle (or contains one) that requires
   manual release rather than automatic region/container scope-exit cleanup. */
static bool vet_type_needs_manual_release(DynAstProgram *a, DynType t, unsigned depth) {
  if (depth > 64 || t == DYN_TYPE_ERROR || t == DYN_TYPE_VOID || t == DYN_TYPE_REGION) return false;
  if (dyn_type_is_struct(t)) {
    DynAstStruct *st = &a->structs[t - DYN_TYPE_STRUCT_BASE];
    if (st->is_dyn_array || st->is_map) return false;
    bool has_region = false;
    for (uint32_t i = 0; i < st->field_count; ++i) {
      DynType ft = a->fields[st->field_start + i].type;
      if (sema_underlying_type(a, ft) == DYN_TYPE_REGION) has_region = true;
      else if (vet_type_needs_manual_release(a, ft, depth + 1)) return true;
    }
    return st->nocopy && !has_region;
  }
  if (dyn_type_is_array(t))
    return vet_type_needs_manual_release(a, a->arrays[t - DYN_TYPE_ARRAY_BASE].element, depth + 1);
  if (dyn_type_is_enum(t)) {
    DynAstEnum *en = &a->enums[t - DYN_TYPE_ENUM_BASE];
    if (en->nocopy) return true;
    for (uint32_t i = 0; i < en->variant_count; ++i) {
      DynType pt = a->variants[en->variant_start + i].payload_type;
      if (pt != DYN_TYPE_VOID && vet_type_needs_manual_release(a, pt, depth + 1))
        return true;
    }
  }
  return false;
}
static void vet_unreleased_nocopy(DynAstProgram *a, const DynSource *s) {
  if (!a->local_count) return;
  bool any_candidate = false;
  for (size_t i = 0; i < a->statement_count; ++i) {
    const DynAstStmt *st = &a->statements[i];
    if (st->kind != DYN_STMT_LOCAL || st->local_id >= a->local_count) continue;
    if (!a->locals[st->local_id].used || sema_discard_name(st->name, s)) continue;
    if (st->expression == DYN_NO_EXPR || !vet_expr_from_call(a, st->expression)) continue;
    if (!vet_type_needs_manual_release(a, a->locals[st->local_id].type, 0)) continue;
    if (dyn_source_in_prelude(s, st->name.start_byte)) continue;
    const char *path = NULL, *text = NULL;
    size_t length = 0, at = 0;
    dyn_source_position(s, st->name.start_byte, &path, &text, &length, &at);
    if (path && sema_vet_path_skipped(path)) continue;
    any_candidate = true;
    break;
  }
  if (!any_candidate) return;
  bool *const_only_addr = calloc(a->expression_count ? a->expression_count : 1, 1);
  bool *handled = calloc(a->local_count, 1);
  if (!const_only_addr || !handled) {
    free(const_only_addr);
    free(handled);
    a->allocation_failed = true;
    return;
  }
  /* Mark &x expressions that are widened directly to *const T (read-only). */
  for (size_t i = 0; i < a->expression_count; ++i) {
    const DynAstExpr *e = &a->expressions[i];
    if (e->kind == DYN_EXPR_CONVERT && e->left < a->expression_count &&
        dyn_type_is_pointer(e->type) && a->pointers[e->type - DYN_TYPE_POINTER_BASE].is_const) {
      const DynAstExpr *inner = &a->expressions[e->left];
      if (inner->kind == DYN_EXPR_UNARY && inner->op == DYN_OP_ADDRESS)
        const_only_addr[e->left] = true;
    }
  }
  /* A local is handled if moved (#take) or taken by mutable address (&x not converted to *const). */
  for (size_t i = 0; i < a->expression_count; ++i) {
    const DynAstExpr *e = &a->expressions[i];
    uint32_t local = 0;
    if (e->kind == DYN_EXPR_TAKE && vet_base_local(a, e->left, &local)) {
      handled[local] = true;
    } else if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS &&
               !const_only_addr[i] && vet_base_local(a, e->left, &local)) {
      handled[local] = true;
    }
  }
  for (size_t i = 0; i < a->statement_count; ++i) {
    const DynAstStmt *st = &a->statements[i];
    if (st->kind != DYN_STMT_LOCAL || st->local_id >= a->local_count) continue;
    if (handled[st->local_id] || !a->locals[st->local_id].used || sema_discard_name(st->name, s)) continue;
    if (!vet_type_needs_manual_release(a, a->locals[st->local_id].type, 0)) continue;
    if (st->expression == DYN_NO_EXPR || !vet_expr_from_call(a, st->expression)) continue;
    char message[256];
    snprintf(message, sizeof(message),
             "'%.*s' is a nocopy value that is never moved or passed by mutable pointer; it may never be released",
             (int)(st->name.end_byte - st->name.start_byte), s->text + st->name.start_byte);
    sema_correctness_warn(s, st->name, message);
  }
  free(const_only_addr);
  free(handled);
}
/* dyn vet: definite use of a local after `#take(&x)` moved and zeroed it, before reassignment. */
typedef struct {
  const DynAstProgram *a;
  const DynSource *s;
  uint32_t local_start, local_count;
  bool *taken;
  DynSpan *take_span;
} VetTakeCtx;
static bool vet_take_direct_local(const DynAstProgram *a, DynExprId id, uint32_t *out_loc) {
  if (id == DYN_NO_EXPR || id >= a->expression_count) return false;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS && e->left < a->expression_count) {
    const DynAstExpr *inner = &a->expressions[e->left];
    if (inner->kind == DYN_EXPR_NAME && inner->integer < a->local_count) {
      *out_loc = (uint32_t)inner->integer;
      return true;
    }
  }
  return false;
}
static bool vet_take_block(VetTakeCtx *ctx, uint32_t start, uint32_t count, unsigned depth);
static void vet_take_expr(VetTakeCtx *ctx, DynExprId id, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= ctx->a->expression_count || depth > 64) return;
  const DynAstProgram *a = ctx->a;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_TAKE) {
    uint32_t loc = UINT32_MAX;
    if (vet_take_direct_local(a, e->left, &loc) &&
        loc >= ctx->local_start && loc < ctx->local_start + ctx->local_count) {
      uint32_t rel = loc - ctx->local_start;
      if (ctx->taken[rel]) {
        DynSpan lname = a->locals[loc].name;
        int llen = (int)(lname.end_byte - lname.start_byte);
        char msg[256];
        snprintf(msg, sizeof(msg), "'%.*s' was already moved by '#take(&%.*s)' and is now zeroed",
                 llen, ctx->s->text + lname.start_byte, llen, ctx->s->text + lname.start_byte);
        sema_correctness_warn(ctx->s, e->span, msg);
        dyn_diagnostic_source("note", ctx->s, ctx->take_span[rel].start_byte,
                              ctx->take_span[rel].end_byte, "previously moved here");
      }
      ctx->taken[rel] = true;
      ctx->take_span[rel] = e->span;
      return;
    }
    vet_take_expr(ctx, e->left, depth + 1);
    return;
  }
  if (e->kind == DYN_EXPR_NAME) {
    uint32_t loc = (uint32_t)e->integer;
    if (loc >= ctx->local_start && loc < ctx->local_start + ctx->local_count) {
      uint32_t rel = loc - ctx->local_start;
      if (ctx->taken[rel]) {
        DynSpan lname = a->locals[loc].name;
        int llen = (int)(lname.end_byte - lname.start_byte);
        char msg[256];
        snprintf(msg, sizeof(msg), "use of '%.*s' after '#take(&%.*s)' moved and zeroed it; reassign before reading",
                 llen, ctx->s->text + lname.start_byte, llen, ctx->s->text + lname.start_byte);
        sema_correctness_warn(ctx->s, e->span, msg);
        dyn_diagnostic_source("note", ctx->s, ctx->take_span[rel].start_byte,
                              ctx->take_span[rel].end_byte, "moved and zeroed here");
        ctx->taken[rel] = false;
      }
    }
    return;
  }
  if (dyn_expr_has_block(e)) {
    vet_take_expr(ctx, e->left, depth + 1);
    bool *saved = malloc(ctx->local_count * sizeof(*saved));
    DynSpan *saved_sp = malloc(ctx->local_count * sizeof(*saved_sp));
    if (saved && saved_sp) {
      memcpy(saved, ctx->taken, ctx->local_count * sizeof(*saved));
      memcpy(saved_sp, ctx->take_span, ctx->local_count * sizeof(*saved_sp));
      (void)vet_take_block(ctx, e->item_start, e->item_count, depth + 1);
      if (e->kind == DYN_EXPR_CATCH) {
        memcpy(ctx->taken, saved, ctx->local_count * sizeof(*saved));
        memcpy(ctx->take_span, saved_sp, ctx->local_count * sizeof(*saved_sp));
      }
    }
    free(saved);
    free(saved_sp);
    return;
  }
  vet_take_expr(ctx, e->left, depth + 1);
  vet_take_expr(ctx, e->right, depth + 1);
  if (e->kind == DYN_EXPR_SLICE) vet_take_expr(ctx, (DynExprId)e->integer, depth + 1);
  if (!dyn_expr_has_block(e)) {
    for (uint32_t i = 0; i < e->item_count; ++i)
      vet_take_expr(ctx, a->items[e->item_start + i].expression, depth + 1);
  }
}
static bool vet_take_block(VetTakeCtx *ctx, uint32_t start, uint32_t count, unsigned depth) {
  if (depth > 64) return true;
  const DynAstProgram *a = ctx->a;
  bool falls_through = true;
  for (uint32_t i = 0; i < count; ++i) {
    const DynAstStmt *st = &a->statements[a->children[start + i]];
    if (st->kind == DYN_STMT_DEFER || st->kind == DYN_STMT_ERRDEFER) continue;
    if (st->kind == DYN_STMT_LOCAL) {
      vet_take_expr(ctx, st->expression, depth + 1);
      if (st->local_id >= ctx->local_start && st->local_id < ctx->local_start + ctx->local_count)
        ctx->taken[st->local_id - ctx->local_start] = false;
    } else if (st->kind == DYN_STMT_ASSIGN) {
      vet_take_expr(ctx, st->expression, depth + 1);
      uint32_t loc = UINT32_MAX;
      if (st->target == DYN_NO_EXPR) loc = st->local_id;
      else if (st->target < a->expression_count && a->expressions[st->target].kind == DYN_EXPR_NAME)
        loc = (uint32_t)a->expressions[st->target].integer;
      else if (st->target < a->expression_count && a->expressions[st->target].kind == DYN_EXPR_UNARY &&
               a->expressions[st->target].op == DYN_OP_DEREF)
        (void)vet_take_direct_local(a, a->expressions[st->target].left, &loc);
      if (loc != UINT32_MAX && st->assignment_op == DYN_OP_NONE &&
          loc >= ctx->local_start && loc < ctx->local_start + ctx->local_count) {
        ctx->taken[loc - ctx->local_start] = false;
      } else {
        vet_take_expr(ctx, st->target, depth + 1);
      }
    } else if (st->kind == DYN_STMT_IF) {
      vet_take_expr(ctx, st->expression, depth + 1);
      bool *base = malloc(ctx->local_count * sizeof(*base));
      DynSpan *base_sp = malloc(ctx->local_count * sizeof(*base_sp));
      bool *then_out = malloc(ctx->local_count * sizeof(*then_out));
      DynSpan *then_sp = malloc(ctx->local_count * sizeof(*then_sp));
      if (base && base_sp && then_out && then_sp) {
        memcpy(base, ctx->taken, ctx->local_count * sizeof(*base));
        memcpy(base_sp, ctx->take_span, ctx->local_count * sizeof(*base_sp));
        bool then_ft = vet_take_block(ctx, st->body_start, st->body_count, depth + 1);
        memcpy(then_out, ctx->taken, ctx->local_count * sizeof(*then_out));
        memcpy(then_sp, ctx->take_span, ctx->local_count * sizeof(*then_sp));
        memcpy(ctx->taken, base, ctx->local_count * sizeof(*base));
        memcpy(ctx->take_span, base_sp, ctx->local_count * sizeof(*base_sp));
        bool else_ft = st->else_count ? vet_take_block(ctx, st->else_start, st->else_count, depth + 1) : true;
        if (then_ft && else_ft) {
          for (uint32_t k = 0; k < ctx->local_count; ++k) {
            ctx->taken[k] = then_out[k] && ctx->taken[k];
            if (ctx->taken[k] && ctx->take_span[k].end_byte == 0) ctx->take_span[k] = then_sp[k];
          }
        } else if (then_ft) {
          memcpy(ctx->taken, then_out, ctx->local_count * sizeof(*then_out));
          memcpy(ctx->take_span, then_sp, ctx->local_count * sizeof(*then_sp));
        } else if (!else_ft) {
          falls_through = false;
        }
      }
      free(base); free(base_sp); free(then_out); free(then_sp);
      if (!falls_through) break;
    } else if (st->kind == DYN_STMT_CASE) {
      vet_take_expr(ctx, st->expression, depth + 1);
      bool *base = malloc(ctx->local_count * sizeof(*base));
      DynSpan *base_sp = malloc(ctx->local_count * sizeof(*base_sp));
      bool *joined = malloc(ctx->local_count * sizeof(*joined));
      DynSpan *joined_sp = malloc(ctx->local_count * sizeof(*joined_sp));
      if (base && base_sp && joined && joined_sp) {
        memcpy(base, ctx->taken, ctx->local_count * sizeof(*base));
        memcpy(base_sp, ctx->take_span, ctx->local_count * sizeof(*base_sp));
        bool any_ft = false;
        for (uint32_t ai = 0; ai < st->case_arm_count; ++ai) {
          const DynAstCaseArm *arm = &a->case_arms[st->case_arm_start + ai];
          memcpy(ctx->taken, base, ctx->local_count * sizeof(*base));
          memcpy(ctx->take_span, base_sp, ctx->local_count * sizeof(*base_sp));
          bool ft = vet_take_block(ctx, arm->body_start, arm->body_count, depth + 1);
          if (ft) {
            if (!any_ft) {
              memcpy(joined, ctx->taken, ctx->local_count * sizeof(*joined));
              memcpy(joined_sp, ctx->take_span, ctx->local_count * sizeof(*joined_sp));
              any_ft = true;
            } else {
              for (uint32_t k = 0; k < ctx->local_count; ++k)
                joined[k] = joined[k] && ctx->taken[k];
            }
          }
        }
        if (any_ft) {
          memcpy(ctx->taken, joined, ctx->local_count * sizeof(*joined));
          memcpy(ctx->take_span, joined_sp, ctx->local_count * sizeof(*joined_sp));
        } else {
          memcpy(ctx->taken, base, ctx->local_count * sizeof(*base));
          memcpy(ctx->take_span, base_sp, ctx->local_count * sizeof(*base_sp));
        }
      }
      free(base); free(base_sp); free(joined); free(joined_sp);
    } else if (st->kind == DYN_STMT_FOR) {
      vet_take_expr(ctx, st->target, depth + 1);
      vet_take_expr(ctx, st->expression, depth + 1);
      bool *base = malloc(ctx->local_count * sizeof(*base));
      DynSpan *base_sp = malloc(ctx->local_count * sizeof(*base_sp));
      if (base && base_sp) {
        memcpy(base, ctx->taken, ctx->local_count * sizeof(*base));
        memcpy(base_sp, ctx->take_span, ctx->local_count * sizeof(*base_sp));
        (void)vet_take_block(ctx, st->body_start, st->body_count, depth + 1);
        /* A loop may run 0 times or reassign locals: only keep pre-loop taken if still taken. */
        for (uint32_t k = 0; k < ctx->local_count; ++k) {
          ctx->taken[k] = base[k] && ctx->taken[k];
          if (ctx->taken[k]) ctx->take_span[k] = base_sp[k];
        }
      }
      free(base); free(base_sp);
    } else if (st->kind == DYN_STMT_REGION || st->kind == DYN_STMT_IN) {
      vet_take_expr(ctx, st->expression, depth + 1);
      if (!vet_take_block(ctx, st->body_start, st->body_count, depth + 1)) {
        falls_through = false;
        break;
      }
    } else if (st->kind == DYN_STMT_RETURN || st->kind == DYN_STMT_FAIL ||
               st->kind == DYN_STMT_BREAK || st->kind == DYN_STMT_CONTINUE || st->kind == DYN_STMT_PANIC) {
      vet_take_expr(ctx, st->expression, depth + 1);
      falls_through = false;
      break;
    } else {
      vet_take_expr(ctx, st->expression, depth + 1);
    }
  }
  return falls_through;
}
static bool vet_block_has_take(const DynAstProgram *a, uint32_t start, uint32_t count, unsigned depth);
static bool vet_expr_has_take(const DynAstProgram *a, DynExprId id, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 64) return false;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_TAKE) return true;
  if (dyn_expr_has_block(e)) {
    if (vet_expr_has_take(a, e->left, depth + 1)) return true;
    return vet_block_has_take(a, e->item_start, e->item_count, depth + 1);
  }
  if (vet_expr_has_take(a, e->left, depth + 1)) return true;
  if (vet_expr_has_take(a, e->right, depth + 1)) return true;
  if (e->kind == DYN_EXPR_SLICE && vet_expr_has_take(a, (DynExprId)e->integer, depth + 1)) return true;
  if (!dyn_expr_has_block(e)) {
    for (uint32_t i = 0; i < e->item_count; ++i)
      if (vet_expr_has_take(a, a->items[e->item_start + i].expression, depth + 1)) return true;
  }
  return false;
}
static bool vet_block_has_take(const DynAstProgram *a, uint32_t start, uint32_t count, unsigned depth) {
  if (depth > 64) return false;
  for (uint32_t i = 0; i < count; ++i) {
    const DynAstStmt *st = &a->statements[a->children[start + i]];
    if (st->kind == DYN_STMT_DEFER || st->kind == DYN_STMT_ERRDEFER) continue;
    if (vet_expr_has_take(a, st->expression, depth + 1)) return true;
    if (vet_expr_has_take(a, st->target, depth + 1)) return true;
    if (st->kind == DYN_STMT_IF) {
      if (vet_block_has_take(a, st->body_start, st->body_count, depth + 1)) return true;
      if (st->else_count && vet_block_has_take(a, st->else_start, st->else_count, depth + 1)) return true;
    } else if (st->kind == DYN_STMT_CASE) {
      for (uint32_t ai = 0; ai < st->case_arm_count; ++ai) {
        const DynAstCaseArm *arm = &a->case_arms[st->case_arm_start + ai];
        if (vet_block_has_take(a, arm->body_start, arm->body_count, depth + 1)) return true;
      }
    } else if (st->kind == DYN_STMT_FOR || st->kind == DYN_STMT_REGION || st->kind == DYN_STMT_IN) {
      if (vet_block_has_take(a, st->body_start, st->body_count, depth + 1)) return true;
    }
  }
  return false;
}
static void vet_use_after_take(DynAstProgram *a, const DynSource *s) {
  bool any_take = false;
  for (size_t i = 0; i < a->expression_count; ++i) {
    if (a->expressions[i].kind != DYN_EXPR_TAKE) continue;
    DynSpan sp = a->expressions[i].span;
    if (dyn_source_in_prelude(s, sp.start_byte)) continue;
    const char *path = NULL, *text = NULL;
    size_t length = 0, at = 0;
    dyn_source_position(s, sp.start_byte, &path, &text, &length, &at);
    if (path && sema_vet_path_skipped(path)) continue;
    any_take = true;
    break;
  }
  if (!any_take) return;
  for (uint32_t fi = 0; fi < a->function_count; ++fi) {
    const DynAstFn *fn = &a->functions[fi];
    if (fn->foreign || fn->interface_only || fn->is_instance || !fn->local_count) continue;
    if (dyn_source_in_prelude(s, fn->name.start_byte)) continue;
    const char *path = NULL; unsigned ln = 0, cl = 0;
    dyn_source_location(s, fn->name.start_byte, &path, &ln, &cl);
    if (path && sema_vet_path_skipped(path)) continue;
    if (!vet_block_has_take(a, fn->body_start, fn->body_count, 0)) continue;
    bool taken_stk[128];
    DynSpan span_stk[128];
    bool *taken = NULL;
    DynSpan *take_span = NULL;
    bool heap = fn->local_count > 128;
    if (heap) {
      taken = calloc(fn->local_count, sizeof(*taken));
      take_span = calloc(fn->local_count, sizeof(*take_span));
      if (!taken || !take_span) {
        free(taken);
        free(take_span);
        a->allocation_failed = true;
        return;
      }
    } else {
      memset(taken_stk, 0, fn->local_count * sizeof(*taken_stk));
      memset(span_stk, 0, fn->local_count * sizeof(*span_stk));
      taken = taken_stk;
      take_span = span_stk;
    }
    VetTakeCtx ctx = {a, s, fn->local_start, fn->local_count, taken, take_span};
    (void)vet_take_block(&ctx, fn->body_start, fn->body_count, 0);
    if (heap) {
      free(taken);
      free(take_span);
    }
  }
}
static void vet_copied_handles(const DynAstProgram *a, const DynSource *s) {
  struct VetPassed *passed = NULL;
  size_t passed_count = 0, passed_capacity = 0;
  for (size_t i = 0; i < a->expression_count; ++i) {
    const DynAstExpr *e = &a->expressions[i];
    if (e->kind != DYN_EXPR_CALL || e->integer >= a->function_count) continue;
    for (uint32_t k = 0; k < e->item_count; ++k) {
      DynExprId item = a->items[e->item_start + k].expression;
      if (item >= a->expression_count) continue;
      const DynAstExpr *address = &a->expressions[item];
      /* A *const parameter only reads: passing both copies there is fine. */
      if (address->kind != DYN_EXPR_UNARY || address->op != DYN_OP_ADDRESS || address->left >= a->expression_count) continue;
      const DynAstExpr *name = &a->expressions[address->left];
      if (name->kind != DYN_EXPR_NAME || name->integer >= a->local_count ||
          !dyn_type_is_struct(a->locals[name->integer].type)) continue;
      if (passed_count == passed_capacity) {
        size_t grown = passed_capacity ? passed_capacity * 2 : 64;
        struct VetPassed *more = realloc(passed, grown * sizeof(*more));
        if (!more) { free(passed); return; }
        passed = more;
        passed_capacity = grown;
      }
      passed[passed_count++] = (struct VetPassed){(uint32_t)e->integer, (uint32_t)name->integer, e->span};
    }
  }
  if (!passed_count || !a->local_count) { free(passed); return; }
  uint32_t *offsets = calloc(a->local_count + 1, sizeof(*offsets));
  struct VetPassed *by_local = malloc(passed_count * sizeof(*by_local));
  uint32_t *cursor = malloc(a->local_count * sizeof(*cursor));
  if (!offsets || !by_local || !cursor) {
    free(offsets); free(by_local); free(cursor); free(passed); return;
  }
  for (size_t i = 0; i < passed_count; ++i)
    ++offsets[passed[i].local + 1];
  for (size_t i = 0; i < a->local_count; ++i)
    offsets[i + 1] += offsets[i];
  memcpy(cursor, offsets, a->local_count * sizeof(*cursor));
  for (size_t i = 0; i < passed_count; ++i)
    by_local[cursor[passed[i].local]++] = passed[i];
  free(cursor);
  free(passed);
  for (size_t i = 0; i < a->statement_count; ++i) {
    const DynAstStmt *st = &a->statements[i];
    if (st->kind != DYN_STMT_LOCAL || st->local_id >= a->local_count || st->expression >= a->expression_count) continue;
    const DynAstExpr *source = &a->expressions[st->expression];
    if (source->kind != DYN_EXPR_NAME || source->integer >= a->local_count) continue;
    uint32_t copy = st->local_id, original = (uint32_t)source->integer;
    if (a->locals[copy].type != a->locals[original].type || !dyn_type_is_struct(a->locals[copy].type)) continue;
    uint32_t copy_start = offsets[copy], copy_end = offsets[copy + 1];
    uint32_t orig_start = offsets[original], orig_end = offsets[original + 1];
    if (copy_start == copy_end || orig_start == orig_end) continue;
    for (uint32_t x = copy_start; x < copy_end; ++x) {
      for (uint32_t y = orig_start; y < orig_end; ++y) {
        if (by_local[y].function != by_local[x].function) continue;
        const DynAstFn *callee = &a->functions[by_local[x].function];
        const char *callee_name = s->text + callee->name.start_byte;
        size_t callee_length = callee->name.end_byte - callee->name.start_byte;
        size_t callee_prefix = dyn_module_prefix_length(callee_name, callee_length);
        callee_name += callee_prefix;
        callee_length -= callee_prefix;
        char message[320];
        snprintf(message, sizeof(message),
                 "'%.*s' is a copy of '%.*s', and both are passed to %.*s; what it releases is released twice",
                 (int)(a->locals[copy].name.end_byte - a->locals[copy].name.start_byte), s->text + a->locals[copy].name.start_byte,
                 (int)(a->locals[original].name.end_byte - a->locals[original].name.start_byte),
                 s->text + a->locals[original].name.start_byte, (int)callee_length, callee_name);
        DynSpan later = by_local[x].span.start_byte > by_local[y].span.start_byte ? by_local[x].span : by_local[y].span;
        sema_vet_note(s, later, false, message);
        goto next_copy;
      }
    }
  next_copy:;
  }
  free(offsets);
  free(by_local);
}
/* dyn vet, by shape: a struct local declared without a value that is only
   ever passed by pointer, as in a `state: State` with a `failed` field given
   to calls as &state, collects what those calls record and nobody reads it. And a local
   initialized by such a call, `text := f(&state, ...)`, tested for being
   empty (`#len(text) == 0`) before the struct is read: an empty result can be
   a success, so the emptiness says nothing about a failure. No function or
   type is known by name. `_ = status` reads it, to drop it on purpose. */
static bool vet_local_name(const DynAstProgram *a, DynExprId id, uint32_t *local) {
  if (id >= a->expression_count) return false;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind != DYN_EXPR_NAME || e->integer >= a->local_count) return false;
  *local = (uint32_t)e->integer;
  return true;
}
static bool vet_zero_literal(const DynAstProgram *a, DynExprId id) {
  return id < a->expression_count && a->expressions[id].kind == DYN_EXPR_INT && a->expressions[id].integer == 0;
}
/* Whether span lies in the body of a for loop. */
static bool vet_in_loop(const DynAstProgram *a, DynSpan span) {
  for (size_t i = 0; i < a->statement_count; ++i) {
    const DynAstStmt *st = &a->statements[i];
    if (st->kind == DYN_STMT_FOR && st->span.start_byte <= span.start_byte && span.end_byte <= st->span.end_byte)
      return true;
  }
  return false;
}
static void vet_unread_state(const DynAstProgram *a, const DynSource *s) {
  if (!a->local_count || !a->expression_count) return;
  bool *zero_declared = calloc(a->local_count, sizeof(bool));
  uint32_t *passed = calloc(a->local_count, sizeof(uint32_t));
  /* The call each local was last passed to, by pointer. */
  DynSpan *passed_at = calloc(a->local_count, sizeof(DynSpan));
  uint32_t *reads = calloc(a->local_count, sizeof(uint32_t));
  bool *passed_name = calloc(a->expression_count, sizeof(bool));
  /* The struct local each local was initialized from by a call taking its address. */
  uint32_t *filled_by = malloc(a->local_count * sizeof(uint32_t));
  DynSpan *filled_at = calloc(a->local_count, sizeof(DynSpan));
  if (!zero_declared || !passed || !passed_at || !reads || !passed_name || !filled_by || !filled_at) goto done;
  for (uint32_t i = 0; i < a->local_count; ++i) filled_by[i] = UINT32_MAX;
  for (size_t i = 0; i < a->statement_count; ++i) {
    const DynAstStmt *st = &a->statements[i];
    if (st->kind == DYN_STMT_LOCAL && st->local_id < a->local_count && st->expression == DYN_NO_EXPR &&
        dyn_type_is_struct(a->locals[st->local_id].type))
      zero_declared[st->local_id] = true;
  }
  for (size_t i = 0; i < a->expression_count; ++i) {
    const DynAstExpr *e = &a->expressions[i];
    if (e->kind != DYN_EXPR_CALL && e->kind != DYN_EXPR_INDIRECT_CALL) continue;
    for (uint32_t k = 0; k < e->item_count; ++k) {
      DynExprId item = a->items[e->item_start + k].expression;
      if (item >= a->expression_count) continue;
      const DynAstExpr *address = &a->expressions[item];
      uint32_t local;
      if (address->kind != DYN_EXPR_UNARY || address->op != DYN_OP_ADDRESS ||
          !vet_local_name(a, address->left, &local)) continue;
      passed_name[address->left] = true;
      ++passed[local];
      passed_at[local] = e->span;
    }
  }
  for (size_t i = 0; i < a->expression_count; ++i) {
    uint32_t local;
    if (!passed_name[i] && vet_local_name(a, (DynExprId)i, &local)) ++reads[local];
  }
  for (size_t i = 0; i < a->statement_count; ++i) {
    const DynAstStmt *st = &a->statements[i];
    if (st->kind != DYN_STMT_LOCAL || st->local_id >= a->local_count || st->expression >= a->expression_count) continue;
    const DynAstExpr *call = &a->expressions[st->expression];
    if (call->kind != DYN_EXPR_CALL && call->kind != DYN_EXPR_INDIRECT_CALL) continue;
    for (uint32_t k = 0; k < call->item_count; ++k) {
      DynExprId item = a->items[call->item_start + k].expression;
      uint32_t state;
      if (item >= a->expression_count || a->expressions[item].kind != DYN_EXPR_UNARY ||
          a->expressions[item].op != DYN_OP_ADDRESS || !vet_local_name(a, a->expressions[item].left, &state) ||
          !zero_declared[state]) continue;
      filled_by[st->local_id] = state;
      filled_at[st->local_id] = call->span;
      break;
    }
  }
  for (uint32_t local = 0; local < a->local_count; ++local) {
    if (!zero_declared[local] || !passed[local] || reads[local]) continue;
    /* Passed to several calls, or to one call in a loop, it carries what
       one call records to the next, which reads it through the pointer:
       state such as a REPL's variables. */
    if (passed[local] > 1 || vet_in_loop(a, passed_at[local])) continue;
    DynSpan name = a->locals[local].name;
    int length = (int)(name.end_byte - name.start_byte);
    char message[320];
    snprintf(message, sizeof(message),
             "'%.*s' is only ever passed by pointer and never read, so what the calls record in it is lost; "
             "read it, or write `_ = %.*s` to drop it on purpose",
             length, s->text + name.start_byte, length, s->text + name.start_byte);
    sema_vet_note(s, name, false, message);
  }
  for (size_t i = 0; i < a->expression_count; ++i) {
    const DynAstExpr *e = &a->expressions[i];
    if (e->kind != DYN_EXPR_BINARY || (e->op != DYN_OP_EQ && e->op != DYN_OP_NE && e->op != DYN_OP_GT)) continue;
    DynExprId length = e->left;
    if (!vet_zero_literal(a, e->right)) {
      if (e->op == DYN_OP_GT || !vet_zero_literal(a, e->left)) continue;
      length = e->right;
    }
    uint32_t result;
    if (length >= a->expression_count || a->expressions[length].kind != DYN_EXPR_LEN ||
        !vet_local_name(a, a->expressions[length].left, &result) || filled_by[result] == UINT32_MAX) continue;
    uint32_t state = filled_by[result];
    /* Fine when the state was read between the call and this test. */
    bool checked = false;
    for (size_t j = 0; j < a->expression_count && !checked; ++j) {
      uint32_t local;
      if (passed_name[j] || !vet_local_name(a, (DynExprId)j, &local) || local != state) continue;
      size_t at = a->expressions[j].span.start_byte;
      checked = at > filled_at[result].start_byte && at < e->span.start_byte;
    }
    if (checked) continue;
    DynSpan result_name = a->locals[result].name, state_name = a->locals[state].name;
    char message[320];
    snprintf(message, sizeof(message),
             "an empty '%.*s' does not mean the call failed, since an empty result can be a success; test '%.*s' instead",
             (int)(result_name.end_byte - result_name.start_byte), s->text + result_name.start_byte,
             (int)(state_name.end_byte - state_name.start_byte), s->text + state_name.start_byte);
    sema_vet_note(s, e->span, false, message);
  }
  /* Reset before read: `state = State{}` (or any new value) while what
     calls recorded in it since it was last read was never looked at. */
  for (size_t i = 0; i < a->statement_count; ++i) {
    const DynAstStmt *st = &a->statements[i];
    /* A local's own assignment names it in local_id, with no target. */
    if (st->kind != DYN_STMT_ASSIGN || st->assignment_op != DYN_OP_NONE || st->target != DYN_NO_EXPR ||
        st->local_id >= a->local_count) continue;
    uint32_t state = st->local_id;
    if (!zero_declared[state] || !passed[state]) continue;
    size_t at = st->span.start_byte;
    /* The last call given &state before the reset, and any read since. */
    size_t last_pass = 0;
    bool any_pass = false;
    for (size_t j = 0; j < a->expression_count; ++j) {
      uint32_t local;
      if (!passed_name[j] || !vet_local_name(a, (DynExprId)j, &local) || local != state) continue;
      size_t where = a->expressions[j].span.start_byte;
      if (where < at && (!any_pass || where > last_pass)) {
        last_pass = where;
        any_pass = true;
      }
    }
    if (!any_pass) continue;
    bool read_since = false;
    for (size_t j = 0; j < a->expression_count && !read_since; ++j) {
      uint32_t local;
      if (passed_name[j] || !vet_local_name(a, (DynExprId)j, &local) || local != state) continue;
      size_t where = a->expressions[j].span.start_byte;
      read_since = where > last_pass && where < at;
    }
    if (read_since) continue;
    DynSpan name = a->locals[state].name;
    int length = (int)(name.end_byte - name.start_byte);
    char message[320];
    snprintf(message, sizeof(message),
             "'%.*s' gets a new value before what the calls recorded in it is read, so that is lost; "
             "read it first, or write `_ = %.*s` to drop it on purpose",
             length, s->text + name.start_byte, length, s->text + name.start_byte);
    sema_vet_note(s, st->span, false, message);
  }
done:
  free(zero_declared);
  free(passed);
  free(passed_at);
  free(reads);
  free(passed_name);
  free(filled_by);
  free(filled_at);
}
/* dyn vet, like Go vet's printf check: a call to a template function with
   a literal template is checked by vet_template_call. A template function
   has a []const u8 template parameter and an any values parameter, a ...any
   pack or a []const any, and either hands the template to
   fmt.template_piece, the template walker every SDK print function uses, or
   passes both parameters on to a template function, in any module. Any other
   function, such as exec(db, "INSERT ... (?, ?)", a, b), is not one. */
typedef struct { int32_t template_at, values_at; } VetTemplateFn;
static bool vet_text_type(DynAstProgram *a, DynType t) {
  if (t == DYN_TYPE_STRING) return true;
  DynAstSlice *slice = dyn_type_is_slice(t) ? sema_slice_info(a, t) : NULL;
  return slice && slice->element == DYN_TYPE_U8;
}
/* The parameter that takes f's values: param_count for a ...any pack. */
static int32_t vet_values_param(DynAstProgram *a, const DynAstFn *f) {
  if (f->variadic && f->variadic_type != DYN_TYPE_ERROR) {
    DynAstSlice *pack = sema_slice_info(a, f->variadic_type);
    if (pack && pack->element == DYN_TYPE_ANY) return (int32_t)f->param_count;
  }
  for (uint32_t p = 0; p < f->param_count; ++p) {
    DynType t = a->params[f->param_start + p].type;
    DynAstSlice *slice = dyn_type_is_slice(t) ? sema_slice_info(a, t) : NULL;
    if (slice && slice->element == DYN_TYPE_ANY) return (int32_t)p;
  }
  return -1;
}
/* fmt.template_piece: its name in core/fmt, which the module rewrite spells
   dyn_m<hex of core/fmt>_template_piece, or template_piece when core/fmt
   itself is checked. */
static bool vet_template_walker(const DynSource *s, const DynAstFn *f) {
  const char *name = s->text + f->name.start_byte;
  size_t length = f->name.end_byte - f->name.start_byte;
  size_t prefix = dyn_module_prefix_length(name, length);
  if (length - prefix != 14 || memcmp(name + prefix, "template_piece", 14)) return false;
  char module[64];
  if (prefix) return dyn_module_prefix_path(name, prefix, module, sizeof(module)) == 8 && !memcmp(module, "core/fmt", 8);
  if (s->modules.count) {
    const char *mpath = dyn_source_module_symbol_path(s, dyn_source_module_at(s, f->name.start_byte));
    if (mpath) return !strcmp(mpath, "core/fmt");
  }
  const char *path, *text;
  size_t line_length, at;
  dyn_source_position(s, f->name.start_byte, &path, &text, &line_length, &at);
  size_t path_length = path ? strlen(path) : 0;
  return path_length >= 16 && dyn_path_in_library(path) && !strcmp(path + path_length - 16, "core/fmt/fmt.dyn");
}
static bool vet_passed_local(const DynAstProgram *a, DynExprId id, uint32_t *local) {
  while (id < a->expression_count && a->expressions[id].kind == DYN_EXPR_CONVERT) id = a->expressions[id].left;
  return vet_local_name(a, id, local);
}
static void vet_format_templates(DynAstProgram *a, const DynSource *s) {
  if (!a->function_count || !a->local_count) return;
  uint32_t walker = UINT32_MAX;
  for (uint32_t f = 0; f < a->function_count; ++f) {
    const DynAstFn *fn = &a->functions[f];
    if (fn->is_generic || fn->foreign) continue;
    if (vet_template_walker(s, fn)) {
      walker = f;
      break;
    }
  }
  if (walker == UINT32_MAX) return;
  uint32_t *seen = NULL;
  size_t seen_capacity = 0;
  VetTemplateFn *found = malloc(a->function_count * sizeof(*found));
  uint32_t *owner = malloc(a->local_count * sizeof(*owner));
  int32_t *param = malloc(a->local_count * sizeof(*param));
  if (!found || !owner || !param) {
    a->allocation_failed = true;
    goto done;
  }
  for (size_t i = 0; i < a->local_count; ++i) owner[i] = UINT32_MAX;
  for (uint32_t f = 0; f < a->function_count; ++f) {
    const DynAstFn *fn = &a->functions[f];
    found[f] = (VetTemplateFn){-1, -1};
    if (fn->is_generic || fn->foreign) continue;
    for (uint32_t p = 0; p < fn->param_count; ++p) {
      uint32_t local = a->params[fn->param_start + p].local_id;
      if (local < a->local_count) { owner[local] = f; param[local] = (int32_t)p; }
    }
    if (fn->variadic && fn->variadic_local_id < a->local_count) {
      owner[fn->variadic_local_id] = f;
      param[fn->variadic_local_id] = (int32_t)fn->param_count;
    }
  }
  /* To a fixed point: a wrapper of a wrapper is found on a later pass. */
  for (unsigned pass = 0; pass < 32; ++pass) {
    bool changed = false;
    for (size_t i = 0; i < a->expression_count; ++i) {
      const DynAstExpr *e = &a->expressions[i];
      if (e->kind != DYN_EXPR_CALL || e->integer >= a->function_count) continue;
      uint32_t g = (uint32_t)e->integer;
      bool base = g == walker;
      if (!base && found[g].template_at < 0) continue;
      uint32_t template_at = base ? 0 : (uint32_t)found[g].template_at;
      if (template_at >= e->item_count) continue;
      uint32_t local;
      if (!vet_passed_local(a, a->items[e->item_start + template_at].expression, &local) || owner[local] == UINT32_MAX)
        continue;
      uint32_t f = owner[local];
      const DynAstFn *fn = &a->functions[f];
      if (found[f].template_at >= 0 || param[local] >= (int32_t)fn->param_count ||
          !vet_text_type(a, a->params[fn->param_start + (uint32_t)param[local]].type))
        continue;
      int32_t values = vet_values_param(a, fn);
      if (values < 0) continue;
      if (!base) {
        /* The callee's values must be f's own values parameter. */
        int32_t values_at = found[g].values_at;
        uint32_t passed;
        if (values_at < 0 || (uint32_t)values_at >= e->item_count ||
            (uint32_t)values_at >= a->functions[g].param_count ||
            !vet_passed_local(a, a->items[e->item_start + (uint32_t)values_at].expression, &passed) ||
            owner[passed] != f || param[passed] != values)
          continue;
      }
      found[f] = (VetTemplateFn){param[local], values};
      changed = true;
    }
    if (!changed) break;
  }
  /* Each instance of a generic has its own copy of a call: check one. */
  size_t seen_count = 0;
  for (size_t i = 0; i < a->expression_count; ++i) {
    const DynAstExpr *e = &a->expressions[i];
    if (e->kind != DYN_EXPR_CALL || e->integer >= a->function_count) continue;
    const DynAstFn *g = &a->functions[e->integer];
    VetTemplateFn t = found[e->integer];
    if (t.template_at < 0 || t.values_at != (int32_t)g->param_count) continue;
    bool again = false;
    for (size_t k = 0; k < seen_count && !again; ++k) again = seen[k] == e->span.start_byte;
    if (again) continue;
    if (seen_count == seen_capacity) {
      size_t grown = seen_capacity ? seen_capacity * 2 : 64;
      uint32_t *more = realloc(seen, grown * sizeof(*more));
      if (!more) break;
      seen = more;
      seen_capacity = grown;
    }
    seen[seen_count++] = e->span.start_byte;
    vet_template_call(a, s, (DynExprId)i, (uint32_t)t.template_at);
  }
done:
  free(seen);
  free(found);
  free(owner);
  free(param);
}
static bool vet_block_uses_region(const DynAstProgram *a, uint32_t start, uint32_t count,
                                  uint32_t reg_local, unsigned depth);
static bool vet_expr_uses_region(const DynAstProgram *a, DynExprId id, uint32_t reg_local, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 128) return false;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_ALLOC || e->kind == DYN_EXPR_ALLOC_MANY || e->kind == DYN_EXPR_PUSH ||
      e->kind == DYN_EXPR_RESERVE || e->kind == DYN_EXPR_SET)
    return true;
  if (e->kind == DYN_EXPR_NAME && reg_local != UINT32_MAX && e->integer == reg_local) return true;
  if (e->kind == DYN_EXPR_CALL && e->integer < a->function_count && a->functions[e->integer].in_region)
    return true;
  if (e->kind == DYN_EXPR_INDIRECT_CALL && e->integer < a->fn_type_count && a->fn_types[e->integer].in_region)
    return true;
  if (vet_expr_uses_region(a, e->left, reg_local, depth + 1)) return true;
  if (vet_expr_uses_region(a, e->right, reg_local, depth + 1))
    return true;
  if (e->kind == DYN_EXPR_SLICE && vet_expr_uses_region(a, (DynExprId)e->integer, reg_local, depth + 1))
    return true;
  if (dyn_expr_has_block(e)) {
    return vet_block_uses_region(a, e->item_start, e->item_count, reg_local, depth + 1);
  }
  for (uint32_t i = 0; i < e->item_count; ++i)
    if (vet_expr_uses_region(a, a->items[e->item_start + i].expression, reg_local, depth + 1))
      return true;
  return false;
}
static bool vet_block_mentions_local(const DynAstProgram *a, uint32_t start, uint32_t count,
                                     uint32_t lid, unsigned depth);
static bool vet_block_uses_region(const DynAstProgram *a, uint32_t start, uint32_t count,
                                  uint32_t reg_local, unsigned depth) {
  if (depth > 128) return false;
  for (uint32_t i = 0; i < count; ++i) {
    const DynAstStmt *st = &a->statements[a->children[start + i]];
    if (st->kind == DYN_STMT_REGION) {
      /* Config options (e.g. `from: &out`) or an inner `in out { ... }` use the caller's region. */
      if (vet_expr_uses_region(a, st->expression, reg_local, 0)) return true;
      if (reg_local != UINT32_MAX && vet_block_mentions_local(a, st->body_start, st->body_count, reg_local, 0))
        return true;
      continue;
    }
    if (st->kind == DYN_STMT_IN) {
      if (vet_expr_uses_region(a, st->expression, reg_local, 0)) return true;
      if (reg_local != UINT32_MAX && vet_block_mentions_local(a, st->body_start, st->body_count, reg_local, 0))
        return true;
      continue;
    }
    if (vet_expr_uses_region(a, st->expression, reg_local, 0) ||
        vet_expr_uses_region(a, st->target, reg_local, 0))
      return true;
    if (vet_block_uses_region(a, st->body_start, st->body_count, reg_local, depth + 1)) return true;
    if (vet_block_uses_region(a, st->else_start, st->else_count, reg_local, depth + 1)) return true;
    if (st->kind == DYN_STMT_CASE) {
      for (uint32_t j = 0; j < st->case_arm_count; ++j)
        if (vet_block_uses_region(a, a->case_arms[st->case_arm_start + j].body_start,
                                  a->case_arms[st->case_arm_start + j].body_count, reg_local, depth + 1))
          return true;
    }
  }
  return false;
}
static bool vet_expr_mentions_local(const DynAstProgram *a, DynExprId id, uint32_t lid, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 128) return false;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_NAME && e->integer == lid) return true;
  if (vet_expr_mentions_local(a, e->left, lid, depth + 1)) return true;
  if (vet_expr_mentions_local(a, e->right, lid, depth + 1))
    return true;
  if (e->kind == DYN_EXPR_SLICE && vet_expr_mentions_local(a, (DynExprId)e->integer, lid, depth + 1))
    return true;
  if (dyn_expr_has_block(e)) {
    return vet_block_mentions_local(a, e->item_start, e->item_count, lid, depth + 1);
  }
  for (uint32_t i = 0; i < e->item_count; ++i)
    if (vet_expr_mentions_local(a, a->items[e->item_start + i].expression, lid, depth + 1)) return true;
  return false;
}
static bool vet_block_mentions_local(const DynAstProgram *a, uint32_t start, uint32_t count,
                                     uint32_t lid, unsigned depth) {
  if (depth > 128) return false;
  for (uint32_t i = 0; i < count; ++i) {
    const DynAstStmt *st = &a->statements[a->children[start + i]];
    if (vet_expr_mentions_local(a, st->expression, lid, 0) ||
        vet_expr_mentions_local(a, st->target, lid, 0))
      return true;
    if (vet_block_mentions_local(a, st->body_start, st->body_count, lid, depth + 1)) return true;
    if (vet_block_mentions_local(a, st->else_start, st->else_count, lid, depth + 1)) return true;
    if (st->kind == DYN_STMT_CASE) {
      for (uint32_t j = 0; j < st->case_arm_count; ++j)
        if (vet_block_mentions_local(a, a->case_arms[st->case_arm_start + j].body_start,
                                     a->case_arms[st->case_arm_start + j].body_count, lid, depth + 1))
          return true;
    }
  }
  return false;
}
static bool vet_local_escapes_impl(const DynAstProgram *a, uint32_t start, uint32_t count,
                                   uint32_t loop_start, uint32_t loop_count,
                                   uint32_t lid, uint32_t loop_bdepth,
                                   uint32_t *visited, size_t visited_count, unsigned depth) {
  if (depth > 128) return true;
  for (uint32_t i = 0; i < count; ++i) {
    const DynAstStmt *st = &a->statements[a->children[start + i]];
    if (st->kind == DYN_STMT_RETURN && vet_expr_mentions_local(a, st->expression, lid, 0))
      return true;
    if (st->kind == DYN_STMT_LOCAL && st->local_id != lid && st->local_id < a->local_count &&
        st->expression != DYN_NO_EXPR &&
        sema_type_has_pointers((DynAstProgram *)a, a->expressions[st->expression].type, 0) &&
        vet_expr_mentions_local(a, st->expression, lid, 0)) {
      bool seen = false;
      for (size_t v = 0; v < visited_count; ++v)
        if (visited[v] == st->local_id) { seen = true; break; }
      if (!seen && visited_count < 16) {
        visited[visited_count] = st->local_id;
        if (vet_local_escapes_impl(a, loop_start, loop_count, loop_start, loop_count,
                                   st->local_id, loop_bdepth, visited, visited_count + 1, depth + 1))
          return true;
      }
    }
    if (st->kind == DYN_STMT_ASSIGN && st->expression != DYN_NO_EXPR &&
        sema_type_has_pointers((DynAstProgram *)a, a->expressions[st->expression].type, 0) &&
        vet_expr_mentions_local(a, st->expression, lid, 0)) {
      uint32_t tloc = st->target != DYN_NO_EXPR ? sema_expr_root_local(a, st->target) : st->local_id;
      if (tloc == UINT32_MAX || (tloc < a->local_count && a->locals[tloc].depth <= loop_bdepth))
        return true;
      if (tloc != lid && tloc < a->local_count) {
        bool seen = false;
        for (size_t v = 0; v < visited_count; ++v)
          if (visited[v] == tloc) { seen = true; break; }
        if (!seen && visited_count < 16) {
          visited[visited_count] = tloc;
          if (vet_local_escapes_impl(a, loop_start, loop_count, loop_start, loop_count,
                                     tloc, loop_bdepth, visited, visited_count + 1, depth + 1))
            return true;
        }
      }
    }
    if (st->kind == DYN_STMT_EXPR && st->expression != DYN_NO_EXPR) {
      DynExprId eid = st->expression;
      while (eid < a->expression_count &&
             (a->expressions[eid].kind == DYN_EXPR_TRY || a->expressions[eid].kind == DYN_EXPR_CATCH))
        eid = a->expressions[eid].left;
      const DynAstExpr *e = eid < a->expression_count ? &a->expressions[eid] : &a->expressions[st->expression];
      if ((e->kind == DYN_EXPR_PUSH || e->kind == DYN_EXPR_SET) &&
          (vet_expr_mentions_local(a, e->right, lid, 0) ||
           (e->item_count > 0 && vet_expr_mentions_local(a, a->items[e->item_start].expression, lid, 0)))) {
        uint32_t tloc = sema_expr_root_local(a, e->left);
        if (tloc == UINT32_MAX || (tloc < a->local_count && a->locals[tloc].depth <= loop_bdepth))
          return true;
        if (tloc != lid && tloc < a->local_count) {
          bool seen = false;
          for (size_t v = 0; v < visited_count; ++v)
            if (visited[v] == tloc) { seen = true; break; }
          if (!seen && visited_count < 16) {
            visited[visited_count] = tloc;
            if (vet_local_escapes_impl(a, loop_start, loop_count, loop_start, loop_count,
                                       tloc, loop_bdepth, visited, visited_count + 1, depth + 1))
              return true;
          }
        }
      }
      if (e->kind == DYN_EXPR_CALL && e->item_count >= 2 &&
          vet_expr_mentions_local(a, st->expression, lid, 0)) {
        /* Passing `lid` alongside a mutable pointer to an outer or escaping local
           (e.g. `json.add(groups, row)`) may attach `lid` into that structure. */
        for (uint32_t k = 0; k < e->item_count; ++k) {
          DynExprId arg = a->items[e->item_start + k].expression;
          if (arg == DYN_NO_EXPR || arg >= a->expression_count) continue;
          DynType at = sema_underlying_type((DynAstProgram *)a, a->expressions[arg].type);
          if (!dyn_type_is_pointer(at) || a->pointers[at - DYN_TYPE_POINTER_BASE].is_const) continue;
          uint32_t tloc = sema_expr_root_local(a, arg);
          if (tloc != lid && (tloc == UINT32_MAX || (tloc < a->local_count && a->locals[tloc].depth <= loop_bdepth)))
            return true;
          if (tloc != lid && tloc < a->local_count) {
            bool seen = false;
            for (size_t v = 0; v < visited_count; ++v)
              if (visited[v] == tloc) { seen = true; break; }
            if (!seen && visited_count < 16) {
              visited[visited_count] = tloc;
              if (vet_local_escapes_impl(a, loop_start, loop_count, loop_start, loop_count,
                                         tloc, loop_bdepth, visited, visited_count + 1, depth + 1))
                return true;
            }
          }
        }
      }
    }
    if (vet_local_escapes_impl(a, st->body_start, st->body_count, loop_start, loop_count,
                               lid, loop_bdepth, visited, visited_count, depth + 1))
      return true;
    if (vet_local_escapes_impl(a, st->else_start, st->else_count, loop_start, loop_count,
                               lid, loop_bdepth, visited, visited_count, depth + 1))
      return true;
  }
  return false;
}
static bool vet_local_escapes_block(const DynAstProgram *a, uint32_t start, uint32_t count,
                                    uint32_t lid, uint32_t loop_bdepth, unsigned depth) {
  uint32_t visited[16];
  visited[0] = lid;
  return vet_local_escapes_impl(a, start, count, start, count, lid, loop_bdepth, visited, 1, depth);
}
static bool vet_same_key(const DynAstProgram *a, DynExprId x, DynExprId y, const DynSource *s) {
  if (x == DYN_NO_EXPR || y == DYN_NO_EXPR || x >= a->expression_count || y >= a->expression_count) return false;
  const DynAstExpr *ex = &a->expressions[x], *ey = &a->expressions[y];
  if (ex->kind != ey->kind) return false;
  if (ex->kind == DYN_EXPR_NAME) return ex->integer == ey->integer;
  if (ex->kind == DYN_EXPR_INT) return ex->integer == ey->integer;
  if (ex->kind == DYN_EXPR_STRING) return dyn_span_text_equal(ex->span, ey->span, s);
  return false;
}
static bool vet_block_has_map_lookup(const DynAstProgram *a, uint32_t start, uint32_t count,
                                     uint32_t map_loc, DynExprId key_e, const DynSource *s, unsigned depth);
static bool vet_expr_has_map_lookup(const DynAstProgram *a, DynExprId id,
                                    uint32_t map_loc, DynExprId key_e, const DynSource *s, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 64) return false;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_GET && e->left != DYN_NO_EXPR &&
      sema_expr_root_local(a, e->left) == map_loc && vet_same_key(a, e->right, key_e, s))
    return true;
  if (vet_expr_has_map_lookup(a, e->left, map_loc, key_e, s, depth + 1)) return true;
  if (vet_expr_has_map_lookup(a, e->right, map_loc, key_e, s, depth + 1))
    return true;
  if (!dyn_expr_has_block(e)) {
    for (uint32_t i = 0; i < e->item_count; ++i)
      if (vet_expr_has_map_lookup(a, a->items[e->item_start + i].expression, map_loc, key_e, s, depth + 1))
        return true;
  }
  return false;
}
static bool vet_block_has_map_lookup(const DynAstProgram *a, uint32_t start, uint32_t count,
                                     uint32_t map_loc, DynExprId key_e, const DynSource *s, unsigned depth) {
  if (depth > 64) return false;
  for (uint32_t i = 0; i < count; ++i) {
    const DynAstStmt *st = &a->statements[a->children[start + i]];
    if (vet_expr_has_map_lookup(a, st->expression, map_loc, key_e, s, 0) ||
        vet_expr_has_map_lookup(a, st->target, map_loc, key_e, s, 0))
      return true;
    if (vet_block_has_map_lookup(a, st->body_start, st->body_count, map_loc, key_e, s, depth + 1)) return true;
    if (vet_block_has_map_lookup(a, st->else_start, st->else_count, map_loc, key_e, s, depth + 1)) return true;
  }
  return false;
}
static bool vet_block_has_reserve(const DynAstProgram *a, uint32_t start, uint32_t count,
                                  uint32_t arr_loc, unsigned depth) {
  if (depth > 64) return false;
  for (uint32_t i = 0; i < count; ++i) {
    const DynAstStmt *st = &a->statements[a->children[start + i]];
    if (st->kind == DYN_STMT_EXPR && st->expression != DYN_NO_EXPR && st->expression < a->expression_count) {
      DynExprId eid = st->expression;
      while (eid < a->expression_count &&
             (a->expressions[eid].kind == DYN_EXPR_TRY || a->expressions[eid].kind == DYN_EXPR_CATCH))
        eid = a->expressions[eid].left;
      const DynAstExpr *e = eid < a->expression_count ? &a->expressions[eid] : &a->expressions[st->expression];
      if (e->kind == DYN_EXPR_RESERVE && sema_expr_root_local(a, e->left) == arr_loc) return true;
    }
    if (st->kind == DYN_STMT_REGION || st->kind == DYN_STMT_IN) {
      if (vet_block_has_reserve(a, st->body_start, st->body_count, arr_loc, depth + 1)) return true;
    }
  }
  return false;
}
static bool vet_expr_allocates(const DynAstProgram *a, DynExprId id, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 128) return false;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_ALLOC || e->kind == DYN_EXPR_ALLOC_MANY)
    return true;
  if (e->kind == DYN_EXPR_CALL && e->integer < a->function_count && a->functions[e->integer].in_region)
    return true;
  if (e->kind == DYN_EXPR_INDIRECT_CALL && e->integer < a->fn_type_count && a->fn_types[e->integer].in_region)
    return true;
  if (vet_expr_allocates(a, e->left, depth + 1)) return true;
  if (vet_expr_allocates(a, e->right, depth + 1))
    return true;
  if (e->kind == DYN_EXPR_SLICE && vet_expr_allocates(a, (DynExprId)e->integer, depth + 1))
    return true;
  if (dyn_expr_has_block(e)) return false;
  for (uint32_t i = 0; i < e->item_count; ++i)
    if (vet_expr_allocates(a, a->items[e->item_start + i].expression, depth + 1))
      return true;
  return false;
}
static bool vet_expr_passes_mut_ptr(const DynAstProgram *a, DynExprId id, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 128) return false;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_CALL || e->kind == DYN_EXPR_INDIRECT_CALL) {
    for (uint32_t k = 0; k < e->item_count; ++k) {
      DynExprId arg = a->items[e->item_start + k].expression;
      if (arg == DYN_NO_EXPR || arg >= a->expression_count) continue;
      DynType at = sema_underlying_type((DynAstProgram *)a, a->expressions[arg].type);
      if (dyn_type_is_pointer(at) && !a->pointers[at - DYN_TYPE_POINTER_BASE].is_const)
        return true;
      if (vet_expr_passes_mut_ptr(a, arg, depth + 1)) return true;
    }
    return false;
  }
  if (vet_expr_passes_mut_ptr(a, e->left, depth + 1)) return true;
  if (vet_expr_passes_mut_ptr(a, e->right, depth + 1))
    return true;
  if (!dyn_expr_has_block(e)) {
    for (uint32_t i = 0; i < e->item_count; ++i)
      if (vet_expr_passes_mut_ptr(a, a->items[e->item_start + i].expression, depth + 1))
        return true;
  }
  return false;
}
static void vet_check_loop_reserve(DynAstProgram *a, const DynSource *s,
                                   uint32_t outer_start, uint32_t outer_count,
                                   const DynAstStmt *for_st) {
  bool bounded_cond = false;
  if (for_st->expression != DYN_NO_EXPR && for_st->expression < a->expression_count) {
    const DynAstExpr *ce = &a->expressions[for_st->expression];
    bounded_cond = (ce->kind == DYN_EXPR_BINARY && (ce->op == DYN_OP_LT || ce->op == DYN_OP_LE));
  }
  if (!for_st->for_range && for_st->target == DYN_NO_EXPR && !bounded_cond) return;
  uint32_t warned[16];
  size_t warned_count = 0;
  for (uint32_t i = 0; i < for_st->body_count; ++i) {
    const DynAstStmt *st = &a->statements[a->children[for_st->body_start + i]];
    uint32_t loc = UINT32_MAX;
    DynSpan warn_span = st->span;
    bool is_map = false;
    if (st->kind == DYN_STMT_EXPR && st->expression != DYN_NO_EXPR && st->expression < a->expression_count) {
      DynExprId eid = st->expression;
      while (eid < a->expression_count &&
             (a->expressions[eid].kind == DYN_EXPR_TRY || a->expressions[eid].kind == DYN_EXPR_CATCH))
        eid = a->expressions[eid].left;
      const DynAstExpr *e = eid < a->expression_count ? &a->expressions[eid] : &a->expressions[st->expression];
      if (e->kind == DYN_EXPR_PUSH) {
        loc = sema_expr_root_local(a, e->left);
        warn_span = e->span;
      } else if (e->kind == DYN_EXPR_SET) {
        loc = sema_expr_root_local(a, e->left);
        warn_span = e->span;
        is_map = true;
      }
    }
    if (loc == UINT32_MAX || loc >= a->local_count) continue;
    if (is_map ? !sema_map_info(a, a->locals[loc].type) : !sema_dyn_array_info(a, a->locals[loc].type)) continue;
    bool already = false;
    for (size_t w = 0; w < warned_count; ++w)
      if (warned[w] == loc) { already = true; break; }
    if (already) continue;
    /* Only flag when the container is a fresh local declared in the enclosing block without `#reserve`. */
    bool declared_here = false;
    for (uint32_t j = 0; j < outer_count; ++j) {
      const DynAstStmt *ost = &a->statements[a->children[outer_start + j]];
      if (ost == for_st) break;
      if (ost->kind == DYN_STMT_LOCAL && ost->local_id == loc && ost->expression == DYN_NO_EXPR) {
        declared_here = true;
        break;
      }
    }
    if (declared_here && !vet_block_has_reserve(a, outer_start, outer_count, loc, 0)) {
      if (warned_count < 16) warned[warned_count++] = loc;
      sema_vet_note(s, warn_span, false,
                    is_map
                        ? "unconditional map insert in a bounded loop without '#reserve'; call '#reserve(&m, count)' before the loop to avoid rehash copies"
                        : "unconditional '#push' in a bounded loop without '#reserve'; call '#reserve(&xs, count)' before the loop to avoid resize copies");
    }
  }
}
static void vet_strip_module_prefix(const DynSource *s, DynSpan span, const char **out_name, size_t *out_len) {
  const char *name = s->text + span.start_byte;
  size_t len = span.end_byte - span.start_byte;
  if (len > 5 && !memcmp(name, "dyn_m", 5)) {
    const char *after = memchr(name + 5, '_', len - 5);
    if (after) {
      len -= (size_t)(after + 1 - name);
      name = after + 1;
    }
  }
  *out_name = name;
  *out_len = len;
}
static bool vet_first_param_is_lock_type(DynAstProgram *a, const DynSource *s, const DynAstFn *fn) {
  if (fn->param_count == 0) return false;
  DynType pt = sema_underlying_type(a, a->params[fn->param_start].type);
  if (!dyn_type_is_pointer(pt)) return false;
  DynType target = sema_underlying_type(a, a->pointers[pt - DYN_TYPE_POINTER_BASE].pointee);
  if (!dyn_type_is_struct(target)) return false;
  return sema_struct_is_trusted_sync(a, s, target - DYN_TYPE_STRUCT_BASE, 0);
}
static int vet_mutex_call_kind(DynAstProgram *a, const DynSource *s, DynExprId id) {
  if (id == DYN_NO_EXPR || id >= a->expression_count) return 0;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind != DYN_EXPR_CALL || e->integer >= a->function_count) return 0;
  const DynAstFn *fn = &a->functions[e->integer];
  if (!vet_first_param_is_lock_type(a, s, fn)) return 0;
  const char *name = NULL;
  size_t len = 0;
  vet_strip_module_prefix(s, fn->name, &name, &len);
  if ((len == 4 && !memcmp(name, "lock", 4)) ||
      (len == 7 && !memcmp(name, "acquire", 7)) ||
      (len == 9 && !memcmp(name, "read_lock", 9)) ||
      (len == 10 && !memcmp(name, "write_lock", 10)))
    return 1;
  if ((len == 6 && !memcmp(name, "unlock", 6)) ||
      (len == 7 && !memcmp(name, "release", 7)) ||
      (len == 11 && !memcmp(name, "read_unlock", 11)) ||
      (len == 12 && !memcmp(name, "write_unlock", 12)))
    return -1;
  return 0;
}
static bool vet_path_has_segment(const char *path, const char *seg) {
  if (!path) return false;
  size_t slen = strlen(seg);
  for (const char *p = path; *p; ++p) {
    if ((p == path || p[-1] == '/' || p[-1] == '\\') &&
        !strncmp(p, seg, slen) && (p[slen] == '/' || p[slen] == '\\'))
      return true;
  }
  return false;
}
static bool vet_name_eq(const char *name, size_t len, const char *lit) {
  return strlen(lit) == len && !memcmp(name, lit, len);
}
static bool vet_name_starts(const char *name, size_t len, const char *prefix) {
  size_t plen = strlen(prefix);
  return len >= plen && !memcmp(name, prefix, plen);
}
static bool vet_is_testing_assert_call(const DynAstProgram *a, const DynSource *s, DynExprId id) {
  if (id == DYN_NO_EXPR || id >= a->expression_count) return false;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind != DYN_EXPR_CALL || e->integer >= a->function_count) return false;
  const DynAstFn *fn = &a->functions[e->integer];
  const char *path, *text; size_t length, at;
  dyn_source_position(s, fn->name.start_byte, &path, &text, &length, &at);
  if (!vet_path_has_segment(path, "std/testing")) return false;
  const char *name = NULL; size_t len = 0;
  vet_strip_module_prefix(s, fn->name, &name, &len);
  return vet_name_starts(name, len, "expect") || vet_name_eq(name, len, "fail");
}
static bool vet_fn_is_blocking_io(const DynSource *s, const DynAstFn *fn) {
  const char *path, *text; size_t length, at;
  dyn_source_position(s, fn->name.start_byte, &path, &text, &length, &at);
  if (!path) return false;
  const char *name = NULL; size_t len = 0;
  vet_strip_module_prefix(s, fn->name, &name, &len);
  if (vet_path_has_segment(path, "std/time"))
    return vet_name_starts(name, len, "sleep");
  if (vet_path_has_segment(path, "std/net"))
    return vet_name_eq(name, len, "dial") || vet_name_eq(name, len, "connect") ||
           vet_name_eq(name, len, "accept") || vet_name_eq(name, len, "read") ||
           vet_name_eq(name, len, "write") || vet_name_eq(name, len, "send") ||
           vet_name_eq(name, len, "recv") || vet_name_starts(name, len, "resolve") ||
           vet_name_starts(name, len, "lookup");
  if (vet_path_has_segment(path, "std/net/http"))
    return vet_name_eq(name, len, "fetch") || vet_name_eq(name, len, "client_fetch") ||
           vet_name_eq(name, len, "get") || vet_name_eq(name, len, "post") ||
           vet_name_eq(name, len, "put") || vet_name_eq(name, len, "delete") ||
           vet_name_eq(name, len, "request") || vet_name_eq(name, len, "send") ||
           vet_name_eq(name, len, "respond") || vet_name_eq(name, len, "write") ||
           vet_name_eq(name, len, "json") || vet_name_eq(name, len, "text") ||
           vet_name_eq(name, len, "html") || vet_name_eq(name, len, "bytes") ||
           vet_name_eq(name, len, "file") || vet_name_eq(name, len, "serve");
  if (vet_path_has_segment(path, "std/fs"))
    return vet_name_starts(name, len, "read") || vet_name_starts(name, len, "write") ||
           vet_name_eq(name, len, "append") || vet_name_eq(name, len, "open") ||
           vet_name_eq(name, len, "create") || vet_name_eq(name, len, "remove") ||
           vet_name_eq(name, len, "rename") || vet_name_eq(name, len, "copy") ||
           vet_name_eq(name, len, "sync") || vet_name_eq(name, len, "stat") ||
           vet_name_eq(name, len, "metadata") || vet_name_eq(name, len, "link_metadata") ||
           vet_name_starts(name, len, "make_directory");
  if (vet_path_has_segment(path, "std/process"))
    return vet_name_eq(name, len, "run") || vet_name_eq(name, len, "exec") ||
           vet_name_eq(name, len, "spawn") || vet_name_eq(name, len, "wait") ||
           vet_name_eq(name, len, "output");
  return false;
}
static bool vet_expr_has_blocking_io(const DynAstProgram *a, const DynSource *s,
                                     DynExprId id, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 128) return false;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_CALL && e->integer < a->function_count &&
      vet_fn_is_blocking_io(s, &a->functions[e->integer]))
    return true;
  if (vet_expr_has_blocking_io(a, s, e->left, depth + 1)) return true;
  if (vet_expr_has_blocking_io(a, s, e->right, depth + 1))
    return true;
  if (!dyn_expr_has_block(e)) {
    for (uint32_t i = 0; i < e->item_count; ++i)
      if (vet_expr_has_blocking_io(a, s, a->items[e->item_start + i].expression, depth + 1))
        return true;
  }
  return false;
}
static bool vet_eval_const_u64(const DynAstProgram *a, DynExprId id, uint64_t *out, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 64) return false;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_INT) {
    *out = (uint64_t)e->integer;
    return true;
  }
  if (e->kind == DYN_EXPR_BOOL) {
    *out = e->boolean ? 1ULL : 0ULL;
    return true;
  }
  if (e->kind == DYN_EXPR_CONVERT || e->kind == DYN_EXPR_CAST)
    return vet_eval_const_u64(a, e->left, out, depth + 1);
  if (e->kind == DYN_EXPR_GLOBAL) {
    uint32_t g = (uint32_t)e->integer;
    if (g < a->global_count && a->globals[g].is_const)
      return vet_eval_const_u64(a, a->globals[g].initializer, out, depth + 1);
    return false;
  }
  if (e->kind == DYN_EXPR_BINARY) {
    uint64_t l = 0, r = 0;
    if (!vet_eval_const_u64(a, e->left, &l, depth + 1) ||
        !vet_eval_const_u64(a, e->right, &r, depth + 1))
      return false;
    switch (e->op) {
    case DYN_OP_ADD: if (l > UINT64_MAX - r) return false; *out = l + r; return true;
    case DYN_OP_SUB: if (l < r) return false; *out = l - r; return true;
    case DYN_OP_MUL: if (r != 0 && l > UINT64_MAX / r) return false; *out = l * r; return true;
    case DYN_OP_DIV: if (r == 0) return false; *out = l / r; return true;
    case DYN_OP_SHL: if (r >= 64) return false; *out = l << r; return true;
    case DYN_OP_SHR: if (r >= 64) return false; *out = l >> r; return true;
    case DYN_OP_BIT_OR: *out = l | r; return true;
    case DYN_OP_BIT_AND: *out = l & r; return true;
    case DYN_OP_BIT_XOR: *out = l ^ r; return true;
    default: return false;
    }
  }
  return false;
}
static bool vet_eval_const_bool(const DynAstProgram *a, DynExprId id, bool *out, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 64) return false;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_BOOL) {
    *out = e->boolean;
    return true;
  }
  if (e->kind == DYN_EXPR_CONVERT)
    return vet_eval_const_bool(a, e->left, out, depth + 1);
  if (e->kind == DYN_EXPR_GLOBAL) {
    uint32_t g = (uint32_t)e->integer;
    if (g < a->global_count && a->globals[g].is_const)
      return vet_eval_const_bool(a, a->globals[g].initializer, out, depth + 1);
  }
  return false;
}
static void vet_check_region_config(DynAstProgram *a, const DynSource *s, DynExprId cfg_id,
                                    bool *out_zoe, bool *out_has_limit, uint64_t *out_limit) {
  if (out_zoe) *out_zoe = false;
  if (out_has_limit) *out_has_limit = false;
  if (out_limit) *out_limit = 0;
  if (cfg_id == DYN_NO_EXPR || cfg_id >= a->expression_count) return;
  const DynAstExpr *cfg = &a->expressions[cfg_id];
  if (cfg->kind != DYN_EXPR_REGION_CONFIG) return;

  bool has_block = false, has_limit = false;
  uint64_t block_val = 0, limit_val = 0;
  bool zoe_true = false;
  DynSpan block_span = cfg->span, zoe_span = cfg->span;

  for (uint32_t i = 0; i < cfg->item_count; ++i) {
    DynAstItem item = a->items[cfg->item_start + i];
    DynSpan ispan = item.name.end_byte > item.name.start_byte ? item.name : cfg->span;
    if (sema_span_is(item.name, s, "block")) {
      has_block = vet_eval_const_u64(a, item.expression, &block_val, 0);
      block_span = ispan;
    } else if (sema_span_is(item.name, s, "limit")) {
      has_limit = vet_eval_const_u64(a, item.expression, &limit_val, 0);
    } else if (sema_span_is(item.name, s, "zero_on_exit")) {
      bool b = false;
      if (vet_eval_const_bool(a, item.expression, &b, 0) && b) {
        zoe_true = true;
        zoe_span = ispan;
      }
    }
  }
  if (out_zoe) *out_zoe = zoe_true;
  if (out_has_limit) *out_has_limit = has_limit;
  if (out_limit) *out_limit = limit_val;

  /* Guard 1: zero_on_exit: true on a large region (>= 1 MiB) */
  if (zoe_true && ((has_limit && limit_val >= 1024ULL * 1024ULL) ||
                   (has_block && block_val >= 1024ULL * 1024ULL))) {
    sema_vet_note(s, zoe_span, false,
                  "'zero_on_exit: true' on a large region (>= 1 MiB) scrubs all touched bytes synchronously on exit and disables 64 MiB VA lanes; isolate secrets in a smaller nested 'zero_on_exit: true' region");
  }
  /* Guard 2: contradictory block > limit */
  if (has_block && has_limit && limit_val > 0 && block_val > limit_val) {
    sema_vet_note(s, block_span, false,
                  "'block:' exceeds 'limit:' on this region; lower 'block:' or raise 'limit:' so reserved block memory is not wasted");
  }
}
static void vet_walk_expr_region_guards(Sema *sema, DynAstProgram *a, const DynSource *s,
                                        DynSpan fn_span, DynExprId id, bool in_zero_on_exit, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 128) return;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_REGION_CONFIG) {
    if (e->span.start_byte >= fn_span.start_byte && e->span.end_byte <= fn_span.end_byte)
      vet_check_region_config(a, s, id, NULL, NULL, NULL);
    return;
  }
  /* Guard 3: large #reserve (> 16 KiB) inside a zero_on_exit: true region */
  if (in_zero_on_exit && e->kind == DYN_EXPR_RESERVE) {
    uint64_t cnt = 0;
    if (vet_eval_const_u64(a, e->right, &cnt, 0) && cnt > 0 && e->left < a->expression_count) {
      DynType lt = sema_underlying_type(a, a->expressions[e->left].type);
      DynAstPointer *pi = sema_pointer_info(a, lt);
      if (pi) {
        DynAstStruct *da = sema_dyn_array_info(a, pi->pointee);
        DynAstStruct *mp = sema_map_info(a, pi->pointee);
        uint64_t elem_sz = 0;
        if (da && !dyn_ast_type_is_open(a, da->elem_type))
          elem_sz = sema_type_layout(sema, a, da->elem_type, false);
        else if (mp && !dyn_ast_type_is_open(a, mp->entry_type))
          elem_sz = sema_type_layout(sema, a, mp->entry_type, false);
        if (elem_sz > 0 && cnt > 16384ULL / elem_sz) {
          sema_vet_note(s, e->span, false,
                        "large '#reserve' (> 16 KiB) inside a 'zero_on_exit: true' region disables 64 MiB zero-copy VA lanes and volatile-scrubs buffers on resize/exit; keep large containers outside secret regions");
        }
      }
    }
  }
  vet_walk_expr_region_guards(sema, a, s, fn_span, e->left, in_zero_on_exit, depth + 1);
  vet_walk_expr_region_guards(sema, a, s, fn_span, e->right, in_zero_on_exit, depth + 1);
  if (e->kind == DYN_EXPR_SLICE)
    vet_walk_expr_region_guards(sema, a, s, fn_span, (DynExprId)e->integer, in_zero_on_exit, depth + 1);
  if (!dyn_expr_has_block(e)) {
    for (uint32_t i = 0; i < e->item_count; ++i)
      vet_walk_expr_region_guards(sema, a, s, fn_span, a->items[e->item_start + i].expression, in_zero_on_exit, depth + 1);
  }
}
static void vet_collect_expr_locals(const DynAstProgram *a, DynExprId id,
                                    uint32_t *out, size_t *count, size_t cap, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 64 || *count >= cap) return;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_NAME) {
    uint32_t loc = (uint32_t)e->integer;
    for (size_t i = 0; i < *count; ++i)
      if (out[i] == loc) return;
    if (*count < cap) out[(*count)++] = loc;
    return;
  }
  vet_collect_expr_locals(a, e->left, out, count, cap, depth + 1);
  vet_collect_expr_locals(a, e->right, out, count, cap, depth + 1);
  if (!dyn_expr_has_block(e)) {
    for (uint32_t i = 0; i < e->item_count; ++i)
      vet_collect_expr_locals(a, a->items[e->item_start + i].expression, out, count, cap, depth + 1);
  }
}
static void vet_collect_block_locals(const DynAstProgram *a, uint32_t start, uint32_t count,
                                     uint32_t *out, size_t *out_count, size_t cap, unsigned depth) {
  if (depth > 32 || *out_count >= cap) return;
  for (uint32_t i = 0; i < count && *out_count < cap; ++i) {
    const DynAstStmt *st = &a->statements[a->children[start + i]];
    vet_collect_expr_locals(a, st->expression, out, out_count, cap, 0);
    vet_collect_expr_locals(a, st->target, out, out_count, cap, 0);
    if (st->body_count) vet_collect_block_locals(a, st->body_start, st->body_count, out, out_count, cap, depth + 1);
    if (st->else_count) vet_collect_block_locals(a, st->else_start, st->else_count, out, out_count, cap, depth + 1);
  }
}
static bool vet_expr_takes_mut_addr_of(const DynAstProgram *a, DynExprId id, uint32_t loc, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 64) return false;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS && e->left < a->expression_count) {
    if (a->expressions[e->left].kind == DYN_EXPR_NAME && (uint32_t)a->expressions[e->left].integer == loc) {
      DynType pt = sema_underlying_type((DynAstProgram *)a, e->type);
      if (dyn_type_is_pointer(pt) && !a->pointers[pt - DYN_TYPE_POINTER_BASE].is_const)
        return true;
    }
  }
  if (vet_expr_takes_mut_addr_of(a, e->left, loc, depth + 1)) return true;
  if (vet_expr_takes_mut_addr_of(a, e->right, loc, depth + 1))
    return true;
  if (!dyn_expr_has_block(e)) {
    for (uint32_t i = 0; i < e->item_count; ++i)
      if (vet_expr_takes_mut_addr_of(a, a->items[e->item_start + i].expression, loc, depth + 1))
        return true;
  }
  return false;
}
static bool vet_block_writes_local(const DynAstProgram *a, uint32_t start, uint32_t count,
                                   uint32_t loc, bool check_mut_addr, unsigned depth) {
  if (depth > 64) return false;
  for (uint32_t i = 0; i < count; ++i) {
    const DynAstStmt *st = &a->statements[a->children[start + i]];
    if (st->kind == DYN_STMT_DEFER || st->kind == DYN_STMT_ERRDEFER) continue;
    if (st->kind == DYN_STMT_ASSIGN) {
      if (st->target == DYN_NO_EXPR && st->local_id == loc) return true;
      if (st->target != DYN_NO_EXPR && st->target < a->expression_count &&
          a->expressions[st->target].kind == DYN_EXPR_NAME &&
          (uint32_t)a->expressions[st->target].integer == loc)
        return true;
    }
    if (check_mut_addr && st->expression != DYN_NO_EXPR &&
        vet_expr_takes_mut_addr_of(a, st->expression, loc, 0))
      return true;
    if (st->body_count && vet_block_writes_local(a, st->body_start, st->body_count, loc, check_mut_addr, depth + 1))
      return true;
    if (st->else_count && vet_block_writes_local(a, st->else_start, st->else_count, loc, check_mut_addr, depth + 1))
      return true;
    if (st->kind == DYN_STMT_CASE) {
      for (uint32_t j = 0; j < st->case_arm_count; ++j)
        if (vet_block_writes_local(a, a->case_arms[st->case_arm_start + j].body_start,
                                   a->case_arms[st->case_arm_start + j].body_count, loc, check_mut_addr, depth + 1))
          return true;
    }
  }
  return false;
}
static bool vet_expr_is_long_lived_call(const DynAstProgram *a, const DynSource *s, DynExprId id, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 64) return false;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_CALL && e->integer < a->function_count) {
    const DynAstFn *fn = &a->functions[e->integer];
    const char *name = NULL; size_t len = 0;
    vet_strip_module_prefix(s, fn->name, &name, &len);
    if (vet_name_eq(name, len, "serve") || vet_name_eq(name, len, "listen_and_serve") ||
        vet_name_eq(name, len, "run_server") || vet_name_eq(name, len, "event_loop") ||
        vet_name_eq(name, len, "spawn"))
      return true;
  }
  if (vet_expr_is_long_lived_call(a, s, e->left, depth + 1)) return true;
  if (vet_expr_is_long_lived_call(a, s, e->right, depth + 1))
    return true;
  if (!dyn_expr_has_block(e)) {
    for (uint32_t i = 0; i < e->item_count; ++i)
      if (vet_expr_is_long_lived_call(a, s, a->items[e->item_start + i].expression, depth + 1))
        return true;
  }
  return false;
}
static bool vet_block_is_process_lifetime(const DynAstProgram *a, const DynSource *s,
                                          uint32_t start, uint32_t count, bool uncapped, unsigned depth) {
  if (depth > 64) return false;
  for (uint32_t i = 0; i < count; ++i) {
    const DynAstStmt *st = &a->statements[a->children[start + i]];
    if (st->kind == DYN_STMT_DEFER || st->kind == DYN_STMT_ERRDEFER) continue;
    if (st->kind == DYN_STMT_FOR && !st->for_range && st->target == DYN_NO_EXPR && st->expression == DYN_NO_EXPR)
      return true;
    if (st->kind == DYN_STMT_REGION && uncapped)
      return true;
    if (st->expression != DYN_NO_EXPR && vet_expr_is_long_lived_call(a, s, st->expression, 0))
      return true;
    if (st->body_count && vet_block_is_process_lifetime(a, s, st->body_start, st->body_count, uncapped, depth + 1))
      return true;
    if (st->else_count && vet_block_is_process_lifetime(a, s, st->else_start, st->else_count, uncapped, depth + 1))
      return true;
    if (st->kind == DYN_STMT_CASE) {
      for (uint32_t j = 0; j < st->case_arm_count; ++j)
        if (vet_block_is_process_lifetime(a, s, a->case_arms[st->case_arm_start + j].body_start,
                                          a->case_arms[st->case_arm_start + j].body_count, uncapped, depth + 1))
          return true;
    }
  }
  return false;
}
static void vet_region_walk_block(Sema *sema, DynAstProgram *a, const DynSource *s,
                                  DynSpan fn_span, uint32_t start, uint32_t count,
                                  bool in_loop, uint32_t loop_bdepth,
                                  uint32_t loop_start, uint32_t loop_count,
                                  bool lock_held, bool in_zero_on_exit,
                                  bool is_main_top, unsigned depth) {
  if (depth > 128) return;
  uint32_t uninit_locs[32];
  size_t uninit_count = 0;
  uint32_t deferred_locs[32];
  DynSpan deferred_spans[32];
  bool deferred_uninit[32];
  size_t deferred_count = 0;

  for (uint32_t i = 0; i < count; ++i) {
    const DynAstStmt *st = &a->statements[a->children[start + i]];
    if (st->kind == DYN_STMT_DEFER || st->kind == DYN_STMT_ERRDEFER) {
      uint32_t refs[16];
      size_t ref_count = 0;
      vet_collect_block_locals(a, st->body_start, st->body_count, refs, &ref_count, 16, 0);
      for (size_t r = 0; r < ref_count && deferred_count < 32; ++r) {
        bool dup = false;
        for (size_t d = 0; d < deferred_count; ++d)
          if (deferred_locs[d] == refs[r]) { dup = true; break; }
        if (dup) continue;
        bool is_uninit = false;
        for (size_t u = 0; u < uninit_count; ++u)
          if (uninit_locs[u] == refs[r]) { is_uninit = true; break; }
        deferred_locs[deferred_count] = refs[r];
        deferred_spans[deferred_count] = st->span;
        deferred_uninit[deferred_count] = is_uninit;
        ++deferred_count;
      }
      continue;
    }
    if (st->kind == DYN_STMT_LOCAL && st->local_id < a->local_count && st->expression == DYN_NO_EXPR) {
      if (uninit_count < 32) uninit_locs[uninit_count++] = st->local_id;
    } else if (st->kind == DYN_STMT_ASSIGN) {
      uint32_t tloc = st->target != DYN_NO_EXPR ? sema_expr_root_local(a, st->target) : st->local_id;
      for (size_t u = 0; u < uninit_count; ++u) {
        if (uninit_locs[u] == tloc) {
          uninit_locs[u] = uninit_locs[--uninit_count];
          break;
        }
      }
    }
    int lk = 0;
    if ((st->kind == DYN_STMT_EXPR || st->kind == DYN_STMT_LOCAL) && st->expression != DYN_NO_EXPR)
      lk = vet_mutex_call_kind(a, s, st->expression);
    if (lk == 1) {
      lock_held = true;
      continue;
    }
    if (lk == -1) {
      lock_held = false;
      continue;
    }
    if (lock_held) {
      if (st->kind == DYN_STMT_REGION) {
        sema_vet_note(s, st->span, false,
                      "allocating inside a mutex lock increases contention; create regions or build values outside the lock");
      } else if (st->kind != DYN_STMT_IN) {
        if (st->expression != DYN_NO_EXPR && vet_expr_has_blocking_io(a, s, st->expression, 0)) {
          sema_vet_note(s, st->span, false,
                        "blocking I/O or sleep while holding a mutex lock stalls other threads; release the lock before network, HTTP, file, subprocess, or sleep calls");
        } else {
          bool allocs = (st->expression != DYN_NO_EXPR && vet_expr_uses_region(a, st->expression, UINT32_MAX, 0));
          if (allocs) {
            sema_vet_note(s, st->span, false,
                          "allocating inside a mutex lock increases contention; build values outside the lock or keep the critical section allocation-free");
          }
        }
      }
    }
    if (st->kind == DYN_STMT_REGION) {
      bool reg_zoe = false, reg_has_limit = false;
      uint64_t reg_limit = 0;
      bool is_fixed = false;
      DynExprId raw_buf = DYN_NO_EXPR;
      if (st->expression != DYN_NO_EXPR && st->expression < a->expression_count) {
        if (a->expressions[st->expression].kind == DYN_EXPR_REGION_CONFIG) {
          vet_check_region_config(a, s, st->expression, &reg_zoe, &reg_has_limit, &reg_limit);
          if (a->expressions[st->expression].left != DYN_NO_EXPR) {
            is_fixed = true;
            raw_buf = a->expressions[st->expression].left;
          }
        } else {
          is_fixed = true;
          raw_buf = st->expression;
        }
      }
      /* Guard 7: oversized stack buffer (>= 64 KiB) backing a fixed region */
      if (is_fixed && raw_buf != DYN_NO_EXPR && raw_buf < a->expression_count) {
        DynExprId b = raw_buf;
        while (b != DYN_NO_EXPR && b < a->expression_count &&
               (a->expressions[b].kind == DYN_EXPR_SLICE || a->expressions[b].kind == DYN_EXPR_CONVERT)) {
          b = a->expressions[b].left;
        }
        if (b != DYN_NO_EXPR && b < a->expression_count && a->expressions[b].kind == DYN_EXPR_NAME) {
          uint32_t bloc = (uint32_t)a->expressions[b].integer;
          if (bloc < a->local_count) {
            DynType bt = sema_underlying_type(a, a->locals[bloc].type);
            if (dyn_type_is_array(bt) && !dyn_ast_type_is_open(a, bt)) {
              uint64_t bsz = sema_type_layout(sema, a, bt, false);
              if (bsz >= 64ULL * 1024ULL) {
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "oversized stack buffer (%llu KiB) backing a fixed region risks stack overflow; use a heap-backed 'region(limit: ...)' instead",
                         (unsigned long long)(bsz / 1024ULL));
                sema_vet_note(s, st->span, false, msg);
              }
            }
          }
        }
      }
      /* Guard 8: defer registered before a region referencing a local initialized inside it */
      for (size_t d = 0; d < deferred_count; ++d) {
        if (vet_block_writes_local(a, st->body_start, st->body_count, deferred_locs[d], deferred_uninit[d], 0)) {
          sema_vet_note(s, deferred_spans[d], false,
                        "'defer' registered before this 'region' references a local initialized inside the region; in LIFO order the region frees memory before 'defer' runs — register 'defer' inside the 'region' instead");
        }
      }
      /* Guard 9: zero_on_exit: true on a process-lifetime region in main() */
      if (is_main_top && reg_zoe) {
        bool uncapped = !reg_has_limit || reg_limit == 0;
        if (vet_block_is_process_lifetime(a, s, st->body_start, st->body_count, uncapped, 0)) {
          sema_vet_note(s, st->span, false,
                        "'zero_on_exit: true' on a process-lifetime region in 'main' keeps secrets in RAM until exit and scrubs the entire app arena on shutdown; move secrets into a short-lived 'region boot' or per-operation secret region");
        }
      }
      /* Inside an inner lexical region, loop-local allocs are reclaimed each iteration! */
      vet_region_walk_block(sema, a, s, fn_span, st->body_start, st->body_count, false, 0, 0, 0, lock_held, reg_zoe, false, depth + 1);
      continue;
    }
    if (st->kind == DYN_STMT_IN) {
      /* Switching regions via 'in' leaves the current zero_on_exit tracking scope. */
      vet_region_walk_block(sema, a, s, fn_span, st->body_start, st->body_count, in_loop, loop_bdepth,
                            loop_start, loop_count, lock_held, false, false, depth + 1);
      continue;
    }
    if (st->expression != DYN_NO_EXPR)
      vet_walk_expr_region_guards(sema, a, s, fn_span, st->expression, in_zero_on_exit, 0);
    if (st->target != DYN_NO_EXPR)
      vet_walk_expr_region_guards(sema, a, s, fn_span, st->target, in_zero_on_exit, 0);
    if (st->kind == DYN_STMT_FOR) {
      vet_check_loop_reserve(a, s, start, count, st);
      uint32_t bdepth = loop_bdepth;
      if (st->local_id < a->local_count && a->locals[st->local_id].depth > 0) {
        bdepth = a->locals[st->local_id].depth - 1;
      } else {
        for (uint32_t k = 0; k < st->body_count; ++k) {
          const DynAstStmt *bst = &a->statements[a->children[st->body_start + k]];
          if (bst->kind == DYN_STMT_LOCAL && bst->local_id < a->local_count &&
              a->locals[bst->local_id].depth > 0) {
            bdepth = a->locals[bst->local_id].depth - 1;
            break;
          }
        }
      }
      vet_region_walk_block(sema, a, s, fn_span, st->body_start, st->body_count, true, bdepth,
                            st->body_start, st->body_count, lock_held, in_zero_on_exit, false, depth + 1);
      continue;
    }
    if (in_loop && st->kind == DYN_STMT_LOCAL && st->local_id < a->local_count) {
      if (st->expression != DYN_NO_EXPR && st->expression < a->expression_count) {
        if (vet_expr_allocates(a, st->expression, 0) &&
            !vet_local_escapes_block(a, loop_start, loop_count, st->local_id, loop_bdepth, 0)) {
          sema_vet_note(s, st->span, false,
                        "loop-local allocation lives in an outer region and grows every iteration; wrap loop work in 'region scratch { ... }'");
        }
      } else if ((sema_dyn_array_info(a, a->locals[st->local_id].type) ||
                  sema_map_info(a, a->locals[st->local_id].type)) &&
                 !vet_local_escapes_block(a, loop_start, loop_count, st->local_id, loop_bdepth, 0)) {
        sema_vet_note(s, st->span, false,
                      "loop-local container allocates in an outer region every iteration; wrap loop work in 'region scratch { ... }' or hoist outside the loop with '#clear'");
      }
    }
    if (in_loop && st->kind == DYN_STMT_ASSIGN && st->expression != DYN_NO_EXPR &&
        st->expression < a->expression_count) {
      uint32_t tloc = st->target != DYN_NO_EXPR ? sema_expr_root_local(a, st->target) : st->local_id;
      if (tloc != UINT32_MAX && tloc < a->local_count &&
          a->locals[tloc].depth <= loop_bdepth &&
          (st->target == DYN_NO_EXPR || a->expressions[st->target].kind == DYN_EXPR_NAME) &&
          sema_underlying_type(a, a->locals[tloc].type) == DYN_TYPE_STRING &&
          vet_expr_allocates(a, st->expression, 0) &&
          vet_expr_mentions_local(a, st->expression, tloc, 0)) {
        sema_vet_note(s, st->span, false,
                      "O(N^2) string growth in a loop: reassigning an outer 'str' from an allocating expression copies the whole string every iteration; use 'strings.Builder' (or '[..]u8' with '#reserve')");
      }
    }
    if (in_loop && st->kind == DYN_STMT_EXPR && st->expression != DYN_NO_EXPR &&
        st->expression < a->expression_count) {
      DynExprId eid = st->expression;
      while (eid < a->expression_count &&
             (a->expressions[eid].kind == DYN_EXPR_TRY || a->expressions[eid].kind == DYN_EXPR_CATCH))
        eid = a->expressions[eid].left;
      const DynAstExpr *e = eid < a->expression_count ? &a->expressions[eid] : &a->expressions[st->expression];
      if (e->kind != DYN_EXPR_PUSH && e->kind != DYN_EXPR_SET && e->kind != DYN_EXPR_RESERVE &&
          !vet_is_testing_assert_call(a, s, st->expression) &&
          vet_expr_allocates(a, st->expression, 0) &&
          !vet_expr_passes_mut_ptr(a, st->expression, 0)) {
        sema_vet_note(s, st->span, false,
                      "loop statement allocates in an outer region every iteration; wrap loop work in 'region scratch { ... }'");
      }
    }
    if (st->kind == DYN_STMT_IF && st->expression != DYN_NO_EXPR && st->expression < a->expression_count) {
      const DynAstExpr *cond = &a->expressions[st->expression];
      if (cond->kind == DYN_EXPR_BINARY && cond->op == DYN_OP_IN) {
        uint32_t mloc = sema_expr_root_local(a, cond->right);
        if (mloc != UINT32_MAX &&
            vet_block_has_map_lookup(a, st->body_start, st->body_count, mloc, cond->left, s, 0)) {
          sema_vet_note(s, cond->span, false,
                        "redundant map lookup: 'k in m' followed by '#get(&m, k)' hashes twice; use '#get(&m, k) catch ...' directly");
        }
      }
    }
    if (st->body_count)
      vet_region_walk_block(sema, a, s, fn_span, st->body_start, st->body_count, in_loop, loop_bdepth, loop_start, loop_count, lock_held, in_zero_on_exit, false, depth + 1);
    if (st->else_count)
      vet_region_walk_block(sema, a, s, fn_span, st->else_start, st->else_count, in_loop, loop_bdepth, loop_start, loop_count, lock_held, in_zero_on_exit, false, depth + 1);
    if (st->kind == DYN_STMT_CASE) {
      for (uint32_t j = 0; j < st->case_arm_count; ++j)
        vet_region_walk_block(sema, a, s, fn_span, a->case_arms[st->case_arm_start + j].body_start,
                              a->case_arms[st->case_arm_start + j].body_count,
                              in_loop, loop_bdepth, loop_start, loop_count, lock_held, in_zero_on_exit, false, depth + 1);
    }
  }
}
static bool vet_is_tiny_region_struct(DynAstProgram *a, DynType t) {
  t = sema_underlying_type(a, t);
  if (!dyn_type_is_struct(t)) return false;
  const DynAstStruct *st = &a->structs[t - DYN_TYPE_STRUCT_BASE];
  if (st->is_dyn_array || st->is_map || st->is_map_entry) return false;
  bool has_reg = false;
  uint32_t non_reg = 0;
  for (uint32_t f = 0; f < st->field_count; ++f) {
    DynType ft = sema_underlying_type(a, a->fields[st->field_start + f].type);
    if (ft == DYN_TYPE_REGION) { has_reg = true; continue; }
    if (sema_dyn_array_info(a, ft) || sema_map_info(a, ft)) return false;
    ++non_reg;
  }
  return has_reg && non_reg > 0 && non_reg <= 2;
}
static void vet_shallow_struct_copy_block(DynAstProgram *a, const DynSource *s,
                                          const DynAstFn *fn, uint32_t start,
                                          uint32_t count, unsigned depth) {
  if (depth > 128) return;
  for (uint32_t i = 0; i < count; ++i) {
    const DynAstStmt *st = &a->statements[a->children[start + i]];
    if (st->kind == DYN_STMT_ASSIGN && st->assignment_op == DYN_OP_NONE &&
        st->target != DYN_NO_EXPR && st->expression != DYN_NO_EXPR &&
        st->target < a->expression_count && st->expression < a->expression_count) {
      const DynAstExpr *te = &a->expressions[st->target];
      const DynAstExpr *re = &a->expressions[st->expression];
      if (te->kind == DYN_EXPR_UNARY && te->op == DYN_OP_DEREF &&
          (re->kind == DYN_EXPR_NAME || (re->kind == DYN_EXPR_UNARY && re->op == DYN_OP_DEREF))) {
        DynType tt = sema_underlying_type(a, te->type);
        if (dyn_type_is_struct(tt)) {
          const DynAstStruct *ds = &a->structs[tt - DYN_TYPE_STRUCT_BASE];
          if (!ds->is_dyn_array && !ds->is_map && !ds->is_map_entry &&
              sema_type_has_pointers(a, tt, 0)) {
            uint32_t rloc = sema_expr_root_local(a, st->expression);
            uint32_t tloc = sema_expr_root_local(a, st->target);
            bool rhs_is_param = false;
            for (uint32_t k = 0; k < fn->param_count; ++k)
              if (a->params[fn->param_start + k].local_id == rloc) rhs_is_param = true;
            if (rhs_is_param && tloc != UINT32_MAX && tloc != rloc &&
                tloc < a->local_count && a->locals[tloc].region_depth > 0) {
              sema_vet_note(s, st->span, false,
                            "shallow-copying struct with pointer/slice/str fields from a parameter into a region allocation is fragile; construct an explicit struct literal and 'mem.clone(...)' owned fields");
            }
          }
        }
      }
    }
    if (st->body_count)
      vet_shallow_struct_copy_block(a, s, fn, st->body_start, st->body_count, depth + 1);
    if (st->else_count)
      vet_shallow_struct_copy_block(a, s, fn, st->else_start, st->else_count, depth + 1);
    if (st->kind == DYN_STMT_CASE) {
      for (uint32_t j = 0; j < st->case_arm_count; ++j)
        vet_shallow_struct_copy_block(a, s, fn, a->case_arms[st->case_arm_start + j].body_start,
                                      a->case_arms[st->case_arm_start + j].body_count, depth + 1);
    }
  }
}
static void vet_regions(Sema *sema, DynAstProgram *a, const DynSource *s) {
  /* 0. Large static globals (>= 1 MiB) bloating .bss / process memory. */
  for (uint32_t i = 0; i < a->global_count; ++i) {
    const DynAstGlobal *g = &a->globals[i];
    if (g->is_const || g->foreign || g->name.end_byte <= g->name.start_byte) continue;
    if (dyn_ast_type_is_open(a, g->type)) continue;
    uint64_t sz = sema_type_layout(sema, a, g->type, false);
    if (sz >= 1024ULL * 1024ULL) {
      char msg[256];
      snprintf(msg, sizeof(msg),
               "large static global (%llu KiB) bloats '.bss' and process memory; allocate on demand in a 'region' or store pointers '[N]*T' instead of inline '[N]T'",
               (unsigned long long)(sz / 1024ULL));
      sema_vet_note(s, g->name, false, msg);
    }
  }
  /* 1. Dead `mem: region` field on a struct that has no pointer, slice, str, or container fields,
        and advisory on tiny `mem: region` structs stored in `[..]T` / `map[K]V`. */
  for (uint32_t i = 0; i < a->struct_count; ++i) {
    const DynAstStruct *st = &a->structs[i];
    if (st->is_template || st->open_instance || st->template_of ||
        st->is_dyn_array || st->is_map || st->is_map_entry ||
        st->span.end_byte <= st->span.start_byte)
      continue;
    uint32_t rfield = UINT32_MAX;
    bool has_other_ptr = false;
    for (uint32_t f = 0; f < st->field_count; ++f) {
      const DynAstField *fld = &a->fields[st->field_start + f];
      DynType ft = sema_underlying_type(a, fld->type);
      if (ft == DYN_TYPE_REGION) {
        rfield = f;
        if (fld->has_default && fld->default_value != DYN_NO_EXPR)
          vet_check_region_config(a, s, fld->default_value, NULL, NULL, NULL);
      } else if (sema_type_has_pointers(a, ft, 0)) {
        has_other_ptr = true;
      }
      const DynAstStruct *da = sema_dyn_array_info(a, ft);
      const DynAstStruct *mp = sema_map_info(a, ft);
      if ((da && vet_is_tiny_region_struct(a, da->elem_type)) ||
          (mp && vet_is_tiny_region_struct(a, mp->val_type))) {
        sema_vet_note(s, fld->name, false,
                      "tiny struct owning a 'region' stored in a collection; allocate in the parent region unless individual deletes must reclaim large RAM");
      }
    }
    if (rfield != UINT32_MAX && !has_other_ptr) {
      sema_vet_note(s, a->fields[st->field_start + rfield].name, false,
                    "struct has a 'region' field but no pointer, slice, str, or container fields; drop the 'region' field");
    }
  }
  /* 2. Unused `in region` function signature & 3/4. Loop-local allocs + redundant map double lookup. */
  for (uint32_t f = 0; f < a->function_count; ++f) {
    const DynAstFn *fn = &a->functions[f];
    if (fn->foreign || fn->interface_only || fn->is_generic || fn->is_instance) continue;
    if (fn->in_region && !vet_block_uses_region(a, fn->body_start, fn->body_count, fn->region_local_id, 0)) {
      sema_vet_note(s, fn->name, false,
                    "function is marked 'in region' but never allocates in the caller's region; remove 'in region'");
    }
    if (fn->in_region)
      vet_shallow_struct_copy_block(a, s, fn, fn->body_start, fn->body_count, 0);
    const char *fname = NULL; size_t flen = 0;
    vet_strip_module_prefix(s, fn->name, &fname, &flen);
    bool is_main_top = vet_name_eq(fname, flen, "main");
    vet_region_walk_block(sema, a, s, fn->span, fn->body_start, fn->body_count, false, 0, 0, 0, false, false, is_main_top, 0);
  }
}
bool sema_vet_span_no_race_check(const DynSource *s, DynSpan span) {
  if (!s || dyn_reflection_prelude_span(span, s)) return true;
  for (size_t i = 0; i < s->map_count; ++i) {
    if (span.start_byte >= s->maps[i].start && span.start_byte < s->maps[i].end)
      return s->maps[i].no_race_check;
  }
  return false;
}
static bool vet_type_is_sync_primitive(DynAstProgram *a, const DynSource *s, DynType t) {
  t = sema_underlying_type(a, t);
  if (dyn_type_is_pointer(t))
    t = sema_underlying_type(a, a->pointers[t - DYN_TYPE_POINTER_BASE].pointee);
  return sema_type_is_sync(a, s, t, 0);
}
static uint32_t vet_first_fn_param_index(DynAstProgram *a, const DynAstFn *fn) {
  for (uint32_t p = 0; p < fn->param_count; ++p) {
    DynType pt = sema_underlying_type(a, a->params[fn->param_start + p].type);
    if (dyn_type_is_function(pt)) return p;
    if (dyn_type_is_pointer(pt) && dyn_type_is_function(sema_underlying_type(a, a->pointers[pt - DYN_TYPE_POINTER_BASE].pointee)))
      return p;
  }
  return UINT32_MAX;
}
static bool vet_fn_is_os_thread_creator(const DynSource *s, const DynAstFn *fn) {
  if (!fn->foreign) return false;
  DynSpan ln = fn->link_name;
  return sema_span_is(ln, s, "pthread_create") ||
         sema_span_is(ln, s, "thrd_create") ||
         sema_span_is(ln, s, "CreateThread") ||
         sema_span_is(ln, s, "_beginthreadex") ||
         sema_span_is(ln, s, "bsdthread_create") ||
         sema_span_is(ln, s, "dyn_thread_spawn") ||
         sema_span_is(ln, s, "dyn_win_thread_spawn");
}
static bool vet_fn_is_send_sync_spawner(DynAstProgram *a, const DynAstFn *fn, uint32_t *entry_arg) {
  if (!fn->is_instance || fn->generic >= a->generic_count) return false;
  const DynAstGeneric *gp = &a->generics[fn->generic];
  bool has_send_sync = false;
  for (uint32_t k = 0; k < gp->type_param_count; ++k) {
    if (gp->type_constraints[k].kind_mask & (DYN_CONSTRAINT_SEND | DYN_CONSTRAINT_SYNC)) {
      has_send_sync = true;
      break;
    }
  }
  if (!has_send_sync) return false;
  uint32_t fparam = vet_first_fn_param_index(a, fn);
  if (fparam == UINT32_MAX) return false;
  *entry_arg = fparam;
  return true;
}
typedef struct {
  uint32_t *callee;
  uint32_t *caller;
  uint32_t count;
  uint32_t cap;
  bool oom;
} VetEdgeBuf;
static void vet_edge_push(VetEdgeBuf *eb, uint32_t caller_fn, uint32_t callee_fn) {
  if (!eb || eb->oom || caller_fn == callee_fn) return;
  if (eb->count > 0 && eb->caller[eb->count - 1] == caller_fn &&
      eb->callee[eb->count - 1] == callee_fn)
    return;
  if (eb->count >= eb->cap) {
    uint32_t ncap = eb->cap ? eb->cap * 2 : 256;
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
static void vet_scan_fn_block(const DynAstProgram *a, uint32_t start, uint32_t count,
                              uint32_t caller_fn, VetEdgeBuf *eb, const uint8_t *unsafe_global,
                              uint8_t *has_unsafe, unsigned depth);
static void vet_scan_fn_expr(const DynAstProgram *a, DynExprId id, uint32_t caller_fn,
                             VetEdgeBuf *eb, const uint8_t *unsafe_global,
                             uint8_t *has_unsafe, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 64) return;
  const DynAstExpr *e = &a->expressions[id];
  if (eb && e->kind == DYN_EXPR_CALL && e->integer < a->function_count)
    vet_edge_push(eb, caller_fn, (uint32_t)e->integer);
  if (unsafe_global && has_unsafe && !*has_unsafe &&
      e->kind == DYN_EXPR_GLOBAL && e->integer < a->global_count && unsafe_global[e->integer])
    *has_unsafe = 1;
  if (dyn_expr_has_block(e)) {
    vet_scan_fn_expr(a, e->left, caller_fn, eb, unsafe_global, has_unsafe, depth + 1);
    vet_scan_fn_block(a, e->item_start, e->item_count, caller_fn, eb, unsafe_global, has_unsafe, depth + 1);
    return;
  }
  vet_scan_fn_expr(a, e->left, caller_fn, eb, unsafe_global, has_unsafe, depth + 1);
  vet_scan_fn_expr(a, e->right, caller_fn, eb, unsafe_global, has_unsafe, depth + 1);
  for (uint32_t i = 0; i < e->item_count; ++i)
    vet_scan_fn_expr(a, a->items[e->item_start + i].expression, caller_fn, eb, unsafe_global, has_unsafe, depth + 1);
}
static void vet_scan_fn_block(const DynAstProgram *a, uint32_t start, uint32_t count,
                              uint32_t caller_fn, VetEdgeBuf *eb, const uint8_t *unsafe_global,
                              uint8_t *has_unsafe, unsigned depth) {
  if (depth > 96) return;
  for (uint32_t i = 0; i < count; ++i) {
    const DynAstStmt *st = &a->statements[a->children[start + i]];
    vet_scan_fn_expr(a, st->target, caller_fn, eb, unsafe_global, has_unsafe, depth + 1);
    vet_scan_fn_expr(a, st->expression, caller_fn, eb, unsafe_global, has_unsafe, depth + 1);
    if (st->body_count)
      vet_scan_fn_block(a, st->body_start, st->body_count, caller_fn, eb, unsafe_global, has_unsafe, depth + 1);
    if (st->else_count)
      vet_scan_fn_block(a, st->else_start, st->else_count, caller_fn, eb, unsafe_global, has_unsafe, depth + 1);
    if (st->kind == DYN_STMT_CASE) {
      for (uint32_t j = 0; j < st->case_arm_count; ++j)
        vet_scan_fn_block(a, a->case_arms[st->case_arm_start + j].body_start,
                          a->case_arms[st->case_arm_start + j].body_count,
                          caller_fn, eb, unsafe_global, has_unsafe, depth + 1);
    }
  }
}
#ifndef _WIN32
typedef struct {
  const DynAstProgram *a;
  const uint8_t *can_spawn;
  const uint8_t *unsafe_global;
  uint8_t *fn_has_unsafe;
  VetEdgeBuf worker_edges[16];
  uint32_t fn_count;
  atomic_uint next;
} VetScanWave;
static void vet_scan_worker(void *raw, unsigned id, unsigned total) {
  (void)total;
  VetScanWave *w = raw;
  const DynAstProgram *a = w->a;
  VetEdgeBuf *eb = &w->worker_edges[id];
  for (;;) {
    uint32_t f = atomic_fetch_add(&w->next, 32);
    if (f >= w->fn_count) break;
    uint32_t end = f + 32 < w->fn_count ? f + 32 : w->fn_count;
    for (; f < end; ++f) {
      const DynAstFn *fn = &a->functions[f];
      if (fn->foreign || fn->interface_only || fn->is_generic || fn->body_count == 0) continue;
      VetEdgeBuf *cur_eb = w->can_spawn[f] ? NULL : eb;
      uint8_t *hu = (w->unsafe_global && !fn->is_instance) ? &w->fn_has_unsafe[f] : NULL;
      if (!cur_eb && !hu) continue;
      vet_scan_fn_block(a, fn->body_start, fn->body_count, f, cur_eb, w->unsafe_global, hu, 0);
      if (eb->oom) break;
    }
    if (eb->oom) break;
  }
}
#endif
static uint32_t vet_expr_fn_target(const DynAstProgram *a, DynExprId id, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 16) return UINT32_MAX;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_FUNCTION && e->integer < a->function_count) return (uint32_t)e->integer;
  if (e->kind == DYN_EXPR_CAST || e->kind == DYN_EXPR_BITCAST || e->kind == DYN_EXPR_CONVERT)
    return vet_expr_fn_target(a, e->left, depth + 1);
  return UINT32_MAX;
}
static void vet_propagate_thread_calls_expr(DynAstProgram *a, const DynSource *s, DynExprId id,
                                            bool lock_held, uint8_t *reach, bool *changed, unsigned depth);
static void vet_propagate_thread_calls_block(DynAstProgram *a, const DynSource *s, uint32_t start,
                                             uint32_t count, bool lock_held, uint8_t *reach,
                                             bool *changed, unsigned depth) {
  if (depth > 96) return;
  for (uint32_t i = 0; i < count; ++i) {
    const DynAstStmt *st = &a->statements[a->children[start + i]];
    if (st->kind == DYN_STMT_DEFER || st->kind == DYN_STMT_ERRDEFER) {
      vet_propagate_thread_calls_block(a, s, st->body_start, st->body_count, lock_held, reach, changed, depth + 1);
      continue;
    }
    int lk = 0;
    if ((st->kind == DYN_STMT_EXPR || st->kind == DYN_STMT_LOCAL) && st->expression != DYN_NO_EXPR)
      lk = vet_mutex_call_kind(a, s, st->expression);
    if (lk == 1) { lock_held = true; continue; }
    if (lk == -1) { lock_held = false; continue; }
    vet_propagate_thread_calls_expr(a, s, st->target, lock_held, reach, changed, depth + 1);
    vet_propagate_thread_calls_expr(a, s, st->expression, lock_held, reach, changed, depth + 1);
    if (st->body_count)
      vet_propagate_thread_calls_block(a, s, st->body_start, st->body_count, lock_held, reach, changed, depth + 1);
    if (st->else_count)
      vet_propagate_thread_calls_block(a, s, st->else_start, st->else_count, lock_held, reach, changed, depth + 1);
    if (st->kind == DYN_STMT_CASE) {
      for (uint32_t j = 0; j < st->case_arm_count; ++j)
        vet_propagate_thread_calls_block(a, s, a->case_arms[st->case_arm_start + j].body_start,
                                         a->case_arms[st->case_arm_start + j].body_count,
                                         lock_held, reach, changed, depth + 1);
    }
  }
}
static void vet_propagate_thread_calls_expr(DynAstProgram *a, const DynSource *s, DynExprId id,
                                            bool lock_held, uint8_t *reach, bool *changed, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 64) return;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_CALL && e->integer < a->function_count) {
    uint8_t bit = lock_held ? 2u : 1u;
    if (!(reach[e->integer] & bit)) {
      reach[e->integer] |= bit;
      *changed = true;
    }
  }
  if (dyn_expr_has_block(e)) {
    vet_propagate_thread_calls_expr(a, s, e->left, lock_held, reach, changed, depth + 1);
    vet_propagate_thread_calls_block(a, s, e->item_start, e->item_count, lock_held, reach, changed, depth + 1);
    return;
  }
  vet_propagate_thread_calls_expr(a, s, e->left, lock_held, reach, changed, depth + 1);
  vet_propagate_thread_calls_expr(a, s, e->right, lock_held, reach, changed, depth + 1);
  for (uint32_t i = 0; i < e->item_count; ++i)
    vet_propagate_thread_calls_expr(a, s, a->items[e->item_start + i].expression, lock_held, reach, changed, depth + 1);
}
static bool vet_call_is_sync_or_atomic(DynAstProgram *a, const DynSource *s, DynExprId id) {
  if (id == DYN_NO_EXPR || id >= a->expression_count) return false;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind != DYN_EXPR_CALL || e->integer >= a->function_count) return false;
  const DynAstFn *fn = &a->functions[e->integer];
  if (sema_vet_span_no_race_check(s, fn->name)) return true;
  return fn->param_count > 0 && vet_type_is_sync_primitive(a, s, a->params[fn->param_start].type);
}
static void vet_check_thread_globals_expr(DynAstProgram *a, const DynSource *s, DynExprId id,
                                          DynSpan fallback_span, bool lock_held,
                                          const uint8_t *unsafe_global, uint32_t *warned,
                                          size_t *warned_count, unsigned *errors, unsigned depth);
static void vet_check_thread_globals_block(DynAstProgram *a, const DynSource *s, uint32_t start,
                                           uint32_t count, bool lock_held,
                                           const uint8_t *unsafe_global, uint32_t *warned,
                                           size_t *warned_count, unsigned *errors, unsigned depth) {
  if (depth > 96) return;
  for (uint32_t i = 0; i < count; ++i) {
    const DynAstStmt *st = &a->statements[a->children[start + i]];
    if (st->kind == DYN_STMT_DEFER || st->kind == DYN_STMT_ERRDEFER) continue;
    int lk = 0;
    if ((st->kind == DYN_STMT_EXPR || st->kind == DYN_STMT_LOCAL) && st->expression != DYN_NO_EXPR)
      lk = vet_mutex_call_kind(a, s, st->expression);
    if (lk == 1) { lock_held = true; continue; }
    if (lk == -1) { lock_held = false; continue; }
    if (!lock_held) {
      vet_check_thread_globals_expr(a, s, st->target, st->span, false, unsafe_global, warned, warned_count, errors, depth + 1);
      vet_check_thread_globals_expr(a, s, st->expression, st->span, false, unsafe_global, warned, warned_count, errors, depth + 1);
    }
    if (st->body_count)
      vet_check_thread_globals_block(a, s, st->body_start, st->body_count, lock_held, unsafe_global, warned, warned_count, errors, depth + 1);
    if (st->else_count)
      vet_check_thread_globals_block(a, s, st->else_start, st->else_count, lock_held, unsafe_global, warned, warned_count, errors, depth + 1);
    if (st->kind == DYN_STMT_CASE) {
      for (uint32_t j = 0; j < st->case_arm_count; ++j)
        vet_check_thread_globals_block(a, s, a->case_arms[st->case_arm_start + j].body_start,
                                       a->case_arms[st->case_arm_start + j].body_count,
                                       lock_held, unsafe_global, warned, warned_count, errors, depth + 1);
    }
  }
}
static void vet_check_thread_globals_expr(DynAstProgram *a, const DynSource *s, DynExprId id,
                                          DynSpan fallback_span, bool lock_held,
                                          const uint8_t *unsafe_global, uint32_t *warned,
                                          size_t *warned_count, unsigned *errors, unsigned depth) {
  if (lock_held || id == DYN_NO_EXPR || id >= a->expression_count || depth > 64) return;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_GLOBAL && e->integer < a->global_count) {
    uint32_t gid = (uint32_t)e->integer;
    if (unsafe_global && unsafe_global[gid]) {
      const DynAstGlobal *g = &a->globals[gid];
      bool seen = false;
      for (size_t w = 0; w < *warned_count; ++w)
        if (warned[w] == gid) { seen = true; break; }
      if (!seen) {
        if (*warned_count < 16) warned[(*warned_count)++] = gid;
        const char *gname = NULL; size_t glen = 0;
        vet_strip_module_prefix(s, g->name, &gname, &glen);
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "unsynchronized access to mutable global '%.*s' from a spawned thread; protect with 'sync.Locked<T>' or 'sync.Mutex', use 'core/sync/atomic', or mark 'thread_local'",
                 (int)(glen > 64 ? 64 : glen), gname);
        DynSpan sp = e->span.end_byte > e->span.start_byte ? e->span : fallback_span;
        DynSpan rep = sp.end_byte > sp.start_byte ? sp : g->name;
        if (errors && !dyn_source_span_is_raw(s, rep.start_byte, rep.end_byte))
          sema_error_span(rep, s, errors, msg);
        else
          sema_vet_note(s, rep, false, msg);
      }
    }
    return;
  }
  if (e->kind == DYN_EXPR_CALL && (vet_mutex_call_kind(a, s, id) != 0 || vet_call_is_sync_or_atomic(a, s, id)))
    return;
  if (dyn_expr_has_block(e)) {
    vet_check_thread_globals_expr(a, s, e->left, fallback_span, lock_held, unsafe_global, warned, warned_count, errors, depth + 1);
    vet_check_thread_globals_block(a, s, e->item_start, e->item_count, lock_held, unsafe_global, warned, warned_count, errors, depth + 1);
    return;
  }
  vet_check_thread_globals_expr(a, s, e->left, fallback_span, lock_held, unsafe_global, warned, warned_count, errors, depth + 1);
  vet_check_thread_globals_expr(a, s, e->right, fallback_span, lock_held, unsafe_global, warned, warned_count, errors, depth + 1);
  for (uint32_t i = 0; i < e->item_count; ++i)
    vet_check_thread_globals_expr(a, s, a->items[e->item_start + i].expression, fallback_span, lock_held, unsafe_global, warned, warned_count, errors, depth + 1);
}
static void vet_check_safe_mt_globals_expr(DynAstProgram *a, const DynSource *s, DynExprId id,
                                           DynSpan fallback_span, const uint8_t *unsafe_global,
                                           uint32_t *warned, size_t *warned_count,
                                           unsigned *errors, unsigned depth);
static void vet_check_safe_mt_globals_block(DynAstProgram *a, const DynSource *s, uint32_t start,
                                            uint32_t count, const uint8_t *unsafe_global,
                                            uint32_t *warned, size_t *warned_count,
                                            unsigned *errors, unsigned depth) {
  if (depth > 96) return;
  for (uint32_t i = 0; i < count; ++i) {
    const DynAstStmt *st = &a->statements[a->children[start + i]];
    if (st->kind == DYN_STMT_DEFER || st->kind == DYN_STMT_ERRDEFER) {
      vet_check_safe_mt_globals_block(a, s, st->body_start, st->body_count, unsafe_global, warned, warned_count, errors, depth + 1);
      continue;
    }
    vet_check_safe_mt_globals_expr(a, s, st->target, st->span, unsafe_global, warned, warned_count, errors, depth + 1);
    vet_check_safe_mt_globals_expr(a, s, st->expression, st->span, unsafe_global, warned, warned_count, errors, depth + 1);
    if (st->body_count)
      vet_check_safe_mt_globals_block(a, s, st->body_start, st->body_count, unsafe_global, warned, warned_count, errors, depth + 1);
    if (st->else_count)
      vet_check_safe_mt_globals_block(a, s, st->else_start, st->else_count, unsafe_global, warned, warned_count, errors, depth + 1);
    if (st->kind == DYN_STMT_CASE) {
      for (uint32_t j = 0; j < st->case_arm_count; ++j)
        vet_check_safe_mt_globals_block(a, s, a->case_arms[st->case_arm_start + j].body_start,
                                        a->case_arms[st->case_arm_start + j].body_count,
                                        unsafe_global, warned, warned_count, errors, depth + 1);
    }
  }
}
static void vet_check_safe_mt_globals_expr(DynAstProgram *a, const DynSource *s, DynExprId id,
                                           DynSpan fallback_span, const uint8_t *unsafe_global,
                                           uint32_t *warned, size_t *warned_count,
                                           unsigned *errors, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 64) return;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_GLOBAL && e->integer < a->global_count) {
    uint32_t gid = (uint32_t)e->integer;
    if (unsafe_global && unsafe_global[gid]) {
      const DynAstGlobal *g = &a->globals[gid];
      bool seen = false;
      for (size_t w = 0; w < *warned_count; ++w)
        if (warned[w] == gid) { seen = true; break; }
      if (!seen) {
        if (*warned_count < 16) warned[(*warned_count)++] = gid;
        const char *gname = NULL; size_t glen = 0;
        vet_strip_module_prefix(s, g->name, &gname, &glen);
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "unsynchronized access to mutable global '%.*s' in a multi-threaded program; wrap in 'sync.Locked<T>', use 'core/sync/atomic', mark 'thread_local', or opt into '#raw'",
                 (int)(glen > 64 ? 64 : glen), gname);
        DynSpan sp = e->span.end_byte > e->span.start_byte ? e->span : fallback_span;
        DynSpan rep = sp.end_byte > sp.start_byte ? sp : g->name;
        if (errors && !dyn_source_span_is_raw(s, rep.start_byte, rep.end_byte))
          sema_error_span(rep, s, errors, msg);
      }
    }
    return;
  }
  if (dyn_expr_has_block(e)) {
    vet_check_safe_mt_globals_expr(a, s, e->left, fallback_span, unsafe_global, warned, warned_count, errors, depth + 1);
    vet_check_safe_mt_globals_block(a, s, e->item_start, e->item_count, unsafe_global, warned, warned_count, errors, depth + 1);
    return;
  }
  vet_check_safe_mt_globals_expr(a, s, e->left, fallback_span, unsafe_global, warned, warned_count, errors, depth + 1);
  vet_check_safe_mt_globals_expr(a, s, e->right, fallback_span, unsafe_global, warned, warned_count, errors, depth + 1);
  for (uint32_t i = 0; i < e->item_count; ++i)
    vet_check_safe_mt_globals_expr(a, s, a->items[e->item_start + i].expression, fallback_span, unsafe_global, warned, warned_count, errors, depth + 1);
}
void sema_vet_concurrency(DynAstProgram *a, const DynSource *s, unsigned *errors) {
  uint32_t fn_count = (uint32_t)a->function_count;
  if (fn_count == 0) return;
  uint8_t *can_spawn = calloc(fn_count, sizeof(*can_spawn));
  uint32_t *entry_arg = malloc(fn_count * sizeof(*entry_arg));
  if (!can_spawn || !entry_arg) { free(can_spawn); free(entry_arg); ++*errors; return; }
  bool any_seed = false;
  for (uint32_t f = 0; f < fn_count; ++f) {
    entry_arg[f] = UINT32_MAX;
    const DynAstFn *fn = &a->functions[f];
    uint32_t arg = UINT32_MAX;
    if (vet_fn_is_os_thread_creator(s, fn)) {
      can_spawn[f] = 1;
      any_seed = true;
      if (sema_span_is(fn->link_name, s, "pthread_create") && fn->param_count >= 3) entry_arg[f] = 2;
      else if (sema_span_is(fn->link_name, s, "thrd_create") && fn->param_count >= 2) entry_arg[f] = 1;
    } else if (vet_fn_is_send_sync_spawner(a, fn, &arg)) {
      can_spawn[f] = 1;
      any_seed = true;
      entry_arg[f] = arg;
    }
  }
  if (!any_seed) { free(can_spawn); free(entry_arg); return; }
  uint8_t *unsafe_global = a->global_count ? calloc(a->global_count, 1) : NULL;
  bool any_unsafe_global = false;
  if (a->global_count && !unsafe_global) { free(can_spawn); free(entry_arg); ++*errors; return; }
  for (uint32_t g = 0; g < a->global_count; ++g) {
    const DynAstGlobal *gl = &a->globals[g];
    if (!gl->is_const && !gl->is_thread_local && !gl->foreign &&
        !vet_type_is_sync_primitive(a, s, gl->type) &&
        !dyn_reflection_prelude_span(gl->name, s)) {
      unsafe_global[g] = 1;
      any_unsafe_global = true;
    }
  }
  uint8_t *reach = calloc(fn_count, sizeof(*reach));
  uint8_t *fn_has_unsafe = any_unsafe_global ? calloc(fn_count, 1) : NULL;
  if (!reach || (any_unsafe_global && !fn_has_unsafe)) {
    free(fn_has_unsafe); free(reach); free(unsafe_global); free(can_spawn); free(entry_arg);
    ++*errors;
    return;
  }
  /* Single-pass scan over all function bodies to collect direct call edges and unsafe global usage. */
  VetEdgeBuf edges = {0};
#ifndef _WIN32
  unsigned vet_workers = (!s || !s->context.work) && fn_count >= 128 ? dyn_pool_online() : 1;
  if (vet_workers > 16) vet_workers = 16;
  if (vet_workers > 1) {
    VetScanWave wave = {
        .a = a, .can_spawn = can_spawn,
        .unsafe_global = any_unsafe_global ? unsafe_global : NULL,
        .fn_has_unsafe = fn_has_unsafe, .fn_count = fn_count,
    };
    atomic_init(&wave.next, 0);
    dyn_pool_run(vet_scan_worker, &wave, vet_workers);
    uint32_t total_edges = 0;
    for (unsigned wi = 0; wi < vet_workers; ++wi) {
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
        for (unsigned wi = 0; wi < vet_workers; ++wi) {
          uint32_t cnt = wave.worker_edges[wi].count;
          if (!cnt) continue;
          memcpy(edges.callee + off, wave.worker_edges[wi].callee, cnt * sizeof(*edges.callee));
          memcpy(edges.caller + off, wave.worker_edges[wi].caller, cnt * sizeof(*edges.caller));
          off += cnt;
        }
        edges.count = edges.cap = total_edges;
      }
    }
    for (unsigned wi = 0; wi < vet_workers; ++wi) {
      free(wave.worker_edges[wi].callee);
      free(wave.worker_edges[wi].caller);
    }
  } else
#endif
  {
    for (uint32_t f = 0; f < fn_count && !edges.oom; ++f) {
      const DynAstFn *fn = &a->functions[f];
      if (fn->foreign || fn->interface_only || fn->is_generic || fn->body_count == 0) continue;
      VetEdgeBuf *cur_eb = can_spawn[f] ? NULL : &edges;
      uint8_t *hu = (any_unsafe_global && !fn->is_instance) ? &fn_has_unsafe[f] : NULL;
      if (!cur_eb && !hu) continue;
      vet_scan_fn_block(a, fn->body_start, fn->body_count, f, cur_eb,
                        any_unsafe_global ? unsafe_global : NULL, hu, 0);
    }
  }
  /* Propagate can_spawn via BFS on the reverse call graph (callee -> callers). */
  if (!edges.oom && edges.count) {
    uint32_t *rev_off = calloc((size_t)fn_count + 1, sizeof(*rev_off));
    uint32_t *rev_callers = malloc(edges.count * sizeof(*rev_callers));
    uint32_t *queue = malloc(fn_count * sizeof(*queue));
    if (!rev_off || !rev_callers || !queue) {
      edges.oom = true;
    } else {
      for (uint32_t i = 0; i < edges.count; ++i) ++rev_off[edges.callee[i] + 1];
      for (uint32_t f = 0; f < fn_count; ++f) rev_off[f + 1] += rev_off[f];
      for (uint32_t i = 0; i < edges.count; ++i)
        rev_callers[rev_off[edges.callee[i]]++] = edges.caller[i];
      for (uint32_t f = fn_count; f > 0; --f) rev_off[f] = rev_off[f - 1];
      rev_off[0] = 0;
      uint32_t qh = 0, qt = 0;
      for (uint32_t f = 0; f < fn_count; ++f)
        if (can_spawn[f]) queue[qt++] = f;
      while (qh < qt) {
        uint32_t callee = queue[qh++];
        for (uint32_t ei = rev_off[callee]; ei < rev_off[callee + 1]; ++ei) {
          uint32_t caller = rev_callers[ei];
          if (can_spawn[caller]) continue;
          can_spawn[caller] = 1;
          const DynAstFn *fn = &a->functions[caller];
          if (sema_vet_span_no_race_check(s, fn->name))
            entry_arg[caller] = vet_first_fn_param_index(a, fn);
          queue[qt++] = caller;
        }
      }
    }
    free(queue); free(rev_callers); free(rev_off);
  }
  free(edges.callee); free(edges.caller);
  if (edges.oom) {
    free(fn_has_unsafe); free(reach); free(unsafe_global); free(can_spawn); free(entry_arg);
    ++*errors;
    return;
  }
  bool any_entry = false;
  bool any_spawn = false;
  for (uint32_t i = 0; i < a->expression_count; ++i) {
    const DynAstExpr *e = &a->expressions[i];
    if (e->kind != DYN_EXPR_CALL || e->integer >= fn_count || !can_spawn[e->integer]) continue;
    const char *cpath = NULL, *ctext = NULL; size_t clen = 0, cat = 0;
    dyn_source_position(s, e->span.start_byte, &cpath, &ctext, &clen, &cat);
    if (cpath && !sema_vet_path_skipped(cpath))
      any_spawn = true;
    uint32_t arg_idx = entry_arg[e->integer];
    if (arg_idx < e->item_count) {
      uint32_t target = vet_expr_fn_target(a, a->items[e->item_start + arg_idx].expression, 0);
      if (target != UINT32_MAX && !(reach[target] & 1u)) {
        reach[target] |= 1u;
        any_entry = true;
      }
    }
  }
  if (!any_spawn && !any_entry) {
    free(fn_has_unsafe); free(reach); free(unsafe_global); free(can_spawn); free(entry_arg);
    return;
  }
  if (any_spawn && any_unsafe_global && errors) {
    for (uint32_t f = 0; f < fn_count; ++f) {
      if (!fn_has_unsafe[f]) continue;
      const DynAstFn *fn = &a->functions[f];
      if (fn->foreign || fn->interface_only || fn->is_generic || fn->is_instance || fn->body_count == 0) continue;
      if (sema_vet_span_no_race_check(s, fn->name)) continue;
      if (dyn_source_span_is_raw(s, fn->name.start_byte, fn->name.end_byte)) continue;
      uint32_t warned[16];
      size_t warned_count = 0;
      vet_check_safe_mt_globals_block(a, s, fn->body_start, fn->body_count, unsafe_global, warned, &warned_count, errors, 0);
    }
  }
  if (any_entry && any_unsafe_global) {
    for (unsigned iter = 0; iter < 8; ++iter) {
      bool changed = false;
      for (uint32_t f = 0; f < fn_count; ++f) {
        if (!(reach[f] & 1u)) continue;
        const DynAstFn *fn = &a->functions[f];
        if (fn->foreign || fn->interface_only || fn->is_generic || fn->body_count == 0) continue;
        vet_propagate_thread_calls_block(a, s, fn->body_start, fn->body_count, false, reach, &changed, 0);
      }
      if (!changed) break;
    }
    for (uint32_t f = 0; f < fn_count; ++f) {
      if (!(reach[f] & 1u)) continue;
      const DynAstFn *fn = &a->functions[f];
      if (fn->foreign || fn->interface_only || fn->is_generic || fn->is_instance || fn->body_count == 0) continue;
      if (sema_vet_span_no_race_check(s, fn->name)) continue;
      if (!dyn_source_span_is_raw(s, fn->name.start_byte, fn->name.end_byte)) continue;
      uint32_t warned[16];
      size_t warned_count = 0;
      vet_check_thread_globals_block(a, s, fn->body_start, fn->body_count, false, unsafe_global, warned, &warned_count, errors, 0);
    }
  }
  free(fn_has_unsafe);
  free(unsafe_global);
  free(reach);
  free(can_spawn);
  free(entry_arg);
}

void sema_run_correctness_passes(DynAstProgram *a, const DynSource *s) {
    vet_unreleased_nocopy(a, s);
    vet_use_after_take(a, s);
    vet_format_templates(a, s);
}

void sema_run_vet_passes(Sema *sema, DynAstProgram *a, const DynSource *s) {
    for (size_t i = 0; i < a->statement_count; ++i) {
      const DynAstStmt *st = &a->statements[i];
      if (st->kind == DYN_STMT_LOCAL && st->local_id < a->local_count &&
          !a->locals[st->local_id].used && !sema_discard_name(st->name, s))
        sema_vet_note(s, st->name, false, "local is never used");
    }
    vet_copied_handles(a, s);
    vet_unread_state(a, s);
    vet_regions(sema, a, s);
    {
      bool any_nonconst_typeof = false;
      for (size_t i = 0; i < a->local_count; ++i) {
        if (a->locals[i].from_static_typeof && !a->locals[i].is_const && a->locals[i].used && !a->locals[i].loop_variable) {
          any_nonconst_typeof = true;
          break;
        }
      }
      if (any_nonconst_typeof) {
        uint8_t *mutated = calloc(a->local_count, 1);
        if (mutated) {
          for (size_t i = 0; i < a->statement_count; ++i) {
            const DynAstStmt *st = &a->statements[i];
            if (st->kind != DYN_STMT_ASSIGN) continue;
            if (st->target == DYN_NO_EXPR) {
              if (st->local_id < a->local_count) mutated[st->local_id] = 1;
            } else {
              DynExprId root = st->target;
              while (root != DYN_NO_EXPR && root < a->expression_count &&
                     (a->expressions[root].kind == DYN_EXPR_FIELD ||
                      a->expressions[root].kind == DYN_EXPR_INDEX ||
                      a->expressions[root].kind == DYN_EXPR_SLICE))
                root = a->expressions[root].left;
              if (root != DYN_NO_EXPR && root < a->expression_count &&
                  a->expressions[root].kind == DYN_EXPR_NAME && a->expressions[root].integer < a->local_count)
                mutated[a->expressions[root].integer] = 1;
            }
          }
          for (size_t i = 0; i < a->expression_count; ++i) {
            const DynAstExpr *e = &a->expressions[i];
            if (e->kind != DYN_EXPR_UNARY || e->op != DYN_OP_ADDRESS) continue;
            DynExprId root = e->left;
            while (root != DYN_NO_EXPR && root < a->expression_count &&
                   (a->expressions[root].kind == DYN_EXPR_FIELD ||
                    a->expressions[root].kind == DYN_EXPR_INDEX ||
                    a->expressions[root].kind == DYN_EXPR_SLICE))
              root = a->expressions[root].left;
            if (root != DYN_NO_EXPR && root < a->expression_count &&
                a->expressions[root].kind == DYN_EXPR_NAME && a->expressions[root].integer < a->local_count)
              mutated[a->expressions[root].integer] = 1;
          }
          size_t reported[64];
          size_t reported_count = 0;
          for (size_t i = 0; i < a->statement_count; ++i) {
            const DynAstStmt *st = &a->statements[i];
            if (st->kind != DYN_STMT_LOCAL || st->local_id >= a->local_count) continue;
            const DynAstLocal *loc = &a->locals[st->local_id];
            if (!loc->from_static_typeof || loc->is_const || !loc->used || loc->loop_variable || mutated[st->local_id])
              continue;
            bool dup = false;
            for (size_t r = 0; r < reported_count; ++r)
              if (reported[r] == st->name.start_byte) { dup = true; break; }
            if (dup) continue;
            if (reported_count < 64) reported[reported_count++] = st->name.start_byte;
            if (st->span.start_byte == st->name.start_byte)
              dyn_diagnostic_fix(s, st->name.start_byte, st->name.start_byte, st->name.start_byte, "const ", true);
            sema_vet_note(s, st->name, false,
                          "local initialized from #typeof(...) is never mutated; declare it 'const' to enable compile-time reflection and zero-cost dead-stripping");
          }
          free(mutated);
        }
      }
    }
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
    for (size_t i = 0; i < a->expression_count; ++i) {
      const DynAstExpr *e = &a->expressions[i];
      if (e->kind == DYN_EXPR_BINARY && e->op == DYN_OP_MUL &&
          e->left != DYN_NO_EXPR && e->right != DYN_NO_EXPR) {
        const DynAstExpr *l = &a->expressions[e->left], *r = &a->expressions[e->right];
        bool left_size = (l->span.end_byte - l->span.start_byte > 12 &&
                          !memcmp(s->text + l->span.start_byte, "#typeof(", 8) &&
                          !memcmp(s->text + l->span.end_byte - 5, ".size", 5)) ||
                         (l->span.end_byte - l->span.start_byte == 4 &&
                          !memcmp(s->text + l->span.start_byte, "size", 4) &&
                          l->span.start_byte >= 2 && s->text[l->span.start_byte - 1] == '.' &&
                          s->text[l->span.start_byte - 2] == ')');
        bool right_size = (r->span.end_byte - r->span.start_byte > 12 &&
                           !memcmp(s->text + r->span.start_byte, "#typeof(", 8) &&
                           !memcmp(s->text + r->span.end_byte - 5, ".size", 5)) ||
                          (r->span.end_byte - r->span.start_byte == 4 &&
                           !memcmp(s->text + r->span.start_byte, "size", 4) &&
                           r->span.start_byte >= 2 && s->text[r->span.start_byte - 1] == '.' &&
                           s->text[r->span.start_byte - 2] == ')');
        if ((left_size && r->kind != DYN_EXPR_INT) || (right_size && l->kind != DYN_EXPR_INT))
          sema_vet_note(s, e->span, true, "raw: size multiplication wraps; check the count");
      }
      else if ((e->kind == DYN_EXPR_CAST || e->kind == DYN_EXPR_BITCAST) && e->left != DYN_NO_EXPR) {
        DynType from = a->expressions[e->left].type;
        bool to_pointer = dyn_type_is_pointer(e->type) || e->type == DYN_TYPE_RAWPTR || e->type == DYN_TYPE_CSTR;
        bool from_pointer = dyn_type_is_pointer(from) || from == DYN_TYPE_RAWPTR || from == DYN_TYPE_CSTR;
        if (to_pointer || from_pointer)
          sema_vet_note(s, e->span, true, "raw: pointer cast");
      }
    }
}
