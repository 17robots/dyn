/* dcf.h: DCF 0.3 reader and schema checker for C99, in one file.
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

   A schema, written as type lines (name: string required), is read with
   dcf_schema_parse. dcf_check checks a document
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

#define DCF_VERSION "0.3.0"

typedef enum {
  DCF_MISSING, DCF_STRING, DCF_INTEGER, DCF_FLOAT, DCF_BOOL, DCF_DURATION, DCF_SIZE, DCF_LIST, DCF_TABLE
} dcf_kind;

/* OK, or what failed: the text is not DCF (SYNTAX), the schema is wrong
   (SCHEMA), or the data breaks the schema (DATA). OUT_OF_MEMORY is malloc
   failing. */
typedef enum { DCF_OK, DCF_SYNTAX, DCF_SCHEMA, DCF_DATA, DCF_OUT_OF_MEMORY } dcf_status;

/* One value. Lists and tables chain children through first and next; table
   children carry their key. An integer is its magnitude and sign, exact from
   -2^63 through 2^64-1. text is a string's bytes, or a number's text without
   underscores. Lines and columns start at 1; columns count Unicode scalar
   values. A table made by dotted keys (a.b = 1) is dotted; one written as a
   block is not. */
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
  int dotted;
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
/* A duration in nanoseconds, or a byte size in bytes; zero for anything else. */
uint64_t dcf_duration_ns(const dcf_value *value);
uint64_t dcf_size_bytes(const dcf_value *value);

/* Merges overlay (a table) onto base in place. Nested tables merge recursively
   by key; scalars and lists replace. */
dcf_status dcf_merge(dcf_document *base, const dcf_value *overlay);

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

uint64_t dcf_duration_ns(const dcf_value *value) {
  return value && value->kind == DCF_DURATION ? value->magnitude : 0;
}

uint64_t dcf_size_bytes(const dcf_value *value) {
  return value && value->kind == DCF_SIZE ? value->magnitude : 0;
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

static void dcf_vfail_at(dcf_parser *p, unsigned line, unsigned column, const char *format, va_list args) {
  if (p->problem) {
    p->problem->line = line;
    p->problem->column = column;
    p->problem->path[0] = 0;
    vsnprintf(p->problem->message, sizeof(p->problem->message), format, args);
  }
  p->status = DCF_SYNTAX;
  longjmp(p->fail, 1);
}

static void dcf_fail(dcf_parser *p, const char *format, ...) {
  va_list args;
  va_start(args, format);
  dcf_vfail_at(p, p->line, dcf_column_at(p, p->at), format, args);
  va_end(args);
}

static void dcf_fail_at(dcf_parser *p, unsigned line, unsigned column, const char *format, ...) {
  va_list args;
  va_start(args, format);
  dcf_vfail_at(p, line, column, format, args);
  va_end(args);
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
static int dcf_ascii_alpha(unsigned char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static int dcf_key_start(unsigned char c) { return dcf_ascii_alpha(c) || c == '_'; }
static int dcf_key_byte(unsigned char c) { return dcf_key_start(c) || (c >= '0' && c <= '9'); }
static int dcf_digit(unsigned char c) { return c >= '0' && c <= '9'; }
/* A byte that may continue a bare word. */
static int dcf_word_byte(unsigned char c) {
  return dcf_key_byte(c) || c == '-' || c == '.' || c == '/' || c == ':' || c == '@' || c == '+';
}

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

static size_t dcf_token_preview(const dcf_parser *p, size_t start) {
  size_t end = start;
  while (end < p->length && end - start < 64) {
    unsigned char c = (unsigned char)p->source[end];
    if (c == ' ' || c == '\t' || c == ',' || c == ']' || c == '}' || c == '\n' || c == '\r' || c == '"') break;
    end++;
  }
  return end - start;
}

static void dcf_bad_number_char(dcf_parser *p, size_t start) {
  size_t n = dcf_token_preview(p, start);
  dcf_fail(p, "unexpected character in a number: quote \"%.*s\" if it is a string", (int)n, p->source + start);
}

static uint64_t dcf_unit_factor(const char *s, size_t n, dcf_kind *kind_out) {
  if (n == 2 && memcmp(s, "ns", 2) == 0) { *kind_out = DCF_DURATION; return 1ULL; }
  if (n == 2 && memcmp(s, "us", 2) == 0) { *kind_out = DCF_DURATION; return 1000ULL; }
  if (n == 2 && memcmp(s, "ms", 2) == 0) { *kind_out = DCF_DURATION; return 1000000ULL; }
  if (n == 1 && s[0] == 's') { *kind_out = DCF_DURATION; return 1000000000ULL; }
  if (n == 1 && s[0] == 'm') { *kind_out = DCF_DURATION; return 60000000000ULL; }
  if (n == 1 && s[0] == 'h') { *kind_out = DCF_DURATION; return 3600000000000ULL; }
  if (n == 1 && s[0] == 'd') { *kind_out = DCF_DURATION; return 86400000000000ULL; }
  if (n == 1 && s[0] == 'B') { *kind_out = DCF_SIZE; return 1ULL; }
  if (n == 2 && memcmp(s, "KB", 2) == 0) { *kind_out = DCF_SIZE; return 1000ULL; }
  if (n == 2 && memcmp(s, "MB", 2) == 0) { *kind_out = DCF_SIZE; return 1000000ULL; }
  if (n == 2 && memcmp(s, "GB", 2) == 0) { *kind_out = DCF_SIZE; return 1000000000ULL; }
  if (n == 2 && memcmp(s, "TB", 2) == 0) { *kind_out = DCF_SIZE; return 1000000000000ULL; }
  if (n == 3 && memcmp(s, "KiB", 3) == 0) { *kind_out = DCF_SIZE; return 1024ULL; }
  if (n == 3 && memcmp(s, "MiB", 3) == 0) { *kind_out = DCF_SIZE; return 1048576ULL; }
  if (n == 3 && memcmp(s, "GiB", 3) == 0) { *kind_out = DCF_SIZE; return 1073741824ULL; }
  if (n == 3 && memcmp(s, "TiB", 3) == 0) { *kind_out = DCF_SIZE; return 1099511627776ULL; }
  return 0;
}

static dcf_value *dcf_finish_integer(dcf_parser *p, dcf_value *v, uint64_t magnitude, size_t start) {
  if (dcf_word_byte(dcf_peek(p))) dcf_bad_number_char(p, start);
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
  const char *suffix = NULL;
  size_t suffix_length = 0;
  dcf_kind unit_kind = DCF_INTEGER;
  uint64_t factor = 0;
  if (!is_float && !v->negative && dcf_ascii_alpha(dcf_peek(p))) {
    size_t suffix_start = p->at;
    while (dcf_ascii_alpha(dcf_peek(p))) p->at++;
    if (!dcf_word_byte(dcf_peek(p))) {
      size_t cand_len = p->at - suffix_start;
      factor = dcf_unit_factor(p->source + suffix_start, cand_len, &unit_kind);
      if (factor > 0) {
        suffix = p->source + suffix_start;
        suffix_length = cand_len;
      }
    }
    if (factor == 0) p->at = suffix_start;
  }
  if (dcf_word_byte(dcf_peek(p))) dcf_bad_number_char(p, start);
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
      if (factor > 0) dcf_fail(p, unit_kind == DCF_DURATION ? "duration is out of range" : "size is out of range");
      dcf_fail(p, "integer is out of range");
    }
    magnitude = magnitude * 10 + d;
  }
  if (factor > 0) {
    if (magnitude > UINT64_MAX / factor) {
      p->at = start;
      dcf_fail(p, unit_kind == DCF_DURATION ? "duration is out of range" : "size is out of range");
    }
    v->kind = unit_kind;
    v->magnitude = magnitude * factor;
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%llu%.*s", (unsigned long long)magnitude, (int)suffix_length, suffix);
    char *text = (char *)dcf_need(p, (size_t)n + 1);
    memcpy(text, buf, (size_t)n + 1);
    v->text = text;
    v->length = (size_t)n;
    return v;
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

/* Whether a bare word starts here: a letter, "_", "/", or a "." that is not
   followed by a digit. */
static int dcf_word_start(const dcf_parser *p) {
  unsigned char c = dcf_peek(p);
  if (c == '.') return !dcf_digit(dcf_peek_at(p, 1));
  return dcf_key_start(c) || c == '/';
}

/* A bare word at p->at; its length. It ends at whitespace, ",", "]", "}",
   the end of the line or the text, or at extra when extra is not 0. */
static size_t dcf_word(dcf_parser *p, unsigned char extra) {
  size_t start = p->at;
  while (dcf_word_byte(dcf_peek(p))) {
    if (dcf_peek(p) == '/' && dcf_peek_at(p, 1) == '/') {
      size_t n = dcf_token_preview(p, start);
      p->at = start;
      dcf_fail(p, "a bare word cannot contain \"//\": quote \"%.*s\"", (int)n, p->source + start);
    }
    p->at++;
  }
  unsigned char c = dcf_peek(p);
  int ends = dcf_ended(p) || c == ' ' || c == '\t' || c == ',' || c == ']' || c == '}' || c == '\n' || c == '\r';
  if (!ends && (extra == 0 || c != extra)) dcf_fail(p, "unexpected character in a bare word: quote the string");
  return p->at - start;
}

static char *dcf_copy_text(dcf_parser *p, const char *text, size_t length) {
  char *copy = (char *)dcf_need(p, length + 1);
  memcpy(copy, text, length);
  copy[length] = 0;
  return copy;
}

/* A one-line value: a quoted or raw string, a number, true, false or a bare
   word. extra ends a bare word too. */
static dcf_value *dcf_scalar(dcf_parser *p, unsigned char extra) {
  unsigned char c = dcf_peek(p);
  if (c == '"') {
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
    v->text = dcf_copy_text(p, p->source + start, p->at - start);
    v->length = p->at - start;
    p->at++;
    return v;
  }
  if (c == '-' || dcf_digit(c)) return dcf_number(p);
  if (dcf_word_start(p)) {
    dcf_value *v = dcf_node(p, DCF_STRING);
    size_t start = p->at;
    size_t n = dcf_word(p, extra);
    if ((n == 4 && memcmp(p->source + start, "true", 4) == 0) || (n == 5 && memcmp(p->source + start, "false", 5) == 0)) {
      v->kind = DCF_BOOL;
      v->boolean = n == 4;
      return v;
    }
    v->text = dcf_copy_text(p, p->source + start, n);
    v->length = n;
    return v;
  }
  if (c == '.') dcf_fail(p, "a float needs a digit before \".\", such as 0.5");
  dcf_fail(p, "expected a value");
  return NULL;
}

static dcf_value *dcf_parse_value(dcf_parser *p) {
  unsigned char c = dcf_peek(p);
  if (c == '"' && dcf_peek_at(p, 1) == '"' && dcf_peek_at(p, 2) == '"') return dcf_block_string(p);
  if (c == '[') return dcf_list(p);
  if (c == '{') {
    dcf_value *v = dcf_node(p, DCF_TABLE);
    p->at++;
    dcf_enter(p);
    dcf_members(p, v, '}');
    p->depth--;
    return v;
  }
  return dcf_scalar(p, 0);
}

/* One key segment: a quoted key or a bare key. */
static const char *dcf_key_segment(dcf_parser *p, size_t *length) {
  if (dcf_peek(p) == '"') {
    const char *key = dcf_quoted(p, length);
    if (*length == 0) dcf_fail(p, "a quoted key cannot be empty");
    return key;
  }
  if (!dcf_key_start(dcf_peek(p))) dcf_fail(p, "expected a key");
  size_t start = p->at;
  while (dcf_key_byte(dcf_peek(p))) p->at++;
  *length = p->at - start;
  return dcf_copy_text(p, p->source + start, *length);
}

/* The table a dotted key's segment names inside table, made on first use. */
static dcf_value *dcf_dotted_table(dcf_parser *p, dcf_value *table, const char *key, size_t key_length, unsigned column,
                                   unsigned key_line, unsigned key_column) {
  dcf_value *existing = (dcf_value *)dcf_get_n(table, key, key_length);
  int n = (int)(key_length > 64 ? 64 : key_length);
  if (existing->kind == DCF_MISSING) {
    dcf_enter(p);
    dcf_value *child = (dcf_value *)dcf_need(p, sizeof(dcf_value));
    child->kind = DCF_TABLE;
    child->text = "";
    child->dotted = 1;
    child->key = key;
    child->key_length = key_length;
    child->line = child->key_line = key_line;
    child->column = child->key_column = column;
    dcf_link(table, child);
    return child;
  }
  if (existing->kind == DCF_TABLE && existing->dotted) {
    dcf_enter(p);
    return existing;
  }
  if (existing->kind == DCF_TABLE)
    dcf_fail_at(p, key_line, key_column, "\"%.*s\" is a table written as a block on line %u: set its members inside that block",
                n, key, existing->key_line);
  dcf_fail_at(p, key_line, key_column, "\"%.*s\" is already set on line %u, and not to a table", n, key, existing->key_line);
  return NULL;
}

static void dcf_member(dcf_parser *p, dcf_value *table) {
  unsigned key_line = p->line, key_column = dcf_column_at(p, p->at);
  size_t key_length = 0;
  const char *key = dcf_key_segment(p, &key_length);
  dcf_value *target = table;
  unsigned levels = 0, segment_column = key_column;
  while (dcf_peek(p) == '.') {
    target = dcf_dotted_table(p, target, key, key_length, segment_column, key_line, key_column);
    levels++;
    p->at++;
    segment_column = dcf_column_at(p, p->at);
    key = dcf_key_segment(p, &key_length);
  }
  const dcf_value *existing = dcf_get_n(target, key, key_length);
  if (existing->kind != DCF_MISSING) {
    int n = (int)(key_length > 64 ? 64 : key_length);
    if (existing->kind == DCF_TABLE && existing->dotted)
      dcf_fail_at(p, key_line, key_column, "\"%.*s\" already has members from dotted keys on line %u", n, key,
                  existing->key_line);
    dcf_fail_at(p, key_line, key_column, "key \"%.*s\" appears twice", n, key);
  }
  dcf_skip_space(p);
  dcf_value *v = NULL;
  if (dcf_peek(p) == '=') {
    p->at++;
    dcf_skip_space(p);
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
  p->depth -= levels;
  v->key = key;
  v->key_length = key_length;
  v->key_line = key_line;
  v->key_column = segment_column;
  dcf_link(target, v);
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

/* Checks that the text is UTF-8 and steps over a byte order mark. */
static void dcf_begin(dcf_parser *p) {
  size_t valid = dcf_utf8_valid_prefix((const unsigned char *)p->source, p->length);
  if (valid < p->length) {
    for (size_t i = 0; i < valid; i++)
      if (p->source[i] == '\n') { p->line++; p->line_start = i + 1; }
    p->at = valid;
    dcf_fail(p, "the text is not valid UTF-8");
  }
  if (p->length >= 3 && memcmp(p->source, "\xef\xbb\xbf", 3) == 0) p->at = p->line_start = 3;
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
  dcf_begin(&p);
  document->root = dcf_node(&p, DCF_TABLE);
  dcf_members(&p, document->root, 0);
  *out = document;
  return DCF_OK;
}

/* ------------------------------------------------------------ schemas */

typedef enum {
  DCF_T_STRING, DCF_T_BOOL, DCF_T_I8, DCF_T_I16, DCF_T_I32, DCF_T_I64, DCF_T_U8, DCF_T_U16, DCF_T_U32, DCF_T_U64,
  DCF_T_F32, DCF_T_F64, DCF_T_DURATION, DCF_T_SIZE, DCF_T_LIST, DCF_T_TABLE, DCF_T_MAP
} dcf_type;

static const char *const dcf_type_names[] = {"string", "bool", "i8", "i16", "i32", "i64", "u8", "u16", "u32",
                                             "u64", "f32", "f64", "duration", "size", "list", "table", "map"};

typedef struct dcf_rule {
  const char *name;
  size_t name_length;
  dcf_type type;
  int required;
  const dcf_value *def, *min, *max, *one_of;
  struct dcf_rule *fields, *next, *item, *value;
  unsigned line, column;
} dcf_rule;

typedef struct dcf_alias {
  const char *name;
  size_t name_length;
  dcf_rule *rule;
  unsigned line, column;
  struct dcf_alias *next;
} dcf_alias;

struct dcf_schema {
  dcf_document *document;
  dcf_rule root;
  dcf_alias *aliases;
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
  if ((a->kind == DCF_DURATION && b->kind == DCF_DURATION) || (a->kind == DCF_SIZE && b->kind == DCF_SIZE)) {
    return a->magnitude < b->magnitude ? -1 : a->magnitude > b->magnitude ? 1 : 0;
  }
  double x = dcf_float64(a), y = dcf_float64(b);
  return x < y ? -1 : x > y ? 1 : 0;
}

static int dcf_same(const dcf_value *a, const dcf_value *b) {
  if (a->kind == DCF_STRING || b->kind == DCF_STRING)
    return a->kind == b->kind && a->length == b->length && memcmp(a->text, b->text, a->length) == 0;
  if (a->kind == DCF_BOOL || b->kind == DCF_BOOL) return a->kind == b->kind && a->boolean == b->boolean;
  if (a->kind == DCF_DURATION || b->kind == DCF_DURATION || a->kind == DCF_SIZE || b->kind == DCF_SIZE)
    return a->kind == b->kind && a->magnitude == b->magnitude;
  return dcf_compare(a, b) == 0;
}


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
  static const char *const names[] = {"nothing", "a string", "an integer", "a float", "a bool", "a duration",
                                      "a size", "a list", "a table"};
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
    case DCF_T_DURATION:
      if (v->kind != DCF_DURATION) dcf_mismatch(c, v, r);
      dcf_limits(c, v, r, v, "the value");
      break;
    case DCF_T_SIZE:
      if (v->kind != DCF_SIZE) dcf_mismatch(c, v, r);
      dcf_limits(c, v, r, v, "the value");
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
      const char *text = choice->kind == DCF_BOOL ? (choice->boolean ? "true" : "false") : choice->text;
      int n = snprintf(allowed + used, sizeof(allowed) - used, choice->kind == DCF_STRING ? "%s\"%s\"" : "%s%s",
                       used ? ", " : "", text);
      if (n < 0) break;
      used += (size_t)n;
    }
    dcf_complain(c, v->line, v->column, "expected one of %s", allowed);
  }
}

/* ------------------------------------------------------------ type lines */

typedef struct {
  dcf_parser *p;
  dcf_checker *c;
  dcf_alias *aliases_head;
  dcf_alias *aliases_tail;
} dcf_schema_reader;

/* Where the /// lines directly above a member are. This SDK does not keep
   their text. */
typedef struct {
  unsigned line, column, last_line;
  int present;
} dcf_doc;

static void dcf_misplaced_doc(dcf_parser *p, const dcf_doc *doc) {
  dcf_fail_at(p, doc->line, doc->column, "a /// doc must be directly above a member");
}

static void dcf_schema_space(dcf_parser *p) {
  while (dcf_peek(p) == ' ' || dcf_peek(p) == '\t') p->at++;
  if (dcf_peek(p) == '/' && dcf_peek_at(p, 1) == '/' && dcf_peek_at(p, 2) == '/')
    dcf_fail(p, "a /// doc goes on its own line, directly above a member");
  dcf_skip_space(p);
}

static void dcf_schema_blank(dcf_parser *p) {
  for (;;) {
    dcf_schema_space(p);
    if (!dcf_newline(p)) return;
  }
}

/* Spaces, comments and line endings up to the next token, collecting the ///
   lines directly above it. */
static void dcf_docs(dcf_parser *p, dcf_doc *doc) {
  memset(doc, 0, sizeof(*doc));
  for (;;) {
    while (dcf_peek(p) == ' ' || dcf_peek(p) == '\t') p->at++;
    if (dcf_peek(p) == '/' && dcf_peek_at(p, 1) == '/') {
      int is_doc = dcf_peek_at(p, 2) == '/';
      if (doc->present && (!is_doc || p->line != doc->last_line + 1)) dcf_misplaced_doc(p, doc);
      if (is_doc) {
        for (size_t i = p->line_start; i < p->at; i++)
          if (p->source[i] != ' ' && p->source[i] != '\t')
            dcf_fail(p, "a /// doc goes on its own line, directly above a member");
        if (!doc->present) {
          doc->present = 1;
          doc->line = p->line;
          doc->column = dcf_column_at(p, p->at);
        }
        p->at += 3;
        while (!dcf_ended(p) && dcf_peek(p) != '\n' && dcf_peek(p) != '\r') {
          if (dcf_control(dcf_peek(p))) dcf_fail(p, "control character in a comment");
          p->at++;
        }
        doc->last_line = p->line;
      } else {
        dcf_skip_space(p);
      }
    }
    if (!dcf_newline(p)) break;
  }
  if (doc->present && p->line != doc->last_line + 1) dcf_misplaced_doc(p, doc);
}

static dcf_rule *dcf_type_members(dcf_schema_reader *r, unsigned char closing);

static int dcf_builtin_type(const char *name, size_t n, dcf_type *out) {
  static const struct { const char *name; dcf_type type; } builtins[] = {
    {"string", DCF_T_STRING}, {"bool", DCF_T_BOOL}, {"int", DCF_T_I64}, {"i64", DCF_T_I64}, {"isize", DCF_T_I64},
    {"i8", DCF_T_I8}, {"i16", DCF_T_I16}, {"i32", DCF_T_I32}, {"u8", DCF_T_U8}, {"u16", DCF_T_U16},
    {"u32", DCF_T_U32}, {"u64", DCF_T_U64}, {"usize", DCF_T_U64}, {"float", DCF_T_F64}, {"f64", DCF_T_F64},
    {"f32", DCF_T_F32}, {"duration", DCF_T_DURATION}, {"size", DCF_T_SIZE}};
  for (size_t i = 0; i < sizeof(builtins) / sizeof(builtins[0]); i++)
    if (strlen(builtins[i].name) == n && memcmp(builtins[i].name, name, n) == 0) {
      if (out) *out = builtins[i].type;
      return 1;
    }
  return 0;
}

static const dcf_alias *dcf_find_alias(const dcf_alias *head, const char *name, size_t n) {
  for (const dcf_alias *a = head; a; a = a->next)
    if (a->name_length == n && memcmp(a->name, name, n) == 0) return a;
  return NULL;
}

static void dcf_validate(dcf_checker *c, dcf_rule *r) {
  if (r->min && r->max && dcf_compare(r->min, r->max) > 0)
    dcf_complain(c, r->min->line, r->min->column, "min is greater than max");
  if (r->one_of) {
    const dcf_value *choices = r->one_of;
    r->one_of = NULL;
    for (const dcf_value *item = choices->first; item; item = item->next) dcf_check_value(c, item, r);
    r->one_of = choices;
  }
  if (r->def) dcf_check_value(c, r->def, r);
}

static void dcf_parse_limit(dcf_schema_reader *reader, dcf_rule *r, int is_min, unsigned word_line, unsigned word_column) {
  dcf_parser *p = reader->p;
  dcf_checker *c = reader->c;
  const char *label = is_min ? "min" : "max";
  if (is_min ? r->min != NULL : r->max != NULL) dcf_fail_at(p, word_line, word_column, "%s appears twice", label);
  dcf_schema_space(p);
  if (dcf_peek(p) != '-' && !dcf_digit(dcf_peek(p))) {
    if (r->type == DCF_T_DURATION) dcf_fail(p, "%s takes a duration", label);
    if (r->type == DCF_T_SIZE) dcf_fail(p, "%s takes a size", label);
    dcf_fail(p, "%s takes a number", label);
  }
  dcf_value *limit = dcf_number(p);
  if (r->type == DCF_T_BOOL || r->type == DCF_T_TABLE)
    dcf_complain(c, word_line, word_column, "%s does not apply to %s", label, dcf_type_names[r->type]);
  if (r->type == DCF_T_DURATION) {
    if (limit->kind != DCF_DURATION) dcf_complain(c, limit->line, limit->column, "%s on a duration takes a duration literal", label);
  } else if (r->type == DCF_T_SIZE) {
    if (limit->kind != DCF_SIZE) dcf_complain(c, limit->line, limit->column, "%s on a size takes a size literal", label);
  } else {
    if (limit->kind != DCF_INTEGER && limit->kind != DCF_FLOAT)
      dcf_complain(c, limit->line, limit->column, "%s on %s takes a number", label, dcf_type_names[r->type]);
  }
  if (is_min) r->min = limit; else r->max = limit;
}

static dcf_rule *dcf_parse_type(dcf_schema_reader *reader);

/* Inside [...] (list) or map { ... } (map): a type and optional min/max limits. */
static dcf_rule *dcf_parse_container(dcf_schema_reader *reader, int is_map) {
  dcf_parser *p = reader->p;
  dcf_checker *c = reader->c;
  const char *what = is_map ? "a map value" : "a list item";
  const char *after = is_map ? "the map's value type" : "the list's item type";
  unsigned char close = is_map ? '}' : ']';
  if (is_map && dcf_peek(p) != '{') {
    if (dcf_peek(p) == '[')
      dcf_fail(p, "expected \"{\" after \"map\": DCF 0.3 uses map { TYPE } (dcf migrate-schema converts 0.2 schemas)");
    dcf_fail(p, "expected \"{\" after \"map\"");
  }
  p->at++;
  dcf_enter(p);
  dcf_schema_blank(p);
  dcf_rule *inner = dcf_parse_type(reader);
  for (;;) {
    dcf_schema_blank(p);
    if (dcf_peek(p) == close) break;
    if (dcf_peek(p) == '=') dcf_complain(c, p->line, dcf_column_at(p, p->at), "%s cannot have a default", what);
    if (dcf_peek(p) == '?') dcf_complain(c, p->line, dcf_column_at(p, p->at), "%s cannot be optional", what);
    if (!dcf_key_start(dcf_peek(p))) break;
    unsigned word_line = p->line, word_column = dcf_column_at(p, p->at);
    size_t start = p->at;
    while (dcf_key_byte(dcf_peek(p))) p->at++;
    const char *name = p->source + start;
    size_t n = p->at - start;
    if (n == 8 && memcmp(name, "required", 8) == 0) {
      dcf_complain(c, word_line, word_column, "%s cannot be required", what);
    } else if (n == 3 && (memcmp(name, "min", 3) == 0 || memcmp(name, "max", 3) == 0)) {
      dcf_parse_limit(reader, inner, name[1] == 'i', word_line, word_column);
    } else {
      dcf_fail_at(p, word_line, word_column, "unknown modifier \"%.*s\": expected min or max",
                  (int)(n > 64 ? 64 : n), name);
    }
  }
  if (dcf_peek(p) != close) dcf_fail(p, is_map ? "expected \"}\" after %s" : "expected \"]\" after %s", after);
  p->at++;
  p->depth--;
  dcf_validate(c, inner);
  return inner;
}

/* TYPE: a scalar or alias name, { members }, [TYPE limits], map { TYPE limits },
   or a choice v1 | v2. */
static dcf_rule *dcf_parse_type(dcf_schema_reader *reader) {
  dcf_parser *p = reader->p;
  dcf_checker *c = reader->c;
  dcf_rule *r = (dcf_rule *)dcf_need(p, sizeof(dcf_rule));
  r->line = p->line;
  r->column = dcf_column_at(p, p->at);
  unsigned char ch = dcf_peek(p);
  if (ch == '{') {
    p->at++;
    dcf_enter(p);
    r->type = DCF_T_TABLE;
    r->fields = dcf_type_members(reader, '}');
    p->depth--;
    return r;
  }
  if (ch == '[') {
    r->type = DCF_T_LIST;
    r->item = dcf_parse_container(reader, 0);
    return r;
  }
  if (p->at + 4 <= p->length && memcmp(p->source + p->at, "map{", 4) == 0) {
    p->at += 3;
    r->type = DCF_T_MAP;
    r->value = dcf_parse_container(reader, 1);
    return r;
  }
  if (p->at + 4 <= p->length && memcmp(p->source + p->at, "map[", 4) == 0) {
    p->at += 3;
    dcf_fail(p, "expected \"{\" after \"map\": DCF 0.3 uses map { TYPE } (dcf migrate-schema converts 0.2 schemas)");
  }
  if (dcf_word_start(p)) {
    size_t start = p->at;
    size_t n = dcf_word(p, '|');
    dcf_schema_space(p);
    if (dcf_peek(p) != '|') {
      const char *name = p->source + start;
      if (n == 3 && memcmp(name, "map", 3) == 0) {
        r->type = DCF_T_MAP;
        r->value = dcf_parse_container(reader, 1);
        return r;
      }
      if (dcf_builtin_type(name, n, &r->type)) return r;
      const dcf_alias *alias = dcf_find_alias(reader->aliases_head, name, n);
      if (alias) {
        r->type = alias->rule->type;
        r->min = alias->rule->min;
        r->max = alias->rule->max;
        r->one_of = alias->rule->one_of;
        r->fields = alias->rule->fields;
        r->item = alias->rule->item;
        r->value = alias->rule->value;
        return r;
      }
      dcf_complain(c, r->line, r->column, "unknown type \"%.*s\"", (int)(n > 64 ? 64 : n), name);
    }
    p->at = start;
  } else if (ch != '"' && ch != '`' && ch != '-' && !dcf_digit(ch) && ch != '.') {
    dcf_fail(p, "expected a type");
  }
  dcf_value *choices = dcf_node(p, DCF_LIST);
  for (;;) {
    dcf_value *choice = dcf_scalar(p, '|');
    if (choices->first && choice->kind != choices->first->kind)
      dcf_complain(c, choice->line, choice->column,
                   "a choice's values must all be strings, all integers, all floats, all bools, all durations or all sizes");
    dcf_link(choices, choice);
    dcf_schema_space(p);
    if (dcf_peek(p) != '|') break;
    p->at++;
    dcf_schema_blank(p);
  }
  switch (choices->first->kind) {
    case DCF_INTEGER: r->type = DCF_T_I64; break;
    case DCF_FLOAT: r->type = DCF_T_F64; break;
    case DCF_BOOL: r->type = DCF_T_BOOL; break;
    case DCF_DURATION: r->type = DCF_T_DURATION; break;
    case DCF_SIZE: r->type = DCF_T_SIZE; break;
    default: r->type = DCF_T_STRING; break;
  }
  r->one_of = choices;
  return r;
}

static int dcf_is_type_alias_start(const dcf_parser *p) {
  if (p->at + 5 > p->length || memcmp(p->source + p->at, "type", 4) != 0) return 0;
  size_t pos = p->at + 4;
  if (p->source[pos] != ' ' && p->source[pos] != '\t') return 0;
  while (pos < p->length && (p->source[pos] == ' ' || p->source[pos] == '\t')) pos++;
  return pos < p->length && dcf_key_start((unsigned char)p->source[pos]);
}

static void dcf_parse_type_alias(dcf_schema_reader *reader) {
  dcf_parser *p = reader->p;
  dcf_checker *c = reader->c;
  unsigned alias_line = p->line, alias_column = dcf_column_at(p, p->at);
  p->at += 4;
  dcf_schema_space(p);
  unsigned name_line = p->line, name_column = dcf_column_at(p, p->at);
  if (!dcf_key_start(dcf_peek(p))) dcf_fail(p, "expected a type alias name");
  size_t start = p->at;
  while (dcf_key_byte(dcf_peek(p))) p->at++;
  size_t n = p->at - start;
  const char *name = dcf_copy_text(p, p->source + start, n);
  if (dcf_builtin_type(name, n, NULL) || (n == 3 && memcmp(name, "map", 3) == 0))
    dcf_complain(c, name_line, name_column, "cannot redefine built-in type \"%.*s\"", (int)(n > 64 ? 64 : n), name);
  if (dcf_find_alias(reader->aliases_head, name, n))
    dcf_fail_at(p, name_line, name_column, "type \"%.*s\" is already defined", (int)(n > 64 ? 64 : n), name);
  dcf_schema_space(p);
  if (dcf_peek(p) != '=') dcf_fail(p, "expected \"=\" after the type alias name");
  p->at++;
  dcf_schema_space(p);
  dcf_push(c, name, n, 0, 0);
  dcf_rule *r = dcf_parse_type(reader);
  r->name = name;
  r->name_length = n;
  r->line = alias_line;
  r->column = alias_column;
  for (;;) {
    dcf_schema_space(p);
    if (dcf_peek(p) == '=') dcf_complain(c, p->line, dcf_column_at(p, p->at), "a type alias cannot have a default");
    if (!dcf_key_start(dcf_peek(p))) break;
    unsigned word_line = p->line, word_column = dcf_column_at(p, p->at);
    size_t wstart = p->at;
    while (dcf_key_byte(dcf_peek(p))) p->at++;
    const char *mname = p->source + wstart;
    size_t mn = p->at - wstart;
    if (mn == 3 && (memcmp(mname, "min", 3) == 0 || memcmp(mname, "max", 3) == 0)) {
      dcf_parse_limit(reader, r, mname[1] == 'i', word_line, word_column);
    } else if (mn == 8 && memcmp(mname, "required", 8) == 0) {
      dcf_complain(c, word_line, word_column, "a type alias cannot be required");
    } else {
      dcf_fail_at(p, word_line, word_column, "unknown modifier \"%.*s\": expected min or max",
                  (int)(mn > 64 ? 64 : mn), mname);
    }
  }
  dcf_validate(c, r);
  dcf_pop(c);
  dcf_alias *alias = (dcf_alias *)dcf_need(p, sizeof(dcf_alias));
  alias->name = name;
  alias->name_length = n;
  alias->rule = r;
  alias->line = alias_line;
  alias->column = alias_column;
  if (reader->aliases_tail) reader->aliases_tail->next = alias; else reader->aliases_head = alias;
  reader->aliases_tail = alias;
}

/* key[?]: TYPE [= DEFAULT] [min V] [max V]. */
static dcf_rule *dcf_type_member(dcf_schema_reader *reader, const dcf_rule *siblings) {
  dcf_parser *p = reader->p;
  dcf_checker *c = reader->c;
  unsigned key_line = p->line, key_column = dcf_column_at(p, p->at);
  size_t key_length = 0;
  const char *key = dcf_key_segment(p, &key_length);
  for (const dcf_rule *sibling = siblings; sibling; sibling = sibling->next)
    if (sibling->name_length == key_length && memcmp(sibling->name, key, key_length) == 0)
      dcf_fail_at(p, key_line, key_column, "key \"%.*s\" appears twice", (int)(key_length > 64 ? 64 : key_length), key);
  int optional = 0;
  unsigned opt_line = 0, opt_column = 0;
  if (dcf_peek(p) == '?') {
    optional = 1;
    opt_line = p->line;
    opt_column = dcf_column_at(p, p->at);
    p->at++;
  }
  dcf_schema_space(p);
  if (dcf_peek(p) != ':') {
    if (dcf_peek(p) == '{' || dcf_peek(p) == '=')
      dcf_fail(p, "expected \":\" after the key: DCF 0.3 schemas use type lines (dcf migrate-schema converts 0.1/0.2 schemas)");
    dcf_fail(p, "expected \":\" after the key");
  }
  p->at++;
  dcf_schema_space(p);
  dcf_push(c, key, key_length, 0, 0);
  dcf_rule *r = dcf_parse_type(reader);
  r->name = key;
  r->name_length = key_length;
  r->line = key_line;
  r->column = key_column;
  dcf_schema_space(p);
  if (dcf_peek(p) == '=') {
    p->at++;
    dcf_schema_space(p);
    r->def = dcf_parse_value(p);
  }
  for (;;) {
    dcf_schema_space(p);
    if (dcf_peek(p) == '=') dcf_fail(p, "the default goes right after the type");
    if (!dcf_key_start(dcf_peek(p))) break;
    unsigned word_line = p->line, word_column = dcf_column_at(p, p->at);
    size_t start = p->at;
    while (dcf_key_byte(dcf_peek(p))) p->at++;
    const char *name = p->source + start;
    size_t n = p->at - start;
    if (n == 3 && (memcmp(name, "min", 3) == 0 || memcmp(name, "max", 3) == 0)) {
      dcf_parse_limit(reader, r, name[1] == 'i', word_line, word_column);
    } else if (n == 8 && memcmp(name, "required", 8) == 0) {
      dcf_fail_at(p, word_line, word_column,
                  "keys are required by default in DCF 0.3; use key?: TYPE for optional (dcf migrate-schema converts 0.1/0.2 schemas)");
    } else {
      dcf_fail_at(p, word_line, word_column, "unknown modifier \"%.*s\": expected min or max",
                  (int)(n > 64 ? 64 : n), name);
    }
  }
  if (optional && r->def) dcf_complain(c, opt_line, opt_column, "an optional member (?) cannot also have a default");
  r->required = !optional && !r->def;
  dcf_validate(c, r);
  dcf_pop(c);
  return r;
}

static dcf_rule *dcf_type_members(dcf_schema_reader *reader, unsigned char closing) {
  dcf_parser *p = reader->p;
  dcf_rule *first = NULL, *last = NULL;
  dcf_doc doc;
  dcf_docs(p, &doc);
  for (;;) {
    if (doc.present && (dcf_ended(p) || dcf_peek(p) == ',' || (closing != 0 && dcf_peek(p) == closing)))
      dcf_misplaced_doc(p, &doc);
    if (dcf_ended(p)) {
      if (closing == 0) return first;
      dcf_fail(p, "expected \"}\" to close the table");
    }
    if (closing != 0 && dcf_peek(p) == closing) {
      p->at++;
      return first;
    }
    if (dcf_peek(p) == ',') dcf_fail(p, "expected a key");
    if (closing == 0 && dcf_is_type_alias_start(p)) {
      dcf_parse_type_alias(reader);
    } else {
      dcf_rule *r = dcf_type_member(reader, first);
      if (last) last->next = r; else first = r;
      last = r;
    }
    dcf_schema_space(p);
    int comma = 0;
    if (dcf_peek(p) == ',') {
      p->at++;
      comma = 1;
    }
    unsigned line = p->line;
    dcf_docs(p, &doc);
    if (comma && dcf_peek(p) == ',') dcf_fail(p, "two commas in a row");
    if (dcf_ended(p) || (closing != 0 && dcf_peek(p) == closing)) continue;
    if (!comma && p->line == line) dcf_fail(p, "expected a new line or \",\" after the member");
  }
}

dcf_status dcf_schema_parse(const char *text, size_t length, dcf_schema **out, dcf_problem *problem) {
  *out = NULL;
  dcf_schema *schema = (dcf_schema *)calloc(1, sizeof(dcf_schema));
  dcf_document *document = (dcf_document *)calloc(1, sizeof(dcf_document));
  dcf_parser *p = (dcf_parser *)calloc(1, sizeof(dcf_parser));
  dcf_checker *c = (dcf_checker *)calloc(1, sizeof(dcf_checker));
  if (!schema || !document || !p || !c) {
    free(schema);
    free(document);
    free(p);
    free(c);
    return DCF_OUT_OF_MEMORY;
  }
  schema->document = document;
  schema->root.type = DCF_T_TABLE;
  schema->root.line = 1;
  schema->root.column = 1;
  p->document = document;
  p->source = text;
  p->length = length;
  p->line = 1;
  p->problem = problem;
  c->document = document;
  c->problem = problem;
  c->status = DCF_SCHEMA;
  dcf_schema_reader reader;
  memset(&reader, 0, sizeof(reader));
  reader.p = p;
  reader.c = c;
  if (setjmp(p->fail)) {
    dcf_status status = p->status;
    free(p);
    free(c);
    dcf_schema_free(schema);
    return status;
  }
  if (setjmp(c->fail)) {
    dcf_status status = c->status;
    free(p);
    free(c);
    dcf_schema_free(schema);
    return status;
  }
  dcf_begin(p);
  schema->root.fields = dcf_type_members(&reader, 0);
  schema->aliases = reader.aliases_head;
  free(p);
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

/* Copies value (and its children) into document, so defaults and merges outlive
   their source. */
static dcf_value *dcf_copy(dcf_document *document, const dcf_value *value) {
  dcf_value *copy = (dcf_value *)dcf_alloc(document, sizeof(dcf_value));
  if (!copy) return NULL;
  *copy = *value;
  copy->first = copy->last = copy->next = NULL;
  copy->count = 0;
  copy->key = NULL;
  copy->key_length = 0;
  if (value->length || value->kind == DCF_STRING || value->kind == DCF_INTEGER || value->kind == DCF_FLOAT ||
      value->kind == DCF_DURATION || value->kind == DCF_SIZE) {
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

static int dcf_fill_value(dcf_document *document, dcf_value *v, const dcf_rule *r) {
  if (!r) return 1;
  if (r->type == DCF_T_TABLE && v->kind == DCF_TABLE) {
    for (const dcf_rule *f = r->fields; f; f = f->next) {
      dcf_value *member = (dcf_value *)dcf_get_n(v, f->name, f->name_length);
      if (member->kind == DCF_MISSING) {
        if (!f->def) continue;
        dcf_value *copy = dcf_copy(document, f->def);
        if (!copy) return 0;
        char *key = (char *)dcf_alloc(document, f->name_length + 1);
        if (!key) return 0;
        memcpy(key, f->name, f->name_length);
        copy->key = key;
        copy->key_length = f->name_length;
        copy->line = v->line;
        copy->column = v->column;
        dcf_link(v, copy);
        member = copy;
      }
      if (!dcf_fill_value(document, member, f)) return 0;
    }
  } else if (r->type == DCF_T_LIST && v->kind == DCF_LIST && r->item) {
    for (dcf_value *item = v->first; item; item = item->next)
      if (!dcf_fill_value(document, item, r->item)) return 0;
  } else if (r->type == DCF_T_MAP && v->kind == DCF_TABLE && r->value) {
    for (dcf_value *m = v->first; m; m = m->next)
      if (!dcf_fill_value(document, m, r->value)) return 0;
  }
  return 1;
}

dcf_status dcf_resolve(dcf_document *document, const dcf_schema *schema, dcf_problem *problem) {
  dcf_status status = dcf_check(dcf_root(document), schema, problem);
  if (status != DCF_OK) return status;
  return dcf_fill_value(document, document->root, &schema->root) ? DCF_OK : DCF_OUT_OF_MEMORY;
}

static int dcf_merge_tables(dcf_document *doc, dcf_value *base, const dcf_value *overlay) {
  for (const dcf_value *m = overlay->first; m; m = m->next) {
    dcf_value *existing = NULL, *prev = NULL;
    for (dcf_value *cur = base->first; cur; prev = cur, cur = cur->next) {
      if (dcf_key_equal(cur, m->key, m->key_length)) { existing = cur; break; }
    }
    if (!existing) {
      dcf_value *added = dcf_copy(doc, m);
      if (!added) return 0;
      char *key = (char *)dcf_alloc(doc, m->key_length + 1);
      if (!key) return 0;
      memcpy(key, m->key, m->key_length);
      added->key = key;
      added->key_length = m->key_length;
      dcf_link(base, added);
    } else if (existing->kind == DCF_TABLE && m->kind == DCF_TABLE) {
      if (!dcf_merge_tables(doc, existing, m)) return 0;
    } else {
      dcf_value *replaced = dcf_copy(doc, m);
      if (!replaced) return 0;
      char *key = (char *)dcf_alloc(doc, m->key_length + 1);
      if (!key) return 0;
      memcpy(key, m->key, m->key_length);
      replaced->key = key;
      replaced->key_length = m->key_length;
      replaced->next = existing->next;
      if (prev) prev->next = replaced; else base->first = replaced;
      if (base->last == existing) base->last = replaced;
    }
  }
  return 1;
}

dcf_status dcf_merge(dcf_document *base, const dcf_value *overlay) {
  if (!base || !base->root || !overlay || overlay->kind != DCF_TABLE) return DCF_OK;
  return dcf_merge_tables(base, base->root, overlay) ? DCF_OK : DCF_OUT_OF_MEMORY;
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
