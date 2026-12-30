#ifndef DYN_PARSER_INTERNAL_H
#define DYN_PARSER_INTERNAL_H

#include "parser.h"
#include <stdlib.h>
#include <string.h>

#define NONE UINT32_MAX
#define MAX_DEPTH 1024
typedef enum { END, NAME, NUMBER, STRING, CHARACTER, PUNCT, BAD } TokenKind;
typedef struct { uint32_t start, end; TokenKind kind; bool newline; } Token;
typedef struct {
  const char *text;
  uint32_t length, offset, depth;
  uint32_t bracket_depth;
  bool no_struct_literal;
  bool in_case_pattern;
  uint64_t scan_next;
  uint64_t *work_remaining;
  const ExpOptions *options;
  Token token;
  ExpTree *tree;
} Parser;
enum {
  CC_SPACE = 1,
  CC_ALPHA = 2,
  CC_DIGIT = 4,
  CC_HEX = 8,
  CC_EQ_PREFIX = 16,
  CC_ESCAPE = 32,
  CC_PUNCT = 64,
};

extern const uint8_t parser_lex_cc[256];

static inline bool alpha(unsigned char c) { return (parser_lex_cc[c] & CC_ALPHA) != 0; }
static inline bool digit(unsigned char c) { return (parser_lex_cc[c] & CC_DIGIT) != 0; }
static inline bool alnum(unsigned char c) { return (parser_lex_cc[c] & (CC_ALPHA | CC_DIGIT)) != 0; }
static inline bool hex(unsigned char c) { return (parser_lex_cc[c] & CC_HEX) != 0; }
static inline bool space(unsigned char c) { return (parser_lex_cc[c] & CC_SPACE) != 0; }

void parser_fail(Parser *p, uint32_t offset, const char *message);
void parser_propagate_error(Parser *p, const ExpTree *from);
bool parser_charge_slow(Parser *p, uint64_t units, uint32_t offset);
bool parser_scan_byte(Parser *p, uint32_t offset);
uint32_t parser_depth_limit(Parser *p);
void parser_lex(Parser *p);
uint32_t parser_expect_gt(Parser *p);
uint32_t parser_node(Parser *p, ExpKind kind, uint32_t start, uint32_t end, uint32_t first, Token op);
uint32_t parser_expression(Parser *p, int minimum);
uint32_t parser_type(Parser *p);
uint32_t parser_return_type(Parser *p, bool stop_at_brace);
bool parser_primitive(Parser *p);
bool parser_fn_type_start(Parser *p);
bool parser_optional_type_start(Parser *p);
void parser_append(Parser *p, uint32_t *first, uint32_t *last, uint32_t child);
uint32_t parser_name(Parser *p);
uint32_t parser_type_body(Parser *p);
bool parser_resource_error(Parser *p);
void parser_region_parse_options(Parser *p, uint32_t *first, uint32_t *last, bool allow_buffer);

bool parser_finish_tree(Parser *p, uint32_t root);
uint32_t parser_src_block(Parser *p);
uint32_t parser_src_fn_literal(Parser *p);
uint32_t parser_src_if_expr(Parser *p);
uint32_t parser_src_case_expr(Parser *p);
uint32_t parser_src_stmt(Parser *p);
bool parser_src_is_fail_stmt(Parser *p);
bool parser_src_next_is(Parser *p, const char *word);
bool parser_src_packed(Parser *p);

static inline bool charge(Parser *p, uint64_t units, uint32_t offset) {
  if (!p->tree->error && (!p->options || !p->options->work)) {
    if (!p->work_remaining) return true;
    if (*p->work_remaining >= units) { *p->work_remaining -= units; return true; }
  }
  return parser_charge_slow(p, units, offset);
}
static inline bool at(Parser *p, uint32_t offset, const char *s) {
  if (offset > p->length) return false;
  const char *text = p->text + offset;
  uint32_t room = p->length - offset;
  for (uint32_t i = 0; s[i]; ++i)
    if (i == room || text[i] != s[i]) return false;
  return true;
}
static inline bool is(Parser *p, const char *s) {
  uint32_t start = p->token.start, end = p->token.end;
  size_t n = (size_t)(end - start);
  size_t slen = strlen(s);
  return n == slen && (n == 0 || memcmp(p->text + start, s, n) == 0);
}
static inline bool take(Parser *p, const char *s) {
  if (!is(p, s)) return false;
  parser_lex(p); return true;
}
static inline void expect(Parser *p, const char *s) {
  if (take(p, s) || p->tree->error) return;
  parser_fail(p, p->token.start, "unexpected token");
  p->tree->error_expected = s;
}
static inline uint32_t mark(Parser *p, uint32_t id, unsigned flags) {
  if (id != NONE) p->tree->nodes[id].flags |= flags;
  return id;
}

#endif
