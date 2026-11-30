/* dcf.h: DCF 0.1 reader and schema checker for C99, in one file.
   https://github.com/17robots/dcf
   Copyright (c) 2026 Matthew Dray. MIT License; the full text is at the end
   of this file.

   In exactly one C file, before including it:

     #define DCF_IMPLEMENTATION
     #include "dcf.h"

   Use:

     dcf_problem problem;
     dcf_document *document = NULL;
     if (dcf_parse(text, length, &document, &problem) != DCF_OK) {
       fprintf(stderr, "%u:%u: %s\n", problem.line, problem.column, problem.message);
     }
     const dcf_value *port = dcf_get(dcf_root(document), "port");
     uint64_t number = dcf_uint64(port);
     dcf_free(document);

   A schema is read with dcf_schema_parse. dcf_check checks a document
   against it; dcf_resolve checks and then adds each absent key's default to
   the document, so code reads defaults like any other value.

   Every value, key and string belongs to its document and lives until
   dcf_free. Strings are NUL-terminated and may also contain NUL bytes: use
   the length. Nothing here is thread-safe across one document while it is
   being resolved; reading is. */
#ifndef DCF_H
#define DCF_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DCF_VERSION "0.1.0"

typedef enum { DCF_MISSING, DCF_STRING, DCF_INTEGER, DCF_FLOAT, DCF_BOOL, DCF_LIST, DCF_TABLE } dcf_kind;

/* OK, or what failed: the text is not DCF (SYNTAX), the schema is wrong
   (SCHEMA), or the data breaks the schema (DATA). OUT_OF_MEMORY is malloc
   failing. */
typedef enum { DCF_OK, DCF_SYNTAX, DCF_SCHEMA, DCF_DATA, DCF_OUT_OF_MEMORY } dcf_status;

/* One value. Lists and tables chain children through first and next; table
   children carry their key. An integer is its magnitude and sign, exact from
   -2^63 through 2^64-1. text is a string's bytes, or a number's text without
   underscores. Lines and columns start at 1; columns count Unicode scalar
   values. */
typedef struct dcf_value {
  dcf_kind kind;
  const char *text;
  size_t length;
  uint64_t magnitude;
  int negative;
  double number;
  int boolean;
  size_t count;
  struct dcf_value *first, *last, *next;
  const char *key;
  size_t key_length;
  unsigned line, column, key_line, key_column;
} dcf_value;

/* Where and why the first error happened. path names the keys and list
   positions leading to it, such as routes[1].method; it is empty for syntax
   errors. Long paths and messages are cut short. */
typedef struct {
  unsigned line, column;
  char path[256];
  char message[256];
} dcf_problem;

typedef struct dcf_document dcf_document;
typedef struct dcf_schema dcf_schema;

dcf_status dcf_parse(const char *text, size_t length, dcf_document **document, dcf_problem *problem);
const dcf_value *dcf_root(const dcf_document *document);
void dcf_free(dcf_document *document);

/* Lookups return a missing value, never NULL, for absent keys, positions past
   the end and wrong kinds. */
const dcf_value *dcf_get(const dcf_value *table, const char *key);
const dcf_value *dcf_at(const dcf_value *list, size_t index);
size_t dcf_length(const dcf_value *value);
/* A string's bytes (length optional), or "" for anything else. */
const char *dcf_string(const dcf_value *value, size_t *length);
int dcf_bool(const dcf_value *value);
/* Zero when the value is not an integer or does not fit. */
int64_t dcf_int64(const dcf_value *value);
uint64_t dcf_uint64(const dcf_value *value);
/* A float, or an integer as a double; zero for anything else. */
double dcf_float64(const dcf_value *value);

dcf_status dcf_schema_parse(const char *text, size_t length, dcf_schema **schema, dcf_problem *problem);
void dcf_schema_free(dcf_schema *schema);
dcf_status dcf_check(const dcf_value *root, const dcf_schema *schema, dcf_problem *problem);
dcf_status dcf_resolve(dcf_document *document, const dcf_schema *schema, dcf_problem *problem);

#ifdef __cplusplus
}
#endif

#endif /* DCF_H */

#ifdef DCF_IMPLEMENTATION
#ifndef DCF_IMPLEMENTED
#define DCF_IMPLEMENTED

#include <math.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DCF_MAX_DEPTH 128

/* ------------------------------------------------------------ memory */

typedef struct dcf_block {
  struct dcf_block *next;
  size_t used, size;
  /* storage follows */
} dcf_block;

struct dcf_document {
  dcf_block *blocks;
  dcf_value *root;
};

static const dcf_value dcf_missing_value = {0};

static void *dcf_alloc(dcf_document *document, size_t size) {
  size = (size + 15) & ~(size_t)15;
  dcf_block *block = document->blocks;
  if (!block || block->size - block->used < size) {
    size_t capacity = size > 65536 ? size : 65536;
    block = (dcf_block *)malloc(sizeof(dcf_block) + 16 + capacity);
    if (!block) return NULL;
    block->size = capacity;
    block->used = 0;
    block->next = document->blocks;
    document->blocks = block;
  }
  char *base = (char *)(block + 1);
  base += (16 - ((uintptr_t)base & 15)) & 15;
  void *result = base + block->used;
  block->used += size;
  memset(result, 0, size);
  return result;
}

void dcf_free(dcf_document *document) {
  if (!document) return;
  dcf_block *block = document->blocks;
  while (block) {
    dcf_block *next = block->next;
    free(block);
    block = next;
  }
  free(document);
}

const dcf_value *dcf_root(const dcf_document *document) {
  return document && document->root ? document->root : &dcf_missing_value;
}

/* ------------------------------------------------------------ text helpers */

static size_t dcf_utf8_valid_prefix(const unsigned char *s, size_t n) {
  size_t i = 0;
  while (i < n) {
    unsigned char c = s[i];
    if (c < 0x80) { i++; continue; }
    size_t need;
    uint32_t cp;
    if (c >= 0xc2 && c <= 0xdf) { need = 1; cp = c & 0x1f; }
    else if (c >= 0xe0 && c <= 0xef) { need = 2; cp = c & 0x0f; }
    else if (c >= 0xf0 && c <= 0xf4) { need = 3; cp = c & 0x07; }
    else return i;
    for (size_t k = 1; k <= need; k++) {
      if (i + k >= n || (s[i + k] & 0xc0) != 0x80) return i;
      cp = (cp << 6) | (s[i + k] & 0x3f);
    }
    if ((need == 2 && (cp < 0x800 || (cp >= 0xd800 && cp <= 0xdfff))) || (need == 3 && (cp < 0x10000 || cp > 0x10ffff)))
      return i;
    i += need + 1;
  }
  return n;
}

static size_t dcf_codepoints(const char *s, size_t n) {
  size_t count = 0;
  for (size_t i = 0; i < n; i++)
    if (((unsigned char)s[i] & 0xc0) != 0x80) count++;
  return count;
}

static size_t dcf_utf8_encode(char *out, uint32_t cp) {
  if (cp < 0x80) { out[0] = (char)cp; return 1; }
  if (cp < 0x800) { out[0] = (char)(0xc0 | (cp >> 6)); out[1] = (char)(0x80 | (cp & 0x3f)); return 2; }
  if (cp < 0x10000) {
    out[0] = (char)(0xe0 | (cp >> 12)); out[1] = (char)(0x80 | ((cp >> 6) & 0x3f)); out[2] = (char)(0x80 | (cp & 0x3f));
    return 3;
  }
  out[0] = (char)(0xf0 | (cp >> 18)); out[1] = (char)(0x80 | ((cp >> 12) & 0x3f));
  out[2] = (char)(0x80 | ((cp >> 6) & 0x3f)); out[3] = (char)(0x80 | (cp & 0x3f));
  return 4;
}

static int dcf_key_equal(const dcf_value *v, const char *key, size_t length) {
  return v->key_length == length && memcmp(v->key, key, length) == 0;
}

/* ------------------------------------------------------------ lookups */

const dcf_value *dcf_get(const dcf_value *table, const char *key) {
  if (!table || table->kind != DCF_TABLE || !key) return &dcf_missing_value;
  size_t length = strlen(key);
  for (const dcf_value *child = table->first; child; child = child->next)
    if (dcf_key_equal(child, key, length)) return child;
  return &dcf_missing_value;
}

static const dcf_value *dcf_get_n(const dcf_value *table, const char *key, size_t length) {
  if (!table || table->kind != DCF_TABLE) return &dcf_missing_value;
  for (const dcf_value *child = table->first; child; child = child->next)
    if (dcf_key_equal(child, key, length)) return child;
  return &dcf_missing_value;
}

const dcf_value *dcf_at(const dcf_value *list, size_t index) {
  if (!list || list->kind != DCF_LIST) return &dcf_missing_value;
  for (const dcf_value *child = list->first; child; child = child->next, index--)
    if (index == 0) return child;
  return &dcf_missing_value;
}

size_t dcf_length(const dcf_value *value) {
  return value && (value->kind == DCF_LIST || value->kind == DCF_TABLE) ? value->count : 0;
}

const char *dcf_string(const dcf_value *value, size_t *length) {
  if (!value || value->kind != DCF_STRING) {
    if (length) *length = 0;
    return "";
  }
  if (length) *length = value->length;
  return value->text;
}

int dcf_bool(const dcf_value *value) { return value && value->kind == DCF_BOOL && value->boolean; }

int64_t dcf_int64(const dcf_value *value) {
  if (!value || value->kind != DCF_INTEGER) return 0;
  if (value->negative) {
    if (value->magnitude > (uint64_t)1 << 63) return 0;
    return (int64_t)(0 - value->magnitude);
  }
  if (value->magnitude > INT64_MAX) return 0;
  return (int64_t)value->magnitude;
}

uint64_t dcf_uint64(const dcf_value *value) {
  if (!value || value->kind != DCF_INTEGER || value->negative) return 0;
  return value->magnitude;
}

double dcf_float64(const dcf_value *value) {
  if (!value) return 0;
  if (value->kind == DCF_FLOAT) return value->number;
  if (value->kind == DCF_INTEGER) return value->negative ? -(double)value->magnitude : (double)value->magnitude;
  return 0;
}

/* ------------------------------------------------------------ parser */

typedef struct {
  dcf_document *document;
  const char *source;
  size_t length, at, line_start;
  unsigned line, depth;
  dcf_problem *problem;
  jmp_buf fail;
  dcf_status status;
} dcf_parser;

static unsigned dcf_column_at(const dcf_parser *p, size_t offset) {
  return (unsigned)dcf_codepoints(p->source + p->line_start, offset - p->line_start) + 1;
}

static void dcf_fail(dcf_parser *p, const char *format, ...) {
  if (p->problem) {
    p->problem->line = p->line;
    p->problem->column = dcf_column_at(p, p->at);
    p->problem->path[0] = 0;
    va_list args;
    va_start(args, format);
    vsnprintf(p->problem->message, sizeof(p->problem->message), format, args);
    va_end(args);
  }
  p->status = DCF_SYNTAX;
  longjmp(p->fail, 1);
}

static void *dcf_need(dcf_parser *p, size_t size) {
  void *memory = dcf_alloc(p->document, size);
  if (!memory) {
    p->status = DCF_OUT_OF_MEMORY;
    if (p->problem) {
      p->problem->line = p->line;
      p->problem->column = 1;
      p->problem->path[0] = 0;
      snprintf(p->problem->message, sizeof(p->problem->message), "out of memory");
    }
    longjmp(p->fail, 1);
  }
  return memory;
}

static dcf_value *dcf_node(dcf_parser *p, dcf_kind kind) {
  dcf_value *v = (dcf_value *)dcf_need(p, sizeof(dcf_value));
  v->kind = kind;
  v->line = p->line;
  v->column = dcf_column_at(p, p->at);
  v->text = "";
  return v;
}

static void dcf_link(dcf_value *parent, dcf_value *child) {
  if (parent->last) parent->last->next = child; else parent->first = child;
  parent->last = child;
  parent->count++;
}

static int dcf_ended(const dcf_parser *p) { return p->at >= p->length; }
static unsigned char dcf_peek(const dcf_parser *p) { return p->at < p->length ? (unsigned char)p->source[p->at] : 0; }
static unsigned char dcf_peek_at(const dcf_parser *p, size_t ahead) {
  return p->at + ahead < p->length ? (unsigned char)p->source[p->at + ahead] : 0;
}
static int dcf_control(unsigned char c) { return (c < 0x20 && c != '\t') || c == 0x7f; }
static int dcf_key_start(unsigned char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
static int dcf_key_byte(unsigned char c) { return dcf_key_start(c) || (c >= '0' && c <= '9'); }

static void dcf_skip_space(dcf_parser *p) {
  while (!dcf_ended(p)) {
    unsigned char c = dcf_peek(p);
    if (c == ' ' || c == '\t') { p->at++; continue; }
    if (c == '/' && dcf_peek_at(p, 1) == '/') {
      while (!dcf_ended(p) && dcf_peek(p) != '\n' && dcf_peek(p) != '\r') {
        if (dcf_control(dcf_peek(p))) dcf_fail(p, "control character in a comment");
        p->at++;
      }
      continue;
    }
    return;
  }
}

static int dcf_newline(dcf_parser *p) {
  if (dcf_peek(p) == '\r') {
    if (dcf_peek_at(p, 1) != '\n') dcf_fail(p, "carriage return without line feed");
    p->at++;
  }
  if (dcf_peek(p) != '\n') return 0;
  p->at++;
  p->line++;
  p->line_start = p->at;
  return 1;
}

static int dcf_skip_blank(dcf_parser *p) {
  int any = 0;
  for (;;) {
    dcf_skip_space(p);
    if (!dcf_newline(p)) return any;
    any = 1;
  }
}

static int dcf_separator(dcf_parser *p) {
  dcf_skip_space(p);
  int comma = 0;
  if (dcf_peek(p) == ',') { p->at++; comma = 1; }
  int lines = dcf_skip_blank(p);
  if (comma && dcf_peek(p) == ',') dcf_fail(p, "two commas in a row");
  return comma || lines;
}

static void dcf_enter(dcf_parser *p) {
  if (++p->depth > DCF_MAX_DEPTH) dcf_fail(p, "nesting is too deep");
}

static unsigned dcf_hex(unsigned char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return 16;
}

static size_t dcf_escape(dcf_parser *p, char *out, size_t length) {
  p->at++;
  unsigned char c = dcf_peek(p);
  char simple;
  switch (c) {
    case '"': simple = '"'; break;
    case '\\': simple = '\\'; break;
    case 'n': simple = '\n'; break;
    case 'r': simple = '\r'; break;
    case 't': simple = '\t'; break;
    case 'u': {
      if (dcf_peek_at(p, 1) != '{') dcf_fail(p, "expected \"{\" after \\u");
      p->at += 2;
      uint32_t cp = 0;
      int digits = 0;
      while (dcf_peek(p) != '}') {
        unsigned d = dcf_hex(dcf_peek(p));
        if (d == 16 || digits == 6) dcf_fail(p, "\\u{...} takes 1 to 6 hex digits");
        cp = cp * 16 + d;
        digits++;
        p->at++;
      }
      if (digits == 0) dcf_fail(p, "\\u{...} takes 1 to 6 hex digits");
      if ((cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff) dcf_fail(p, "\\u{...} must name a Unicode scalar value");
      p->at++;
      return length + dcf_utf8_encode(out + length, cp);
    }
    default: dcf_fail(p, "unknown escape"); return length;
  }
  out[length] = simple;
  p->at++;
  return length + 1;
}

static const char *dcf_quoted(dcf_parser *p, size_t *out_length) {
  p->at++;
  size_t end = p->at;
  while (end < p->length && p->source[end] != '"' && p->source[end] != '\n' && p->source[end] != '\r') {
    if (p->source[end] == '\\') end++;
    end++;
  }
  char *out = (char *)dcf_need(p, end - p->at + 5);
  size_t length = 0;
  for (;;) {
    unsigned char c = dcf_peek(p);
    if (dcf_ended(p) || c == '\n' || c == '\r') dcf_fail(p, "unterminated string");
    if (c == '"') {
      p->at++;
      out[length] = 0;
      *out_length = length;
      return out;
    }
    if (c == '\\') { length = dcf_escape(p, out, length); continue; }
    if (dcf_control(c)) dcf_fail(p, "control character in a string: escape it");
    out[length++] = (char)c;
    p->at++;
  }
}

static dcf_value *dcf_block_string(dcf_parser *p) {
  dcf_value *v = dcf_node(p, DCF_STRING);
  size_t open_at = p->at, open_line_start = p->line_start;
  unsigned open_line = p->line;
  p->at += 3;
  while (dcf_peek(p) == ' ' || dcf_peek(p) == '\t') p->at++;
  if (!dcf_newline(p)) dcf_fail(p, "a \"\"\" block starts at the end of a line");
  size_t first_start = p->at, scan = p->at, closing = 0, indent_length = 0;
  const char *indent = "";
  int found = 0;
  while (scan < p->length) {
    size_t end = scan;
    while (end < p->length && p->source[end] != '\n') end++;
    size_t content_end = end;
    if (content_end > scan && p->source[content_end - 1] == '\r') content_end--;
    size_t white = scan;
    while (white < content_end && (p->source[white] == ' ' || p->source[white] == '\t')) white++;
    if (content_end - white == 3 && memcmp(p->source + white, "\"\"\"", 3) == 0) {
      indent = p->source + scan;
      indent_length = white - scan;
      closing = scan;
      found = 1;
      break;
    }
    scan = end + 1;
  }
  if (!found) {
    p->at = open_at;
    p->line = open_line;
    p->line_start = open_line_start;
    dcf_fail(p, "unterminated \"\"\" block");
  }
  char *out = (char *)dcf_need(p, closing - first_start + 5);
  size_t length = 0;
  int first = 1;
  while (p->at < closing) {
    if (!first) out[length++] = '\n';
    first = 0;
    size_t line_begin = p->at;
    int stripped = 0;
    if (closing - p->at >= indent_length && memcmp(p->source + p->at, indent, indent_length) == 0) {
      p->at += indent_length;
      stripped = 1;
    }
    while (!dcf_ended(p) && dcf_peek(p) != '\n' && dcf_peek(p) != '\r') {
      unsigned char c = dcf_peek(p);
      if (!stripped && c != ' ' && c != '\t') {
        p->at = line_begin;
        dcf_fail(p, "a block line must start with the closing line's indent");
      }
      if (c == '\\') { length = dcf_escape(p, out, length); continue; }
      if (dcf_control(c)) dcf_fail(p, "control character in a string: escape it");
      if (stripped) out[length++] = (char)c;
      p->at++;
    }
    dcf_newline(p);
  }
  p->at = closing + indent_length + 3;
  out[length] = 0;
  v->text = out;
  v->length = length;
  return v;
}

static size_t dcf_digits(dcf_parser *p, unsigned base, char *clean, size_t *length) {
  size_t count = 0;
  for (;;) {
    unsigned char c = dcf_peek(p);
    unsigned d = dcf_hex(c);
    if (d < base) {
      clean[(*length)++] = (char)c;
      count++;
      p->at++;
      continue;
    }
    if (c == '_') {
      if (count == 0 || dcf_hex(dcf_peek_at(p, 1)) >= base) dcf_fail(p, "\"_\" must stand between two digits");
      p->at++;
      continue;
    }
    return count;
  }
}

static void dcf_integer_text(dcf_parser *p, dcf_value *v) {
  char digits[24];
  int n = snprintf(digits, sizeof(digits), "%s%llu", v->negative ? "-" : "", (unsigned long long)v->magnitude);
  char *text = (char *)dcf_need(p, (size_t)n + 1);
  memcpy(text, digits, (size_t)n + 1);
  v->text = text;
  v->length = (size_t)n;
}

static dcf_value *dcf_finish_integer(dcf_parser *p, dcf_value *v, uint64_t magnitude, size_t start) {
  if (dcf_key_byte(dcf_peek(p)) || dcf_peek(p) == '.') dcf_fail(p, "unexpected character in a number");
  if (v->negative && magnitude > (uint64_t)1 << 63) {
    p->at = start;
    dcf_fail(p, "integer is out of range");
  }
  v->magnitude = magnitude;
  if (v->negative && magnitude == 0) v->negative = 0;
  dcf_integer_text(p, v);
  return v;
}

static dcf_value *dcf_number(dcf_parser *p) {
  dcf_value *v = dcf_node(p, DCF_INTEGER);
  size_t start = p->at, end = p->at;
  while (end < p->length && (dcf_key_byte((unsigned char)p->source[end]) || p->source[end] == '.' ||
                             p->source[end] == '-' || p->source[end] == '+'))
    end++;
  char *clean = (char *)dcf_need(p, end - start + 2);
  size_t length = 0;
  if (dcf_peek(p) == '-') {
    v->negative = 1;
    clean[length++] = '-';
    p->at++;
  }
  if (dcf_peek(p) == '0' && (dcf_peek_at(p, 1) == 'x' || dcf_peek_at(p, 1) == 'o' || dcf_peek_at(p, 1) == 'b')) {
    unsigned char prefix = dcf_peek_at(p, 1);
    unsigned base = prefix == 'x' ? 16 : prefix == 'o' ? 8 : 2;
    p->at += 2;
    size_t digits_start = length;
    if (dcf_digits(p, base, clean, &length) == 0) dcf_fail(p, "expected digits after the prefix");
    uint64_t magnitude = 0;
    for (size_t i = digits_start; i < length; i++) {
      uint64_t d = dcf_hex((unsigned char)clean[i]);
      if (magnitude > (UINT64_MAX - d) / base) {
        p->at = start;
        dcf_fail(p, "integer is out of range");
      }
      magnitude = magnitude * base + d;
    }
    return dcf_finish_integer(p, v, magnitude, start);
  }
  size_t integer_start = p->at;
  if (dcf_digits(p, 10, clean, &length) == 0) dcf_fail(p, "expected a digit");
  if (p->source[integer_start] == '0' && p->at - integer_start > 1) {
    p->at = integer_start;
    dcf_fail(p, "a number cannot start with 0");
  }
  int is_float = 0;
  if (dcf_peek(p) == '.') {
    is_float = 1;
    clean[length++] = '.';
    p->at++;
    if (dcf_digits(p, 10, clean, &length) == 0) dcf_fail(p, "expected a digit after \".\"");
  }
  if (dcf_peek(p) == 'e' || dcf_peek(p) == 'E') {
    is_float = 1;
    clean[length++] = 'e';
    p->at++;
    if (dcf_peek(p) == '+' || dcf_peek(p) == '-') { clean[length++] = (char)dcf_peek(p); p->at++; }
    if (dcf_digits(p, 10, clean, &length) == 0) dcf_fail(p, "expected a digit in the exponent");
  }
  if (dcf_key_byte(dcf_peek(p)) || dcf_peek(p) == '.') dcf_fail(p, "unexpected character in a number");
  clean[length] = 0;
  if (is_float) {
    v->kind = DCF_FLOAT;
    v->negative = 0;
    v->text = clean;
    v->length = length;
    v->number = strtod(clean, NULL);
    if (isinf(v->number) || isnan(v->number)) {
      p->at = start;
      dcf_fail(p, "float is out of range");
    }
    return v;
  }
  uint64_t magnitude = 0;
  for (size_t i = v->negative ? 1 : 0; i < length; i++) {
    uint64_t d = (uint64_t)(clean[i] - '0');
    if (magnitude > (UINT64_MAX - d) / 10) {
      p->at = start;
      dcf_fail(p, "integer is out of range");
    }
    magnitude = magnitude * 10 + d;
  }
  return dcf_finish_integer(p, v, magnitude, start);
}

static void dcf_members(dcf_parser *p, dcf_value *table, unsigned char closing);
static dcf_value *dcf_parse_value(dcf_parser *p);

static dcf_value *dcf_list(dcf_parser *p) {
  dcf_value *v = dcf_node(p, DCF_LIST);
  p->at++;
  dcf_enter(p);
  dcf_skip_blank(p);
  for (;;) {
    if (dcf_ended(p)) dcf_fail(p, "expected \"]\" to close the list");
    if (dcf_peek(p) == ']') {
      p->at++;
      p->depth--;
      return v;
    }
    if (dcf_peek(p) == ',') dcf_fail(p, "expected a value");
    dcf_link(v, dcf_parse_value(p));
    int separated = dcf_separator(p);
    if (dcf_ended(p) || dcf_peek(p) == ']') continue;
    if (!separated) dcf_fail(p, "expected a new line or \",\" after the item");
  }
}

static dcf_value *dcf_parse_value(dcf_parser *p) {
  unsigned char c = dcf_peek(p);
  if (c == '"') {
    if (dcf_peek_at(p, 1) == '"' && dcf_peek_at(p, 2) == '"') return dcf_block_string(p);
    dcf_value *v = dcf_node(p, DCF_STRING);
    v->text = dcf_quoted(p, &v->length);
    return v;
  }
  if (c == '`') {
    dcf_value *v = dcf_node(p, DCF_STRING);
    p->at++;
    size_t start = p->at;
    while (dcf_peek(p) != '`') {
      if (dcf_ended(p) || dcf_peek(p) == '\n' || dcf_peek(p) == '\r') dcf_fail(p, "unterminated raw string");
      if (dcf_control(dcf_peek(p))) dcf_fail(p, "control character in a raw string");
      p->at++;
    }
    char *text = (char *)dcf_need(p, p->at - start + 1);
    memcpy(text, p->source + start, p->at - start);
    text[p->at - start] = 0;
    v->text = text;
    v->length = p->at - start;
    p->at++;
    return v;
  }
  if (c == '[') return dcf_list(p);
  if (c == '{') {
    dcf_value *v = dcf_node(p, DCF_TABLE);
    p->at++;
    dcf_enter(p);
    dcf_members(p, v, '}');
    p->depth--;
    return v;
  }
  if (c == '-' || (c >= '0' && c <= '9')) return dcf_number(p);
  if (dcf_key_start(c)) {
    dcf_value *v = dcf_node(p, DCF_BOOL);
    size_t start = p->at;
    while (dcf_key_byte(dcf_peek(p))) p->at++;
    size_t n = p->at - start;
    if (n == 4 && memcmp(p->source + start, "true", 4) == 0) { v->boolean = 1; return v; }
    if (n == 5 && memcmp(p->source + start, "false", 5) == 0) return v;
    p->at = start;
    dcf_fail(p, "bare word \"%.*s\": strings need quotes", (int)(n > 64 ? 64 : n), p->source + start);
  }
  dcf_fail(p, "expected a value");
  return NULL;
}

static void dcf_member(dcf_parser *p, dcf_value *table) {
  unsigned key_line = p->line, key_column = dcf_column_at(p, p->at);
  const char *key = NULL;
  size_t key_length = 0;
  if (dcf_peek(p) == '"') {
    key = dcf_quoted(p, &key_length);
    if (key_length == 0) dcf_fail(p, "a quoted key cannot be empty");
  } else if (dcf_key_start(dcf_peek(p))) {
    size_t start = p->at;
    while (dcf_key_byte(dcf_peek(p))) p->at++;
    char *copy = (char *)dcf_need(p, p->at - start + 1);
    memcpy(copy, p->source + start, p->at - start);
    copy[p->at - start] = 0;
    key = copy;
    key_length = p->at - start;
  } else {
    dcf_fail(p, "expected a key");
  }
  if (dcf_get_n(table, key, key_length)->kind != DCF_MISSING) {
    p->line = key_line;
    if (p->problem) {
      p->problem->line = key_line;
      p->problem->column = key_column;
      p->problem->path[0] = 0;
      snprintf(p->problem->message, sizeof(p->problem->message), "key \"%.*s\" appears twice",
               (int)(key_length > 64 ? 64 : key_length), key);
    }
    p->status = DCF_SYNTAX;
    longjmp(p->fail, 1);
  }
  dcf_skip_space(p);
  dcf_value *v = NULL;
  if (dcf_peek(p) == '=') {
    p->at++;
    dcf_skip_space(p);
    if (dcf_peek(p) == '{') dcf_fail(p, "a table member is written key { ... }, without \"=\"");
    v = dcf_parse_value(p);
  } else if (dcf_peek(p) == '{') {
    v = dcf_node(p, DCF_TABLE);
    p->at++;
    dcf_enter(p);
    dcf_members(p, v, '}');
    p->depth--;
  } else {
    dcf_fail(p, "expected \"=\" or \"{\" after the key");
  }
  v->key = key;
  v->key_length = key_length;
  v->key_line = key_line;
  v->key_column = key_column;
  dcf_link(table, v);
}

static void dcf_members(dcf_parser *p, dcf_value *table, unsigned char closing) {
  dcf_skip_blank(p);
  for (;;) {
    if (dcf_ended(p)) {
      if (closing == 0) return;
      dcf_fail(p, "expected \"}\" to close the table");
    }
    if (closing != 0 && dcf_peek(p) == closing) { p->at++; return; }
    if (dcf_peek(p) == ',') dcf_fail(p, "expected a key");
    dcf_member(p, table);
    int separated = dcf_separator(p);
    if (dcf_ended(p) || (closing != 0 && dcf_peek(p) == closing)) continue;
    if (!separated) dcf_fail(p, "expected a new line or \",\" after the member");
  }
}

dcf_status dcf_parse(const char *text, size_t length, dcf_document **out, dcf_problem *problem) {
  *out = NULL;
  dcf_document *document = (dcf_document *)calloc(1, sizeof(dcf_document));
  if (!document) return DCF_OUT_OF_MEMORY;
  dcf_parser p;
  memset(&p, 0, sizeof(p));
  p.document = document;
  p.source = text;
  p.length = length;
  p.line = 1;
  p.problem = problem;
  if (setjmp(p.fail)) {
    dcf_free(document);
    return p.status;
  }
  size_t valid = dcf_utf8_valid_prefix((const unsigned char *)text, length);
  if (valid < length) {
    for (size_t i = 0; i < valid; i++)
      if (text[i] == '\n') { p.line++; p.line_start = i + 1; }
    p.at = valid;
    dcf_fail(&p, "the text is not valid UTF-8");
  }
  if (length >= 3 && memcmp(text, "\xef\xbb\xbf", 3) == 0) p.at = p.line_start = 3;
  document->root = dcf_node(&p, DCF_TABLE);
  dcf_members(&p, document->root, 0);
  *out = document;
  return DCF_OK;
}

/* ------------------------------------------------------------ schemas */

typedef enum {
  DCF_T_STRING, DCF_T_BOOL, DCF_T_I8, DCF_T_I16, DCF_T_I32, DCF_T_I64, DCF_T_U8, DCF_T_U16, DCF_T_U32, DCF_T_U64,
  DCF_T_F32, DCF_T_F64, DCF_T_LIST, DCF_T_TABLE, DCF_T_MAP
} dcf_type;

static const char *const dcf_type_names[] = {"string", "bool", "i8", "i16", "i32", "i64", "u8", "u16",
                                             "u32", "u64", "f32", "f64", "list", "table", "map"};

typedef struct dcf_rule {
  const char *name;
  size_t name_length;
  dcf_type type;
  int required;
  const dcf_value *def, *min, *max, *one_of;
  struct dcf_rule *fields, *next, *item, *value;
  unsigned line, column;
} dcf_rule;

struct dcf_schema {
  dcf_document *document;
  dcf_rule root;
};

typedef struct {
  const char *key;
  size_t key_length, index;
  int is_index;
} dcf_segment;

typedef struct {
  dcf_document *document;
  dcf_problem *problem;
  dcf_segment path[DCF_MAX_DEPTH];
  size_t depth;
  dcf_status status;
  jmp_buf fail;
} dcf_checker;

static void dcf_push(dcf_checker *c, const char *key, size_t key_length, size_t index, int is_index) {
  if (c->depth < DCF_MAX_DEPTH) c->path[c->depth] = (dcf_segment){key, key_length, index, is_index};
  c->depth++;
}

static void dcf_pop(dcf_checker *c) { c->depth--; }

static void dcf_complain(dcf_checker *c, unsigned line, unsigned column, const char *format, ...) {
  if (c->problem) {
    c->problem->line = line ? line : 1;
    c->problem->column = line ? column : 1;
    size_t used = 0, size = sizeof(c->problem->path);
    c->problem->path[0] = 0;
    size_t count = c->depth < DCF_MAX_DEPTH ? c->depth : DCF_MAX_DEPTH;
    for (size_t i = 0; i < count && used < size; i++) {
      const dcf_segment *s = &c->path[i];
      int n = s->is_index ? snprintf(c->problem->path + used, size - used, "[%zu]", s->index)
                          : snprintf(c->problem->path + used, size - used, "%s%.*s", i ? "." : "", (int)s->key_length,
                                     s->key);
      if (n < 0) break;
      used += (size_t)n;
    }
    va_list args;
    va_start(args, format);
    vsnprintf(c->problem->message, sizeof(c->problem->message), format, args);
    va_end(args);
  }
  longjmp(c->fail, 1);
}

static int dcf_compare(const dcf_value *a, const dcf_value *b) {
  if (a->kind == DCF_INTEGER && b->kind == DCF_INTEGER) {
    if (a->negative != b->negative) return a->negative ? -1 : 1;
    int order = a->magnitude < b->magnitude ? -1 : a->magnitude > b->magnitude ? 1 : 0;
    return a->negative ? -order : order;
  }
  double x = dcf_float64(a), y = dcf_float64(b);
  return x < y ? -1 : x > y ? 1 : 0;
}

static int dcf_same(const dcf_value *a, const dcf_value *b) {
  if (a->kind == DCF_STRING || b->kind == DCF_STRING)
    return a->kind == b->kind && a->length == b->length && memcmp(a->text, b->text, a->length) == 0;
  if (a->kind == DCF_BOOL || b->kind == DCF_BOOL) return a->kind == b->kind && a->boolean == b->boolean;
  return dcf_compare(a, b) == 0;
}

static int dcf_integer_type(dcf_type t) { return t >= DCF_T_I8 && t <= DCF_T_U64; }

static int dcf_fits(const dcf_value *v, dcf_type t) {
  static const unsigned bits[] = {0, 0, 8, 16, 32, 64, 8, 16, 32, 64};
  unsigned b = bits[t];
  if (t >= DCF_T_U8) {
    if (v->negative) return 0;
    return b == 64 || v->magnitude < ((uint64_t)1 << b);
  }
  uint64_t limit = (uint64_t)1 << (b - 1);
  return v->negative ? v->magnitude <= limit : v->magnitude < limit;
}

static const char *dcf_kind_name(dcf_kind k) {
  static const char *const names[] = {"nothing", "a string", "an integer", "a float", "a bool", "a list", "a table"};
  return names[k];
}

static void dcf_limits(dcf_checker *c, const dcf_value *v, const dcf_rule *r, const dcf_value *amount, const char *what) {
  if (r->min && dcf_compare(amount, r->min) < 0)
    dcf_complain(c, v->line, v->column, "%s is below the minimum %s", what, r->min->text);
  if (r->max && dcf_compare(amount, r->max) > 0)
    dcf_complain(c, v->line, v->column, "%s is above the maximum %s", what, r->max->text);
}

static void dcf_check_value(dcf_checker *c, const dcf_value *v, const dcf_rule *r);

static dcf_rule *dcf_find_rule(const dcf_rule *r, const char *key, size_t length) {
  for (dcf_rule *f = r->fields; f; f = f->next)
    if (f->name_length == length && memcmp(f->name, key, length) == 0) return f;
  return NULL;
}

static void dcf_check_table(dcf_checker *c, const dcf_value *table, const dcf_rule *r) {
  for (const dcf_value *m = table->first; m; m = m->next) {
    dcf_rule *f = dcf_find_rule(r, m->key, m->key_length);
    dcf_push(c, m->key, m->key_length, 0, 0);
    if (!f) dcf_complain(c, m->key_line, m->key_column, "no rule for key \"%.*s\"", (int)m->key_length, m->key);
    dcf_check_value(c, m, f);
    dcf_pop(c);
  }
  for (const dcf_rule *f = r->fields; f; f = f->next)
    if (f->required && dcf_get_n(table, f->name, f->name_length)->kind == DCF_MISSING)
      dcf_complain(c, table->line, table->column, "missing required key \"%.*s\"", (int)f->name_length, f->name);
}

static void dcf_mismatch(dcf_checker *c, const dcf_value *v, const dcf_rule *r) {
  dcf_complain(c, v->line, v->column, "expected %s, found %s", dcf_type_names[r->type], dcf_kind_name(v->kind));
}

static void dcf_check_value(dcf_checker *c, const dcf_value *v, const dcf_rule *r) {
  dcf_value amount = {0};
  amount.kind = DCF_INTEGER;
  switch (r->type) {
    case DCF_T_STRING:
      if (v->kind != DCF_STRING) dcf_mismatch(c, v, r);
      amount.magnitude = dcf_codepoints(v->text, v->length);
      dcf_limits(c, v, r, &amount, "the length");
      break;
    case DCF_T_BOOL:
      if (v->kind != DCF_BOOL) dcf_mismatch(c, v, r);
      break;
    case DCF_T_F32:
    case DCF_T_F64:
      if (v->kind != DCF_INTEGER && v->kind != DCF_FLOAT) dcf_mismatch(c, v, r);
      if (r->type == DCF_T_F32 && isinf((float)dcf_float64(v)))
        dcf_complain(c, v->line, v->column, "the value is out of range for f32");
      dcf_limits(c, v, r, v, "the value");
      break;
    case DCF_T_LIST: {
      if (v->kind != DCF_LIST) dcf_mismatch(c, v, r);
      amount.magnitude = v->count;
      dcf_limits(c, v, r, &amount, "the item count");
      size_t index = 0;
      if (r->item)
        for (const dcf_value *item = v->first; item; item = item->next, index++) {
          dcf_push(c, "", 0, index, 1);
          dcf_check_value(c, item, r->item);
          dcf_pop(c);
        }
      break;
    }
    case DCF_T_TABLE:
      if (v->kind != DCF_TABLE) dcf_mismatch(c, v, r);
      dcf_check_table(c, v, r);
      break;
    case DCF_T_MAP:
      if (v->kind != DCF_TABLE) dcf_mismatch(c, v, r);
      amount.magnitude = v->count;
      dcf_limits(c, v, r, &amount, "the member count");
      if (r->value)
        for (const dcf_value *m = v->first; m; m = m->next) {
          dcf_push(c, m->key, m->key_length, 0, 0);
          dcf_check_value(c, m, r->value);
          dcf_pop(c);
        }
      break;
    default:
      if (v->kind != DCF_INTEGER) dcf_mismatch(c, v, r);
      if (!dcf_fits(v, r->type))
        dcf_complain(c, v->line, v->column, "%s is out of range for %s", v->text, dcf_type_names[r->type]);
      dcf_limits(c, v, r, v, "the value");
      break;
  }
  if (r->one_of) {
    for (const dcf_value *choice = r->one_of->first; choice; choice = choice->next)
      if (dcf_same(v, choice)) return;
    char allowed[200];
    size_t used = 0;
    allowed[0] = 0;
    for (const dcf_value *choice = r->one_of->first; choice && used < sizeof(allowed); choice = choice->next) {
      int n = snprintf(allowed + used, sizeof(allowed) - used, choice->kind == DCF_STRING ? "%s\"%s\"" : "%s%s",
                       used ? ", " : "", choice->text);
      if (n < 0) break;
      used += (size_t)n;
    }
    dcf_complain(c, v->line, v->column, "expected one of %s", allowed);
  }
}

static int dcf_key_is(const dcf_value *v, const char *key) { return dcf_key_equal(v, key, strlen(key)); }

static dcf_rule *dcf_build_rule(dcf_checker *c, const dcf_value *definition);

static dcf_rule *dcf_build_fields(dcf_checker *c, const dcf_value *table) {
  dcf_rule *first = NULL, *last = NULL;
  for (const dcf_value *m = table->first; m; m = m->next) {
    dcf_push(c, m->key, m->key_length, 0, 0);
    dcf_rule *r = dcf_build_rule(c, m);
    dcf_pop(c);
    if (last) last->next = r; else first = r;
    last = r;
  }
  return first;
}

static void dcf_expect(dcf_checker *c, const dcf_value *v, dcf_kind kind, const char *message) {
  if (v->kind != kind) dcf_complain(c, v->line, v->column, "%s", message);
}

static dcf_rule *dcf_build_rule(dcf_checker *c, const dcf_value *d) {
  if (d->kind != DCF_TABLE) dcf_complain(c, d->line, d->column, "a rule is a table: name { type = \"...\" }");
  dcf_rule *r = (dcf_rule *)dcf_alloc(c->document, sizeof(dcf_rule));
  if (!r) { c->status = DCF_OUT_OF_MEMORY; dcf_complain(c, 1, 1, "out of memory"); }
  r->name = d->key;
  r->name_length = d->key_length;
  r->line = d->key_line;
  r->column = d->key_column;
  const dcf_value *type = dcf_get(d, "type");
  if (type->kind == DCF_MISSING) dcf_complain(c, d->line, d->column, "the rule has no type");
  dcf_expect(c, type, DCF_STRING, "type is a string, such as \"u16\"");
  static const struct { const char *name; dcf_type type; } aliases[] = {
    {"string", DCF_T_STRING}, {"bool", DCF_T_BOOL}, {"int", DCF_T_I64}, {"i64", DCF_T_I64}, {"isize", DCF_T_I64},
    {"i8", DCF_T_I8}, {"i16", DCF_T_I16}, {"i32", DCF_T_I32}, {"u8", DCF_T_U8}, {"u16", DCF_T_U16},
    {"u32", DCF_T_U32}, {"u64", DCF_T_U64}, {"usize", DCF_T_U64}, {"float", DCF_T_F64}, {"f64", DCF_T_F64},
    {"f32", DCF_T_F32}, {"list", DCF_T_LIST}, {"table", DCF_T_TABLE}, {"map", DCF_T_MAP}};
  int found = 0;
  for (size_t i = 0; i < sizeof(aliases) / sizeof(aliases[0]); i++)
    if (strlen(aliases[i].name) == type->length && memcmp(aliases[i].name, type->text, type->length) == 0) {
      r->type = aliases[i].type;
      found = 1;
    }
  if (!found) dcf_complain(c, type->line, type->column, "unknown type \"%s\"", type->text);
  for (const dcf_value *s = d->first; s; s = s->next) {
    if (dcf_key_is(s, "type")) {
    } else if (dcf_key_is(s, "doc")) {
      dcf_expect(c, s, DCF_STRING, "doc is a string");
    } else if (dcf_key_is(s, "required")) {
      dcf_expect(c, s, DCF_BOOL, "required is true or false");
      r->required = s->boolean;
    } else if (dcf_key_is(s, "default")) {
      r->def = s;
    } else if (dcf_key_is(s, "min") || dcf_key_is(s, "max")) {
      if (s->kind != DCF_INTEGER && s->kind != DCF_FLOAT)
        dcf_complain(c, s->line, s->column, "%s is a number", s->key);
      if (r->type == DCF_T_BOOL || r->type == DCF_T_TABLE)
        dcf_complain(c, s->key_line, s->key_column, "%s does not apply to %s", s->key, dcf_type_names[r->type]);
      if (dcf_key_is(s, "min")) r->min = s; else r->max = s;
    } else if (dcf_key_is(s, "one_of")) {
      dcf_expect(c, s, DCF_LIST, "one_of is a list");
      if (r->type != DCF_T_STRING && !dcf_integer_type(r->type) && r->type != DCF_T_F32 && r->type != DCF_T_F64)
        dcf_complain(c, s->key_line, s->key_column, "one_of does not apply to %s", dcf_type_names[r->type]);
      r->one_of = s;
    } else if (dcf_key_is(s, "fields")) {
      if (r->type != DCF_T_TABLE) dcf_complain(c, s->key_line, s->key_column, "fields applies to table only");
      dcf_expect(c, s, DCF_TABLE, "fields is a table of rules");
      dcf_push(c, "fields", 6, 0, 0);
      r->fields = dcf_build_fields(c, s);
      dcf_pop(c);
    } else if (dcf_key_is(s, "item")) {
      if (r->type != DCF_T_LIST) dcf_complain(c, s->key_line, s->key_column, "item applies to list only");
      dcf_push(c, "item", 4, 0, 0);
      r->item = dcf_build_rule(c, s);
      dcf_pop(c);
    } else if (dcf_key_is(s, "value")) {
      if (r->type != DCF_T_MAP) dcf_complain(c, s->key_line, s->key_column, "value applies to map only");
      dcf_push(c, "value", 5, 0, 0);
      r->value = dcf_build_rule(c, s);
      dcf_pop(c);
    } else {
      dcf_complain(c, s->key_line, s->key_column, "unknown rule key \"%s\"", s->key);
    }
  }
  if (r->required && r->def)
    dcf_complain(c, r->def->key_line, r->def->key_column, "a rule cannot be required and have a default");
  if (r->min && r->max && dcf_compare(r->min, r->max) > 0)
    dcf_complain(c, r->min->line, r->min->column, "min is greater than max");
  if (r->one_of) {
    const dcf_value *choices = r->one_of;
    r->one_of = NULL;
    for (const dcf_value *item = choices->first; item; item = item->next) dcf_check_value(c, item, r);
    r->one_of = choices;
  }
  if (r->def) dcf_check_value(c, r->def, r);
  return r;
}

dcf_status dcf_schema_parse(const char *text, size_t length, dcf_schema **out, dcf_problem *problem) {
  *out = NULL;
  dcf_document *document = NULL;
  dcf_status status = dcf_parse(text, length, &document, problem);
  if (status != DCF_OK) return status;
  dcf_schema *schema = (dcf_schema *)calloc(1, sizeof(dcf_schema));
  if (!schema) {
    dcf_free(document);
    return DCF_OUT_OF_MEMORY;
  }
  schema->document = document;
  schema->root.type = DCF_T_TABLE;
  dcf_checker *c = (dcf_checker *)calloc(1, sizeof(dcf_checker));
  if (!c) {
    dcf_schema_free(schema);
    return DCF_OUT_OF_MEMORY;
  }
  c->document = document;
  c->problem = problem;
  c->status = DCF_SCHEMA;
  if (setjmp(c->fail)) {
    status = c->status;
    free(c);
    dcf_schema_free(schema);
    return status;
  }
  schema->root.fields = dcf_build_fields(c, document->root);
  free(c);
  *out = schema;
  return DCF_OK;
}

void dcf_schema_free(dcf_schema *schema) {
  if (!schema) return;
  dcf_free(schema->document);
  free(schema);
}

dcf_status dcf_check(const dcf_value *root, const dcf_schema *schema, dcf_problem *problem) {
  dcf_checker *c = (dcf_checker *)calloc(1, sizeof(dcf_checker));
  if (!c) return DCF_OUT_OF_MEMORY;
  c->problem = problem;
  c->status = DCF_DATA;
  if (setjmp(c->fail)) {
    dcf_status status = c->status;
    free(c);
    return status;
  }
  dcf_check_value(c, root, &schema->root);
  free(c);
  return DCF_OK;
}

/* Copies value (and its children) into document, so defaults outlive the
   schema. */
static dcf_value *dcf_copy(dcf_document *document, const dcf_value *value) {
  dcf_value *copy = (dcf_value *)dcf_alloc(document, sizeof(dcf_value));
  if (!copy) return NULL;
  *copy = *value;
  copy->first = copy->last = copy->next = NULL;
  copy->count = 0;
  copy->key = NULL;
  copy->key_length = 0;
  if (value->length || value->kind == DCF_STRING || value->kind == DCF_INTEGER || value->kind == DCF_FLOAT) {
    char *text = (char *)dcf_alloc(document, value->length + 1);
    if (!text) return NULL;
    memcpy(text, value->text, value->length);
    text[value->length] = 0;
    copy->text = text;
  }
  for (const dcf_value *child = value->first; child; child = child->next) {
    dcf_value *inner = dcf_copy(document, child);
    if (!inner) return NULL;
    if (child->key) {
      char *key = (char *)dcf_alloc(document, child->key_length + 1);
      if (!key) return NULL;
      memcpy(key, child->key, child->key_length);
      inner->key = key;
      inner->key_length = child->key_length;
    }
    dcf_link(copy, inner);
  }
  return copy;
}

static int dcf_fill(dcf_document *document, dcf_value *table, const dcf_rule *r) {
  for (const dcf_rule *f = r->fields; f; f = f->next) {
    dcf_value *member = (dcf_value *)dcf_get_n(table, f->name, f->name_length);
    if (member->kind == DCF_MISSING) {
      if (!f->def) continue;
      dcf_value *copy = dcf_copy(document, f->def);
      if (!copy) return 0;
      char *key = (char *)dcf_alloc(document, f->name_length + 1);
      if (!key) return 0;
      memcpy(key, f->name, f->name_length);
      copy->key = key;
      copy->key_length = f->name_length;
      copy->line = table->line;
      copy->column = table->column;
      dcf_link(table, copy);
      member = copy;
    }
    if (f->type == DCF_T_TABLE && member->kind == DCF_TABLE && !dcf_fill(document, member, f)) return 0;
    if (f->type == DCF_T_LIST && f->item && f->item->type == DCF_T_TABLE)
      for (dcf_value *item = member->first; item; item = item->next)
        if (item->kind == DCF_TABLE && !dcf_fill(document, item, f->item)) return 0;
  }
  return 1;
}

dcf_status dcf_resolve(dcf_document *document, const dcf_schema *schema, dcf_problem *problem) {
  dcf_status status = dcf_check(dcf_root(document), schema, problem);
  if (status != DCF_OK) return status;
  return dcf_fill(document, document->root, &schema->root) ? DCF_OK : DCF_OUT_OF_MEMORY;
}

#endif /* DCF_IMPLEMENTED */
#endif /* DCF_IMPLEMENTATION */

/* MIT License

   Copyright (c) 2026 Matthew Dray

   Permission is hereby granted, free of charge, to any person obtaining a copy
   of this software and associated documentation files (the "Software"), to
   deal in the Software without restriction, including without limitation the
   rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
   sell copies of the Software, and to permit persons to whom the Software is
   furnished to do so, subject to the following conditions:

   The above copyright notice and this permission notice shall be included in
   all copies or substantial portions of the Software.

   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
   FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
   IN THE SOFTWARE. */
