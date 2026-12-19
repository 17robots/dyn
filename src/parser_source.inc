/* Full-source syntax. Included by parser.c; no semantic analysis. */

const char *exp_source_kind(unsigned kind) {
  static const char *const names[] = {
    "source_file", "declaration", "target_directive", "target_condition", "link_directive",
    "use", "import", "variable", "const_variable", "type_alias", "struct",
    "struct_member", "enum", "enum_member", "fn", "extern_fn",
    "extern_variable", "fn_param", "variadic_param", "variadic",
    "block", "return_", "continue_", "break_", "if_", "else_",
    "case_", "case_arm", "case_pattern", "type_pattern", "for_",
    "for_condition", "defer", "assignment", "static_assert", "panic",
    "range", "type_qualifier", "reverse", "ERROR", "fail", "errdefer", "align", "bitwidth",
    "region", "in_", "region_clause"
  };
  return kind >= SRC_FILE && kind - SRC_FILE < sizeof(names) / sizeof(*names)
      ? names[kind - SRC_FILE] : "unknown_source_node";
}
static uint32_t src_node(Parser *p, unsigned kind, uint32_t start,
                         uint32_t end, uint32_t first) {
  return node(p, (ExpKind)kind, start, end, first, (Token){0});
}
static uint32_t src_end(Parser *p, uint32_t id, uint32_t fallback) {
  return id == NONE ? fallback : p->tree->nodes[id].end;
}
static bool src_fatal(Parser *p) {
  return resource_error(p);
}
static bool src_restore(Parser *p, Parser saved, uint32_t count) {
  if (src_fatal(p)) return false;
  *p = saved; p->tree->count = count; p->tree->error = NULL; p->tree->error_kind = EXP_OK;
  p->tree->error_offset = 0; return true;
}
static Token src_peek(Parser *p) {
  if (p->tree->error) return (Token){p->offset, p->offset, END, false};
  Parser probe = *p;
  ExpTree scratch = {0}; probe.tree = &scratch;
  lex(&probe);
  if (scratch.error) propagate_error(p, &scratch);
  return probe.token;
}
static bool src_next_is(Parser *p, const char *word) {
  Token next = src_peek(p);
  return next.end - next.start == strlen(word) && at(p, next.start, word);
}
static bool src_distinct(Parser *p) { return is(p, "distinct"); }
static bool src_packed(Parser *p) {
  return is(p, "packed") || (is(p, "union") && !src_next_is(p, ":") && !src_next_is(p, ":="));
}
static bool src_nocopy(Parser *p) {
  return is(p, "nocopy") && (src_next_is(p, "struct") || src_next_is(p, "union") || src_next_is(p, "packed"));
}
/* nocopy on an enum or a distinct type: `nocopy enum E {}`, `nocopy distinct type Fd = i32`. */
static bool src_nocopy_enum(Parser *p) { return is(p, "nocopy") && src_next_is(p, "enum"); }
static bool src_nocopy_alias(Parser *p) {
  return is(p, "nocopy") && (src_next_is(p, "distinct") || src_next_is(p, "type"));
}
static bool src_align_start(Parser *p) {
  return is(p, "align") && src_next_is(p, "(");
}
static uint32_t src_align(Parser *p) {
  uint32_t start = p->token.start, first = NONE, last = NONE;
  expect(p, "align");
  expect(p, "(");
  ++p->bracket_depth;
  append(p, &first, &last, expression(p, 0));
  --p->bracket_depth;
  uint32_t end = p->token.end;
  expect(p, ")");
  return src_node(p, SRC_ALIGN, start, end, first);
}
/* A pattern that can only be a type: i32, []const u8, *Node, fn(..), $T.
   Named types (Point, geo.Point, Box(i32)) parse as value patterns and the
   AST resolves them, since only names know whether they are types. */
static bool src_type_pattern(Parser *p) {
  return primitive(p) || is(p, "*") || is(p, "[") || fn_type_start(p) || at(p, p->token.start, "$");
}
static uint32_t src_literal(Parser *p, TokenKind token_kind, ExpKind kind) {
  Token token = p->token;
  if (token.kind != token_kind) { fail(p, token.start, "expected literal"); return NONE; }
  lex(p); return node(p, kind, token.start, token.end, NONE, (Token){0});
}
static uint32_t src_qualifier(Parser *p) {
  uint32_t start = p->token.start; expect(p, ":");
  uint32_t child = type(p);
  return src_node(p, SRC_QUALIFIER, start, src_end(p, child, start), child);
}
static bool src_dots(Parser *p) {
  if (take(p, "...")) return true;
  uint32_t start = p->token.start;
  if (!take(p, "..")) return false;
  if (p->token.start != start + 2) fail(p, start, "variadic marker must be contiguous");
  expect(p, "."); return !p->tree->error;
}
static uint32_t src_variadic(Parser *p) {
  uint32_t start = p->token.start;
  if (!src_dots(p)) fail(p, start, "expected variadic marker");
  return src_node(p, SRC_VARIADIC, start, start + 3, NONE);
}
static uint32_t src_variable(Parser *p) {
  uint32_t start = p->token.start, first = NONE, last = NONE;
  append(p, &first, &last, name(p));
  if (take(p, ":=")) append(p, &first, &last, expression(p, 0));
  else {
    uint32_t colon = p->token.start; expect(p, ":");
    uint32_t target = type(p);
    if (take(p, "=")) {
      append(p, &first, &last, target);
      append(p, &first, &last, expression(p, 0));
    } else append(p, &first, &last,
        src_node(p, SRC_QUALIFIER, colon, src_end(p, target, colon), target));
  }
  return src_node(p, SRC_VARIABLE, start, src_end(p, last, start), first);
}
static uint32_t src_const(Parser *p) {
  uint32_t start = p->token.start; expect(p, "const");
  uint32_t child = src_variable(p);
  return mark(p, src_node(p, SRC_CONST, start, src_end(p, child, start), child), EXP_CONST);
}
static uint32_t src_alias(Parser *p) {
  uint32_t start = p->token.start, first = NONE, last = NONE;
  bool nocopy = take(p, "nocopy");
  bool distinct = take(p, "distinct");
  if (nocopy && !distinct) fail(p, start, "nocopy needs a distinct type: write `nocopy distinct type Name = T`");
  expect(p, "type"); append(p, &first, &last, name(p));
  expect(p, "="); append(p, &first, &last, type(p));
  return mark(p, src_node(p, SRC_ALIAS, start, src_end(p, last, start), first),
              (distinct ? EXP_DISTINCT : 0) | (nocopy ? EXP_NOCOPY : 0));
}
static uint32_t src_block(Parser *p);
static uint32_t src_statement(Parser *p);
static uint32_t src_if(Parser *p);
static uint32_t src_for(Parser *p);
static uint32_t src_case(Parser *p);
/* Unparenthesized struct literals are disallowed directly in if/for/case
   headers, so the header's opening '{' is never mistaken for a struct literal. */
static uint32_t src_condition(Parser *p) {
  bool prev = p->no_struct_literal;
  p->no_struct_literal = true;
  uint32_t value = expression(p, 0);
  p->no_struct_literal = prev;
  return value;
}
static uint32_t src_range(Parser *p, bool condition) {
  uint32_t first = condition ? src_condition(p) : expression(p, 0);
  if (first == NONE || (!is(p, "..") && !is(p, "..="))) return first;
  Token operator = p->token; lex(p);
  uint32_t last = condition ? src_condition(p) : expression(p, 0);
  if (last == NONE) return NONE;
  p->tree->nodes[first].next = last;
  return mark(p, node(p, (ExpKind)SRC_RANGE, p->tree->nodes[first].start,
              p->tree->nodes[last].end, first, operator), operator.end - operator.start == 3 ? EXP_INCLUSIVE : 0);
}
static uint32_t src_if(Parser *p) {
  uint32_t start = p->token.start, first = NONE, last = NONE;
  expect(p, "if"); append(p, &first, &last, src_condition(p));
  append(p, &first, &last, src_block(p));
  if (is(p, "else")) {
    uint32_t begin = p->token.start; lex(p);
    uint32_t child = is(p, "if") ? src_statement(p) : src_block(p);
    append(p, &first, &last, src_node(p, SRC_ELSE, begin, src_end(p, child, begin), child));
  }
  return src_node(p, SRC_IF, start, src_end(p, last, start), first);
}
static bool src_expression_start(Parser *p);
/* An expression `if`/`case` branch in braces: either `{ expr }` (wrapped in a
   synthetic `break expr` marked EXP_PRIMARY) or a multi-statement block. */
static uint32_t src_expr_block(Parser *p) {
  uint32_t start = p->token.start;
  uint32_t prev_bd = p->bracket_depth; p->bracket_depth = 0;
  bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
  Parser saved = *p;
  uint32_t count = p->tree->count, saved_errs = p->tree->error_count;
  expect(p, "{");
  if (!p->tree->error && !is(p, "}") && src_expression_start(p)) {
    bool is_decl = p->token.kind == NAME &&
        (src_next_is(p, ":=") || src_next_is(p, ":"));
    if (!is_decl) {
      uint32_t expr = expression(p, 0);
      if (!p->tree->error && expr != NONE && is(p, "}")) {
        uint32_t end = p->token.end; lex(p);
        p->bracket_depth = prev_bd; p->no_struct_literal = prev_no_struct;
        uint32_t brk = mark(p, src_node(p, SRC_BREAK, p->tree->nodes[expr].start,
                                        p->tree->nodes[expr].end, expr), EXP_PRIMARY);
        return src_node(p, SRC_BLOCK, start, end, brk);
      }
    }
  }
  if (resource_error(p)) {
    p->bracket_depth = prev_bd; p->no_struct_literal = prev_no_struct;
    return NONE;
  }
  *p = saved;
  p->tree->count = count;
  p->tree->error_count = saved_errs;
  p->tree->error = NULL;
  p->tree->error_kind = EXP_OK;
  uint32_t blk = src_block(p);
  p->bracket_depth = prev_bd; p->no_struct_literal = prev_no_struct;
  return blk;
}
static uint32_t src_if_expr(Parser *p) {
  uint32_t start = p->token.start, first = NONE, last = NONE;
  expect(p, "if"); append(p, &first, &last, src_condition(p));
  append(p, &first, &last, src_expr_block(p));
  if (p->tree->error) return NONE;
  if (!is(p, "else")) {
    fail(p, p->token.start, "if expression requires an 'else' branch");
    return NONE;
  }
  uint32_t begin = p->token.start; lex(p);
  uint32_t child = NONE;
  if (is(p, "if")) {
    if (++p->depth > depth_limit(p)) {
      --p->depth;
      fail(p, p->token.start, "source nesting limit exceeded");
      return NONE;
    }
    child = src_if_expr(p);
    --p->depth;
  } else {
    child = src_expr_block(p);
  }
  append(p, &first, &last, src_node(p, SRC_ELSE, begin, src_end(p, child, begin), child));
  return node(p, EXP_IF, start, src_end(p, last, start), first, (Token){0});
}
/* #step was removed: a condition loop says the same. */
static uint32_t src_step_removed(Parser *p) {
  fail(p, p->token.start, "#step was removed: write a condition loop, `i := first` then `for i < last { ...; i += step }`");
  return NONE;
}
static uint32_t src_for(Parser *p) {
  uint32_t start = p->token.start, first = NONE, last = NONE;
  if (p->token.kind == NAME && !is(p, "for")) {
    append(p, &first, &last, name(p));
    expect(p, ":");
  }
  expect(p, "for");
  if (!is(p, "{")) {
    uint32_t begin = p->token.start, cf = NONE, cl = NONE;
    Parser saved = *p; uint32_t count = p->tree->count;
    bool pointer = take(p, "*");
    if (pointer && is(p, "const")) {
      fail(p, p->token.start, "write `for *value in`: the pointer is const when the collection is");
      return NONE;
    }
    unsigned flags = 0;
    uint32_t binding = p->token.kind == NAME ? name(p) : NONE;
    uint32_t bound_type = NONE, index = NONE;
    if (binding != NONE && take(p, ",")) {
      if (!pointer && take(p, "*")) {
        if (is(p, "const")) {
          fail(p, p->token.start, "write `for k, *v in`: the pointer is const when the map is");
          return NONE;
        }
        pointer = true;
      }
      if (p->token.kind != NAME) { fail(p, p->token.start, "expected the index name after ','"); return NONE; }
      index = name(p);
      if (!is(p, "in")) { fail(p, p->token.start, "expected 'in' after the index name"); return NONE; }
    }
    if (binding != NONE && index == NONE && !pointer && take(p, ":")) bound_type = type(p);
    if (binding != NONE && take(p, "in")) {
      flags = EXP_ITERATION | (pointer ? EXP_POINTER_BINDING : 0) |
              (index != NONE ? EXP_INDEXED : 0);
      append(p, &cf, &cl, binding);
      if (index != NONE) append(p, &cf, &cl, index);
      if (bound_type != NONE) append(p, &cf, &cl, bound_type);
      if (is(p, "#reverse")) {
        uint32_t reverse_start = p->token.start; lex(p); expect(p, "(");
        bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
        ++p->bracket_depth;
        if (is(p, "#step")) return src_step_removed(p);
        uint32_t value = src_range(p, false);
        --p->bracket_depth;
        p->no_struct_literal = prev_no_struct;
        uint32_t end = p->token.end; expect(p, ")");
        append(p, &cf, &cl, src_node(p, SRC_REVERSE, reverse_start, end, value));
      } else if (is(p, "#step")) return src_step_removed(p);
      else append(p, &cf, &cl, src_range(p, true));
    } else {
      if (!src_restore(p, saved, count)) return NONE;
      append(p, &cf, &cl, src_condition(p));
    }
    append(p, &first, &last, mark(p, src_node(p, SRC_FOR_CONDITION, begin, src_end(p, cl, begin), cf), flags));
  }
  append(p, &first, &last, src_block(p));
  return src_node(p, SRC_FOR, start, src_end(p, last, start), first);
}
static bool src_extract_case_binding(Parser *p, uint32_t *pattern, uint32_t *binding, bool *pointer) {
  ExpNode *nodes = p->tree->nodes;
  uint32_t id = *pattern;
  if (id == NONE || nodes[id].kind != EXP_CALL) return false;
  uint32_t callee = nodes[id].first;
  if (callee == NONE) return false;
  uint32_t arg = nodes[callee].next;
  if (arg == NONE || nodes[arg].next != NONE) return false;
  unsigned ck = nodes[callee].kind;
  if (ck != EXP_FIELD && ck != EXP_DOT_NAME && ck != EXP_NAME && ck != EXP_GENERIC_TYPE) return false;
  if (nodes[arg].kind == EXP_NAME) {
    bool ignored = nodes[arg].end - nodes[arg].start == 1 && p->text[nodes[arg].start] == '_';
    if (!ignored) {
      if (*binding != NONE) {
        fail(p, nodes[arg].start, "a case arm can bind at most one payload");
        return false;
      }
      nodes[arg].flags &= ~EXP_PRIMARY;
      *binding = arg;
    }
    nodes[callee].next = NONE;
    *pattern = callee;
    return true;
  }
  if (nodes[arg].kind == EXP_PREFIX && nodes[arg].operator_length == 1 &&
      p->text[nodes[arg].operator_start] == '*') {
    uint32_t bound = nodes[arg].first;
    if (bound != NONE && nodes[bound].kind == EXP_NAME && nodes[bound].next == NONE) {
      if (*binding != NONE) {
        fail(p, nodes[bound].start, "a case arm can bind at most one payload");
        return false;
      }
      nodes[bound].flags &= ~EXP_PRIMARY;
      *binding = bound;
      *pointer = true;
      nodes[callee].next = NONE;
      *pattern = callee;
      return true;
    }
  }
  return false;
}
static uint32_t src_case_body(Parser *p, bool is_expr) {
  uint32_t start = p->token.start, first = NONE, last = NONE;
  expect(p, "case"); append(p, &first, &last, src_condition(p)); expect(p, "{");
  uint32_t prev_bd = p->bracket_depth;
  if (is_expr) p->bracket_depth = 0;
  while (!is(p, "}") && !p->tree->error) {
    uint32_t begin = p->token.start, af = NONE, al = NONE;
    bool wildcard = false, pointer = false;
    if (is(p, "is")) { fail(p, p->token.start, "type patterns do not use `is`: write `i64(n) =>`"); break; }
    if (src_type_pattern(p)) {
      uint32_t pf = NONE, pl = NONE;
      append(p, &pf, &pl, type(p));
      if (take(p, "(")) {
        if (take(p, "*")) {
          fail(p, p->token.start, "type case binding cannot use '*': write `Type(name) =>`");
          break;
        }
        if (!take(p, "_")) append(p, &pf, &pl, name(p));
        expect(p, ")");
        append(p, &af, &al, src_node(p, SRC_TYPE_PATTERN, begin, src_end(p, pl, begin), pf));
      } else if (p->token.kind == NAME) {
        fail(p, p->token.start, "case bindings use parentheses: write `Type(name) =>`, not `Type name =>`");
        break;
      } else {
        append(p, &af, &al, src_node(p, SRC_TYPE_PATTERN, begin, src_end(p, pl, begin), pf));
        while (take(p, ",") && !p->tree->error) {
          uint32_t tbegin = p->token.start;
          uint32_t extra = type(p);
          append(p, &af, &al, src_node(p, SRC_TYPE_PATTERN, tbegin, src_end(p, extra, tbegin), extra));
        }
      }
    } else {
      wildcard = take(p, "_");
      if (!wildcard) {
        uint32_t binding = NONE;
        bool prev_cp = p->in_case_pattern;
        p->in_case_pattern = true;
        do {
          if (src_type_pattern(p)) {
            uint32_t tbegin = p->token.start;
            uint32_t extra = type(p);
            append(p, &af, &al, src_node(p, SRC_TYPE_PATTERN, tbegin, src_end(p, extra, tbegin), extra));
            continue;
          }
          uint32_t pattern = src_range(p, false);
          if (pattern == NONE) break;
          src_extract_case_binding(p, &pattern, &binding, &pointer);
          if (p->tree->error) break;
          append(p, &af, &al, src_node(p, SRC_CASE_PATTERN, p->tree->nodes[pattern].start,
                  p->tree->nodes[pattern].end, pattern));
        } while (take(p, ",") && !p->tree->error);
        p->in_case_pattern = prev_cp;
        if (binding != NONE) append(p, &af, &al, binding);
      }
      if (p->token.kind == NAME) {
        fail(p, p->token.start, "case bindings use parentheses: write `Variant(name) =>`, not `Variant name =>`");
        break;
      }
    }
    expect(p, "=>");
    if (is(p, "{")) {
      append(p, &af, &al, is_expr ? src_expr_block(p) : src_block(p));
    } else if (is_expr) {
      bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
      uint32_t expr = expression(p, 0);
      p->no_struct_literal = prev_no_struct;
      if (expr != NONE) {
        uint32_t brk = mark(p, src_node(p, SRC_BREAK, p->tree->nodes[expr].start,
                                        p->tree->nodes[expr].end, expr), EXP_PRIMARY);
        append(p, &af, &al, src_node(p, SRC_BLOCK, p->tree->nodes[expr].start,
                                     p->tree->nodes[expr].end, brk));
      }
    } else {
      uint32_t sbegin = p->token.start;
      uint32_t single = src_statement(p);
      append(p, &af, &al, src_node(p, SRC_BLOCK, sbegin, src_end(p, single, sbegin), single));
    }
    append(p, &first, &last, mark(p, src_node(p, SRC_CASE_ARM, begin, src_end(p, al, begin), af),
        (wildcard ? EXP_WILDCARD : 0) | (pointer ? EXP_POINTER_BINDING : 0)));
    if (is(p, ",")) fail(p, p->token.start, "case arms are not separated by commas");
  }
  uint32_t end = p->token.end; expect(p, "}");
  if (is_expr) p->bracket_depth = prev_bd;
  return is_expr ? node(p, EXP_CASE, start, end, first, (Token){0})
                 : src_node(p, SRC_CASE, start, end, first);
}
static uint32_t src_case(Parser *p) { return src_case_body(p, false); }
static uint32_t src_case_expr(Parser *p) { return src_case_body(p, true); }
static bool src_is_fail_stmt(Parser *p) {
  if (!is(p, "fail")) return false;
  if (p->token.end < p->length && (p->text[p->token.end] == '.' || p->text[p->token.end] == '('))
    return false;
  if (src_next_is(p, ":") || src_next_is(p, ":=") || src_next_is(p, "="))
    return false;
  return true;
}
/* An expression builtin from src/builtins.inc. */
static bool src_expression_builtin(Parser *p) {
  if (p->length <= p->token.start || p->text[p->token.start] != '#') return false;
  for (size_t i = 0; i < sizeof(dyn_builtins) / sizeof(*dyn_builtins); ++i)
    if (dyn_builtins[i].kind == DYN_BUILTIN_EXPRESSION && is(p, dyn_builtins[i].name)) return true;
  return false;
}
static bool src_expression_start(Parser *p) {
  if (is(p, "return") || is(p, "break") || is(p, "continue") ||
      is(p, "const") || is(p, "for") ||
      is(p, "defer") || is(p, "errdefer") || is(p, "type") || src_distinct(p) ||
      src_is_fail_stmt(p)) return false;
  return is(p, "if") || is(p, "case") || is(p, "try") || p->token.kind == NAME ||
      p->token.kind == NUMBER || p->token.kind == STRING ||
      p->token.kind == CHARACTER || is(p, "(") || is(p, "[") || is(p, ".") ||
      is(p, "-") || is(p, "&") || is(p, "!") || is(p, "~") || src_expression_builtin(p) ||
      /* Removed builtins still start an expression, so the parser names their replacement. */
      is(p, "#len") || is(p, "#instance") || is(p, "#offset") || is(p, "#syscall");
}
static uint32_t src_assert(Parser *p);
static uint32_t src_panic(Parser *p) {
  uint32_t start = p->token.start; expect(p, "#panic"); expect(p, "(");
  uint32_t child = expression(p, 0), end = p->token.end; expect(p, ")");
  return src_node(p, SRC_PANIC, start, end, child);
}
static bool src_assignment_operator(Parser *p) {
  return is(p, "=") || is(p, "+=") || is(p, "-=") || is(p, "*=") ||
      is(p, "/=") || is(p, "%=") || is(p, "&=") || is(p, "|=") ||
      is(p, "^=") || is(p, "<<=") || is(p, ">>=");
}
static bool src_primary_kind(unsigned kind) {
  return kind == EXP_NAME || kind == EXP_GROUP || kind == EXP_DEREF ||
      kind == EXP_CALL || kind == EXP_FIELD || kind == EXP_INDEX || kind == EXP_SLICE;
}
static bool src_is_region_stmt(Parser *p) {
  if (!is(p, "region")) return false;
  Parser probe = *p;
  ExpTree scratch = {0};
  probe.tree = &scratch;
  lex(&probe);
  bool ok = false;
  if (is(&probe, "{")) {
    ok = true;
  } else if (is(&probe, "(")) {
    int depth = 1;
    lex(&probe);
    while (probe.token.kind != END && depth > 0 && !scratch.error) {
      if (is(&probe, "(")) ++depth;
      else if (is(&probe, ")")) --depth;
      lex(&probe);
    }
    ok = !scratch.error && depth == 0 && is(&probe, "{");
  } else if (probe.token.kind == NAME && !probe.token.newline) {
    lex(&probe);
    if (is(&probe, "{")) {
      ok = true;
    } else if (is(&probe, "(")) {
      int depth = 1;
      lex(&probe);
      while (probe.token.kind != END && depth > 0 && !scratch.error) {
        if (is(&probe, "(")) ++depth;
        else if (is(&probe, ")")) --depth;
        lex(&probe);
      }
      ok = !scratch.error && depth == 0 && is(&probe, "{");
    } else if (is(&probe, "[")) {
      /* `region buf[..] { ... }` shorthand */
      int depth = 1;
      lex(&probe);
      while (probe.token.kind != END && depth > 0 && !scratch.error) {
        if (is(&probe, "[")) ++depth;
        else if (is(&probe, "]")) --depth;
        lex(&probe);
      }
      ok = !scratch.error && depth == 0 && is(&probe, "{");
    }
  }
  free(scratch.nodes);
  free(scratch.errors);
  return ok;
}
static uint32_t src_region(Parser *p) {
  uint32_t start = p->token.start, first = NONE, last = NONE;
  expect(p, "region");
  if (!is(p, "{") && !is(p, "(")) {
    /* Either `region buf[..] { ... }` (buffer shorthand) or `region name[(opts)] { ... }`. */
    if (p->token.kind == NAME && src_next_is(p, "[")) {
      bool prev_no_struct = p->no_struct_literal;
      p->no_struct_literal = true;
      append(p, &first, &last, expression(p, 0));
      p->no_struct_literal = prev_no_struct;
    } else {
      uint32_t rname = name(p);
      if (rname != NONE) p->tree->nodes[rname].field = EXP_ROLE_NAME;
      append(p, &first, &last, rname);
    }
  }
  if (take(p, "(")) {
    uint32_t opt_first = NONE, opt_last = NONE;
    region_parse_options(p, &opt_first, &opt_last, true);
    expect(p, ")");
    if (opt_first != NONE) {
      if (first == NONE) { first = opt_first; last = opt_last; }
      else { p->tree->nodes[last].next = opt_first; last = opt_last; }
    }
  }
  append(p, &first, &last, src_block(p));
  return src_node(p, SRC_REGION, start, src_end(p, last, start), first);
}
static uint32_t src_in(Parser *p) {
  uint32_t start = p->token.start, first = NONE, last = NONE;
  expect(p, "in");
  bool prev_no_struct = p->no_struct_literal;
  p->no_struct_literal = true;
  append(p, &first, &last, expression(p, 0));
  p->no_struct_literal = prev_no_struct;
  append(p, &first, &last, src_block(p));
  return src_node(p, SRC_IN, start, src_end(p, last, start), first);
}
static uint32_t src_statement_body(Parser *p) {
  if (p->tree->error) return NONE;
  uint32_t start = p->token.start;
  if (is(p, "{")) return src_block(p);
  if (is(p, "if")) return src_if(p);
  if (is(p, "case")) return src_case(p);
  if (is(p, "for")) return src_for(p);
  if (src_is_region_stmt(p)) return src_region(p);
  if (is(p, "in")) return src_in(p);
  if (is(p, "const")) return src_const(p);
  if (is(p, "type") || src_distinct(p)) return src_alias(p);
  if (is(p, "#panic")) return src_panic(p);
  if (is(p, "#assert")) return src_assert(p);
  if (is(p, "defer") || is(p, "errdefer")) {
    bool is_errdefer = is(p, "errdefer");
    lex(p); uint32_t child = is(p, "{") ? src_block(p) : src_statement(p);
    if (child != NONE) {
      unsigned kind = p->tree->nodes[child].kind;
      if (kind != SRC_BLOCK && kind != EXP_CALL && kind != EXP_CATCH && kind != SRC_ASSIGNMENT &&
          kind != SRC_IF && kind != SRC_CASE && kind != SRC_FOR &&
          kind != SRC_PANIC && kind != EXP_ASM && kind != EXP_CLEAR && kind != EXP_ADOPT &&
          kind != EXP_PUSH && kind != EXP_DELETE && kind != EXP_RESERVE && kind != EXP_UPSERT &&
          kind != EXP_TIE && kind != EXP_RACE_SYNC)
        fail(p, start, "invalid deferred statement");
    }
    return src_node(p, is_errdefer ? SRC_ERRDEFER : SRC_DEFER, start, src_end(p, child, start), child);
  }
  if (src_is_fail_stmt(p)) {
    uint32_t end = p->token.end; lex(p);
    uint32_t child = NONE;
    if (!p->token.newline && !is(p, "}") && p->token.kind != END && src_expression_start(p)) {
      child = expression(p, 0);
    }
    return src_node(p, SRC_FAIL, start, src_end(p, child, end), child);
  }
  if (is(p, "break") || is(p, "continue")) {
    unsigned kind = is(p, "break") ? SRC_BREAK : SRC_CONTINUE;
    uint32_t end = p->token.end; lex(p);
    uint32_t child = NONE;
    if (!p->token.newline) {
      if (is(p, ":")) {
        fail(p, p->token.start, "loop labels do not use a colon: write `break label` or `continue label`");
        return NONE;
      }
      /* `break name` names a loop label or, in a catch block, a value;
         sema decides. Anything longer is `break value`. */
      bool alone = false;
      if (p->token.kind == NAME && !is(p, "true") && !is(p, "false") && !is(p, "nil")) {
        Token next = src_peek(p);
        alone = next.newline || next.kind == END ||
                (next.end - next.start == 1 && p->text[next.start] == '}');
      }
      if (alone || kind == SRC_CONTINUE) {
        if (p->token.kind == NAME && !is(p, "true") && !is(p, "false") && !is(p, "nil")) {
          child = name(p);
          end = src_end(p, child, end);
        }
      } else if (!is(p, "}") && p->token.kind != END && src_expression_start(p)) {
        child = expression(p, 0);
        end = src_end(p, child, end);
      }
    }
    return src_node(p, kind, start, end, child);
  }
  if (is(p, "return")) {
    uint32_t end = p->token.end; lex(p);
    uint32_t child = NONE;
    if (!p->token.newline && !is(p, "}") && p->token.kind != END && src_expression_start(p)) {
      child = expression(p, 0);
    }
    return src_node(p, SRC_RETURN, start, src_end(p, child, end), child);
  }
  if (p->token.kind == NAME && !is(p, "true") && !is(p, "false") && !is(p, "nil") &&
      (src_next_is(p, ":") || src_next_is(p, ":="))) {
    Parser probe = *p; ExpTree scratch = {0}; probe.tree = &scratch;
    lex(&probe); bool colon = take(&probe, ":");
    if (scratch.error) { propagate_error(p, &scratch); return NONE; }
    if (colon && is(&probe, "for")) return src_for(p);
    return src_variable(p);
  }
  uint32_t value = expression(p, 0);
  if (value == NONE) return NONE;
  if (src_assignment_operator(p)) {
    if (!src_primary_kind(p->tree->nodes[value].kind)) {
      fail(p, start, "assignment target must be primary"); return NONE;
    }
    Token operator = p->token; lex(p); uint32_t right = expression(p, 0);
    if (right == NONE) return NONE;
    p->tree->nodes[value].next = right;
    return node(p, (ExpKind)SRC_ASSIGNMENT, start, p->tree->nodes[right].end, value, operator);
  }
  if (p->tree->nodes[value].kind != EXP_CALL && p->tree->nodes[value].kind != EXP_ASM &&
      p->tree->nodes[value].kind != EXP_TRY && p->tree->nodes[value].kind != EXP_CATCH &&
      p->tree->nodes[value].kind != EXP_CLEAR && p->tree->nodes[value].kind != EXP_ADOPT &&
      p->tree->nodes[value].kind != EXP_PUSH && p->tree->nodes[value].kind != EXP_DELETE &&
      p->tree->nodes[value].kind != EXP_RESERVE &&
      p->tree->nodes[value].kind != EXP_UPSERT &&
      p->tree->nodes[value].kind != EXP_TIE &&
      p->tree->nodes[value].kind != EXP_RACE_SYNC &&
      !(p->tree->nodes[value].kind == EXP_LEN && at(p, start, "#init"))) {
    fail(p, start, "expression is not a statement"); return NONE;
  }
  p->tree->nodes[value].flags &= ~EXP_PRIMARY;
  return value;
}
static uint32_t src_statement(Parser *p) {
  if (p->tree->error) return NONE;
  if (++p->depth > depth_limit(p)) { --p->depth; fail(p, p->token.start, "source nesting limit exceeded"); return NONE; }
  uint32_t value = src_statement_body(p); --p->depth; return value;
}
/* Recovery records the pending syntax error, rewinds to the failed item and
   skips to a synchronization token: one at the start of a line, at or after the
   error, and either outside every bracket opened by the item or indented no
   deeper than the item. Blocks also stop before their closing brace; the top
   level stops only at column zero. At least one token is always skipped. */
static bool src_line_start(Parser *p, uint32_t offset) {
  while (offset && (p->text[offset - 1] == ' ' || p->text[offset - 1] == '\t')) --offset;
  return !offset || p->text[offset - 1] == '\n';
}
static uint32_t src_column(Parser *p, uint32_t offset) {
  uint32_t line = offset;
  while (line && p->text[line - 1] != '\n') --line;
  return offset - line;
}
static bool src_record(Parser *p) {
  ExpTree *t = p->tree;
  if (!p->options || !p->options->recover || t->error_kind != EXP_SYNTAX_ERROR) return false;
  if (t->error_count == t->error_capacity) {
    uint32_t capacity = t->error_capacity ? t->error_capacity * 2 : 8;
    ExpSyntaxError *errors = capacity > t->error_capacity ? realloc(t->errors, capacity * sizeof(*errors)) : NULL;
    if (!errors) { t->error = "out of memory"; t->error_kind = EXP_ALLOCATION_ERROR; return false; }
    t->errors = errors; t->error_capacity = capacity;
  }
  t->errors[t->error_count++] = (ExpSyntaxError){t->error_offset, t->error, t->error_expected};
  return true;
}
/* An invalid token: resume lexing at the end of its line. Braces skipped on
   the way still count toward braces, when given: `for i := 0; i < n; i++ {`
   opens a block after its invalid ';'. */
static void src_resume(Parser *p, uint32_t *end, uint32_t *braces) {
  ExpTree *t = p->tree;
  while (t->error_kind == EXP_SYNTAX_ERROR) {
    uint32_t resume = t->error_offset > *end ? t->error_offset : *end;
    while (resume < p->length && p->text[resume] != '\n') {
      if (braces && p->text[resume] == '{') ++*braces;
      else if (braces && p->text[resume] == '}' && *braces) --*braces;
      ++resume;
    }
    t->error = NULL; t->error_expected = NULL; t->error_kind = EXP_OK;
    *end = resume; p->offset = resume; lex(p);
  }
}
static uint32_t src_recover(Parser *p, Parser saved, uint32_t count, bool top) {
  ExpTree *t = p->tree;
  uint32_t offset = t->error_offset;
  if (!src_record(p)) return NONE;
  uint32_t start = saved.token.start, column = src_column(p, start), end = saved.token.end;
  if (!src_restore(p, saved, count)) return NONE;
  t->error_expected = NULL;
  /* Braces are counted apart from parentheses and brackets: an unmatched
     brace always belongs to an enclosing block. */
  uint32_t braces = 0, parens = 0;
  while (p->token.kind != END && !t->error) {
    uint32_t at = p->token.start;
    bool brace = is(p, "}"), closer = brace || is(p, ")") || is(p, "]");
    if (!top && brace && !braces && at > start) break;
    if (at > start && at >= offset && src_line_start(p, at)) {
      uint32_t indent = src_column(p, at);
      /* A closer aligned with the item ends the item's own bracket. */
      bool own = closer && indent == column && (brace ? braces : parens) > 0;
      if (!own && (top ? !indent : (!braces && !parens) || indent <= column)) break;
    }
    if (is(p, "{")) ++braces;
    else if (is(p, "(") || is(p, "[")) ++parens;
    else if (brace) { if (braces) --braces; }
    else if (closer && parens) --parens;
    end = p->token.end; lex(p);
    src_resume(p, &end, &braces);
  }
  if (t->error) return NONE;
  return src_node(p, SRC_ERROR, start, end, NONE);
}
/* `[3]i32{1, 2, 3}` written as in other languages: an element type name
   right after `]`, then `{`. */
static bool src_typed_array_literal(Parser *p) {
  uint32_t at = p->token.start;
  while (at > 0 && (p->text[at - 1] == ' ' || p->text[at - 1] == '\t')) --at;
  if (at == 0 || p->text[at - 1] != ']' || p->token.kind != NAME) return false;
  Token next = src_peek(p);
  return next.kind != END && next.start < p->length && p->text[next.start] == '{';
}
static uint32_t src_block(Parser *p) {
  uint32_t start = p->token.start, first = NONE, last = NONE;
  expect(p, "{");
  while (!is(p, "}") && !p->tree->error && p->token.kind != END) {
    Parser saved = *p; uint32_t count = p->tree->count;
    uint32_t statement = src_statement(p);
    if (!p->tree->error && !is(p, "}") && p->token.kind != END && !src_line_start(p, p->token.start)) {
      if (src_typed_array_literal(p))
        fail(p, p->token.start, "write an array literal as [a, b, c] and give the type to the name: values: [3]i32 = [1, 2, 3]");
      else
        fail(p, p->token.start, "each statement must start on its own line");
    }
    if (p->tree->error) statement = src_recover(p, saved, count, false);
    append(p, &first, &last, statement);
  }
  uint32_t end = p->token.end; expect(p, "}");
  return src_node(p, SRC_BLOCK, start, end, first);
}
static void src_type_parameters(Parser *p, uint32_t *first, uint32_t *last);
static uint32_t src_param(Parser *p, bool variadic_allowed) {
  uint32_t start = p->token.start, first = NONE, last = NONE;
  if (at(p, start, "$")) {
    fail(p, start, "$T generics were removed: declare type parameters with <T>, as in fn f<T>(x: T)");
    return NONE;
  }
  append(p, &first, &last, name(p));
  while (take(p, ",") && !p->tree->error) append(p, &first, &last, name(p));
  uint32_t colon = p->token.start; expect(p, ":");
  if (variadic_allowed && (is(p, "..") || is(p, "..."))) {
    if (first != last || (first != NONE && p->tree->nodes[first].kind != EXP_NAME))
      fail(p, start, "variadic parameter requires one identifier");
    append(p, &first, &last, src_variadic(p));
    append(p, &first, &last, type(p));
    return src_node(p, SRC_VARIADIC_PARAM, start, src_end(p, last, start), first);
  }
  if (is(p, "type")) {
    fail(p, p->token.start, "`T: type` was removed: declare type parameters with <T>, as in fn f<T>(...)");
    return NONE;
  }
  uint32_t target = type(p);
  append(p, &first, &last, src_node(p, SRC_QUALIFIER, colon, src_end(p, target, colon), target));
  return src_node(p, SRC_FN_PARAM, start, src_end(p, last, start), first);
}
/* `export fn local "symbol"(...)` is an SRC_FN with a link-name string and
   EXP_EXPORT: the mirror of `extern fn`, a body emitted under that symbol. */
static uint32_t src_function(Parser *p, bool external, bool exported) {
  uint32_t start = p->token.start, first = NONE, last = NONE;
  if (external) expect(p, "extern");
  if (exported) {
    expect(p, "export");
    if (!is(p, "fn")) {
      fail(p, p->token.start, "export declares a function, as in export fn handle \"kernel_trap\"(...)");
      return NONE;
    }
  }
  expect(p, "fn"); append(p, &first, &last, name(p));
  if (exported && is(p, "<")) {
    fail(p, p->token.start, "export fn cannot be generic: a linker symbol names one function");
    return NONE;
  }
  if (!external && !exported) src_type_parameters(p, &first, &last);
  if (exported && p->token.kind != STRING) {
    fail(p, p->token.start, "export fn needs its linker symbol, as in export fn handle \"kernel_trap\"(...)");
    return NONE;
  }
  if ((external || exported) && p->token.kind == STRING)
    append(p, &first, &last, src_literal(p, STRING, EXP_STRING));
  expect(p, "(");
  ++p->bracket_depth;
  while (!is(p, ")") && !p->tree->error) {
    if (external && (is(p, "..") || is(p, "..."))) {
      append(p, &first, &last, src_variadic(p)); break;
    }
    append(p, &first, &last, src_param(p, !external && !exported));
    if (!take(p, ",")) break;
  }
  --p->bracket_depth;
  uint32_t end = p->token.end; expect(p, ")");
  if (external) {
    if (optional_type_start(p)) {
      append(p, &first, &last, type(p)); end = src_end(p, last, end);
    }
    if (!p->token.newline && is(p, "in")) {
      fail(p, p->token.start, "extern fn cannot use 'in region'");
      return NONE;
    }
  } else {
    if (!is(p, "{") && !is(p, "in")) append(p, &first, &last, return_type(p, true));
    if (is(p, "in")) {
      uint32_t cstart = p->token.start;
      lex(p);
      uint32_t cend = p->token.end;
      expect(p, "region");
      uint32_t rname = NONE;
      if (p->token.kind == NAME && !is(p, "{")) {
        rname = name(p);
        if (rname != NONE) {
          p->tree->nodes[rname].field = EXP_ROLE_NAME;
          cend = p->tree->nodes[rname].end;
        }
      }
      if (exported) {
        fail(p, cstart, "export fn cannot use 'in region'");
        return NONE;
      }
      append(p, &first, &last, src_node(p, SRC_REGION_CLAUSE, cstart, cend, rname));
    }
    append(p, &first, &last, src_block(p)); end = src_end(p, last, end);
  }
  uint32_t fn = src_node(p, external ? SRC_EXTERN_FN : SRC_FN, start, end, first);
  return exported ? mark(p, fn, EXP_EXPORT) : fn;
}
static void src_type_parameters(Parser *p, uint32_t *first, uint32_t *last) {
  if (!take(p, "<")) return;
  ++p->bracket_depth;
  while (!is(p, ">") && !(p->token.kind == PUNCT && p->token.start < p->length && p->text[p->token.start] == '>') && !p->tree->error) {
    Token t = p->token;
    if (at(p, t.start, "$")) {
      fail(p, t.start, "write `<T>`, not `<$T>`");
      break;
    }
    if (t.kind != NAME) { fail(p, t.start, "expected a type parameter name, as in `List<T>`"); break; }
    lex(p);
    append(p, first, last, node(p, EXP_TYPE_PARAMETER, t.start, t.end, NONE, (Token){0}));
    if (is(p, ":")) {
      fail(p, p->token.start, "write `<T>`, not `<T: type>`");
      break;
    }
    if (is(p, "=")) {
      uint32_t eq_start = p->token.start;
      lex(p);
      uint32_t def = type(p);
      append(p, first, last, src_node(p, EXP_TYPE_DEFAULT, eq_start, src_end(p, def, eq_start), def));
    }
    if (!take(p, ",")) break;
  }
  --p->bracket_depth;
  expect_gt(p);
}
static uint32_t src_struct(Parser *p) {
  uint32_t start = p->token.start, first = NONE, last = NONE;
  bool packed = false, nocopy = false;
  for (;;) {
    if (!packed && take(p, "packed")) packed = true;
    else if (!nocopy && take(p, "nocopy")) nocopy = true;
    else break;
  }
  bool is_union = take(p, "union");
  if (!is_union) expect(p, "struct");
  append(p, &first, &last, name(p));
  src_type_parameters(p, &first, &last);
  expect(p, "{");
  while (!is(p, "}") && !p->tree->error) {
    uint32_t begin = p->token.start, mf = NONE, ml = NONE;
    append(p, &mf, &ml, name(p));
    while (take(p, ",") && !p->tree->error) append(p, &mf, &ml, name(p));
    append(p, &mf, &ml, src_qualifier(p));
    if (take(p, ":")) {
      uint32_t bw_start = p->token.start;
      uint32_t bw_expr = expression(p, 0);
      append(p, &mf, &ml, src_node(p, SRC_BITWIDTH, bw_start, src_end(p, bw_expr, bw_start), bw_expr));
    }
    if (take(p, "=")) append(p, &mf, &ml, expression(p, 0));
    append(p, &first, &last, src_node(p, SRC_STRUCT_MEMBER, begin, src_end(p, ml, begin), mf));
    if (!take(p, ",")) break;
  }
  uint32_t end = p->token.end; expect(p, "}");
  unsigned flags = (packed ? EXP_PACKED : 0) | (nocopy ? EXP_NOCOPY : 0) | (is_union ? EXP_UNION : 0);
  return mark(p, src_node(p, SRC_STRUCT, start, end, first), flags);
}
static uint32_t src_enum(Parser *p) {
  uint32_t start = p->token.start, first = NONE, last = NONE;
  bool nocopy = take(p, "nocopy");
  expect(p, "enum");
  if (take(p, "(")) {
    if (!primitive(p) && p->token.kind != NAME) fail(p, p->token.start, "invalid enum tag type");
    append(p, &first, &last, type_body(p)); expect(p, ")");
  }
  append(p, &first, &last, name(p));
  src_type_parameters(p, &first, &last);
  expect(p, "{");
  while (!is(p, "}") && !p->tree->error) {
    uint32_t begin = p->token.start, mf = NONE, ml = NONE;
    append(p, &mf, &ml, name(p));
    if (take(p, "(")) {
      uint32_t qstart = p->token.start;
      ++p->bracket_depth;
      uint32_t payload = type(p);
      --p->bracket_depth;
      uint32_t qend = p->token.end;
      expect(p, ")");
      append(p, &mf, &ml, src_node(p, SRC_QUALIFIER, qstart, qend, payload));
    } else if (is(p, ":")) {
      fail(p, p->token.start, "enum payload uses parentheses: write `Variant(Type)`, not `Variant: Type`");
      return NONE;
    }
    if (take(p, "=")) append(p, &mf, &ml, expression(p, 0));
    append(p, &first, &last, src_node(p, SRC_ENUM_MEMBER, begin, src_end(p, ml, begin), mf));
    if (!take(p, ",")) break;
  }
  uint32_t end = p->token.end; expect(p, "}");
  return mark(p, src_node(p, SRC_ENUM, start, end, first), nocopy ? EXP_NOCOPY : 0);
}
static bool src_export(Parser *p) { return is(p, "export"); }
static bool src_declaration_keyword(Parser *p) {
  return is(p, "fn") || is(p, "pub") || is(p, "const") || is(p, "extern") || src_export(p) ||
      is(p, "struct") || src_packed(p) || src_nocopy(p) || src_nocopy_enum(p) || src_nocopy_alias(p) ||
      src_align_start(p) || is(p, "enum") || is(p, "type") ||
      src_distinct(p) || is(p, "use");
}
static uint32_t src_use(Parser *p) {
  uint32_t start = p->token.start, first = NONE, last = NONE;
  expect(p, "use");
  do {
    uint32_t begin = p->token.start, item_first = NONE, item_last = NONE;
    if (p->token.kind == NAME) append(p, &item_first, &item_last, name(p));
    append(p, &item_first, &item_last, src_literal(p, STRING, EXP_STRING));
    if (!p->tree->error && p->token.kind == NAME && !p->token.newline && !src_declaration_keyword(p)) {
      fail(p, p->token.start, "import alias comes before the path: write `use alias \"path\"`");
      return NONE;
    }
    append(p, &first, &last, src_node(p, SRC_IMPORT, begin, src_end(p, item_last, begin), item_first));
  } while (take(p, ",") && !p->tree->error);
  return src_node(p, SRC_USE, start, src_end(p, last, start), first);
}
static uint32_t src_assert(Parser *p) {
  uint32_t start = p->token.start, first = NONE, last = NONE;
  expect(p, "#assert"); expect(p, "("); append(p, &first, &last, expression(p, 0));
  if (take(p, ",")) append(p, &first, &last, src_literal(p, STRING, EXP_STRING));
  uint32_t end = p->token.end; expect(p, ")");
  return src_node(p, SRC_ASSERT, start, end, first);
}
static uint32_t src_directive(Parser *p) {
  bool target = is(p, "#target");
  uint32_t start = p->token.start, first = NONE, last = NONE;
  lex(p); expect(p, "(");
  if (target) {
    do {
      uint32_t begin = p->token.start, cf = NONE, cl = NONE;
      append(p, &cf, &cl, name(p)); expect(p, ":");
      append(p, &cf, &cl, p->token.kind == NUMBER ? src_literal(p, NUMBER, EXP_NUMBER) : name(p));
      append(p, &first, &last, src_node(p, SRC_TARGET_CONDITION, begin, src_end(p, cl, begin), cf));
    } while (take(p, ",") && !p->tree->error);
  } else append(p, &first, &last, src_literal(p, STRING, EXP_STRING));
  uint32_t end = p->token.end; expect(p, ")");
  return src_node(p, target ? SRC_TARGET : SRC_LINK, start, end, first);
}
static uint32_t src_declaration(Parser *p) {
  if (is(p, "#target") || is(p, "#link")) return src_directive(p);
  if (is(p, "#no_race_check")) {
    uint32_t start = p->token.start, end = p->token.end;
    lex(p);
    return src_node(p, SRC_NO_RACE_CHECK, start, end, NONE);
  }
  uint32_t start = p->token.start, child;
  bool public = take(p, "pub");
  uint32_t align_node = NONE;
  if (src_align_start(p)) align_node = src_align(p);
  bool align_allowed = false;
  if (is(p, "fn")) { align_allowed = true; child = src_function(p, false, false); }
  else if (src_export(p)) { align_allowed = true; child = src_function(p, false, true); }
  else if (is(p, "extern")) {
    if (src_next_is(p, "fn")) child = src_function(p, true, false);
    else {
      uint32_t begin = p->token.start, first = NONE, last = NONE; lex(p);
      append(p, &first, &last, name(p));
      if (p->token.kind == STRING) append(p, &first, &last, src_literal(p, STRING, EXP_STRING));
      append(p, &first, &last, src_qualifier(p));
      child = src_node(p, SRC_EXTERN_VARIABLE, begin, src_end(p, last, begin), first);
    }
  } else if (is(p, "struct") || src_packed(p) || src_nocopy(p)) { align_allowed = true; child = src_struct(p); }
  else if (is(p, "enum") || src_nocopy_enum(p)) child = src_enum(p);
  else if (is(p, "const")) { align_allowed = true; child = src_const(p); }
  else if (is(p, "type") || src_distinct(p) || src_nocopy_alias(p)) child = src_alias(p);
  else if (!public && is(p, "use")) child = src_use(p);
  else if (!public && is(p, "#assert")) child = src_assert(p);
  else if (!public && (is(p, "import") || is(p, "package")) &&
           (src_peek(p).kind == NAME || src_peek(p).kind == STRING)) {
    fail(p, p->token.start, "Dyn imports a module with use, as in use \"std/console\"");
    child = NONE;
  } else if (is(p, "thread_local") && src_peek(p).kind == NAME) {
    uint32_t tl_start = p->token.start;
    lex(p);
    if (is(p, "const") || is(p, "extern") || is(p, "fn") || is(p, "struct") || is(p, "enum") || is(p, "type") || is(p, "union")) {
      fail(p, tl_start, "thread_local applies only to mutable global variables");
      return NONE;
    }
    align_allowed = true;
    child = mark(p, src_variable(p), EXP_THREAD_LOCAL);
  } else if (p->token.kind == NAME && src_peek(p).kind == END) {
    /* A dangling declaration name is the offending token, not the empty
       position after its trailing newline. Editors need a visible range. */
    fail(p, p->token.start, "incomplete or invalid syntax");
    child = NONE;
  } else { align_allowed = true; child = src_variable(p); }
  if (align_node != NONE && !align_allowed && !p->tree->error) {
    fail(p, p->tree->nodes[align_node].start, "align(N) applies only to structs, unions, functions, and globals");
    return NONE;
  }
  if (align_node != NONE && child != NONE) p->tree->nodes[child].next = align_node;
  return mark(p, src_node(p, SRC_DECLARATION, start, src_end(p, child, start), child), public ? EXP_PUBLIC : 0);
}
bool exp_parse_source_with_options(const char *source, size_t length, ExpTree *tree, const ExpOptions *options) {
  tree->count = 0; tree->root = NONE; tree->error = NULL; tree->error_expected = NULL; tree->error_kind = EXP_OK; tree->error_offset = 0;
  tree->error_count = 0;
  if (length > UINT32_MAX || (!source && length)) { tree->error = "invalid source or source too large"; tree->error_kind = EXP_LIMIT_ERROR; return false; }
  uint64_t work_remaining = options && options->max_work ? options->max_work : (uint64_t)length * 128 + 1024;
  Parser p = {.text = source, .length = (uint32_t)length, .tree = tree,
              .work_remaining = &work_remaining, .options = options};
  if (!charge(&p, length, 0)) return false;
  /* Sources are text: NUL is never valid, even in comments or literals. */
  const char *nul = length ? memchr(source, '\0', length) : NULL;
  if (nul) { fail(&p, (uint32_t)(nul - source), "unexpected character"); return false; }
  if (!tree->capacity && length >= 512) {
    size_t est = length / 8;
    if (est < 64) est = 64;
    if (est > (1u << 20)) est = 1u << 20;
    ExpNode *pre = malloc(est * sizeof(ExpNode));
    if (!pre) { fail(&p, 0, "out of memory"); return false; }
    tree->nodes = pre; tree->capacity = (uint32_t)est;
  }
  lex(&p); uint32_t first = NONE, last = NONE;
  if (tree->error && src_record(&p)) {
    uint32_t end = 0;
    src_resume(&p, &end, NULL);
  }
  while (p.token.kind != END && !tree->error) {
    uint32_t offset = p.token.start;
    Parser saved = p; uint32_t count = tree->count;
    uint32_t declaration = src_declaration(&p);
    if (tree->error) declaration = src_recover(&p, saved, count, true);
    append(&p, &first, &last, declaration);
    if (!tree->error && p.token.start == offset) fail(&p, offset, "source parser made no progress");
  }
  uint32_t start = 0; p.scan_next = 0;
  if (tree->error) return false;
  while (start < length && space((unsigned char)source[start])) {
    if (!scan_byte(&p, start)) return false;
    ++start;
  }
  uint32_t root = src_node(&p, SRC_FILE, start, (uint32_t)length, first);
  if (tree->error) return false;
  if (!finish_tree(&p, root)) return false;
  tree->root = root; return true;
}

/* Finalize only reachable nodes. Speculative parses can leave discarded nodes;
   they must not overwrite the parent or field role of a retained child. */
static bool finish_tree(Parser *p, uint32_t root) {
  ExpTree *tree = p->tree;
  uint32_t id = root;
  tree->nodes[root].parent = NONE;
  for (;;) {
    ExpNode *n = &tree->nodes[id];
    if (!charge(p, 1, n->start)) return false;
    for (uint32_t child = n->first; child != NONE; child = tree->nodes[child].next) {
      ExpNode *c = &tree->nodes[child];
      if (!charge(p, 1, c->start)) return false;
      c->parent = id;
      switch (n->kind) {
      case EXP_CALL:
        if (child != n->first) c->field = EXP_ROLE_CALL_ARGS;
        break;
      case EXP_ARRAY_TYPE:
        if (c->kind != EXP_TYPE) c->field = EXP_ROLE_LENGTH;
        break;
      case SRC_FN: case SRC_EXTERN_FN: case SRC_EXTERN_VARIABLE:
        if (child == n->first) c->field = EXP_ROLE_NAME;
        else if (c->kind == EXP_STRING) c->field = EXP_ROLE_LINK_NAME;
        break;
      case SRC_VARIADIC_PARAM:
        if (child == n->first) c->field = EXP_ROLE_NAME;
        else if (c->kind == EXP_TYPE) c->field = EXP_ROLE_TYPE;
        break;
      case SRC_IMPORT:
        c->field = c->kind == EXP_STRING ? EXP_ROLE_PATH : EXP_ROLE_ALIAS;
        break;
      case SRC_LINK: c->field = EXP_ROLE_LIBRARY; break;
      default: break;
      }
    }
    if (n->first != NONE) { id = n->first; continue; }
    while (id != root && tree->nodes[id].next == NONE) {
      if (!charge(p, 1, tree->nodes[id].start)) return false;
      id = tree->nodes[id].parent;
    }
    if (id == root) break;
    id = tree->nodes[id].next;
  }
  return true;
}

bool exp_parse_source(const char *source, size_t length, ExpTree *tree) {
  return exp_parse_source_with_options(source, length, tree, NULL);
}
