#include "parser_internal.h"

const uint8_t parser_lex_cc[256] = {
    [' '] = CC_SPACE, ['\t'] = CC_SPACE, ['\n'] = CC_SPACE, ['\r'] = CC_SPACE,
    ['\f'] = CC_SPACE, ['\v'] = CC_SPACE,
    ['0'] = CC_DIGIT | CC_HEX | CC_ESCAPE, ['1'] = CC_DIGIT | CC_HEX, ['2'] = CC_DIGIT | CC_HEX,
    ['3'] = CC_DIGIT | CC_HEX, ['4'] = CC_DIGIT | CC_HEX, ['5'] = CC_DIGIT | CC_HEX,
    ['6'] = CC_DIGIT | CC_HEX, ['7'] = CC_DIGIT | CC_HEX, ['8'] = CC_DIGIT | CC_HEX,
    ['9'] = CC_DIGIT | CC_HEX,
    ['A'] = CC_ALPHA | CC_HEX, ['B'] = CC_ALPHA | CC_HEX, ['C'] = CC_ALPHA | CC_HEX,
    ['D'] = CC_ALPHA | CC_HEX, ['E'] = CC_ALPHA | CC_HEX, ['F'] = CC_ALPHA | CC_HEX,
    ['G'] = CC_ALPHA, ['H'] = CC_ALPHA, ['I'] = CC_ALPHA, ['J'] = CC_ALPHA,
    ['K'] = CC_ALPHA, ['L'] = CC_ALPHA, ['M'] = CC_ALPHA, ['N'] = CC_ALPHA,
    ['O'] = CC_ALPHA, ['P'] = CC_ALPHA, ['Q'] = CC_ALPHA, ['R'] = CC_ALPHA,
    ['S'] = CC_ALPHA, ['T'] = CC_ALPHA, ['U'] = CC_ALPHA, ['V'] = CC_ALPHA,
    ['W'] = CC_ALPHA, ['X'] = CC_ALPHA, ['Y'] = CC_ALPHA, ['Z'] = CC_ALPHA,
    ['_'] = CC_ALPHA,
    ['a'] = CC_ALPHA | CC_HEX, ['b'] = CC_ALPHA | CC_HEX, ['c'] = CC_ALPHA | CC_HEX,
    ['d'] = CC_ALPHA | CC_HEX, ['e'] = CC_ALPHA | CC_HEX, ['f'] = CC_ALPHA | CC_HEX,
    ['g'] = CC_ALPHA, ['h'] = CC_ALPHA, ['i'] = CC_ALPHA, ['j'] = CC_ALPHA,
    ['k'] = CC_ALPHA, ['l'] = CC_ALPHA, ['m'] = CC_ALPHA, ['n'] = CC_ALPHA | CC_ESCAPE,
    ['o'] = CC_ALPHA, ['p'] = CC_ALPHA, ['q'] = CC_ALPHA, ['r'] = CC_ALPHA | CC_ESCAPE,
    ['s'] = CC_ALPHA, ['t'] = CC_ALPHA | CC_ESCAPE, ['u'] = CC_ALPHA, ['v'] = CC_ALPHA,
    ['w'] = CC_ALPHA, ['x'] = CC_ALPHA, ['y'] = CC_ALPHA, ['z'] = CC_ALPHA,
    [':'] = CC_EQ_PREFIX | CC_PUNCT, ['+'] = CC_EQ_PREFIX | CC_PUNCT, ['-'] = CC_EQ_PREFIX | CC_PUNCT,
    ['*'] = CC_EQ_PREFIX | CC_PUNCT, ['/'] = CC_EQ_PREFIX | CC_PUNCT, ['%'] = CC_EQ_PREFIX | CC_PUNCT,
    ['&'] = CC_EQ_PREFIX | CC_PUNCT, ['|'] = CC_EQ_PREFIX | CC_PUNCT, ['^'] = CC_EQ_PREFIX | CC_PUNCT,
    ['!'] = CC_EQ_PREFIX | CC_PUNCT, ['<'] = CC_EQ_PREFIX | CC_PUNCT, ['>'] = CC_EQ_PREFIX | CC_PUNCT,
    ['='] = CC_EQ_PREFIX | CC_PUNCT,
    ['('] = CC_PUNCT, [')'] = CC_PUNCT, ['['] = CC_PUNCT, [']'] = CC_PUNCT,
    ['{'] = CC_PUNCT, ['}'] = CC_PUNCT, ['.'] = CC_PUNCT, [','] = CC_PUNCT, ['~'] = CC_PUNCT,
    ['\\'] = CC_ESCAPE, ['"'] = CC_ESCAPE, ['\''] = CC_ESCAPE,
};
void parser_fail(Parser *p, uint32_t offset, const char *message) {
  if (!p->tree->error) {
    p->tree->error = message; p->tree->error_offset = offset; p->tree->error_expected = NULL;
    p->tree->error_kind = !strcmp(message, "out of memory") ? EXP_ALLOCATION_ERROR :
      (!strcmp(message, "tree too large") || strstr(message, "limit exceeded")) ? EXP_LIMIT_ERROR : EXP_SYNTAX_ERROR;
  }
}
void parser_propagate_error(Parser *p, const ExpTree *from) {
  if (!p->tree->error && from->error) {
    p->tree->error = from->error;
    p->tree->error_offset = from->error_offset;
    p->tree->error_kind = from->error_kind;
    p->tree->error_expected = from->error_expected;
  }
}
bool parser_charge_slow(Parser *p, uint64_t units, uint32_t offset) {
  if (p->tree->error) return false;
  if (p->work_remaining) {
    if (units > *p->work_remaining) { *p->work_remaining = 0; parser_fail(p, offset, "parse work limit exceeded"); return false; }
    *p->work_remaining -= units;
  }
  if (p->options && p->options->work && !p->options->work(p->options->data, units)) {
    parser_fail(p, offset, "analysis work budget exceeded or cancelled");
    p->tree->error_kind = EXP_CANCELLED;
    return false;
  }
  return true;
}
bool parser_scan_byte(Parser *p, uint32_t offset) {
  if (offset < 1024 || offset < p->scan_next) return true;
  p->scan_next = (uint64_t)offset + 1024;
  return charge(p, 1024, offset);
}
uint32_t parser_depth_limit(Parser *p) {
  uint32_t requested = p->options ? p->options->max_depth : 0;
  return requested && requested < MAX_DEPTH ? requested : MAX_DEPTH;
}
static bool escape(Parser *p, uint32_t *i) {
  if (*i == p->length) return false;
  unsigned char c = p->text[(*i)++];
  if (parser_lex_cc[c] & CC_ESCAPE) return true;
  if (c == 'x') {
    if (p->length - *i < 2 || !hex(p->text[*i]) || !hex(p->text[*i + 1])) return false;
    *i += 2; return true;
  }
  if (c == 'u' && *i < p->length && p->text[*i] == '{') {
    uint32_t start = ++*i;
    while (*i < p->length && *i - start <= 6 && hex(p->text[*i])) ++*i;
    if (*i == start || *i - start > 6 || *i == p->length || p->text[*i] != '}') return false;
    ++*i; return true;
  }
  return false;
}
void parser_lex(Parser *p) {
  if (!charge(p, 1, p->offset)) {
    p->token = (Token){p->offset, p->offset, END, false};
    return;
  }
  const bool metered = p->work_remaining != NULL || (p->options && p->options->work != NULL);
  const char *const text = p->text;
  const uint32_t len = p->length;
  uint32_t i = p->offset;
  uint32_t safe_end = !metered ? len : (p->scan_next < 1024 ? (len < 1024 ? len : 1024) : (p->scan_next > len ? len : (uint32_t)p->scan_next));
  bool saw_newline = false;
  if (i == 0 && len >= 2 && text[0] == '#' && text[1] == '!') {
    i = 2;
    while (i < len && text[i] != '\n') { if (metered && !parser_scan_byte(p, i)) return; ++i; }
  }
  for (;;) {
    while (i < len && space((unsigned char)text[i])) {
      if (i >= safe_end) {
        if (!parser_scan_byte(p, i)) return;
        safe_end = p->scan_next > len ? len : (uint32_t)p->scan_next;
      }
      if (text[i] == '\n') saw_newline = true;
      ++i;
    }
    if (i + 1 < len && text[i] == '/') {
      if (text[i + 1] == '/') {
        i += 2;
        if (!metered) {
          const char *nl = memchr(text + i, '\n', len - i);
          i = nl ? (uint32_t)(nl - text) : len;
        } else {
          for (;;) {
            uint32_t chunk_end = safe_end < len ? safe_end : len;
            if (i < chunk_end) {
              const char *nl = memchr(text + i, '\n', chunk_end - i);
              if (nl) { i = (uint32_t)(nl - text); break; }
              i = chunk_end;
            }
            if (i >= len || text[i] == '\n') break;
            if (!parser_scan_byte(p, i)) return;
            safe_end = p->scan_next > len ? len : (uint32_t)p->scan_next;
          }
        }
        continue;
      }
      if (text[i + 1] == '*') {
        uint32_t start = i; i += 2;
        while (i < len && !(text[i] == '*' && i + 1 < len && text[i + 1] == '/')) {
          if (metered && !parser_scan_byte(p, i)) return;
          if (text[i] == '\n') saw_newline = true;
          ++i;
        }
        if (i == len) { parser_fail(p, start, "unterminated comment"); break; }
        i += 2;
        continue;
      }
    }
    break;
  }
  uint32_t start = i;
  TokenKind kind = PUNCT;
  if (i == len) kind = END;
  else if (alpha((unsigned char)text[i])) {
    kind = NAME; ++i;
    while (i < len && alnum((unsigned char)text[i])) {
      if (i >= safe_end) {
        if (!parser_scan_byte(p, i)) return;
        safe_end = p->scan_next > len ? len : (uint32_t)p->scan_next;
      }
      ++i;
    }
  } else if (digit((unsigned char)text[i]) || (text[i] == '.' && i + 1 < len && digit((unsigned char)text[i + 1]))) {
    kind = NUMBER;
    if (at(p, i, "0x") || at(p, i, "0b") || at(p, i, "0o")) {
      char base = p->text[i + 1]; i += 2; uint32_t digits = i;
      while (i < p->length && (p->text[i] == '_' ||
        (base == 'x' ? hex(p->text[i]) : p->text[i] >= '0' && p->text[i] <= (base == 'b' ? '1' : '7')))) { if (!parser_scan_byte(p, i)) return; ++i; }
      if (i == digits) parser_fail(p, start, "missing base digits");
    } else {
      bool leading_dot = p->text[i] == '.';
      if (leading_dot) ++i;
      while (i < p->length && (digit(p->text[i]) || p->text[i] == '_')) { if (!parser_scan_byte(p, i)) return; ++i; }
      if (!leading_dot && i < p->length && p->text[i] == '.' && !at(p, i, "..")) {
        if (i + 1 < p->length && digit(p->text[i + 1])) {
          i += 2;
          while (i < p->length && (digit(p->text[i]) || p->text[i] == '_')) { if (!parser_scan_byte(p, i)) return; ++i; }
        } else {
          parser_fail(p, i, "float literal requires digits after decimal point (write 2.0, not 2.)");
          ++i;
        }
      }
      if (i < p->length && (p->text[i] == 'e' || p->text[i] == 'E')) {
        uint32_t exponent = i++;
        if (i < p->length && (p->text[i] == '+' || p->text[i] == '-')) ++i;
        if (i == p->length || !digit(p->text[i])) i = exponent;
        else { ++i; while (i < p->length && (digit(p->text[i]) || p->text[i] == '_')) { if (!parser_scan_byte(p, i)) return; ++i; } }
      }
    }
  } else if (p->text[i] == '`') {
    ++i; kind = STRING;
    while (i < p->length && p->text[i] != '`') {
      if (!parser_scan_byte(p, i)) return;
      unsigned char c = p->text[i++];
      unsigned n = c < 0x80 ? 0 : c >= 0xc2 && c <= 0xdf ? 1 : c >= 0xe0 && c <= 0xef ? 2 : c >= 0xf0 && c <= 0xf4 ? 3 : 4;
      if (n == 4 || n > p->length - i) { parser_fail(p, i - 1, "invalid UTF-8"); break; }
      if (n && ((c == 0xe0 && (unsigned char)p->text[i] < 0xa0) ||
                (c == 0xed && (unsigned char)p->text[i] >= 0xa0) ||
                (c == 0xf0 && (unsigned char)p->text[i] < 0x90) ||
                (c == 0xf4 && (unsigned char)p->text[i] >= 0x90))) parser_fail(p, i - 1, "invalid UTF-8");
      while (n--) { if (((unsigned char)p->text[i] & 0xc0) != 0x80) parser_fail(p, i, "invalid UTF-8"); ++i; }
    }
    if (i == p->length || p->text[i] != '`') parser_fail(p, start, "unterminated raw string literal");
    else ++i;
  } else if (p->text[i] == '"' || p->text[i] == '\'') {
    char quote = p->text[i++]; kind = quote == '"' ? STRING : CHARACTER;
    unsigned characters = 0;
    while (i < p->length && p->text[i] != quote && p->text[i] != '\n') {
      if (!parser_scan_byte(p, i)) return;
      ++characters;
      if (p->text[i] == '\\') {
        ++i; if (!escape(p, &i)) { parser_fail(p, i, "invalid escape"); break; }
      } else {
        /* Count UTF-8 scalar values, rejecting malformed encodings. */
        unsigned char c = p->text[i++];
        unsigned n = c < 0x80 ? 0 : c >= 0xc2 && c <= 0xdf ? 1 : c >= 0xe0 && c <= 0xef ? 2 : c >= 0xf0 && c <= 0xf4 ? 3 : 4;
        if (n == 4 || n > p->length - i) { parser_fail(p, i - 1, "invalid UTF-8"); break; }
        if (n && ((c == 0xe0 && (unsigned char)p->text[i] < 0xa0) ||
                  (c == 0xed && (unsigned char)p->text[i] >= 0xa0) ||
                  (c == 0xf0 && (unsigned char)p->text[i] < 0x90) ||
                  (c == 0xf4 && (unsigned char)p->text[i] >= 0x90))) parser_fail(p, i - 1, "invalid UTF-8");
        while (n--) { if (((unsigned char)p->text[i] & 0xc0) != 0x80) parser_fail(p, i, "invalid UTF-8"); ++i; }
      }
    }
    if (i == p->length || p->text[i] != quote) parser_fail(p, start, "unterminated literal");
    else ++i;
    if (kind == CHARACTER && characters != 1) parser_fail(p, start, "character literal requires one character");
  } else {
    unsigned char c = p->text[i++];
    if (c == '$') {
      if (i == p->length || !alpha(p->text[i])) parser_fail(p, start, "expected type parameter");
      while (i < p->length && (alpha(p->text[i]) || digit(p->text[i]))) { if (!parser_scan_byte(p, i)) return; ++i; }
    } else if (c == '#') {
      while (i < p->length && alpha(p->text[i])) { if (!parser_scan_byte(p, i)) return; ++i; }
    } else {
      unsigned char next = i < len ? (unsigned char)text[i] : 0;
      bool pair = (c == '.' && (next == '.' || next == '*')) ||
                  ((c == '<' || c == '>') && next == c) ||
                  ((c == '&' || c == '|') && next == c) ||
                  (next == '=' && (parser_lex_cc[c] & CC_EQ_PREFIX)) ||
                  (c == '=' && next == '>');
      if (pair) {
        ++i;
        if (((c == '.' && next == '.') || ((c == '<' || c == '>') && next == c)) &&
            i < p->length && p->text[i] == '=') ++i;
      } else if (!(parser_lex_cc[c] & CC_PUNCT)) {
        kind = BAD; parser_fail(p, start, "unexpected character");
      }
    }
  }
  p->token = (Token){start, i, kind, saw_newline}; p->offset = i;
}
/* Splits a leading '>' from '>>', '>=' or '>>=' so nested generics like
   Array<Array<i32>> close without requiring a space between '>'. */
static bool take_gt(Parser *p) {
  if (is(p, ">")) { parser_lex(p); return true; }
  if (p->token.kind == PUNCT && p->token.start < p->length &&
      p->text[p->token.start] == '>' && p->token.end - p->token.start > 1) {
    ++p->token.start;
    p->token.newline = false;
    return true;
  }
  return false;
}
uint32_t parser_expect_gt(Parser *p) {
  uint32_t end = p->token.start + 1;
  if (take_gt(p) || p->tree->error) return end;
  parser_fail(p, p->token.start, "unexpected token");
  p->tree->error_expected = ">";
  return p->token.end;
}
uint32_t parser_node(Parser *p, ExpKind kind, uint32_t start, uint32_t end, uint32_t first, Token op) {
  ExpTree *t = p->tree;
  if (t->error) return NONE;
  if (t->count == t->capacity) {
    uint32_t capacity = t->capacity ? t->capacity * 2 : 64;
    size_t bytes = (size_t)capacity * sizeof(ExpNode);
    if (capacity < t->capacity || bytes / sizeof(ExpNode) != capacity) { parser_fail(p, start, "tree too large"); return NONE; }
    ExpNode *nodes = realloc(t->nodes, bytes);
    if (!nodes) { parser_fail(p, start, "out of memory"); return NONE; }
    t->nodes = nodes; t->capacity = capacity;
  }
  uint32_t id = t->count++;
  t->nodes[id] = (ExpNode){.start=start, .end=end, .first=first, .next=NONE,
    .operator_start=op.start, .parent=NONE, .kind=(uint16_t)kind,
    .operator_length=(uint16_t)(op.end - op.start)};
  return id;
}
static int precedence(Parser *p) {
  if (p->token.kind == NAME) return is(p, "in") ? 4 : 0;
  uint32_t n = p->token.end - p->token.start;
  if (!n || n > 2) return 0;
  unsigned char c = p->text[p->token.start];
  if (n == 2) {
    unsigned char next = p->text[p->token.start + 1];
    if (next == c) {
      if (c == '|') return 2;
      if (c == '&') return 3;
      if (c == '<' || c == '>') return 9;
    }
    if (next == '=') {
      if (c == '=' || c == '!') return 4;
      if (c == '<' || c == '>') return 5;
    }
    return 0;
  }
  switch (c) {
  case '<': case '>': return 5;
  case '|': return 6;
  case '^': return 7;
  case '&': return 8;
  case '+': case '-': return 10;
  case '*': case '/': case '%': return 11;
  default: return 0;
  }
}
/* `if` and `case` are statements only (Option A). */
static uint32_t aggregate(Parser *p);
static uint32_t expression_tail(Parser *p, uint32_t left, bool primary, int minimum);
static bool primitive(Parser *p) {
  static const char *const names[] = {
      "i8", "i16", "i32", "i64", "i128", "u8", "u16", "u32", "u64", "u128",
      "f32", "f64", "isize", "usize", "bool", "str", "cstr", "rawptr", "any", "region",
      "u8x16", "i8x16", "u16x8", "i16x8", "u32x4", "i32x4", "u64x2", "i64x2",
      "f32x4", "f64x2"};
  for (size_t i = 0; i < sizeof(names) / sizeof(*names); ++i)
    if (is(p, names[i])) return true;
  return false;
}
bool parser_primitive(Parser *p) { return primitive(p); }
/* `fn(` (with or without space) starts a function type; `fn parser_name(` starts a declaration. */
bool parser_fn_type_start(Parser *p) {
  return is(p, "fn") && parser_src_next_is(p, "(");
}
bool parser_optional_type_start(Parser *p) {
  if (p->token.newline) return false;
  if (parser_fn_type_start(p)) return true;
  static const char *const declarations[] = {"fn", "pub", "use", "const", "type", "struct", "enum", "extern", "export", "in"};
  for (size_t i = 0; i < sizeof(declarations) / sizeof(*declarations); ++i)
    if (is(p, declarations[i])) return false;
  if (parser_src_packed(p)) return false;
  return p->token.kind == NAME || is(p, "*") || is(p, "[") || is(p, "#type") || at(p, p->token.start, "$");
}
static bool optional_return_type_start(Parser *p) {
  return !p->token.newline && (is(p, "!") || parser_optional_type_start(p));
}
void parser_append(Parser *p, uint32_t *first, uint32_t *last, uint32_t child) {
  if (child == NONE || p->tree->error) return;
  if (*first == NONE) *first = child;
  else p->tree->nodes[*last].next = child;
  *last = child;
}
uint32_t parser_name(Parser *p) {
  Token token = p->token;
  if (token.kind != NAME) { parser_fail(p, token.start, "expected identifier"); return NONE; }
  if (is(p, "packed") || is(p, "union") || is(p, "yield")) { parser_fail(p, token.start, "reserved keyword cannot be a name"); return NONE; }
  parser_lex(p);
  return parser_node(p, EXP_NAME, token.start, token.end, NONE, (Token){0});
}
static uint32_t type_body_inner(Parser *p) {
  if (p->tree->error) return NONE;
  Token token = p->token;
  uint32_t first = NONE, last = NONE, end = token.end;
  ExpKind kind;
  unsigned flags = 0;
  if (parser_fn_type_start(p)) {
    /* A function value is a code pointer: fn(A, B) R is *fn in the tree. */
    kind = EXP_POINTER_TYPE;
    uint32_t fn_start = p->token.start;
    parser_lex(p);
    expect(p, "(");
    ++p->bracket_depth;
    while (!is(p, ")") && !p->tree->error) {
      /* Parameter names are documentation only. */
      if (p->token.kind == NAME && parser_src_next_is(p, ":")) { parser_lex(p); parser_lex(p); }
      parser_append(p, &first, &last, parser_type(p));
      if (!take(p, ",")) break;
    }
    --p->bracket_depth;
    end = p->token.end; expect(p, ")");
    if (optional_return_type_start(p)) {
      parser_append(p, &first, &last, parser_return_type(p, false));
      if (last != NONE) p->tree->nodes[last].field = EXP_ROLE_RETURN;
      if (last != NONE) end = p->tree->nodes[last].end;
    }
    unsigned fn_flags = 0;
    if (!p->token.newline && take(p, "in")) {
      end = p->token.end;
      expect(p, "region");
      fn_flags |= EXP_IN_REGION;
    }
    first = mark(p, parser_node(p, EXP_FN_TYPE, fn_start, end, first, (Token){0}), fn_flags);
  } else if (take(p, "*")) {
    kind = EXP_POINTER_TYPE;
    if (take(p, "const")) flags |= EXP_CONST;
    uint32_t inner = parser_type_body(p);
    first = inner == NONE ? NONE : parser_node(p, EXP_TYPE, p->tree->nodes[inner].start, p->tree->nodes[inner].end, inner, (Token){0});
    if (first != NONE) end = p->tree->nodes[first].end;
  } else if (take(p, "[")) {
    kind = EXP_ARRAY_TYPE;
    ++p->bracket_depth;
    bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
    if (take(p, "..")) flags |= EXP_DYN_ARRAY;
    else if (!is(p, "]")) parser_append(p, &first, &last, parser_expression(p, 0));
    p->no_struct_literal = prev_no_struct;
    --p->bracket_depth;
    expect(p, "]"); if (!(flags & EXP_DYN_ARRAY) && take(p, "const")) flags |= EXP_CONST;
    uint32_t inner = parser_type_body(p);
    uint32_t elem = inner == NONE ? NONE : parser_node(p, EXP_TYPE, p->tree->nodes[inner].start, p->tree->nodes[inner].end, inner, (Token){0});
    parser_append(p, &first, &last, elem);
    if (last != NONE) end = p->tree->nodes[last].end;
  } else if (is(p, "#type")) {
    kind = EXP_TYPE_FROM_ID;
    parser_lex(p); expect(p, "(");
    bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
    ++p->bracket_depth;
    first = parser_expression(p, 0);
    --p->bracket_depth;
    p->no_struct_literal = prev_no_struct;
    end = p->token.end; expect(p, ")");
  } else if (is(p, "map") && parser_src_next_is(p, "[")) {
    kind = EXP_MAP_TYPE;
    parser_lex(p); expect(p, "[");
    ++p->bracket_depth;
    bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
    parser_append(p, &first, &last, parser_type(p));
    if (take(p, ",")) {
      uint32_t hfn = parser_expression(p, 0);
      expect(p, ",");
      uint32_t efn = parser_expression(p, 0);
      parser_append(p, &first, &last, hfn);
      parser_append(p, &first, &last, efn);
    }
    p->no_struct_literal = prev_no_struct;
    --p->bracket_depth;
    expect(p, "]");
    uint32_t inner = parser_type_body(p);
    uint32_t val = inner == NONE ? NONE : parser_node(p, EXP_TYPE, p->tree->nodes[inner].start, p->tree->nodes[inner].end, inner, (Token){0});
    parser_append(p, &first, &last, val);
    if (last != NONE) end = p->tree->nodes[last].end;
  } else if (primitive(p)) {
    kind = EXP_PRIMITIVE; parser_lex(p);
  } else if (at(p, token.start, "$")) {
    parser_fail(p, token.start, "$T generics were removed: declare type parameters with <T>, as in fn f<T>(x: T)");
    return NONE;
  } else if (token.kind == NAME) {
    kind = EXP_FIELD_TYPE;
    parser_append(p, &first, &last, parser_name(p));
    while (take(p, ".") && !p->tree->error) parser_append(p, &first, &last, parser_name(p));
    if (last != NONE) end = p->tree->nodes[last].end;
    if (take(p, "<")) {
      uint32_t path = parser_node(p, EXP_FIELD_TYPE, token.start, end, first, (Token){0});
      first = last = NONE;
      parser_append(p, &first, &last, path);
      ++p->bracket_depth;
      while (!is(p, ">") && !(p->token.kind == PUNCT && p->token.start < p->length && p->text[p->token.start] == '>') && !p->tree->error) {
        parser_append(p, &first, &last, parser_type(p));
        if (!take(p, ",")) break;
      }
      --p->bracket_depth;
      end = parser_expect_gt(p);
      kind = EXP_GENERIC_TYPE;
    }
  } else if (take(p, "(")) {
    ++p->bracket_depth;
    first = parser_type(p);
    --p->bracket_depth;
    end = p->token.end; expect(p, ")");
    return first;
  } else if (is(p, "!")) {
    parser_fail(p, token.start, "error union 'T!E' is only allowed as a function return type");
    return NONE;
  } else { parser_fail(p, token.start, "expected type"); return NONE; }
  return mark(p, parser_node(p, kind, token.start, end, first, (Token){0}), flags);
}
uint32_t parser_type_body(Parser *p) {
  if (p->tree->error) return NONE;
  if (++p->depth > parser_depth_limit(p)) {
    --p->depth;
    parser_fail(p, p->token.start, "expression nesting limit exceeded");
    return NONE;
  }
  uint32_t value = type_body_inner(p);
  --p->depth;
  return value;
}
static uint32_t type_no_bang(Parser *p) {
  if (p->tree->error) return NONE;
  uint32_t start = p->token.start, child = parser_type_body(p);
  if (child != NONE && !p->tree->error && is(p, "|")) {
    uint32_t first = child, last = child;
    while (take(p, "|") && !p->tree->error) {
      uint32_t member = parser_type_body(p);
      if (member == NONE) break;
      parser_append(p, &first, &last, member);
    }
    if (!p->tree->error)
      child = parser_node(p, EXP_UNION_TYPE, start, p->tree->nodes[last].end, first, (Token){0});
  }
  return child == NONE ? NONE : parser_node(p, EXP_TYPE, start, p->tree->nodes[child].end, child, (Token){0});
}
uint32_t parser_type(Parser *p) {
  uint32_t t = type_no_bang(p);
  if (t != NONE && !p->tree->error && is(p, "!")) {
    parser_fail(p, p->token.start, "error union 'T!E' is only allowed as a function return type");
    return NONE;
  }
  return t;
}
/* Parses a function return type: T, T!E, !E, T!, or !. */
uint32_t parser_return_type(Parser *p, bool stop_at_brace) {
  if (p->tree->error) return NONE;
  uint32_t start = p->token.start;
  if (take(p, "!")) {
    uint32_t bang_end = start + 1;
    uint32_t err = NONE;
    if (!(stop_at_brace && is(p, "{"))) {
      if (is(p, "(")) {
        parser_fail(p, p->token.start, "error unions do not use parentheses; write '!A | B'");
        return NONE;
      }
      if (parser_optional_type_start(p)) err = parser_type(p);
    }
    uint32_t end = err != NONE ? p->tree->nodes[err].end : bang_end;
    uint32_t fallible = mark(p, parser_node(p, EXP_FALLIBLE_TYPE, start, end, err, (Token){0}), EXP_FALLIBLE_VOID);
    return parser_node(p, EXP_TYPE, start, end, fallible, (Token){0});
  }
  uint32_t ok = type_no_bang(p);
  if (ok == NONE || p->tree->error) return ok;
  if (!p->token.newline && take(p, "!")) {
    uint32_t bang_end = p->tree->nodes[ok].end + 1;
    uint32_t err = NONE;
    if (!(stop_at_brace && is(p, "{"))) {
      if (is(p, "(")) {
        parser_fail(p, p->token.start, "error unions do not use parentheses; write 'T!A | B'");
        return NONE;
      }
      if (parser_optional_type_start(p)) {
        err = parser_type(p);
        if (err != NONE) p->tree->nodes[ok].next = err;
      }
    }
    uint32_t end = err != NONE ? p->tree->nodes[err].end : bang_end;
    uint32_t fallible = parser_node(p, EXP_FALLIBLE_TYPE, start, end, ok, (Token){0});
    return parser_node(p, EXP_TYPE, start, end, fallible, (Token){0});
  }
  return ok;
}
/* #typeof accepts either a type or a value. */
bool parser_resource_error(Parser *p) {
  return p->tree->error_kind >= EXP_ALLOCATION_ERROR;
}
static uint32_t type_or_expr(Parser *p) {
  if (p->tree->error) return NONE;
  if (is(p, "true") || is(p, "false") || is(p, "nil")) return parser_expression(p, 0);
  if (is(p, "[") && parser_src_next_is(p, "..")) return parser_type(p);
  if (is(p, "map") && parser_src_next_is(p, "[")) return parser_type(p);
  if (is(p, "#type")) return parser_type(p);
  if (is(p, "[")) {
    uint32_t array = aggregate(p);
    if (array == NONE) return NONE;
    Parser saved = *p;
    uint32_t count = p->tree->count, first = p->tree->nodes[array].first;
    uint32_t sibling = first == NONE ? NONE : p->tree->nodes[first].next;
    /* Try `[N]T` or `[]T` array/slice type first. */
    bool ok = true;
    if (first != NONE) {
      if (p->tree->nodes[first].next != NONE) ok = false;
      else {
        Parser closing = *p; closing.offset = p->tree->nodes[first].end; closing.scan_next = 0; parser_lex(&closing);
        if (!is(&closing, "]")) ok = false;
      }
    }
    if (ok) {
      bool is_const = take(p, "const");
      uint32_t element = parser_type(p);
      if (!p->tree->error && element != NONE && (is(p, ")") || is(p, ","))) {
        if (first != NONE) p->tree->nodes[first].next = element;
        else first = element;
        uint32_t start = p->tree->nodes[array].start, end = p->tree->nodes[element].end;
        uint32_t child = mark(p, parser_node(p, EXP_ARRAY_TYPE, start, end, first, (Token){0}), is_const ? EXP_CONST : 0);
        return parser_node(p, EXP_TYPE, start, end, child, (Token){0});
      }
      if (parser_resource_error(p)) return NONE;
      *p = saved; p->tree->count = count; p->tree->error = NULL; p->tree->error_kind = EXP_OK; p->tree->error_offset = 0;
      if (first != NONE) p->tree->nodes[first].next = sibling;
    }
    return expression_tail(p, array, false, 0);
  }
  bool committed = primitive(p) || is(p, "*");
  Parser saved = *p;
  uint32_t count = p->tree->count;
  uint32_t child = parser_type(p);
  if (!p->tree->error && (committed || is(p, ")") || is(p, ","))) return child;
  if (parser_resource_error(p)) return NONE;
  *p = saved; p->tree->count = count; p->tree->error = NULL; p->tree->error_kind = EXP_OK; p->tree->error_offset = 0;
  return parser_expression(p, 0);
}
static uint32_t aggregate(Parser *p) {
  uint32_t start = p->token.start, first = NONE, last = NONE;
  bool array = take(p, "[");
  if (!array) {
    if (!take(p, ".")) {
      Parser probe = *p; ExpTree scratch = {0}; probe.tree = &scratch;
      parser_lex(&probe);
      while (take(&probe, ".") && probe.token.kind == NAME) parser_lex(&probe);
      /* The lookahead charges the shared budget: keep its cancellation. */
      if (parser_resource_error(&probe)) { parser_propagate_error(p, &scratch); free(scratch.nodes); return NONE; }
      free(scratch.nodes);
      if (is(&probe, "<")) parser_append(p, &first, &last, parser_type_body(p));
      else {
        parser_append(p, &first, &last, parser_name(p));
        while (take(p, ".") && !p->tree->error) parser_append(p, &first, &last, parser_name(p));
      }
    }
    expect(p, "{");
  }
  const char *close = array ? "]" : "}";
  bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
  if (array) ++p->bracket_depth;
  while (!is(p, close) && !p->tree->error) {
    uint32_t child;
    if (array) child = parser_expression(p, 0);
    else {
      uint32_t member_start = p->token.start, field = parser_name(p);
      uint32_t value = NONE;
      if (take(p, ":")) {
        value = parser_expression(p, 0);
      } else if (!p->tree->error && field != NONE && (is(p, ",") || is(p, "}"))) {
        /* Field punning: Config{ port } == Config{ port: port } */
        uint32_t fstart = p->tree->nodes[field].start, fend = p->tree->nodes[field].end;
        value = mark(p, parser_node(p, EXP_NAME, fstart, fend, NONE, (Token){0}), EXP_PRIMARY);
      } else {
        expect(p, ":");
      }
      if (p->tree->error) break;
      p->tree->nodes[field].next = value;
      child = parser_node(p, EXP_MEMBER, member_start, p->tree->nodes[value].end, field, (Token){0});
    }
    parser_append(p, &first, &last, child);
    if (!take(p, ",")) break;
  }
  if (array) --p->bracket_depth;
  p->no_struct_literal = prev_no_struct;
  uint32_t end = p->token.end; expect(p, close);
  return parser_node(p, array ? EXP_ARRAY : EXP_STRUCT, start, end, first, (Token){0});
}
/* Whether a line break separates the text from start up to end. */
static bool line_break_between(const Parser *p, uint32_t start, uint32_t end) {
  for (uint32_t at = start; at < end && at < p->length; ++at)
    if (p->text[at] == '\n') return true;
  return false;
}
/* Fast zero-allocation, bounded byte-level pre-scan starting right after '<'
   to reject '<' comparisons (a < b, a < 10, a < b && c > d, f(a < b, c > d),
   etc.) before entering speculative type parsing or allocating scratch ASTs.
   Conservative: returns true whenever unsure (e.g. comments, strings inside
   brackets, or arg lists > 256 bytes), so a valid generic type argument list
   is never rejected. */
static bool prescan_generic_args(const Parser *p, const Parser *at_lt, bool for_struct) {
  if (for_struct && (at_lt->token.newline || line_break_between(p, p->token.start, at_lt->token.start)))
    return false;
  const char *text = at_lt->text;
  uint32_t len = at_lt->length;
  uint32_t i = at_lt->offset;
  uint32_t limit = len - i > 256 ? i + 256 : len;
  uint32_t angle = 1, paren = 0, square = 0, brace = 0;
  bool any_arg = false;
  bool prev_name = false, prev_const = false, prev_in = false;
  while (i < limit) {
    unsigned char c = (unsigned char)text[i];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') { ++i; continue; }
    if (c == '\n') {
      if (for_struct) return false;
      ++i; continue;
    }
    if (c == '/' && i + 1 < len && (text[i + 1] == '/' || text[i + 1] == '*'))
      return true;
    if (paren || square || brace) {
      if (c == '"' || c == '\'' || c == '`') return true;
      if (c == '(') ++paren;
      else if (c == ')') { if (!paren) return false; --paren; }
      else if (c == '[') ++square;
      else if (c == ']') { if (!square) return false; --square; }
      else if (c == '{') ++brace;
      else if (c == '}') { if (!brace) return false; --brace; }
      prev_name = prev_const = prev_in = false;
      ++i;
      continue;
    }
    if (c == '>') {
      if (!for_struct && !any_arg) return false;
      --angle;
      ++i;
      if (angle == 0) {
        uint32_t gt_end = i;
        bool saw_nl = false;
        while (i < len) {
          unsigned char n = (unsigned char)text[i];
          if (n == ' ' || n == '\t' || n == '\r' || n == '\f' || n == '\v') { ++i; continue; }
          if (n == '\n') { saw_nl = true; ++i; continue; }
          if (n == '/' && i + 1 < len && (text[i + 1] == '/' || text[i + 1] == '*'))
            return true;
          break;
        }
        if (for_struct)
          return !saw_nl && i < len && text[i] == '{';
        if (saw_nl || i >= len) return true;
        unsigned char f = (unsigned char)text[i];
        if (f == '(') return i == gt_end;
        if (f == '.' || f == ',' || f == ')' || f == ']' || f == '}') return true;
        if (f == '=' && i + 1 < len && (text[i + 1] == '>' || text[i + 1] == '=')) return true;
        if (f == '!' && i + 1 < len && text[i + 1] == '=') return true;
        return false;
      }
      prev_name = prev_const = prev_in = false;
      continue;
    }
    any_arg = true;
    if (alpha(c)) {
      uint32_t start = i++;
      while (i < len && (alpha((unsigned char)text[i]) || digit((unsigned char)text[i]))) ++i;
      uint32_t n = i - start;
      if ((n == 6 && !memcmp(text + start, "packed", 6)) ||
          (n == 5 && !memcmp(text + start, "union", 5)))
        return false;
      bool cur_in = (n == 2 && text[start] == 'i' && text[start + 1] == 'n');
      if (prev_name && !prev_const && !cur_in &&
          !(prev_in && n == 6 && !memcmp(text + start, "region", 6)))
        return false;
      prev_name = true;
      prev_const = (n == 5 && !memcmp(text + start, "const", 5));
      prev_in = cur_in;
      continue;
    }
    prev_name = prev_const = prev_in = false;
    if (c == '#' && i + 5 <= len && !memcmp(text + i, "#type", 5) &&
        (i + 5 == len || (!alpha((unsigned char)text[i + 5]) && !digit((unsigned char)text[i + 5])))) {
      i += 5;
      continue;
    }
    if (c == '<') {
      if (i + 1 < len && (text[i + 1] == '<' || text[i + 1] == '=')) return false;
      ++angle; ++i; continue;
    }
    if (c == '(') { ++paren; ++i; continue; }
    if (c == '[') { ++square; ++i; continue; }
    if (c == '|') {
      if (i + 1 < len && (text[i + 1] == '|' || text[i + 1] == '=')) return false;
      ++i; continue;
    }
    if (c == '!') {
      if (i + 1 < len && text[i + 1] == '=') return false;
      ++i; continue;
    }
    if (c == '*') {
      if (i + 1 < len && text[i + 1] == '=') return false;
      ++i; continue;
    }
    if (c == '.') {
      if (i + 1 < len && (text[i + 1] == '.' || text[i + 1] == '*' || digit((unsigned char)text[i + 1])))
        return false;
      ++i; continue;
    }
    if (c == ',') { ++i; continue; }
    return false;
  }
  return i < len;
}
/* A struct literal's '{' is on the line its type ends on, so a bare block
   on the next line (`count := first` then `{`) stays a block. */
static bool struct_start(Parser *p) {
  if (p->tree->error) return false;
  if (p->no_struct_literal) return false;
  if (p->token.kind == PUNCT) return is(p, ".") && parser_src_next_is(p, "{");
  if (p->token.kind != NAME) return false;
  uint32_t peek = p->offset;
  while (peek < p->length && (p->text[peek] == ' ' || p->text[peek] == '\t')) ++peek;
  if (peek >= p->length) return false;
  unsigned char ch = (unsigned char)p->text[peek];
  if (ch != '{' && ch != '.' && ch != '<' && ch != '/') return false;
  if (is(p, "true") || is(p, "false") || is(p, "nil")) return false;
  Parser probe = *p;
  ExpTree scratch = {0}; probe.tree = &scratch;
  parser_lex(&probe);
  while (take(&probe, ".") && !scratch.error) {
    if (probe.token.kind != NAME) return false;
    parser_lex(&probe);
  }
  /* Box<i32>{...}: type arguments in angle brackets, then the brace. */
  if (is(&probe, "<")) {
    if (!prescan_generic_args(p, &probe, true)) return false;
    Parser typed = *p; ExpTree types = {0}; typed.tree = &types;
    parser_type_body(&typed);
    bool ok = !types.error && is(&typed, "{") && !line_break_between(p, p->token.start, typed.token.start);
    free(types.nodes); free(types.errors);
    if (parser_resource_error(&typed)) parser_propagate_error(p, &types);
    return ok;
  }
  parser_propagate_error(p, &scratch);
  return !scratch.error && is(&probe, "{") && !line_break_between(p, p->token.start, probe.token.start);
}
static bool region_config_start(Parser *p) {
  if (!is(p, "region") || !parser_src_next_is(p, "(")) return false;
  Parser probe = *p;
  ExpTree scratch = {0};
  probe.tree = &scratch;
  parser_lex(&probe); /* consume 'region' */
  parser_lex(&probe); /* consume '(' */
  bool ok = !scratch.error && probe.token.kind == NAME;
  if (ok) {
    parser_lex(&probe);
    ok = !scratch.error && is(&probe, ":");
  }
  free(scratch.nodes);
  free(scratch.errors);
  return ok;
}
void parser_region_parse_options(Parser *p, uint32_t *first, uint32_t *last, bool allow_buffer) {
  bool prev_no_struct = p->no_struct_literal;
  p->no_struct_literal = false;
  ++p->bracket_depth;
  while (!is(p, ")") && !p->tree->error) {
    if (p->token.kind == NAME && parser_src_next_is(p, ":")) {
      uint32_t mstart = p->token.start, field = parser_name(p);
      expect(p, ":");
      uint32_t value = parser_expression(p, 0);
      if (p->tree->error || field == NONE || value == NONE) break;
      p->tree->nodes[field].next = value;
      parser_append(p, first, last, parser_node(p, EXP_MEMBER, mstart, p->tree->nodes[value].end, field, (Token){0}));
    } else if (allow_buffer && *first == NONE) {
      uint32_t buf = parser_expression(p, 0);
      if (p->tree->error || buf == NONE) break;
      parser_append(p, first, last, buf);
      allow_buffer = false;
    } else {
      parser_fail(p, p->token.start, "expected region option (block:, limit:, label:, from:, zero_on_exit:)");
      break;
    }
    if (!take(p, ",")) break;
  }
  --p->bracket_depth;
  p->no_struct_literal = prev_no_struct;
}
/* Disambiguates `catch Name{ ... }` (struct literal fallback) from
   `catch err { ... }` (error-handling block). Called when `p->token` is a NAME
   and the next token is `{`. */
static bool catch_is_struct_literal(Parser *p) {
  Token name_tok = p->token;
  Parser probe = *p;
  ExpTree scratch = {0}; probe.tree = &scratch;
  parser_lex(&probe); /* consume NAME -> now at '{' */
  if (!is(&probe, "{") || scratch.error) return false;
  uint32_t brace_start = probe.token.start;
  bool adjacent = brace_start == name_tok.end;
  unsigned char first_ch = (unsigned char)p->text[name_tok.start];
  bool upper = first_ch >= 'A' && first_ch <= 'Z';
  parser_lex(&probe); /* consume '{' -> first token inside braces */
  if (scratch.error) { parser_propagate_error(p, &scratch); return false; }
  if (is(&probe, "}")) {
    /* Empty `Config{}` / `type{}` vs `catch err {}` / `catch _ {}`. */
    return upper || adjacent;
  }
  if (probe.token.kind != NAME) return false;
  /* A struct literal member starts with `field:`, or punned `field,` / `field}`
     when the head looks like a struct type (uppercase or adjacent `{`) and the
     token is not a statement keyword. */
  bool is_member = parser_src_next_is(&probe, ":");
  if (!is_member && (upper || adjacent) &&
      (parser_src_next_is(&probe, ",") || parser_src_next_is(&probe, "}")) &&
      !is(&probe, "return") && !is(&probe, "break") && !is(&probe, "continue") &&
      !is(&probe, "fail") && !is(&probe, "yield") && !is(&probe, "defer") &&
      !is(&probe, "errdefer") && !is(&probe, "for") && !is(&probe, "if") &&
      !is(&probe, "case") && !is(&probe, "const") && !is(&probe, "type") &&
      !is(&probe, "region") && !is(&probe, "in"))
    is_member = true;
  if (!is_member) return false;
  /* Speculatively parse the whole `Name{ ... }` as a struct literal. */
  Parser lit = *p;
  ExpTree lit_tree = {0}; lit.tree = &lit_tree;
  aggregate(&lit);
  bool ok = !lit_tree.error;
  free(lit_tree.nodes); free(lit_tree.errors);
  if (parser_resource_error(&lit)) parser_propagate_error(p, &lit_tree);
  return ok;
}
static bool catch_is_ctrl_stmt(Parser *p) {
  return is(p, "return") || is(p, "break") || is(p, "continue") ||
         is(p, "yield") || is(p, "#panic") || parser_src_is_fail_stmt(p);
}
static bool catch_next_is_ctrl_stmt(Parser *p) {
  Parser probe = *p;
  ExpTree scratch = {0}; probe.tree = &scratch;
  parser_lex(&probe);
  bool ok = !scratch.error && !probe.token.newline && catch_is_ctrl_stmt(&probe);
  free(scratch.nodes); free(scratch.errors);
  if (parser_resource_error(&probe)) parser_propagate_error(p, &scratch);
  return ok;
}
static uint32_t parse(Parser *p, int minimum) {
  Token token = p->token;
  uint32_t left = NONE;
  bool primary = false;
  /* Literals match none of the spellings tested below; large data tables
     are mostly literals. */
  if (token.kind == NUMBER || token.kind == STRING || token.kind == CHARACTER) {
    parser_lex(p);
    left = parser_node(p, token.kind == NUMBER ? EXP_NUMBER : token.kind == STRING ? EXP_STRING : EXP_CHAR,
                token.start, token.end, NONE, (Token){0});
    return expression_tail(p, left, false, minimum);
  }
  /* Fast path for identifiers and word keywords: skips all #builtin and punct checks. */
  if (token.kind == NAME) {
    if (struct_start(p)) {
      left = aggregate(p);
    } else {
      unsigned char c0 = (unsigned char)p->text[token.start];
      if (c0 == 'f' && parser_fn_type_start(p)) {
        left = parser_src_fn_literal(p);
        primary = true;
      } else if (c0 == 't' && is(p, "try")) {
        parser_lex(p);
        uint32_t child = parser_expression(p, 12);
        if (child != NONE) left = parser_node(p, EXP_TRY, token.start, p->tree->nodes[child].end, child, token);
      } else if (c0 == 'r' && region_config_start(p)) {
        parser_lex(p); expect(p, "(");
        uint32_t first = NONE, last = NONE;
        parser_region_parse_options(p, &first, &last, false);
        uint32_t end = p->token.end; expect(p, ")");
        left = parser_node(p, EXP_REGION_CONFIG, token.start, end, first, (Token){0});
        primary = true;
      } else if (c0 == 'i' && is(p, "if")) {
        left = parser_src_if_expr(p);
        if (left == NONE) return NONE;
        primary = true;
      } else if (c0 == 'c' && is(p, "case")) {
        left = parser_src_case_expr(p);
        if (left == NONE) return NONE;
        primary = true;
      } else if (c0 == 'y' && is(p, "yield")) {
        parser_fail(p, token.start, "`yield` is a statement, not an expression");
        return NONE;
      } else if ((c0 == 'p' && is(p, "packed")) || (c0 == 'u' && is(p, "union"))) {
        parser_fail(p, token.start, "reserved keyword cannot be a name");
        return NONE;
      } else {
        ExpKind kind = EXP_NAME;
        if ((c0 == 't' && is(p, "true")) || (c0 == 'f' && is(p, "false"))) kind = EXP_BOOL;
        else if (c0 == 'n' && is(p, "nil")) kind = EXP_NIL;
        else primary = true;
        parser_lex(p);
        left = parser_node(p, kind, token.start, token.end, NONE, (Token){0});
      }
    }
    if (primary) mark(p, left, EXP_PRIMARY);
    return expression_tail(p, left, primary, minimum);
  }
  if (is(p, "[") || struct_start(p)) {
    left = aggregate(p);
  } else if (take(p, ".")) {
    if (is(p, "(") && p->token.start == token.end) {
      parser_fail(p, token.start, "'.(v)' syntax was removed; use #variant(v) or #variant(Enum, v)");
      return NONE;
    } else {
      uint32_t field = parser_name(p);
      if (field != NONE) {
        left = parser_node(p, EXP_DOT_NAME, token.start, p->tree->nodes[field].end, field, (Token){0});
        primary = true;
      }
    }
  } else if (take(p, "(")) {
    bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
    ++p->bracket_depth;
    uint32_t child = parser_expression(p, 0);
    --p->bracket_depth;
    p->no_struct_literal = prev_no_struct;
    uint32_t end = p->token.end;
    expect(p, ")"); left = parser_node(p, EXP_GROUP, token.start, end, child, (Token){0}); primary = true;
  } else if (is(p, "-") || is(p, "&") || is(p, "!") || is(p, "~")) {
    parser_lex(p); uint32_t child = parser_expression(p, 12);
    if (child != NONE) left = parser_node(p, EXP_PREFIX, token.start, p->tree->nodes[child].end, child, token);
  } else if (token.kind != PUNCT || p->text[token.start] != '#') {
    parser_fail(p, token.start, "expected expression");
    return NONE;
  } else if (is(p, "#wrapping")) {
    /* #wrapping(expr): its integer arithmetic wraps, even under --check-overflow. */
    parser_lex(p); expect(p, "(");
    bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
    ++p->bracket_depth;
    uint32_t child = parser_expression(p, 0);
    --p->bracket_depth;
    p->no_struct_literal = prev_no_struct;
    uint32_t end = p->token.end;
    expect(p, ")");
    if (child != NONE && !p->tree->error) {
      left = mark(p, parser_node(p, EXP_GROUP, token.start, end, child, (Token){0}), EXP_WRAPPING);
      primary = true;
    }
  } else if (is(p, "#if")) {
    parser_fail(p, token.start, "`#if` is a statement, not an expression");
    return NONE;
  } else if (is(p, "#for")) {
    parser_fail(p, token.start, "`#for` is a statement, not an expression");
    return NONE;
  } else if (is(p, "#case")) {
    parser_fail(p, token.start, "`#case` is a statement, not an expression");
    return NONE;
  } else if (is(p, "#instance")) {
    parser_fail(p, token.start, "#instance was removed: write f<T> instead");
    return NONE;
  } else if (is(p, "#cast") || is(p, "#bitcast")) {
    parser_lex(p); expect(p, "(");
    bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
    ++p->bracket_depth;
    uint32_t target = parser_type(p);
    if (is(p, ")")) parser_fail(p, p->token.start, "use #cast(type, value) or #bitcast(type, value); prefix cast syntax is no longer supported");
    expect(p, ","); uint32_t value = parser_expression(p, 0);
    --p->bracket_depth;
    p->no_struct_literal = prev_no_struct;
    uint32_t end = p->token.end; expect(p, ")");
    if (!p->tree->error) {
      p->tree->nodes[target].next = value;
      left = mark(p, parser_node(p, EXP_CAST, token.start, end, target, token),
          at(p, token.start, "#bitcast") ? EXP_BITCAST : 0);
      primary = true;
    }
  } else if (is(p, "#sizeof")) {
    parser_fail(p, token.start, "#sizeof was removed: use #typeof(T).size instead");
    return NONE;
  } else if (is(p, "#alignof")) {
    parser_fail(p, token.start, "#alignof was removed: use #typeof(T).alignment instead");
    return NONE;
  } else if (is(p, "#offsetof")) {
    parser_fail(p, token.start, "#offsetof was removed: use reflect.field_offset<T>(\"field\") from core/reflect instead");
    return NONE;
  } else if (is(p, "#min")) {
    parser_fail(p, token.start, "#min was removed: use math.min_value<T>() from core/math instead");
    return NONE;
  } else if (is(p, "#max")) {
    parser_fail(p, token.start, "#max was removed: use math.max_value<T>() from core/math instead");
    return NONE;
  } else if (is(p, "#variants")) {
    parser_fail(p, token.start, "#variants was removed: use enums.all<E>() from core/enums instead");
    return NONE;
  } else if (is(p, "#typeof")) {
    parser_lex(p); expect(p, "(");
    bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
    ++p->bracket_depth;
    uint32_t child = type_or_expr(p);
    --p->bracket_depth;
    p->no_struct_literal = prev_no_struct;
    uint32_t end = p->token.end; expect(p, ")");
    left = parser_node(p, EXP_TYPEOF, token.start, end, child, (Token){0});
    /* #typeof(T).kind: reflection reads fields directly. */
    primary = true;
  } else if (is(p, "#meta")) {
    parser_fail(p, token.start, "#meta(subject, Tag) query was replaced by #has_meta(subject, Tag)");
    return NONE;
  } else if (is(p, "#metaof") || is(p, "#has_meta")) {
    bool is_query = is(p, "#has_meta");
    parser_lex(p); expect(p, "(");
    bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
    ++p->bracket_depth;
    uint32_t subject = type_or_expr(p);
    expect(p, ",");
    uint32_t meta_type = parser_type(p);
    --p->bracket_depth;
    p->no_struct_literal = prev_no_struct;
    uint32_t end = p->token.end; expect(p, ")");
    if (!p->tree->error && subject != NONE) p->tree->nodes[subject].next = meta_type;
    left = parser_node(p, is_query ? EXP_HAS_META : EXP_METAOF, token.start, end, subject, (Token){0});
    primary = true;
  } else if (is(p, "#field")) {
    parser_lex(p); expect(p, "(");
    bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
    ++p->bracket_depth;
    uint32_t obj = parser_expression(p, 0);
    expect(p, ",");
    uint32_t member = parser_name(p);
    --p->bracket_depth;
    p->no_struct_literal = prev_no_struct;
    uint32_t end = p->token.end; expect(p, ")");
    if (!p->tree->error && obj != NONE && member != NONE) {
      p->tree->nodes[obj].next = member;
      left = mark(p, parser_node(p, EXP_FIELD, token.start, end, obj, (Token){0}), EXP_COMPTIME);
      primary = true;
    }
  } else if (is(p, "#variant")) {
    parser_lex(p); expect(p, "(");
    bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
    ++p->bracket_depth;
    uint32_t first_arg = type_or_expr(p);
    if (take(p, ",")) {
      uint32_t member = parser_name(p);
      --p->bracket_depth;
      p->no_struct_literal = prev_no_struct;
      uint32_t end = p->token.end; expect(p, ")");
      if (!p->tree->error && first_arg != NONE && member != NONE) {
        p->tree->nodes[first_arg].next = member;
        left = mark(p, parser_node(p, EXP_FIELD, token.start, end, first_arg, (Token){0}), EXP_COMPTIME);
        primary = true;
      }
    } else {
      --p->bracket_depth;
      p->no_struct_literal = prev_no_struct;
      uint32_t end = p->token.end; expect(p, ")");
      if (!p->tree->error && first_arg != NONE) {
        left = mark(p, parser_node(p, EXP_DOT_NAME, token.start, end, first_arg, (Token){0}), EXP_COMPTIME);
        primary = true;
      }
    }
  } else if (is(p, "#target")) {
    parser_lex(p); expect(p, "(");
    bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
    ++p->bracket_depth;
    uint32_t first = NONE, last = NONE;
    do {
      uint32_t begin = p->token.start, cf = NONE, cl = NONE;
      uint32_t k = parser_name(p);
      if (k != NONE) { cf = cl = k; }
      expect(p, ":");
      uint32_t v = NONE;
      if (p->token.kind == NUMBER) {
        Token lit = p->token; parser_lex(p);
        v = parser_node(p, EXP_NUMBER, lit.start, lit.end, NONE, (Token){0});
      } else {
        v = parser_name(p);
      }
      if (v != NONE) {
        if (cl != NONE) p->tree->nodes[cl].next = v; else cf = v;
        cl = v;
      }
      uint32_t cend = cl != NONE ? p->tree->nodes[cl].end : begin;
      uint32_t cond = parser_node(p, (ExpKind)SRC_TARGET_CONDITION, begin, cend, cf, (Token){0});
      if (cond != NONE) {
        if (last != NONE) p->tree->nodes[last].next = cond; else first = cond;
        last = cond;
      }
    } while (take(p, ",") && !p->tree->error);
    --p->bracket_depth;
    p->no_struct_literal = prev_no_struct;
    uint32_t end = p->token.end; expect(p, ")");
    left = parser_node(p, (ExpKind)SRC_TARGET, token.start, end, first, (Token){0});
    primary = true;
  } else if (is(p, "#syscall")) {
    parser_fail(p, token.start, "#syscall was removed: call sys.syscall0 to sys.syscall6 from std/os/linux/sys (or std/os/macos/sys), as in sys.syscall3(sys.Write, descriptor, &bytes[0], bytes.len)");
    return NONE;
  } else if (is(p, "#load")) {
    parser_lex(p); expect(p, "(");
    bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
    ++p->bracket_depth;
    uint32_t first = NONE;
    Token literal = p->token;
    if (literal.kind != STRING) parser_fail(p, literal.start, "expected string literal");
    else { parser_lex(p); first = parser_node(p, EXP_STRING, literal.start, literal.end, NONE, (Token){0}); }
    --p->bracket_depth;
    p->no_struct_literal = prev_no_struct;
    uint32_t end = p->token.end; expect(p, ")");
    left = parser_node(p, EXP_LOAD, token.start, end, first, (Token){0});
  } else if (is(p, "#asm")) {
    parser_lex(p); expect(p, "(");
    bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
    ++p->bracket_depth;
    uint32_t first = NONE, last = NONE;
    if (is(p, "{")) {
      /* #asm({ "line" "line" }, ...): one string per line, no separators. */
      Token open = p->token; parser_lex(p);
      uint32_t lines = NONE, last_line = NONE;
      while (p->token.kind == STRING && !p->tree->error) {
        Token literal = p->token; parser_lex(p);
        parser_append(p, &lines, &last_line, parser_node(p, EXP_STRING, literal.start, literal.end, NONE, (Token){0}));
      }
      if (lines == NONE) { parser_fail(p, p->token.start, "#asm({ ... }) holds one string per line"); return NONE; }
      uint32_t close = p->token.end; expect(p, "}");
      parser_append(p, &first, &last, parser_node(p, EXP_ARRAY, open.start, close, lines, (Token){0}));
    } else {
      Token literal = p->token;
      if (literal.kind != STRING) { parser_fail(p, literal.start, "#asm takes a string, or { \"line\" \"line\" }, then its operands"); return NONE; }
      parser_lex(p);
      parser_append(p, &first, &last, parser_node(p, EXP_STRING, literal.start, literal.end, NONE, (Token){0}));
    }
    while (take(p, ",") && !is(p, ")") && !p->tree->error) parser_append(p, &first, &last, parser_expression(p, 0));
    --p->bracket_depth;
    p->no_struct_literal = prev_no_struct;
    uint32_t end = p->token.end; expect(p, ")");
    left = parser_node(p, EXP_ASM, token.start, end, first, (Token){0});
  } else if (is(p, "#offset")) {
    parser_fail(p, token.start, "#offset was removed: index a pointer range with #slice(pointer, count)[i]");
    return NONE;
  } else if (is(p, "#slice")) {
    unsigned flags = 0;
    parser_lex(p); expect(p, "(");
    bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
    ++p->bracket_depth;
    uint32_t child = parser_expression(p, 0); expect(p, ",");
    uint32_t count = parser_expression(p, 0);
    --p->bracket_depth;
    p->no_struct_literal = prev_no_struct;
    uint32_t end = p->token.end; expect(p, ")");
    if (child != NONE && !p->tree->error) p->tree->nodes[child].next = count;
    left = mark(p, parser_node(p, EXP_POINTER_OP, token.start, end, child, (Token){0}), flags);
    primary = true;
  } else if (is(p, "#volatile_load") || is(p, "#volatile_store")) {
    /* #volatile_load(T, address) and #volatile_store(T, address, value) are
       the prelude's generic dyn_builtin_volatile_load<T>(address) and
       dyn_builtin_volatile_store<T>(address, value): calls with an explicit
       type, so a store's value is typed by T. */
    bool store = is(p, "#volatile_store");
    parser_lex(p); expect(p, "(");
    bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
    ++p->bracket_depth;
    uint32_t callee = parser_node(p, EXP_NAME, token.start, token.end, NONE, (Token){0});
    uint32_t width = parser_type(p);
    expect(p, ",");
    uint32_t address = parser_expression(p, 0);
    uint32_t value = NONE;
    if (store) {
      expect(p, ",");
      value = parser_expression(p, 0);
    }
    --p->bracket_depth;
    p->no_struct_literal = prev_no_struct;
    uint32_t end = p->token.end; expect(p, ")");
    if (p->tree->error || callee == NONE || width == NONE || address == NONE || (store && value == NONE)) return NONE;
    p->tree->nodes[address].next = value;
    p->tree->nodes[callee].next = width;
    uint32_t generic = mark(p, parser_node(p, EXP_GENERIC_TYPE, token.start, p->tree->nodes[width].end, callee, (Token){0}), EXP_PRIMARY);
    if (generic == NONE) return NONE;
    p->tree->nodes[generic].next = address;
    left = mark(p, parser_node(p, EXP_CALL, token.start, end, generic, (Token){0}), EXP_PRIMARY);
    primary = true;
  } else if (is(p, "#sqrt") || is(p, "#floor") || is(p, "#ceil") || is(p, "#trunc") || is(p, "#round") ||
             is(p, "#fma") || is(p, "#clz") || is(p, "#ctz") || is(p, "#popcnt") || is(p, "#simd")) {
    /* A math/SIMD builtin names a function of the compiler's prelude, so
       #sqrt(x) and #simd(.min, a, b) parse as calls. */
    parser_lex(p);
    if (!is(p, "(")) { parser_fail(p, p->token.start, "expected '(' after a math/SIMD builtin, as in #sqrt(x) or #simd(.min, a, b)"); return NONE; }
    left = parser_node(p, EXP_NAME, token.start, token.end, NONE, (Token){0});
    primary = true;
  } else if (is(p, "#simd_min")) {
    parser_fail(p, token.start, "#simd_min was replaced by #simd(.min, a, b)");
    return NONE;
  } else if (is(p, "#simd_max")) {
    parser_fail(p, token.start, "#simd_max was replaced by #simd(.max, a, b)");
    return NONE;
  } else if (is(p, "#simd_shuffle")) {
    parser_fail(p, token.start, "#simd_shuffle was replaced by #simd(.shuffle, a, b, i0, i1, i2, i3)");
    return NONE;
  } else if (is(p, "#simd_lookup")) {
    parser_fail(p, token.start, "#simd_lookup was replaced by #simd(.lookup, table, idx)");
    return NONE;
  } else if (is(p, "#simd_movemask")) {
    parser_fail(p, token.start, "#simd_movemask was replaced by #simd(.movemask, mask)");
    return NONE;
  } else if (is(p, "#simd_eq")) {
    parser_fail(p, token.start, "#simd_eq was replaced by #simd(.eq, a, b)");
    return NONE;
  } else if (is(p, "#simd_lt")) {
    parser_fail(p, token.start, "#simd_lt was replaced by #simd(.lt, a, b)");
    return NONE;
  } else if (is(p, "#simd_abs")) {
    parser_fail(p, token.start, "#simd_abs was removed: use core/simd (simd.abs_f32x4 / abs_f64x2 / abs_i32x4) instead");
    return NONE;
  } else if (is(p, "#simd_select")) {
    parser_fail(p, token.start, "#simd_select was removed: use core/simd (simd.select_*) or bitwise (a & mask) | (b & ~mask) instead");
    return NONE;
  } else if (is(p, "#simd_hadd")) {
    parser_fail(p, token.start, "#simd_hadd was removed: use core/simd (simd.sum_*) instead");
    return NONE;
  } else if (is(p, "#simd_hmin") || is(p, "#simd_hmax")) {
    parser_fail(p, token.start, "#simd_hmin/#simd_hmax were removed: use core/simd (simd.hmin_* / simd.hmax_*) instead");
    return NONE;
  } else if (is(p, "#simd_dot")) {
    parser_fail(p, token.start, "#simd_dot was removed: use core/simd (simd.dot_f32x4 / dot_f64x2) instead");
    return NONE;
  } else if (is(p, "#swap_delete")) {
    parser_fail(p, token.start, "#swap_delete was removed: use slice.swap_remove(&xs, index) from core/slice instead");
    return NONE;
  } else if (is(p, "#soa")) {
    parser_fail(p, token.start, "#soa was removed: use explicit parallel arrays in a struct instead");
    return NONE;
  } else if (is(p, "#simd_le")) {
    parser_fail(p, token.start, "#simd_le was removed: use #simd(.lt, a, b) | #simd(.eq, a, b) instead");
    return NONE;
  } else if (is(p, "#simd_gt")) {
    parser_fail(p, token.start, "#simd_gt was removed: use #simd(.lt, b, a) instead");
    return NONE;
  } else if (is(p, "#simd_ge")) {
    parser_fail(p, token.start, "#simd_ge was removed: use #simd(.lt, b, a) | #simd(.eq, b, a) instead");
    return NONE;
  } else if (is(p, "#simd_shuffle_bytes")) {
    parser_fail(p, token.start, "#simd_shuffle_bytes was removed: use #simd(.lookup, table, idx) instead");
    return NONE;
  } else if (is(p, "#len")) {
    parser_fail(p, token.start, "#len was removed: use xs.len instead");
    return NONE;
  } else if (is(p, "#init")) {
    parser_fail(p, token.start, "#init was removed: assign a fresh value instead (p.* = .{} or fresh: T; p.* = fresh)");
    return NONE;
  } else if (is(p, "#take")) {
    parser_lex(p); expect(p, "(");
    bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
    ++p->bracket_depth;
    uint32_t child = parser_expression(p, 0);
    --p->bracket_depth;
    p->no_struct_literal = prev_no_struct;
    uint32_t end = p->token.end;
    expect(p, ")"); left = parser_node(p, EXP_TAKE, token.start, end, child, (Token){0});
    primary = true;
  } else if (is(p, "#alloc") || is(p, "#try_alloc")) {
    bool is_try = is(p, "#try_alloc");
    parser_lex(p); expect(p, "(");
    bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
    ++p->bracket_depth;
    uint32_t first = type_or_expr(p);
    if (!p->tree->error && is(p, ",")) {
      parser_fail(p, p->token.start,
                  is_try ? "#try_alloc takes a single type T; use #try_alloc_many(T, count) to allocate a slice"
                         : "#alloc takes a single type T; use #alloc_many(T, count) to allocate a slice");
      --p->bracket_depth;
      p->no_struct_literal = prev_no_struct;
      return NONE;
    }
    --p->bracket_depth;
    p->no_struct_literal = prev_no_struct;
    uint32_t end = p->token.end;
    expect(p, ")"); left = parser_node(p, is_try ? EXP_TRY_ALLOC : EXP_ALLOC, token.start, end, first, (Token){0});
    primary = true;
  } else if (is(p, "#alloc_many") || is(p, "#try_alloc_many")) {
    bool is_try = is(p, "#try_alloc_many");
    parser_lex(p); expect(p, "(");
    bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
    ++p->bracket_depth;
    uint32_t elem = parser_type(p);
    expect(p, ",");
    uint32_t count = parser_expression(p, 0);
    --p->bracket_depth;
    p->no_struct_literal = prev_no_struct;
    uint32_t end = p->token.end;
    expect(p, ")");
    if (elem != NONE && !p->tree->error) p->tree->nodes[elem].next = count;
    left = parser_node(p, is_try ? EXP_TRY_ALLOC_MANY : EXP_ALLOC_MANY, token.start, end, elem, (Token){0});
    primary = true;
  } else if (is(p, "#tie")) {
    parser_fail(p, token.start, "#tie was removed: use #meta(mem.TieReturn), #meta(mem.TieTo{ owner: \"...\" }), or #meta(mem.TieGlobal) from core/mem on parameters instead");
    return NONE;
  } else if (is(p, "#race_sync")) {
    parser_fail(p, token.start, "#race_sync was removed: use atomic.race_sync() from core/sync/atomic instead");
    return NONE;
  } else if (is(p, "#clone")) {
    parser_fail(p, token.start, "#clone was removed: use mem.clone(val) (or mem.clone_array(&xs) / mem.clone_map(&m)) from core/mem instead");
    return NONE;
  } else if (is(p, "#clear")) {
    parser_lex(p); expect(p, "(");
    bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
    ++p->bracket_depth;
    uint32_t child = parser_expression(p, 0);
    --p->bracket_depth;
    p->no_struct_literal = prev_no_struct;
    uint32_t end = p->token.end;
    expect(p, ")"); left = parser_node(p, EXP_CLEAR, token.start, end, child, (Token){0});
  } else if (is(p, "#push") || is(p, "#delete") || is(p, "#remove") || is(p, "#reserve") || is(p, "#try_reserve") || is(p, "#get")) {
    ExpKind kind = is(p, "#push") ? EXP_PUSH : is(p, "#delete") ? EXP_DELETE : is(p, "#remove") ? EXP_REMOVE :
                   is(p, "#get") ? EXP_GET : is(p, "#try_reserve") ? EXP_TRY_RESERVE : EXP_RESERVE;
    parser_lex(p); expect(p, "(");
    bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
    ++p->bracket_depth;
    uint32_t a0 = parser_expression(p, 0); expect(p, ",");
    uint32_t a1 = parser_expression(p, 0);
    --p->bracket_depth;
    p->no_struct_literal = prev_no_struct;
    uint32_t end = p->token.end;
    expect(p, ")");
    if (a0 != NONE && !p->tree->error) p->tree->nodes[a0].next = a1;
    left = parser_node(p, kind, token.start, end, a0, (Token){0});
    if (kind == EXP_DELETE || kind == EXP_GET || kind == EXP_TRY_RESERVE) primary = true;
  } else if (is(p, "#pop")) {
    parser_lex(p); expect(p, "(");
    bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
    ++p->bracket_depth;
    uint32_t child = parser_expression(p, 0);
    --p->bracket_depth;
    p->no_struct_literal = prev_no_struct;
    uint32_t end = p->token.end;
    expect(p, ")");
    left = parser_node(p, EXP_POP, token.start, end, child, (Token){0});
    primary = true;
  } else if (is(p, "#set")) {
    parser_lex(p); expect(p, "(");
    bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
    ++p->bracket_depth;
    uint32_t a0 = parser_expression(p, 0); expect(p, ",");
    uint32_t a1 = parser_expression(p, 0); expect(p, ",");
    uint32_t a2 = parser_expression(p, 0);
    --p->bracket_depth;
    p->no_struct_literal = prev_no_struct;
    uint32_t end = p->token.end;
    expect(p, ")");
    if (a0 != NONE && !p->tree->error) p->tree->nodes[a0].next = a1;
    if (a1 != NONE && !p->tree->error) p->tree->nodes[a1].next = a2;
    left = parser_node(p, EXP_SET, token.start, end, a0, (Token){0});
    primary = true;
  } else if (is(p, "#upsert")) {
    parser_fail(p, token.start, "#upsert was removed: use #get(&m, key) and #set(&m, key, value) instead");
    return NONE;
  } else if (is(p, "#reverse")) {
    parser_fail(p, token.start, "#reverse was removed: write a condition loop, `i := items.len` then `for i > 0 { i -= 1; ... }`");
    return NONE;
  } else if (is(p, "#adopt")) {
    parser_fail(p, token.start, "#adopt was removed: use a struct-owned `mem: region` with `#take`, or `in out { mem.clone(...) }`");
    return NONE;
  } else {
    parser_fail(p, token.start, "expected expression");
    return NONE;
  }
  if (primary) mark(p, left, EXP_PRIMARY);
  return expression_tail(p, left, primary, minimum);
}
static uint32_t expression_tail(Parser *p, uint32_t left, bool primary, int minimum) {
  while (left != NONE && !p->tree->error) {
    if (p->token.newline && !p->bracket_depth) break;
    Token token = p->token;
    uint32_t start = p->tree->nodes[left].start;
    if (take(p, ".*")) {
      left = mark(p, parser_node(p, EXP_DEREF, start, token.end, left, token), EXP_PRIMARY); primary = true;
    } else if ((primary || p->tree->nodes[left].kind == EXP_STRING || p->tree->nodes[left].kind == EXP_ARRAY || p->tree->nodes[left].kind == EXP_STRUCT) && take(p, ".")) {
      if (is(p, "(") && p->token.start == token.end) {
        parser_fail(p, token.start, "'.(f)' / '.(v)' syntax was removed; use #field(x, f) or #variant(E, v)");
        break;
      } else {
        if (p->token.kind != NAME) { parser_fail(p, p->token.start, "expected field name"); break; }
        /* The name follows the dot directly: `a.b`, never `a. b` or `a.` then a newline. */
        if (p->token.start != token.end) { parser_fail(p, token.end, "write the field name right after '.': a.b"); break; }
        Token field = p->token; parser_lex(p);
        uint32_t name = parser_node(p, EXP_NAME, field.start, field.end, NONE, (Token){0});
        if (name == NONE) break;
        p->tree->nodes[left].next = name;
        left = mark(p, parser_node(p, EXP_FIELD, start, field.end, left, (Token){0}), EXP_PRIMARY);
        primary = true;
      }
    } else if (primary && is(p, "<") &&
               (p->tree->nodes[left].kind == EXP_NAME || p->tree->nodes[left].kind == EXP_FIELD) &&
               prescan_generic_args(p, p, false)) {
      /* Speculatively parse `<T, U>` type arguments when followed by `(`, `.`,
         or an expression terminator (so `a < b` and `f(a < b, c > d)` stay comparisons). */
      Parser saved = *p;
      uint32_t count = p->tree->count;
      parser_lex(p);
      ++p->bracket_depth;
      uint32_t last = left;
      bool parsed = false;
      while (!is(p, ">") && !(p->token.kind == PUNCT && p->token.start < p->length && p->text[p->token.start] == '>') && !p->tree->error) {
        uint32_t arg = parser_type(p);
        if (arg == NONE) break;
        p->tree->nodes[last].next = arg;
        last = arg;
        parsed = true;
        if (!take(p, ",")) break;
      }
      --p->bracket_depth;
      uint32_t gt_end = p->token.start + 1;
      bool closed = parsed && !p->tree->error && take_gt(p);
      bool follow = closed && (
        (is(p, "(") && p->token.start == gt_end) ||
        is(p, ".") || is(p, ",") || is(p, ")") || is(p, "]") || is(p, "}") ||
        is(p, "=>") || is(p, "==") || is(p, "!=") ||
        p->token.newline || p->token.kind == END);
      if (follow) {
        left = mark(p, parser_node(p, EXP_GENERIC_TYPE, start, gt_end, left, (Token){0}), EXP_PRIMARY);
        primary = true;
      } else {
        if (parser_resource_error(p)) break;
        *p = saved;
        p->tree->count = count;
        p->tree->error = NULL;
        p->tree->error_expected = NULL;
        p->tree->error_kind = EXP_OK;
        p->tree->error_offset = 0;
        p->tree->nodes[left].next = NONE;
        int level = precedence(p);
        if (!level || level < minimum) break;
        parser_lex(p); uint32_t right = parser_expression(p, level + 1);
        if (right == NONE) break;
        p->tree->nodes[left].next = right;
        left = parser_node(p, EXP_BINARY, start, p->tree->nodes[right].end, left, token); primary = false;
      }
    } else if (primary && take(p, "(")) {
      bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
      ++p->bracket_depth;
      uint32_t last = left;
      while (!is(p, ")") && !p->tree->error) {
        uint32_t arg;
        if (is(p, "*")) {
          Token star = p->token; parser_lex(p);
          uint32_t bound = parser_name(p);
          arg = bound == NONE ? NONE : parser_node(p, EXP_PREFIX, star.start, p->tree->nodes[bound].end, bound, star);
        } else {
          arg = parser_expression(p, 0);
        }
        if (arg == NONE) break;
        p->tree->nodes[last].next = arg; last = arg;
        if (!take(p, ",")) break;
      }
      --p->bracket_depth;
      p->no_struct_literal = prev_no_struct;
      uint32_t end = p->token.end; expect(p, ")");
      left = mark(p, parser_node(p, EXP_CALL, start, end, left, (Token){0}), EXP_PRIMARY);
    } else if ((primary || p->tree->nodes[left].kind == EXP_STRING || p->tree->nodes[left].kind == EXP_ARRAY || p->tree->nodes[left].kind == EXP_STRUCT) && take(p, "[")) {
      bool prev_no_struct = p->no_struct_literal; p->no_struct_literal = false;
      ++p->bracket_depth;
      uint32_t low = NONE, high = NONE;
      if (!is(p, "..")) low = parser_expression(p, 0);
      Token range_token = p->token;
      bool slice = take(p, "..");
      if (slice && !is(p, "]")) high = parser_expression(p, 0);
      --p->bracket_depth;
      p->no_struct_literal = prev_no_struct;
      uint32_t end = p->token.end; expect(p, "]");
      if (p->tree->error) break;
      /* Missing slice endpoints are represented by zero-width empty groups. */
      if (slice && low == NONE) low = parser_node(p, EXP_GROUP, token.end, token.end, NONE, (Token){0});
      if (slice && high == NONE) high = parser_node(p, EXP_GROUP, end - 1, end - 1, NONE, (Token){0});
      if (p->tree->error) break;
      p->tree->nodes[left].next = low;
      if (slice) p->tree->nodes[low].next = high;
      left = mark(p, parser_node(p, slice ? EXP_SLICE : EXP_INDEX, start, end, left, slice ? range_token : (Token){0}), EXP_PRIMARY);
    } else if (minimum <= 1 && take(p, "catch")) {
      uint32_t last = left;
      if (is(p, "{")) {
        uint32_t blk = parser_src_block(p);
        if (blk == NONE) break;
        p->tree->nodes[last].next = blk;
        left = parser_node(p, EXP_CATCH, start, p->tree->nodes[blk].end, left, token);
        primary = false;
      } else if (catch_is_ctrl_stmt(p)) {
        uint32_t sbegin = p->token.start;
        uint32_t stmt = parser_src_stmt(p);
        if (stmt == NONE) break;
        uint32_t blk = parser_node(p, (ExpKind)SRC_BLOCK, sbegin, p->tree->nodes[stmt].end, stmt, (Token){0});
        p->tree->nodes[last].next = blk;
        left = parser_node(p, EXP_CATCH, start, p->tree->nodes[blk].end, left, token);
        primary = false;
      } else if (!p->no_struct_literal && p->token.kind == NAME &&
                 !is(p, "true") && !is(p, "false") && !is(p, "nil") &&
                 parser_src_next_is(p, "{") && !catch_is_struct_literal(p)) {
        uint32_t err_name = parser_name(p);
        uint32_t blk = parser_src_block(p);
        if (err_name == NONE || blk == NONE) break;
        p->tree->nodes[last].next = err_name;
        p->tree->nodes[err_name].next = blk;
        left = parser_node(p, EXP_CATCH, start, p->tree->nodes[blk].end, left, token);
        primary = false;
      } else if (p->token.kind == NAME &&
                 !is(p, "true") && !is(p, "false") && !is(p, "nil") &&
                 catch_next_is_ctrl_stmt(p)) {
        uint32_t err_name = parser_name(p);
        uint32_t sbegin = p->token.start;
        uint32_t stmt = parser_src_stmt(p);
        if (err_name == NONE || stmt == NONE) break;
        uint32_t blk = parser_node(p, (ExpKind)SRC_BLOCK, sbegin, p->tree->nodes[stmt].end, stmt, (Token){0});
        p->tree->nodes[last].next = err_name;
        p->tree->nodes[err_name].next = blk;
        left = parser_node(p, EXP_CATCH, start, p->tree->nodes[blk].end, left, token);
        primary = false;
      } else {
        uint32_t fallback = parser_expression(p, 1);
        if (fallback == NONE) break;
        p->tree->nodes[last].next = fallback;
        left = parser_node(p, EXP_CATCH, start, p->tree->nodes[fallback].end, left, token);
        primary = false;
      }
    } else {
      int level = precedence(p);
      if (!level || level < minimum) break;
      parser_lex(p); uint32_t right = parser_expression(p, level + 1);
      if (right == NONE) break;
      p->tree->nodes[left].next = right;
      left = parser_node(p, EXP_BINARY, start, p->tree->nodes[right].end, left, token); primary = false;
    }
  }
  return left;
}
uint32_t parser_expression(Parser *p, int minimum) {
  if (p->tree->error) return NONE;
  if (++p->depth > parser_depth_limit(p)) { parser_fail(p, p->token.start, "expression nesting limit exceeded"); --p->depth; return NONE; }
  uint32_t result = parse(p, minimum); --p->depth; return result;
}
bool exp_parse_with_options(const char *source, size_t length, ExpTree *tree, const ExpOptions *options) {
  tree->count = 0; tree->root = NONE; tree->error = NULL; tree->error_expected = NULL; tree->error_kind = EXP_OK; tree->error_offset = 0;
  if (length > UINT32_MAX || (!source && length)) { tree->error = "invalid source or source too large"; tree->error_kind = EXP_LIMIT_ERROR; return false; }
  uint64_t work_remaining = options && options->max_work ? options->max_work : (uint64_t)length * 128 + 1024;
  Parser p = {.text = source, .length = (uint32_t)length, .tree = tree, .work_remaining = &work_remaining, .options = options};
  if (!charge(&p, length, 0)) return false;
  parser_lex(&p); uint32_t root = parser_expression(&p, 0);
  if (p.token.kind != END) parser_fail(&p, p.token.start, "unexpected trailing token");
  if (tree->error) return false;
  if (!parser_finish_tree(&p, root)) return false;
  tree->root = root; return true;
}
bool exp_parse(const char *source, size_t length, ExpTree *tree) {
  return exp_parse_with_options(source, length, tree, NULL);
}
void exp_free(ExpTree *tree) { free(tree->nodes); free(tree->errors); memset(tree, 0, sizeof(*tree)); }

/* Full-source parsing shares the bounded lexer and expression parser. */
