#define _POSIX_C_SOURCE 200809L
#include "dyn.h"
#include "syntax_tree.h"
#include "dyn_compact.h"
#include "syntax_depth.h"
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <dirent.h>

static int replace_file(const DynSource *s, const char *text, size_t length);
int dyn_format_directory(const char *directory, bool check);
int dyn_docs_directory(const char *directory, bool json);

/* Layout edits insert whitespace. The one edit that removes a token takes
   the parentheses off a whole if or for condition, which cannot change how
   the condition parses (format_condition_parens). */
typedef struct {
  size_t offset;
  unsigned indent; /* UINT_MAX inserts one space, FORMAT_DELETE nothing;
                      otherwise newline + indent */
  size_t end;      /* past offset: the text up to end is replaced */
} FormatInsert;
#define FORMAT_DELETE (UINT_MAX - 1)

typedef struct {
  const char *text;
  FormatInsert *items;
  size_t count, capacity;
  bool failed;
  bool join; /* the second pass: join guards, measuring final indentation */
} FormatEdits;

static void format_insert(FormatEdits *edits, size_t offset, unsigned indent) {
  if (edits->count == edits->capacity) {
    size_t capacity = edits->capacity ? edits->capacity * 2 : 32;
    FormatInsert *items = realloc(edits->items, capacity * sizeof(*items));
    if (!items) {
      edits->failed = true;
      return;
    }
    edits->items = items;
    edits->capacity = capacity;
  }
  edits->items[edits->count++] = (FormatInsert){offset, indent, 0};
}

static unsigned format_line_indent(const char *text, uint32_t offset) {
  size_t line = offset;
  while (line && text[line - 1] != '\n')
    --line;
  unsigned indent = 0;
  while (text[line + indent] == ' ' || text[line + indent] == '\t')
    ++indent;
  return indent;
}

/* Line starts give statement rows without a syntax-tree point API. */
typedef struct {
  const ExpSnapshotTree *tree;
  const size_t *lines;
  size_t line_count;
} FormatTree;

static uint32_t format_row(const FormatTree *t, size_t offset) {
  size_t low = 0, high = t->line_count;
  while (high - low > 1) {
    size_t mid = low + (high - low) / 2;
    if (t->lines[mid] <= offset) low = mid;
    else high = mid;
  }
  return (uint32_t)low;
}

static bool format_holds_block(const ExpNode *nodes, uint32_t id) {
  if (nodes[id].kind == SRC_BLOCK) return true;
  for (uint32_t child = nodes[id].first; child != UINT32_MAX; child = nodes[child].next)
    if (format_holds_block(nodes, child)) return true;
  return false;
}

/* Joined guards stay within this many columns. */
#define FORMAT_GUARD_WIDTH 100

static bool format_blank(const char *text, size_t from, size_t to) {
  for (size_t i = from; i < to; ++i)
    if (!strchr(" \t\r\n", text[i])) return false;
  return true;
}

/* A guard, `if cond {` + one return, break or continue + `}`, goes on one
   line: `if cond { return x }`. Only with nothing but whitespace around the
   statement (no comment is lost), the statement on one line, no else, and
   the result within FORMAT_GUARD_WIDTH columns. */
static bool format_join_guard(FormatEdits *edits, const FormatTree *t, uint32_t id) {
  const ExpNode *nodes = t->tree->nodes, *node = &nodes[id];
  if (!edits->join || node->kind != SRC_IF) return false;
  uint32_t condition = node->first;
  uint32_t block = condition == UINT32_MAX ? UINT32_MAX : nodes[condition].next;
  if (block == UINT32_MAX || nodes[block].kind != SRC_BLOCK || nodes[block].next != UINT32_MAX) return false;
  uint32_t only = nodes[block].first;
  if (only == UINT32_MAX || nodes[only].next != UINT32_MAX) return false;
  unsigned kind = nodes[only].kind;
  if (kind != SRC_RETURN && kind != SRC_FAIL && kind != SRC_BREAK && kind != SRC_CONTINUE && kind != SRC_YIELD) return false;
  if (format_holds_block(nodes, only)) return false;
  const char *text = edits->text;
  size_t open = nodes[block].start, close = nodes[block].end - 1;
  if (text[open] != '{' || text[close] != '}') return false;
  size_t first = nodes[only].start, last = nodes[only].end;
  if (format_row(t, first) != format_row(t, last - 1) || format_row(t, node->start) != format_row(t, open)) return false;
  if (!format_blank(text, open + 1, first) || !format_blank(text, last, close)) return false;
  /* Already one line. */
  if (format_row(t, open) == format_row(t, close)) return true;
  size_t line = node->start;
  while (line && text[line - 1] != '\n') --line;
  size_t width = (open + 1 - line) + 1 + (last - first) + 2;
  if (width > FORMAT_GUARD_WIDTH) return false;
  format_insert(edits, open + 1, UINT_MAX);
  if (!edits->failed) edits->items[edits->count - 1].end = first;
  format_insert(edits, last, UINT_MAX);
  if (!edits->failed) edits->items[edits->count - 1].end = close;
  return true;
}

/* Same rules as the grammar walk: commas are found lexically, and every
   child of a block is a statement because comments are not tree nodes. */
static void format_layout_compact(FormatEdits *edits, const FormatTree *t,
                                  uint32_t id, uint32_t anchor_row,
                                  unsigned anchor_indent) {
  const ExpNode *nodes = t->tree->nodes, *node = &nodes[id];
  if (format_join_guard(edits, t, id)) return;
  if (node->kind != SRC_BLOCK) {
    for (uint32_t child = node->first, previous = UINT32_MAX; child != UINT32_MAX;
         previous = child, child = nodes[child].next) {
      /* } else { shares a line: only whitespace may separate them. */
      if ((node->kind == SRC_IF || node->kind == EXP_IF) && nodes[child].kind == SRC_ELSE && previous != UINT32_MAX) {
        size_t from = nodes[previous].end, to = nodes[child].start;
        bool blank = from < to;
        for (size_t i = from; i < to && blank; ++i)
          blank = strchr(" \t\r\n", edits->text[i]) != NULL;
        if (blank && (to - from != 1 || edits->text[from] != ' ')) {
          format_insert(edits, from, UINT_MAX);
          if (!edits->failed) edits->items[edits->count - 1].end = to;
        }
      }
      format_layout_compact(edits, t, child, anchor_row, anchor_indent);
    }
    return;
  }
  uint32_t row = format_row(t, node->start);
  /* Braceless single-statement case arm (pattern => stmt): lay out the child
     statement directly without inserting a newline before it. */
  if (node->end > node->start && edits->text[node->start] != '{') {
    for (uint32_t child = node->first; child != UINT32_MAX; child = nodes[child].next)
      format_layout_compact(edits, t, child, anchor_row, anchor_indent);
    return;
  }
  /* A block written on one line with one simple statement stays there:
     0 => { return "none" }. Statements holding blocks always expand. */
  uint32_t only = node->first;
  if (only != UINT32_MAX && nodes[only].next == UINT32_MAX &&
      format_row(t, node->end - 1) == row && !format_holds_block(nodes, only))
    return;
  unsigned base = row == anchor_row ? anchor_indent
                                    : format_line_indent(edits->text, node->start);
  uint32_t previous = row;
  bool statements = false;
  for (uint32_t child = node->first; child != UINT32_MAX; child = nodes[child].next) {
    uint32_t start = format_row(t, nodes[child].start);
    unsigned indent = format_line_indent(edits->text, nodes[child].start);
    if (start == previous) {
      indent = base + 2;
      format_insert(edits, nodes[child].start, indent);
    }
    format_layout_compact(edits, t, child, start, indent);
    previous = format_row(t, nodes[child].end);
    statements = true;
  }
  if (statements && node->end > node->start && edits->text[node->end - 1] == '}' &&
      format_row(t, node->end - 1) == previous)
    format_insert(edits, node->end - 1, base);
}

/* Skips literals and comments with the handwritten lexer's rules. */
static void format_commas(FormatEdits *edits, size_t length) {
  const char *text = edits->text;
  for (size_t i = 0; i < length; ++i) {
    char c = text[i];
    if (c == '/' && i + 1 < length && text[i + 1] == '/') {
      while (i < length && text[i] != '\n') ++i;
    } else if (c == '/' && i + 1 < length && text[i + 1] == '*') {
      for (i += 2; i + 1 < length && !(text[i] == '*' && text[i + 1] == '/'); ++i) {}
      ++i;
    } else if (c == '"') {
      for (++i; i < length && text[i] != '"'; ++i)
        if (text[i] == '\\') ++i;
    } else if (c == '`') {
      for (++i; i < length && text[i] != '`'; ++i) {}
    } else if (c == '\'') {
      /* A character literal, or the quote of a type parameter. */
      size_t end = i + 1;
      if (end < length && text[end] == '\\') {
        ++end;
        while (end < length && text[end] != '\'' && text[end] != '\n') ++end;
      } else if (end < length) {
        ++end;
        while (end < length && ((unsigned char)text[end] & 0xc0) == 0x80) ++end;
      }
      if (end < length && text[end] == '\'') i = end;
    } else if (c == ',') {
      char next = i + 1 < length ? text[i + 1] : 0;
      if (next && !strchr(" \t\r\n)]}", next))
        format_insert(edits, i + 1, UINT_MAX);
    }
  }
}

static bool format_space_at(const char *text, size_t at) {
  return strchr(" \t\r\n", text[at]) != NULL;
}

/* Ensures whitespace before offset at, unless the line starts there. */
static void format_space_before(FormatEdits *edits, size_t at, size_t floor) {
  if (at > floor && !format_space_at(edits->text, at - 1)) format_insert(edits, at, UINT_MAX);
}

static void format_space_after(FormatEdits *edits, size_t at, size_t ceiling) {
  if (at < ceiling && !format_space_at(edits->text, at)) format_insert(edits, at, UINT_MAX);
}

/* The '{' of a node that owns its braces (a struct or enum declaration, a
   struct literal, a case): the first in the gaps between its children, or
   SIZE_MAX when a gap before it holds a comment. */
static size_t format_open_brace(const char *text, const ExpNode *nodes, uint32_t id) {
  const ExpNode *node = &nodes[id];
  size_t from = node->start;
  for (uint32_t child = node->first;; child = nodes[child].next) {
    size_t to = child == UINT32_MAX ? node->end : nodes[child].start;
    for (size_t i = from; i < to; ++i) {
      if (text[i] == '/') return SIZE_MAX;
      if (text[i] == '{') return i;
    }
    if (child == UINT32_MAX) return SIZE_MAX;
    from = nodes[child].end;
  }
}

/* Braces at open and close: a space before open when spaced, and a space
   inside each brace of a nonempty pair on one line: `fn main() {`,
   `P{ x: 1 }`, `struct P { x: i32 }`, `{ return }`. */
static void format_braces(FormatEdits *edits, size_t open, size_t close, bool spaced) {
  const char *text = edits->text;
  if (open == SIZE_MAX || close <= open || text[open] != '{' || text[close] != '}') return;
  if (spaced) format_space_before(edits, open, 0);
  if (close == open + 1) return;
  format_space_after(edits, open + 1, close);
  if (!format_space_at(text, close - 1)) format_insert(edits, close, UINT_MAX);
}

static bool format_holds_kind(const ExpNode *nodes, uint32_t id, uint16_t kind) {
  if (nodes[id].kind == kind) return true;
  for (uint32_t child = nodes[id].first; child != UINT32_MAX; child = nodes[child].next)
    if (format_holds_kind(nodes, child, kind)) return true;
  return false;
}

/* `if (x > 2) {` becomes `if x > 2 {`: parentheses that hold an if or for
   condition whole, on one line. Kept when the condition holds a brace (a
   struct literal or block a bare condition would end at), a catch (whose
   fallback needs them), or a comment, and for #wrapping(...). */
static void format_condition_parens(FormatEdits *edits, const ExpNode *nodes, uint32_t group) {
  const char *text = edits->text;
  const ExpNode *node = &nodes[group];
  if (node->kind != EXP_GROUP || (node->flags & EXP_WRAPPING) || node->end < node->start + 3) return;
  size_t open = node->start, close = node->end - 1;
  if (text[open] != '(' || text[close] != ')') return;
  for (size_t i = open; i <= close; ++i)
    if (strchr("{}\n/\"`", text[i])) return;
  if (format_holds_kind(nodes, group, EXP_CATCH) || format_holds_kind(nodes, group, EXP_STRUCT) ||
      format_holds_kind(nodes, group, EXP_IF) || format_holds_kind(nodes, group, EXP_CASE)) return;
  size_t first = open + 1, last = close;
  while (first < close && format_space_at(text, first)) ++first;
  while (last > first && format_space_at(text, last - 1)) --last;
  /* `if(x)` keeps a space where the parenthesis was. */
  format_insert(edits, open, open && !format_space_at(text, open - 1) ? UINT_MAX : FORMAT_DELETE);
  if (!edits->failed) edits->items[edits->count - 1].end = first;
  format_insert(edits, last, FORMAT_DELETE);
  if (!edits->failed) edits->items[edits->count - 1].end = close + 1;
}

/* One space around a binary operator or an assignment, one after a declared
   name's colon (name: type, field: value) and around := and a declaration's
   =. Declaration punctuation lies between a node's children: names, types and
   values are children, so a gap holds only the punctuation (and whitespace).
   A parameter's or member's type is a qualifier node that starts at its colon.
   Gaps holding a comment are left as written. */
static void format_spacing(FormatEdits *edits, const ExpNode *nodes, uint32_t id) {
  const ExpNode *node = &nodes[id];
  const char *text = edits->text;
  if ((node->kind == EXP_BINARY || node->kind == (uint16_t)SRC_ASSIGNMENT) && node->operator_length) {
    size_t op = node->operator_start, end = op + node->operator_length;
    format_space_before(edits, op, node->start);
    format_space_after(edits, end, node->end);
  }
  switch (node->kind) {
  case SRC_FN_PARAM: case SRC_VARIADIC_PARAM: case SRC_STRUCT_MEMBER: case SRC_VARIABLE:
  case SRC_CONST: case SRC_EXTERN_VARIABLE: case EXP_MEMBER: case SRC_TARGET_CONDITION:
  case SRC_QUALIFIER: {
    size_t from = node->start;
    for (uint32_t child = node->first;; child = nodes[child].next) {
      size_t to = child == UINT32_MAX ? node->end : nodes[child].start;
      bool comment = false;
      for (size_t i = from; i < to; ++i) comment = comment || text[i] == '/';
      for (size_t i = from; i < to && !comment; ++i) {
        if (text[i] == ':' && i + 1 < to && text[i + 1] == '=') {
          format_space_before(edits, i, node->start);
          format_space_after(edits, i + 2, node->end);
          ++i;
        } else if (text[i] == ':') {
          format_space_after(edits, i + 1, node->end);
        } else if (text[i] == '=' && node->kind != EXP_MEMBER && node->kind != (uint16_t)SRC_TARGET_CONDITION &&
                   node->kind != (uint16_t)SRC_QUALIFIER) {
          format_space_before(edits, i, node->start);
          format_space_after(edits, i + 1, node->end);
        }
      }
      if (child == UINT32_MAX) break;
      from = nodes[child].end;
    }
    break;
  }
  case SRC_BLOCK:
    format_braces(edits, node->start, node->end - 1, true);
    break;
  case SRC_STRUCT: case SRC_ENUM: case SRC_CASE: case EXP_CASE:
    format_braces(edits, format_open_brace(text, nodes, id), node->end - 1, true);
    break;
  case EXP_STRUCT:
    format_braces(edits, format_open_brace(text, nodes, id), node->end - 1, false);
    break;
  case SRC_IF: case EXP_IF:
    if (node->first != UINT32_MAX) format_condition_parens(edits, nodes, node->first);
    break;
  case SRC_FOR_CONDITION:
    if (node->first != UINT32_MAX && nodes[node->first].next == UINT32_MAX &&
        nodes[node->first].start == node->start && nodes[node->first].end == node->end)
      format_condition_parens(edits, nodes, node->first);
    break;
  default:
    break;
  }
  for (uint32_t child = node->first; child != UINT32_MAX; child = nodes[child].next)
    format_spacing(edits, nodes, child);
}

static void format_compact(FormatEdits *edits, const DynSource *s) {
  ExpSnapshot *snapshot = exp_snapshot_create(s->text, s->length, NULL, NULL);
  const ExpSnapshotTree *tree = exp_snapshot_tree(snapshot);
  if (!tree) return;
  size_t count = 1;
  for (size_t i = 0; i < s->length; ++i) count += s->text[i] == '\n';
  size_t *lines = malloc(count * sizeof(*lines));
  if (!lines) { edits->failed = true; exp_snapshot_release(snapshot); return; }
  lines[0] = 0;
  for (size_t i = 0, at = 1; i < s->length; ++i)
    if (s->text[i] == '\n') lines[at++] = i + 1;
  FormatTree t = {tree, lines, count};
  format_commas(edits, s->length);
  format_spacing(edits, tree->nodes, tree->root);
  format_layout_compact(edits, &t, tree->root, UINT32_MAX, 0);
  free(lines);
  exp_snapshot_release(snapshot);
}

static int format_insert_order(const void *a, const void *b) {
  size_t x = ((const FormatInsert *)a)->offset,
         y = ((const FormatInsert *)b)->offset;
  return x < y ? -1 : x > y;
}

/* Indentation: two spaces per enclosing bracket, measured from the line that
   starts the statement. A line ending in a binary operator continues its
   statement one level deeper. A bracket's contents sit one level past the
   line that opens it. Leading closers return to their opener's level.
   Block comment interiors keep their text. Unbalanced input is left as is. */
typedef struct {
  unsigned statement;
  char kind;
} FormatBracket;

static bool format_continues(const char *code, size_t length) {
  static const char *const tails[] = {"||", "&&", "==", "!=", "<=", ">=", ":=", "+=", "-=",
                                      "+", "-", "*", "/", "%", "|", "&", "^", "<", ">", "="};
  if (length >= 2 && code[length - 2] == '.' && code[length - 1] == '*')
    return false;
  /* A closing generic angle bracket (`foo<T>`, `Map<str, Array<u8>>`) is not a
     line-continuing `>` comparison operator. */
  if (length >= 2 && code[length - 1] == '>' &&
      code[length - 2] != ' ' && code[length - 2] != '\t')
    return false;
  for (size_t i = 0; i < sizeof(tails) / sizeof(*tails); ++i) {
    size_t n = strlen(tails[i]);
    if (length >= n && !memcmp(code + length - n, tails[i], n))
      return true;
  }
  return false;
}

typedef struct {
  char *data;
  size_t len, cap;
} FormatBuf;

static bool format_buf_reserve(FormatBuf *buf, size_t add) {
  if (add > SIZE_MAX - buf->len - 1) return false;
  size_t need = buf->len + add + 1;
  if (need <= buf->cap) return true;
  size_t ncap = buf->cap ? buf->cap : 64;
  while (ncap < need) {
    if (ncap > SIZE_MAX / 2) { ncap = need; break; }
    ncap *= 2;
  }
  char *grown = realloc(buf->data, ncap);
  if (!grown) return false;
  buf->data = grown;
  buf->cap = ncap;
  return true;
}

static char *format_reindent(const char *text, size_t length, size_t *result_length) {
  size_t capacity = 0;
  for (size_t i = 0; i < length; ++i)
    capacity += text[i] == '(' || text[i] == '[' || text[i] == '{';
  FormatBracket *stack = malloc((capacity + 1) * sizeof(*stack));
  char *code = malloc(length + 1);
  FormatBuf out = {0};
  if (!stack || !code || !format_buf_reserve(&out, length)) {
    free(stack);
    free(code);
    free(out.data);
    return NULL;
  }
  size_t depth = 0;
  unsigned previous_statement = 0;
  bool in_block = false, in_raw = false, continued = false, balanced = true, oom = false;
  for (size_t start = 0; start < length;) {
    size_t end = start;
    while (end < length && text[end] != '\n')
      ++end;
    size_t first = start;
    while (first < end && (text[first] == ' ' || text[first] == '\t'))
      ++first;
    if (in_raw) {
      if (!format_buf_reserve(&out, end - start)) { oom = true; break; }
      memcpy(out.data + out.len, text + start, end - start);
      out.len += end - start;
      size_t resume = start;
      while (resume < end && text[resume] != '`') ++resume;
      if (resume < end) {
        in_raw = false;
        size_t code_length = 0;
        code[code_length++] = '`';
        for (size_t i = resume + 1; i < end; ++i) {
          char c = text[i];
          if (c == '/' && i + 1 < end && text[i + 1] == '/') break;
          if (c == '/' && i + 1 < end && text[i + 1] == '*') {
            size_t close = i + 2;
            while (close + 1 < end && !(text[close] == '*' && text[close + 1] == '/')) ++close;
            if (close + 1 >= end) { in_block = true; break; }
            i = close + 1; continue;
          }
          if (c == '"') { for (++i; i < end && text[i] != '"'; ++i) if (text[i] == '\\') ++i; code[code_length++] = '"'; continue; }
          if (c == '`') {
            size_t close = i + 1;
            while (close < end && text[close] != '`') ++close;
            if (close >= end) { in_raw = true; break; }
            i = close; code[code_length++] = '`'; continue;
          }
          if (c == '(' || c == '[' || c == '{')
            stack[depth++] = (FormatBracket){previous_statement, c};
          else if (c == ')' || c == ']' || c == '}') {
            if (!depth || stack[depth - 1].kind != (c == ')' ? '(' : c == ']' ? '[' : '{')) balanced = false;
            else --depth;
          }
          code[code_length++] = c;
        }
        while (code_length && (code[code_length - 1] == ' ' || code[code_length - 1] == '\t')) --code_length;
        continued = !in_raw && format_continues(code, code_length);
      }
    } else if (in_block || first == end) {
      size_t from = in_block ? start : end;
      if (!format_buf_reserve(&out, end - from)) { oom = true; break; }
      memcpy(out.data + out.len, text + from, end - from);
      out.len += end - from;
      for (size_t i = start; in_block && i + 1 < end; ++i)
        if (text[i] == '*' && text[i + 1] == '/')
          in_block = false;
    } else {
      size_t leading = 0;
      while (first + leading < end && leading < depth && strchr(")]}", text[first + leading]))
        ++leading;
      unsigned indent, statement;
      if (leading) {
        indent = statement = stack[depth - leading].statement;
      } else {
        indent = (depth ? stack[depth - 1].statement + 1 : 0) + (continued ? 1 : 0);
        statement = continued ? previous_statement : indent;
      }
      /* Brackets opened on this line nest under it; closing one that was
         open when the line began returns to that bracket's statement, so
         `right: i64) i64 {` opens its body at the signature's level. */
      size_t floor = depth;
      size_t spaces = 2 * (size_t)indent;
      size_t slice = end - first;
      if (spaces > SIZE_MAX - slice || !format_buf_reserve(&out, spaces + slice)) { oom = true; break; }
      memset(out.data + out.len, ' ', spaces);
      out.len += spaces;
      memcpy(out.data + out.len, text + first, slice);
      out.len += slice;
      size_t code_length = 0;
      for (size_t i = first; i < end; ++i) {
        char c = text[i];
        if (c == '/' && i + 1 < end && text[i + 1] == '/')
          break;
        if (c == '/' && i + 1 < end && text[i + 1] == '*') {
          size_t close = i + 2;
          while (close + 1 < end && !(text[close] == '*' && text[close + 1] == '/'))
            ++close;
          if (close + 1 >= end) {
            in_block = true;
            break;
          }
          i = close + 1;
          continue;
        }
        if (c == '"') {
          for (++i; i < end && text[i] != '"'; ++i)
            if (text[i] == '\\')
              ++i;
          code[code_length++] = '"';
          continue;
        }
        if (c == '`') {
          size_t close = i + 1;
          while (close < end && text[close] != '`')
            ++close;
          if (close >= end) {
            in_raw = true;
            break;
          }
          i = close;
          code[code_length++] = '`';
          continue;
        }
        if (c == '\'') {
          size_t close = i + 1;
          if (close < end && text[close] == '\\')
            while (close < end && text[close] != '\'')
              ++close;
          else if (close < end) {
            ++close;
            while (close < end && ((unsigned char)text[close] & 0xc0) == 0x80)
              ++close;
          }
          if (close < end && text[close] == '\'') {
            i = close;
            code[code_length++] = '0';
            continue;
          }
        }
        if (c == '(' || c == '[' || c == '{')
          stack[depth++] = (FormatBracket){statement, c};
        else if (c == ')' || c == ']' || c == '}') {
          if (!depth || stack[depth - 1].kind != (c == ')' ? '(' : c == ']' ? '[' : '{'))
            balanced = false;
          else if (--depth < floor) {
            floor = depth;
            statement = stack[depth].statement;
          }
        }
        code[code_length++] = c;
      }
      while (code_length && (code[code_length - 1] == ' ' || code[code_length - 1] == '\t'))
        --code_length;
      continued = format_continues(code, code_length);
      previous_statement = statement;
    }
    if (end < length) {
      if (!format_buf_reserve(&out, 1)) { oom = true; break; }
      out.data[out.len++] = '\n';
    }
    start = end + 1;
    if (!balanced)
      break;
  }
  free(stack);
  free(code);
  if (oom || !balanced || depth || in_block || in_raw) {
    free(out.data);
    return NULL;
  }
  out.data[out.len] = 0;
  *result_length = out.len;
  return out.data;
}

/* Canonical layout: one statement per line, a space after each comma, two-space
   indentation, LF line endings, no trailing horizontal whitespace, and a final
   newline. Malformed
   sources receive only the whitespace rules. */
static bool format_pass(const DynSource *s, bool join, char **result, size_t *length) {
  FormatEdits edits = {.text = s->text, .join = join};
  format_compact(&edits, s);
  size_t extra = 0;
  for (size_t i = 0; i < edits.count; ++i)
    extra += edits.items[i].indent == FORMAT_DELETE ? 0 : edits.items[i].indent == UINT_MAX ? 1 : 1 + edits.items[i].indent;
  char *out = edits.failed ? NULL : malloc(s->length + extra + 2);
  if (!out) {
    free(edits.items);
    return false;
  }
  if (edits.count)
    qsort(edits.items, edits.count, sizeof(*edits.items), format_insert_order);
  size_t at = 0, line = 0, next = 0;
  bool in_raw = false, in_string = false, in_line_comment = false, in_block_comment = false;
  for (size_t i = 0; i <= s->length; ++i) {
    size_t skip = i;
    for (; next < edits.count && edits.items[next].offset == i; ++next) {
      if (edits.items[next].indent == UINT_MAX || edits.items[next].indent == FORMAT_DELETE) {
        if (edits.items[next].indent == UINT_MAX) out[at++] = ' ';
        if (edits.items[next].end > skip) skip = edits.items[next].end;
        continue;
      }
      while (at > line && (out[at - 1] == ' ' || out[at - 1] == '\t'))
        --at;
      out[at++] = '\n';
      line = at;
      memset(out + at, ' ', edits.items[next].indent);
      at += edits.items[next].indent;
    }
    if (i == s->length)
      break;
    if (skip > i) {
      while (next < edits.count && edits.items[next].offset < skip)
        ++next;
      i = skip - 1;
      continue;
    }
    unsigned char c = (unsigned char)s->text[i];
    if (!in_raw) {
      if (c == '\r' && i + 1 < s->length && s->text[i + 1] == '\n')
        continue;
      if (in_line_comment) {
        if (c == '\n') in_line_comment = false;
      } else if (in_block_comment) {
        if (c == '*' && i + 1 < s->length && s->text[i + 1] == '/') {
          in_block_comment = false;
          out[at++] = '*';
          out[at++] = '/';
          ++i;
          continue;
        }
      } else if (in_string) {
        if (c == '\\' && i + 1 < s->length) {
          out[at++] = (char)c;
          out[at++] = s->text[++i];
          continue;
        }
        if (c == '"' || c == '\n') in_string = false;
      } else {
        if (c == '/' && i + 1 < s->length && s->text[i + 1] == '/') in_line_comment = true;
        else if (c == '/' && i + 1 < s->length && s->text[i + 1] == '*') in_block_comment = true;
        else if (c == '"') in_string = true;
        else if (c == '`') in_raw = true;
      }
    } else if (c == '`') {
      in_raw = false;
    }
    if (c == '\n' && !in_raw) {
      while (at > line && (out[at - 1] == ' ' || out[at - 1] == '\t'))
        --at;
      out[at++] = '\n';
      line = at;
    } else
      out[at++] = (char)c;
  }
  free(edits.items);
  while (at > line && (out[at - 1] == ' ' || out[at - 1] == '\t'))
    --at;
  if (at && out[at - 1] != '\n')
    out[at++] = '\n';
  out[at] = 0;
  size_t indented_length = 0;
  char *indented = format_reindent(out, at, &indented_length);
  if (indented) {
    free(out);
    out = indented;
    at = indented_length;
  }
  *result = out;
  *length = at;
  return true;
}

/* Two passes: the first settles indentation, so the second measures joined
   guards at the columns they end up in. */
bool dyn_format_source(const DynSource *s, char **result, size_t *length) {
  char *first = NULL;
  size_t first_length = 0;
  if (!format_pass(s, false, &first, &first_length)) return false;
  DynSource settled = *s;
  settled.text = first;
  settled.length = first_length;
  bool ok = format_pass(&settled, true, result, length);
  free(first);
  return ok;
}

static int replace_file(const DynSource *s, const char *text, size_t length) {
  struct stat st;
  if (stat(s->path, &st))
    return 2;
  size_t n = strlen(s->path);
  char *temporary = malloc(n + 16);
  if (!temporary)
    return 2;
  snprintf(temporary, n + 16, "%s.tmp.XXXXXX", s->path);
  int fd = mkstemp(temporary);
  if (fd < 0) {
    free(temporary);
    return 2;
  }
  size_t done = 0;
  while (done < length) {
    ssize_t wrote = write(fd, text + done, length - done);
    if (wrote < 0) {
      if (errno == EINTR) continue;
      close(fd);
      unlink(temporary);
      free(temporary);
      return 2;
    }
    if (wrote == 0) {
      close(fd);
      unlink(temporary);
      free(temporary);
      return 2;
    }
    done += (size_t)wrote;
  }
  int failed = fchmod(fd, st.st_mode & 07777) || fsync(fd) || close(fd) ||
               rename(temporary, s->path);
  if (failed)
    unlink(temporary);
  free(temporary);
  return failed ? 2 : 0;
}

/* Formatting only rewrites whitespace, so a clean parse is its whole
   precondition. Semantic checking would need the project's imports. */
bool dyn_format_syntax_ok(const DynSource *s, bool report) {
  ExpSnapshotError error;
  ExpSnapshot *snapshot = exp_snapshot_create(s->text, s->length, NULL, &error);
  if (snapshot) {
    bool deep = !exp_depth_certified(exp_snapshot_tree(snapshot), DYN_SYNTAX_DEPTH_LIMIT);
    exp_snapshot_release(snapshot);
    if (deep && report)
      dyn_diagnostic_source("error", s, 0, 0, "syntax nesting exceeds 1024 tree levels");
    return !deep;
  }
  if (!report) return false;
  if (error.kind == EXP_SYNTAX_ERROR) {
    DynSource failed = *s;
    failed.syntax_error = error.message;
    failed.syntax_expected = error.expected;
    failed.syntax_error_offset = error.offset;
    dyn_source_report_syntax(&failed);
  } else if (error.kind == EXP_LIMIT_ERROR && strstr(error.message, "nesting"))
    dyn_diagnostic_source("error", s, 0, 0, "syntax nesting exceeds 1024 tree levels");
  else
    fprintf(stderr, "%s: cannot parse source\n", s->path);
  return false;
}

/* Batch tools parse with the handwritten parser only; loading reports a
   syntax error itself. */
static int tooling_load_ex(const char *directory, DynSources *sources, bool include_tests) {
  DynContext context = {.strict_syntax = true, .include_tests = include_tests, .include_checkers = include_tests};
  int result = dyn_sources_load(&context, directory, sources);
  return result == 1 ? 1 : result ? 2 : 0;
}
static int tooling_load(const char *directory, DynSources *sources) {
  return tooling_load_ex(directory, sources, false);
}

/* --diff: a unified diff with three lines of context and @@ hunk headers,
   from a shortest line edit script (Myers). Past FORMAT_DIFF_LIMIT edits the
   whole file is one hunk, which keeps the trace small. */
#define FORMAT_DIFF_CONTEXT 3
#define FORMAT_DIFF_LIMIT 2000
typedef struct {
  const char *text;
  size_t length;
  bool newline;
} DiffLine;
static DiffLine *diff_lines(const char *text, size_t length, size_t *count) {
  size_t lines = 0;
  for (size_t i = 0; i < length; ++i) lines += text[i] == '\n';
  DiffLine *out = malloc((lines + 2) * sizeof(*out));
  if (!out) return NULL;
  size_t n = 0;
  for (size_t start = 0; start < length;) {
    size_t end = start;
    while (end < length && text[end] != '\n') ++end;
    out[n++] = (DiffLine){text + start, end - start, end < length};
    start = end + 1;
  }
  *count = n;
  return out;
}
static bool diff_same(const DiffLine *a, const DiffLine *b) {
  return a->length == b->length && a->newline == b->newline && !memcmp(a->text, b->text, a->length);
}
/* Ops '=', '-', '+' in order; NULL when out of memory or past the limit. */
static char *diff_script(const DiffLine *a, size_t n, const DiffLine *b, size_t m, size_t *count) {
  size_t max = n + m, limit = max < FORMAT_DIFF_LIMIT ? max : FORMAT_DIFF_LIMIT;
  long offset = (long)max + 1;
  long *v = calloc(2 * max + 3, sizeof(long));
  long **trace = calloc(limit + 1, sizeof(long *));
  char *ops = NULL;
  size_t found = SIZE_MAX;
  for (size_t d = 0; v && trace && d <= limit && found == SIZE_MAX; ++d) {
    long D = (long)d;
    trace[d] = malloc((2 * d + 3) * sizeof(long));
    if (!trace[d]) break;
    memcpy(trace[d], v + offset - D - 1, (2 * d + 3) * sizeof(long));
    for (long k = -D; k <= D; k += 2) {
      long x = (k == -D || (k != D && v[offset + k - 1] < v[offset + k + 1])) ? v[offset + k + 1] : v[offset + k - 1] + 1;
      long y = x - k;
      while ((size_t)x < n && (size_t)y < m && diff_same(&a[x], &b[y])) ++x, ++y;
      v[offset + k] = x;
      if ((size_t)x >= n && (size_t)y >= m) {
        found = d;
        break;
      }
    }
  }
  if (found != SIZE_MAX && (ops = malloc(max + 1))) {
    size_t at = max + 1, length = 0;
    long x = (long)n, y = (long)m;
    for (long d = (long)found; d > 0; --d) {
      const long *previous = trace[d] + d + 1; /* index k is previous[k] */
      long k = x - y;
      long previous_k = (k == -d || (k != d && previous[k - 1] < previous[k + 1])) ? k + 1 : k - 1;
      long previous_x = previous[previous_k], previous_y = previous_x - previous_k;
      while (x > previous_x && y > previous_y) ops[--at] = '=', --x, --y, ++length;
      ops[--at] = x == previous_x ? '+' : '-';
      ++length;
      x = previous_x;
      y = previous_y;
    }
    while (x > 0 && y > 0) ops[--at] = '=', --x, --y, ++length;
    memmove(ops, ops + at, length);
    *count = length;
  }
  for (size_t d = 0; trace && d <= limit; ++d) free(trace[d]);
  free(trace);
  free(v);
  return ops;
}
static void diff_print_line(char sign, const DiffLine *line) {
  printf("%c%.*s\n", sign, (int)line->length, line->text);
  if (!line->newline) printf("\\ No newline at end of file\n");
}
static void format_print_diff(const char *path, const char *old_text, size_t old_len,
                              const char *new_text, size_t new_len) {
  size_t n = 0, m = 0, count = 0;
  DiffLine *a = diff_lines(old_text, old_len, &n), *b = diff_lines(new_text, new_len, &m);
  char *ops = a && b ? diff_script(a, n, b, m, &count) : NULL;
  if (!ops && a && b) {
    /* Too many changes to trace: every old line goes, every new one comes. */
    ops = malloc(n + m + 1);
    if (ops) {
      memset(ops, '-', n);
      memset(ops + n, '+', m);
      count = n + m;
    }
  }
  printf("--- %s\n+++ %s\n", path, path);
  /* old and new line numbers before each op */
  size_t *old_at = ops ? malloc((count + 1) * sizeof(size_t)) : NULL, *new_at = old_at ? malloc((count + 1) * sizeof(size_t)) : NULL;
  if (new_at) {
    old_at[0] = new_at[0] = 0;
    for (size_t p = 0; p < count; ++p) {
      old_at[p + 1] = old_at[p] + (ops[p] != '+');
      new_at[p + 1] = new_at[p] + (ops[p] != '-');
    }
    for (size_t p = 0; p < count;) {
      if (ops[p] == '=') {
        ++p;
        continue;
      }
      /* A hunk: changes whose gaps hold at most twice the context. */
      size_t first = p >= FORMAT_DIFF_CONTEXT ? p - FORMAT_DIFF_CONTEXT : 0, last = p;
      for (size_t q = p; q < count; ++q) {
        if (ops[q] != '=') last = q;
        else if (q - last > 2 * FORMAT_DIFF_CONTEXT) break;
      }
      size_t end = last + 1 + FORMAT_DIFF_CONTEXT < count ? last + 1 + FORMAT_DIFF_CONTEXT : count;
      size_t old_count = old_at[end] - old_at[first], new_count = new_at[end] - new_at[first];
      printf("@@ -%zu,%zu +%zu,%zu @@\n", old_at[first] + (old_count != 0), old_count,
             new_at[first] + (new_count != 0), new_count);
      for (size_t q = first; q < end; ++q) {
        if (ops[q] == '+') diff_print_line('+', &b[new_at[q]]);
        else diff_print_line(ops[q] == '-' ? '-' : ' ', &a[old_at[q]]);
      }
      p = end;
    }
  }
  free(old_at);
  free(new_at);
  free(ops);
  free(a);
  free(b);
}

int dyn_format_stdin(bool check, bool diff) {
  size_t capacity = 4096, length = 0;
  const size_t limit = 64u * 1024u * 1024u;
  char *buf = malloc(capacity);
  if (!buf) {
    fprintf(stderr, "error: out of memory reading stdin\n");
    return 2;
  }
  for (;;) {
    if (length + 1 >= capacity) {
      if (capacity >= limit) {
        fprintf(stderr, "error: stdin input exceeds 64 MiB limit\n");
        free(buf);
        return 2;
      }
      size_t next_cap = capacity * 2;
      if (next_cap > limit) next_cap = limit;
      char *next = realloc(buf, next_cap);
      if (!next) {
        fprintf(stderr, "error: out of memory reading stdin\n");
        free(buf);
        return 2;
      }
      buf = next;
      capacity = next_cap;
    }
    size_t got = fread(buf + length, 1, capacity - length - 1, stdin);
    length += got;
    if (got == 0) {
      if (ferror(stdin)) {
        fprintf(stderr, "error: failed reading stdin\n");
        free(buf);
        return 2;
      }
      break;
    }
  }
  buf[length] = '\0';
  DynSource source = {0};
  source.path = "<stdin>";
  source.text = buf;
  source.length = length;
  if (!dyn_format_syntax_ok(&source, true)) {
    free(buf);
    return 1;
  }
  char *formatted = NULL;
  size_t out_len = 0;
  if (!dyn_format_source(&source, &formatted, &out_len)) {
    free(buf);
    return 2;
  }
  int result = 0;
  bool changed = (out_len != length || memcmp(formatted, buf, out_len) != 0);
  if (diff) {
    if (changed) {
      format_print_diff("<stdin>", buf, length, formatted, out_len);
      result = 1;
    }
  } else if (check) {
    if (changed) {
      fprintf(stderr, "<stdin>: needs formatting\n");
      result = 1;
    }
  } else {
    if (out_len > 0 && fwrite(formatted, 1, out_len, stdout) != out_len)
      result = 2;
  }
  free(formatted);
  free(buf);
  return result;
}

int dyn_format_directory_ex(const char *directory, bool check, bool diff) {
  DynSources sources = {0};
  int loaded = tooling_load_ex(directory, &sources, true);
  if (loaded)
    return loaded;
  /* Validate every file first so a malformed file never leaves the module
     partially rewritten. */
  bool malformed = false;
  for (size_t i = 0; i < sources.count; ++i)
    if (!dyn_format_syntax_ok(&sources.items[i], true))
      malformed = true;
  if (malformed) {
    dyn_sources_free(&sources);
    return 1;
  }
  int result = 0;
  for (size_t i = 0; i < sources.count; ++i) {
    char *text = NULL;
    size_t length = 0;
    if (!dyn_format_source(&sources.items[i], &text, &length)) {
      result = 2;
      break;
    }
    if (length != sources.items[i].length ||
        memcmp(text, sources.items[i].text, length)) {
      if (diff) {
        format_print_diff(sources.items[i].path, sources.items[i].text,
                          sources.items[i].length, text, length);
        result = 1;
      } else if (check) {
        fprintf(stderr, "%s: needs formatting\n", sources.items[i].path);
        result = 1;
      } else if (replace_file(&sources.items[i], text, length))
        result = 2;
    }
    free(text);
    if (result == 2)
      break;
  }
  dyn_sources_free(&sources);
  return result;
}

int dyn_format_directory(const char *directory, bool check) {
  return dyn_format_directory_ex(directory, check, false);
}

static bool fmt_skip_dir_name(const char *name) {
  return name[0] == '.' || !strcmp(name, "deps") || !strcmp(name, "build") ||
         !strcmp(name, "node_modules") || !strcmp(name, "target");
}

typedef struct {
  char **items;
  size_t count, capacity;
  bool oom;
} FmtDirList;

static int fmt_dir_cmp(const void *a, const void *b) {
  const char *sa = *(const char *const *)a;
  const char *sb = *(const char *const *)b;
  return strcmp(sa, sb);
}

static void fmt_dir_push(FmtDirList *list, const char *path) {
  if (list->oom) return;
  if (list->count == list->capacity) {
    size_t nc = list->capacity ? list->capacity * 2 : 16;
    char **grown = realloc(list->items, nc * sizeof(*grown));
    if (!grown) { list->oom = true; return; }
    list->items = grown;
    list->capacity = nc;
  }
  char *copy = strdup(path);
  if (!copy) { list->oom = true; return; }
  list->items[list->count++] = copy;
}

static void fmt_walk_dirs(const char *dir, FmtDirList *list, unsigned depth) {
  if (depth > 32 || list->oom) return;
  DIR *d = opendir(dir);
  if (!d) return;
  bool has_dyn = false;
  char **subdirs = NULL;
  size_t sub_count = 0, sub_cap = 0;
  struct dirent *entry;
  while ((entry = readdir(d))) {
    const char *name = entry->d_name;
    size_t n = strlen(name);
    if (n >= 5 && !strcmp(name + n - 4, ".dyn")) {
      if (!strcmp(name, DYN_HARNESS_FILE)) continue;
      char *child = dyn_path_join(dir, name);
      if (!child) { list->oom = true; break; }
      struct stat st;
      bool is_dir = lstat(child, &st) == 0 && S_ISDIR(st.st_mode);
      free(child);
      if (!is_dir) {
        has_dyn = true;
        continue;
      }
    }
    if (fmt_skip_dir_name(name)) continue;
    char *child = dyn_path_join(dir, name);
    if (!child) { list->oom = true; break; }
    struct stat st;
    bool is_dir = lstat(child, &st) == 0 && S_ISDIR(st.st_mode);
    if (is_dir) {
      if (sub_count == sub_cap) {
        size_t nc = sub_cap ? sub_cap * 2 : 8;
        char **grown = realloc(subdirs, nc * sizeof(*grown));
        if (!grown) { free(child); list->oom = true; break; }
        subdirs = grown;
        sub_cap = nc;
      }
      subdirs[sub_count++] = child;
    } else {
      free(child);
    }
  }
  closedir(d);
  if (has_dyn) fmt_dir_push(list, dir);
  if (sub_count > 1) qsort(subdirs, sub_count, sizeof(*subdirs), fmt_dir_cmp);
  for (size_t i = 0; i < sub_count; ++i) {
    fmt_walk_dirs(subdirs[i], list, depth + 1);
    free(subdirs[i]);
  }
  free(subdirs);
}

int dyn_format_tree(const char *directory, bool check, bool diff) {
  FmtDirList dirs = {0};
  fmt_walk_dirs(directory, &dirs, 0);
  if (dirs.oom) {
    for (size_t i = 0; i < dirs.count; ++i) free(dirs.items[i]);
    free(dirs.items);
    fprintf(stderr, "error: out of memory scanning '%s'\n", directory);
    return 2;
  }
  if (dirs.count == 0) {
    free(dirs.items);
    return 0;
  }
  if (dirs.count == 1) {
    int rc = dyn_format_directory_ex(dirs.items[0], check, diff);
    free(dirs.items[0]);
    free(dirs.items);
    return rc;
  }
  qsort(dirs.items, dirs.count, sizeof(*dirs.items), fmt_dir_cmp);
  DynSources *loaded = calloc(dirs.count, sizeof(*loaded));
  if (!loaded) {
    for (size_t i = 0; i < dirs.count; ++i) free(dirs.items[i]);
    free(dirs.items);
    return 2;
  }
  int result = 0;
  bool malformed = false;
  for (size_t d = 0; d < dirs.count; ++d) {
    int rc = tooling_load_ex(dirs.items[d], &loaded[d], true);
    if (rc) {
      result = rc == 1 ? 1 : 2;
      if (result == 2) break;
      malformed = true;
      continue;
    }
    for (size_t i = 0; i < loaded[d].count; ++i)
      if (!dyn_format_syntax_ok(&loaded[d].items[i], true))
        malformed = true;
  }
  if (!result && malformed) result = 1;
  if (!result) {
    for (size_t d = 0; d < dirs.count && result != 2; ++d) {
      for (size_t i = 0; i < loaded[d].count; ++i) {
        char *text = NULL;
        size_t length = 0;
        if (!dyn_format_source(&loaded[d].items[i], &text, &length)) {
          result = 2;
          break;
        }
        if (length != loaded[d].items[i].length ||
            memcmp(text, loaded[d].items[i].text, length)) {
          if (diff) {
            format_print_diff(loaded[d].items[i].path, loaded[d].items[i].text,
                              loaded[d].items[i].length, text, length);
            result = 1;
          } else if (check) {
            fprintf(stderr, "%s: needs formatting\n", loaded[d].items[i].path);
            result = 1;
          } else if (replace_file(&loaded[d].items[i], text, length)) {
            result = 2;
          }
        }
        free(text);
        if (result == 2) break;
      }
    }
  }
  for (size_t d = 0; d < dirs.count; ++d) {
    dyn_sources_free(&loaded[d]);
    free(dirs.items[d]);
  }
  free(loaded);
  free(dirs.items);
  return result;
}

/* Length-delimited strings preserve source comments and escape JSON controls. */
static void docs_quote(FILE *out, const char *text, size_t length) {
  fputc('"', out);
  for (size_t i = 0; i < length; ++i) {
    unsigned char c = (unsigned char)text[i];
    if (c == '"' || c == '\\') {
      fputc('\\', out);
      fputc(c, out);
    } else if (c < 32)
      fprintf(out, "\\u%04x", c);
    else
      fputc(c, out);
  }
  fputc('"', out);
}

/* Optional summaries come from adjacent comments, just like source_comments.
 * Each label occupies one line; full prose remains available in source_comments. */
static void docs_contracts(FILE *out, const char *text, size_t start, size_t end) {
  const char *labels[] = {"Ownership:", "Invalidation:", "Allocation:", "Failure:", "Thread safety:"};
  const char *keys[] = {"ownership", "invalidation", "allocation", "failure", "thread_safety"};
  fputs(",\"contracts\":{", out);
  bool comma = false;
  for (size_t key = 0; key < sizeof(keys) / sizeof(*keys); ++key) {
    for (size_t line = start; line < end;) {
      size_t next = line;
      while (next < end && text[next] != '\n') ++next;
      size_t at = line;
      while (at < next && isspace((unsigned char)text[at])) ++at;
      if (at + 2 <= next && !memcmp(text + at, "//", 2)) at += 2;
      while (at < next && isspace((unsigned char)text[at])) ++at;
      size_t length = strlen(labels[key]);
      if (at + length <= next && !memcmp(text + at, labels[key], length)) {
        at += length;
        while (at < next && isspace((unsigned char)text[at])) ++at;
        size_t stop = next;
        while (stop > at && isspace((unsigned char)text[stop - 1])) --stop;
        if (comma) fputc(',', out);
        comma = true;
        docs_quote(out, keys[key], strlen(keys[key])); fputc(':', out);
        docs_quote(out, text + at, stop - at);
        break;
      }
      line = next + (next < end);
    }
  }
  fputc('}', out);
}

/* An anonymous temporary file in TMPDIR. tmpfile() always uses /tmp. */
static FILE *docs_temporary(void) {
#ifndef _WIN32
  const char *root = getenv("TMPDIR");
  char path[4096];
  if (root && *root && snprintf(path, sizeof(path), "%s/dyn-docs-XXXXXX", root) < (int)sizeof(path)) {
    int descriptor = mkstemp(path);
    if (descriptor >= 0) {
      unlink(path);
      FILE *file = fdopen(descriptor, "w+b");
      if (file) return file;
      close(descriptor);
    }
  }
#endif
  return tmpfile();
}
int dyn_docs_directory(const char *directory, bool json) {
  DynSources sources = {0};
  int loaded = tooling_load(directory, &sources);
  if (loaded)
    return loaded;
  /* Publish only complete output: a later malformed file must not leave a
   * plausible partial index on stdout. Bound memory using a temporary stream. */
  FILE *out = docs_temporary();
  if (!out) { perror("error: create temporary docs output"); dyn_sources_free(&sources); return 2; }
  char *name = dyn_path_basename(directory);
  int result = 0;
  /* "for x86_64-none": shown without its "for ". */
  char targets[1100];
  dyn_module_targets(&sources, targets, sizeof(targets));
  if (targets[0] && strncmp(targets, "for ", 4)) targets[0] = 0;
  if (json) {
    fprintf(out, "{\"schema_version\":1,\"analysis\":\"syntax-only\","
                 "\"target_selection\":\"all-source-files\","
                 "\"source_fingerprint\":\"%016llx\",\"module\":",
            (unsigned long long)dyn_interface_source_hash(&sources));
    docs_quote(out, directory, strlen(directory));
    if (targets[0]) {
      fputs(",\"targets\":", out);
      docs_quote(out, targets + 4, strlen(targets + 4));
    }
    fputs(",\"files\":[", out);
  } else {
    fprintf(out, "# %s\n\n", name ? name : "module");
    if (targets[0]) fprintf(out, "Targets: %s\n\n", targets + 4);
  }
  for (size_t si = 0; si < sources.count; ++si) {
    DynSource *source = &sources.items[si];
    const ExpSnapshotTree *tree = dyn_compact_tree(source);
    if (!tree) { result = 2; break; }
    const ExpNode *nodes = tree->nodes;
    if (json) {
      if (si) fputc(',', out);
      fputs("{\"path\":", out);
      docs_quote(out, source->path, strlen(source->path));
      fputs(",\"target_gates\":[", out);
    } else
      fprintf(out, "## Source: %s\n\n", source->path);
    bool gate_comma = false;
    for (uint32_t fd = nodes[tree->root].first; fd != UINT32_MAX; fd = nodes[fd].next) {
      if (nodes[fd].kind != SRC_FILE_DIRECTIVE) continue;
      for (uint32_t gate = nodes[fd].first; gate != UINT32_MAX; gate = nodes[gate].next) {
        if (nodes[gate].kind != SRC_TARGET) continue;
        uint32_t at = nodes[gate].start, end = nodes[gate].end;
        if (json) {
          if (gate_comma) fputc(',', out);
          docs_quote(out, source->text + at, end - at);
          gate_comma = true;
        } else
          fprintf(out, "Target gate: `%.*s`\n\n", (int)(end - at), source->text + at);
      }
    }
    if (json) fputs("],\"declarations\":[", out);
    bool declaration_comma = false;
    uint32_t cursor = 0;
    unsigned row = 0, column = 0;
    for (uint32_t wrapper = nodes[tree->root].first; wrapper != UINT32_MAX; wrapper = nodes[wrapper].next) {
      uint32_t name = dyn_compact_name(tree, wrapper);
      if (name == UINT32_MAX || !(nodes[wrapper].flags & EXP_PUBLIC)) continue;
      const ExpNode *value = &nodes[nodes[wrapper].first];
      DynDeclarationKind kind;
      switch (value->kind) {
      case SRC_FN: case SRC_EXTERN_FN: kind = DYN_DECL_FUNCTION; break;
      case SRC_STRUCT: kind = DYN_DECL_STRUCT; break;
      case SRC_ENUM: kind = DYN_DECL_ENUM; break;
      case SRC_ALIAS: kind = DYN_DECL_ALIAS; break;
      case SRC_CONST: kind = DYN_DECL_CONSTANT; break;
      default: kind = DYN_DECL_VARIABLE; break;
      }
      uint32_t start = nodes[wrapper].start, end = nodes[wrapper].end;
      if (kind == DYN_DECL_FUNCTION)
        for (uint32_t child = value->first; child != UINT32_MAX; child = nodes[child].next)
          if (nodes[child].kind == SRC_BLOCK) { end = nodes[child].start; break; }
      uint32_t ns = nodes[name].start, ne = nodes[name].end;
      if (start < cursor) { cursor = 0; row = 0; column = 0; }
      for (; cursor < start; ++cursor) {
        if (source->text[cursor] == '\n') { ++row; column = 0; }
        else ++column;
      }
      while (end > start && isspace((unsigned char)source->text[end - 1])) --end;
      /* Adjacent line comments are the contract source, not a second registry. */
      size_t comment = start;
      while (comment && (source->text[comment - 1] == ' ' || source->text[comment - 1] == '\t')) --comment;
      size_t comments_end = comment;
      while (comment && source->text[comment - 1] == '\n') {
        size_t line_end = comment - 1, line = line_end;
        while (line && source->text[line - 1] != '\n') --line;
        size_t first = line;
        while (first < line_end && isspace((unsigned char)source->text[first])) ++first;
        if (first + 2 > line_end || memcmp(source->text + first, "//", 2)) break;
        comment = line;
      }
      if (json) {
        static const char *kinds[] = {"function", "struct", "enum", "alias", "constant", "variable"};
        const char *kind_name = (value->kind == SRC_STRUCT && (value->flags & EXP_UNION)) ? "union" : kinds[kind];
        if (declaration_comma) fputc(',', out);
        declaration_comma = true;
        fputs("{\"name\":", out);
        docs_quote(out, source->text + ns, ne - ns);
        fprintf(out, ",\"kind\":\"%s\",\"line\":%u,\"column\":%u,\"declaration\":",
                kind_name, row + 1, column + 1);
        docs_quote(out, source->text + start, end - start);
        fputs(",\"source_comments\":", out);
        docs_quote(out, source->text + comment, comments_end - comment);
        docs_contracts(out, source->text, comment, comments_end);
        fputc('}', out);
      } else {
        fprintf(out, "[Source](%s#L%u)\n\n", source->path, row + 1);
        for (size_t at = comment; at < comments_end;) {
          size_t line_end = at;
          while (line_end < comments_end && source->text[line_end] != '\n') ++line_end;
          while (at < line_end && isspace((unsigned char)source->text[at])) ++at;
          if (at + 2 <= line_end && !memcmp(source->text + at, "//", 2)) at += 2;
          if (at < line_end && source->text[at] == ' ') ++at;
          fprintf(out, "%.*s\n", (int)(line_end - at), source->text + at);
          at = line_end + 1;
        }
        if (comment < comments_end) fputc('\n', out);
        fprintf(out, "```dyn\n%.*s\n```\n\n", (int)(end - start), source->text + start);
      }
    }
    if (json) fputs("]}", out);
  }
  if (json) fputs("]}\n", out);
  if (ferror(out)) result = 2;
  if (!result) {
    if (fseek(out, 0, SEEK_SET)) result = 2;
    else {
      char buffer[8192];
      size_t length;
      for (;;) {
        length = fread(buffer, 1, sizeof(buffer), out);
        if (length && fwrite(buffer, 1, length, stdout) != length) { result = 2; break; }
        if (ferror(out) || feof(out)) break;
      }
      if (ferror(out) || fflush(stdout)) result = 2;
    }
  }
  fclose(out);
  free(name);
  dyn_sources_free(&sources);
  return result;
}

#ifndef _WIN32
static bool contains_icase(const char *haystack, const char *needle) {
  size_t nlen = strlen(needle);
  if (!nlen) return true;
  for (const char *h = haystack; *h; ++h) {
    size_t i = 0;
    while (i < nlen && h[i] && tolower((unsigned char)h[i]) == tolower((unsigned char)needle[i])) ++i;
    if (i == nlen) return true;
  }
  return false;
}

typedef struct {
  char **items;
  size_t count, capacity;
} DocsModules;

static void docs_collect_modules(const char *fs_dir, const char *mod_path, DocsModules *out, unsigned depth) {
  if (depth >= 64) return;
  DIR *d = opendir(fs_dir);
  if (!d) return;
  bool has_dyn = false;
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL) {
    if (ent->d_name[0] == '.') continue;
    size_t nlen = strlen(ent->d_name);
    if (nlen > 4 && !strcmp(ent->d_name + nlen - 4, ".dyn") &&
        !(nlen > 9 && !strcmp(ent->d_name + nlen - 9, "_test.dyn")) &&
        !(nlen > 12 && !strcmp(ent->d_name + nlen - 12, "_checker.dyn"))) {
      has_dyn = true;
      continue;
    }
    char sub_fs[4096], sub_mod[512];
    if (snprintf(sub_fs, sizeof(sub_fs), "%s/%s", fs_dir, ent->d_name) >= (int)sizeof(sub_fs)) continue;
    struct stat st;
    if (lstat(sub_fs, &st) == 0 && S_ISDIR(st.st_mode)) {
      if (snprintf(sub_mod, sizeof(sub_mod), "%s/%s", mod_path, ent->d_name) < (int)sizeof(sub_mod))
        docs_collect_modules(sub_fs, sub_mod, out, depth + 1);
    }
  }
  closedir(d);
  if (has_dyn) {
    if (out->count == out->capacity) {
      size_t next = out->capacity ? out->capacity * 2 : 64;
      char **grown = realloc(out->items, next * sizeof(*grown));
      if (!grown) return;
      out->items = grown;
      out->capacity = next;
    }
    char *copy = strdup(mod_path);
    if (copy) out->items[out->count++] = copy;
  }
}

static int docs_cmp_str(const void *a, const void *b) {
  return strcmp(*(const char *const *)a, *(const char *const *)b);
}
#endif

int dyn_docs_list(const char *search) {
#ifdef _WIN32
  (void)search;
  fprintf(stderr, "error: docs requires a module name, directory, or .dyn file\n");
  return 2;
#else
  static const struct { const char *query; const char *suffix; } probes[] = {
    {"core/bytes", "/core/bytes"},
    {"std/io", "/std/io"},
    {"core/", "/core"},
    {"std/", "/std"},
    {"core", "/core"},
    {"std", "/std"},
  };
  char *probe = NULL;
  for (size_t i = 0; i < sizeof(probes) / sizeof(*probes); ++i) {
    char *candidate = dyn_module_resolve_sdk(probes[i].query);
    if (!candidate) continue;
    size_t plen = strlen(candidate);
    while (plen > 1 && candidate[plen - 1] == '/') candidate[--plen] = '\0';
    size_t slen = strlen(probes[i].suffix);
    if (plen > slen && !strcmp(candidate + plen - slen, probes[i].suffix)) {
      candidate[plen - slen] = '\0';
      probe = candidate;
      break;
    }
    free(candidate);
  }
  if (!probe) {
    fprintf(stderr, "error: cannot locate Dyn SDK\n");
    return 2;
  }
  static const char *const layers[] = {"core", "std", "vendor"};
  DocsModules mods = {0};
  for (size_t i = 0; i < sizeof(layers) / sizeof(*layers); ++i) {
    char layer_dir[4096];
    if (snprintf(layer_dir, sizeof(layer_dir), "%s/%s", probe, layers[i]) < (int)sizeof(layer_dir))
      docs_collect_modules(layer_dir, layers[i], &mods, 0);
  }
  qsort(mods.items, mods.count, sizeof(*mods.items), docs_cmp_str);
  if (!search || !*search) {
    for (size_t i = 0; i < mods.count; ++i) puts(mods.items[i]);
  } else {
    size_t hits = 0;
    for (size_t i = 0; i < mods.count; ++i) {
      if (contains_icase(mods.items[i], search)) {
        printf("%s\n", mods.items[i]);
        ++hits;
      }
      char mod_dir[4096];
      if (snprintf(mod_dir, sizeof(mod_dir), "%s/%s", probe, mods.items[i]) >= (int)sizeof(mod_dir)) continue;
      DIR *d = opendir(mod_dir);
      if (!d) continue;
      struct dirent *ent;
      while ((ent = readdir(d)) != NULL) {
        size_t nlen = strlen(ent->d_name);
        if (nlen <= 4 || strcmp(ent->d_name + nlen - 4, ".dyn")) continue;
        char fpath[4096];
        if (snprintf(fpath, sizeof(fpath), "%s/%s", mod_dir, ent->d_name) >= (int)sizeof(fpath)) continue;
        FILE *f = fopen(fpath, "rb");
        if (!f) continue;
        char line[1024];
        while (fgets(line, sizeof(line), f)) {
          if (strncmp(line, "pub ", 4)) continue;
          size_t ll = strlen(line);
          while (ll && (line[ll - 1] == '\n' || line[ll - 1] == '\r' || line[ll - 1] == '{' || line[ll - 1] == ' '))
            line[--ll] = '\0';
          if (contains_icase(line, search)) {
            printf("%s: %s\n", mods.items[i], line + 4);
            ++hits;
          }
        }
        fclose(f);
      }
      closedir(d);
    }
    if (!hits) fprintf(stderr, "no SDK modules or declarations matched '%s'\n", search);
  }
  for (size_t i = 0; i < mods.count; ++i) free(mods.items[i]);
  free(mods.items);
  free(probe);
  return 0;
#endif
}
