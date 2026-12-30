#include "sema_internal.h"


/* How errors are being reported in the analysis running on this thread.
   dyn_sema_base resets it, so nothing carries over from an earlier analysis
   (the language server analyzes many times on one thread). */
DYN_THREAD_LOCAL SemaReport sema_report;
/* Set on a thread that checks function bodies for sema_parallel. What only
   the driver's thread may do (create instances, lower an instance's body,
   add reflection strings, grow a shared array past the worker's region)
   abandons the function there; the driver checks it again in order. */
DYN_THREAD_LOCAL SemaWork *sema_work;
/* dyn_type_format_qualified: struct and enum names keep their module prefix. */
static DYN_THREAD_LOCAL bool type_names_qualified;
/* A worker records each type it creates, in order: kind 0 pointer, 1 array, 2 slice, 3 function. */
/* Errors inside a module with no source file for the target all share that
   cause: report it once per module instead of every missing name. */
static bool target_gap_reported(DynSpan span, const DynSource *s) {
  char name[4096];
  if (!dyn_source_target_gap(s, span.start_byte, name, sizeof(name))) return false;
  if (!strcmp(sema_report.gap_module, name)) return true;
  memcpy(sema_report.gap_module, name, strlen(name) + 1);
  char message[5300];
  if (!dyn_source_target_message(s, span.start_byte, message, sizeof(message)))
    snprintf(message, sizeof(message), "%s is not available for target %s", name, dyn_context_target(&s->context)->name);
  dyn_diagnostic_source("error", s, span.start_byte, span.end_byte, message);
  return true;
}
static int assert_value(DynAstProgram *a, DynExprId id, unsigned depth);
static bool span_in_library(const DynSource *s, DynSpan span) {
  const char *path, *text;
  size_t length, at;
  dyn_source_position(s, span.start_byte, &path, &text, &length, &at);
  return dyn_path_in_library(path);
}
void sema_error_span(DynSpan span, const DynSource *s, unsigned *e,
                       const char *m) {
  ++*e;
  /* A parallel worker's error only sends the function back to be checked
     serially, which reports it; locating it here would scan the source. */
  if (sema_work) return;
  if (sema_report.assert_failed) return;
  /* A type already reported as unknown shows as <error>: what follows from
     it adds nothing the reader can act on. */
  if (*e > 1 && strstr(m, "<error>")) return;
  if (sema_report.has_member_override &&
      span.start_byte == sema_report.member_target_span.start_byte &&
      span.end_byte == sema_report.member_target_span.end_byte)
    span = sema_report.member_override_span;
  if (target_gap_reported(span, s)) return;
  if (sema_report.has_origin && span_in_library(s, span)) {
    dyn_diagnostic_source("error", s, sema_report.origin.start_byte, sema_report.origin.end_byte, m);
    dyn_diagnostic_source("note", s, span.start_byte, span.end_byte, "reported inside the library here");
  } else {
    dyn_diagnostic_source("error", s, span.start_byte, span.end_byte, m);
  }
  for (uint32_t d = sema_report.comptime_depth, shown = 0; d > 0 && shown < 4; --d, ++shown) {
    const SemaComptimeFrame *cf = &sema_report.comptime_stack[d - 1];
    if (cf->desc[0])
      dyn_diagnostic_source("note", s, cf->span.start_byte, cf->span.end_byte, cf->desc);
  }
}
/* A worker checking a body in parallel fails the program on it, rather
   than taking it as an ordinary error to check again serially. */
static void error_out_of_memory(DynSpan span, const DynSource *s, unsigned *e) {
  if (sema_work) sema_work_out_of_memory();
  sema_error_span(span, s, e, "out of memory");
}
static void note_span(DynSpan span, const DynSource *s, const char *m) {
  char name[4096];
  /* A note belongs to an error, which a parallel worker leaves to the
     serial check that follows: that check reports both. */
  if (sema_work) return;
  if (dyn_source_target_gap(s, span.start_byte, name, sizeof(name))) return;
  dyn_diagnostic_source("note", s, span.start_byte, span.end_byte, m);
}
void sema_display_type_name(DynAstProgram *a, DynType t, const DynSource *s,
                              char *out, size_t cap);
/* An error whose message names what the reader wrote: a name, a type, a value. */
void sema_error_format(DynSpan span, const DynSource *s, unsigned *e, const char *format, ...) {
  char message[1024];
  va_list arguments;
  va_start(arguments, format);
  vsnprintf(message, sizeof(message), format, arguments);
  va_end(arguments);
  sema_error_span(span, s, e, message);
}
/* An error about a literal that does not fit the type its context expects. */
static void error_literal(DynAstProgram *a, DynSpan span, const DynSource *s, unsigned *e,
                          const char *m, DynType expected) {
  char want[384];
  sema_display_type_name(a, expected, s, want, sizeof(want));
  int length = (int)(span.end_byte - span.start_byte);
  if (length > 64) length = 64;
  sema_error_format(span, s, e, "%s %s: %.*s does not fit", m, want, length, s->text + span.start_byte);
}
DynAstPointer *sema_pointer_info(DynAstProgram *a, DynType t);
/* The directory of the module that declares the struct or enum t is built
   on, such as std/thread/posix, or false. */
static bool type_module(DynAstProgram *a, DynType t, const DynSource *s, char *out, size_t capacity) {
  for (unsigned depth = 0; depth < 8; ++depth) {
    if (dyn_type_is_pointer(t) && sema_pointer_info(a, t)) t = sema_pointer_info(a, t)->pointee;
    else if (dyn_type_is_slice(t) && t - DYN_TYPE_SLICE_BASE < a->slice_count) t = a->slices[t - DYN_TYPE_SLICE_BASE].element;
    else if (dyn_type_is_array(t) && t - DYN_TYPE_ARRAY_BASE < a->array_count) t = a->arrays[t - DYN_TYPE_ARRAY_BASE].element;
    else break;
  }
  DynSpan name;
  if (dyn_type_is_struct(t) && t - DYN_TYPE_STRUCT_BASE < a->struct_count) name = a->structs[t - DYN_TYPE_STRUCT_BASE].name;
  else if (dyn_type_is_enum(t) && t - DYN_TYPE_ENUM_BASE < a->enum_count) name = a->enums[t - DYN_TYPE_ENUM_BASE].name;
  else return false;
  const char *path, *text;
  size_t length, offset;
  dyn_source_position(s, name.start_byte, &path, &text, &length, &offset);
  if (!path) return false;
  const char *slash = strrchr(path, '/'), *start = path;
  if (!slash) return false;
  /* SDK modules by their import path: std/..., heap/..., core/... */
  static const char *const layers[] = {"/std/", "/heap/", "/core/", "/vendor/"};
  for (size_t i = 0; i < sizeof(layers) / sizeof(layers[0]); ++i) {
    const char *found = NULL;
    for (const char *at = strstr(path, layers[i]); at && at < slash; at = strstr(at + 1, layers[i])) found = at;
    if (found) {
      start = found + 1;
      break;
    }
  }
  if (start == path && path[0] == '.' && path[1] == '/') start = path + 2;
  return (size_t)snprintf(out, capacity, "%.*s", (int)(slash - start), start) < capacity;
}
/* Both types' names for a mismatch. Two types that print alike, such as
   thread.Thread and posix.Thread, each name the module that declares them. */
static void display_type_pair(DynAstProgram *a, DynType expected, DynType found, const DynSource *s, char *want,
                              char *got, size_t capacity) {
  sema_display_type_name(a, expected, s, want, capacity);
  sema_display_type_name(a, found, s, got, capacity);
  char from[256], to[256];
  if (expected == found || strcmp(want, got) || !type_module(a, expected, s, from, sizeof(from)) ||
      !type_module(a, found, s, to, sizeof(to)) || !strcmp(from, to))
    return;
  size_t used = strlen(want);
  snprintf(want + used, capacity - used, " from %s", from);
  used = strlen(got);
  snprintf(got + used, capacity - used, " from %s", to);
}
static void error_types(DynAstProgram *a, DynSpan span, const DynSource *s,
                        unsigned *e, const char *m, DynType expected,
                        DynType found) {
  char detail[1024], want[384], got[384];
  display_type_pair(a, expected, found, s, want, got, sizeof(want));
  snprintf(detail, sizeof(detail), "%s (expected %s, found %s)", m, want, got);
  sema_error_span(span, s, e, detail);
}

/* A wrong argument count, with the signature that was wanted:
   "add takes 2 arguments (a: i32, b: i32), got 1". */
static void error_argument_count(DynAstProgram *a, DynSpan call, const DynSource *s, unsigned *e,
                                 const DynAstFn *callee, uint32_t given) {
  char message[1024], type[256];
  /* The name as the call wrote it, such as strings.clone: an imported
     function's own name is internal. */
  const char *path, *original;
  size_t original_length, at;
  dyn_source_position(s, call.start_byte, &path, &original, &original_length, &at);
  size_t name_end = at;
  while (name_end < original_length && name_end - at < 64 && original[name_end] != '(' && original[name_end] != '\n')
    ++name_end;
  int name = (int)(name_end - at);
  size_t used = (size_t)snprintf(message, sizeof(message), "%.*s takes %u argument%s%s (", name,
                                 original + at, callee->param_count,
                                 callee->param_count == 1 ? "" : "s", callee->variadic ? " or more" : "");
  for (uint32_t i = 0; i < callee->param_count && used < sizeof(message); ++i) {
    const DynAstParam *param = &a->params[callee->param_start + i];
    sema_display_type_name(a, param->type, s, type, sizeof(type));
    int length = (int)(param->name.end_byte - param->name.start_byte);
    used += (size_t)snprintf(message + used, sizeof(message) - used, "%s%.*s: %s", i ? ", " : "",
                             length > 64 ? 64 : length, s->text + param->name.start_byte, type);
  }
  if (used < sizeof(message)) snprintf(message + used, sizeof(message) - used, "), got %u", given);
  sema_error_span(call, s, e, message);
}

/* An array passed where a slice of its elements goes: name the slice, and
   offer [..] when the argument is storage that can be sliced. */
static bool error_array_argument(DynAstProgram *a, DynExprId argument, const DynSource *s, unsigned *e,
                                 DynType expected, DynType found);

DynType sema_underlying_type(DynAstProgram *a, DynType t) {
  (void)a;
  return t;
}
static bool error_array_argument(DynAstProgram *a, DynExprId argument, const DynSource *s, unsigned *e,
                                 DynType expected, DynType found) {
  if (!dyn_type_is_slice(expected) || !dyn_type_is_array(found)) return false;
  if (expected - DYN_TYPE_SLICE_BASE >= a->slice_count || found - DYN_TYPE_ARRAY_BASE >= a->array_count) return false;
  if (a->slices[expected - DYN_TYPE_SLICE_BASE].element != a->arrays[found - DYN_TYPE_ARRAY_BASE].element)
    return false;
  const DynAstExpr *x = &a->expressions[argument];
  char message[1024], want[384], got[384];
  sema_display_type_name(a, expected, s, want, sizeof(want));
  sema_display_type_name(a, found, s, got, sizeof(got));
  int length = (int)(x->span.end_byte - x->span.start_byte);
  bool storage = x->kind == DYN_EXPR_NAME || x->kind == DYN_EXPR_FIELD || x->kind == DYN_EXPR_INDEX;
  if (storage && length <= 64) {
    snprintf(message, sizeof(message), "function argument type mismatch (expected %s, found %s): pass a slice, %.*s[..]",
             want, got, length, s->text + x->span.start_byte);
    dyn_diagnostic_fix(s, x->span.start_byte, x->span.end_byte, x->span.end_byte, "[..]", true);
  } else
    snprintf(message, sizeof(message), "function argument type mismatch (expected %s, found %s): pass a slice of the array with [..]",
             want, got);
  sema_error_span(x->span, s, e, message);
  return true;
}
static bool fits_argument(Sema *sema, DynAstProgram *a, DynType value, DynType target);
DynAstPointer *sema_pointer_info(DynAstProgram *a, DynType t);
/* A struct, or a pointer to one, passed where the type of exactly one of its
   fields goes, such as a DirectoryEntry for a path: "did you mean
   entry.name?", with a fix that adds the field. */
static bool error_field_argument(Sema *sema, DynAstProgram *a, DynExprId argument, const DynSource *s,
                                 unsigned *e, DynType expected, DynType found) {
  DynType holder = found;
  DynAstPointer *pointer = dyn_type_is_pointer(found) ? sema_pointer_info(a, found) : NULL;
  if (pointer) holder = pointer->pointee;
  if (!dyn_type_is_struct(holder) || holder - DYN_TYPE_STRUCT_BASE >= a->struct_count) return false;
  const DynAstStruct *st = &a->structs[holder - DYN_TYPE_STRUCT_BASE];
  if (st->is_template) return false;
  const DynAstField *match = NULL;
  for (uint32_t i = 0; i < st->field_count; ++i) {
    const DynAstField *field = &a->fields[st->field_start + i];
    if (!fits_argument(sema, a, field->type, expected)) continue;
    if (match) return false;
    match = field;
  }
  if (!match) return false;
  const DynAstExpr *x = &a->expressions[argument];
  int length = (int)(x->span.end_byte - x->span.start_byte);
  int field_length = (int)(match->name.end_byte - match->name.start_byte);
  if (length > 64 || field_length > 64) return false;
  char message[1024], want[384], got[384], suffix[80];
  sema_display_type_name(a, expected, s, want, sizeof(want));
  sema_display_type_name(a, found, s, got, sizeof(got));
  bool simple = x->kind == DYN_EXPR_NAME || x->kind == DYN_EXPR_FIELD || x->kind == DYN_EXPR_INDEX;
  if (simple) {
    snprintf(message, sizeof(message), "function argument type mismatch (expected %s, found %s): did you mean %.*s.%.*s?",
             want, got, length, s->text + x->span.start_byte, field_length, s->text + match->name.start_byte);
    snprintf(suffix, sizeof(suffix), ".%.*s", field_length, s->text + match->name.start_byte);
    dyn_diagnostic_fix(s, x->span.start_byte, x->span.end_byte, x->span.end_byte, suffix, true);
  } else
    snprintf(message, sizeof(message), "function argument type mismatch (expected %s, found %s): did you mean its field %.*s?",
             want, got, field_length, s->text + match->name.start_byte);
  sema_error_span(x->span, s, e, message);
  return true;
}
static void error_value_types(Sema *sema, DynAstProgram *a, DynSpan span, DynExprId value, const DynSource *s,
                              unsigned *e, const char *m, DynType expected, DynType found);
/* A fix for text sema did not rewrite: module qualifiers are respelled in
   sema's text, and an edit inside one would land off by the difference.
   Nothing when the bytes around start..end differ from the file's. */
static void fix_verbatim(const DynSource *s, size_t at, size_t start, size_t end, const char *replacement) {
  size_t from = start ? start - 1 : start, to = end < s->length ? end + 1 : end, length;
  const char *written = dyn_source_written(s, from, to, &length);
  if (length != to - from || memcmp(written, s->text + from, length)) return;
  dyn_diagnostic_fix(s, at, start, end, replacement, true);
}
static bool type_is_plain_integer(DynType t) {
  return t >= DYN_TYPE_I8 && t <= DYN_TYPE_USIZE;
}
/* A thread entry from before preview 71, fn(*C) isize, passed where
   fn(*C) goes: the fix drops the return type from the entry's signature.
   Its `return 0`s are fixed where they then fail. */
static void entry_return_fix(DynAstProgram *a, DynExprId argument, const DynSource *s, DynType expected,
                             DynType found) {
  const DynAstExpr *x = &a->expressions[argument];
  /* A function value is a pointer to its function type. */
  DynAstPointer *want_pointer = dyn_type_is_pointer(expected) ? sema_pointer_info(a, expected) : NULL,
                *got_pointer = dyn_type_is_pointer(found) ? sema_pointer_info(a, found) : NULL;
  if (want_pointer) expected = want_pointer->pointee;
  if (got_pointer) found = got_pointer->pointee;
  if (x->kind != DYN_EXPR_FUNCTION || !dyn_type_is_function(expected) || !dyn_type_is_function(found) ||
      x->integer >= a->function_count)
    return;
  const DynAstFnType *want = &a->fn_types[expected - DYN_TYPE_FN_BASE], *got = &a->fn_types[found - DYN_TYPE_FN_BASE];
  if (want->return_type != DYN_TYPE_VOID || !type_is_plain_integer(got->return_type) ||
      want->param_count != got->param_count || want->variadic != got->variadic)
    return;
  for (uint32_t i = 0; i < want->param_count; ++i)
    if (a->fn_type_params[want->param_start + i] != a->fn_type_params[got->param_start + i]) return;
  const DynAstFn *fn = &a->functions[x->integer];
  if (fn->is_instance || fn->is_generic || fn->foreign || span_in_library(s, fn->name)) return;
  /* fn name(parameters) T { */
  size_t at = fn->name.end_byte, end = fn->span.end_byte, depth = 0;
  while (at < end && s->text[at] != '(') ++at;
  for (; at < end; ++at) {
    if (s->text[at] == '(') ++depth;
    else if (s->text[at] == ')' && !--depth) break;
  }
  if (at >= end) return;
  size_t type = ++at;
  while (type < end && s->text[type] == ' ') ++type;
  size_t brace = type;
  while (brace < end && ((s->text[brace] >= 'a' && s->text[brace] <= 'z') || (s->text[brace] >= '0' && s->text[brace] <= '9')))
    ++brace;
  if (brace == type || brace >= end) return;
  size_t open = brace;
  while (open < end && s->text[open] == ' ') ++open;
  if (open >= end || s->text[open] != '{') return;
  fix_verbatim(s, x->span.start_byte, at, open, " ");
}
static void error_argument(Sema *sema, DynAstProgram *a, const DynSource *s, unsigned *e, DynExprId argument,
                           DynType expected, DynType found) {
  if (error_array_argument(a, argument, s, e, expected, found)) return;
  if (error_field_argument(sema, a, argument, s, e, expected, found)) return;
  if (!sema_work) entry_return_fix(a, argument, s, expected, found);
  error_value_types(sema, a, a->expressions[argument].span, argument, s, e, "function argument type mismatch",
                    expected, found);
}
/* Two neighboring arguments that each fit the other's parameter:
   "arguments 1 and 2 look swapped (expected *Arena, *Status; found *Status,
   *Arena)", with a suggestion that swaps their text. */
static void error_swapped_arguments(DynAstProgram *a, const DynSource *s, unsigned *e, DynExprId first,
                                    DynExprId second, uint32_t position, DynType first_type,
                                    DynType second_type) {
  DynSpan left = a->expressions[first].span, right = a->expressions[second].span;
  char message[1024], want_first[200], want_second[200], replacement[256];
  sema_display_type_name(a, first_type, s, want_first, sizeof(want_first));
  sema_display_type_name(a, second_type, s, want_second, sizeof(want_second));
  snprintf(message, sizeof(message),
           "function arguments %u and %u look swapped (expected %s, %s; found %s, %s)", position + 1,
           position + 2, want_first, want_second, want_second, want_first);
  size_t left_length = left.end_byte - left.start_byte, right_length = right.end_byte - right.start_byte;
  size_t middle_length = right.start_byte - left.end_byte;
  if (left.end_byte <= right.start_byte && left_length + middle_length + right_length < sizeof(replacement)) {
    memcpy(replacement, s->text + right.start_byte, right_length);
    memcpy(replacement + right_length, s->text + left.end_byte, middle_length);
    memcpy(replacement + right_length + middle_length, s->text + left.start_byte, left_length);
    replacement[left_length + middle_length + right_length] = 0;
    dyn_diagnostic_fix(s, left.start_byte, left.start_byte, right.end_byte, replacement, false);
  }
  DynSpan both = left;
  both.end_byte = right.end_byte;
  sema_error_span(both, s, e, message);
}
bool sema_integer(Sema *sema, DynType t) {
  t = sema_underlying_type(sema->program, t);
  return (t >= DYN_TYPE_I8 && t <= DYN_TYPE_USIZE) || t == DYN_TYPE_I128 || t == DYN_TYPE_U128;
}
static bool signed_int(Sema *sema, DynType t) {
  t = sema_underlying_type(sema->program, t);
  return (t >= DYN_TYPE_I8 && t <= DYN_TYPE_I64) || t == DYN_TYPE_ISIZE || t == DYN_TYPE_I128;
}
static bool numeric(Sema *sema, DynType t) {
  t = sema_underlying_type(sema->program, t);
  return sema_integer(sema, t) || t == DYN_TYPE_F32 || t == DYN_TYPE_F64;
}

/* Full source span for expressions whose own span only covers a trailing
   token (such as DYN_EXPR_FIELD, which stores only the field name). */
static DynSpan expr_full_span(const DynAstProgram *a, DynExprId id, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count) return (DynSpan){0, 0};
  const DynAstExpr *e = &a->expressions[id];
  DynSpan sp = e->span;
  if (depth < 32 && e->kind == DYN_EXPR_FIELD && e->left != DYN_NO_EXPR) {
    DynSpan left = expr_full_span(a, e->left, depth + 1);
    if (left.start_byte < sp.start_byte) sp.start_byte = left.start_byte;
  }
  return sp;
}
/* The span of an expression as written, closing brackets included: a call's
   own span covers only its name, so it grows to its arguments and the ')'
   after them, and an index grows to its ']'. */
static DynSpan expr_written_span(const DynAstProgram *a, const DynSource *s, DynExprId id, unsigned depth) {
  DynSpan sp = expr_full_span(a, id, depth);
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth >= 32 || sp.end_byte == 0) return sp;
  const DynAstExpr *e = &a->expressions[id];
  char close = 0;
  if (e->kind == DYN_EXPR_CALL) {
    close = ')';
    for (uint32_t i = 0; i < e->item_count; ++i) {
      DynSpan argument = expr_written_span(a, s, a->items[e->item_start + i].expression, depth + 1);
      if (argument.end_byte > sp.end_byte) sp.end_byte = argument.end_byte;
    }
  } else if (e->kind == DYN_EXPR_INDEX && e->right != DYN_NO_EXPR) {
    close = ']';
    DynSpan index = expr_written_span(a, s, e->right, depth + 1);
    if (index.end_byte > sp.end_byte) sp.end_byte = index.end_byte;
  }
  if (!close) return sp;
  /* Skip type arguments, an empty argument list's '(', trailing commas and
     spaces; stop at the closing bracket or anything unexpected. */
  size_t at = sp.end_byte, nesting = 0;
  while (at < s->length) {
    char c = s->text[at];
    if (c == close && nesting == 0) {
      sp.end_byte = (uint32_t)(at + 1);
      break;
    }
    if (c == '<') ++nesting;
    else if (c == '>' && nesting > 0) --nesting;
    else if (!(nesting > 0 || c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == ',' || (c == '(' && close == ')')))
      break;
    ++at;
  }
  return sp;
}
/* A value of one number type where another goes: the message shows the
   #cast that converts it, and suggests it when value is not a literal (a
   literal that does not fit wants a different literal or type instead).
   Other types get the plain mismatch. */
static void error_value_types(Sema *sema, DynAstProgram *a, DynSpan span, DynExprId value, const DynSource *s,
                              unsigned *e, const char *m, DynType expected, DynType found) {
  if (!numeric(sema, expected) || !numeric(sema, found) || value == DYN_NO_EXPR) {
    error_types(a, span, s, e, m, expected, found);
    return;
  }
  char want[384], got[384];
  display_type_pair(a, expected, found, s, want, got, sizeof(want));
  DynSpan written = expr_written_span(a, s, value, 0);
  /* The text as the program wrote it: a module's source is rewritten with
     mangled names, so read the span back from the original. */
  size_t written_length;
  const char *text = dyn_source_written(s, written.start_byte, written.end_byte, &written_length);
  int length = (int)written_length;
  bool shown = length > 0 && length <= 48 && !memchr(text, '\n', (size_t)length);
  DynExprKind kind = a->expressions[value].kind;
  bool literal = kind == DYN_EXPR_INT || kind == DYN_EXPR_FLOAT || kind == DYN_EXPR_CHAR;
  if (literal) {
    error_types(a, span, s, e, m, expected, found);
    return;
  }
  if (!shown) {
    sema_error_format(span, s, e, "%s (expected %s, found %s): convert with #cast(%s, value)", m, want, got, want);
    return;
  }
  char replacement[512];
  snprintf(replacement, sizeof(replacement), "#cast(%s, %.*s)", want, length, text);
  dyn_diagnostic_fix(s, span.start_byte, written.start_byte, written.end_byte, replacement, false);
  sema_error_format(span, s, e, "%s (expected %s, found %s): write %s", m, want, got, replacement);
}

/* total := 0 makes total an i32, so total += count with a usize count
   would suggest narrowing the count. The fix that keeps the value is to
   declare total as wide as the value: suggest total: usize = 0. */
static bool error_literal_local(Sema *sema, DynAstProgram *a, const DynSource *s, unsigned *e,
                                const DynAstStmt *st, uint32_t local, DynType target, DynType value) {
  if (local == UINT32_MAX || !sema_integer(sema, target) || !sema_integer(sema, value)) return false;
  if (!a->locals[local].from_literal) return false;
  DynExprId literal = a->locals[local].literal;
  if (literal == DYN_NO_EXPR || literal >= a->expression_count) return false;
  DynSpan name = a->locals[local].name, initial = a->expressions[literal].span;
  if (name.end_byte >= initial.start_byte || initial.end_byte > s->length) return false;
  char want[128], got[128], replacement[256], message[640];
  sema_display_type_name(a, value, s, want, sizeof(want));
  sema_display_type_name(a, target, s, got, sizeof(got));
  int name_length = (int)(name.end_byte - name.start_byte);
  int literal_length = (int)(initial.end_byte - initial.start_byte);
  if (name_length > 64 || literal_length > 32) return false;
  snprintf(replacement, sizeof(replacement), ": %s = ", want);
  dyn_diagnostic_fix(s, st->span.start_byte, name.end_byte, initial.start_byte, replacement, false);
  snprintf(message, sizeof(message),
           "assignment type mismatch (expected %s, found %s): %.*s := %.*s gave %.*s type %s; declare it "
           "%.*s: %s = %.*s",
           got, want, name_length, s->text + name.start_byte, literal_length, s->text + initial.start_byte,
           name_length, s->text + name.start_byte, got, name_length, s->text + name.start_byte, want,
           literal_length, s->text + initial.start_byte);
  sema_error_span(st->span, s, e, message);
  return true;
}

static DynExprId copy_untyped(DynAstProgram *a, DynExprId id);
static void type_name_into(DynAstProgram *a, DynType t, const DynSource *s, char *out, size_t cap);
/* == and != on structs. A struct compares when every field is an integer,
   bool, enum without payloads, pointer, or such a struct; a.f == b.f for
   each field, joined by &&. Floats (NaN), slices (contents or identity),
   arrays of comparable elements work; floats, slices, cstr, payload enums, and
   unions stay errors. On failure, *field names the first field
   that does not compare and *field_type its type. */
static bool type_comparable(DynAstProgram *a, DynType type, unsigned depth, DynSpan *field, DynType *field_type);
static bool struct_comparable(DynAstProgram *a, DynType type, unsigned depth, DynSpan *field, DynType *field_type) {
  if (!dyn_type_is_struct(type) || depth > 16) return false;
  const DynAstStruct *st = &a->structs[type - DYN_TYPE_STRUCT_BASE];
  if (st->is_union) return false;
  for (uint32_t i = 0; i < st->field_count; ++i) {
    DynType t = a->fields[st->field_start + i].type;
    DynSpan inner = {0, 0};
    DynType inner_type = DYN_TYPE_ERROR;
    if (!type_comparable(a, t, depth + 1, &inner, &inner_type)) {
      *field = a->fields[st->field_start + i].name;
      *field_type = t;
      return false;
    }
  }
  return true;
}
static bool type_comparable(DynAstProgram *a, DynType type, unsigned depth, DynSpan *field, DynType *field_type) {
  if (depth > 16) return false;
  DynType plain = sema_underlying_type(a, type);
  if ((plain >= DYN_TYPE_I8 && plain <= DYN_TYPE_USIZE) || plain == DYN_TYPE_I128 ||
      plain == DYN_TYPE_U128 || plain == DYN_TYPE_BOOL || plain == DYN_TYPE_RAWPTR ||
      plain == DYN_TYPE_STRING || dyn_type_is_pointer(plain) ||
      (dyn_type_is_enum(plain) && !a->enums[plain - DYN_TYPE_ENUM_BASE].has_payload))
    return true;
  if (dyn_type_is_array(plain))
    return type_comparable(a, a->arrays[plain - DYN_TYPE_ARRAY_BASE].element, depth + 1, field, field_type);
  if (dyn_type_is_struct(plain))
    return struct_comparable(a, plain, depth + 1, field, field_type);
  return false;
}
/* Whether evaluating id twice is the same as once: names, fields, indexes,
   literals and dereferences, with no call that could have an effect. */
bool sema_pure_operand(const DynAstProgram *a, DynExprId id, unsigned depth) {
  if (id == DYN_NO_EXPR) return true;
  if (depth > 32) return false;
  const DynAstExpr *e = &a->expressions[id];
  switch (e->kind) {
  case DYN_EXPR_INT: case DYN_EXPR_INT128: case DYN_EXPR_FLOAT: case DYN_EXPR_BOOL: case DYN_EXPR_CHAR:
  case DYN_EXPR_STRING: case DYN_EXPR_NAME: case DYN_EXPR_GLOBAL: case DYN_EXPR_NIL: case DYN_EXPR_LEN:
  case DYN_EXPR_ENUM: case DYN_EXPR_FIELD: case DYN_EXPR_INDEX: case DYN_EXPR_CONVERT: case DYN_EXPR_CAST:
  case DYN_EXPR_UNARY: case DYN_EXPR_BINARY: case DYN_EXPR_STRUCT: case DYN_EXPR_ARRAY:
    break;
  default:
    return false;
  }
  if (e->kind == DYN_EXPR_ENUM && e->item_count) return false;
  if (!sema_pure_operand(a, e->left, depth + 1) || !sema_pure_operand(a, e->right, depth + 1)) return false;
  if (e->kind == DYN_EXPR_STRUCT || e->kind == DYN_EXPR_ARRAY)
    for (uint32_t i = 0; i < e->item_count; ++i)
      if (!sema_pure_operand(a, a->items[e->item_start + i].expression, depth + 1)) return false;
  return true;
}
/* left.f == right.f for every leaf field of type, joined by && (or
   left.f != right.f joined by || for !=); DYN_NO_EXPR when out of memory. */
DynExprId sema_struct_compare_fields(DynAstProgram *a, DynType type, DynExprId left, DynExprId right,
                                     bool equal, DynSpan span, unsigned depth) {
  const DynAstStruct *st = &a->structs[type - DYN_TYPE_STRUCT_BASE];
  uint32_t field_start = st->field_start, field_count = st->field_count;
  DynExprId result = DYN_NO_EXPR;
  for (uint32_t i = 0; i < field_count; ++i) {
    DynType t = a->fields[field_start + i].type;
    DynExprId l = sema_push_expr(a, (DynAstExpr){.kind = DYN_EXPR_FIELD, .type = t, .left = copy_untyped(a, left),
                                                 .right = DYN_NO_EXPR, .integer = i, .span = span});
    DynExprId r = sema_push_expr(a, (DynAstExpr){.kind = DYN_EXPR_FIELD, .type = t, .left = copy_untyped(a, right),
                                                 .right = DYN_NO_EXPR, .integer = i, .span = span});
    if (l == DYN_NO_EXPR || r == DYN_NO_EXPR) return DYN_NO_EXPR;
    DynExprId compare;
    if (dyn_type_is_struct(sema_underlying_type(a, t)))
      compare = sema_struct_compare_fields(a, sema_underlying_type(a, t), l, r, equal, span, depth + 1);
    else
      compare = sema_push_expr(a, (DynAstExpr){.kind = DYN_EXPR_BINARY, .type = DYN_TYPE_BOOL,
                                               .op = equal ? DYN_OP_EQ : DYN_OP_NE, .left = l, .right = r,
                                               .span = span});
    if (compare == DYN_NO_EXPR) return DYN_NO_EXPR;
    if (result == DYN_NO_EXPR) {
      result = compare;
      continue;
    }
    result = sema_push_expr(a, (DynAstExpr){.kind = DYN_EXPR_BINARY, .type = DYN_TYPE_BOOL,
                                            .op = equal ? DYN_OP_LOGICAL_AND : DYN_OP_LOGICAL_OR, .left = result,
                                            .right = compare, .span = span});
    if (result == DYN_NO_EXPR) return DYN_NO_EXPR;
  }
  if (result == DYN_NO_EXPR) /* A struct with no fields: all values are equal. */
    result = sema_push_expr(a, (DynAstExpr){.kind = DYN_EXPR_BOOL, .type = DYN_TYPE_BOOL, .boolean = equal,
                                            .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .span = span});
  return result;
}
/* Rewrites the struct comparison id in place; false after reporting why
   it cannot compare. */
static bool rewrite_struct_compare(Sema *sema, DynAstProgram *a, DynExprId id, const DynSource *s, unsigned *errors,
                                   DynType type) {
  DynSpan field = {0, 0};
  DynType field_type = DYN_TYPE_ERROR;
  char type_text[128], field_text[128];
  type_name_into(a, type, s, type_text, sizeof(type_text));
  if (!struct_comparable(a, type, 0, &field, &field_type)) {
    if (a->structs[type - DYN_TYPE_STRUCT_BASE].is_union) {
      sema_error_format(a->expressions[id].span, s, errors, "%s is a union; unions are not comparable with ==",
                   type_text);
      return false;
    }
    type_name_into(a, field_type, s, field_text, sizeof(field_text));
    sema_error_format(a->expressions[id].span, s, errors,
                 "%s is not comparable with ==: its field '%.*s' is %s; compare the fields you mean", type_text,
                 (int)(field.end_byte - field.start_byte), s->text + field.start_byte, field_text);
    return false;
  }
  /* Inside a function body, sema_errors.c evaluates both operands once,
     left-to-right, into temps and expands the field-by-field comparison. */
  if (sema->current_function != UINT32_MAX) {
    a->expressions[id].type = DYN_TYPE_BOOL;
    return true;
  }
  DynExprId left = a->expressions[id].left, right = a->expressions[id].right;
  if (!sema_pure_operand(a, left, 0) || !sema_pure_operand(a, right, 0)) {
    sema_error_format(a->expressions[id].span, s, errors,
                 "== on a %s compares field by field, so each side must be a value, not a call: "
                 "store the call's result in a local first",
                 type_text);
    return false;
  }
  DynExprId result = sema_struct_compare_fields(a, type, left, right, a->expressions[id].op == DYN_OP_EQ,
                                                a->expressions[id].span, 0);
  if (result == DYN_NO_EXPR) {
    error_out_of_memory(a->expressions[id].span, s, errors);
    return false;
  }
  a->expressions[id] = a->expressions[result];
  return true;
}

static unsigned name_distance(DynSpan unknown, DynSpan candidate,
                              const DynSource *s) {
  if (!s || !s->text || unknown.end_byte <= unknown.start_byte ||
      unknown.end_byte > s->length || candidate.end_byte <= candidate.start_byte ||
      candidate.end_byte > s->length)
    return UINT_MAX;
  size_t an = 0, bn = candidate.end_byte - candidate.start_byte;
  while (unknown.start_byte + an < unknown.end_byte &&
         (isalnum((unsigned char)s->text[unknown.start_byte + an]) ||
          s->text[unknown.start_byte + an] == '_'))
    ++an;
  if (!an || an > 96 || bn > 96)
    return UINT_MAX;
  unsigned previous[97], current[97];
  for (size_t j = 0; j <= bn; ++j)
    previous[j] = (unsigned)j;
  for (size_t i = 1; i <= an; ++i) {
    current[0] = (unsigned)i;
    for (size_t j = 1; j <= bn; ++j) {
      unsigned cost = s->text[unknown.start_byte + i - 1] ==
                              s->text[candidate.start_byte + j - 1]
                          ? 0u
                          : 1u;
      unsigned insert = current[j - 1] + 1, remove = previous[j] + 1,
               replace = previous[j - 1] + cost;
      current[j] = insert < remove ? insert : remove;
      if (replace < current[j])
        current[j] = replace;
    }
    memcpy(previous, current, (bn + 1) * sizeof(*previous));
  }
  return previous[bn];
}
/* Another language's spelling of true, false or nil, or NULL. */
static const char *foreign_literal(const char *text, size_t length) {
  static const char *const words[][2] = {{"True", "true"}, {"TRUE", "true"}, {"False", "false"},
                                         {"FALSE", "false"}, {"null", "nil"}, {"NULL", "nil"},
                                         {"None", "nil"}, {"nullptr", "nil"}, {"Nil", "nil"},
                                         {"NIL", "nil"}};
  for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); ++i)
    if (strlen(words[i][0]) == length && !memcmp(text, words[i][0], length)) return words[i][1];
  return NULL;
}
static bool suggest_name(const Sema *sema, DynAstProgram *a, DynSpan unknown,
                         const DynSource *s, bool functions, char *message,
                         size_t capacity) {
  if (sema_work) return false;
  if (!s || !s->text || unknown.end_byte <= unknown.start_byte ||
      unknown.end_byte > s->length)
    return false;
  DynSpan best = {0};
  unsigned distance = UINT_MAX;
  if (functions) {
    for (size_t i = 0; i < a->function_count; ++i) {
      unsigned d = name_distance(unknown, a->functions[i].name, s);
      if (d < distance) {
        distance = d;
        best = a->functions[i].name;
      }
    }
  } else {
    for (size_t i = 0; i < a->local_count; ++i)
      if (a->locals[i].active &&
          a->locals[i].owner_function == sema->current_function) {
        unsigned d = name_distance(unknown, a->locals[i].name, s);
        if (d < distance) {
          distance = d;
          best = a->locals[i].name;
        }
      }
    for (size_t i = 0; i < a->global_count; ++i) {
      unsigned d = name_distance(unknown, a->globals[i].name, s);
      if (d < distance) {
        distance = d;
        best = a->globals[i].name;
      }
    }
  }
  if (best.end_byte <= best.start_byte || best.end_byte > s->length)
    return false;
  size_t n = best.end_byte - best.start_byte;
  if (!n || distance > 2)
    return false;
  int length = (int)(unknown.end_byte - unknown.start_byte);
  snprintf(message, capacity, "unknown %s '%.*s'; did you mean '%.*s'?",
           functions ? "function" : "name", length > 64 ? 64 : length, s->text + unknown.start_byte,
           (int)n, s->text + best.start_byte);
  char replacement[128];
  if (n < sizeof(replacement)) {
    memcpy(replacement, s->text + best.start_byte, n);
    replacement[n] = 0;
    dyn_diagnostic_fix(s, unknown.start_byte, unknown.start_byte, unknown.end_byte, replacement, false);
  }
  return true;
}
static bool span_present(DynSpan span) { return span.end_byte > span.start_byte; }
static bool push_loop(Sema *sema, DynAstProgram *a, uint32_t stmt_id,
                      const DynSource *s, unsigned *errors) {
  DynSpan label = a->statements[stmt_id].label;
  DynSpan span = a->statements[stmt_id].span;
  if (span_present(label))
    for (size_t i = 0; i < sema->active_loop_count; ++i) {
      DynSpan prev = a->statements[sema->active_loops[i]].label;
      if (span_present(prev) && dyn_span_text_equal(label, prev, s)) {
        sema_error_span(label, s, errors, "duplicate active loop label");
        note_span(prev, s, "previous label declared here");
        break;
      }
    }
  if (sema->active_loop_count == sema->active_loop_capacity) {
    size_t c = sema->active_loop_capacity ? sema->active_loop_capacity * 2 : 8;
    void *p = realloc(sema->active_loops, c * sizeof(*sema->active_loops));
    if (!p) {
      error_out_of_memory(span, s, errors);
      return false;
    }
    sema->active_loops = p;
    sema->active_loop_capacity = c;
  }
  sema->active_loops[sema->active_loop_count++] = stmt_id;
  return true;
}
static void pop_loop(Sema *sema) {
  if (sema->active_loop_count)
    --sema->active_loop_count;
}
static bool resolve_loop_control(Sema *sema, DynAstProgram *a, DynAstStmt *st,
                                 const DynSource *s, unsigned *errors) {
  if (!sema->active_loop_count) {
    sema_error_span(st->span, s, errors,
               st->kind == DYN_STMT_BREAK ? "break requires enclosing loop"
                                          : "continue requires enclosing loop");
    return false;
  }
  if (!span_present(st->control_label)) {
    DynAstStmt *target = &a->statements[sema->active_loops[sema->active_loop_count - 1]];
    st->target_loop_id = target->loop_id;
    if (st->kind == DYN_STMT_BREAK)
      target->for_broken = true;
    return true;
  }
  for (size_t i = sema->active_loop_count; i > 0; --i) {
    DynAstStmt *target = &a->statements[sema->active_loops[i - 1]];
    if (span_present(target->label) &&
        dyn_span_text_equal(st->control_label, target->label, s)) {
      st->target_loop_id = target->loop_id;
      if (st->kind == DYN_STMT_BREAK)
        target->for_broken = true;
      return true;
    }
  }
  sema_error_span(st->control_label, s, errors, "unknown active loop label");
  return false;
}
bool sema_reserve_local(DynAstProgram *a) {
  if (a->local_count < a->local_capacity)
    return true;
  SEMA_SERIAL_ONLY(return false);
  size_t c = a->local_capacity ? a->local_capacity * 2 : 16;
  DynAstLocal *p = realloc(a->locals, c * sizeof(*a->locals));
  if (!p) {
    a->allocation_failed = true;
    return false;
  }
  memset(p + a->local_capacity, 0, (c - a->local_capacity) * sizeof(*a->locals));
  a->locals = p;
  a->local_capacity = c;
  return true;
}
static bool sema_reserve_expr(DynAstProgram *a) {
  if (a->expression_count < a->expression_capacity)
    return true;
  SEMA_SERIAL_ONLY(return false);
  size_t c = a->expression_capacity ? a->expression_capacity * 2 : 32;
  void *p = realloc(a->expressions, c * sizeof(*a->expressions));
  if (!p) {
    a->allocation_failed = true;
    return false;
  }
  a->expressions = p;
  a->expression_capacity = c;
  return true;
}
#define reserve_expr sema_reserve_expr
static inline uint64_t sema_bytes_hash(const char *p, size_t len) {
  uint64_t hash = UINT64_C(14695981039346656037);
  for (size_t i = 0; i < len; ++i)
    hash = (hash ^ (unsigned char)p[i]) * UINT64_C(1099511628211);
  return hash;
}
static inline uint64_t sema_mix_mod(uint64_t h, uint32_t mod_id) {
  h ^= (uint64_t)mod_id * UINT64_C(0x9e3779b97f4a7c15);
  h ^= h >> 30;
  h *= UINT64_C(0xbf58476d1ce4e5b9);
  return h ^ (h >> 27);
}
static uint64_t sema_name_hash(DynSpan name, const DynSource *source) {
  return sema_bytes_hash(source->text + name.start_byte, name.end_byte - name.start_byte);
}
static bool sema_names_build(SemaNames *index, DynAstProgram *a,
                             const DynSource *source, bool functions) {
  size_t count = functions ? a->function_count : a->global_count;
  if (!count)
    return true;
  size_t capacity = 16;
  while (capacity < count * 2)
    capacity *= 2;
  index->buckets = calloc(capacity, sizeof(*index->buckets));
  index->next = calloc(count, sizeof(*index->next));
  bool mod_table = source->modules.count > 0;
  index->mods = mod_table ? malloc(count * sizeof(*index->mods)) : NULL;
  index->has_prelude = false;
  if (!index->buckets || !index->next || (mod_table && !index->mods))
    return false;
  index->mask = capacity - 1;
  /* Insert backwards to preserve declaration-order lookup for duplicate errors.
   */
  for (size_t i = count; i-- > 0;) {
    DynSpan name = functions ? a->functions[i].name : a->globals[i].name;
    uint64_t h = sema_name_hash(name, source);
    if (mod_table) {
      uint32_t dm = dyn_source_module_at(source, name.start_byte);
      index->mods[i] = dm;
      if (dm == DYN_MODULE_PRELUDE) index->has_prelude = true;
      h = sema_mix_mod(h, dm);
    }
    size_t bucket = (size_t)h & index->mask;
    index->next[i] = index->buckets[bucket];
    index->buckets[bucket] = (uint32_t)i + 1;
  }
  return true;
}
static uint32_t sema_name_lookup(SemaNames *index, DynAstProgram *a,
                                 DynSpan name, const DynSource *source,
                                 bool functions) {
  if (!index->buckets)
    return UINT32_MAX;
  if (source->modules.count) {
    uint32_t use_mod;
    const char *un;
    size_t ul;
    if (!dyn_source_resolve_name(source, name.start_byte, name.end_byte, &use_mod, &un, &ul))
      return UINT32_MAX;
    uint64_t base_h = sema_bytes_hash(un, ul);
    for (uint32_t entry =
             index->buckets[(size_t)sema_mix_mod(base_h, use_mod) & index->mask];
         entry; entry = index->next[entry - 1]) {
      uint32_t i = entry - 1;
      if (index->mods[i] != use_mod) continue;
      DynSpan declaration = functions ? a->functions[i].name : a->globals[i].name;
      if (declaration.end_byte - declaration.start_byte == ul &&
          !memcmp(source->text + declaration.start_byte, un, ul))
        return i;
    }
    if (index->has_prelude && un == source->text + name.start_byte &&
        use_mod != DYN_MODULE_PRELUDE) {
      for (uint32_t entry =
               index->buckets[(size_t)sema_mix_mod(base_h, DYN_MODULE_PRELUDE) & index->mask];
           entry; entry = index->next[entry - 1]) {
        uint32_t i = entry - 1;
        if (index->mods[i] != DYN_MODULE_PRELUDE) continue;
        DynSpan declaration = functions ? a->functions[i].name : a->globals[i].name;
        if (declaration.end_byte - declaration.start_byte == ul &&
            !memcmp(source->text + declaration.start_byte, un, ul))
          return i;
      }
    }
    return UINT32_MAX;
  }
  for (uint32_t entry =
           index->buckets[sema_name_hash(name, source) & index->mask];
       entry; entry = index->next[entry - 1]) {
    uint32_t i = entry - 1;
    DynSpan declaration = functions ? a->functions[i].name : a->globals[i].name;
    if (dyn_module_name_equal(name, declaration, source))
      return i;
  }
  return UINT32_MAX;
}
/* Small functions use the allocation-free linear path. Larger functions index
   appended locals lazily; inactive locals remain indexed for no-shadowing checks. */
static bool sema_locals_sync(Sema *sema, DynAstProgram *a, const DynSource *s,
                             size_t first, size_t count) {
  SemaNames *index = &sema->locals;
  if (!index->buckets || count > (index->mask + 1) / 2) {
    size_t capacity = 64;
    while (count > capacity / 2) {
      if (capacity > SIZE_MAX / 2) return false;
      capacity *= 2;
    }
    if (capacity > SIZE_MAX / sizeof(*index->buckets)) return false;
    uint32_t *buckets = calloc(capacity, sizeof(*buckets));
    uint32_t *next = malloc((capacity / 2) * sizeof(*next));
    if (!buckets || !next) { free(buckets); free(next); return false; }
    free(index->buckets); free(index->next);
    *index = (SemaNames){buckets, next, NULL, capacity - 1, false};
    sema->indexed_locals = 0;
  }
  while (sema->indexed_locals < count) {
    size_t local = sema->indexed_locals++;
    size_t bucket = sema_name_hash(a->locals[first + local].name, s) & index->mask;
    index->next[local] = index->buckets[bucket];
    index->buckets[bucket] = (uint32_t)local + 1;
  }
  return true;
}
static uint32_t sema_local_lookup(Sema *sema, DynAstProgram *a, DynSpan name,
                                   const DynSource *s, bool active_only) {
  if (sema->current_function == UINT32_MAX) return UINT32_MAX;
  size_t first = a->functions[sema->current_function].local_start,
         count = a->local_count - first;
  if (count >= 32 && sema_locals_sync(sema, a, s, first, count)) {
    SemaNames *index = &sema->locals;
    uint32_t found = UINT32_MAX;
    for (uint32_t entry = index->buckets[sema_name_hash(name, s) & index->mask];
         entry; entry = index->next[entry - 1]) {
      uint32_t id = (uint32_t)first + entry - 1;
      if ((found == UINT32_MAX || id > found) && (!active_only || a->locals[id].active) &&
          dyn_span_text_equal(name, a->locals[id].name, s)) found = id;
    }
    return found;
  }
  if (count >= 32) a->allocation_failed = true;
  /* The newest active local wins: an inner block's name shadows outer ones. */
  for (size_t i = a->local_count; i-- > first;)
    if ((!active_only || a->locals[i].active) &&
        dyn_span_text_equal(name, a->locals[i].name, s)) return (uint32_t)i;
  return UINT32_MAX;
}
static uint32_t find_local(Sema *sema, DynAstProgram *a, DynSpan name,
                           const DynSource *s) {
  return sema_local_lookup(sema, a, name, s, true);
}
/* Locals never shadow: a name in scope cannot be declared again, in the same
   block or a nested one. It is free again once its block or loop ends. */
const SemaComptimeVar *sema_find_comptime_var(const Sema *sema, DynSpan name,
                                                     const DynSource *s) {
  for (uint32_t i = sema->comptime_var_count; i > 0; --i) {
    if (dyn_span_text_equal(sema->comptime_vars[i - 1].name, name, s))
      return &sema->comptime_vars[i - 1];
  }
  return NULL;
}
static const char *local_name_conflict(Sema *sema, DynAstProgram *a, DynSpan name,
                                       const DynSource *s, bool binding) {
  (void)binding;
  if (sema_find_comptime_var(sema, name, s))
    return "this name is bound by an enclosing '#for' or '#case'; locals never shadow";
  for (uint32_t i = 0; i < sema->local_alias_count; ++i)
    if (dyn_span_text_equal(sema->local_aliases[i].name, name, s))
      return "this name is already declared as a local type alias; locals never shadow";
  uint32_t l = find_local(sema, a, name, s);
  if (l == UINT32_MAX) return NULL;
  if (a->locals[l].loop_variable)
    return "this name is the loop variable of an enclosing loop; locals never shadow";
  return "this name is already declared in an enclosing scope; locals never shadow";
}
uint32_t sema_find_global_name(Sema *sema, DynAstProgram *a,
                                      DynSpan name, const DynSource *s) {
  return sema_name_lookup(&sema->globals, a, name, s, false);
}
/* Module rewriting renames a module's globals to dyn_m<key>_NAME but leaves
   locals and parameters as written, so a plain lookup misses that a local or
   parameter NAME shadows the module's own global. Look it up under the
   current function's module prefix as well, so every module follows the same
   no-shadowing rule as the root module. */
static bool shadows_module_global(Sema *sema, DynAstProgram *a, DynSpan name,
                                  const DynSource *s) {
  if (sema->current_function == UINT32_MAX || !sema->globals.buckets)
    return false;
  DynSpan owner = a->functions[sema->current_function].name;
  const char *prefix = s->text + owner.start_byte;
  const size_t prefix_length = dyn_module_prefix_length(prefix, owner.end_byte - owner.start_byte);
  if (!prefix_length)
    return false;
  const char *text = s->text + name.start_byte;
  size_t length = name.end_byte - name.start_byte;
  uint64_t hash = UINT64_C(14695981039346656037);
  for (size_t i = 0; i < prefix_length; ++i)
    hash = (hash ^ (unsigned char)prefix[i]) * UINT64_C(1099511628211);
  for (size_t i = 0; i < length; ++i)
    hash = (hash ^ (unsigned char)text[i]) * UINT64_C(1099511628211);
  for (uint32_t entry = sema->globals.buckets[hash & sema->globals.mask]; entry;
       entry = sema->globals.next[entry - 1]) {
    DynSpan declaration = a->globals[entry - 1].name;
    const char *declared = s->text + declaration.start_byte;
    if (declaration.end_byte - declaration.start_byte == prefix_length + length &&
        !memcmp(declared, prefix, prefix_length) &&
        !memcmp(declared + prefix_length, text, length))
      return true;
  }
  return false;
}
static bool shadows_module_type(DynAstProgram *a, DynSpan name,
                                const DynSource *s) {
  if (a->struct_count && dyn_name_index_find(&a->struct_names,
          &a->structs[0].name, sizeof(*a->structs), a->struct_count,
          name, s, true, &a->allocation_failed) != UINT32_MAX)
    return true;
  if (a->enum_count && dyn_name_index_find(&a->enum_names,
          &a->enums[0].name, sizeof(*a->enums), a->enum_count,
          name, s, true, &a->allocation_failed) != UINT32_MAX)
    return true;
  if (a->alias_count && dyn_name_index_find(&a->alias_names,
          &a->aliases[0].name, sizeof(*a->aliases), a->alias_count,
          name, s, true, &a->allocation_failed) != UINT32_MAX)
    return true;
  return false;
}
static bool shadows_global(Sema *sema, DynAstProgram *a, DynSpan name,
                           const DynSource *s) {
  return sema_find_global_name(sema, a, name, s) != UINT32_MAX ||
         shadows_module_global(sema, a, name, s) ||
         shadows_module_type(a, name, s);
}
static uint32_t sema_find_function(Sema *sema, DynAstProgram *a, DynSpan name,
                                   const DynSource *s) {
  if (find_local(sema, a, name, s) != UINT32_MAX ||
      sema_find_global_name(sema, a, name, s) != UINT32_MAX)
    return UINT32_MAX;
  return sema_name_lookup(&sema->functions, a, name, s, true);
}
/* A call such as p.bump() where P has no field bump but this module has a
   function bump whose first parameter takes a P or a *P: Dyn has no methods,
   so name the call to write, with the fix when the receiver can be passed. */
static bool method_call_error(Sema *sema, DynAstProgram *a, DynExprId field, DynType base, const DynSource *s,
                              unsigned *errors) {
  DynSpan name = a->expressions[field].span;
  uint32_t fn = sema_find_function(sema, a, name, s);
  if (fn == UINT32_MAX || !a->functions[fn].param_count) return false;
  DynType first = a->params[a->functions[fn].param_start].type;
  DynAstPointer *pointer = dyn_type_is_pointer(first) ? sema_pointer_info(a, first) : NULL;
  bool by_pointer = pointer && pointer->pointee == base;
  if (!by_pointer && first != base) return false;
  bool receiver_pointer = a->expressions[field].boolean;
  DynSpan receiver = a->expressions[a->expressions[field].left].span;
  int receiver_length = (int)(receiver.end_byte - receiver.start_byte), name_length = (int)(name.end_byte - name.start_byte);
  const char *prefix = by_pointer && !receiver_pointer ? "&" : "";
  const char *suffix = !by_pointer && receiver_pointer ? ".*" : "";
  const char *more = sema->method_argument_count ? ", ..." : "";
  bool simple = receiver.end_byte > receiver.start_byte && receiver_length <= 64;
  for (uint32_t i = receiver.start_byte; simple && i < receiver.end_byte; ++i) {
    char c = s->text[i];
    simple = isalnum((unsigned char)c) || c == '_' || c == '.' || c == '[' || c == ']';
  }
  if (!simple) {
    sema_error_format(name, s, errors, "Dyn has no methods: call %.*s(...) with the value as its first argument",
                 name_length, s->text + name.start_byte);
    return true;
  }
  /* The edit: `p.bump(` becomes `bump(&p` and, before arguments, `, `. */
  uint32_t open = name.end_byte;
  while (open < s->length && (s->text[open] == ' ' || s->text[open] == '\t')) ++open;
  if (open < s->length && s->text[open] == '(') {
    char replacement[200];
    snprintf(replacement, sizeof(replacement), "%.*s(%s%.*s%s%s", name_length, s->text + name.start_byte, prefix,
             receiver_length, s->text + receiver.start_byte, suffix, sema->method_argument_count ? ", " : "");
    dyn_diagnostic_fix(s, name.start_byte, receiver.start_byte, open + 1, replacement, true);
  }
  sema_error_format(name, s, errors, "Dyn has no methods: call %.*s(%s%.*s%s%s)", name_length, s->text + name.start_byte,
               prefix, receiver_length, s->text + receiver.start_byte, suffix, more);
  return true;
}
/* Newcomer hints for calling familiar container methods on `[..]T` or `map[K]V`
   instead of Dyn's container builtins or map indexing/membership syntax. */
static bool container_method_error(Sema *sema, DynAstProgram *a, DynExprId field, bool is_map, const DynSource *s,
                                   unsigned *errors) {
  DynSpan name = a->expressions[field].span;
  int name_length = (int)(name.end_byte - name.start_byte);
  DynSpan receiver = a->expressions[a->expressions[field].left].span;
  int receiver_length = (int)(receiver.end_byte - receiver.start_byte);
  bool receiver_pointer = a->expressions[field].boolean;
  const char *prefix = receiver_pointer ? "" : "&";
  bool simple = receiver.end_byte > receiver.start_byte && receiver_length <= 64;
  for (uint32_t i = receiver.start_byte; simple && i < receiver.end_byte; ++i) {
    char c = s->text[i];
    simple = isalnum((unsigned char)c) || c == '_' || c == '.' || c == '[' || c == ']';
  }
  const char *recv_text = simple ? s->text + receiver.start_byte : (is_map ? "m" : "items");
  int recv_len = simple ? receiver_length : (int)strlen(recv_text);
  const char *recv_prefix = simple ? prefix : "&";
  const char *builtin = NULL;
  const char *arg_hint = NULL;
  if (!is_map) {
    if (sema_span_is(name, s, "push") || sema_span_is(name, s, "append")) {
      builtin = "#push";
      arg_hint = "value";
    } else if (sema_span_is(name, s, "pop")) {
      builtin = "#pop";
    } else if (sema_span_is(name, s, "clear")) {
      builtin = "#clear";
    } else if (sema_span_is(name, s, "reserve")) {
      builtin = "#reserve";
      arg_hint = "cap";
    } else if (sema_span_is(name, s, "remove") || sema_span_is(name, s, "delete")) {
      builtin = "#remove";
      arg_hint = "index";
    } else {
      return false;
    }
  } else {
    if (sema_span_is(name, s, "remove") || sema_span_is(name, s, "delete")) {
      builtin = "#delete";
      arg_hint = "key";
    } else if (sema_span_is(name, s, "clear")) {
      builtin = "#clear";
    } else if (sema_span_is(name, s, "reserve")) {
      builtin = "#reserve";
      arg_hint = "cap";
    } else if (sema_span_is(name, s, "get")) {
      sema_error_format(name, s, errors,
                   "map 'map[K]V' has no method 'get'; help: use '#get(%s%.*s, key)'",
                   recv_prefix, recv_len, recv_text);
      return true;
    } else if (sema_span_is(name, s, "insert") || sema_span_is(name, s, "set") || sema_span_is(name, s, "put")) {
      sema_error_format(name, s, errors,
                   "map 'map[K]V' has no method '%.*s'; help: use '#set(%s%.*s, key, value)'",
                   name_length, s->text + name.start_byte, recv_prefix, recv_len, recv_text);
      return true;
    } else if (sema_span_is(name, s, "contains") || sema_span_is(name, s, "contains_key") ||
               sema_span_is(name, s, "has")) {
      sema_error_format(name, s, errors,
                   "map 'map[K]V' has no method '%.*s'; help: check membership with 'key in %.*s'",
                   name_length, s->text + name.start_byte, recv_len, recv_text);
      return true;
    } else {
      return false;
    }
  }
  if (simple && sema->method_target_set && sema->method_target == field) {
    uint32_t open = name.end_byte;
    while (open < s->length && (s->text[open] == ' ' || s->text[open] == '\t')) ++open;
    if (open < s->length && s->text[open] == '(') {
      char replacement[200];
      snprintf(replacement, sizeof(replacement), "%s(%s%.*s%s", builtin, prefix, receiver_length,
               s->text + receiver.start_byte, sema->method_argument_count ? ", " : "");
      dyn_diagnostic_fix(s, name.start_byte, receiver.start_byte, open + 1, replacement, true);
    }
  }
  const char *kind_label = is_map ? "map 'map[K]V'" : "dynamic array '[..]T'";
  if (arg_hint)
    sema_error_format(name, s, errors, "%s has no method '%.*s'; help: use '%s(%s%.*s, %s)'", kind_label, name_length,
                 s->text + name.start_byte, builtin, recv_prefix, recv_len, recv_text, arg_hint);
  else
    sema_error_format(name, s, errors, "%s has no method '%.*s'; help: use '%s(%s%.*s)'", kind_label, name_length,
                 s->text + name.start_byte, builtin, recv_prefix, recv_len, recv_text);
  return true;
}
static bool sema_is_untyped_const(Sema *sema, DynAstProgram *a, DynExprId id, const DynSource *s) {
  if (id == DYN_NO_EXPR) return false;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_NAME) {
    uint32_t l = find_local(sema, a, e->span, s);
    if (l != UINT32_MAX) return a->locals[l].has_untyped;
    uint32_t g = sema_find_global_name(sema, a, e->span, s);
    return g != UINT32_MAX && a->globals[g].has_untyped;
  }
  if (e->kind == DYN_EXPR_GLOBAL)
    return e->integer < a->global_count && a->globals[e->integer].has_untyped;
  return false;
}
static bool range_bound_literal(Sema *sema, DynAstProgram *a, DynExprId id, const DynSource *s) {
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_NEG)
    e = &a->expressions[e->left];
  return e->kind == DYN_EXPR_INT || sema_is_untyped_const(sema, a, id, s);
}
static bool untyped_numeric_literal(Sema *sema, DynAstProgram *a, DynExprId id, const DynSource *s) {
  const DynAstExpr *e = &a->expressions[id];
  while (e->kind == DYN_EXPR_UNARY &&
         (e->op == DYN_OP_NEG || e->op == DYN_OP_BIT_NOT)) {
    id = e->left;
    e = &a->expressions[id];
  }
  if (e->kind == DYN_EXPR_BINARY && e->right != DYN_NO_EXPR &&
      (e->op == DYN_OP_ADD || e->op == DYN_OP_SUB || e->op == DYN_OP_MUL ||
       e->op == DYN_OP_DIV || e->op == DYN_OP_REM || e->op == DYN_OP_BIT_AND ||
       e->op == DYN_OP_BIT_OR || e->op == DYN_OP_BIT_XOR || e->op == DYN_OP_SHL ||
       e->op == DYN_OP_SHR))
    return untyped_numeric_literal(sema, a, e->left, s) &&
           untyped_numeric_literal(sema, a, e->right, s);
  return e->kind == DYN_EXPR_INT || e->kind == DYN_EXPR_FLOAT || e->kind == DYN_EXPR_CHAR ||
         sema_is_untyped_const(sema, a, id, s);
}
static DynSpan sema_unqualified_span(DynSpan name, const DynSource *s) {
  for (uint32_t i = name.start_byte; i < name.end_byte; ++i)
    if (s->text[i] == '.')
      name.start_byte = i + 1;
  return name;
}
uint32_t sema_find_struct(DynAstProgram *a, DynSpan name,
                                 const DynSource *s) {
  if (!s->modules.count) name = sema_unqualified_span(name, s);
  uint32_t found = dyn_name_index_find(&a->struct_names,
      a->struct_count ? &a->structs[0].name : NULL, sizeof(*a->structs), a->struct_count,
      name, s, true, &a->allocation_failed);
  if (found != UINT32_MAX) return found;
  if (!a->alias_count) return UINT32_MAX;
  uint32_t alias_id = dyn_name_index_find(&a->alias_names,
      a->alias_count ? &a->aliases[0].name : NULL, sizeof(*a->aliases), a->alias_count,
      name, s, true, &a->allocation_failed);
  if (alias_id != UINT32_MAX) {
    const DynAstAlias *alias = &a->aliases[alias_id];
    if (dyn_type_is_struct(alias->target))
      return alias->target - DYN_TYPE_STRUCT_BASE;
  }
  return UINT32_MAX;
}
uint32_t sema_find_enum(DynAstProgram *a, DynSpan name,
                               const DynSource *s) {
  if (!s->modules.count) name = sema_unqualified_span(name, s);
  uint32_t found = dyn_name_index_find(&a->enum_names,
      a->enum_count ? &a->enums[0].name : NULL, sizeof(*a->enums), a->enum_count,
      name, s, true, &a->allocation_failed);
  if (found != UINT32_MAX) return found;
  if (!a->alias_count) return UINT32_MAX;
  uint32_t alias_id = dyn_name_index_find(&a->alias_names,
      a->alias_count ? &a->aliases[0].name : NULL, sizeof(*a->aliases), a->alias_count,
      name, s, true, &a->allocation_failed);
  if (alias_id != UINT32_MAX) {
    const DynAstAlias *alias = &a->aliases[alias_id];
    if (dyn_type_is_enum(alias->target))
      return alias->target - DYN_TYPE_ENUM_BASE;
  }
  return UINT32_MAX;
}
uint32_t sema_expr_enum(DynAstProgram *a, DynExprId id,
                               const DynSource *s) {
  if (id == DYN_NO_EXPR)
    return UINT32_MAX;
  DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_TYPE)
    return dyn_type_is_enum(e->type) ? e->type - DYN_TYPE_ENUM_BASE : UINT32_MAX;
  return e->kind == DYN_EXPR_NAME || e->kind == DYN_EXPR_FIELD
             ? sema_find_enum(a, e->span, s)
             : UINT32_MAX;
}
uint32_t sema_find_variant(DynAstProgram *a, uint32_t eid, DynSpan name,
                                  const DynSource *s) {
  DynAstEnum *en = &a->enums[eid];
  uint32_t id = dyn_name_index_find(&en->variant_names,
      en->variant_count ? &a->variants[en->variant_start].name : NULL,
      sizeof(*a->variants), en->variant_count, name, s, false, &a->allocation_failed);
  return id == UINT32_MAX ? id : en->variant_start + id;
}
uint32_t sema_find_field(DynAstProgram *a, uint32_t sid, DynSpan name,
                                const DynSource *s) {
  DynAstStruct *st = &a->structs[sid];
  return dyn_name_index_find(&st->field_names,
      st->field_count ? &a->fields[st->field_start].name : NULL,
      sizeof(*a->fields), st->field_count, name, s, false, &a->allocation_failed);
}
/* The offset of the first word keyword at bracket depth zero in span, or
   SIZE_MAX. Strings and characters are skipped. */
static size_t top_level_word(const DynSource *s, DynSpan span, const char *keyword) {
  size_t length = strlen(keyword);
  int depth = 0;
  for (size_t i = span.start_byte; i < span.end_byte; ++i) {
    char c = s->text[i];
    if (c == '"' || c == '\'') {
      for (++i; i < span.end_byte && s->text[i] != c; ++i)
        if (s->text[i] == '\\') ++i;
      continue;
    }
    if (c == '(' || c == '[' || c == '{') ++depth;
    if (c == ')' || c == ']' || c == '}') --depth;
    bool before = i == span.start_byte || !(isalnum((unsigned char)s->text[i - 1]) || s->text[i - 1] == '_');
    bool after = i + length >= span.end_byte ||
                 !(isalnum((unsigned char)s->text[i + length]) || s->text[i + length] == '_');
    if (!depth && before && after && i + length <= span.end_byte && !memcmp(s->text + i, keyword, length))
      return i;
  }
  return SIZE_MAX;
}
/* The fix for `try` or `catch` on a call that cannot fail, as after a
   library made cleanup infallible: delete the `try `, or the catch clause
   with the spaces before it. */
static void infallible_handler_fix(const DynSource *s, DynSpan span, bool is_try) {
  if (is_try) {
    size_t end = span.start_byte + 3;
    if (span.end_byte < end || memcmp(s->text + span.start_byte, "try", 3)) return;
    while (end < span.end_byte && (s->text[end] == ' ' || s->text[end] == '\t')) ++end;
    dyn_diagnostic_fix(s, span.start_byte, span.start_byte, end, "", true);
    return;
  }
  size_t at = top_level_word(s, span, "catch");
  if (at == SIZE_MAX) return;
  while (at > span.start_byte && (s->text[at - 1] == ' ' || s->text[at - 1] == '\t')) --at;
  dyn_diagnostic_fix(s, span.start_byte, at, span.end_byte, "", true);
}
/* `dyn fix` writes Enum.Variant as .Variant where exactly that enum is
   expected (rule 5), so the program has one spelling. qualifier is the
   expression naming the enum and variant the variant's name. */
static void shorthand_fix(DynAstProgram *a, DynExprId qualifier, DynSpan variant, const DynSource *s) {
  DynExprId first = qualifier;
  while (first != DYN_NO_EXPR && a->expressions[first].kind == DYN_EXPR_FIELD &&
         a->expressions[first].left != DYN_NO_EXPR)
    first = a->expressions[first].left;
  if (first == DYN_NO_EXPR) return;
  size_t start = a->expressions[first].span.start_byte, length = 0;
  if (dyn_source_in_prelude(s, start)) return;
  while (variant.start_byte + length < variant.end_byte &&
         (isalnum((unsigned char)s->text[variant.start_byte + length]) || s->text[variant.start_byte + length] == '_'))
    ++length;
  if (!length || length > 120 || start >= variant.start_byte || s->text[variant.start_byte - 1] != '.') return;
  /* Only a plain dotted name: no generic arguments or calls in between. */
  for (size_t i = start; i < variant.start_byte; ++i) {
    char c = s->text[i];
    if (!(isalnum((unsigned char)c) || c == '_' || c == '.')) return;
  }
  char replacement[128];
  snprintf(replacement, sizeof(replacement), ".%.*s", (int)length, s->text + variant.start_byte);
  dyn_diagnostic_fix(s, start, start, variant.start_byte + length, replacement, true);
  dyn_diagnostic_source("note", s, start, variant.start_byte + length, "write .Variant where the enum is expected");
}
/* `dyn fix` writes Struct{ ... } as .{ ... } where exactly that struct is
   expected (rule 5), matching .Variant shorthand. */
static void struct_shorthand_fix(DynSpan span, const DynSource *s) {
  size_t start = span.start_byte, end = span.end_byte;
  if (dyn_source_in_prelude(s, start) || start >= end || end >= s->length || s->text[end] != '{') return;
  for (size_t i = start; i < end; ++i) {
    char c = s->text[i];
    if (!(isalnum((unsigned char)c) || c == '_' || c == '.')) return;
  }
  dyn_diagnostic_fix(s, start, start, end, ".", true);
  dyn_diagnostic_source("note", s, start, end, "write .{ ... } where the struct is expected");
}
#include "renamed_members.h"
/* Whether the directory of file ends with the module path module. */
static bool file_in_module(const char *file, const char *module) {
  const char *slash = strrchr(file, '/');
  size_t length = slash ? (size_t)(slash - file) : 0, want = strlen(module);
  return length >= want && !memcmp(file + length - want, module, want) &&
         (length == want || file[length - want - 1] == '/');
}
static bool renamed_row_matches(const char *module, const char *type, const char *old, const char *file,
                                const char *type_name, const char *member, size_t member_length) {
  return !strcmp(type, type_name) && strlen(old) == member_length && !memcmp(old, member, member_length) &&
         file_in_module(file, module);
}
/* The new name of a renamed field or variant of type_name declared in
   file, or NULL. The text lives until the thread's next call. */
static const char *renamed_member(const char *file, const char *type_name, const char *member, size_t member_length,
                                  bool variant) {
  for (size_t i = 0; i < sizeof(renamed_members) / sizeof(renamed_members[0]); ++i) {
    const RenamedMember *row = &renamed_members[i];
    if (row->module && row->variant == variant &&
        renamed_row_matches(row->module, row->type, row->old, file, type_name, member, member_length))
      return row->renamed;
  }
  static DYN_THREAD_LOCAL char storage[1024];
  const char *kind = variant ? "variant|" : "field|";
  for (const char *at = getenv("DYN_TEST_MOVES"); at && *at;) {
    const char *end = strchr(at, '\n');
    size_t length = end ? (size_t)(end - at) : strlen(at);
    if (length < sizeof(storage) && !strncmp(at, kind, strlen(kind))) {
      memcpy(storage, at, length);
      storage[length] = 0;
      char *fields[5] = {storage};
      size_t count = 1;
      for (char *bar = strchr(storage, '|'); bar && count < 5; bar = strchr(bar + 1, '|')) {
        *bar = 0;
        fields[count++] = bar + 1;
      }
      if (count == 5 && renamed_row_matches(fields[1], fields[2], fields[3], file, type_name, member, member_length))
        return fields[4];
    }
    at = end ? end + 1 : at + length;
  }
  return NULL;
}
/* The name a struct or enum was declared with: a generic instance's
   template's. */
static DynSpan struct_declaration_name(DynAstProgram *a, uint32_t sid) {
  const DynAstStruct *st = &a->structs[sid];
  return st->template_of && st->template_of - 1 < a->struct_count ? a->structs[st->template_of - 1].name : st->name;
}
static DynSpan enum_declaration_name(DynAstProgram *a, uint32_t eid) {
  const DynAstEnum *en = &a->enums[eid];
  return en->template_of && en->template_of - 1 < a->enum_count ? a->enums[en->template_of - 1].name : en->name;
}
/* The new name of the member named by span of the struct or enum declared
   at declaration, when a library renamed it (renamed_members.inc); then the
   message says so and `dyn fix` writes the new name. */
static bool renamed_member_error(DynSpan declaration, DynSpan member, const DynSource *s, unsigned *errors,
                                 bool variant, const char *what) {
  const char *path, *text;
  size_t length, at;
  dyn_source_position(s, declaration.start_byte, &path, &text, &length, &at);
  const char *name = s->text + declaration.start_byte;
  size_t name_length = declaration.end_byte - declaration.start_byte;
  size_t prefix = dyn_module_prefix_length(name, name_length);
  name += prefix;
  name_length -= prefix;
  char type[256];
  if (!path || name_length >= sizeof(type)) return false;
  memcpy(type, name, name_length);
  type[name_length] = 0;
  /* A name may end the span with the member, as in .Variant. */
  size_t member_length = 0;
  while (member.start_byte + member_length < member.end_byte &&
         (isalnum((unsigned char)s->text[member.start_byte + member_length]) ||
          s->text[member.start_byte + member_length] == '_'))
    ++member_length;
  const char *renamed = renamed_member(path, type, s->text + member.start_byte, member_length, variant);
  if (!renamed) return false;
  char message[512];
  snprintf(message, sizeof(message), "%s '%.*s' of %s was renamed '%s'", what, (int)member_length,
           s->text + member.start_byte, type, renamed);
  dyn_diagnostic_fix(s, member.start_byte, member.start_byte, member.start_byte + member_length, renamed, true);
  sema_error_span(member, s, errors, message);
  return true;
}
/* Vet reports user code only: std implements these operations on purpose. */
/* Vet reports only the user's own code, never std or vendored modules. */
bool sema_vet_path_skipped(const char *path) {
  return !path || dyn_path_in_library(path);
}
void sema_correctness_warn(const DynSource *s, DynSpan span, const char *message) {
  if (dyn_source_in_prelude(s, span.start_byte)) return;
  const char *path, *text; size_t length, at;
  dyn_source_position(s, span.start_byte, &path, &text, &length, &at);
  if (path && sema_vet_path_skipped(path)) return;
  dyn_diagnostic_source("warning", s, span.start_byte, span.end_byte, message);
  if (sema_work) sema_work_abort();
  else if (s->context.vet && s->context.vet_findings) ++*s->context.vet_findings;
}
void sema_vet_note(const DynSource *s, DynSpan span, bool raw_note, const char *message) {
  if (!s->context.vet || (raw_note && !s->context.vet_raw)) return;
  /* The prelude the compiler adds is not the program's code. */
  if (dyn_source_in_prelude(s, span.start_byte)) return;
  const char *path, *text; size_t length, at;
  dyn_source_position(s, span.start_byte, &path, &text, &length, &at);
  if (path && sema_vet_path_skipped(path)) return;
  dyn_diagnostic_source("warning", s, span.start_byte, span.end_byte, message);
  if (sema_work) sema_work_abort();
  else if (s->context.vet_findings) ++*s->context.vet_findings;
}
/* A cast into a typed slot (argument, return, field, typed local, assignment)
   whose operand the slot would widen anyway. Instances are skipped: a cast in
   a generic body can be needed by another instance. */
static void vet_cast(Sema *sema, DynAstProgram *a, const DynSource *s, DynExprId id,
                     DynType target);
bool sema_discard_name(DynSpan n, const DynSource *s) {
  return n.end_byte - n.start_byte == 1 && s->text[n.start_byte] == '_';
}
static unsigned bits(Sema *sema, DynType t) {
  t = sema_underlying_type(sema->program, t);
  if (t == DYN_TYPE_USIZE || t == DYN_TYPE_ISIZE) return sema->pointer_bytes * 8;
  switch (t) {
  case DYN_TYPE_I8:
  case DYN_TYPE_U8:
    return 8;
  case DYN_TYPE_I16:
  case DYN_TYPE_U16:
    return 16;
  case DYN_TYPE_I32:
  case DYN_TYPE_U32:
  case DYN_TYPE_F32:
    return 32;
  case DYN_TYPE_I128:
  case DYN_TYPE_U128:
    return 128;
  default:
    return 64;
  }
}
uint64_t sema_type_layout(Sema *sema, DynAstProgram *a, DynType t, bool alignment) {
  t = sema_underlying_type(a, t);
  if (t == DYN_TYPE_BOOL || t == DYN_TYPE_I8 || t == DYN_TYPE_U8)
    return 1;
  if (t == DYN_TYPE_I16 || t == DYN_TYPE_U16)
    return 2;
  if (t == DYN_TYPE_I32 || t == DYN_TYPE_U32 || t == DYN_TYPE_F32)
    return 4;
  if (t == DYN_TYPE_ISIZE || t == DYN_TYPE_USIZE || t == DYN_TYPE_RAWPTR || t == DYN_TYPE_CSTR ||
      t == DYN_TYPE_REGION || dyn_type_is_pointer(t) || dyn_type_is_function(t)) return sema->pointer_bytes;
  if (t == DYN_TYPE_I64 || t == DYN_TYPE_U64 || t == DYN_TYPE_F64) return 8;
  if (t == DYN_TYPE_I128 || t == DYN_TYPE_U128) return 16;
  if (dyn_type_is_simd(t)) return alignment ? dyn_simd_align(t) : dyn_simd_bytes(t);
  if (dyn_type_is_struct(t)) {
    DynAstStruct *st = &a->structs[t - DYN_TYPE_STRUCT_BASE];
    return alignment ? st->alignment : st->size;
  }
  if (dyn_type_is_enum(t)) {
    DynAstEnum *en = &a->enums[t - DYN_TYPE_ENUM_BASE];
    return alignment ? en->alignment : en->size;
  }
  if (dyn_type_is_array(t)) {
    DynAstArray *ar = &a->arrays[t - DYN_TYPE_ARRAY_BASE];
    uint64_t element = sema_type_layout(sema, a, ar->element, alignment);
    uint64_t limit = sema->pointer_bytes == 4 ? UINT32_MAX : UINT64_MAX;
    if (!alignment && element && ar->length > limit / element) return 0;
    return alignment ? element : element * ar->length;
  }
  if (dyn_type_is_slice(t) || t == DYN_TYPE_STRING)
    return alignment ? sema->pointer_bytes : 2 * sema->pointer_bytes;
  if (t == DYN_TYPE_ANY) return alignment ? 8 : 16;
  return 0;
}
static bool literal_fits(Sema *sema, uint64_t v, DynType t) {
  unsigned b = bits(sema, t);
  if (b == 128) return sema_integer(sema, t);
  if (signed_int(sema, t))
    return b == 64 ? v <= INT64_MAX : v <= (UINT64_C(1) << (b - 1)) - 1;
  return sema_integer(sema, t) && (b == 64 || v <= (UINT64_C(1) << b) - 1);
}
static bool lossless(Sema *sema, DynType from, DynType to) {
  if (from == to)
    return true;
  /* Lossless on every target: usize and isize are 32 to 64 bits wide, so
     usize -> u64 and u32 -> usize are implicit, u64 -> usize is not. */
  if (sema_integer(sema, from) && sema_integer(sema, to)) {
    bool from_size = from == DYN_TYPE_USIZE || from == DYN_TYPE_ISIZE;
    bool to_size = to == DYN_TYPE_USIZE || to == DYN_TYPE_ISIZE;
    unsigned f = from_size ? 64 : bits(sema, from), t = to_size ? 32 : bits(sema, to);
    if (signed_int(sema, from) == signed_int(sema, to))
      return t >= f && (t > f || from_size || to_size);
    if (!signed_int(sema, from) && signed_int(sema, to))
      return t > f;
    return false;
  }
  if (from == DYN_TYPE_F32 && to == DYN_TYPE_F64)
    return true;
  if (sema_integer(sema, from) && (to == DYN_TYPE_F32 || to == DYN_TYPE_F64)) {
    unsigned precision = to == DYN_TYPE_F32 ? 24 : 53;
    unsigned width = from == DYN_TYPE_USIZE || from == DYN_TYPE_ISIZE ? 64 : bits(sema, from);
    unsigned needed = width - (signed_int(sema, from) ? 1u : 0u);
    return needed <= precision;
  }
  return false;
}
/* Target-typed arithmetic: where a wider number type is expected (the type
   of the variable, field, parameter or result the value goes into), the
   operator works in that type, so `total: u64 = a_u32 * b_u32` multiplies
   in u64. Integers widen only to integers and floats only to floats. */
static bool widens_to_target(Sema *sema, DynType from, DynType target) {
  if (from == target || target == DYN_TYPE_INFER || target == DYN_TYPE_ERROR)
    return false;
  bool integers = sema_integer(sema, from) && sema_integer(sema, target);
  bool floats = (from == DYN_TYPE_F32 || from == DYN_TYPE_F64) &&
                (target == DYN_TYPE_F32 || target == DYN_TYPE_F64);
  return (integers || floats) && lossless(sema, from, target);
}
DynExprId sema_typed_binary(DynAstProgram *a, DynOperator op, DynType type, DynExprId left,
                              DynExprId right, DynSpan span) {
  if (left == DYN_NO_EXPR || right == DYN_NO_EXPR) return DYN_NO_EXPR;
  return sema_push_expr(a, (DynAstExpr){.kind = DYN_EXPR_BINARY, .op = op, .type = type,
                                        .left = left, .right = right, .span = span});
}
DynExprId sema_typed_cast(DynAstProgram *a, DynExprId value, DynType type, DynSpan span) {
  if (value == DYN_NO_EXPR) return DYN_NO_EXPR;
  return sema_push_expr(a, (DynAstExpr){.kind = DYN_EXPR_CAST, .type = type, .integer = type,
                                        .left = value, .right = DYN_NO_EXPR, .span = span});
}
DynExprId sema_typed_int(DynAstProgram *a, DynType type, uint64_t value, DynSpan span) {
  return sema_push_expr(a, (DynAstExpr){.kind = DYN_EXPR_INT, .type = type, .integer = value,
                                        .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .span = span});
}
/* A comparison of a signed and an unsigned integer with no lossless meeting
   type (i64 against u64, i32 against usize) compares their values: a
   negative value is below every unsigned one. It becomes two comparisons in
   64 bits that read one operand twice, so that operand must have no calls.
   Returns false, with an error, when neither operand qualifies. */
static bool rewrite_mixed_sign_compare(Sema *sema, DynAstProgram *a, DynExprId id,
                                       const DynSource *s, unsigned *errors) {
  DynAstExpr e = a->expressions[id];
  DynOperator op = e.op;
  DynExprId sv = e.left, uv = e.right;
  bool left_signed = signed_int(sema, a->expressions[sv].type);
  if (!left_signed) {
    sv = e.right; uv = e.left;
    op = op == DYN_OP_LT ? DYN_OP_GT : op == DYN_OP_GT ? DYN_OP_LT :
         op == DYN_OP_LE ? DYN_OP_GE : op == DYN_OP_GE ? DYN_OP_LE : op;
  }
  DynSpan span = e.span;
  /* Both operands in 64 bits, which is lossless for each. */
  DynExprId s64 = sema_convert_expr(a, sv, DYN_TYPE_I64);
  DynExprId u64 = sema_convert_expr(a, uv, DYN_TYPE_U64);
  if (s64 == DYN_NO_EXPR || u64 == DYN_NO_EXPR) {
    error_out_of_memory(span, s, errors);
    return false;
  }
  /* Inside a function body, sema_errors.inc evaluates both operands once,
     left-to-right, into temps and emits the 64-bit guard + comparison.
     At global scope (constant initializers), rewrite directly. */
  if (sema->current_function != UINT32_MAX) {
    a->expressions[id].left = left_signed ? s64 : u64;
    a->expressions[id].right = left_signed ? u64 : s64;
    a->expressions[id].type = DYN_TYPE_BOOL;
    return true;
  }
  bool below_wins = op == DYN_OP_LT || op == DYN_OP_LE || op == DYN_OP_NE;
  DynExprId guard = sema_typed_binary(a, below_wins ? DYN_OP_LT : DYN_OP_GE, DYN_TYPE_BOOL, s64,
                                 sema_typed_int(a, DYN_TYPE_I64, 0, span), span);
  DynExprId compare = sema_typed_binary(a, op, DYN_TYPE_BOOL, sema_typed_cast(a, s64, DYN_TYPE_U64, span), u64, span);
  if (guard == DYN_NO_EXPR || compare == DYN_NO_EXPR) {
    error_out_of_memory(span, s, errors);
    return false;
  }
  a->expressions[id].op = below_wins ? DYN_OP_LOGICAL_OR : DYN_OP_LOGICAL_AND;
  a->expressions[id].left = guard;
  a->expressions[id].right = compare;
  a->expressions[id].type = DYN_TYPE_BOOL;
  return true;
}
/* x += y widens y as x = x + y would: the operator meets at x's type when
   y converts to it losslessly. Shifts take any unsigned count instead. */
static bool compound_widens(Sema *sema, DynOperator op, DynType value, DynType target) {
  return op != DYN_OP_NONE && op != DYN_OP_SHL && op != DYN_OP_SHR &&
         numeric(sema, value) && numeric(sema, target) && lossless(sema, value, target);
}
/* Whether #cast names a builtin number type. A named type can be an alias
   that differs by target, so a cast to it can be needed elsewhere. */
static bool vet_cast_builtin(const DynSource *s, DynSpan span) {
  static const char *const names[] = {"u8", "u16", "u32", "u64", "u128", "usize", "i8", "i16",
                                      "i32", "i64", "i128", "isize", "f32", "f64"};
  size_t at = span.start_byte + 6, end = at;
  if (span.end_byte < at || memcmp(s->text + span.start_byte, "#cast(", 6)) return false;
  while (end < span.end_byte && (isalnum((unsigned char)s->text[end]) || s->text[end] == '_')) ++end;
  if (end >= span.end_byte || s->text[end] != ',') return false;
  for (size_t i = 0; i < sizeof(names) / sizeof(*names); ++i)
    if (strlen(names[i]) == end - at && !memcmp(s->text + at, names[i], end - at)) return true;
  return false;
}
/* Extract the exact value-argument span from `#cast(T, expr)` so quick-fixes
   preserve receivers, calls, slices, and parentheses even when the AST node's
   own span points only at a trailing member or operator token. */
static DynSpan vet_cast_inner_span(const DynSource *s, DynSpan cast_span, DynSpan fallback) {
  if (cast_span.end_byte > s->length || cast_span.end_byte < cast_span.start_byte + 8)
    return fallback;
  size_t at = cast_span.start_byte;
  if (memcmp(s->text + at, "#cast", 5) != 0) return fallback;
  at += 5;
  while (at < cast_span.end_byte && isspace((unsigned char)s->text[at])) ++at;
  if (at >= cast_span.end_byte || s->text[at] != '(') return fallback;
  ++at;
  int depth = 0;
  while (at < cast_span.end_byte) {
    char c = s->text[at];
    if (c == ',' && depth == 0) break;
    if (c == '(' || c == '[' || c == '{' || c == '<') ++depth;
    else if ((c == ')' || c == ']' || c == '}' || c == '>') && depth > 0) --depth;
    ++at;
  }
  if (at >= cast_span.end_byte || s->text[at] != ',') return fallback;
  ++at;
  while (at < cast_span.end_byte && isspace((unsigned char)s->text[at])) ++at;
  size_t end = cast_span.end_byte;
  if (end > at && s->text[end - 1] == ')') --end;
  while (end > at && isspace((unsigned char)s->text[end - 1])) --end;
  if (end <= at) return fallback;
  return (DynSpan){at, end};
}
/* Whether a source slice is already enclosed in one balanced pair of parens. */
static bool vet_span_parenthesized(const DynSource *s, DynSpan sp) {
  if (sp.end_byte <= sp.start_byte + 1 || sp.end_byte > s->length) return false;
  if (s->text[sp.start_byte] != '(' || s->text[sp.end_byte - 1] != ')') return false;
  int depth = 0;
  for (size_t i = sp.start_byte; i < sp.end_byte; ++i) {
    char c = s->text[i];
    if (c == '(') ++depth;
    else if (c == ')') {
      --depth;
      if (depth == 0 && i + 1 < sp.end_byte) return false;
    }
  }
  return depth == 0;
}
/* A builtin-type cast in a typed slot. Redundant ones are reported, or
   collected for the other targets to confirm; a target that needs the cast
   marks it so it is not reported. */
static void vet_cast_report(const DynSource *s, DynSpan span, DynSpan inner, bool redundant) {
  if (inner.end_byte > inner.start_byte) inner = vet_cast_inner_span(s, span, inner);
  DynVetCasts *casts = s->context.vet_casts;
  if (!casts) {
    if (redundant) {
      size_t len = 0;
      const char *written = inner.end_byte > inner.start_byte && inner.end_byte <= s->length
                                ? dyn_source_written(s, inner.start_byte, inner.end_byte, &len)
                                : NULL;
      if (written && len < 128) {
        char buf[128];
        memcpy(buf, written, len);
        buf[len] = '\0';
        dyn_diagnostic_fix(s, span.start_byte, span.start_byte, span.end_byte, buf, true);
      }
      sema_vet_note(s, span, false, "cast is implicit here");
    }
    return;
  }
  const char *path, *text; size_t length, at;
  dyn_source_position(s, span.start_byte, &path, &text, &length, &at);
  if (sema_vet_path_skipped(path)) return;
  for (size_t i = 0; i < casts->count; ++i)
    if (casts->items[i].at == at && !strcmp(casts->items[i].path, path)) {
      if (!redundant) casts->items[i].needed = true;
      return;
    }
  if (casts->confirm || !redundant) return;
  if (casts->count == casts->capacity) {
    size_t capacity = casts->capacity ? casts->capacity * 2 : 16;
    DynVetCast *items = realloc(casts->items, capacity * sizeof(*items));
    if (!items) { casts->failed = true; return; }
    casts->items = items;
    casts->capacity = capacity;
  }
  char *copy = strdup(path);
  if (!copy) { casts->failed = true; return; }
  casts->items[casts->count++] = (DynVetCast){copy, at, span.start_byte, span.end_byte,
                                              inner.start_byte, inner.end_byte, false};
}
static bool range_narrows(Sema *sema, DynAstProgram *a, DynExprId id, DynType from, DynType target);
static void vet_cast(Sema *sema, DynAstProgram *a, const DynSource *s, DynExprId id,
                     DynType target) {
  if (!s->context.vet || id == DYN_NO_EXPR) return;
  if (sema->current_function != UINT32_MAX && a->functions[sema->current_function].is_instance)
    return;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind != DYN_EXPR_CAST || e->left == DYN_NO_EXPR)
    return;
  DynType from = a->expressions[e->left].type;
  if (from == DYN_TYPE_ERROR || e->type == DYN_TYPE_ERROR || target == DYN_TYPE_ERROR) return;
  bool implicit = e->type == target &&
                  (from == target ||
                   (vet_cast_builtin(s, e->span) &&
                    (lossless(sema, from, target) || range_narrows(sema, a, e->left, from, target))) ||
                   (target != DYN_TYPE_ANY && sema_can_convert(sema, a, from, target)));
  vet_cast_report(s, e->span, a->expressions[e->left].span, implicit);
}
DynAstPointer *sema_pointer_info(DynAstProgram *a, DynType t) {
  return dyn_type_is_pointer(t) && t - DYN_TYPE_POINTER_BASE < a->pointer_count
             ? &a->pointers[t - DYN_TYPE_POINTER_BASE]
             : NULL;
}
static DynAstArray *array_info(DynAstProgram *a, DynType t) {
  return dyn_type_is_array(t) && t - DYN_TYPE_ARRAY_BASE < a->array_count
             ? &a->arrays[t - DYN_TYPE_ARRAY_BASE]
             : NULL;
}
DynAstSlice *sema_slice_info(DynAstProgram *a, DynType t) {
  return dyn_type_is_slice(t) && t - DYN_TYPE_SLICE_BASE < a->slice_count
             ? &a->slices[t - DYN_TYPE_SLICE_BASE]
             : NULL;
}
static DynAstSlice *slice_info(DynAstProgram *a, DynType t) { return sema_slice_info(a, t); }
static DynAstFnType *fn_type_info(DynAstProgram *a, DynType t) {
  return dyn_type_is_function(t) && t - DYN_TYPE_FN_BASE < a->fn_type_count
             ? &a->fn_types[t - DYN_TYPE_FN_BASE]
             : NULL;
}
/* C ABI storage is explicit. Structs may contain C scalars/pointers and fixed
   arrays, but never Dyn slice/any descriptors or payload enums. */
static bool sema_c_abi_type(DynAstProgram *a, DynType type, unsigned depth) {
  type = sema_underlying_type(a, type);
  if (depth > 128) return false;
  if (type == DYN_TYPE_STRING || type == DYN_TYPE_ANY || dyn_type_is_slice(type)) return false;
  if (dyn_type_is_struct(type)) {
    DynAstStruct *st = &a->structs[type - DYN_TYPE_STRUCT_BASE];
    if (!st->field_count) return false;
    for (uint32_t i = 0; i < st->field_count; ++i)
      if (!sema_c_abi_type(a, a->fields[st->field_start + i].type, depth + 1)) return false;
  }
  if (dyn_type_is_array(type)) {
    DynAstArray *array = &a->arrays[type - DYN_TYPE_ARRAY_BASE];
    return array->length && sema_c_abi_type(a, array->element, depth + 1);
  }
  if (dyn_type_is_enum(type)) return !a->enums[type - DYN_TYPE_ENUM_BASE].has_payload;
  if (dyn_type_is_pointer(type)) {
    DynType pointee = sema_underlying_type(a, a->pointers[type - DYN_TYPE_POINTER_BASE].pointee);
    return !dyn_type_is_function(pointee) || sema_c_abi_type(a, pointee, depth + 1);
  }
  if (dyn_type_is_function(type)) {
    DynAstFnType *fn = &a->fn_types[type - DYN_TYPE_FN_BASE];
    if (dyn_type_is_array(sema_underlying_type(a, fn->return_type)) || !sema_c_abi_type(a, fn->return_type, depth + 1)) return false;
    for (uint32_t i = 0; i < fn->param_count; ++i) {
      DynType parameter = a->fn_type_params[fn->param_start + i];
      if (dyn_type_is_array(sema_underlying_type(a, parameter)) || !sema_c_abi_type(a, parameter, depth + 1)) return false;
    }
  }
  return true;
}
static bool sema_c_abi_function(DynAstProgram *a, const DynAstFn *fn) {
  if (!fn->foreign) return true;
  if (dyn_type_is_array(sema_underlying_type(a, fn->return_type)) || !sema_c_abi_type(a, fn->return_type, 0)) return false;
  for (uint32_t i = 0; i < fn->param_count; ++i)
    if (dyn_type_is_array(sema_underlying_type(a, a->params[fn->param_start + i].type)) || !sema_c_abi_type(a, a->params[fn->param_start + i].type, 0)) return false;
  return true;
}
/* Lightweight thread-local hash indexes for sema type interning.
   Activated at >= 32 entries; falls back cleanly to linear scan on OOM. */
typedef struct {
  const DynAstProgram *owner;
  uint32_t *slots; /* index + 1; 0 = empty */
  size_t capacity;
  size_t indexed;
} SemaTypeHash;

static DYN_THREAD_LOCAL SemaTypeHash sema_ptr_hash, sema_arr_hash, sema_slice_hash, sema_fn_hash;

static void sema_type_hash_clear(SemaTypeHash *h) {
  free(h->slots);
  *h = (SemaTypeHash){0};
}
void sema_type_hashes_reset(void) {
  sema_type_hash_clear(&sema_ptr_hash);
  sema_type_hash_clear(&sema_arr_hash);
  sema_type_hash_clear(&sema_slice_hash);
  sema_type_hash_clear(&sema_fn_hash);
}
static inline uint64_t sema_mix_u64(uint64_t x) {
  x ^= x >> 30;
  x *= UINT64_C(0xbf58476d1ce4e5b9);
  x ^= x >> 27;
  x *= UINT64_C(0x94d049bb133111eb);
  return x ^ (x >> 31);
}
static inline uint64_t sema_hash_pair(uint64_t a, uint64_t b) {
  return sema_mix_u64(a ^ sema_mix_u64(b + UINT64_C(0x9e3779b97f4a7c15)));
}
static uint64_t sema_hash_fn_type(const DynType *params, uint32_t count, DynType result,
                                  bool variadic, bool in_region) {
  uint64_t h = sema_hash_pair(result, ((uint64_t)count << 2) | ((uint64_t)variadic << 1) | (uint64_t)in_region);
  for (uint32_t i = 0; i < count; ++i)
    h = sema_hash_pair(h, params[i]);
  return h;
}
static bool sema_type_hash_prepare(SemaTypeHash *h, const DynAstProgram *a, size_t count) {
  if (count < 32) return false;
  if (h->owner != a || h->indexed > count) {
    h->owner = a;
    h->indexed = 0;
    if (h->slots) memset(h->slots, 0, h->capacity * sizeof(*h->slots));
  }
  if (count * 2 >= h->capacity) {
    size_t ncap = h->capacity ? h->capacity : 64;
    while (ncap <= count * 2 && ncap <= SIZE_MAX / 2) ncap *= 2;
    if (ncap <= count * 2 || ncap > SIZE_MAX / sizeof(*h->slots)) return false;
    uint32_t *slots = calloc(ncap, sizeof(*slots));
    if (!slots) return false;
    free(h->slots);
    h->slots = slots;
    h->capacity = ncap;
    h->indexed = 0;
  }
  return h->slots != NULL;
}
static inline void sema_type_hash_insert(SemaTypeHash *h, uint64_t key_hash, uint32_t idx) {
  size_t mask = h->capacity - 1;
  size_t pos = (size_t)key_hash & mask;
  while (h->slots[pos]) pos = (pos + 1) & mask;
  h->slots[pos] = idx + 1;
}
DynType sema_intern_pointer(DynAstProgram *a, DynType pointee,
                                   bool is_const) {
  if (sema_type_hash_prepare(&sema_ptr_hash, a, a->pointer_count)) {
    for (size_t i = sema_ptr_hash.indexed; i < a->pointer_count; ++i)
      sema_type_hash_insert(&sema_ptr_hash, sema_hash_pair(a->pointers[i].pointee, a->pointers[i].is_const), (uint32_t)i);
    sema_ptr_hash.indexed = a->pointer_count;
    size_t mask = sema_ptr_hash.capacity - 1;
    for (size_t pos = (size_t)sema_hash_pair(pointee, is_const) & mask; sema_ptr_hash.slots[pos]; pos = (pos + 1) & mask) {
      uint32_t i = sema_ptr_hash.slots[pos] - 1;
      if (a->pointers[i].pointee == pointee && a->pointers[i].is_const == is_const)
        return DYN_TYPE_POINTER_BASE + i;
    }
  } else {
    for (uint32_t i = 0; i < a->pointer_count; ++i)
      if (a->pointers[i].pointee == pointee &&
          a->pointers[i].is_const == is_const)
        return DYN_TYPE_POINTER_BASE + i;
  }
  if (a->pointer_count >= DYN_TYPE_ARRAY_BASE - DYN_TYPE_POINTER_BASE) {
    a->type_capacity_exceeded = true;
    return DYN_TYPE_ERROR;
  }
  if (a->pointer_count == a->pointer_capacity) {
    size_t c = a->pointer_capacity ? a->pointer_capacity * 2 : 8;
    void *p = realloc(a->pointers, c * sizeof(*a->pointers));
    if (!p) {
      a->allocation_failed = true;
      return DYN_TYPE_ERROR;
    }
    a->pointers = p;
    a->pointer_capacity = c;
  }
  a->pointers[a->pointer_count] = (DynAstPointer){pointee, is_const};
  if (sema_work) sema_work_created(0, (uint32_t)a->pointer_count);
  return DYN_TYPE_POINTER_BASE + a->pointer_count++;
}
DynType sema_intern_array(DynAstProgram *a, DynType element,
                                 uint64_t length) {
  if (sema_type_hash_prepare(&sema_arr_hash, a, a->array_count)) {
    for (size_t i = sema_arr_hash.indexed; i < a->array_count; ++i)
      sema_type_hash_insert(&sema_arr_hash, sema_hash_pair(a->arrays[i].element, a->arrays[i].length), (uint32_t)i);
    sema_arr_hash.indexed = a->array_count;
    size_t mask = sema_arr_hash.capacity - 1;
    for (size_t pos = (size_t)sema_hash_pair(element, length) & mask; sema_arr_hash.slots[pos]; pos = (pos + 1) & mask) {
      uint32_t i = sema_arr_hash.slots[pos] - 1;
      if (a->arrays[i].element == element && a->arrays[i].length == length)
        return DYN_TYPE_ARRAY_BASE + i;
    }
  } else {
    for (uint32_t i = 0; i < a->array_count; ++i)
      if (a->arrays[i].element == element && a->arrays[i].length == length)
        return DYN_TYPE_ARRAY_BASE + i;
  }
  if (a->array_count >= DYN_TYPE_SLICE_BASE - DYN_TYPE_ARRAY_BASE) {
    a->type_capacity_exceeded = true;
    return DYN_TYPE_ERROR;
  }
  if (a->array_count == a->array_capacity) {
    size_t c = a->array_capacity ? a->array_capacity * 2 : 8;
    void *p = realloc(a->arrays, c * sizeof(*a->arrays));
    if (!p) {
      a->allocation_failed = true;
      return DYN_TYPE_ERROR;
    }
    a->arrays = p;
    a->array_capacity = c;
  }
  a->arrays[a->array_count] = (DynAstArray){element, length};
  if (sema_work) sema_work_created(1, (uint32_t)a->array_count);
  return DYN_TYPE_ARRAY_BASE + a->array_count++;
}
DynType sema_intern_slice(DynAstProgram *a, DynType element,
                                 bool is_const) {
  if (sema_type_hash_prepare(&sema_slice_hash, a, a->slice_count)) {
    for (size_t i = sema_slice_hash.indexed; i < a->slice_count; ++i)
      sema_type_hash_insert(&sema_slice_hash, sema_hash_pair(a->slices[i].element, a->slices[i].is_const), (uint32_t)i);
    sema_slice_hash.indexed = a->slice_count;
    size_t mask = sema_slice_hash.capacity - 1;
    for (size_t pos = (size_t)sema_hash_pair(element, is_const) & mask; sema_slice_hash.slots[pos]; pos = (pos + 1) & mask) {
      uint32_t i = sema_slice_hash.slots[pos] - 1;
      if (a->slices[i].element == element && a->slices[i].is_const == is_const)
        return DYN_TYPE_SLICE_BASE + i;
    }
  } else {
    for (uint32_t i = 0; i < a->slice_count; ++i)
      if (a->slices[i].element == element && a->slices[i].is_const == is_const)
        return DYN_TYPE_SLICE_BASE + i;
  }
  if (a->slice_count >= DYN_TYPE_FN_BASE - DYN_TYPE_SLICE_BASE) {
    a->type_capacity_exceeded = true;
    return DYN_TYPE_ERROR;
  }
  if (a->slice_count == a->slice_capacity) {
    size_t c = a->slice_capacity ? a->slice_capacity * 2 : 8;
    void *p = realloc(a->slices, c * sizeof(*a->slices));
    if (!p) {
      a->allocation_failed = true;
      return DYN_TYPE_ERROR;
    }
    a->slices = p;
    a->slice_capacity = c;
  }
  a->slices[a->slice_count] = (DynAstSlice){element, is_const};
  if (sema_work) sema_work_created(2, (uint32_t)a->slice_count);
  return DYN_TYPE_SLICE_BASE + a->slice_count++;
}
DynType sema_intern_fn_type_full(DynAstProgram *a, const DynType *params,
                                        uint32_t count, DynType result,
                                        bool variadic, bool in_region) {
  if (sema_type_hash_prepare(&sema_fn_hash, a, a->fn_type_count)) {
    for (size_t i = sema_fn_hash.indexed; i < a->fn_type_count; ++i) {
      DynAstFnType *f = &a->fn_types[i];
      uint64_t fh = sema_hash_fn_type(f->param_count ? &a->fn_type_params[f->param_start] : NULL,
                                      f->param_count, f->return_type, f->variadic, f->in_region);
      sema_type_hash_insert(&sema_fn_hash, fh, (uint32_t)i);
    }
    sema_fn_hash.indexed = a->fn_type_count;
    size_t mask = sema_fn_hash.capacity - 1;
    uint64_t kh = sema_hash_fn_type(params, count, result, variadic, in_region);
    for (size_t pos = (size_t)kh & mask; sema_fn_hash.slots[pos]; pos = (pos + 1) & mask) {
      uint32_t i = sema_fn_hash.slots[pos] - 1;
      DynAstFnType *f = &a->fn_types[i];
      if (f->return_type != result || f->param_count != count ||
          f->variadic != variadic || f->in_region != in_region)
        continue;
      bool same = true;
      for (uint32_t j = 0; j < count; ++j)
        if (a->fn_type_params[f->param_start + j] != params[j]) { same = false; break; }
      if (same) return DYN_TYPE_FN_BASE + i;
    }
  } else {
    for (uint32_t i = 0; i < a->fn_type_count; ++i) {
      DynAstFnType *f = &a->fn_types[i];
      if (f->return_type != result || f->param_count != count ||
          f->variadic != variadic || f->in_region != in_region)
        continue;
      bool same = true;
      for (uint32_t j = 0; j < count; ++j)
        if (a->fn_type_params[f->param_start + j] != params[j])
          same = false;
      if (same)
        return DYN_TYPE_FN_BASE + i;
    }
  }
  if (a->fn_type_count >= DYN_TYPE_PARAM_BASE - DYN_TYPE_FN_BASE) {
    a->type_capacity_exceeded = true;
    return DYN_TYPE_ERROR;
  }
  if (a->fn_type_count == a->fn_type_capacity) {
    size_t c = a->fn_type_capacity ? a->fn_type_capacity * 2 : 8;
    void *p = realloc(a->fn_types, c * sizeof(*a->fn_types));
    if (!p) {
      a->allocation_failed = true;
      return DYN_TYPE_ERROR;
    }
    a->fn_types = p;
    a->fn_type_capacity = c;
  }
  if (a->fn_type_param_count + count > a->fn_type_param_capacity) {
    size_t c = a->fn_type_param_capacity ? a->fn_type_param_capacity * 2 : 16;
    while (c < a->fn_type_param_count + count)
      c *= 2;
    void *p = realloc(a->fn_type_params, c * sizeof(*a->fn_type_params));
    if (!p) {
      a->allocation_failed = true;
      return DYN_TYPE_ERROR;
    }
    a->fn_type_params = p;
    a->fn_type_param_capacity = c;
  }
  uint32_t start = (uint32_t)a->fn_type_param_count;
  for (uint32_t i = 0; i < count; ++i)
    a->fn_type_params[a->fn_type_param_count++] = params[i];
  a->fn_types[a->fn_type_count] =
      (DynAstFnType){result, start, count, variadic, in_region};
  if (sema_work) sema_work_created(3, (uint32_t)a->fn_type_count);
  return DYN_TYPE_FN_BASE + a->fn_type_count++;
}
static DynType function_pointer_type(DynAstProgram *a, uint32_t id) {
  DynAstFn *f = &a->functions[id];
  DynType *params = calloc(f->param_count, sizeof(*params));
  if (f->param_count && !params) {
    a->allocation_failed = true;
    return DYN_TYPE_ERROR;
  }
  for (uint32_t i = 0; i < f->param_count; ++i)
    params[i] = a->params[f->param_start + i].type;
  DynType signature = sema_intern_fn_type_full(
      a, params, f->param_count, f->return_type, f->foreign && f->variadic, f->in_region);
  free(params);
  return signature == DYN_TYPE_ERROR ? signature
                                     : sema_intern_pointer(a, signature, false);
}
static DynType function_signature_type(DynAstProgram *a, uint32_t id) {
  DynAstFn *f = &a->functions[id];
  DynType *params = calloc(f->param_count, sizeof(*params));
  if (f->param_count && !params) {
    a->allocation_failed = true;
    return DYN_TYPE_ERROR;
  }
  for (uint32_t i = 0; i < f->param_count; ++i)
    params[i] = a->params[f->param_start + i].type;
  DynType result =
      sema_intern_fn_type_full(a, params, f->param_count, f->return_type, false, f->in_region);
  free(params);
  return result;
}
/* The type tables only fail to grow when memory runs out: report it, or the
   ERROR type would pass as an earlier, already reported error. */
static DynType reported_type(DynType type, DynSpan span, const DynSource *s, unsigned *errors) {
  if (type == DYN_TYPE_ERROR) error_out_of_memory(span, s, errors);
  return type;
}
bool sema_type_is_fallible(const DynAstProgram *a, DynType t) {
  return dyn_type_is_enum(t) && t - DYN_TYPE_ENUM_BASE < a->enum_count &&
         a->enums[t - DYN_TYPE_ENUM_BASE].is_fallible;
}
bool sema_type_is_error_union(const DynAstProgram *a, DynType t) {
  return dyn_type_is_enum(t) && t - DYN_TYPE_ENUM_BASE < a->enum_count &&
         a->enums[t - DYN_TYPE_ENUM_BASE].is_error_union;
}
static uint32_t error_members(const DynAstProgram *a, DynType t, DynType out[64]) {
  if (t == DYN_TYPE_VOID || t == DYN_TYPE_ERROR) return 0;
  if (sema_type_is_error_union(a, t)) {
    const DynAstEnum *en = &a->enums[t - DYN_TYPE_ENUM_BASE];
    uint32_t n = en->variant_count < 64 ? en->variant_count : 64;
    for (uint32_t i = 0; i < n; ++i)
      out[i] = a->variants[en->variant_start + i].payload_type;
    return n;
  }
  out[0] = t;
  return 1;
}
static bool error_is_subset(const DynAstProgram *a, DynType from, DynType to) {
  if (from == to || from == DYN_TYPE_ERROR || to == DYN_TYPE_ERROR) return true;
  if (to == DYN_TYPE_VOID) return true;
  if (from == DYN_TYPE_VOID) return false;
  DynType fm[64], tm[64];
  uint32_t fn = error_members(a, from, fm);
  uint32_t tn = error_members(a, to, tm);
  for (uint32_t i = 0; i < fn; ++i) {
    bool found = false;
    for (uint32_t j = 0; j < tn; ++j)
      if (fm[i] == tm[j]) { found = true; break; }
    if (!found) return false;
  }
  return true;
}
static bool same_custom_map(const DynAstProgram *a, DynType x, DynType y) {
  if (!dyn_type_is_struct(x) || !dyn_type_is_struct(y)) return false;
  const DynAstStruct *sx = &a->structs[x - DYN_TYPE_STRUCT_BASE];
  const DynAstStruct *sy = &a->structs[y - DYN_TYPE_STRUCT_BASE];
  if (!sx->is_map || !sy->is_map) return false;
  return sx->key_type == sy->key_type && sx->val_type == sy->val_type &&
         sx->map_hash_fn == sy->map_hash_fn && sx->map_eq_fn == sy->map_eq_fn &&
         sx->map_hash_fn != UINT32_MAX && sx->map_eq_fn != UINT32_MAX;
}
bool sema_can_convert(Sema *sema, DynAstProgram *a, DynType from,
                      DynType to);
static bool can_convert(Sema *sema, DynAstProgram *a, DynType from,
                        DynType to) { return sema_can_convert(sema, a, from, to); }
bool sema_can_convert(Sema *sema, DynAstProgram *a, DynType from,
                      DynType to) {
  if (to == DYN_TYPE_ANY && from != DYN_TYPE_VOID && from != DYN_TYPE_ERROR &&
      !sema_type_is_fallible(a, from))
    return true;
  if (lossless(sema, from, to))
    return true;
  if (a->has_custom_maps && same_custom_map(a, from, to))
    return true;
  if (sema_type_is_error_union(a, to) && dyn_type_is_enum(from) &&
      !sema_type_is_fallible(a, from) && error_is_subset(a, from, to))
    return true;
  DynAstPointer *f = sema_pointer_info(a, from), *t = sema_pointer_info(a, to);
  /* Like C's void *: typed to raw is implicit, raw to typed needs #cast. */
  if (f && to == DYN_TYPE_RAWPTR)
    return !f->is_const;
  if (f && t) {
    if (f->pointee == t->pointee && !f->is_const && t->is_const)
      return true;
    if (a->has_custom_maps && same_custom_map(a, f->pointee, t->pointee) && (!f->is_const || t->is_const))
      return true;
    return false;
  }
  DynAstSlice *fs = slice_info(a, from), *ts = slice_info(a, to);
  if (from == DYN_TYPE_STRING && ts && ts->element == DYN_TYPE_U8 && ts->is_const)
    return true;
  if (ts && ts->is_const) {
    DynAstArray *fa = array_info(a, from);
    if (fa && fa->element == ts->element) return true;
    DynAstStruct *fda = sema_dyn_array_info(a, from);
    if (fda && fda->elem_type == ts->element) return true;
    DynAstPointer *fp = sema_pointer_info(a, from);
    if (fp) {
      DynAstStruct *pda = sema_dyn_array_info(a, fp->pointee);
      if (pda && pda->elem_type == ts->element) return true;
    }
  }
  return fs && ts && fs->element == ts->element && !fs->is_const &&
         ts->is_const;
}
static bool is_const_slice_borrow(DynAstProgram *a, DynExprId id, DynType target) {
  if (id == DYN_NO_EXPR || id >= a->expression_count) return false;
  DynAstSlice *ts = sema_slice_info(a, target);
  if (!ts || !ts->is_const) return false;
  DynAstStruct *fda = sema_dyn_array_info(a, a->expressions[id].type);
  return fda && fda->elem_type == ts->element;
}
static bool fits_argument(Sema *sema, DynAstProgram *a, DynType value, DynType target) {
  return value == target || can_convert(sema, a, value, target);
}
DynExprId sema_convert_expr(DynAstProgram *a, DynExprId source,
                              DynType target) {
  if (a->expression_count == a->expression_capacity) {
    SEMA_SERIAL_ONLY(return DYN_NO_EXPR);
    size_t c = a->expression_capacity ? a->expression_capacity * 2 : 32;
    void *p = realloc(a->expressions, c * sizeof(*a->expressions));
    if (!p) {
      a->allocation_failed = true;
      return DYN_NO_EXPR;
    }
    a->expressions = p;
    a->expression_capacity = c;
  }
  DynExprId id = (DynExprId)a->expression_count;
  DynAstSlice *ts = sema_slice_info(a, target);
  DynType src_t = (source != DYN_NO_EXPR && source < a->expression_count) ? a->expressions[source].type : DYN_TYPE_ERROR;
  if (ts && ts->is_const &&
      (dyn_type_is_array(src_t) || sema_dyn_array_info(a, src_t) ||
       (sema_pointer_info(a, src_t) && sema_dyn_array_info(a, sema_pointer_info(a, src_t)->pointee)))) {
    a->expressions[a->expression_count++] = (DynAstExpr){
        .kind = DYN_EXPR_SLICE,
        .type = target,
        .span = a->expressions[source].span,
        .left = source,
        .right = DYN_NO_EXPR,
        .integer = DYN_NO_EXPR};
    return id;
  }
  a->expressions[a->expression_count++] = (DynAstExpr){.kind = DYN_EXPR_CONVERT,
                                                       .type = target,
                                                       .left = source,
                                                       .right = DYN_NO_EXPR};
  return id;
}
/* Indexes and slice bounds take an integer that converts to usize on every
   target (rule 7): up to 32 bits, or usize and isize. They stay bounds
   checked: a signed operand converts to usize with sign extension, so a
   negative value becomes huge and fails the length check. */
static DynExprId index_operand(Sema *sema, DynAstProgram *a, DynExprId operand, DynType t,
                               DynSpan span, const DynSource *s, unsigned *errors,
                               const char *what) {
  char message[128];
  if (!sema_integer(sema, t)) {
    snprintf(message, sizeof(message), "%s requires integer", what);
    sema_error_span(span, s, errors, message);
    return operand;
  }
  const DynAstExpr *cast = &a->expressions[operand];
  if (s->context.vet && cast->kind == DYN_EXPR_CAST && cast->left != DYN_NO_EXPR &&
      vet_cast_builtin(s, cast->span) &&
      !(sema->current_function != UINT32_MAX && a->functions[sema->current_function].is_instance)) {
    DynType from = a->expressions[cast->left].type;
    if (from != DYN_TYPE_ERROR)
      vet_cast_report(s, cast->span, a->expressions[cast->left].span, t == DYN_TYPE_USIZE &&
          (from == DYN_TYPE_USIZE || (from != DYN_TYPE_ISIZE && sema_integer(sema, from) && bits(sema, from) <= 32)));
  }
  DynType base = sema_underlying_type(a, t);
  if (base != DYN_TYPE_USIZE && base != DYN_TYPE_ISIZE && bits(sema, base) > 32) {
    char type[128], replacement[512];
    sema_display_type_name(a, t, s, type, sizeof(type));
    DynSpan written = expr_full_span(a, operand, 0);
    int length = (int)(written.end_byte - written.start_byte);
    if (length > 0 && length < 400) {
      snprintf(replacement, sizeof(replacement), "#cast(usize, %.*s)", length, s->text + written.start_byte);
      dyn_diagnostic_fix(s, span.start_byte, written.start_byte, written.end_byte, replacement, true);
      sema_error_format(span, s, errors, "%s of type %s may not fit usize on 32-bit targets: write %s", what, type,
                   replacement);
    } else {
      sema_error_format(span, s, errors, "%s of type %s may not fit usize on 32-bit targets: write #cast(usize, value)",
                   what, type);
    }
    return operand;
  }
  if (!signed_int(sema, t)) return operand;
  return sema_convert_expr(a, operand, DYN_TYPE_USIZE);
}

/* follow > 0 also folds through conversions and constant names, up to that
   many steps; only #assert uses it. */
static DynExprId assert_operand(DynAstProgram *a, DynExprId id);
static ConstantInt constant_int_at(DynAstProgram *a, DynExprId id, unsigned follow) {
  if (id == DYN_NO_EXPR)
    return (ConstantInt){0};
  DynAstExpr *e = &a->expressions[id];
  /* Wrapped results depend on the type's width; they are folded by codegen. */
  if (e->wrap || e->type == DYN_TYPE_I128 || e->type == DYN_TYPE_U128 || e->kind == DYN_EXPR_INT128)
    return (ConstantInt){0};
  if (follow && e->kind == DYN_EXPR_CONVERT)
    return constant_int_at(a, e->left, follow - 1);
  /* #cast to an integer type keeps a constant that fits it, so a const
     such as -#cast(isize, #typeof(Frame).size) stays one (an #asm immediate). */
  if (follow && e->kind == DYN_EXPR_CAST && e->left != DYN_NO_EXPR) {
    int64_t low, high;
    switch (e->type) {
    case DYN_TYPE_I8: low = INT8_MIN; high = INT8_MAX; break;
    case DYN_TYPE_U8: low = 0; high = UINT8_MAX; break;
    case DYN_TYPE_I16: low = INT16_MIN; high = INT16_MAX; break;
    case DYN_TYPE_U16: low = 0; high = UINT16_MAX; break;
    case DYN_TYPE_I32: low = INT32_MIN; high = INT32_MAX; break;
    case DYN_TYPE_U32: low = 0; high = UINT32_MAX; break;
    case DYN_TYPE_I64: case DYN_TYPE_ISIZE: low = INT64_MIN; high = INT64_MAX; break;
    case DYN_TYPE_U64: case DYN_TYPE_USIZE: low = 0; high = INT64_MAX; break;
    default: return (ConstantInt){0};
    }
    ConstantInt x = constant_int_at(a, e->left, follow - 1);
    if (!x.valid || x.value < low || x.value > high) return (ConstantInt){0};
    return x;
  }
  if (follow && e->kind == DYN_EXPR_GLOBAL && e->integer < a->global_count &&
      a->globals[e->integer].is_const)
    return constant_int_at(a, a->globals[e->integer].initializer, follow - 1);
  if (follow && e->kind == DYN_EXPR_NAME && e->integer < a->local_count &&
      a->locals[e->integer].has_const_init)
    return constant_int_at(a, a->locals[e->integer].const_init, follow - 1);
  if (follow && e->kind == DYN_EXPR_FIELD) {
    DynExprId resolved = assert_operand(a, id);
    if (resolved != DYN_NO_EXPR && resolved != id)
      return constant_int_at(a, resolved, follow - 1);
  }
  if (e->kind == DYN_EXPR_INT || e->kind == DYN_EXPR_CHAR) {
    /* A folded negative constant of a signed type is its two's complement. */
    bool is_signed = e->type == DYN_TYPE_I8 || e->type == DYN_TYPE_I16 || e->type == DYN_TYPE_I32 ||
                     e->type == DYN_TYPE_I64 || e->type == DYN_TYPE_ISIZE;
    if (e->integer > INT64_MAX && is_signed && e->kind == DYN_EXPR_INT)
      return (ConstantInt){.valid = true, .value = (int64_t)e->integer};
    if (e->integer > INT64_MAX)
      return (ConstantInt){.overflow = true};
    return (ConstantInt){.valid = true, .value = (int64_t)e->integer};
  }
  if (e->kind == DYN_EXPR_UNARY) {
    if (e->op == DYN_OP_NEG && e->boolean &&
        a->expressions[e->left].kind == DYN_EXPR_INT) {
      uint64_t magnitude = a->expressions[e->left].integer;
      if (magnitude > (UINT64_C(1) << 63))
        return (ConstantInt){.overflow = true};
      return (ConstantInt){.valid = true,
                           .value = magnitude == UINT64_C(1) << 63
                                        ? INT64_MIN
                                        : -(int64_t)magnitude};
    }
    ConstantInt x = constant_int_at(a, e->left, follow);
    if (!x.valid)
      return x;
    if (e->op == DYN_OP_NEG) {
      if (x.value == INT64_MIN)
        return (ConstantInt){.overflow = true};
      x.value = -x.value;
    } else if (e->op == DYN_OP_BIT_NOT)
      x.value = ~x.value;
    else
      x.valid = false;
    return x;
  }
  if (e->kind != DYN_EXPR_BINARY)
    return (ConstantInt){0};
  ConstantInt l = constant_int_at(a, e->left, follow), r = constant_int_at(a, e->right, follow);
  if (!l.valid || !r.valid)
    return (ConstantInt){.overflow = l.overflow || r.overflow};
  int64_t v = 0;
  bool overflow = false;
  switch (e->op) {
  case DYN_OP_ADD:
    overflow = (r.value > 0 && l.value > INT64_MAX - r.value) ||
               (r.value < 0 && l.value < INT64_MIN - r.value);
    if (!overflow)
      v = l.value + r.value;
    break;
  case DYN_OP_SUB:
    overflow = (r.value < 0 && l.value > INT64_MAX + r.value) ||
               (r.value > 0 && l.value < INT64_MIN + r.value);
    if (!overflow)
      v = l.value - r.value;
    break;
  case DYN_OP_MUL:
    if (l.value == 0 || r.value == 0)
      v = 0;
    else if ((l.value > 0 && r.value > 0 && l.value > INT64_MAX / r.value) ||
             (l.value > 0 && r.value < 0 && r.value < INT64_MIN / l.value) ||
             (l.value < 0 && r.value > 0 && l.value < INT64_MIN / r.value) ||
             (l.value < 0 && r.value < 0 && l.value < INT64_MAX / r.value))
      overflow = true;
    else
      v = l.value * r.value;
    break;
  case DYN_OP_DIV:
  case DYN_OP_REM:
    if (r.value == 0)
      return (ConstantInt){0};
    if (l.value == INT64_MIN && r.value == -1)
      overflow = true;
    else
      v = e->op == DYN_OP_DIV ? l.value / r.value : l.value % r.value;
    break;
  case DYN_OP_SHL:
    if (r.value < 0 || r.value >= 64)
      overflow = true;
    else if (l.value < 0 || l.value > (INT64_MAX >> r.value))
      overflow = true;
    else
      v = l.value << r.value;
    break;
  case DYN_OP_SHR:
    if (r.value < 0 || r.value >= 64)
      overflow = true;
    else
      v = l.value >> r.value;
    break;
  case DYN_OP_BIT_AND:
    v = (int64_t)((uint64_t)l.value & (uint64_t)r.value);
    break;
  case DYN_OP_BIT_OR:
    v = (int64_t)((uint64_t)l.value | (uint64_t)r.value);
    break;
  case DYN_OP_BIT_XOR:
    v = (int64_t)((uint64_t)l.value ^ (uint64_t)r.value);
    break;
  default:
    return (ConstantInt){0};
  }
  return (ConstantInt){.valid = !overflow, .overflow = overflow, .value = v};
}
static ConstantInt constant_int(DynAstProgram *a, DynExprId id) {
  return constant_int_at(a, id, 0);
}
/* follow > 0 also folds through conversions and constant names, up to that
   many steps; only #assert uses it. */
static ConstantUInt constant_uint_at(DynAstProgram *a, DynExprId id, unsigned follow) {
  if (id == DYN_NO_EXPR)
    return (ConstantUInt){0};
  DynAstExpr *e = &a->expressions[id];
  /* Wrapped results depend on the type's width; they are folded by codegen. */
  if (e->wrap || e->type == DYN_TYPE_I128 || e->type == DYN_TYPE_U128 || e->kind == DYN_EXPR_INT128)
    return (ConstantUInt){0};
  if (follow && (e->kind == DYN_EXPR_CONVERT || e->kind == DYN_EXPR_CAST))
    return constant_uint_at(a, e->left, follow - 1);
  if (follow && e->kind == DYN_EXPR_GLOBAL && e->integer < a->global_count &&
      a->globals[e->integer].is_const)
    return constant_uint_at(a, a->globals[e->integer].initializer, follow - 1);
  if (follow && e->kind == DYN_EXPR_NAME && e->integer < a->local_count &&
      a->locals[e->integer].has_const_init)
    return constant_uint_at(a, a->locals[e->integer].const_init, follow - 1);
  if (follow && e->kind == DYN_EXPR_FIELD) {
    DynExprId resolved = assert_operand(a, id);
    if (resolved != DYN_NO_EXPR && resolved != id)
      return constant_uint_at(a, resolved, follow - 1);
  }
  if (e->kind == DYN_EXPR_INT || e->kind == DYN_EXPR_CHAR)
    return (ConstantUInt){.valid = true, .value = e->integer};
  if (e->kind == DYN_EXPR_UNARY) {
    ConstantUInt x = constant_uint_at(a, e->left, follow);
    if (!x.valid)
      return x;
    if (e->op == DYN_OP_BIT_NOT)
      x.value = ~x.value;
    else if (e->op == DYN_OP_NEG) {
      if (x.value)
        x.overflow = true;
      else
        x.value = 0;
    } else
      x.valid = false;
    return x;
  }
  if (e->kind != DYN_EXPR_BINARY)
    return (ConstantUInt){0};
  ConstantUInt l = constant_uint_at(a, e->left, follow), r = constant_uint_at(a, e->right, follow);
  if (!l.valid || !r.valid)
    return (ConstantUInt){.overflow = l.overflow || r.overflow};
  uint64_t v = 0;
  bool overflow = false;
  switch (e->op) {
  case DYN_OP_ADD:
    overflow = l.value > UINT64_MAX - r.value;
    if (!overflow)
      v = l.value + r.value;
    break;
  case DYN_OP_SUB:
    overflow = l.value < r.value;
    if (!overflow)
      v = l.value - r.value;
    break;
  case DYN_OP_MUL:
    overflow = l.value && r.value > UINT64_MAX / l.value;
    if (!overflow)
      v = l.value * r.value;
    break;
  case DYN_OP_DIV:
  case DYN_OP_REM:
    if (!r.value)
      return (ConstantUInt){0};
    v = e->op == DYN_OP_DIV ? l.value / r.value : l.value % r.value;
    break;
  case DYN_OP_SHL:
    overflow = r.value >= 64 || l.value > (UINT64_MAX >> r.value);
    if (!overflow)
      v = l.value << r.value;
    break;
  case DYN_OP_SHR:
    overflow = r.value >= 64;
    if (!overflow)
      v = l.value >> r.value;
    break;
  case DYN_OP_BIT_AND:
    v = l.value & r.value;
    break;
  case DYN_OP_BIT_OR:
    v = l.value | r.value;
    break;
  case DYN_OP_BIT_XOR:
    v = l.value ^ r.value;
    break;
  default:
    return (ConstantUInt){0};
  }
  return (ConstantUInt){.valid = !overflow, .overflow = overflow, .value = v};
}
static ConstantUInt constant_uint(DynAstProgram *a, DynExprId id) {
  return constant_uint_at(a, id, 0);
}
static bool constant_fits_type(Sema *sema, int64_t v, DynType t) {
  unsigned b = bits(sema, t);
  if (b == 128) return signed_int(sema, t) ? true : (sema_integer(sema, t) && v >= 0);
  if (signed_int(sema, t)) {
    if (b == 64)
      return true;
    int64_t min = -(INT64_C(1) << (b - 1)), max = (INT64_C(1) << (b - 1)) - 1;
    return v >= min && v <= max;
  }
  if (!sema_integer(sema, t) || v < 0)
    return false;
  return b == 64 || ((uint64_t)v <= (UINT64_C(1) << b) - 1);
}
bool sema_lvalue_const(DynAstProgram *, DynExprId);
bool sema_span_is(DynSpan p, const DynSource *s, const char *name) {
  size_t n = strlen(name);
  return p.end_byte - p.start_byte == n &&
         !memcmp(s->text + p.start_byte, name, n);
}
static bool reserve_reflection_items(DynAstProgram *a, size_t extra) {
  if (a->item_count + extra <= a->item_capacity)
    return true;
  SEMA_SERIAL_ONLY(return false);
  size_t c = a->item_capacity ? a->item_capacity * 2 : 16;
  while (c < a->item_count + extra)
    c *= 2;
  void *p = realloc(a->items, c * sizeof(*a->items));
  if (!p) {
    a->allocation_failed = true;
    return false;
  }
  a->items = p;
  a->item_capacity = c;
  return true;
}
static bool reserve_reflection_string(DynAstProgram *a) {
  SEMA_SERIAL_ONLY(return false);
  if (a->string_count < a->string_capacity)
    return true;
  size_t c = a->string_capacity ? a->string_capacity * 2 : 8;
  void *p = realloc(a->strings, c * sizeof(*a->strings));
  if (!p) {
    a->allocation_failed = true;
    return false;
  }
  a->strings = p;
  a->string_capacity = c;
  return true;
}
/* names, when present, spells generic parameter i as $names[i]. */
static void type_name_params(DynAstProgram *a, DynType t, const DynSource *s,
                             char *out, size_t cap, const DynSpan *names) {
  if (!cap)
    return;
  out[0] = 0;
  const char *basic = dyn_type_name(t);
  if (t < DYN_TYPE_STRUCT_BASE && basic && strcmp(basic, "unknown")) {
    snprintf(out, cap, "%s", basic);
    return;
  }
  if (dyn_type_is_enum(t)) {
    const DynAstEnum *en = &a->enums[t - DYN_TYPE_ENUM_BASE];
    if (en->is_fallible) {
      char ok_buf[256] = "", err_buf[256] = "";
      if (en->ok_type != DYN_TYPE_VOID)
        type_name_params(a, en->ok_type, s, ok_buf, sizeof(ok_buf), names);
      if (en->err_type != DYN_TYPE_VOID)
        type_name_params(a, en->err_type, s, err_buf, sizeof(err_buf), names);
      snprintf(out, cap, "%s!%s", ok_buf, err_buf);
      return;
    }
    if (en->is_error_union) {
      size_t used = 0;
      out[0] = 0;
      for (uint32_t i = 0; i < en->variant_count && used + 4 < cap; ++i) {
        char mem[256];
        type_name_params(a, a->variants[en->variant_start + i].payload_type, s, mem, sizeof(mem), names);
        used += (size_t)snprintf(out + used, cap - used, "%s%s", i ? " | " : "", mem);
      }
      return;
    }
  }
  if (dyn_type_is_struct(t)) {
    DynAstStruct *ds = &a->structs[t - DYN_TYPE_STRUCT_BASE];
    if (ds->is_dyn_array) {
      char elem[384];
      type_name_params(a, ds->elem_type, s, elem, sizeof(elem), names);
      snprintf(out, cap, "[..]%s", elem);
      return;
    }
    if (ds->is_map) {
      char kt[192], vt[192];
      type_name_params(a, ds->key_type, s, kt, sizeof(kt), names);
      type_name_params(a, ds->val_type, s, vt, sizeof(vt), names);
      snprintf(out, cap, "map[%s]%s", kt, vt);
      return;
    }
  }
  if (dyn_type_is_struct(t) || dyn_type_is_enum(t)) {
    DynSpan p = dyn_type_is_struct(t)
                    ? a->structs[a->structs[t - DYN_TYPE_STRUCT_BASE].template_of ? a->structs[t - DYN_TYPE_STRUCT_BASE].template_of - 1 : t - DYN_TYPE_STRUCT_BASE].name
                    : a->enums[a->enums[t - DYN_TYPE_ENUM_BASE].template_of ? a->enums[t - DYN_TYPE_ENUM_BASE].template_of - 1 : t - DYN_TYPE_ENUM_BASE].name;
    size_t begin = p.start_byte, length = p.end_byte - p.start_byte;
    if (!type_names_qualified) begin += dyn_module_prefix_length(s->text + begin, length);
    size_t used = 0;
    if (type_names_qualified && s->modules.count) {
      const char *mpath = dyn_source_module_symbol_path(s, dyn_source_module_at(s, p.start_byte));
      if (mpath) {
        dyn_symbol_readable_path(mpath, out, cap, &used);
        dyn_symbol_append(out, cap, &used, ".", 1);
      }
    }
    size_t n = p.end_byte - begin;
    if (n >= cap - used)
      n = cap - used - 1;
    memcpy(out + used, s->text + begin, n);
    used += n;
    out[used] = 0;
    uint32_t type_args = 0;
    const DynType *arguments = NULL;
    if (dyn_type_is_struct(t) && a->structs[t - DYN_TYPE_STRUCT_BASE].template_of) {
      type_args = a->structs[t - DYN_TYPE_STRUCT_BASE].type_param_count;
      arguments = a->structs[t - DYN_TYPE_STRUCT_BASE].type_args;
    } else if (dyn_type_is_enum(t) && a->enums[t - DYN_TYPE_ENUM_BASE].template_of) {
      type_args = a->enums[t - DYN_TYPE_ENUM_BASE].type_param_count;
      arguments = a->enums[t - DYN_TYPE_ENUM_BASE].type_args;
    }
    if (type_args) {
      for (uint32_t i = 0; i < type_args && used + 2 < cap; ++i) {
        char argument[128];
        type_name_params(a, arguments[i], s, argument, sizeof(argument), names);
        used += (size_t)snprintf(out + used, cap - used, "%s%s", i ? ", " : "<", argument);
      }
      if (used + 2 < cap) snprintf(out + used, cap - used, ">");
    }
    return;
  }
  char inner[384];
  if (dyn_type_is_pointer(t)) {
    DynAstPointer *p = sema_pointer_info(a, t);
    type_name_params(a, p->pointee, s, inner, sizeof(inner), names);
    /* A function value is a code pointer and is spelled fn(...) R. */
    if (dyn_type_is_function(p->pointee) && !p->is_const)
      snprintf(out, cap, "%.*s", cap > 1 ? (int)(cap - 1) : 0, inner);
    else
      snprintf(out, cap, "*%s%.*s", p->is_const ? "const " : "",
               cap > 8 ? (int)(cap - 8) : 0, inner);
    return;
  }
  if (dyn_type_is_array(t)) {
    DynAstArray *ar = array_info(a, t);
    type_name_params(a, ar->element, s, inner, sizeof(inner), names);
    snprintf(out, cap, "[%llu]%.*s", (unsigned long long)ar->length,
             cap > 24 ? (int)(cap - 24) : 0, inner);
    return;
  }
  if (dyn_type_is_slice(t)) {
    DynAstSlice *sl = slice_info(a, t);
    type_name_params(a, sl->element, s, inner, sizeof(inner), names);
    snprintf(out, cap, "[]%s%.*s", sl->is_const ? "const " : "",
             cap > 10 ? (int)(cap - 10) : 0, inner);
    return;
  }
  if (dyn_type_is_function(t)) {
    DynAstFnType *fn = fn_type_info(a, t);
    size_t at = (size_t)snprintf(out, cap, "fn(");
    for (uint32_t i = 0; i < fn->param_count && at < cap; ++i) {
      type_name_params(a, a->fn_type_params[fn->param_start + i], s, inner,
                     sizeof(inner), names);
      at += (size_t)snprintf(out + at, cap - at, "%s%s", i ? ", " : "", inner);
    }
    if (at < cap) {
      type_name_params(a, fn->return_type, s, inner, sizeof(inner), names);
      snprintf(out + at, cap - at, ") %s%s", inner, fn->in_region ? " in region" : "");
    }
    return;
  }
  if (names && dyn_type_is_param(t)) {
    DynSpan name = names[t - DYN_TYPE_PARAM_BASE];
    snprintf(out, cap, "%.*s", (int)(name.end_byte - name.start_byte), s->text + name.start_byte);
    return;
  }
  snprintf(out, cap, "unknown");
}
static void type_name_into(DynAstProgram *a, DynType t, const DynSource *s, char *out, size_t cap) {
  type_name_params(a, t, s, out, cap, NULL);
}
/* A type's id is the compiler's number for it, the same number an any
   holding a value of that type carries, so #typeof(value) on an any finds
   its TypeInfo by it. Unique within a program; not stable across builds. */
static uint64_t reflection_type_id(const DynAstProgram *a, DynType type) {
  (void)a;
  return (uint64_t)type;
}
static unsigned reflection_kind(DynAstProgram *a, Sema *sema, DynType t) {
  if (t == DYN_TYPE_VOID)
    return 1;
  if (t == DYN_TYPE_BOOL)
    return 2;
  if (sema_integer(sema, t))
    return 3;
  if (t == DYN_TYPE_F32 || t == DYN_TYPE_F64)
    return 4;
  if (dyn_type_is_pointer(t)) {
    DynType pointee = sema_underlying_type(a, a->pointers[t - DYN_TYPE_POINTER_BASE].pointee);
    return dyn_type_is_function(pointee) ? 10 : 5;
  }
  if (dyn_type_is_array(t))
    return 6;
  if (dyn_type_is_simd(t))
    return 18;
  if (dyn_type_is_slice(t))
    return 7;
  if (dyn_type_is_struct(t)) {
    const DynAstStruct *st = &a->structs[t - DYN_TYPE_STRUCT_BASE];
    if (st->is_dyn_array)
      return 14;
    if (st->is_map)
      return 15;
    if (st->is_union)
      return 17;
    return 8;
  }
  if (dyn_type_is_enum(t))
    return 9;
  if (dyn_type_is_function(t))
    return 10;
  if (t == DYN_TYPE_REGION)
    return 16;
  if (t == DYN_TYPE_RAWPTR || t == DYN_TYPE_CSTR)
    return 11;
  if (t == DYN_TYPE_ANY)
    return 12;
  if (t == DYN_TYPE_STRING)
    return 13;
  return 0;
}
void sema_display_type_name(DynAstProgram *a, DynType t, const DynSource *s,
                              char *out, size_t cap) {
  type_name_into(a, t, s, out, cap);
}
void dyn_type_format(DynAstProgram *a, DynType t, const DynSource *s, char *out,
                     size_t capacity) {
  sema_display_type_name(a, t, s, out, capacity);
}
void dyn_type_format_qualified(DynAstProgram *a, DynType t, const DynSource *s, char *out, size_t capacity) {
  type_names_qualified = true;
  sema_display_type_name(a, t, s, out, capacity);
  type_names_qualified = false;
}
#define type_name_into sema_display_type_name
static DynExprId reflection_expr(DynAstProgram *a, DynExprKind kind,
                                 DynType type, uint64_t integer) {
  if (!reserve_expr(a))
    return DYN_NO_EXPR;
  DynExprId id = (DynExprId)a->expression_count;
  a->expressions[a->expression_count++] = (DynAstExpr){.kind = kind,
                                                       .type = type,
                                                       .left = DYN_NO_EXPR,
                                                       .right = DYN_NO_EXPR,
                                                       .integer = integer};
  return id;
}
static DynExprId reflection_string(DynAstProgram *a, DynType type,
                                   const char *bytes, size_t length) {
  if (!reserve_reflection_string(a))
    return DYN_NO_EXPR;
  unsigned char *copy = dyn_ast_string_alloc(a, length);
  if (!copy)
    return DYN_NO_EXPR;
  if (length)
    memcpy(copy, bytes, length);
  uint32_t string = (uint32_t)a->string_count;
  a->strings[a->string_count++] = (DynAstString){copy, length};
  return reflection_expr(a, DYN_EXPR_STRING, type, string);
}
static DynExprId reflection_members(DynAstProgram *a, const DynSource *s,
                                    DynType member_type, DynType slice_type,
                                    const DynSpan *names, const DynType *types,
                                    uint32_t count, const char *const *builtin_names,
                                    const DynAstVariant *variants, const DynAstField *fields_of) {
  if (!count)
    return reflection_expr(a, DYN_EXPR_NIL, slice_type, 0);
  if (!reserve_reflection_items(a, (size_t)count * 4))
    return DYN_NO_EXPR;
  uint32_t array_start = (uint32_t)a->item_count;
  a->item_count += count;
  DynType name_type =
      a->fields[a->structs[member_type - DYN_TYPE_STRUCT_BASE].field_start]
          .type;
  for (uint32_t i = 0; i < count; ++i) {
    size_t n = names ? names[i].end_byte - names[i].start_byte : 0;
    const char *sname = names ? s->text + names[i].start_byte : "";
    if (builtin_names) { sname = builtin_names[i]; n = strlen(sname); }
    DynExprId name = reflection_string(a, name_type, sname, n);
    DynExprId type_id = reflection_expr(a, DYN_EXPR_INT, DYN_TYPE_U64,
                                        types[i] == DYN_TYPE_VOID ? 0 : reflection_type_id(a, types[i]));
    /* An enum variant's tag, a struct field's byte offset; arguments report 0. */
    uint64_t member_value = variants ? variants[i].tag : fields_of ? fields_of[i].offset : 0;
    DynExprId value = reflection_expr(a, DYN_EXPR_INT, DYN_TYPE_U64, member_value);
    if (name == DYN_NO_EXPR || type_id == DYN_NO_EXPR || value == DYN_NO_EXPR)
      return DYN_NO_EXPR;
    uint32_t fields = (uint32_t)a->item_count;
    a->items[a->item_count++] =
        (DynAstItem){.expression = name, .field_index = 0};
    a->items[a->item_count++] =
        (DynAstItem){.expression = type_id, .field_index = 1};
    a->items[a->item_count++] =
        (DynAstItem){.expression = value, .field_index = 2};
    DynExprId member = reflection_expr(a, DYN_EXPR_STRUCT, member_type,
                                       member_type - DYN_TYPE_STRUCT_BASE);
    if (member == DYN_NO_EXPR)
      return DYN_NO_EXPR;
    a->expressions[member].item_start = fields;
    a->expressions[member].item_count = 3;
    a->items[array_start + i] = (DynAstItem){.expression = member};
  }
  DynType array_type = sema_intern_array(a, member_type, count);
  DynExprId array = reflection_expr(a, DYN_EXPR_ARRAY, array_type, 0);
  DynExprId slice = reflection_expr(a, DYN_EXPR_SLICE, slice_type, DYN_NO_EXPR);
  if (array == DYN_NO_EXPR || slice == DYN_NO_EXPR)
    return DYN_NO_EXPR;
  a->expressions[array].item_start = array_start;
  a->expressions[array].item_count = count;
  a->expressions[slice].left = array;
  a->expressions[slice].right = DYN_NO_EXPR;
  return slice;
}

/* Format templates, for dyn vet: the spec grammar of fmt.template_piece, in
   C. vet_format_templates below finds the template functions and checks
   their calls that pass a literal template. */
DynType sema_check_expr(Sema *, DynAstProgram *, DynExprId, const DynSource *,
                          unsigned *, DynType);
/* An untyped or target-typed literal takes its type from the parameter once T is known. */
static bool untyped_literal(Sema *sema, DynAstProgram *a, DynExprId id, const DynSource *s) {
  if (id == DYN_NO_EXPR)
    return false;
  DynAstExpr e = a->expressions[id];
  /* nil, string literals, inferred .{ ... }, and shorthand .Variant take expected type. */
  if (e.kind == DYN_EXPR_NIL || (e.kind == DYN_EXPR_STRING && !e.boolean) ||
      (e.kind == DYN_EXPR_STRUCT && e.boolean) ||
      (e.kind == DYN_EXPR_ENUM && e.left == DYN_NO_EXPR))
    return true;
  return untyped_numeric_literal(sema, a, id, s);
}
/* Match a parameter pattern against an argument type, binding type
   parameters. Returns false only on a conflicting binding. A shape that does
   not match binds nothing; the ordinary argument check reports it. */
static bool bind_pattern(DynAstProgram *a, DynType pattern, DynType actual,
                         DynType *args, uint32_t *conflict) {
  if (actual == DYN_TYPE_ERROR)
    return true;
  if (dyn_type_is_param(pattern)) {
    uint32_t k = pattern - DYN_TYPE_PARAM_BASE;
    if (args[k] == DYN_TYPE_INFER)
      args[k] = actual;
    else if (args[k] != actual) {
      *conflict = k;
      a->bind_conflict = actual;
      return false;
    }
    return true;
  }
  if (dyn_type_is_struct(pattern) && dyn_type_is_struct(actual)) {
    DynAstStruct p = a->structs[pattern - DYN_TYPE_STRUCT_BASE],
                 v = a->structs[actual - DYN_TYPE_STRUCT_BASE];
    if (p.is_dyn_array && v.is_dyn_array)
      return bind_pattern(a, p.elem_type, v.elem_type, args, conflict);
    if (p.is_map && v.is_map)
      return bind_pattern(a, p.key_type, v.key_type, args, conflict) &&
             bind_pattern(a, p.val_type, v.val_type, args, conflict);
    if (!p.open_instance || p.template_of != v.template_of) return true;
    for (uint32_t i = 0; i < p.type_param_count; ++i)
      if (!bind_pattern(a, p.type_args[i], v.type_args[i], args, conflict)) return false;
    return true;
  }
  if (dyn_type_is_enum(pattern) && dyn_type_is_enum(actual)) {
    DynAstEnum p = a->enums[pattern - DYN_TYPE_ENUM_BASE],
               v = a->enums[actual - DYN_TYPE_ENUM_BASE];
    if (p.is_fallible && v.is_fallible) {
      if ((p.ok_type == DYN_TYPE_VOID) != (v.ok_type == DYN_TYPE_VOID) ||
          (p.err_type == DYN_TYPE_VOID) != (v.err_type == DYN_TYPE_VOID))
        return true;
      if (p.ok_type != DYN_TYPE_VOID && !bind_pattern(a, p.ok_type, v.ok_type, args, conflict))
        return false;
      if (p.err_type != DYN_TYPE_VOID && !bind_pattern(a, p.err_type, v.err_type, args, conflict))
        return false;
      return true;
    }
    if (!p.open_instance || p.template_of != v.template_of) return true;
    for (uint32_t i = 0; i < p.type_param_count; ++i)
      if (!bind_pattern(a, p.type_args[i], v.type_args[i], args, conflict)) return false;
    return true;
  }
  if (dyn_type_is_pointer(pattern) && dyn_type_is_pointer(actual)) {
    DynAstPointer p = a->pointers[pattern - DYN_TYPE_POINTER_BASE],
                  v = a->pointers[actual - DYN_TYPE_POINTER_BASE];
    return p.is_const || !v.is_const ? bind_pattern(a, p.pointee, v.pointee, args, conflict) : true;
  }
  if (dyn_type_is_slice(pattern) && dyn_type_is_slice(actual)) {
    DynAstSlice p = a->slices[pattern - DYN_TYPE_SLICE_BASE],
                v = a->slices[actual - DYN_TYPE_SLICE_BASE];
    return p.is_const || !v.is_const ? bind_pattern(a, p.element, v.element, args, conflict) : true;
  }
  if (dyn_type_is_array(pattern) && dyn_type_is_array(actual)) {
    DynAstArray p = a->arrays[pattern - DYN_TYPE_ARRAY_BASE],
                v = a->arrays[actual - DYN_TYPE_ARRAY_BASE];
    return p.length == v.length ? bind_pattern(a, p.element, v.element, args, conflict) : true;
  }
  if (dyn_type_is_function(pattern) && dyn_type_is_function(actual)) {
    /* fn(*$C) isize matches a named function: its parameters and result bind. */
    DynAstFnType p = a->fn_types[pattern - DYN_TYPE_FN_BASE],
                 v = a->fn_types[actual - DYN_TYPE_FN_BASE];
    if (p.param_count != v.param_count || p.variadic != v.variadic) return true;
    for (uint32_t i = 0; i < p.param_count; ++i)
      if (!bind_pattern(a, a->fn_type_params[p.param_start + i], a->fn_type_params[v.param_start + i], args, conflict))
        return false;
    return bind_pattern(a, p.return_type, v.return_type, args, conflict);
  }
  return true;
}
/* Whether a parameter pattern mentions type parameter `param` anywhere, as in
   `[]T`, `*T` or `Box(T)`. */
static bool pattern_mentions(DynAstProgram *a, DynType pattern, DynType param,
                             unsigned depth) {
  if (pattern == param) return true;
  if (depth > 32) return false;
  if (dyn_type_is_struct(pattern)) {
    DynAstStruct p = a->structs[pattern - DYN_TYPE_STRUCT_BASE];
    for (uint32_t i = 0; p.open_instance && i < p.type_param_count; ++i)
      if (pattern_mentions(a, p.type_args[i], param, depth + 1)) return true;
    return false;
  }
  if (dyn_type_is_enum(pattern)) {
    DynAstEnum p = a->enums[pattern - DYN_TYPE_ENUM_BASE];
    if (p.is_fallible)
      return (p.ok_type != DYN_TYPE_VOID && pattern_mentions(a, p.ok_type, param, depth + 1)) ||
             (p.err_type != DYN_TYPE_VOID && pattern_mentions(a, p.err_type, param, depth + 1));
    if (p.is_error_union) {
      for (uint32_t i = 0; i < p.variant_count; ++i)
        if (pattern_mentions(a, a->variants[p.variant_start + i].payload_type, param, depth + 1))
          return true;
      return false;
    }
    for (uint32_t i = 0; p.open_instance && i < p.type_param_count; ++i)
      if (pattern_mentions(a, p.type_args[i], param, depth + 1)) return true;
    return false;
  }
  if (dyn_type_is_pointer(pattern))
    return pattern_mentions(a, a->pointers[pattern - DYN_TYPE_POINTER_BASE].pointee, param, depth + 1);
  if (dyn_type_is_slice(pattern))
    return pattern_mentions(a, a->slices[pattern - DYN_TYPE_SLICE_BASE].element, param, depth + 1);
  if (dyn_type_is_array(pattern))
    return pattern_mentions(a, a->arrays[pattern - DYN_TYPE_ARRAY_BASE].element, param, depth + 1);
  if (dyn_type_is_function(pattern)) {
    DynAstFnType f = a->fn_types[pattern - DYN_TYPE_FN_BASE];
    for (uint32_t i = 0; i < f.param_count; ++i)
      if (pattern_mentions(a, a->fn_type_params[f.param_start + i], param, depth + 1)) return true;
    return pattern_mentions(a, f.return_type, param, depth + 1);
  }
  return false;
}
static void apply_generic_defaults(DynAstProgram *a, const DynAstGeneric *g, DynType *args) {
  bool progress = true;
  for (uint32_t pass = 0; progress && pass < g->type_param_count; ++pass) {
    progress = false;
    for (uint32_t k = 0; k < g->type_param_count; ++k) {
      if (args[k] != DYN_TYPE_INFER) continue;
      DynType def = g->type_defaults[k];
      if (def == DYN_TYPE_INFER || def == DYN_TYPE_ERROR) continue;
      bool ready = true, mentions_any = false;
      for (uint32_t j = 0; j < g->type_param_count; ++j) {
        if (pattern_mentions(a, def, DYN_TYPE_PARAM_BASE + j, 0)) {
          mentions_any = true;
          if (args[j] == DYN_TYPE_INFER || args[j] == DYN_TYPE_ERROR) {
            ready = false;
            break;
          }
        }
      }
      if (!ready) continue;
      args[k] = mentions_any
                    ? (sema_work ? (sema_work_abort(), DYN_TYPE_ERROR) : dyn_ast_substitute(a, def, args))
                    : def;
      progress = true;
    }
  }
}
/* Generic symbols need canonical type identity, not diagnostic names (which
   strip module prefixes and truncate long compound types). Nominal names in
   the merged source carry stable module prefixes; never hash AST table IDs. */
static uint64_t instance_hash_word(uint64_t hash, uint64_t value) {
  for (unsigned i = 0; i < 8; ++i) {
    hash = (hash ^ (unsigned char)value) * UINT64_C(1099511628211);
    value >>= 8;
  }
  return hash;
}
static uint64_t instance_hash_type(DynAstProgram *a, const DynSource *s,
                                   DynType type, uint64_t hash) {
  DynSpan name = {0};
  if (dyn_type_is_struct(type)) {
    hash = instance_hash_word(hash, DYN_TYPE_STRUCT_BASE);
    DynAstStruct st = a->structs[type - DYN_TYPE_STRUCT_BASE];
    if (st.template_of) {
      hash = instance_hash_type(a, s, DYN_TYPE_STRUCT_BASE + st.template_of - 1, hash);
      for (uint32_t i = 0; i < st.type_param_count; ++i)
        hash = instance_hash_type(a, s, st.type_args[i], hash);
      return hash;
    }
    name = st.name;
  } else if (dyn_type_is_enum(type)) {
    DynAstEnum en = a->enums[type - DYN_TYPE_ENUM_BASE];
    hash = instance_hash_word(hash, DYN_TYPE_ENUM_BASE);
    if (en.is_fallible) {
      hash = instance_hash_word(hash, 1);
      hash = instance_hash_type(a, s, en.ok_type, hash);
      return instance_hash_type(a, s, en.err_type, hash);
    }
    if (en.is_error_union) {
      hash = instance_hash_word(hash, 2);
      hash = instance_hash_word(hash, en.variant_count);
      for (uint32_t i = 0; i < en.variant_count; ++i)
        hash = instance_hash_type(a, s, a->variants[en.variant_start + i].payload_type, hash);
      return hash;
    }
    if (en.template_of) {
      hash = instance_hash_type(a, s, DYN_TYPE_ENUM_BASE + en.template_of - 1, hash);
      for (uint32_t i = 0; i < en.type_param_count; ++i)
        hash = instance_hash_type(a, s, en.type_args[i], hash);
      return hash;
    }
    name = en.name;
  } else if (dyn_type_is_pointer(type)) {
    DynAstPointer p = a->pointers[type - DYN_TYPE_POINTER_BASE];
    hash = instance_hash_word(hash, DYN_TYPE_POINTER_BASE);
    hash = instance_hash_word(hash, p.is_const);
    return instance_hash_type(a, s, p.pointee, hash);
  } else if (dyn_type_is_array(type)) {
    DynAstArray v = a->arrays[type - DYN_TYPE_ARRAY_BASE];
    hash = instance_hash_word(hash, DYN_TYPE_ARRAY_BASE);
    hash = instance_hash_word(hash, v.length);
    return instance_hash_type(a, s, v.element, hash);
  } else if (dyn_type_is_slice(type)) {
    DynAstSlice v = a->slices[type - DYN_TYPE_SLICE_BASE];
    hash = instance_hash_word(hash, DYN_TYPE_SLICE_BASE);
    hash = instance_hash_word(hash, v.is_const);
    return instance_hash_type(a, s, v.element, hash);
  } else if (dyn_type_is_function(type)) {
    DynAstFnType f = a->fn_types[type - DYN_TYPE_FN_BASE];
    hash = instance_hash_word(hash, DYN_TYPE_FN_BASE);
    hash = instance_hash_word(hash, f.variadic);
    hash = instance_hash_word(hash, f.param_count);
    hash = instance_hash_type(a, s, f.return_type, hash);
    for (uint32_t i = 0; i < f.param_count; ++i)
      hash = instance_hash_type(a, s, a->fn_type_params[f.param_start + i], hash);
    return hash;
  } else {
    return instance_hash_word(hash, type);
  }
  hash = instance_hash_word(hash, name.end_byte - name.start_byte);
  for (uint32_t i = name.start_byte; i < name.end_byte; ++i)
    hash = (hash ^ (unsigned char)s->text[i]) * UINT64_C(1099511628211);
  return hash;
}
static uint64_t instance_hash(DynAstProgram *a, const DynSource *s,
                              const DynType *args, uint32_t count) {
  uint64_t hash = instance_hash_word(UINT64_C(1469598103934665603), count);
  for (uint32_t i = 0; i < count; ++i)
    hash = instance_hash_type(a, s, args[i], hash);
  return hash;
}
/* Infer type arguments, find or create the instance, and check the call
   against the instance's concrete signature. Type arguments are removed from
   the call, so later passes see an ordinary direct call. */
/* The instance of a generic function for args, as a function value. */
/* The instance being checked, if any, made the call that created function. */
static void sema_instance_caller(Sema *sema, DynAstProgram *a, uint32_t function) {
  if (sema->current_function != UINT32_MAX && a->functions[sema->current_function].is_instance)
    a->instances[a->functions[function].instance].caller = a->functions[sema->current_function].instance;
}
static bool sema_check_type_constraints(Sema *sema, DynAstProgram *a,
                                        const DynAstTypeConstraint *constraints,
                                        uint32_t count, const DynType *args,
                                        DynSpan call, const DynSource *s,
                                        unsigned *errors);
static DynType generic_function_value(Sema *sema, DynAstProgram *a, DynExprId id, uint32_t generic,
                                      const DynType *args, DynSpan call, const DynSource *s, unsigned *errors) {
  const DynAstGeneric *gp = &a->generics[generic];
  if (gp->variadic) {
    sema_error_span(call, s, errors, "native variadic function pointers are not supported");
    return a->expressions[id].type = DYN_TYPE_ERROR;
  }
  uint32_t function = UINT32_MAX;
  for (size_t i = 0; i < a->instance_count && function == UINT32_MAX; ++i)
    if (a->instances[i].generic == generic &&
        !memcmp(a->instances[i].args, args, gp->type_param_count * sizeof(*args)))
      function = a->instances[i].function;
  if (function == UINT32_MAX) {
    SEMA_SERIAL_ONLY(return a->expressions[id].type = DYN_TYPE_ERROR);
    if (!sema_check_type_constraints(sema, a, gp->type_constraints, gp->type_param_count, args, call, s, errors))
      return a->expressions[id].type = DYN_TYPE_ERROR;
    uint32_t depth = 0;
    if (sema->current_function != UINT32_MAX &&
        a->functions[sema->current_function].is_instance)
      depth = a->instances[a->functions[sema->current_function].instance].depth + 1;
    if (depth >= DYN_MAX_INSTANCE_DEPTH) {
      sema_error_span(call, s, errors, "generic instances nest too deeply (limit 32)");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    function = dyn_ast_instantiate(a, s, generic, args, depth, call,
                                   instance_hash(a, s, args, gp->type_param_count));
    if (function == UINT32_MAX) {
      error_out_of_memory(call, s, errors);
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    sema_instance_caller(sema, a, function);
  }
  DynAstExpr *e = &a->expressions[id];
  e->kind = DYN_EXPR_FUNCTION;
  e->integer = function;
  e->left = DYN_NO_EXPR;
  e->item_count = 0;
  return e->type = reported_type(function_pointer_type(a, function), call, s, errors);
}
static bool sema_borrow_nocopy_into_any(DynAstProgram *a, DynExprId *arg_id,
                                        DynType target);
static void check_nocopy_value(DynAstProgram *a, DynExprId id, const DynSource *s,
                               unsigned *errors);
static DynType check_generic_call(Sema *sema, DynAstProgram *a, DynExprId id,
                                  uint32_t generic, const DynSource *s,
                                  unsigned *errors, DynType call_expected) {
  DynType call_fallible_ok = sema->expected_fallible_ok;
  sema->expected_fallible_ok = DYN_TYPE_INFER;
  const DynAstGeneric *gp = &a->generics[generic];
  DynSpan call = a->expressions[id].span;
  uint32_t item_start = a->expressions[id].item_start,
           item_count = a->expressions[id].item_count,
           type_arg_count = a->expressions[id].type_arg_count;
  /* Standalone `f<T, ...>` names a generic instance as a function value. */
  if (a->expressions[id].instance) {
    DynType args[DYN_MAX_TYPE_PARAMS];
    for (uint32_t k = 0; k < DYN_MAX_TYPE_PARAMS; ++k) args[k] = DYN_TYPE_INFER;
    bool types = type_arg_count <= gp->type_param_count;
    bool has_placeholder = false;
    for (uint32_t k = 0; types && k < type_arg_count; ++k) {
      DynExprId arg = a->items[item_start + k].expression;
      if (arg == DYN_NO_EXPR || a->expressions[arg].kind != DYN_EXPR_TYPE) { types = false; break; }
      args[k] = a->expressions[arg].type;
      if (args[k] == DYN_TYPE_INFER) has_placeholder = true;
      else types = args[k] != DYN_TYPE_ERROR;
    }
    if (types && (type_arg_count < gp->type_param_count || has_placeholder)) {
      apply_generic_defaults(a, gp, args);
      for (uint32_t k = 0; types && k < gp->type_param_count; ++k)
        types = args[k] != DYN_TYPE_INFER && args[k] != DYN_TYPE_ERROR;
    }
    if (!types) {
      char message[160];
      snprintf(message, sizeof(message),
               "expected %u type argument%s for this generic function",
               gp->type_param_count, gp->type_param_count == 1 ? "" : "s");
      sema_error_span(call, s, errors, message);
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    return generic_function_value(sema, a, id, generic, args, call, s, errors);
  }
  uint32_t value_count = item_count - type_arg_count;
  if ((!gp->variadic && value_count != gp->param_count) ||
      (gp->variadic && value_count < gp->param_count)) {
    sema_error_span(call, s, errors, "function argument count mismatch");
    return a->expressions[id].type = DYN_TYPE_ERROR;
  }
  if (type_arg_count > gp->type_param_count) {
    char message[160];
    snprintf(message, sizeof(message),
             "expected at most %u type argument%s, got %u",
             gp->type_param_count, gp->type_param_count == 1 ? "" : "s", type_arg_count);
    sema_error_span(call, s, errors, message);
    return a->expressions[id].type = DYN_TYPE_ERROR;
  }
  DynType args[DYN_MAX_TYPE_PARAMS] = {0}, local_values[64], *values = local_values;
  if (value_count > 64) {
    values = malloc(value_count * sizeof(*values));
    if (!values) {
      error_out_of_memory(call, s, errors);
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
  }
  for (uint32_t i = 0; i < value_count; ++i) values[i] = DYN_TYPE_INFER;
  DynExprId binder[DYN_MAX_TYPE_PARAMS];
  for (uint32_t k = 0; k < DYN_MAX_TYPE_PARAMS; ++k) binder[k] = DYN_NO_EXPR;
  bool failed = false;
  bool has_placeholder = false;
  bool explicit_arg[DYN_MAX_TYPE_PARAMS] = {0};
  for (uint32_t k = 0; k < type_arg_count; ++k) {
    DynExprId ta = a->items[item_start + k].expression;
    if (ta == DYN_NO_EXPR || a->expressions[ta].kind != DYN_EXPR_TYPE ||
        a->expressions[ta].type == DYN_TYPE_ERROR) {
      failed = true;
      continue;
    }
    if (a->expressions[ta].type == DYN_TYPE_INFER) {
      has_placeholder = true;
      continue;
    }
    args[k] = a->expressions[ta].type;
    binder[k] = ta;
    explicit_arg[k] = true;
  }
  if (failed) {
    if (values != local_values) free(values);
    return a->expressions[id].type = DYN_TYPE_ERROR;
  }
  bool all_explicit = type_arg_count == gp->type_param_count && !has_placeholder;
  if (!all_explicit) {
    /* Infer remaining type parameters from value arguments; typed arguments
       bind first and untyped literals take the bound type. */
    for (int pass = 0; pass < 2; ++pass)
      for (uint32_t i = 0; i < value_count; ++i) {
        DynType pattern = i < gp->param_count ? a->generic_params[gp->param_start + i].pattern : gp->variadic_pattern;
        DynExprId arg = a->items[item_start + type_arg_count + i].expression;
        if (arg == DYN_NO_EXPR) {
          failed = true;
          continue;
        }
        bool deferred = untyped_literal(sema, a, arg, s);
        if (!deferred && a->expressions[arg].kind == DYN_EXPR_NAME &&
            find_local(sema, a, a->expressions[arg].span, s) == UINT32_MAX) {
          uint32_t named = sema_find_function(sema, a, a->expressions[arg].span, s);
          deferred = named != UINT32_MAX && a->functions[named].is_generic;
        }
        if ((pass == 0) == deferred)
          continue;
        DynType expected = DYN_TYPE_INFER;
        if (pass == 1) {
          DynType known = sema_work ? (sema_work_abort(), DYN_TYPE_ERROR) : dyn_ast_substitute(a, pattern, args);
          /* A literal takes the parameter's type once every type parameter
             the parameter names is bound (a concrete parameter names none). */
          bool bound = true;
          for (uint32_t k = 0; k < gp->type_param_count; ++k)
            if (args[k] == DYN_TYPE_INFER && pattern_mentions(a, pattern, DYN_TYPE_PARAM_BASE + k, 0)) bound = false;
          if (bound) expected = known;
        }
        values[i] = sema_check_expr(sema, a, arg, s, errors, expected);
        uint32_t conflict = 0;
        DynType before[DYN_MAX_TYPE_PARAMS];
        memcpy(before, args, sizeof(before));
        bool bound_now = bind_pattern(a, pattern, values[i], args, &conflict);
        if (!bound_now && pattern == DYN_TYPE_PARAM_BASE + conflict &&
            args[conflict] != DYN_TYPE_ANY && a->bind_conflict != DYN_TYPE_ANY) {
          if (can_convert(sema, a, a->bind_conflict, args[conflict])) {
            bound_now = true;
          } else if (can_convert(sema, a, args[conflict], a->bind_conflict)) {
            /* Only widen T when no prior parameter constrained T invariantly (e.g. *Array<T>). */
            bool fixed_inv = explicit_arg[conflict];
            for (uint32_t prev = 0; prev < i && !fixed_inv; ++prev) {
              DynType prev_pattern = prev < gp->param_count ? a->generic_params[gp->param_start + prev].pattern : gp->variadic_pattern;
              if (prev_pattern != DYN_TYPE_PARAM_BASE + conflict &&
                  pattern_mentions(a, prev_pattern, DYN_TYPE_PARAM_BASE + conflict, 0))
                fixed_inv = true;
            }
            if (!fixed_inv) {
              args[conflict] = a->bind_conflict;
              binder[conflict] = arg;
              bound_now = true;
            }
          }
        }
        if (!bound_now) {
          char first[128], second[128], message[640];
          dyn_type_format(a, args[conflict], s, first, sizeof(first));
          dyn_type_format(a, a->bind_conflict, s, second, sizeof(second));
          DynSpan name = gp->type_names[conflict];
          int n = (int)(name.end_byte - name.start_byte);
          const char *tname = s->text + name.start_byte;
          if (binder[conflict] != DYN_NO_EXPR) {
            DynSpan from = a->expressions[binder[conflict]].span;
            int m = (int)(from.end_byte - from.start_byte);
            if (m > 40) m = 40;
            snprintf(message, sizeof(message),
                     "%.*s is %s from `%.*s`%s, but this argument makes it %s",
                     n, tname, first, m, s->text + from.start_byte,
                     from.end_byte - from.start_byte > 40 ? "..." : "", second);
          } else {
            snprintf(message, sizeof(message), "%.*s is both %s and %s in this call",
                     n, tname, first, second);
          }
          sema_error_span(a->expressions[arg].span, s, errors, message);
          failed = true;
        } else {
          for (uint32_t k = 0; k < gp->type_param_count; ++k)
            if (before[k] == DYN_TYPE_INFER && args[k] != DYN_TYPE_INFER && binder[k] == DYN_NO_EXPR)
              binder[k] = arg;
        }
      }
    /* L7: Infer remaining type parameters from a known expected return type
       (including the ok type of a fallible return inside `try` / `catch`). */
    if (!failed) {
      bool any_uninfer = false;
      for (uint32_t k = 0; k < gp->type_param_count; ++k)
        if (args[k] == DYN_TYPE_INFER) any_uninfer = true;
      if (any_uninfer) {
        DynType ret_pat = gp->return_pattern;
        DynType target_ret = call_expected;
        if (call_fallible_ok != DYN_TYPE_INFER && sema_type_is_fallible(a, ret_pat)) {
          DynType ok_pat = a->enums[ret_pat - DYN_TYPE_ENUM_BASE].ok_type;
          if (ok_pat != DYN_TYPE_VOID) {
            ret_pat = ok_pat;
            target_ret = call_fallible_ok;
          }
        }
        if (target_ret != DYN_TYPE_INFER && target_ret != DYN_TYPE_ERROR && target_ret != DYN_TYPE_ANY) {
          DynType trial[DYN_MAX_TYPE_PARAMS];
          memcpy(trial, args, sizeof(trial));
          uint32_t conflict = 0;
          if (bind_pattern(a, ret_pat, target_ret, trial, &conflict))
            memcpy(args, trial, sizeof(trial));
        }
      }
    }
    apply_generic_defaults(a, gp, args);
    for (uint32_t k = 0; !failed && k < gp->type_param_count; ++k)
      if (args[k] == DYN_TYPE_INFER || args[k] == DYN_TYPE_ERROR) {
        if (args[k] == DYN_TYPE_INFER) {
          char message[1024];
          DynSpan name = gp->type_names[k];
          int used = snprintf(message, sizeof(message), "cannot infer %.*s from the arguments",
                              (int)(name.end_byte - name.start_byte), s->text + name.start_byte);
          DynSpan at = call;
          for (uint32_t i = 0; i < value_count && used > 0; ++i) {
            DynType pat = i < gp->param_count ? a->generic_params[gp->param_start + i].pattern : gp->variadic_pattern;
            DynSpan pname = i < gp->param_count ? a->generic_params[gp->param_start + i].name : gp->variadic_name;
            if (values[i] == DYN_TYPE_INFER || values[i] == DYN_TYPE_ERROR ||
                !pattern_mentions(a, pat, DYN_TYPE_PARAM_BASE + k, 0))
              continue;
            char want[384], got[384];
            type_name_params(a, pat, s, want, sizeof(want), gp->type_names);
            dyn_type_format(a, values[i], s, got, sizeof(got));
            snprintf(message + used, sizeof(message) - (size_t)used,
                     ": parameter '%.*s' has type %s, but this argument is %s",
                     (int)(pname.end_byte - pname.start_byte), s->text + pname.start_byte, want, got);
            at = a->expressions[a->items[item_start + type_arg_count + i].expression].span;
            break;
          }
          sema_error_span(at, s, errors, message);
        }
        failed = true;
      }
    if (failed) {
      if (values != local_values) free(values);
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
  }
  /* #volatile_load(T, address) and #volatile_store(T, address, value): T is
     a plain integer of 1, 2, 4 or 8 bytes. */
  DynSpan generic_name = a->functions[gp->function].name;
  if (dyn_reflection_prelude_span(generic_name, s) &&
      (sema_span_is(generic_name, s, "dyn_builtin_volatile_load") ||
       sema_span_is(generic_name, s, "dyn_builtin_volatile_store"))) {
    bool load = sema_span_is(generic_name, s, "dyn_builtin_volatile_load");
    if (!dyn_source_span_is_raw(s, call.start_byte, call.end_byte)) {
      sema_error_format(call, s, errors, "%s requires `#raw` at the top of this file",
                   load ? "#volatile_load" : "#volatile_store");
      if (values != local_values) free(values);
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    DynType width = args[0];
    if (!(width == DYN_TYPE_U8 || width == DYN_TYPE_I8 || width == DYN_TYPE_U16 || width == DYN_TYPE_I16 ||
          width == DYN_TYPE_U32 || width == DYN_TYPE_I32 || width == DYN_TYPE_U64 || width == DYN_TYPE_I64 ||
          width == DYN_TYPE_USIZE || width == DYN_TYPE_ISIZE)) {
      char name[384];
      sema_display_type_name(a, width, s, name, sizeof(name));
      sema_error_format(call, s, errors, "%s needs an integer type of 1, 2, 4 or 8 bytes, not %s",
                   load ? "#volatile_load" : "#volatile_store", name);
      if (values != local_values) free(values);
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
  }
  uint32_t depth = 0;
  if (sema->current_function != UINT32_MAX &&
      a->functions[sema->current_function].is_instance)
    depth = a->instances[a->functions[sema->current_function].instance].depth + 1;
  uint32_t function = UINT32_MAX;
  for (size_t i = 0; i < a->instance_count && function == UINT32_MAX; ++i)
    if (a->instances[i].generic == generic &&
        !memcmp(a->instances[i].args, args, gp->type_param_count * sizeof(*args)))
      function = a->instances[i].function;
  if (function == UINT32_MAX) {
    SEMA_SERIAL_ONLY({ if (values != local_values) free(values); return a->expressions[id].type = DYN_TYPE_ERROR; });
    if (!sema_check_type_constraints(sema, a, gp->type_constraints, gp->type_param_count, args, call, s, errors)) {
      if (values != local_values) free(values);
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    if (depth >= DYN_MAX_INSTANCE_DEPTH) {
      sema_error_span(call, s, errors, "generic instances nest too deeply (limit 32)");
      if (values != local_values) free(values);
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    function = dyn_ast_instantiate(a, s, generic, args, depth, call,
                                   instance_hash(a, s, args, gp->type_param_count));
    if (function == UINT32_MAX) {
      error_out_of_memory(call, s, errors);
      if (values != local_values) free(values);
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    sema_instance_caller(sema, a, function);
  }
  /* Check value arguments against the concrete parameters, dropping leading
     explicit type arguments from the call. */
  uint32_t fixed = a->functions[function].param_count;
  DynType variadic_element = DYN_TYPE_ERROR;
  if (a->functions[function].variadic) {
    DynAstSlice *sl = slice_info(a, a->functions[function].variadic_type);
    if (sl) variadic_element = sl->element;
  }
  uint32_t kept = 0;
  for (uint32_t i = 0; i < value_count; ++i) {
    DynExprId arg = a->items[item_start + type_arg_count + i].expression;
    bool is_var = i >= fixed;
    DynType target = is_var ? variadic_element : a->params[a->functions[function].param_start + i].type;
    if (all_explicit) {
      values[i] = sema_check_expr(sema, a, arg, s, errors, target);
      target = is_var ? variadic_element : a->params[a->functions[function].param_start + i].type;
      if (!is_var) vet_cast(sema, a, s, arg, target);
    }
    if (!sema_borrow_nocopy_into_any(a, &arg, target)) {
      if (!is_const_slice_borrow(a, arg, target))
        check_nocopy_value(a, arg, s, errors);
      if (is_var) {
        if (target != DYN_TYPE_ANY && values[i] != target &&
            values[i] != DYN_TYPE_ERROR && target != DYN_TYPE_ERROR) {
          if (can_convert(sema, a, values[i], target))
            arg = sema_convert_expr(a, arg, target);
          else
            sema_error_span(a->expressions[arg].span, s, errors,
                       "variadic argument type mismatch");
        }
      } else if (values[i] != target && values[i] != DYN_TYPE_ERROR && target != DYN_TYPE_ERROR) {
        if (can_convert(sema, a, values[i], target))
          arg = sema_convert_expr(a, arg, target);
        else
          if (!error_array_argument(a, arg, s, errors, target, values[i])) {
            if (!sema_work) entry_return_fix(a, arg, s, target, values[i]);
            error_value_types(sema, a, a->expressions[arg].span, arg, s, errors,
                              "function argument type mismatch", target, values[i]);
          }
      }
    }
    a->items[item_start + kept++] = (DynAstItem){.expression = arg, .field_index = UINT32_MAX};
  }
  if (values != local_values) free(values);
  if (a->functions[function].in_region && sema->region_depth == 0)
    sema_error_span(call, s, errors,
               "cannot call 'in region' function without an active region; wrap in 'region { ... }' or mark the enclosing function 'in region'");
  if (!sema_c_abi_function(a, &a->functions[function]))
    sema_error_span(call, s, errors,
               "type has no supported C ABI; use C-compatible storage or a pointer adapter");
  a->expressions[id].item_count = kept;
  a->expressions[id].type_arg_count = 0;
  a->expressions[id].left = DYN_NO_EXPR;
  a->expressions[id].integer = function;
  uint32_t pcount = kept < a->functions[function].param_count ? kept : a->functions[function].param_count;
  sema_check_call_borrows(sema, a, id, function, pcount, s, errors);
  sema_check_thread_spawn_escape(sema, a, id, function, s, errors);
  return a->expressions[id].type = a->functions[function].return_type;
}
/* Literal-only constant expressions: 64, -1, 1 << 12, LIMIT * 2. */
static bool untyped_constant(Sema *sema, DynAstProgram *a, DynExprId id, const DynSource *s,
                             unsigned depth) {
  if (id == DYN_NO_EXPR || depth > 64) return false;
  DynAstExpr e = a->expressions[id];
  switch (e.kind) {
  case DYN_EXPR_INT: case DYN_EXPR_FLOAT: case DYN_EXPR_CHAR: return true;
  case DYN_EXPR_UNARY:
    return (e.op == DYN_OP_NEG || e.op == DYN_OP_BIT_NOT) &&
        untyped_constant(sema, a, e.left, s, depth + 1);
  case DYN_EXPR_BINARY:
    if (e.op < DYN_OP_ADD || e.op == DYN_OP_EQ || e.op == DYN_OP_NE || e.op == DYN_OP_LT ||
        e.op == DYN_OP_LE || e.op == DYN_OP_GT || e.op == DYN_OP_GE ||
        e.op == DYN_OP_LOGICAL_AND || e.op == DYN_OP_LOGICAL_OR) return false;
    return untyped_constant(sema, a, e.left, s, depth + 1) &&
        untyped_constant(sema, a, e.right, s, depth + 1);
  case DYN_EXPR_NAME: {
    uint32_t l = find_local(sema, a, e.span, s);
    if (l != UINT32_MAX) return a->locals[l].has_untyped;
    uint32_t g = sema_find_global_name(sema, a, e.span, s);
    return g != UINT32_MAX && a->globals[g].has_untyped;
  }
  default: return false;
  }
}
/* Whether an operand's type stands on its own. Literals and untyped
   constants take the other operand's type, so dropping a cast beside one
   would change the arithmetic. */
static bool vet_fixed_type(Sema *sema, DynAstProgram *a, DynExprId id, const DynSource *s,
                           unsigned depth) {
  if (id == DYN_NO_EXPR || depth > 64 || untyped_constant(sema, a, id, s, 0)) return false;
  const DynAstExpr *e = &a->expressions[id];
  switch (e->kind) {
  case DYN_EXPR_NAME: case DYN_EXPR_GLOBAL: case DYN_EXPR_FIELD: case DYN_EXPR_INDEX:
  case DYN_EXPR_CALL: case DYN_EXPR_CONVERT:
    return true;
  case DYN_EXPR_UNARY:
    return vet_fixed_type(sema, a, e->left, s, depth + 1);
  case DYN_EXPR_BINARY:
    return vet_fixed_type(sema, a, e->left, s, depth + 1) ||
           vet_fixed_type(sema, a, e->right, s, depth + 1);
  default:
    return false;
  }
}
/* A cast on one side of an operator whose other side already has the cast's
   type: the operator widens the operand itself. Not when both sides are
   casts, since dropping both would narrow the arithmetic. */
static void vet_operand_cast(Sema *sema, DynAstProgram *a, const DynSource *s, DynExprId id,
                             DynExprId other, bool target_typed) {
  if (!s->context.vet || id == DYN_NO_EXPR || other == DYN_NO_EXPR) return;
  if (sema->current_function != UINT32_MAX && a->functions[sema->current_function].is_instance)
    return;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind != DYN_EXPR_CAST || e->left == DYN_NO_EXPR || !vet_cast_builtin(s, e->span))
    return;
  DynType from = a->expressions[e->left].type;
  if (from == DYN_TYPE_ERROR || e->type == DYN_TYPE_ERROR) return;
  /* Under target-typed arithmetic the operator already works in the cast's
     type, so a lossless widening cast beside a typed operand adds nothing. */
  DynType other_type = a->expressions[other].type;
  bool other_narrows = other_type != from && range_narrows(sema, a, other, other_type, from);
  bool redundant = from == e->type ||
      (!other_narrows && a->expressions[other].kind != DYN_EXPR_CAST && a->expressions[other].type == e->type &&
       lossless(sema, from, e->type) && vet_fixed_type(sema, a, other, s, 0)) ||
      (!other_narrows && target_typed && widens_to_target(sema, from, e->type) &&
       vet_fixed_type(sema, a, other, s, 0));
  DynSpan inner = a->expressions[e->left].span;
  if (a->expressions[e->left].kind == DYN_EXPR_BINARY) {
    DynSpan full = vet_cast_inner_span(s, e->span, inner);
    if (!vet_span_parenthesized(s, full)) inner = (DynSpan){0, 0};
  }
  vet_cast_report(s, e->span, inner, redundant);
}
static DynExprId copy_untyped(DynAstProgram *a, DynExprId id) {
  if (id == DYN_NO_EXPR) return id;
  DynAstExpr e = a->expressions[id];
  e.left = copy_untyped(a, e.left);
  e.right = copy_untyped(a, e.right);
  if (e.kind == DYN_EXPR_SLICE && (DynExprId)e.integer != DYN_NO_EXPR)
    e.integer = copy_untyped(a, (DynExprId)e.integer);
  if (e.item_count && (e.kind == DYN_EXPR_STRUCT || e.kind == DYN_EXPR_ARRAY ||
                       e.kind == DYN_EXPR_CALL || e.kind == DYN_EXPR_ENUM ||
                       e.kind == DYN_EXPR_REGION_CONFIG)) {
    uint32_t start = (uint32_t)a->item_count;
    if (!reserve_reflection_items(a, e.item_count)) return DYN_NO_EXPR;
    a->item_count += e.item_count;
    for (uint32_t i = 0; i < e.item_count; ++i) {
      DynAstItem item = a->items[e.item_start + i];
      item.expression = copy_untyped(a, item.expression);
      a->items[start + i] = item;
    }
    e.item_start = start;
  }
  if (a->allocation_failed || !sema_reserve_expr(a)) return DYN_NO_EXPR;
  a->expressions[a->expression_count] = e;
  return (DynExprId)a->expression_count++;
}
/* A struct whose fields, or nested struct fields, declare defaults. */
bool sema_struct_has_defaults(DynAstProgram *a, DynType type, unsigned depth) {
  if (!dyn_type_is_struct(type) || depth > 64) return false;
  DynAstStruct *st = &a->structs[type - DYN_TYPE_STRUCT_BASE];
  if (st->is_union) return false;
  for (uint32_t i = 0; i < st->field_count; ++i) {
    DynAstField *f = &a->fields[st->field_start + i];
    if (f->has_default || sema_struct_has_defaults(a, f->type, depth + 1)) return true;
  }
  return false;
}
/* T{} with no items. Its item_start is 0, not the end of the items: a
   parallel sema worker's merge moves only an index inside the worker's own
   items, so an end index would point past the merged program's items. */
DynExprId sema_fresh_struct(DynAstProgram *a, DynType type, DynSpan span) {
  if (!sema_reserve_expr(a)) return DYN_NO_EXPR;
  a->expressions[a->expression_count] = (DynAstExpr){.kind = DYN_EXPR_STRUCT, .type = type,
      .boolean = true, .span = span, .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .item_start = 0};
  return (DynExprId)a->expression_count++;
}
/* A use of an untyped constant becomes a fresh copy of its literal value. */
static DynType expand_untyped(Sema *sema, DynAstProgram *a, DynExprId id, DynExprId value,
                              const DynSource *s, unsigned *errors, DynType expected,
                              bool global, uint32_t target) {
  DynSpan span = a->expressions[id].span;
  if (a->expansion_count == a->expansion_capacity) {
    size_t capacity = a->expansion_capacity ? a->expansion_capacity * 2 : 16;
    void *grown = realloc(a->expansions, capacity * sizeof(*a->expansions));
    if (!grown) { a->allocation_failed = true; return a->expressions[id].type = DYN_TYPE_ERROR; }
    a->expansions = grown;
    a->expansion_capacity = capacity;
  }
  a->expansions[a->expansion_count++] = (struct DynAstExpansion){id, target, global};
  DynExprId copy = copy_untyped(a, value);
  if (copy == DYN_NO_EXPR) return a->expressions[id].type = DYN_TYPE_ERROR;
  a->expressions[id] = a->expressions[copy];
  /* A name keeps its own spelling, which is how it resolves. */
  if (a->expressions[id].kind != DYN_EXPR_NAME) a->expressions[id].span = span;
  return sema_check_expr(sema, a, id, s, errors, expected);
}
static DynType check_expr_node(Sema *sema, DynAstProgram *a, DynExprId id,
                               const DynSource *s, unsigned *errors,
                               DynType expected);
static bool compile_time_expr(DynAstProgram *a, DynExprId id, const DynSource *s,
                              unsigned char *globals);
/* A function or global the compiler prelude declares, by name. */
uint32_t sema_prelude_function(DynAstProgram *a, const DynSource *s, const char *name) {
  for (uint32_t i = 0; i < a->function_count; ++i)
    if (dyn_reflection_prelude_span(a->functions[i].name, s) && sema_span_is(a->functions[i].name, s, name) &&
        !a->functions[i].is_instance)
      return i;
  return UINT32_MAX;
}
static uint32_t prelude_global(DynAstProgram *a, const DynSource *s, const char *name) {
  for (uint32_t i = 0; i < a->global_count; ++i)
    if (dyn_reflection_prelude_span(a->globals[i].name, s) && sema_span_is(a->globals[i].name, s, name)) return i;
  return UINT32_MAX;
}
/* A value of t holds a pointer, slice, any or function at any depth. */
bool sema_type_has_pointers(DynAstProgram *a, DynType t, unsigned depth) {
  if (depth > 64 || t == DYN_TYPE_ERROR || t == DYN_TYPE_VOID) return false;
  if (dyn_type_is_pointer(t) || dyn_type_is_slice(t) || dyn_type_is_function(t) || t == DYN_TYPE_ANY ||
      t == DYN_TYPE_RAWPTR || t == DYN_TYPE_STRING || t == DYN_TYPE_CSTR || t == DYN_TYPE_REGION)
    return true;
  if (dyn_type_is_struct(t)) {
    DynAstStruct *st = &a->structs[t - DYN_TYPE_STRUCT_BASE];
    for (uint32_t i = 0; i < st->field_count; ++i)
      if (sema_type_has_pointers(a, a->fields[st->field_start + i].type, depth + 1)) return true;
    return false;
  }
  if (dyn_type_is_array(t))
    return sema_type_has_pointers(a, a->arrays[t - DYN_TYPE_ARRAY_BASE].element, depth + 1);
  if (dyn_type_is_enum(t)) {
    DynAstEnum *en = &a->enums[t - DYN_TYPE_ENUM_BASE];
    for (uint32_t i = 0; i < en->variant_count; ++i)
      if (sema_type_has_pointers(a, a->variants[en->variant_start + i].payload_type, depth + 1)) return true;
  }
  return false;
}
/* Whether a value of t holds a borrowed '*region' or '[]region' handle at any depth
   (distinct from an owned 'mem: region' field that moves safely with '#take'). */
static bool type_has_region_ptr(DynAstProgram *a, DynType t, unsigned depth) {
  if (depth > 64 || t == DYN_TYPE_ERROR || t == DYN_TYPE_VOID) return false;
  if (dyn_type_is_pointer(t)) {
    DynType pt = sema_underlying_type(a, a->pointers[t - DYN_TYPE_POINTER_BASE].pointee);
    if (pt == DYN_TYPE_REGION) return true;
    return false;
  }
  if (dyn_type_is_slice(t)) {
    DynType et = sema_underlying_type(a, a->slices[t - DYN_TYPE_SLICE_BASE].element);
    if (et == DYN_TYPE_REGION) return true;
    return type_has_region_ptr(a, et, depth + 1);
  }
  if (dyn_type_is_struct(t)) {
    DynAstStruct *st = &a->structs[t - DYN_TYPE_STRUCT_BASE];
    for (uint32_t i = 0; i < st->field_count; ++i)
      if (type_has_region_ptr(a, a->fields[st->field_start + i].type, depth + 1)) return true;
    return false;
  }
  if (dyn_type_is_array(t))
    return type_has_region_ptr(a, a->arrays[t - DYN_TYPE_ARRAY_BASE].element, depth + 1);
  if (dyn_type_is_enum(t)) {
    DynAstEnum *en = &a->enums[t - DYN_TYPE_ENUM_BASE];
    for (uint32_t i = 0; i < en->variant_count; ++i) {
      DynType pt = a->variants[en->variant_start + i].payload_type;
      if (pt != DYN_TYPE_VOID && type_has_region_ptr(a, pt, depth + 1)) return true;
    }
  }
  return false;
}
/* forward declarations for Send/Sync checks */
bool sema_struct_is_trusted_sync(DynAstProgram *a, const DynSource *s, uint32_t sid, unsigned depth) {
  if (depth > 32 || sid >= a->struct_count) return false;
  DynAstStruct *st = &a->structs[sid];
  if (st->is_trusted_sync) return true;
  if (!st->nocopy || st->is_dyn_array || st->is_map || st->is_map_entry) return false;
  if (!sema_vet_span_no_race_check(s, st->span)) return false;
  /* A nocopy struct in a #no_race_check module is a trusted sync leaf/container if
     either (a) it has no pointer fields (e.g. Atomic*, Mutex, Condition, Semaphore, Once, SpinLock),
     or (b) it directly holds an already-Sync lock/atomic field (e.g. Locked<T>, Channel<T>, Pool, Group). */
  if (!sema_type_has_pointers(a, DYN_TYPE_STRUCT_BASE + sid, 0)) {
    st->is_trusted_sync = true;
    return true;
  }
  for (uint32_t i = 0; i < st->field_count; ++i) {
    DynType ft = sema_underlying_type(a, a->fields[st->field_start + i].type);
    if (dyn_type_is_struct(ft)) {
      uint32_t fsid = ft - DYN_TYPE_STRUCT_BASE;
      if (fsid != sid && sema_struct_is_trusted_sync(a, s, fsid, depth + 1)) {
        st->is_trusted_sync = true;
        return true;
      }
    }
  }
  return false;
}
bool sema_type_is_send(DynAstProgram *a, const DynSource *s, DynType t, unsigned depth) {
  if (depth > 64) return false;
  t = sema_underlying_type(a, t);
  if (t == DYN_TYPE_ERROR || t == DYN_TYPE_VOID || t == DYN_TYPE_BOOL ||
      (t >= DYN_TYPE_I8 && t <= DYN_TYPE_F64) ||
      t == DYN_TYPE_I128 || t == DYN_TYPE_U128 ||
      dyn_type_is_simd(t) || dyn_type_is_function(t) || t == DYN_TYPE_REGION)
    return true;
  if (t == DYN_TYPE_RAWPTR || t == DYN_TYPE_ANY || t == DYN_TYPE_STRING ||
      t == DYN_TYPE_CSTR || dyn_type_is_slice(t))
    return false;
  if (dyn_type_is_pointer(t)) {
    DynAstPointer *pi = sema_pointer_info(a, t);
    if (pi && dyn_type_is_function(pi->pointee)) return true;
    return pi && pi->is_const && sema_type_is_sync(a, s, pi->pointee, depth + 1);
  }
  if (dyn_type_is_array(t))
    return sema_type_is_send(a, s, a->arrays[t - DYN_TYPE_ARRAY_BASE].element, depth + 1);
  if (dyn_type_is_enum(t)) {
    uint32_t eid = t - DYN_TYPE_ENUM_BASE;
    if (eid >= a->enum_count) return false;
    DynAstEnum *en = &a->enums[eid];
    if (en->send_state == 1) return true;
    if (en->send_state == 2) return false;
    if (en->send_state == 3) return true;
    en->send_state = 3;
    bool ok = true;
    for (uint32_t i = 0; i < en->variant_count; ++i) {
      DynType pt = a->variants[en->variant_start + i].payload_type;
      if (pt != DYN_TYPE_VOID && !sema_type_is_send(a, s, pt, depth + 1)) { ok = false; break; }
    }
    en->send_state = ok ? 1 : 2;
    return ok;
  }
  if (dyn_type_is_struct(t)) {
    uint32_t sid = t - DYN_TYPE_STRUCT_BASE;
    if (sid >= a->struct_count) return false;
    DynAstStruct *st = &a->structs[sid];
    if (st->is_dyn_array || st->is_map || st->is_map_entry) return false;
    if (st->send_state == 1) return true;
    if (st->send_state == 2) return false;
    if (st->send_state == 3) return true;
    st->send_state = 3;
    bool ok = true;
    if (sema_struct_is_trusted_sync(a, s, sid, 0)) {
      if (st->template_of != 0 && sema_type_has_pointers(a, t, 0)) {
        for (uint32_t k = 0; k < st->type_param_count; ++k)
          if (!sema_type_is_send(a, s, st->type_args[k], depth + 1)) { ok = false; break; }
      }
      st->send_state = ok ? 1 : 2;
      return ok;
    }
    bool owns_region = false;
    for (uint32_t i = 0; i < st->field_count; ++i) {
      if (sema_underlying_type(a, a->fields[st->field_start + i].type) == DYN_TYPE_REGION)
        owns_region = true;
    }
    if (owns_region && !type_has_region_ptr(a, t, 0)) {
      st->send_state = 1;
      return true;
    }
    for (uint32_t i = 0; i < st->field_count; ++i) {
      if (!sema_type_is_send(a, s, a->fields[st->field_start + i].type, depth + 1)) {
        ok = false;
        break;
      }
    }
    st->send_state = ok ? 1 : 2;
    return ok;
  }
  return false;
}
bool sema_type_is_sync(DynAstProgram *a, const DynSource *s, DynType t, unsigned depth) {
  if (depth > 64) return false;
  t = sema_underlying_type(a, t);
  if (dyn_type_is_function(t)) return true;
  if (dyn_type_is_pointer(t)) {
    DynAstPointer *pi = sema_pointer_info(a, t);
    if (pi && dyn_type_is_function(pi->pointee)) return true;
    return pi && pi->is_const && sema_type_is_sync(a, s, pi->pointee, depth + 1);
  }
  if (dyn_type_is_array(t))
    return sema_type_is_sync(a, s, a->arrays[t - DYN_TYPE_ARRAY_BASE].element, depth + 1);
  if (dyn_type_is_struct(t)) {
    uint32_t sid = t - DYN_TYPE_STRUCT_BASE;
    if (sid >= a->struct_count) return false;
    DynAstStruct *st = &a->structs[sid];
    if (st->is_dyn_array || st->is_map || st->is_map_entry) return false;
    if (st->sync_state == 1) return true;
    if (st->sync_state == 2) return false;
    if (st->sync_state == 3) return true;
    st->sync_state = 3;
    bool ok = true;
    if (sema_struct_is_trusted_sync(a, s, sid, 0)) {
      if (st->template_of != 0) {
        /* Generic sync containers holding T (e.g. Locked<T>, Channel<T>) require T: Send;
           scalar-only wrappers like AtomicPtr<T> (whose only field is usize) stay Sync. */
        DynAstStruct *model = &a->structs[st->template_of - 1];
        bool uses_param = false;
        for (uint32_t i = 0; i < model->field_count; ++i)
          if (dyn_ast_type_is_open(a, a->fields[model->field_start + i].type)) { uses_param = true; break; }
        if (uses_param) {
          for (uint32_t k = 0; k < st->type_param_count; ++k)
            if (!sema_type_is_send(a, s, st->type_args[k], depth + 1)) { ok = false; break; }
        }
      }
      st->sync_state = ok ? 1 : 2;
      return ok;
    }
    for (uint32_t i = 0; i < st->field_count; ++i) {
      if (!sema_type_is_sync(a, s, a->fields[st->field_start + i].type, depth + 1)) {
        ok = false;
        break;
      }
    }
    st->sync_state = ok ? 1 : 2;
    return ok;
  }
  return false;
}
static void sema_ensure_metas_checked(Sema *sema, DynAstProgram *a, uint32_t start, uint32_t count,
                                      bool *checked_flag, const DynSource *s, unsigned *errors) {
  if (!count || *checked_flag) return;
  *checked_flag = true;
  for (uint32_t i = 0; i < count; ++i) {
    DynAstMeta *m = &a->metas[start + i];
    if (m->value == DYN_NO_EXPR) continue;
    if (m->bare_tag && a->expressions[m->value].kind == DYN_EXPR_STRUCT) {
      DynType mt = sema_underlying_type(a, a->expressions[m->value].type);
      if (dyn_type_is_struct(mt)) {
        uint32_t sid = mt - DYN_TYPE_STRUCT_BASE;
        if (a->structs[sid].field_count != 0) {
          sema_error_span(m->span, s, errors, "#meta tag shorthand requires a zero-field struct; write `Type{ ... }`");
          m->type = DYN_TYPE_ERROR;
          continue;
        }
        m->type = mt;
      }
    } else {
      DynType mt = sema_check_expr(sema, a, m->value, s, errors, DYN_TYPE_INFER);
      m = &a->metas[start + i];
      m->type = sema_underlying_type(a, mt);
    }
    DynType cur_t = a->metas[start + i].type;
    if (cur_t != DYN_TYPE_ERROR) {
      for (uint32_t prev = 0; prev < i; ++prev) {
        if (a->metas[start + prev].type == cur_t) {
          sema_error_span(a->metas[start + i].span, s, errors, "duplicate #meta type on the same declaration");
          break;
        }
      }
    }
  }
}
static void sema_ensure_type_metas(Sema *sema, DynAstProgram *a, DynType t, const DynSource *s, unsigned *errors) {
  t = sema_underlying_type(a, t);
  if (dyn_type_is_struct(t)) {
    uint32_t sid = t - DYN_TYPE_STRUCT_BASE;
    if (sid < a->struct_count && a->structs[sid].meta_count && !a->structs[sid].metas_checked) {
      bool done = false;
      sema_ensure_metas_checked(sema, a, a->structs[sid].meta_start, a->structs[sid].meta_count, &done, s, errors);
      a->structs[sid].metas_checked = true;
    }
  } else if (dyn_type_is_enum(t)) {
    uint32_t eid = t - DYN_TYPE_ENUM_BASE;
    if (eid < a->enum_count && a->enums[eid].meta_count && !a->enums[eid].metas_checked) {
      bool done = false;
      sema_ensure_metas_checked(sema, a, a->enums[eid].meta_start, a->enums[eid].meta_count, &done, s, errors);
      a->enums[eid].metas_checked = true;
    }
  }
}
static uint32_t sema_find_type_meta(Sema *sema, DynAstProgram *a, DynType subject, DynType want,
                                    const DynSource *s, unsigned *errors) {
  subject = sema_underlying_type(a, subject);
  want = sema_underlying_type(a, want);
  sema_ensure_type_metas(sema, a, subject, s, errors);
  uint32_t start = 0, count = 0;
  if (dyn_type_is_struct(subject)) {
    uint32_t sid = subject - DYN_TYPE_STRUCT_BASE;
    if (sid < a->struct_count) { start = a->structs[sid].meta_start; count = a->structs[sid].meta_count; }
  } else if (dyn_type_is_enum(subject)) {
    uint32_t eid = subject - DYN_TYPE_ENUM_BASE;
    if (eid < a->enum_count) { start = a->enums[eid].meta_start; count = a->enums[eid].meta_count; }
  }
  for (uint32_t i = 0; i < count; ++i)
    if (sema_underlying_type(a, a->metas[start + i].type) == want)
      return start + i;
  return UINT32_MAX;
}
static DynExprId sema_materialize_type_member(DynAstProgram *a, const DynSource *s, DynSpan span,
                                              const SemaComptimeVar *cv, unsigned *errors) {
  DynType member_type = DYN_TYPE_ERROR;
  for (uint32_t i = 0; i < a->struct_count; ++i) {
    if (dyn_reflection_prelude_span(a->structs[i].name, s) &&
        sema_span_is(a->structs[i].name, s, "TypeMember")) {
      member_type = DYN_TYPE_STRUCT_BASE + i;
      break;
    }
  }
  if (member_type == DYN_TYPE_ERROR) {
    sema_error_span(span, s, errors, "TypeMember is missing from the compiler prelude");
    return DYN_NO_EXPR;
  }
  if (!reserve_reflection_items(a, 3)) {
    error_out_of_memory(span, s, errors);
    return DYN_NO_EXPR;
  }
  DynType name_type = a->fields[a->structs[member_type - DYN_TYPE_STRUCT_BASE].field_start].type;
  DynSpan mname = cv->kind == SEMA_CT_FIELD ? a->fields[cv->member_index].name
                                            : a->variants[cv->member_index].name;
  DynType mtype = cv->kind == SEMA_CT_FIELD ? a->fields[cv->member_index].type
                                            : a->variants[cv->member_index].payload_type;
  uint64_t mval = cv->kind == SEMA_CT_FIELD ? a->fields[cv->member_index].offset
                                            : a->variants[cv->member_index].tag;
  DynExprId e_name = reflection_string(a, name_type, s->text + mname.start_byte,
                                       mname.end_byte - mname.start_byte);
  DynExprId e_tid = reflection_expr(a, DYN_EXPR_INT, DYN_TYPE_U64,
                                    mtype == DYN_TYPE_VOID ? 0 : reflection_type_id(a, mtype));
  DynExprId e_val = reflection_expr(a, DYN_EXPR_INT, DYN_TYPE_U64, mval);
  if (e_name == DYN_NO_EXPR || e_tid == DYN_NO_EXPR || e_val == DYN_NO_EXPR) {
    error_out_of_memory(span, s, errors);
    return DYN_NO_EXPR;
  }
  uint32_t items = (uint32_t)a->item_count;
  a->items[a->item_count++] = (DynAstItem){.expression = e_name, .field_index = 0};
  a->items[a->item_count++] = (DynAstItem){.expression = e_tid, .field_index = 1};
  a->items[a->item_count++] = (DynAstItem){.expression = e_val, .field_index = 2};
  DynExprId built = sema_push_expr(a, (DynAstExpr){
      .kind = DYN_EXPR_STRUCT, .type = member_type, .boolean_reflection = true,
      .span = span, .left = DYN_NO_EXPR, .right = DYN_NO_EXPR,
      .item_start = items, .item_count = 3,
      .integer = member_type - DYN_TYPE_STRUCT_BASE});
  if (built == DYN_NO_EXPR) error_out_of_memory(span, s, errors);
  return built;
}
static uint32_t sema_find_member_meta(Sema *sema, DynAstProgram *a, const SemaComptimeVar *cv,
                                      DynType want, const DynSource *s, unsigned *errors) {
  want = sema_underlying_type(a, want);
  if (cv->kind == SEMA_CT_FIELD && cv->member_index < a->field_count) {
    DynAstField *f = &a->fields[cv->member_index];
    if (f->meta_count) {
      bool done = false;
      sema_ensure_metas_checked(sema, a, f->meta_start, f->meta_count, &done, s, errors);
      f = &a->fields[cv->member_index];
      for (uint32_t i = 0; i < f->meta_count; ++i)
        if (sema_underlying_type(a, a->metas[f->meta_start + i].type) == want)
          return f->meta_start + i;
    }
    if (f->source_alias > 0 && f->source_alias - 1 < a->alias_count) {
      uint32_t aid = f->source_alias - 1;
      DynAstAlias *al = &a->aliases[aid];
      if (al->meta_count && !al->metas_checked) {
        bool done = false;
        sema_ensure_metas_checked(sema, a, al->meta_start, al->meta_count, &done, s, errors);
        al = &a->aliases[aid];
        al->metas_checked = true;
      }
      for (uint32_t i = 0; i < al->meta_count; ++i)
        if (sema_underlying_type(a, a->metas[al->meta_start + i].type) == want)
          return al->meta_start + i;
    }
    return sema_find_type_meta(sema, a, f->type, want, s, errors);
  }
  if (cv->kind == SEMA_CT_VARIANT && cv->member_index < a->variant_count) {
    DynType pt = a->variants[cv->member_index].payload_type;
    if (pt != DYN_TYPE_VOID)
      return sema_find_type_meta(sema, a, pt, want, s, errors);
  }
  return UINT32_MAX;
}
static bool sema_check_type_constraints(Sema *sema, DynAstProgram *a,
                                        const DynAstTypeConstraint *constraints,
                                        uint32_t count, const DynType *args,
                                        DynSpan call, const DynSource *s,
                                        unsigned *errors) {
  bool all_ok = true;
  for (uint32_t k = 0; k < count; ++k) {
    DynAstTypeConstraint c = constraints[k];
    if (!c.kind_mask && !c.type_count && !c.meta_count) continue;
    DynType actual = sema_underlying_type(a, args[k]);
    if (actual == DYN_TYPE_ERROR || dyn_type_is_param(actual) || dyn_ast_type_is_open(a, actual)) continue;
    char actual_name[256];
    if (c.type_count > 0) {
      bool matched = false;
      for (uint32_t i = 0; i < c.type_count; ++i) {
        if (sema_underlying_type(a, a->constraint_types[c.type_start + i]) == actual) {
          matched = true;
          break;
        }
      }
      if (!matched) {
        sema_display_type_name(a, actual, s, actual_name, sizeof(actual_name));
        sema_error_format(call, s, errors, "type '%s' does not satisfy generic constraint '%.*s'",
                     actual_name, (int)(c.span.end_byte - c.span.start_byte), s->text + c.span.start_byte);
        if (c.span.end_byte > c.span.start_byte)
          note_span(c.span, s, "generic constraint declared here");
        all_ok = false;
        continue;
      }
    }
    if ((c.kind_mask & DYN_CONSTRAINT_STRUCT) && !dyn_type_is_struct(actual)) {
      sema_display_type_name(a, actual, s, actual_name, sizeof(actual_name));
      sema_error_format(call, s, errors, "type '%s' does not satisfy generic constraint 'struct'", actual_name);
      if (c.span.end_byte > c.span.start_byte)
        note_span(c.span, s, "generic constraint declared here");
      all_ok = false;
      continue;
    }
    if ((c.kind_mask & DYN_CONSTRAINT_ENUM) && !dyn_type_is_enum(actual)) {
      sema_display_type_name(a, actual, s, actual_name, sizeof(actual_name));
      sema_error_format(call, s, errors, "type '%s' does not satisfy generic constraint 'enum'", actual_name);
      if (c.span.end_byte > c.span.start_byte)
        note_span(c.span, s, "generic constraint declared here");
      all_ok = false;
      continue;
    }
    if ((c.kind_mask & DYN_CONSTRAINT_SEND) && !sema_type_is_send(a, s, actual, 0)) {
      sema_display_type_name(a, actual, s, actual_name, sizeof(actual_name));
      bool detailed = false;
      if (dyn_type_is_struct(actual)) {
        DynAstStruct *st = &a->structs[actual - DYN_TYPE_STRUCT_BASE];
        for (uint32_t fi = 0; fi < st->field_count; ++fi) {
          DynAstField *fld = &a->fields[st->field_start + fi];
          if (!sema_type_is_send(a, s, fld->type, 0)) {
            char fname_t[256];
            sema_display_type_name(a, fld->type, s, fname_t, sizeof(fname_t));
            sema_error_format(call, s, errors,
                         "type '%s' is not Send: field '%.*s' (%s) cannot safely move across threads",
                         actual_name, (int)(fld->name.end_byte - fld->name.start_byte),
                         s->text + fld->name.start_byte, fname_t);
            detailed = true;
            break;
          }
        }
      } else if (dyn_type_is_enum(actual)) {
        DynAstEnum *en = &a->enums[actual - DYN_TYPE_ENUM_BASE];
        for (uint32_t vi = 0; vi < en->variant_count; ++vi) {
          DynAstVariant *vr = &a->variants[en->variant_start + vi];
          if (vr->payload_type != DYN_TYPE_VOID && !sema_type_is_send(a, s, vr->payload_type, 0)) {
            char vname_t[256];
            sema_display_type_name(a, vr->payload_type, s, vname_t, sizeof(vname_t));
            sema_error_format(call, s, errors,
                         "type '%s' is not Send: variant '%.*s' (%s) cannot safely move across threads",
                         actual_name, (int)(vr->name.end_byte - vr->name.start_byte),
                         s->text + vr->name.start_byte, vname_t);
            detailed = true;
            break;
          }
        }
      }
      if (!detailed)
        sema_error_format(call, s, errors, "type '%s' is not Send (cannot safely move across threads)", actual_name);
      if (c.span.end_byte > c.span.start_byte)
        note_span(c.span, s, "generic constraint declared here");
      all_ok = false;
      continue;
    }
    if ((c.kind_mask & DYN_CONSTRAINT_SYNC) && !sema_type_is_sync(a, s, actual, 0)) {
      sema_display_type_name(a, actual, s, actual_name, sizeof(actual_name));
      bool detailed = false;
      if (dyn_type_is_struct(actual)) {
        DynAstStruct *st = &a->structs[actual - DYN_TYPE_STRUCT_BASE];
        for (uint32_t fi = 0; fi < st->field_count; ++fi) {
          DynAstField *fld = &a->fields[st->field_start + fi];
          if (!sema_type_is_sync(a, s, fld->type, 0)) {
            char fname_t[256];
            sema_display_type_name(a, fld->type, s, fname_t, sizeof(fname_t));
            sema_error_format(call, s, errors,
                         "type '%s' is not Sync: field '%.*s' (%s) is unsynchronized; wrap in atomic or sync.Locked",
                         actual_name, (int)(fld->name.end_byte - fld->name.start_byte),
                         s->text + fld->name.start_byte, fname_t);
            detailed = true;
            break;
          }
        }
      }
      if (!detailed)
        sema_error_format(call, s, errors, "type '%s' is not Sync (cannot safely share across threads)", actual_name);
      if (c.span.end_byte > c.span.start_byte)
        note_span(c.span, s, "generic constraint declared here");
      all_ok = false;
      continue;
    }
    for (uint32_t m = 0; m < c.meta_count; ++m) {
      DynType want = a->constraint_metas[c.meta_start + m];
      if (sema_find_type_meta(sema, a, actual, want, s, errors) == UINT32_MAX) {
        sema_display_type_name(a, actual, s, actual_name, sizeof(actual_name));
        char mname[256];
        sema_display_type_name(a, want, s, mname, sizeof(mname));
        sema_error_format(call, s, errors, "type '%s' has no #meta(%s)", actual_name, mname);
        if (c.span.end_byte > c.span.start_byte)
          note_span(c.span, s, "generic constraint declared here");
        all_ok = false;
        break;
      }
    }
  }
  return all_ok;
}
bool sema_type_is_nocopy(DynAstProgram *a, DynType t, unsigned depth);
/* Two values of t are equal exactly when their bytes are: integers, bools,
   pointers, enums without payloads, and arrays and structs of them with no
   padding and no bitfields. Floats (-0 and NaN), slices, functions and any
   are not. */
static bool type_unique_bytes(Sema *sema, DynAstProgram *a, DynType t, unsigned depth) {
  if (depth > 64 || t == DYN_TYPE_ERROR || t == DYN_TYPE_VOID) return false;
  if (t == DYN_TYPE_BOOL || sema_integer(sema, t) || dyn_type_is_pointer(t) || t == DYN_TYPE_RAWPTR ||
      t == DYN_TYPE_CSTR) return true;
  if (dyn_type_is_enum(t)) return !a->enums[t - DYN_TYPE_ENUM_BASE].has_payload;
  if (dyn_type_is_array(t)) return type_unique_bytes(sema, a, a->arrays[t - DYN_TYPE_ARRAY_BASE].element, depth + 1);
  if (!dyn_type_is_struct(t)) return false;
  DynAstStruct *st = &a->structs[t - DYN_TYPE_STRUCT_BASE];
  if (st->is_union) return false;
  uint64_t used = 0;
  for (uint32_t i = 0; i < st->field_count; ++i) {
    const DynAstField *field = &a->fields[st->field_start + i];
    if (!type_unique_bytes(sema, a, field->type, depth + 1)) return false;
    used += sema_type_layout(sema, a, field->type, false);
  }
  return used == sema_type_layout(sema, a, t, false);
}
static DynExprId reflection_metas(Sema *sema, DynAstProgram *a, DynType meta_struct_type,
                                  DynType meta_slice_type, DynType operand,
                                  const DynSource *s, unsigned *errors) {
  (void)errors;
  DynType u = sema_underlying_type(a, operand);
  uint32_t total = 0;
  if (dyn_type_is_struct(u)) {
    uint32_t sid = u - DYN_TYPE_STRUCT_BASE;
    if (sid < a->struct_count) {
      total += a->structs[sid].meta_count;
      for (uint32_t fi = 0; fi < a->structs[sid].field_count; ++fi)
        total += a->fields[a->structs[sid].field_start + fi].meta_count;
    }
  } else if (dyn_type_is_enum(u)) {
    uint32_t eid = u - DYN_TYPE_ENUM_BASE;
    if (eid < a->enum_count) total += a->enums[eid].meta_count;
  }
  if (!total)
    return reflection_expr(a, DYN_EXPR_NIL, meta_slice_type, 0);
  SEMA_SERIAL_ONLY(return DYN_NO_EXPR);
  uint32_t meta_sid = meta_struct_type - DYN_TYPE_STRUCT_BASE;
  uint32_t array_items = (uint32_t)a->item_count;
  if (!reserve_reflection_items(a, total)) return DYN_NO_EXPR;
  a->item_count += total;
  uint32_t out = 0;
  for (int pass = 0; pass < 2; ++pass) {
    if (pass == 0) {
      uint32_t ms = 0, mc = 0;
      if (dyn_type_is_struct(u)) {
        ms = a->structs[u - DYN_TYPE_STRUCT_BASE].meta_start;
        mc = a->structs[u - DYN_TYPE_STRUCT_BASE].meta_count;
      } else if (dyn_type_is_enum(u)) {
        ms = a->enums[u - DYN_TYPE_ENUM_BASE].meta_start;
        mc = a->enums[u - DYN_TYPE_ENUM_BASE].meta_count;
      }
      for (uint32_t i = 0; i < mc; ++i) {
        DynAstMeta *m = &a->metas[ms + i];
        DynType mt = sema_underlying_type(a, m->type);
        DynExprId ptr_e = reflection_expr(a, DYN_EXPR_NIL, DYN_TYPE_RAWPTR, 0);
        bool empty_tag = m->bare_tag || (dyn_type_is_struct(mt) && a->structs[mt - DYN_TYPE_STRUCT_BASE].field_count == 0);
        uint64_t msz = (!empty_tag && mt != DYN_TYPE_ERROR && mt != DYN_TYPE_VOID) ? sema_type_layout(sema, a, mt, false) : 0;
        if (msz > 0 && m->value != DYN_NO_EXPR) {
          uint32_t gid = m->const_global ? m->const_global - 1 : UINT32_MAX;
          if (gid == UINT32_MAX && ast_reserve_global(a)) {
            gid = (uint32_t)a->global_count++;
            a->globals[gid] = (DynAstGlobal){.type = mt, .initializer = m->value, .is_const = true};
            m->const_global = gid + 1;
          }
          if (gid != UINT32_MAX) {
            DynExprId gref = reflection_expr(a, DYN_EXPR_GLOBAL, mt, gid);
            DynType ptr_t = sema_intern_pointer(a, mt, true);
            DynExprId addr = sema_push_expr(a, (DynAstExpr){.kind = DYN_EXPR_UNARY, .op = DYN_OP_ADDRESS,
                .type = ptr_t, .left = gref, .right = DYN_NO_EXPR});
            ptr_e = sema_push_expr(a, (DynAstExpr){.kind = DYN_EXPR_CAST, .type = DYN_TYPE_RAWPTR,
                .integer = DYN_TYPE_RAWPTR, .left = addr, .right = DYN_NO_EXPR});
          }
        }
        DynExprId fidx_e = reflection_expr(a, DYN_EXPR_INT, DYN_TYPE_I32, (uint64_t)(int64_t)-1);
        DynExprId tid_e = reflection_expr(a, DYN_EXPR_INT, DYN_TYPE_U64, reflection_type_id(a, mt));
        if (!reserve_reflection_items(a, 3)) return DYN_NO_EXPR;
        uint32_t is = (uint32_t)a->item_count;
        a->item_count += 3;
        a->items[is + 0] = (DynAstItem){.expression = fidx_e, .field_index = 0};
        a->items[is + 1] = (DynAstItem){.expression = tid_e, .field_index = 1};
        a->items[is + 2] = (DynAstItem){.expression = ptr_e, .field_index = 2};
        DynExprId entry = sema_push_expr(a, (DynAstExpr){.kind = DYN_EXPR_STRUCT, .type = meta_struct_type,
            .integer = meta_sid, .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .item_start = is, .item_count = 3});
        if (entry == DYN_NO_EXPR) return DYN_NO_EXPR;
        a->items[array_items + out++] = (DynAstItem){.expression = entry, .field_index = UINT32_MAX};
      }
    } else if (dyn_type_is_struct(u)) {
      uint32_t sid = u - DYN_TYPE_STRUCT_BASE;
      uint32_t fstart = a->structs[sid].field_start, fcount = a->structs[sid].field_count;
      for (uint32_t fi = 0; fi < fcount; ++fi) {
        uint32_t ms = a->fields[fstart + fi].meta_start, mc = a->fields[fstart + fi].meta_count;
        for (uint32_t i = 0; i < mc; ++i) {
          DynAstMeta *m = &a->metas[ms + i];
          DynType mt = sema_underlying_type(a, m->type);
          DynExprId ptr_e = reflection_expr(a, DYN_EXPR_NIL, DYN_TYPE_RAWPTR, 0);
          bool empty_tag = m->bare_tag || (dyn_type_is_struct(mt) && a->structs[mt - DYN_TYPE_STRUCT_BASE].field_count == 0);
          uint64_t msz = (!empty_tag && mt != DYN_TYPE_ERROR && mt != DYN_TYPE_VOID) ? sema_type_layout(sema, a, mt, false) : 0;
          if (msz > 0 && m->value != DYN_NO_EXPR) {
            uint32_t gid = m->const_global ? m->const_global - 1 : UINT32_MAX;
            if (gid == UINT32_MAX && ast_reserve_global(a)) {
              gid = (uint32_t)a->global_count++;
              a->globals[gid] = (DynAstGlobal){.type = mt, .initializer = m->value, .is_const = true};
              m->const_global = gid + 1;
            }
            if (gid != UINT32_MAX) {
              DynExprId gref = reflection_expr(a, DYN_EXPR_GLOBAL, mt, gid);
              DynType ptr_t = sema_intern_pointer(a, mt, true);
              DynExprId addr = sema_push_expr(a, (DynAstExpr){.kind = DYN_EXPR_UNARY, .op = DYN_OP_ADDRESS,
                  .type = ptr_t, .left = gref, .right = DYN_NO_EXPR});
              ptr_e = sema_push_expr(a, (DynAstExpr){.kind = DYN_EXPR_CAST, .type = DYN_TYPE_RAWPTR,
                  .integer = DYN_TYPE_RAWPTR, .left = addr, .right = DYN_NO_EXPR});
            }
          }
          DynExprId fidx_e = reflection_expr(a, DYN_EXPR_INT, DYN_TYPE_I32, (uint64_t)fi);
          DynExprId tid_e = reflection_expr(a, DYN_EXPR_INT, DYN_TYPE_U64, reflection_type_id(a, mt));
          if (!reserve_reflection_items(a, 3)) return DYN_NO_EXPR;
          uint32_t is = (uint32_t)a->item_count;
          a->item_count += 3;
          a->items[is + 0] = (DynAstItem){.expression = fidx_e, .field_index = 0};
          a->items[is + 1] = (DynAstItem){.expression = tid_e, .field_index = 1};
          a->items[is + 2] = (DynAstItem){.expression = ptr_e, .field_index = 2};
          DynExprId entry = sema_push_expr(a, (DynAstExpr){.kind = DYN_EXPR_STRUCT, .type = meta_struct_type,
              .integer = meta_sid, .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .item_start = is, .item_count = 3});
          if (entry == DYN_NO_EXPR) return DYN_NO_EXPR;
          a->items[array_items + out++] = (DynAstItem){.expression = entry, .field_index = UINT32_MAX};
        }
      }
    }
  }
  (void)s;
  DynType arr_type = sema_intern_array(a, meta_struct_type, out);
  DynExprId arr = sema_push_expr(a, (DynAstExpr){.kind = DYN_EXPR_ARRAY, .type = arr_type,
      .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .item_start = array_items, .item_count = out});
  if (arr == DYN_NO_EXPR) return DYN_NO_EXPR;
  return sema_push_expr(a, (DynAstExpr){.kind = DYN_EXPR_SLICE, .type = meta_slice_type,
      .left = arr, .right = DYN_NO_EXPR, .integer = DYN_NO_EXPR});
}
/* A TypeInfo literal for operand; reflected_fn names a function whose
   parameter names the arguments take. DYN_NO_EXPR after reporting. */
static DynExprId reflection_info(Sema *sema, DynAstProgram *a, DynType operand, uint32_t reflected_fn,
                                 DynSpan span, const DynSource *s, unsigned *errors) {
  uint32_t info = UINT32_MAX, member = UINT32_MAX, meta_st = UINT32_MAX, kind_enum = UINT32_MAX;
  /* Only the compiler's own declarations, which precede the module's files. */
  for (uint32_t i = 0; i < a->struct_count; ++i) {
    if (!dyn_reflection_prelude_span(a->structs[i].name, s)) continue;
    if (sema_span_is(a->structs[i].name, s, "TypeInfo"))
      info = i;
    else if (sema_span_is(a->structs[i].name, s, "TypeMember"))
      member = i;
    else if (sema_span_is(a->structs[i].name, s, "TypeMeta"))
      meta_st = i;
  }
  for (uint32_t i = 0; i < a->enum_count; ++i)
    if (dyn_reflection_prelude_span(a->enums[i].name, s) && sema_span_is(a->enums[i].name, s, "TypeKind"))
      kind_enum = i;
  if (info == UINT32_MAX || member == UINT32_MAX || meta_st == UINT32_MAX || kind_enum == UINT32_MAX) {
    sema_error_span(span, s, errors, "compiler reflection ABI is unavailable");
    return DYN_NO_EXPR;
  }
  DynAstStruct *st = &a->structs[info];
  DynAstEnum *en = &a->enums[kind_enum];
  bool abi =
      st->field_count == 18 && a->structs[member].field_count == 3 &&
      a->structs[meta_st].field_count == 3 &&
      en->variant_count >= 19 &&
      a->fields[st->field_start].type == DYN_TYPE_U64 &&
      a->fields[st->field_start + 1].type == DYN_TYPE_ENUM_BASE + kind_enum &&
      a->fields[st->field_start + 3].type == DYN_TYPE_USIZE &&
      a->fields[st->field_start + 4].type == DYN_TYPE_USIZE &&
      a->fields[st->field_start + 5].type == DYN_TYPE_BOOL &&
      a->fields[st->field_start + 6].type == DYN_TYPE_U64 &&
      a->fields[st->field_start + 7].type == DYN_TYPE_U64 &&
      a->fields[st->field_start + 8].type == DYN_TYPE_USIZE &&
      a->fields[st->field_start + 9].type == DYN_TYPE_BOOL &&
      a->fields[st->field_start + 13].type == DYN_TYPE_BOOL &&
      a->fields[st->field_start + 14].type == DYN_TYPE_BOOL &&
      a->fields[st->field_start + 15].type == DYN_TYPE_BOOL &&
      a->fields[st->field_start + 16].type == DYN_TYPE_BOOL;
  if (!abi) {
    sema_error_span(span, s, errors, "compiler TypeInfo ABI mismatch");
    return DYN_NO_EXPR;
  }
  char name[512];
  type_name_into(a, operand, s, name, sizeof(name));
  size_t length = strlen(name);
  if (!reserve_reflection_string(a) || !reserve_reflection_items(a, 18)) {
    error_out_of_memory(span, s, errors);
    return DYN_NO_EXPR;
  }
  unsigned char *bytes = dyn_ast_string_alloc(a, length);
  if (!bytes) {
    error_out_of_memory(span, s, errors);
    return DYN_NO_EXPR;
  }
  if (length)
    memcpy(bytes, name, length);
  uint32_t string = (uint32_t)a->string_count;
  a->strings[a->string_count++] = (DynAstString){bytes, length};
  uint32_t start = (uint32_t)a->item_count;
  a->item_count += 18;
  DynExprId values[18];
  values[0] =
      reflection_expr(a, DYN_EXPR_INT, DYN_TYPE_U64, reflection_type_id(a, operand));
  unsigned k = reflection_kind(a, sema, operand);
  values[1] =
      reflection_expr(a, DYN_EXPR_ENUM, DYN_TYPE_ENUM_BASE + kind_enum,
                      en->variant_start + k);
  values[2] = reflection_expr(a, DYN_EXPR_STRING,
                              a->fields[st->field_start + 2].type, string);
  uint64_t size = operand == DYN_TYPE_VOID || dyn_type_is_function(operand)
                      ? 0
                      : sema_type_layout(sema, a, operand, false),
           alignment =
               operand == DYN_TYPE_VOID || dyn_type_is_function(operand)
                   ? 1
                   : sema_type_layout(sema, a, operand, true);
  values[3] = reflection_expr(a, DYN_EXPR_INT, DYN_TYPE_USIZE, size);
  values[4] = reflection_expr(a, DYN_EXPR_INT, DYN_TYPE_USIZE, alignment);
  DynType element = DYN_TYPE_VOID;
  DynType key_t = DYN_TYPE_VOID;
  uint64_t array_length = 0;
  bool is_const_view = false;
  DynType fn_sig_type = dyn_type_is_function(operand) ? operand : DYN_TYPE_VOID;
  if (dyn_type_is_pointer(operand)) {
    DynAstPointer *pi = sema_pointer_info(a, operand);
    DynType pt = sema_underlying_type(a, pi->pointee);
    is_const_view = pi->is_const;
    if (dyn_type_is_function(pt)) {
      fn_sig_type = pt;
      element = fn_type_info(a, pt)->return_type;
    } else {
      element = pi->pointee;
    }
  } else if (dyn_type_is_array(operand)) {
    element = array_info(a, operand)->element;
    array_length = array_info(a, operand)->length;
  } else if (dyn_type_is_simd(operand)) {
    element = dyn_simd_elem(operand);
    array_length = dyn_simd_lanes(operand);
  } else if (dyn_type_is_slice(operand)) {
    DynAstSlice *sl = slice_info(a, operand);
    element = sl->element;
    is_const_view = sl->is_const;
  } else if (operand == DYN_TYPE_STRING) {
    element = DYN_TYPE_U8;
    is_const_view = true;
  } else if (dyn_type_is_function(operand))
    element = fn_type_info(a, operand)->return_type;
  else if (dyn_type_is_enum(operand) && operand - DYN_TYPE_ENUM_BASE < a->enum_count)
    element = a->enums[operand - DYN_TYPE_ENUM_BASE].tag_type;
  else if (dyn_type_is_struct(operand)) {
    DynAstStruct *subject = &a->structs[operand - DYN_TYPE_STRUCT_BASE];
    if (subject->is_dyn_array)
      element = subject->elem_type;
    else if (subject->is_map) {
      key_t = subject->key_type;
      element = subject->val_type;
    }
  }
  uint64_t element_id = element == DYN_TYPE_VOID ? 0 : reflection_type_id(a, element);
  uint64_t key_id = key_t == DYN_TYPE_VOID ? 0 : reflection_type_id(a, key_t);
  DynExprId sign = reflection_expr(a, DYN_EXPR_BOOL, DYN_TYPE_BOOL, 0);
  if (sign != DYN_NO_EXPR) a->expressions[sign].boolean = signed_int(sema, operand);
  values[5] = sign;
  values[6] = reflection_expr(a, DYN_EXPR_INT, DYN_TYPE_U64, element_id);
  values[7] = reflection_expr(a, DYN_EXPR_INT, DYN_TYPE_U64, key_id);
  values[8] = reflection_expr(a, DYN_EXPR_INT, DYN_TYPE_USIZE, array_length);
  values[9] = reflection_expr(a, DYN_EXPR_BOOL, DYN_TYPE_BOOL, 0);
  if (values[9] != DYN_NO_EXPR) a->expressions[values[9]].boolean = is_const_view;
  DynType member_type = DYN_TYPE_STRUCT_BASE + member;
  DynType member_slice = sema_intern_slice(a, member_type, true);
  values[10] = reflection_expr(a, DYN_EXPR_NIL, member_slice, 0);
  values[11] = reflection_expr(a, DYN_EXPR_NIL, member_slice, 0);
  values[12] = reflection_expr(a, DYN_EXPR_NIL, member_slice, 0);
  values[13] = reflection_expr(a, DYN_EXPR_BOOL, DYN_TYPE_BOOL, 0);
  if (values[13] != DYN_NO_EXPR) a->expressions[values[13]].boolean = sema_type_has_pointers(a, operand, 0);
  values[14] = reflection_expr(a, DYN_EXPR_BOOL, DYN_TYPE_BOOL, 0);
  if (values[14] != DYN_NO_EXPR) a->expressions[values[14]].boolean = sema_type_is_nocopy(a, operand, 0);
  values[15] = reflection_expr(a, DYN_EXPR_BOOL, DYN_TYPE_BOOL, 0);
  if (values[15] != DYN_NO_EXPR) a->expressions[values[15]].boolean = type_unique_bytes(sema, a, operand, 0);
  values[16] = reflection_expr(a, DYN_EXPR_BOOL, DYN_TYPE_BOOL, 0);
  if (values[16] != DYN_NO_EXPR) a->expressions[values[16]].boolean = type_has_region_ptr(a, operand, 0);
  if (dyn_type_is_struct(operand)) {
    DynAstStruct *subject = &a->structs[operand - DYN_TYPE_STRUCT_BASE];
    if (!subject->is_dyn_array && !subject->is_map) {
      DynSpan *names = calloc(subject->field_count, sizeof(*names));
      DynType *types = calloc(subject->field_count, sizeof(*types));
      if (subject->field_count && (!names || !types))
        values[10] = DYN_NO_EXPR;
      for (uint32_t i = 0; i < subject->field_count && names && types; ++i) {
        names[i] = a->fields[subject->field_start + i].name;
        types[i] = a->fields[subject->field_start + i].type;
      }
      if (names && types)
        values[10] = reflection_members(a, s, member_type, member_slice, names,
                                         types, subject->field_count, NULL, NULL,
                                         &a->fields[subject->field_start]);
      free(names);
      free(types);
    }
  } else if (dyn_type_is_enum(operand)) {
    DynAstEnum *subject = &a->enums[operand - DYN_TYPE_ENUM_BASE];
    DynSpan *names = calloc(subject->variant_count, sizeof(*names));
    DynType *types = calloc(subject->variant_count, sizeof(*types));
    if (subject->variant_count && (!names || !types))
      values[11] = DYN_NO_EXPR;
    for (uint32_t i = 0; i < subject->variant_count && names && types; ++i) {
      names[i] = a->variants[subject->variant_start + i].name;
      types[i] = a->variants[subject->variant_start + i].payload_type;
    }
    if (names && types)
      values[11] = reflection_members(a, s, member_type, member_slice, names,
                                       types, subject->variant_count, NULL,
                                       &a->variants[subject->variant_start], NULL);
    free(names);
    free(types);
  } else if (fn_sig_type != DYN_TYPE_VOID) {
    DynAstFnType *signature = fn_type_info(a, fn_sig_type);
    DynSpan *names = calloc(signature->param_count, sizeof(*names));
    DynType *types = calloc(signature->param_count, sizeof(*types));
    if (signature->param_count && (!names || !types))
      values[12] = DYN_NO_EXPR;
    for (uint32_t i = 0; i < signature->param_count && names && types; ++i) {
      types[i] = a->fn_type_params[signature->param_start + i];
      if (reflected_fn != UINT32_MAX)
        names[i] = a->params[a->functions[reflected_fn].param_start + i].name;
    }
    if (names && types)
      values[12] = reflection_members(a, s, member_type, member_slice, names,
                                       types, signature->param_count, NULL, NULL, NULL);
    free(names);
    free(types);
  }
  DynType meta_type = DYN_TYPE_STRUCT_BASE + meta_st;
  DynType meta_slice = sema_intern_slice(a, meta_type, true);
  values[17] = reflection_metas(sema, a, meta_type, meta_slice, operand, s, errors);
  for (uint32_t i = 0; i < 18; ++i) {
    if (values[i] == DYN_NO_EXPR) {
      error_out_of_memory(span, s, errors);
      return DYN_NO_EXPR;
    }
    a->items[start + i] =
        (DynAstItem){.expression = values[i], .field_index = i};
  }
  DynExprId built = sema_push_expr(a, (DynAstExpr){.kind = DYN_EXPR_STRUCT, .boolean_reflection = true,
      .type = DYN_TYPE_STRUCT_BASE + info, .integer = info, .left = DYN_NO_EXPR, .right = DYN_NO_EXPR,
      .item_start = start, .item_count = 18, .span = span});
  if (built == DYN_NO_EXPR) error_out_of_memory(span, s, errors);
  return built;
}
struct TypeTableEntry { uint64_t id; DynExprId info; };
static int type_table_order(const void *left, const void *right) {
  const struct TypeTableEntry *l = left, *r = right;
  if (l->id != r->id) return l->id < r->id ? -1 : 1;
  return 0;
}
static bool type_table_add(DynAstProgram *a, DynType **types, size_t *count, size_t *capacity, DynType type) {
  if (type == DYN_TYPE_ERROR || type == DYN_TYPE_INFER || type == DYN_TYPE_VOID || type == DYN_TYPE_ANY ||
      dyn_type_is_param(type) || dyn_ast_type_is_open(a, type))
    return true;
  for (size_t i = 0; i < *count; ++i)
    if ((*types)[i] == type) return true;
  if (*count == *capacity) {
    size_t grown = *capacity ? *capacity * 2 : 64;
    DynType *more = realloc(*types, grown * sizeof(*more));
    if (!more) return false;
    *types = more;
    *capacity = grown;
  }
  (*types)[(*count)++] = type;
  return true;
}
/* Fills the prelude's dyn_builtin_types once the program is checked: the
   TypeInfo of every type boxed into any, and of the field, element and
   payload types inside them, sorted by id, for #typeof(value) on an any. */
static void sema_fill_type_table(Sema *sema, DynAstProgram *a, const DynSource *s, unsigned *errors) {
  uint32_t table = prelude_global(a, s, "dyn_builtin_types");
  if (table == UINT32_MAX || *errors) return;
  DynType *types = NULL;
  size_t count = 0, capacity = 0;
  bool ok = true;
  for (size_t i = 0; i < a->expression_count && ok; ++i) {
    const DynAstExpr *e = &a->expressions[i];
    if (e->kind == DYN_EXPR_CONVERT && e->type == DYN_TYPE_ANY && e->left < a->expression_count)
      ok = type_table_add(a, &types, &count, &capacity, a->expressions[e->left].type);
    if (e->kind != DYN_EXPR_CALL || e->integer >= a->function_count) continue;
    const DynAstFn *callee = &a->functions[e->integer];
    DynAstSlice *pack = callee->variadic && callee->variadic_type != DYN_TYPE_ERROR ? slice_info(a, callee->variadic_type) : NULL;
    if (!pack || pack->element != DYN_TYPE_ANY) continue;
    for (uint32_t k = callee->param_count; k < e->item_count && ok; ++k) {
      DynExprId item = a->items[e->item_start + k].expression;
      if (item < a->expression_count) ok = type_table_add(a, &types, &count, &capacity, a->expressions[item].type);
    }
  }
  /* The types inside: struct fields, array, slice and pointer elements,
     enum tags and payloads. A reader that fills a struct through reflection, such as
     a decoder of a []Route field, needs each element's TypeInfo. */
  for (size_t i = 0; i < count && ok; ++i) {
    DynType type = types[i];
    if (dyn_type_is_struct(type)) {
      const DynAstStruct *st = &a->structs[type - DYN_TYPE_STRUCT_BASE];
      if (st->is_dyn_array)
        ok = type_table_add(a, &types, &count, &capacity, st->elem_type);
      else if (st->is_map) {
        ok = type_table_add(a, &types, &count, &capacity, st->key_type) &&
             type_table_add(a, &types, &count, &capacity, st->val_type);
      } else {
        for (uint32_t f = 0; f < st->field_count && ok; ++f)
          ok = type_table_add(a, &types, &count, &capacity, a->fields[st->field_start + f].type);
      }
    } else if (dyn_type_is_array(type))
      ok = type_table_add(a, &types, &count, &capacity, array_info(a, type)->element);
    else if (slice_info(a, type))
      ok = type_table_add(a, &types, &count, &capacity, slice_info(a, type)->element);
    else if (sema_pointer_info(a, type))
      ok = type_table_add(a, &types, &count, &capacity, sema_pointer_info(a, type)->pointee);
    else if (dyn_type_is_enum(type)) {
      const DynAstEnum *en = &a->enums[type - DYN_TYPE_ENUM_BASE];
      ok = type_table_add(a, &types, &count, &capacity, en->tag_type);
      for (uint32_t v = 0; v < en->variant_count && ok; ++v)
        ok = type_table_add(a, &types, &count, &capacity, a->variants[en->variant_start + v].payload_type);
    }
  }
  struct TypeTableEntry *entries = count ? calloc(count, sizeof(*entries)) : NULL;
  if (!ok || (count && !entries)) {
    free(types);
    free(entries);
    error_out_of_memory(a->globals[table].name, s, errors);
    return;
  }
  size_t used = 0;
  for (size_t i = 0; i < count; ++i) {
    DynExprId info = reflection_info(sema, a, types[i], UINT32_MAX, a->globals[table].name, s, errors);
    if (info == DYN_NO_EXPR) { free(types); free(entries); return; }
    entries[used++] = (struct TypeTableEntry){reflection_type_id(a, types[i]), info};
  }
  free(types);
  if (used) qsort(entries, used, sizeof(*entries), type_table_order);
  /* A distinct type shares its underlying type's id: keep one entry. */
  size_t unique = 0;
  for (size_t i = 0; i < used; ++i)
    if (!unique || entries[unique - 1].id != entries[i].id) entries[unique++] = entries[i];
  DynType info_type = a->globals[table].type;
  DynType element = dyn_type_is_array(info_type) ? array_info(a, info_type)->element : DYN_TYPE_ERROR;
  DynType filled = unique && element != DYN_TYPE_ERROR ? sema_intern_array(a, element, unique) : DYN_TYPE_ERROR;
  if (filled == DYN_TYPE_ERROR || !reserve_reflection_items(a, unique)) {
    free(entries);
    return;
  }
  uint32_t start = (uint32_t)a->item_count;
  for (size_t i = 0; i < unique; ++i)
    a->items[a->item_count++] = (DynAstItem){.expression = entries[i].info, .field_index = UINT32_MAX};
  free(entries);
  DynExprId array = sema_push_expr(a, (DynAstExpr){.kind = DYN_EXPR_ARRAY, .type = filled, .left = DYN_NO_EXPR,
      .right = DYN_NO_EXPR, .item_start = start, .item_count = (uint32_t)unique, .span = a->globals[table].name});
  if (array == DYN_NO_EXPR) { error_out_of_memory(a->globals[table].name, s, errors); return; }
  a->globals[table].type = filled;
  a->globals[table].initializer = array;
  for (size_t i = 0; i < a->expression_count; ++i)
    if (a->expressions[i].kind == DYN_EXPR_GLOBAL && a->expressions[i].integer == table)
      a->expressions[i].type = filled;
}
/* The prelude function behind a math builtin: #sqrt names dyn_builtin_sqrt. */
static uint32_t builtin_function(DynAstProgram *a, DynSpan builtin, const DynSource *s) {
  char name[64];
  size_t length = builtin.end_byte - builtin.start_byte;
  if (length < 2 || length > 32) return UINT32_MAX;
  snprintf(name, sizeof(name), "dyn_builtin_%.*s", (int)(length - 1), s->text + builtin.start_byte + 1);
  for (uint32_t i = 0; i < a->function_count; ++i)
    if (dyn_reflection_prelude_span(a->functions[i].name, s) && sema_span_is(a->functions[i].name, s, name) &&
        !a->functions[i].is_instance)
      return i;
  return UINT32_MAX;
}
/* `x & M` with a constant M, unsigned `x >> k` and unsigned `x % M` with a
   constant k or M, show their range in the code. Where a smaller integer type is expected and that
   range fits it, the value converts without #cast. */
/* Whether the value of id, of type from, always fits target by its range:
   x & M with a constant M, or an unsigned x >> k with a constant k. */
static bool range_narrows(Sema *sema, DynAstProgram *a, DynExprId id, DynType from, DynType target) {
  if (id == DYN_NO_EXPR || from == DYN_TYPE_ERROR || from == target || target == DYN_TYPE_INFER ||
      !sema_integer(sema, from) || !sema_integer(sema, target) ||
      lossless(sema, from, target))
    return false;
  DynAstExpr e = a->expressions[id];
  if (e.kind != DYN_EXPR_BINARY || e.right == DYN_NO_EXPR) return false;
  uint64_t largest;
  if (e.op == DYN_OP_BIT_AND) {
    ConstantUInt mask = constant_uint_at(a, e.right, 4);
    if (!mask.valid || mask.overflow) mask = constant_uint_at(a, e.left, 4);
    if (!mask.valid || mask.overflow) return false;
    largest = mask.value;
  } else if (e.op == DYN_OP_SHR) {
    ConstantUInt shift = constant_uint_at(a, e.right, 4);
    /* usize is 32..64 bits; treat it as 64 bits so narrowing is target-independent. */
    unsigned width = sema_underlying_type(a, from) == DYN_TYPE_USIZE ? 64 : bits(sema, from);
    if (signed_int(sema, from) || !shift.valid || shift.overflow || shift.value == 0 || shift.value >= width) return false;
    if (width - shift.value > 64) return false;
    largest = (width - shift.value == 64) ? UINT64_MAX : (UINT64_C(1) << (width - shift.value)) - 1;
  } else if (e.op == DYN_OP_REM) {
    /* An unsigned x % M is below M. */
    ConstantUInt divisor = constant_uint_at(a, e.right, 4);
    if (signed_int(sema, from) || !divisor.valid || divisor.overflow || divisor.value == 0) return false;
    largest = divisor.value - 1;
  } else
    return false;
  return literal_fits(sema, largest, target);
}
static DynType narrow_by_range(Sema *sema, DynAstProgram *a, DynExprId id, DynType t, DynType expected) {
  if (!range_narrows(sema, a, id, t, expected)) return t;
  DynAstExpr e = a->expressions[id];
  DynExprId moved = sema_push_expr(a, e);
  if (moved == DYN_NO_EXPR) return t;
  a->expressions[id] = (DynAstExpr){.kind = DYN_EXPR_CAST, .type = expected, .integer = expected,
                                    .left = moved, .right = DYN_NO_EXPR, .span = e.span};
  return expected;
}
bool sema_lvalue_const(DynAstProgram *a, DynExprId id);
static bool mutable_case_subject(DynAstProgram *a, DynExprId id);
DynAstStruct *sema_dyn_array_info(DynAstProgram *a, DynType t) {
  t = sema_underlying_type(a, t);
  if (dyn_type_is_struct(t) && t - DYN_TYPE_STRUCT_BASE < a->struct_count &&
      a->structs[t - DYN_TYPE_STRUCT_BASE].is_dyn_array)
    return &a->structs[t - DYN_TYPE_STRUCT_BASE];
  return NULL;
}
DynAstStruct *sema_map_info(DynAstProgram *a, DynType t) {
  t = sema_underlying_type(a, t);
  if (dyn_type_is_struct(t) && t - DYN_TYPE_STRUCT_BASE < a->struct_count &&
      a->structs[t - DYN_TYPE_STRUCT_BASE].is_map)
    return &a->structs[t - DYN_TYPE_STRUCT_BASE];
  return NULL;
}
bool sema_type_unique_bytes(Sema *sema, DynAstProgram *a, DynType t, unsigned depth) {
  if (depth > 32) return false;
  t = sema_underlying_type(a, t);
  if (t == DYN_TYPE_BOOL || sema_integer(sema, t)) return true;
  if (dyn_type_is_enum(t)) return !a->enums[t - DYN_TYPE_ENUM_BASE].has_payload;
  if (dyn_type_is_array(t)) {
    DynAstArray *ar = array_info(a, t);
    return ar && sema_type_unique_bytes(sema, a, ar->element, depth + 1);
  }
  if (dyn_type_is_struct(t)) {
    DynAstStruct *st = &a->structs[t - DYN_TYPE_STRUCT_BASE];
    if (st->is_union || st->nocopy || st->is_dyn_array || st->is_map) return false;
    uint64_t total = sema_type_layout(sema, a, t, false);
    uint64_t sum = 0;
    for (uint32_t i = 0; i < st->field_count; ++i) {
      DynType ft = a->fields[st->field_start + i].type;
      if (!sema_type_unique_bytes(sema, a, ft, depth + 1)) return false;
      sum += sema_type_layout(sema, a, ft, false);
    }
    return sum == total;
  }
  return false;
}
/* Plain value aggregates (including padded structs and pointer fields, excluding
   floats/unions/slices/strings/nocopy) can be hashed and compared field-by-field
   without hashing padding bytes or hidden cloning. */
static bool sema_type_structural_hashable(Sema *sema, DynAstProgram *a, DynType t, unsigned depth) {
  if (depth > 32) return false;
  DynType u = sema_underlying_type(a, t);
  if (u == DYN_TYPE_BOOL || u == DYN_TYPE_RAWPTR || u == DYN_TYPE_CSTR ||
      sema_integer(sema, u) || dyn_type_is_pointer(u))
    return true;
  if (dyn_type_is_enum(u)) return !a->enums[u - DYN_TYPE_ENUM_BASE].has_payload;
  if (dyn_type_is_array(u)) {
    DynAstArray *ar = array_info(a, u);
    return ar && sema_type_structural_hashable(sema, a, ar->element, depth + 1);
  }
  if (dyn_type_is_struct(u)) {
    DynAstStruct *st = &a->structs[u - DYN_TYPE_STRUCT_BASE];
    if (st->is_union || st->nocopy || st->is_dyn_array || st->is_map || st->is_map_entry)
      return false;
    for (uint32_t i = 0; i < st->field_count; ++i) {
      DynType ft = a->fields[st->field_start + i].type;
      if (!sema_type_structural_hashable(sema, a, ft, depth + 1)) return false;
    }
    return true;
  }
  return false;
}
static bool sema_type_default_hashable(Sema *sema, DynAstProgram *a, DynType t) {
  DynType u = sema_underlying_type(a, t);
  if (u == DYN_TYPE_STRING || u == DYN_TYPE_BOOL || u == DYN_TYPE_RAWPTR || u == DYN_TYPE_CSTR ||
      sema_integer(sema, u) || dyn_type_is_pointer(u))
    return true;
  if (dyn_type_is_enum(u)) return !a->enums[u - DYN_TYPE_ENUM_BASE].has_payload;
  if (dyn_type_is_slice(u)) {
    DynAstSlice *sl = slice_info(a, u);
    return sl && sema_underlying_type(a, sl->element) == DYN_TYPE_U8;
  }
  return sema_type_unique_bytes(sema, a, u, 0) || sema_type_structural_hashable(sema, a, u, 0);
}
static void sema_validate_maps(Sema *sema, DynAstProgram *a, const DynSource *s, unsigned *errors) {
  for (uint32_t i = 0; i < a->struct_count; ++i) {
    DynAstStruct *st = &a->structs[i];
    if (!st->is_map || st->open_instance || st->map_checked) continue;
    st->map_checked = true;
    DynType kt = st->key_type;
    bool has_custom = st->map_hash_span.end_byte > st->map_hash_span.start_byte ||
                      st->map_hash_fn != UINT32_MAX;
    if (has_custom) {
      uint32_t hfn = st->map_hash_fn != UINT32_MAX
                         ? st->map_hash_fn
                         : sema_find_function(sema, a, st->map_hash_span, s);
      uint32_t efn = st->map_eq_fn != UINT32_MAX
                         ? st->map_eq_fn
                         : sema_find_function(sema, a, st->map_eq_span, s);
      if (hfn == UINT32_MAX) {
        sema_error_span(st->map_hash_span, s, errors, "unknown custom map hash function");
      } else {
        DynAstFn *hf = &a->functions[hfn];
        if (hf->is_generic) {
          sema_error_span(st->map_hash_span, s, errors, "map hash function cannot be generic");
        } else if (hf->variadic || hf->in_region) {
          sema_error_span(st->map_hash_span, s, errors,
                          "map hash function cannot be variadic or require 'in region'");
        } else {
          bool ok1 = hf->param_count == 1 && hf->return_type == DYN_TYPE_U64 &&
                     a->params[hf->param_start].type == kt;
          bool ok2 = hf->param_count == 2 && hf->return_type == DYN_TYPE_U64 &&
                     a->params[hf->param_start].type == DYN_TYPE_U64 &&
                     a->params[hf->param_start + 1].type == kt;
          if (!ok1 && !ok2)
            sema_error_span(st->map_hash_span, s, errors,
                       "map hash function must have signature fn(K) u64 or fn(u64, K) u64");
          else
            st->map_hash_fn = hfn;
        }
      }
      if (efn == UINT32_MAX) {
        sema_error_span(st->map_eq_span, s, errors, "unknown custom map equality function");
      } else {
        DynAstFn *ef = &a->functions[efn];
        if (ef->is_generic) {
          sema_error_span(st->map_eq_span, s, errors, "map equality function cannot be generic");
        } else if (ef->variadic || ef->in_region) {
          sema_error_span(st->map_eq_span, s, errors,
                          "map equality function cannot be variadic or require 'in region'");
        } else if (ef->param_count != 2 || ef->return_type != DYN_TYPE_BOOL ||
            a->params[ef->param_start].type != kt || a->params[ef->param_start + 1].type != kt) {
          sema_error_span(st->map_eq_span, s, errors,
                     "map equality function must have signature fn(K, K) bool");
        } else {
          st->map_eq_fn = efn;
        }
      }
    } else if (!sema_type_default_hashable(sema, a, kt)) {
      char kname[128];
      sema_display_type_name(a, kt, s, kname, sizeof(kname));
      sema_error_format(st->span, s, errors,
                   "map key type '%s' is not default-hashable; provide custom hash and eq functions as map[%s, hash_fn, eq_fn]V",
                   kname, kname);
    }
  }
}
static DynType check_expr_allow_fallible(Sema *sema, DynAstProgram *a, DynExprId id,
                                         const DynSource *s, unsigned *errors,
                                         DynType expected, bool allow_fallible) {
  bool prev = sema->allow_fallible;
  sema->allow_fallible = allow_fallible;
  DynType type = check_expr_node(sema, a, id, s, errors, expected);
  sema->allow_fallible = prev;
  if (!allow_fallible && sema_type_is_fallible(a, type)) {
    sema_error_span(a->expressions[id].span, s, errors,
               "fallible result must be handled with 'try' or 'catch'");
    return a->expressions[id].type = DYN_TYPE_ERROR;
  }
  return narrow_by_range(sema, a, id, type, expected);
}
static bool sema_stmt(Sema *sema, DynAstProgram *a, DynAstStmt *st,
                      const DynSource *s, unsigned *errors);
static bool sema_record_yield_stmt(Sema *sema, uint32_t stmt_id) {
  if (sema->yield_stmt_count == sema->yield_stmt_capacity) {
    size_t c = sema->yield_stmt_capacity ? sema->yield_stmt_capacity * 2 : 16;
    uint32_t *p = realloc(sema->yield_stmts, c * sizeof(*p));
    if (!p) return false;
    sema->yield_stmts = p;
    sema->yield_stmt_capacity = c;
  }
  sema->yield_stmts[sema->yield_stmt_count++] = stmt_id;
  return true;
}
static DynType sema_check_yield_expr(Sema *sema, DynAstProgram *a, DynExprId id,
                                     const DynSource *s, unsigned *errors, DynType expected) {
  SEMA_SERIAL_ONLY(return DYN_TYPE_ERROR);
  DynSpan span = a->expressions[id].span;
  DynExprKind ek = a->expressions[id].kind;
  if (a->expressions[id].item_count == 0) return a->expressions[id].type = DYN_TYPE_ERROR;
  uint32_t stmt_id = a->children[a->expressions[id].item_start];
  if (sema->yield_depth >= 32) {
    sema_error_span(span, s, errors, "yield expression nesting limit exceeded");
    return a->expressions[id].type = DYN_TYPE_ERROR;
  }
  uint32_t cur_reg_depth = sema->region_depth > 0 ? sema->region_stack[sema->region_depth - 1].depth : 0;
  DynType exp_t = (expected != DYN_TYPE_INFER && expected != DYN_TYPE_ERROR && expected != DYN_TYPE_ANY)
                      ? expected : DYN_TYPE_INFER;
  uint32_t fi = sema->yield_depth++;
  sema->yield_stack[fi] = (struct SemaYieldFrame){
      .expected = exp_t,
      .inferred = DYN_TYPE_INFER,
      .block_depth = sema->block_depth,
      .region_depth = cur_reg_depth,
      .defer_depth = sema->defer_depth,
      .yield_stmt_start = (uint32_t)sema->yield_stmt_count,
  };
  bool terminates = sema_stmt(sema, a, &a->statements[stmt_id], s, errors);
  struct SemaYieldFrame frame = sema->yield_stack[--sema->yield_depth];
  if (!terminates && !frame.saw_error) {
    sema_error_span(span, s, errors,
                    ek == DYN_EXPR_IF
                        ? "every branch of an `if` expression must yield a value or exit with return, fail, break, continue or #panic"
                        : "every arm of a `case` expression must yield a value or exit with return, fail, break, continue or #panic");
  }
  DynType result_t = DYN_TYPE_ERROR;
  if (frame.expected != DYN_TYPE_INFER) {
    result_t = frame.expected;
  } else if (frame.inferred != DYN_TYPE_INFER) {
    result_t = frame.inferred;
  } else if (frame.saw_error) {
    result_t = DYN_TYPE_ERROR;
  } else {
    sema_error_span(span, s, errors,
                    "cannot infer type of expression when all branches exit without yielding");
    result_t = DYN_TYPE_ERROR;
  }
  if (result_t != DYN_TYPE_ERROR) {
    for (size_t i = frame.yield_stmt_start; i < sema->yield_stmt_count; ++i) {
      uint32_t ysid = sema->yield_stmts[i];
      DynExprId ye = a->statements[ysid].expression;
      if (ye != DYN_NO_EXPR && a->expressions[ye].type != result_t &&
          a->expressions[ye].type != DYN_TYPE_ERROR) {
        if (untyped_numeric_literal(sema, a, ye, s)) {
          (void)sema_check_expr(sema, a, ye, s, errors, result_t);
        } else {
          DynExprId conv = sema_convert_expr(a, ye, result_t);
          a->statements[ysid].expression = conv;
        }
      }
    }
  }
  sema->yield_stmt_count = frame.yield_stmt_start;
  return a->expressions[id].type = result_t;
}
DynType sema_check_expr(Sema *sema, DynAstProgram *a, DynExprId id,
                          const DynSource *s, unsigned *errors,
                          DynType expected) {
  return check_expr_allow_fallible(sema, a, id, s, errors, expected, false);
}
static const char *local_name_conflict(Sema *, DynAstProgram *, DynSpan, const DynSource *, bool);
bool sema_type_is_nocopy(DynAstProgram *a, DynType t, unsigned depth) {
  if (depth > 64 || t == DYN_TYPE_ERROR || t == DYN_TYPE_VOID) return false;
  if (t == DYN_TYPE_REGION) return true;
  if (dyn_type_is_struct(t)) {
    DynAstStruct *st = &a->structs[t - DYN_TYPE_STRUCT_BASE];
    if (st->nocopy) return true;
    for (uint32_t i = 0; i < st->field_count; ++i)
      if (sema_type_is_nocopy(a, a->fields[st->field_start + i].type, depth + 1))
        return true;
    return false;
  }
  if (dyn_type_is_array(t))
    return sema_type_is_nocopy(a, a->arrays[t - DYN_TYPE_ARRAY_BASE].element, depth + 1);
  if (dyn_type_is_enum(t)) {
    DynAstEnum *en = &a->enums[t - DYN_TYPE_ENUM_BASE];
    if (en->nocopy) return true;
    for (uint32_t i = 0; i < en->variant_count; ++i) {
      DynType pt = a->variants[en->variant_start + i].payload_type;
      if (pt != DYN_TYPE_VOID && sema_type_is_nocopy(a, pt, depth + 1))
        return true;
    }
  }
  return false;
}
static bool expr_is_lvalue(const DynAstProgram *a, DynExprId id) {
  for (unsigned depth = 0; depth < 64 && id != DYN_NO_EXPR && id < a->expression_count; ++depth) {
    const DynAstExpr *e = &a->expressions[id];
    if (e->kind == DYN_EXPR_CONVERT) { id = e->left; continue; }
    if (e->kind == DYN_EXPR_NAME || e->kind == DYN_EXPR_GLOBAL) return true;
    if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_DEREF) return true;
    if (e->kind == DYN_EXPR_FIELD) {
      if (e->left != DYN_NO_EXPR && dyn_type_is_simd(a->expressions[e->left].type))
        return false;
      if (e->left != DYN_NO_EXPR) {
        DynType bt = a->expressions[e->left].type;
        if (dyn_type_is_pointer(bt)) bt = a->pointers[bt - DYN_TYPE_POINTER_BASE].pointee;
        if (dyn_type_is_struct(bt) &&
            (a->structs[bt - DYN_TYPE_STRUCT_BASE].is_dyn_array || a->structs[bt - DYN_TYPE_STRUCT_BASE].is_map))
          return false;
      }
      if (e->left != DYN_NO_EXPR && dyn_type_is_pointer(a->expressions[e->left].type))
        return true;
      id = e->left;
      continue;
    }
    if (e->kind == DYN_EXPR_INDEX) {
      if (e->left != DYN_NO_EXPR) {
        DynType bt = a->expressions[e->left].type;
        if (dyn_type_is_slice(bt)) return true;
        if (dyn_type_is_pointer(bt)) bt = a->pointers[bt - DYN_TYPE_POINTER_BASE].pointee;
        if (dyn_type_is_struct(bt) && a->structs[bt - DYN_TYPE_STRUCT_BASE].is_dyn_array)
          return true;
      }
      id = e->left;
      continue;
    }
    return false;
  }
  return false;
}
/* `return 0` in a function that returns nothing now, such as a thread
   entry from before preview 71: the last statement of the body goes, any
   other becomes `return`. */
static void void_return_fix(Sema *sema, DynAstProgram *a, const DynAstStmt *st, const DynSource *s) {
  const DynAstFn *fn = &a->functions[sema->current_function];
  bool last = fn->body_count && &a->statements[a->children[fn->body_start + fn->body_count - 1]] == st;
  size_t start = st->span.start_byte, end = st->span.end_byte;
  if (!last) {
    fix_verbatim(s, start, start, end, "return");
    return;
  }
  size_t line = start;
  while (line && (s->text[line - 1] == ' ' || s->text[line - 1] == '\t')) --line;
  if (end < s->length && s->text[end] == '\n') ++end;
  if (line && s->text[line - 1] != '\n') line = start;
  fix_verbatim(s, start, line, end, "");
}
/* `return x` of a nocopy local moves it: #take(&x). */
static void nocopy_return_fix(DynAstProgram *a, DynExprId id, const DynSource *s) {
  const DynAstExpr *x = &a->expressions[id];
  if (x->kind != DYN_EXPR_NAME || x->type == DYN_TYPE_ERROR || !sema_type_is_nocopy(a, x->type, 0)) return;
  char take[160];
  int length = (int)(x->span.end_byte - x->span.start_byte);
  if (length <= 0 || length > 128) return;
  snprintf(take, sizeof(take), "#take(&%.*s)", length, s->text + x->span.start_byte);
  fix_verbatim(s, x->span.start_byte, x->span.start_byte, x->span.end_byte, take);
}
static bool sema_borrow_nocopy_into_any(DynAstProgram *a, DynExprId *arg_id,
                                        DynType target) {
  if (target != DYN_TYPE_ANY || !arg_id || *arg_id == DYN_NO_EXPR ||
      *arg_id >= a->expression_count)
    return false;
  DynType t = a->expressions[*arg_id].type;
  if (t == DYN_TYPE_ERROR || t == DYN_TYPE_VOID || t == DYN_TYPE_ANY ||
      !sema_type_is_nocopy(a, t, 0) || !expr_is_lvalue(a, *arg_id))
    return false;
  DynExprId conv = sema_convert_expr(a, *arg_id, DYN_TYPE_ANY);
  if (conv != DYN_NO_EXPR && conv < a->expression_count)
    a->expressions[conv].boolean = true;
  *arg_id = conv;
  return true;
}
static void check_nocopy_value(DynAstProgram *a, DynExprId id, const DynSource *s,
                               unsigned *errors) {
  if (id == DYN_NO_EXPR || id >= a->expression_count) return;
  DynType t = a->expressions[id].type;
  if (t == DYN_TYPE_ERROR || t == DYN_TYPE_VOID || !sema_type_is_nocopy(a, t, 0))
    return;
  if (!expr_is_lvalue(a, id)) return;
  char name[256];
  sema_display_type_name(a, t, s, name, sizeof(name));
  sema_error_format(a->expressions[id].span, s, errors,
               "cannot copy nocopy type '%s'; pass '&x' or move with '#take(&x)'",
               name);
}

/* A function whose body is only #asm statements, with no outputs, gets no
   prologue, frame or stack check. Its operands can only be its parameters
   (in their ABI registers), constants and function names; only it may
   change the stack pointer. */
static bool asm_statement(const DynAstProgram *a, const DynAstStmt *st, const DynAstExpr **asm_expr) {
  if (st->kind != DYN_STMT_IF || !st->bare_block || !st->body_count) return false;
  const DynAstStmt *first = &a->statements[a->children[st->body_start]];
  if (first->kind != DYN_STMT_EXPR || first->expression == DYN_NO_EXPR ||
      a->expressions[first->expression].kind != DYN_EXPR_ASM)
    return false;
  for (uint32_t k = 1; k < st->body_count; ++k) {
    const DynAstStmt *other = &a->statements[a->children[st->body_start + k]];
    if (other->kind != DYN_STMT_IF || other->body_count) return false; /* an output */
  }
  *asm_expr = &a->expressions[first->expression];
  return true;
}
static void sema_asm_only(Sema *sema, DynAstProgram *a, uint32_t f, const DynSource *s, unsigned *errors) {
  DynAstFn *fn = &a->functions[f];
  bool only = fn->body_count > 0;
  const DynAstExpr *last = NULL;
  for (uint32_t i = 0; i < fn->body_count && only; ++i)
    only = asm_statement(a, &a->statements[a->children[fn->body_start + i]], &last);
  fn->asm_only = only;
  fn->asm_ends = only && last && last->boolean;
  fn->asm_kept = only && (fn->asm_ends || fn->return_type != DYN_TYPE_VOID);
  for (uint32_t i = 0; i < fn->body_count && only && !fn->asm_kept; ++i) {
    const DynAstExpr *block = NULL;
    asm_statement(a, &a->statements[a->children[fn->body_start + i]], &block);
    fn->asm_kept = block && block->instance != 0;
  }
  if (!only) {
    if (sema->function_writes_sp)
      sema_error_span(sema->function_sp_span, s, errors,
                 "#asm changes the stack pointer; only a function whose body is only #asm may");
    return;
  }
  for (uint32_t i = 0; i < fn->body_count; ++i) {
    const DynAstExpr *e = NULL;
    asm_statement(a, &a->statements[a->children[fn->body_start + i]], &e);
    for (uint32_t k = 0; k < e->item_count; ++k) {
      const DynAstExpr *x = &a->expressions[a->items[e->item_start + k].expression];
      bool parameter = x->kind == DYN_EXPR_NAME && x->integer >= fn->local_start &&
                       x->integer < (uint64_t)fn->local_start + fn->param_count;
      ConstantInt c = constant_int_at(a, a->items[e->item_start + k].expression, 8);
      if (!parameter && x->kind != DYN_EXPR_FUNCTION && !(c.valid && !c.overflow))
        sema_error_span(x->span, s, errors,
                   "in a function whose body is only #asm, operands are its parameters, constants and function names");
    }
  }
}
/* #asm: the operands, then the template against the target's table. */
static unsigned asm_operand_width(Sema *sema, DynAstProgram *a, DynType t) {
  t = sema_underlying_type(a, t);
  switch (t) {
  case DYN_TYPE_BOOL: case DYN_TYPE_I8: case DYN_TYPE_U8: return 8;
  case DYN_TYPE_I16: case DYN_TYPE_U16: return 16;
  case DYN_TYPE_I32: case DYN_TYPE_U32: return 32;
  case DYN_TYPE_I64: case DYN_TYPE_U64: return 64;
  case DYN_TYPE_ISIZE: case DYN_TYPE_USIZE: case DYN_TYPE_RAWPTR: case DYN_TYPE_CSTR: case DYN_TYPE_REGION: return sema->pointer_bytes * 8;
  default: break;
  }
  if (dyn_type_is_pointer(t) || dyn_type_is_function(t)) return sema->pointer_bytes * 8;
  return 0;
}
static bool asm_place(const DynAstProgram *a, DynExprId id) {
  const DynAstExpr *e = &a->expressions[id];
  return e->kind == DYN_EXPR_NAME || e->kind == DYN_EXPR_FIELD ||
         (e->kind == DYN_EXPR_GLOBAL && e->integer < a->global_count && !a->globals[e->integer].is_const) ||
         (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_DEREF);
}
static DynType sema_check_asm(Sema *sema, DynAstProgram *a, DynExprId id, const DynSource *s, unsigned *errors) {
  DynAstExpr *e = &a->expressions[id];
  if (!dyn_source_span_is_raw(s, e->span.start_byte, e->span.end_byte))
    sema_error_span(e->span, s, errors, "#asm requires `#raw` at the top of this file");
  sema->asm_ok = false;
  sema->asm_written = 0;
  sema->asm_writes_sp = sema->asm_ends_flow = false;
  const DynTarget *target = dyn_context_target(&s->context);
  AsmArch arch = asm_arch_for(target->arch);
  for (uint32_t i = 0; i < e->item_count; ++i)
    sema_check_expr(sema, a, a->items[e->item_start + i].expression, s, errors, DYN_TYPE_INFER);
  e = &a->expressions[id];
  if (arch == ASM_ARCH_COUNT) {
    sema_error_format(e->span, s, errors, "#asm has no assembler for %s; use Dyn code there", target->name);
    return e->type = DYN_TYPE_ERROR;
  }
  if (e->item_count > 32) {
    sema_error_span(e->span, s, errors, "#asm takes at most 32 operands");
    return e->type = DYN_TYPE_ERROR;
  }
  AsmHoleInfo infos[32];
  memset(infos, 0, sizeof(infos));
  for (uint32_t i = 0; i < e->item_count; ++i) {
    DynExprId item = a->items[e->item_start + i].expression;
    DynAstExpr *x = &a->expressions[item];
    if (x->type == DYN_TYPE_ERROR) return e->type = DYN_TYPE_ERROR;
    if (x->kind == DYN_EXPR_FUNCTION) {
      infos[i].kind = ASM_HOLE_FUNCTION;
      continue;
    }
    ConstantInt c = constant_int_at(a, item, 8);
    if (!c.valid && sema_integer(sema, x->type) &&
        (x->kind == DYN_EXPR_CALL || x->kind == DYN_EXPR_BINARY ||
         x->kind == DYN_EXPR_UNARY || x->kind == DYN_EXPR_CAST ||
         x->kind == DYN_EXPR_CONVERT)) {
      SEMA_SERIAL_ONLY(return e->type = DYN_TYPE_ERROR);
      unsigned ctfe_err = 0;
      DynExprId mat = DYN_NO_EXPR;
      if (sema_ctfe_eval_expr(sema, a, item, x->type, s, &ctfe_err, &mat) && mat != DYN_NO_EXPR) {
        DynSpan orig_sp = a->expressions[item].span;
        a->expressions[item] = a->expressions[mat];
        a->expressions[item].span = orig_sp;
        x = &a->expressions[item];
        c = constant_int_at(a, item, 8);
      }
    }
    if (c.valid && !c.overflow && sema_integer(sema, x->type)) {
      /* The code generators read the value sema found: the operand
         becomes its literal. */
      if (x->kind != DYN_EXPR_INT) {
        x->kind = DYN_EXPR_INT;
        x->integer = (uint64_t)c.value;
        x->left = x->right = DYN_NO_EXPR;
        x->item_count = 0;
      }
      infos[i].kind = ASM_HOLE_CONSTANT;
      infos[i].value = c.value;
      infos[i].width = (uint8_t)asm_operand_width(sema, a, x->type);
      continue;
    }
    unsigned width = asm_operand_width(sema, a, x->type);
    if (!width) {
      char name[256];
      sema_display_type_name(a, x->type, s, name, sizeof(name));
      sema_error_format(x->span, s, errors, "#asm operands are integers, bools, pointers or function names; this one is %s",
                   name);
      return e->type = DYN_TYPE_ERROR;
    }
    infos[i].kind = ASM_HOLE_VALUE;
    infos[i].width = (uint8_t)width;
    infos[i].assignable = asm_place(a, item);
  }
  const DynAstString *text = &a->strings[e->integer];
  const char *lines[256];
  size_t lengths[256], line_count = 0;
  size_t begin = 0;
  for (size_t i = 0; i <= text->length && line_count < 256; ++i)
    if (i == text->length || text->data[i] == '\n') {
      lines[line_count] = (const char *)text->data + begin;
      lengths[line_count++] = i - begin;
      begin = i + 1;
    }
  AsmBlock block;
  if (!asm_parse(arch, lines, lengths, line_count, infos, e->item_count, &block)) {
    if (block.error_hole >= 0 && (uint32_t)block.error_hole < e->item_count) {
      /* A width mismatch names the operand and its type. */
      const DynAstExpr *x = &a->expressions[a->items[e->item_start + block.error_hole].expression];
      char name[256];
      sema_display_type_name(a, x->type, s, name, sizeof(name));
      sema_error_format(x->span, s, errors, "%s needs a %u-bit value; %.*s is %s", block.error_mnemonic,
                   (unsigned)block.error_width, (int)(x->span.end_byte - x->span.start_byte), s->text + x->span.start_byte,
                   name);
    } else if (block.error_line && line_count > 1)
      sema_error_format(e->span, s, errors, "#asm line %u: %s", block.error_line, block.error);
    else sema_error_format(e->span, s, errors, "#asm: %s", block.error);
    asm_block_free(&block);
    return e->type = DYN_TYPE_ERROR;
  }
  bool ok = true;
  for (uint32_t i = 0; i < e->item_count; ++i) {
    const AsmHoleUse *use = &block.holes[i];
    DynAstExpr *x = &a->expressions[a->items[e->item_start + i].expression];
    if (!(use->access & ASM_ACCESS_WRITE)) continue;
    if (infos[i].kind != ASM_HOLE_VALUE || !infos[i].assignable) {
      sema_error_format(x->span, s, errors, "#asm writes operand %u; give a variable or a field, not %.*s", i + 1,
                   (int)(x->span.end_byte - x->span.start_byte), s->text + x->span.start_byte);
      ok = false;
      continue;
    }
    sema->asm_written |= UINT32_C(1) << i;
  }
  /* Registers the text names itself (not x0): an asm-only function that
     does may rely on where its arguments arrive, so it is never inlined. */
  bool named = false;
  for (size_t k = 0; k < block.count && !named; ++k)
    for (size_t o = 0; block.instructions[k].entry && o < block.instructions[k].count && !named; ++o) {
      const AsmOperand *op = &block.instructions[k].operands[o];
      named = (op->kind == ASM_OPERAND_REG && op->cls == ASM_CLASS_GPR && !(op->reg == 0 && (arch == ASM_RISCV64 || arch == ASM_RISCV32))) ||
              (op->kind == ASM_OPERAND_MEM && op->reg >= 0 && op->hole < 0);
    }
  sema->asm_writes_sp = block.writes_sp;
  sema->asm_ends_flow = block.ends_flow;
  e->boolean = block.ends_flow;
  e->instance = (uint32_t)block.writes_sp | (uint32_t)named << 1;
  sema->asm_sp_span = e->span;
  if (block.writes_sp && !sema->function_writes_sp) {
    sema->function_writes_sp = true;
    sema->function_sp_span = e->span;
  }
  asm_block_free(&block);
  sema->asm_ok = ok;
  return e->type = ok ? DYN_TYPE_VOID : DYN_TYPE_ERROR;
}
static DynType check_expr_node(Sema *sema, DynAstProgram *a, DynExprId id,
                               const DynSource *s, unsigned *errors,
                               DynType expected) {
  if (!dyn_work_step(&s->context, 1)) return DYN_TYPE_ERROR;
  bool cond_and_here = sema->in_cond_and;
  bool ne_guard_here = sema->in_if_ne_guard;
  sema->in_cond_and = false;
  sema->in_if_ne_guard = false;
  if (id == DYN_NO_EXPR)
    return DYN_TYPE_VOID;
  if (a->expressions[id].kind == DYN_EXPR_TAKE) {
    DynSpan span = a->expressions[id].span;
    DynType op_t = sema_check_expr(sema, a, a->expressions[id].left, s, errors, DYN_TYPE_INFER);
    if (op_t == DYN_TYPE_ERROR) return a->expressions[id].type = DYN_TYPE_ERROR;
    DynAstPointer *info = sema_pointer_info(a, op_t);
    if (!info || info->is_const) {
      sema_error_span(span, s, errors, "#take requires a mutable pointer, such as &x");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    DynType pointee = info->pointee;
    if (sema_underlying_type(a, pointee) == DYN_TYPE_REGION &&
        sema_region_is_active_local(sema, a, a->expressions[id].left, NULL)) {
      sema_error_span(span, s, errors, "cannot #take an active lexical or 'in region' handle");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    a->expressions[id].right = DYN_NO_EXPR;
    if (sema_type_invalidates_borrows(a, pointee, 0)) {
      sema_check_iter_mutation(sema, a, s, a->expressions[id].left, span, errors);
      sema_invalidate_borrows(sema, sema_expr_root_local(a, a->expressions[id].left));
    }
    if (dyn_type_is_struct(pointee) && sema_struct_has_defaults(a, pointee, 0)) {
      SEMA_SERIAL_ONLY(return a->expressions[id].type = DYN_TYPE_ERROR);
      DynExprId fresh = sema_fresh_struct(a, pointee, span);
      if (fresh != DYN_NO_EXPR) {
        (void)sema_check_expr(sema, a, fresh, s, errors, pointee);
        a->expressions[id].right = fresh;
      }
    }
    return a->expressions[id].type = pointee;
  }
  if (a->expressions[id].kind == DYN_EXPR_REGION_CONFIG) {
    sema_check_region_options(sema, a, id, s, errors);
    return a->expressions[id].type = DYN_TYPE_REGION;
  }
  if (a->expressions[id].kind == DYN_EXPR_ALLOC) {
    DynSpan span = a->expressions[id].span;
    bool is_try = a->expressions[id].fallible;
    const char *bname = is_try ? "#try_alloc" : "#alloc";
    if (sema->region_depth == 0) {
      char msg[160];
      snprintf(msg, sizeof(msg), "%s requires an active region; wrap in 'region { ... }' or mark the function 'in region'", bname);
      sema_error_span(span, s, errors, msg);
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    if (!a->expressions[id].boolean) {
      sema_error_span(span, s, errors,
                      is_try ? "#try_alloc takes a type T (as in #try_alloc(T)); to initialize a value write `p := try #try_alloc(T); p.* = val`"
                             : "#alloc takes a type T (as in #alloc(T)); to initialize a value write `p := #alloc(T); p.* = val`");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    DynType target = (DynType)a->expressions[id].integer;
    if (target == DYN_TYPE_VOID || target == DYN_TYPE_ERROR) {
      char msg[96];
      snprintf(msg, sizeof(msg), "%s requires a concrete non-void type", bname);
      sema_error_span(span, s, errors, msg);
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    SEMA_SERIAL_ONLY(return a->expressions[id].type = DYN_TYPE_ERROR);
    DynType ptr_t = sema_intern_pointer(a, target, false);
    return a->expressions[id].type = is_try ? dyn_ast_intern_fallible(a, ptr_t, DYN_TYPE_VOID) : ptr_t;
  }
  if (a->expressions[id].kind == DYN_EXPR_ALLOC_MANY) {
    DynSpan span = a->expressions[id].span;
    bool is_try = a->expressions[id].fallible;
    const char *bname = is_try ? "#try_alloc_many" : "#alloc_many";
    if (sema->region_depth == 0) {
      char msg[160];
      snprintf(msg, sizeof(msg), "%s requires an active region; wrap in 'region { ... }' or mark the function 'in region'", bname);
      sema_error_span(span, s, errors, msg);
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    DynType elem = (DynType)a->expressions[id].integer;
    if (elem == DYN_TYPE_VOID || elem == DYN_TYPE_ERROR) {
      char msg[96];
      snprintf(msg, sizeof(msg), "%s requires a concrete non-void element type T", bname);
      sema_error_span(span, s, errors, msg);
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    DynType ct = sema_check_expr(sema, a, a->expressions[id].right, s, errors, DYN_TYPE_USIZE);
    if (ct != DYN_TYPE_USIZE && ct != DYN_TYPE_ERROR) {
      if (can_convert(sema, a, ct, DYN_TYPE_USIZE)) {
        DynExprId conv = sema_convert_expr(a, a->expressions[id].right, DYN_TYPE_USIZE);
        a->expressions[id].right = conv;
      } else {
        char msg[96];
        snprintf(msg, sizeof(msg), "%s(T, count) count requires usize", bname);
        sema_error_span(span, s, errors, msg);
      }
    }
    SEMA_SERIAL_ONLY(return a->expressions[id].type = DYN_TYPE_ERROR);
    DynType sl_t = sema_intern_slice(a, elem, false);
    return a->expressions[id].type = is_try ? dyn_ast_intern_fallible(a, sl_t, DYN_TYPE_VOID) : sl_t;
  }
  if (a->expressions[id].kind == DYN_EXPR_TIE) {
    DynSpan span = a->expressions[id].span;
    bool is_ret = a->expressions[id].boolean;
    DynExprId left = a->expressions[id].left;
    DynExprId right = a->expressions[id].right;
    (void)sema_check_expr(sema, a, left, s, errors, DYN_TYPE_INFER);
    if (right != DYN_NO_EXPR) (void)sema_check_expr(sema, a, right, s, errors, DYN_TYPE_INFER);
    if (sema->current_function < a->function_count) {
      const DynAstFn *cf = &a->functions[sema->current_function];
      DynExprId dep_e = (!is_ret && right != DYN_NO_EXPR) ? right : left;
      uint32_t dep_loc = sema_expr_root_local(a, dep_e);
      bool dep_ok = false;
      for (uint32_t k = 0; k < cf->param_count; ++k)
        if (a->params[cf->param_start + k].local_id == dep_loc) dep_ok = true;
      if (!dep_ok)
        sema_error_span(span, s, errors, "#tie dependency must reference a function parameter");
      if (!is_ret && right != DYN_NO_EXPR) {
        uint32_t own_loc = sema_expr_root_local(a, left);
        bool own_ok = false;
        for (uint32_t k = 0; k < cf->param_count; ++k)
          if (a->params[cf->param_start + k].local_id == own_loc) own_ok = true;
        if (!own_ok)
          sema_error_span(span, s, errors, "#tie owner must be 'return' or a function parameter");
      }
    }
    return a->expressions[id].type = DYN_TYPE_VOID;
  }
  if (a->expressions[id].kind == DYN_EXPR_RACE_SYNC) {
    return a->expressions[id].type = DYN_TYPE_VOID;
  }
  if (a->expressions[id].kind == DYN_EXPR_CLEAR) {
    DynSpan span = a->expressions[id].span;
    DynType tt = sema_check_expr(sema, a, a->expressions[id].left, s, errors, DYN_TYPE_INFER);
    if (tt == DYN_TYPE_ERROR) return a->expressions[id].type = DYN_TYPE_ERROR;
    DynAstPointer *pi = sema_pointer_info(a, tt);
    bool is_reg = pi && !pi->is_const && sema_underlying_type(a, pi->pointee) == DYN_TYPE_REGION;
    bool is_arr = pi && !pi->is_const && sema_dyn_array_info(a, pi->pointee) != NULL;
    bool is_mp = pi && !pi->is_const && sema_map_info(a, pi->pointee) != NULL;
    if (!is_reg && !is_arr && !is_mp) {
      sema_error_span(span, s, errors, "#clear requires a mutable *region, *[..]T, or *map[K]V pointer");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    if (is_reg && sema_region_is_active_local(sema, a, a->expressions[id].left, NULL)) {
      sema_error_span(span, s, errors, "cannot #clear a region while it is active in this scope");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    if (is_reg) {
      sema_invalidate_borrows(sema, sema_expr_root_local(a, a->expressions[id].left));
    } else if (is_arr || is_mp) {
      sema_check_iter_mutation(sema, a, s, a->expressions[id].left, span, errors);
      sema_invalidate_borrows(sema, sema_expr_root_local(a, a->expressions[id].left));
    }
    return a->expressions[id].type = DYN_TYPE_VOID;
  }
  if (a->expressions[id].kind == DYN_EXPR_PUSH) {
    DynSpan span = a->expressions[id].span;
    if (sema->region_depth == 0) {
      sema_error_span(span, s, errors, "#push requires an active region; wrap in 'region { ... }' or mark the function 'in region'");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    DynType at = sema_check_expr(sema, a, a->expressions[id].left, s, errors, DYN_TYPE_INFER);
    if (at == DYN_TYPE_ERROR) return a->expressions[id].type = DYN_TYPE_ERROR;
    DynAstPointer *pi = sema_pointer_info(a, at);
    DynAstStruct *da = (pi && !pi->is_const) ? sema_dyn_array_info(a, pi->pointee) : NULL;
    if (!da) {
      sema_error_span(span, s, errors, "#push requires a mutable *[..]T pointer (such as &xs)");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    DynType elem = da->elem_type;
    DynType vt = sema_check_expr(sema, a, a->expressions[id].right, s, errors, elem);
    check_nocopy_value(a, a->expressions[id].right, s, errors);
    if (vt != elem && vt != DYN_TYPE_ERROR && elem != DYN_TYPE_ERROR) {
      if (can_convert(sema, a, vt, elem)) {
        DynExprId conv = sema_convert_expr(a, a->expressions[id].right, elem);
        a->expressions[id].right = conv;
      } else
        error_value_types(sema, a, span, a->expressions[id].right, s, errors, "#push element type mismatch", elem, vt);
    }
    /* Escape check: active region and pushed value must not be shorter-lived than target container. */
    uint32_t src_loc = sema_expr_root_local(a, a->expressions[id].left);
    uint32_t td = 0;
    bool src_is_param = false;
    if (src_loc != UINT32_MAX && src_loc < a->local_count) {
      td = a->locals[src_loc].depth + 1;
      if (sema->current_function < a->function_count) {
        const DynAstFn *cf = &a->functions[sema->current_function];
        for (uint32_t k = 0; k < cf->param_count; ++k)
          if (a->params[cf->param_start + k].local_id == src_loc) src_is_param = true;
      }
      if (src_is_param) td = a->functions[sema->current_function].in_region ? 1 : 0;
    }
    if ((src_is_param || src_loc == UINT32_MAX) && sema_returns_local_address(sema, a, a->expressions[id].right))
      sema_error_span(span, s, errors, "#push value references function-local storage that does not outlive the container");
    uint32_t active_d = sema->region_stack[sema->region_depth - 1].depth;
    uint32_t active_o = sema->region_stack[sema->region_depth - 1].owner_local;
    bool local_in_active = src_loc != UINT32_MAX && src_loc < a->local_count && td >= active_d;
    if (active_o != UINT32_MAX) {
      if (src_loc != active_o && !local_in_active)
        sema_error_span(span, s, errors, "cannot #push into a container owned by another scope from inside 'in x.mem'");
    } else if (active_d > td && td > 0) {
      sema_error_span(span, s, errors, "cannot #push into an outer dynamic array from a shorter-lived inner region");
    }
    if (local_in_active && a->locals[src_loc].region_depth < active_d) {
      a->locals[src_loc].region_depth = active_d;
      a->locals[src_loc].region_owner = active_o;
    }
    uint32_t vd = 0, vo = UINT32_MAX;
    sema_expr_region_info(sema, a, a->expressions[id].right, &vd, &vo, 0);
    if (vd > 0) {
      if (vo != UINT32_MAX && src_loc != vo && !(vo == active_o && local_in_active))
        sema_error_span(span, s, errors, "cannot #push value allocated in one entity's region into another container");
      else if (vo == UINT32_MAX && vd > td && td > 0)
        sema_error_span(span, s, errors, "#push value escapes its enclosing region into an outer dynamic array");
    }
    sema_check_iter_mutation(sema, a, s, a->expressions[id].left, span, errors);
    sema_invalidate_borrows(sema, src_loc);
    return a->expressions[id].type = DYN_TYPE_VOID;
  }
  if (a->expressions[id].kind == DYN_EXPR_POP) {
    DynSpan span = a->expressions[id].span;
    DynType at = sema_check_expr(sema, a, a->expressions[id].left, s, errors, DYN_TYPE_INFER);
    if (at == DYN_TYPE_ERROR) return a->expressions[id].type = DYN_TYPE_ERROR;
    DynAstPointer *pi = sema_pointer_info(a, at);
    DynAstStruct *da = (pi && !pi->is_const) ? sema_dyn_array_info(a, pi->pointee) : NULL;
    if (!da) {
      sema_error_span(span, s, errors, "#pop requires a mutable *[..]T pointer (such as &xs)");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    DynType elem = da->elem_type;
    sema_check_iter_mutation(sema, a, s, a->expressions[id].left, span, errors);
    sema_invalidate_borrows(sema, sema_expr_root_local(a, a->expressions[id].left));
    SEMA_SERIAL_ONLY(return a->expressions[id].type = DYN_TYPE_ERROR);
    DynType fallible = dyn_ast_intern_fallible(a, elem, DYN_TYPE_VOID);
    return a->expressions[id].type = fallible;
  }
  if (a->expressions[id].kind == DYN_EXPR_DELETE) {
    DynSpan span = a->expressions[id].span;
    DynType at = sema_check_expr(sema, a, a->expressions[id].left, s, errors, DYN_TYPE_INFER);
    if (at == DYN_TYPE_ERROR) return a->expressions[id].type = DYN_TYPE_ERROR;
    DynAstPointer *pi = sema_pointer_info(a, at);
    DynAstStruct *da = (pi && !pi->is_const) ? sema_dyn_array_info(a, pi->pointee) : NULL;
    DynAstStruct *mp = (pi && !pi->is_const) ? sema_map_info(a, pi->pointee) : NULL;
    if (da) {
      sema_error_span(span, s, errors, "#delete is for maps; use #remove(&xs, index) to remove an element from [..]T");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    if (!mp) {
      sema_error_span(span, s, errors, "#delete requires a mutable *map[K]V pointer");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    DynType kt = sema_check_expr(sema, a, a->expressions[id].right, s, errors, mp->key_type);
    if (kt != mp->key_type && kt != DYN_TYPE_ERROR) {
      if (can_convert(sema, a, kt, mp->key_type)) {
        DynExprId conv = sema_convert_expr(a, a->expressions[id].right, mp->key_type);
        a->expressions[id].right = conv;
      } else
        error_value_types(sema, a, span, a->expressions[id].right, s, errors, "#delete key type mismatch", mp->key_type, kt);
    }
    DynType val_t = mp->val_type;
    sema_check_iter_mutation(sema, a, s, a->expressions[id].left, span, errors);
    sema_invalidate_borrows(sema, sema_expr_root_local(a, a->expressions[id].left));
    SEMA_SERIAL_ONLY(return a->expressions[id].type = DYN_TYPE_ERROR);
    DynType fallible = dyn_ast_intern_fallible(a, val_t, DYN_TYPE_VOID);
    return a->expressions[id].type = fallible;
  }
  if (a->expressions[id].kind == DYN_EXPR_REMOVE) {
    DynSpan span = a->expressions[id].span;
    DynType at = sema_check_expr(sema, a, a->expressions[id].left, s, errors, DYN_TYPE_INFER);
    if (at == DYN_TYPE_ERROR) return a->expressions[id].type = DYN_TYPE_ERROR;
    DynAstPointer *pi = sema_pointer_info(a, at);
    DynAstStruct *da = (pi && !pi->is_const) ? sema_dyn_array_info(a, pi->pointee) : NULL;
    DynAstStruct *mp = (pi && !pi->is_const) ? sema_map_info(a, pi->pointee) : NULL;
    if (mp) {
      sema_error_span(span, s, errors, "#remove is for dynamic arrays [..]T; use #delete(&m, key) to remove a map entry");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    if (!da) {
      sema_error_span(span, s, errors, "#remove requires a mutable *[..]T pointer");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    DynType it = sema_check_expr(sema, a, a->expressions[id].right, s, errors, DYN_TYPE_USIZE);
    if (it != DYN_TYPE_USIZE && it != DYN_TYPE_ERROR) {
      if (can_convert(sema, a, it, DYN_TYPE_USIZE)) {
        DynExprId conv = sema_convert_expr(a, a->expressions[id].right, DYN_TYPE_USIZE);
        a->expressions[id].right = conv;
      } else
        sema_error_span(span, s, errors, "#remove index on [..]T requires usize");
    }
    sema_check_iter_mutation(sema, a, s, a->expressions[id].left, span, errors);
    sema_invalidate_borrows(sema, sema_expr_root_local(a, a->expressions[id].left));
    return a->expressions[id].type = da->elem_type;
  }
  if (a->expressions[id].kind == DYN_EXPR_RESERVE) {
    DynSpan span = a->expressions[id].span;
    bool is_try = a->expressions[id].fallible;
    const char *bname = is_try ? "#try_reserve" : "#reserve";
    if (sema->region_depth == 0) {
      char msg[160];
      snprintf(msg, sizeof(msg), "%s requires an active region; wrap in 'region { ... }' or mark the function 'in region'", bname);
      sema_error_span(span, s, errors, msg);
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    DynType at = sema_check_expr(sema, a, a->expressions[id].left, s, errors, DYN_TYPE_INFER);
    if (at == DYN_TYPE_ERROR) return a->expressions[id].type = DYN_TYPE_ERROR;
    DynAstPointer *pi = sema_pointer_info(a, at);
    DynAstStruct *da = (pi && !pi->is_const) ? sema_dyn_array_info(a, pi->pointee) : NULL;
    DynAstStruct *mp = (pi && !pi->is_const) ? sema_map_info(a, pi->pointee) : NULL;
    if (!da && !mp) {
      char msg[96];
      snprintf(msg, sizeof(msg), "%s requires a mutable *[..]T or *map[K]V pointer", bname);
      sema_error_span(span, s, errors, msg);
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    DynType ct = sema_check_expr(sema, a, a->expressions[id].right, s, errors, DYN_TYPE_USIZE);
    if (ct != DYN_TYPE_USIZE && ct != DYN_TYPE_ERROR) {
      if (can_convert(sema, a, ct, DYN_TYPE_USIZE)) {
        DynExprId conv = sema_convert_expr(a, a->expressions[id].right, DYN_TYPE_USIZE);
        a->expressions[id].right = conv;
      } else {
        char msg[96];
        snprintf(msg, sizeof(msg), "%s count requires usize", bname);
        sema_error_span(span, s, errors, msg);
      }
    }
    sema_check_iter_mutation(sema, a, s, a->expressions[id].left, span, errors);
    sema_invalidate_borrows(sema, sema_expr_root_local(a, a->expressions[id].left));
    if (!is_try) return a->expressions[id].type = DYN_TYPE_VOID;
    SEMA_SERIAL_ONLY(return a->expressions[id].type = DYN_TYPE_ERROR);
    return a->expressions[id].type = dyn_ast_intern_fallible(a, DYN_TYPE_VOID, DYN_TYPE_VOID);
  }
  if (a->expressions[id].kind == DYN_EXPR_GET) {
    DynSpan span = a->expressions[id].span;
    DynType at = sema_check_expr(sema, a, a->expressions[id].left, s, errors, DYN_TYPE_INFER);
    if (at == DYN_TYPE_ERROR) return a->expressions[id].type = DYN_TYPE_ERROR;
    DynAstPointer *pi = sema_pointer_info(a, at);
    DynAstStruct *mp = pi ? sema_map_info(a, pi->pointee) : NULL;
    if (!mp) {
      sema_error_span(span, s, errors, "#get requires a *map[K]V or *const map[K]V pointer (such as &m)");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    bool is_const = pi->is_const;
    DynType key_t = mp->key_type, val_t = mp->val_type;
    DynType kt = sema_check_expr(sema, a, a->expressions[id].right, s, errors, key_t);
    if (kt != key_t && kt != DYN_TYPE_ERROR) {
      if (can_convert(sema, a, kt, key_t)) {
        DynExprId conv = sema_convert_expr(a, a->expressions[id].right, key_t);
        a->expressions[id].right = conv;
      } else
        error_value_types(sema, a, span, a->expressions[id].right, s, errors, "#get key type mismatch", key_t, kt);
    }
    DynType vptr = sema_intern_pointer(a, val_t, is_const);
    SEMA_SERIAL_ONLY(return a->expressions[id].type = DYN_TYPE_ERROR);
    return a->expressions[id].type = dyn_ast_intern_fallible(a, vptr, DYN_TYPE_VOID);
  }
  if (a->expressions[id].kind == DYN_EXPR_SET) {
    DynSpan span = a->expressions[id].span;
    if (sema->region_depth == 0) {
      sema_error_span(span, s, errors, "#set requires an active region; wrap in 'region { ... }' or mark the function 'in region'");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    DynType at = sema_check_expr(sema, a, a->expressions[id].left, s, errors, DYN_TYPE_INFER);
    if (at == DYN_TYPE_ERROR) return a->expressions[id].type = DYN_TYPE_ERROR;
    DynAstPointer *pi = sema_pointer_info(a, at);
    DynAstStruct *mp = (pi && !pi->is_const) ? sema_map_info(a, pi->pointee) : NULL;
    if (!mp) {
      if (pi && pi->is_const && sema_map_info(a, pi->pointee))
        sema_error_span(span, s, errors, "cannot #set into a const map[K]V");
      else
        sema_error_span(span, s, errors, "#set requires a mutable *map[K]V pointer (such as &m)");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    DynType key_t = mp->key_type, val_t = mp->val_type;
    DynType kt = sema_check_expr(sema, a, a->expressions[id].right, s, errors, key_t);
    if (kt != key_t && kt != DYN_TYPE_ERROR) {
      if (can_convert(sema, a, kt, key_t)) {
        DynExprId conv = sema_convert_expr(a, a->expressions[id].right, key_t);
        a->expressions[id].right = conv;
      } else
        error_value_types(sema, a, span, a->expressions[id].right, s, errors, "#set key type mismatch", key_t, kt);
    }
    DynExprId val_id = a->items[a->expressions[id].item_start].expression;
    DynType vt = sema_check_expr(sema, a, val_id, s, errors, val_t);
    check_nocopy_value(a, val_id, s, errors);
    if (vt != val_t && vt != DYN_TYPE_ERROR) {
      if (can_convert(sema, a, vt, val_t)) {
        DynExprId conv = sema_convert_expr(a, val_id, val_t);
        a->items[a->expressions[id].item_start].expression = conv;
      } else
        error_value_types(sema, a, span, val_id, s, errors, "#set value type mismatch", val_t, vt);
    }
    /* Escape check: active region, key, and value must not be shorter-lived than target map. */
    uint32_t src_loc = sema_expr_root_local(a, a->expressions[id].left);
    uint32_t td = 0;
    bool src_is_param = false;
    if (src_loc != UINT32_MAX && src_loc < a->local_count) {
      td = a->locals[src_loc].depth + 1;
      if (sema->current_function < a->function_count) {
        const DynAstFn *cf = &a->functions[sema->current_function];
        for (uint32_t k = 0; k < cf->param_count; ++k)
          if (a->params[cf->param_start + k].local_id == src_loc) src_is_param = true;
      }
      if (src_is_param) td = a->functions[sema->current_function].in_region ? 1 : 0;
    }
    if ((src_is_param || src_loc == UINT32_MAX) &&
        (sema_returns_local_address(sema, a, a->expressions[id].right) ||
         sema_returns_local_address(sema, a, a->items[a->expressions[id].item_start].expression)))
      sema_error_span(span, s, errors, "#set entry references function-local storage that does not outlive the map");
    uint32_t active_d = sema->region_stack[sema->region_depth - 1].depth;
    uint32_t active_o = sema->region_stack[sema->region_depth - 1].owner_local;
    bool local_in_active = src_loc != UINT32_MAX && src_loc < a->local_count && td >= active_d;
    if (active_o != UINT32_MAX) {
      if (src_loc != active_o && !local_in_active)
        sema_error_span(span, s, errors, "cannot #set into a map owned by another scope from inside 'in x.mem'");
    } else if (active_d > td && td > 0) {
      sema_error_span(span, s, errors, "cannot #set into an outer map from a shorter-lived inner region");
    }
    if (local_in_active && a->locals[src_loc].region_depth < active_d) {
      a->locals[src_loc].region_depth = active_d;
      a->locals[src_loc].region_owner = active_o;
    }
    uint32_t kd = 0, ko = UINT32_MAX;
    sema_expr_region_info(sema, a, a->expressions[id].right, &kd, &ko, 0);
    if (kd > 0) {
      if (ko != UINT32_MAX && src_loc != ko && !(ko == active_o && local_in_active))
        sema_error_span(span, s, errors, "cannot store key allocated in one entity's region into another map");
      else if (ko == UINT32_MAX && kd > td && td > 0)
        sema_error_span(span, s, errors, "#set key escapes its enclosing region into an outer map");
    }
    uint32_t vd = 0, vo = UINT32_MAX;
    sema_expr_region_info(sema, a, a->items[a->expressions[id].item_start].expression, &vd, &vo, 0);
    if (vd > 0) {
      if (vo != UINT32_MAX && src_loc != vo && !(vo == active_o && local_in_active))
        sema_error_span(span, s, errors, "cannot store value allocated in one entity's region into another map");
      else if (vo == UINT32_MAX && vd > td && td > 0)
        sema_error_span(span, s, errors, "#set value escapes its enclosing region into an outer map");
    }
    sema_check_iter_mutation(sema, a, s, a->expressions[id].left, span, errors);
    sema_invalidate_borrows(sema, src_loc);
    return a->expressions[id].type = sema_intern_pointer(a, val_t, false);
  }
  if (a->expressions[id].kind == DYN_EXPR_TRY) {
    DynSpan span = a->expressions[id].span;
    if (sema->defer_depth > 0)
      sema_error_span(span, s, errors, "'try' is not allowed inside defer or errdefer; handle the error with 'catch'");
    DynType saved_fok = sema->expected_fallible_ok;
    sema->expected_fallible_ok = (expected != DYN_TYPE_INFER && expected != DYN_TYPE_ERROR && expected != DYN_TYPE_ANY)
                                     ? expected : DYN_TYPE_INFER;
    DynType op_t = check_expr_allow_fallible(sema, a, a->expressions[id].left, s, errors, DYN_TYPE_INFER, true);
    sema->expected_fallible_ok = saved_fok;
    if (op_t == DYN_TYPE_ERROR) return a->expressions[id].type = DYN_TYPE_ERROR;
    if (!sema_type_is_fallible(a, op_t)) {
      infallible_handler_fix(s, span, true);
      sema_error_span(span, s, errors, "'try' requires a fallible expression");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    if (!sema_type_is_fallible(a, sema->current_return_type)) {
      sema_error_span(span, s, errors, "'try' can only be used in a fallible function (returning T!E, !E, T!, or !)");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    DynType in_ok = a->enums[op_t - DYN_TYPE_ENUM_BASE].ok_type;
    DynType in_err = a->enums[op_t - DYN_TYPE_ENUM_BASE].err_type;
    DynType out_err = a->enums[sema->current_return_type - DYN_TYPE_ENUM_BASE].err_type;
    if (!error_is_subset(a, in_err, out_err))
      error_types(a, span, s, errors, "error type cannot propagate through 'try'", out_err, in_err);
    return a->expressions[id].type = in_ok;
  }
  if (a->expressions[id].kind == DYN_EXPR_CATCH) {
    DynSpan span = a->expressions[id].span;
    bool is_block = a->expressions[id].boolean;
    bool discarded_catch = sema->discard_catch;
    sema->discard_catch = false;
    if (is_block) SEMA_SERIAL_ONLY(return DYN_TYPE_ERROR);
    DynType saved_fok = sema->expected_fallible_ok;
    sema->expected_fallible_ok = (expected != DYN_TYPE_INFER && expected != DYN_TYPE_ERROR && expected != DYN_TYPE_ANY)
                                     ? expected : DYN_TYPE_INFER;
    DynType op_t = check_expr_allow_fallible(sema, a, a->expressions[id].left, s, errors, DYN_TYPE_INFER, true);
    sema->expected_fallible_ok = saved_fok;
    if (op_t == DYN_TYPE_ERROR) return a->expressions[id].type = DYN_TYPE_ERROR;
    if (!sema_type_is_fallible(a, op_t)) {
      infallible_handler_fix(s, span, false);
      sema_error_span(span, s, errors, "'catch' requires a fallible expression");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    DynType in_ok = a->enums[op_t - DYN_TYPE_ENUM_BASE].ok_type;
    DynType in_err = a->enums[op_t - DYN_TYPE_ENUM_BASE].err_type;
    if (!is_block) {
      if (in_ok == DYN_TYPE_VOID) {
        sema_error_span(span, s, errors, "void fallible call cannot use a value fallback; use 'catch { ... }' instead");
      } else if (discarded_catch) {
        sema_error_span(span, s, errors, "discarded fallible call cannot use a value fallback; use 'catch {}' or 'catch err { ... }' instead");
        return a->expressions[id].type = DYN_TYPE_ERROR;
      }
      DynType out_t = in_ok;
      if (in_ok != DYN_TYPE_VOID && expected != DYN_TYPE_INFER && expected != DYN_TYPE_ERROR &&
          expected != DYN_TYPE_ANY && can_convert(sema, a, in_ok, expected))
        out_t = expected;
      DynType fb_t = sema_check_expr(sema, a, a->expressions[id].right, s, errors, out_t);
      if (!is_const_slice_borrow(a, a->expressions[id].right, out_t))
        check_nocopy_value(a, a->expressions[id].right, s, errors);
      if (in_ok != DYN_TYPE_VOID && fb_t != out_t && fb_t != DYN_TYPE_ERROR) {
        if (can_convert(sema, a, fb_t, out_t)) {
          DynExprId conv = sema_convert_expr(a, a->expressions[id].right, out_t);
          a->expressions[id].right = conv;
        } else
          error_types(a, span, s, errors, "catch fallback type mismatch", out_t, fb_t);
      }
      return a->expressions[id].type = out_t;
    }
    DynSpan cname = a->expressions[id].catch_name;
    uint32_t clocal = UINT32_MAX;
    if (cname.end_byte > cname.start_byte) {
      if (in_err == DYN_TYPE_VOID) {
        sema_error_span(cname, s, errors, "untyped fallible call 'T!' or '!' has no error value to bind");
      } else {
        const char *conflict = local_name_conflict(sema, a, cname, s, true);
        if (conflict) {
          sema_error_span(cname, s, errors, conflict);
        } else if (sema_reserve_local(a)) {
          clocal = (uint32_t)a->local_count;
          a->locals[a->local_count++] = (DynAstLocal){
              .name = cname, .type = in_err, .active = true,
              .depth = sema->block_depth + 1, .owner_function = sema->current_function};
          a->expressions[id].catch_local = clocal;
        }
      }
    }
    uint32_t bstart = a->expressions[id].item_start, bcount = a->expressions[id].item_count;
    if (clocal != UINT32_MAX && !bcount && !sema_discard_name(cname, s) && s->context.vet) {
      /* `catch err { }` drops err without saying so; `catch {}` says it. */
      uint32_t open = cname.end_byte, close;
      while (open < s->length && isspace((unsigned char)s->text[open])) ++open;
      close = open + 1;
      while (close < s->length && isspace((unsigned char)s->text[close])) ++close;
      int length = (int)(cname.end_byte - cname.start_byte);
      if (open < s->length && s->text[open] == '{' && close < s->length && s->text[close] == '}')
        dyn_diagnostic_fix(s, cname.start_byte, cname.start_byte, close + 1, "{}", true);
      char message[256];
      snprintf(message, sizeof(message), "the error '%.*s' is dropped by an empty block; write `catch {}` to ignore "
               "the failure on purpose, or handle '%.*s'", length, s->text + cname.start_byte, length,
               s->text + cname.start_byte);
      sema_vet_note(s, cname, false, message);
    }
    DynType out_t = in_ok;
    if (in_ok != DYN_TYPE_VOID && !discarded_catch && expected != DYN_TYPE_INFER &&
        expected != DYN_TYPE_ERROR && expected != DYN_TYPE_ANY && can_convert(sema, a, in_ok, expected))
      out_t = expected;
    bool pushed_yield = false;
    uint32_t y_fi = 0;
    if (sema->yield_depth < 32) {
      uint32_t cur_reg_depth = sema->region_depth > 0 ? sema->region_stack[sema->region_depth - 1].depth : 0;
      y_fi = sema->yield_depth++;
      sema->yield_stack[y_fi] = (struct SemaYieldFrame){
          .expected = (in_ok != DYN_TYPE_VOID && !discarded_catch) ? out_t : DYN_TYPE_INFER,
          .inferred = DYN_TYPE_INFER,
          .block_depth = sema->block_depth,
          .region_depth = cur_reg_depth,
          .defer_depth = sema->defer_depth,
          .yield_stmt_start = (uint32_t)sema->yield_stmt_count,
          .forbid_yield = (in_ok == DYN_TYPE_VOID || discarded_catch),
      };
      pushed_yield = true;
    }
    bool terminates = sema_block(sema, a, bstart, bcount, s, errors, true);
    bool has_yield = false;
    if (pushed_yield) {
      struct SemaYieldFrame frame = sema->yield_stack[--sema->yield_depth];
      has_yield = frame.has_yield;
      if (out_t != DYN_TYPE_VOID && out_t != DYN_TYPE_ERROR) {
        for (size_t i = frame.yield_stmt_start; i < sema->yield_stmt_count; ++i) {
          uint32_t ysid = sema->yield_stmts[i];
          DynExprId ye = a->statements[ysid].expression;
          if (ye != DYN_NO_EXPR && a->expressions[ye].type != out_t &&
              a->expressions[ye].type != DYN_TYPE_ERROR) {
            DynExprId conv = sema_convert_expr(a, ye, out_t);
            a->statements[ysid].expression = conv;
          }
        }
      }
      sema->yield_stmt_count = frame.yield_stmt_start;
    }
    if (clocal != UINT32_MAX) a->locals[clocal].active = false;
    if (in_ok != DYN_TYPE_VOID && !terminates && !discarded_catch)
      sema_error_span(span, s, errors, "a catch block on a call with a value must exit with yield, return, fail, break, continue or #panic");
    a->expressions[id].catch_break = has_yield;
    return a->expressions[id].type = has_yield ? out_t : in_ok;
  }
  if (a->expressions[id].kind == DYN_EXPR_IF || a->expressions[id].kind == DYN_EXPR_CASE)
    return sema_check_yield_expr(sema, a, id, s, errors, expected);
  /* Recursive checks may grow expression, item and interned-type tables.
     Keep IDs/scalar copies across calls, never table-entry pointers. */
  bool shorthand_enum = a->expressions[id].kind == DYN_EXPR_ENUM &&
                        a->expressions[id].left == DYN_NO_EXPR;
  uint32_t qualified_enum = shorthand_enum
                                ? (dyn_type_is_enum(expected) && !sema_type_is_error_union(a, expected) && !sema_type_is_fallible(a, expected)
                                       ? expected - DYN_TYPE_ENUM_BASE : UINT32_MAX)
                                : sema_expr_enum(a, a->expressions[id].left, s);
  if (shorthand_enum && qualified_enum == UINT32_MAX) {
    if (expected != DYN_TYPE_ERROR)
      sema_error_span(a->expressions[id].span, s, errors,
                 "enum shorthand .Variant requires an expected enum type");
    return a->expressions[id].type = DYN_TYPE_ERROR;
  }
  if (a->expressions[id].kind == DYN_EXPR_ENUM && !shorthand_enum && qualified_enum == UINT32_MAX) {
    a->expressions[id].kind = DYN_EXPR_INDIRECT_CALL;
    a->expressions[id].left = a->expressions[id].right;
    a->expressions[id].right = DYN_NO_EXPR;
  }
  if (a->expressions[id].kind == DYN_EXPR_ENUM ||
      (a->expressions[id].kind == DYN_EXPR_FIELD && qualified_enum != UINT32_MAX)) {
    if (a->enums[qualified_enum].is_template) {
      sema_error_span(a->expressions[id].span, s, errors,
                 "a generic enum needs its type arguments here");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    uint32_t eid = qualified_enum,
             variant = sema_find_variant(a, eid, a->expressions[id].span, s);
    if (s->context.fix_pass && !shorthand_enum && !sema->union_pattern && variant != UINT32_MAX &&
        expected == DYN_TYPE_ENUM_BASE + eid)
      shorthand_fix(a, a->expressions[id].left, a->expressions[id].span, s);
    a->expressions[id].left = DYN_NO_EXPR;
    a->expressions[id].right = DYN_NO_EXPR;
    if (variant == UINT32_MAX) {
      if (!renamed_member_error(enum_declaration_name(a, eid), a->expressions[id].span, s, errors, true,
                                "variant"))
        sema_error_span(a->expressions[id].span, s, errors, "unknown enum variant");
      /* An unknown .Variant keeps the enum it was checked against, so the
         language server can list the variants it could have named. */
      if (shorthand_enum)
        a->expressions[id].integer = DYN_TYPE_ENUM_BASE + eid;
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    DynAstVariant *v = &a->variants[variant];
    bool constructor = a->expressions[id].kind == DYN_EXPR_ENUM && a->expressions[id].boolean;
    a->expressions[id].kind = DYN_EXPR_ENUM;
    a->expressions[id].integer = variant;
    a->expressions[id].type = DYN_TYPE_ENUM_BASE + eid;
    if (v->payload_type == DYN_TYPE_VOID) {
      if (constructor || a->expressions[id].item_count)
        sema_error_span(a->expressions[id].span, s, errors,
                   "payloadless enum variant is not callable");
    } else if (!constructor) {
      if (!sema->in_case_pattern)
        sema_error_span(a->expressions[id].span, s, errors,
                   "payload enum variant requires exactly one argument");
    } else if (a->expressions[id].item_count != 1)
      sema_error_span(a->expressions[id].span, s, errors,
                 "payload enum variant requires exactly one argument");
    else {
      uint32_t item_start = a->expressions[id].item_start;
      DynSpan enum_span = a->expressions[id].span;
      uint32_t arg_index = item_start;
      DynType value =
          sema_check_expr(sema, a, a->items[arg_index].expression, s, errors, v->payload_type);
      if (!is_const_slice_borrow(a, a->items[arg_index].expression, v->payload_type))
        check_nocopy_value(a, a->items[arg_index].expression, s, errors);
      vet_cast(sema, a, s, a->items[arg_index].expression, v->payload_type);
      if (value != v->payload_type && value != DYN_TYPE_ERROR) {
        if (can_convert(sema, a, value, v->payload_type))
          a->items[arg_index].expression = sema_convert_expr(a, a->items[arg_index].expression, v->payload_type);
        else
          sema_error_span(enum_span, s, errors, "enum payload type mismatch");
      }
    }
    return a->expressions[id].type;
  }
  if (a->expressions[id].kind == DYN_EXPR_CALL) {
    uint32_t fn = sema_find_function(sema, a, a->expressions[id].span, s);
    DynSpan callee_span = a->expressions[id].span;
    bool arg0_prechecked = false;
    DynType arg0_pretype = DYN_TYPE_ERROR;
    if (fn == UINT32_MAX && callee_span.end_byte > callee_span.start_byte && s->text[callee_span.start_byte] == '#') {
      bool is_simd_eq = sema_span_is(callee_span, s, "#simd_eq");
      bool is_simd_lt = sema_span_is(callee_span, s, "#simd_lt");
      bool is_simd_shuffle = sema_span_is(callee_span, s, "#simd_shuffle");
      if (is_simd_shuffle && a->expressions[id].item_count == 2) {
        sema_error_span(callee_span, s, errors,
                        "#simd_shuffle takes 6 arguments (a, b, i0, i1, i2, i3); for u8x16 table lookup use #simd_lookup(table, idx)");
        return a->expressions[id].type = DYN_TYPE_ERROR;
      } else if ((is_simd_eq || is_simd_lt) && a->expressions[id].item_count >= 1) {
        DynType a0 = sema_check_expr(sema, a, a->items[a->expressions[id].item_start].expression, s, errors, DYN_TYPE_INFER);
        if (a0 == DYN_TYPE_ERROR) return a->expressions[id].type = DYN_TYPE_ERROR;
        if (a0 == DYN_TYPE_U8X16 || a0 == DYN_TYPE_I8X16) {
          fn = sema_prelude_function(a, s, is_simd_eq ? "dyn_builtin_simd_eq_u8x16" : "dyn_builtin_simd_lt_u8x16");
        } else if (a0 == DYN_TYPE_U16X8 || a0 == DYN_TYPE_I16X8) {
          fn = sema_prelude_function(a, s, is_simd_eq ? "dyn_builtin_simd_eq_u16x8" : "dyn_builtin_simd_lt_u16x8");
        } else if (a0 == DYN_TYPE_U64X2 || a0 == DYN_TYPE_I64X2 || a0 == DYN_TYPE_F64X2) {
          fn = sema_prelude_function(a, s, is_simd_eq ? "dyn_builtin_simd_eq_u64x2" : "dyn_builtin_simd_lt_u64x2");
        } else {
          fn = builtin_function(a, callee_span, s);
        }
        arg0_prechecked = true;
        arg0_pretype = a0;
      } else {
        /* #sqrt(x) calls the prelude's dyn_builtin_sqrt; the code generator
           emits the instruction where the target has one. */
        fn = builtin_function(a, callee_span, s);
      }
      if (fn == UINT32_MAX) {
        sema_error_span(callee_span, s, errors, "math builtin is missing from the compiler prelude");
        return a->expressions[id].type = DYN_TYPE_ERROR;
      }
    }
    if (fn == UINT32_MAX) {
      if (find_local(sema, a, a->expressions[id].span, s) == UINT32_MAX &&
          sema_find_global_name(sema, a, a->expressions[id].span, s) == UINT32_MAX) {
        char message[256];
        DynSpan name = a->expressions[id].span;
        if (suggest_name(sema, a, name, s, true, message, sizeof(message)))
          sema_error_span(name, s, errors, message);
        else
          sema_error_format(name, s, errors, "unknown function '%.*s'", (int)(name.end_byte - name.start_byte),
                       s->text + name.start_byte);
        for (uint32_t i = 0; i < a->expressions[id].item_count; ++i)
          (void)sema_check_expr(sema, a, a->items[a->expressions[id].item_start + i].expression, s,
                           errors, DYN_TYPE_INFER);
        return a->expressions[id].type = DYN_TYPE_ERROR;
      }
      DynSpan call_span = a->expressions[id].span;
      if (!reserve_expr(a)) {
        error_out_of_memory(call_span, s, errors);
        return DYN_TYPE_ERROR;
      }
      DynExprId target = (DynExprId)a->expression_count;
      a->expressions[a->expression_count++] =
          (DynAstExpr){.kind = DYN_EXPR_NAME,
                       .type = DYN_TYPE_INFER,
                       .span = call_span,
                       .left = DYN_NO_EXPR,
                       .right = DYN_NO_EXPR};
      a->expressions[id].left = target;
      a->expressions[id].kind = DYN_EXPR_INDIRECT_CALL;
    } else if (a->functions[fn].is_generic) {
      return check_generic_call(sema, a, id, a->functions[fn].generic, s, errors, expected);
    } else if (a->expressions[id].instance || a->expressions[id].type_arg_count) {
      sema_error_span(a->expressions[id].span, s, errors,
                 "type arguments require a generic function");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    } else {
      a->expressions[id].left = DYN_NO_EXPR;
      a->expressions[id].integer = fn;
      /* Copied: checking an argument may instantiate a generic function,
         which grows a->functions and would leave a pointer dangling. */
      DynAstFn callee_value = a->functions[fn];
      DynAstFn *callee = &callee_value;
      /* Entering main again would rerun global initialization. */
      if (callee->is_main)
        sema_error_span(a->expressions[id].span, s, errors, "entry function 'main' cannot be called");
      if (callee->in_region && sema->region_depth == 0)
        sema_error_span(a->expressions[id].span, s, errors,
                   "cannot call 'in region' function without an active region; wrap in 'region { ... }' or mark the enclosing function 'in region'");
      if (!sema_c_abi_function(a, callee))
        sema_error_span(a->expressions[id].span, s, errors,
                   "type has no supported C ABI; use C-compatible storage or a pointer adapter");
      /* With the wrong count, arguments do not line up with parameters, so
         the count error stands alone: no per-argument mismatches, and no
         fixes built on a pairing that is wrong. */
      bool count_wrong = (!callee->variadic && a->expressions[id].item_count != callee->param_count) ||
                         (callee->variadic && a->expressions[id].item_count < callee->param_count);
      if (count_wrong)
        error_argument_count(a, a->expressions[id].span, s, errors, callee, a->expressions[id].item_count);
      uint32_t count = a->expressions[id].item_count < callee->param_count
                           ? a->expressions[id].item_count
                           : callee->param_count;
      uint32_t item_start = a->expressions[id].item_start;
      DynType return_type = callee->return_type;
      /* A mismatch waits for the next argument: when that one mismatches
         too and each fits the other's place, they are reported as swapped. */
      uint32_t held = UINT32_MAX;
      DynType held_target = DYN_TYPE_ERROR, held_value = DYN_TYPE_ERROR;
      for (uint32_t i = 0; i < count; ++i) {
        uint32_t arg_index = item_start + i;
        DynType target = a->params[callee->param_start + i].type,
                value = (i == 0 && arg0_prechecked)
                            ? arg0_pretype
                            : sema_check_expr(sema, a, a->items[arg_index].expression, s, errors, target);
        bool borrowed_any = sema_borrow_nocopy_into_any(a, &a->items[arg_index].expression, target);
        if (!borrowed_any && !is_const_slice_borrow(a, a->items[arg_index].expression, target))
          check_nocopy_value(a, a->items[arg_index].expression, s, errors);
        vet_cast(sema, a, s, a->items[arg_index].expression, target);
        bool mismatch = false;
        if (!borrowed_any && value != target && value != DYN_TYPE_ERROR &&
            target != DYN_TYPE_ERROR) {
          if (can_convert(sema, a, value, target))
            a->items[arg_index].expression = sema_convert_expr(a, a->items[arg_index].expression, target);
          else
            mismatch = !count_wrong;
        }
        if (held != UINT32_MAX) {
          bool swapped = mismatch && fits_argument(sema, a, held_value, target) &&
                         fits_argument(sema, a, value, held_target);
          if (swapped)
            error_swapped_arguments(a, s, errors, a->items[held].expression, a->items[arg_index].expression,
                                    held - item_start, held_target, target);
          else
            error_argument(sema, a, s, errors, a->items[held].expression, held_target, held_value);
          held = UINT32_MAX;
          if (swapped) continue;
        }
        if (!mismatch) continue;
        if (i + 1 < count) {
          held = arg_index;
          held_target = target;
          held_value = value;
        } else
          error_argument(sema, a, s, errors, a->items[arg_index].expression, target, value);
      }
      if (held != UINT32_MAX) error_argument(sema, a, s, errors, a->items[held].expression, held_target, held_value);
      if (callee->variadic && callee->foreign)
        for (uint32_t i = callee->param_count; i < a->expressions[id].item_count; ++i) {
          uint32_t arg_index = item_start + i;
          DynType value =
              sema_check_expr(sema, a, a->items[arg_index].expression, s, errors, DYN_TYPE_INFER);
          DynType promoted = value;
          if (value == DYN_TYPE_F32)
            promoted = DYN_TYPE_F64;
          else if (value == DYN_TYPE_I8 || value == DYN_TYPE_I16 ||
                   value == DYN_TYPE_U8 || value == DYN_TYPE_U16)
            promoted = DYN_TYPE_I32;
          if (promoted != value && value != DYN_TYPE_ERROR)
            a->items[arg_index].expression = sema_convert_expr(a, a->items[arg_index].expression, promoted);
          else if (value != DYN_TYPE_I32 && value != DYN_TYPE_U32 &&
                   value != DYN_TYPE_I64 && value != DYN_TYPE_U64 &&
                   value != DYN_TYPE_ISIZE && value != DYN_TYPE_USIZE &&
                   value != DYN_TYPE_F64 && !dyn_type_is_pointer(value) &&
                   value != DYN_TYPE_CSTR &&
                   value != DYN_TYPE_ERROR)
            sema_error_span(
                a->expressions[a->items[arg_index].expression].span, s, errors,
                "C variadic argument requires integer, float, or pointer");
        }
      else if (callee->variadic)
        for (uint32_t i = callee->param_count; i < a->expressions[id].item_count; ++i) {
          uint32_t arg_index = item_start + i;
          DynType element = slice_info(a, callee->variadic_type)->element;
          DynType value =
              sema_check_expr(sema, a, a->items[arg_index].expression, s, errors, element);
          if (!sema_borrow_nocopy_into_any(a, &a->items[arg_index].expression, element)) {
            check_nocopy_value(a, a->items[arg_index].expression, s, errors);
            if (element != DYN_TYPE_ANY && value != element &&
                value != DYN_TYPE_ERROR) {
              if (can_convert(sema, a, value, element))
                a->items[arg_index].expression = sema_convert_expr(a, a->items[arg_index].expression, element);
              else
                sema_error_span(a->expressions[a->items[arg_index].expression].span, s, errors,
                           "variadic argument type mismatch");
            }
          }
        }
      /* Same-call aliasing & post-call container-borrow invalidation. */
      sema_check_call_borrows(sema, a, id, fn, count, s, errors);
      sema_check_thread_spawn_escape(sema, a, id, fn, s, errors);
      return a->expressions[id].type = return_type;
    }
  }
  if (a->expressions[id].kind == DYN_EXPR_INDIRECT_CALL) {
    DynExprId target_expr = a->expressions[id].left;
    uint32_t item_start = a->expressions[id].item_start, item_count = a->expressions[id].item_count;
    DynSpan call_span = a->expressions[id].span;
    /* p.bump() and name.len(): a field called like a method. */
    bool member = a->expressions[target_expr].kind == DYN_EXPR_FIELD;
    uint32_t receiver_start = member ? a->expressions[a->expressions[target_expr].left].span.start_byte : 0;
    DynSpan member_name = a->expressions[target_expr].span;
    DynExprId kept_target = sema->method_target;
    bool kept_set = sema->method_target_set;
    uint32_t kept_count = sema->method_argument_count;
    sema->method_target = target_expr;
    sema->method_target_set = member;
    sema->method_argument_count = item_count;
    DynType target =
        sema_check_expr(sema, a, target_expr, s, errors, DYN_TYPE_INFER);
    sema->method_target = kept_target;
    sema->method_target_set = kept_set;
    sema->method_argument_count = kept_count;
    DynAstPointer *p = sema_pointer_info(a, target);
    DynAstFnType *signature = p ? fn_type_info(a, p->pointee) : NULL;
    if (!signature) {
      if (member && target != DYN_TYPE_ERROR && !item_count) {
        /* The parentheses go: `name.len()` is `name.len`. */
        uint32_t open = member_name.end_byte, close;
        while (open < s->length && (s->text[open] == ' ' || s->text[open] == '\t')) ++open;
        close = open + 1;
        while (close < s->length && (s->text[close] == ' ' || s->text[close] == '\t')) ++close;
        int field_length = (int)(member_name.end_byte - member_name.start_byte);
        int written = (int)(member_name.end_byte - receiver_start);
        if (open < s->length && s->text[open] == '(' && close < s->length && s->text[close] == ')' && written <= 80)
          dyn_diagnostic_fix(s, member_name.start_byte, member_name.end_byte, close + 1, "", true);
        if (written <= 80)
          sema_error_format(member_name, s, errors, "'%.*s' is a field, not a method: write %.*s", field_length,
                       s->text + member_name.start_byte, written, s->text + receiver_start);
        else
          sema_error_format(member_name, s, errors, "'%.*s' is a field, not a method: leave out the ()", field_length,
                       s->text + member_name.start_byte);
      } else if (target != DYN_TYPE_ERROR)
        sema_error_span(call_span, s, errors,
                   "call target must be function pointer");
      /* A target that already failed, such as fs.open in a file without
         use "std/fs": arguments that take their type from the parameter
         (nil, .Variant) have nothing to say about it. */
      for (uint32_t i = 0; i < item_count; ++i)
        (void)sema_check_expr(sema, a, a->items[item_start + i].expression, s,
                         errors, target == DYN_TYPE_ERROR ? DYN_TYPE_ERROR : DYN_TYPE_INFER);
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    DynAstFnType signature_value = *signature;
    DynType function_type = p->pointee;
    signature = &signature_value;
    if (signature->in_region && sema->region_depth == 0)
      sema_error_span(call_span, s, errors,
                 "cannot call 'in region' function pointer without an active region; wrap in 'region { ... }' or mark the enclosing function 'in region'");
    if ((!signature->variadic && item_count != signature->param_count) ||
        (signature->variadic && item_count < signature->param_count))
      sema_error_span(call_span, s, errors,
                 "function pointer argument count mismatch");
    uint32_t count = item_count < signature->param_count
                         ? item_count
                         : signature->param_count;
    for (uint32_t i = 0; i < count; ++i) {
      uint32_t arg_index = item_start + i;
      DynType want = a->fn_type_params[signature->param_start + i],
              value = sema_check_expr(sema, a, a->items[arg_index].expression, s, errors, want);
      bool borrowed_any = sema_borrow_nocopy_into_any(a, &a->items[arg_index].expression, want);
      if (!borrowed_any && !is_const_slice_borrow(a, a->items[arg_index].expression, want))
        check_nocopy_value(a, a->items[arg_index].expression, s, errors);
      vet_cast(sema, a, s, a->items[arg_index].expression, want);
      if (!borrowed_any && value != want && value != DYN_TYPE_ERROR) {
        if (can_convert(sema, a, value, want))
          a->items[arg_index].expression = sema_convert_expr(a, a->items[arg_index].expression, want);
        else
          error_value_types(sema, a, a->expressions[a->items[arg_index].expression].span,
                            a->items[arg_index].expression, s, errors, "function pointer argument type mismatch",
                            want, value);
      }
    }
    if (signature->variadic)
      for (uint32_t i = signature->param_count; i < item_count; ++i) {
        uint32_t arg_index = item_start + i;
        DynType value =
            sema_check_expr(sema, a, a->items[arg_index].expression, s, errors, DYN_TYPE_INFER);
        DynType promoted = value;
        if (value == DYN_TYPE_F32)
          promoted = DYN_TYPE_F64;
        else if (value == DYN_TYPE_I8 || value == DYN_TYPE_I16 ||
                 value == DYN_TYPE_U8 || value == DYN_TYPE_U16)
          promoted = DYN_TYPE_I32;
        if (promoted != value && value != DYN_TYPE_ERROR)
          a->items[arg_index].expression = sema_convert_expr(a, a->items[arg_index].expression, promoted);
        else if (value != DYN_TYPE_I32 && value != DYN_TYPE_U32 &&
                 value != DYN_TYPE_I64 && value != DYN_TYPE_U64 &&
                 value != DYN_TYPE_ISIZE && value != DYN_TYPE_USIZE &&
                 value != DYN_TYPE_F64 && !dyn_type_is_pointer(value) &&
                 value != DYN_TYPE_CSTR &&
                 value != DYN_TYPE_ERROR)
          sema_error_span(a->expressions[a->items[arg_index].expression].span, s, errors,
                     "C variadic argument requires integer, float, or pointer");
      }
    for (uint32_t i = 0; i < count; ++i) {
      DynType pt = a->fn_type_params[signature->param_start + i];
      DynAstPointer *pi = sema_pointer_info(a, pt);
      if (!pi || pi->is_const) continue;
      DynExprId iarg = a->items[item_start + i].expression;
      if (sema_type_invalidates_borrows(a, pi->pointee, 0))
        sema_check_iter_mutation(sema, a, s, iarg, call_span, errors);
      uint32_t mroot = sema_expr_root_local(a, iarg);
      if (mroot != UINT32_MAX) sema_invalidate_borrows(sema, mroot);
    }
    a->expressions[id].integer = function_type - DYN_TYPE_FN_BASE;
    return a->expressions[id].type = signature->return_type;
  }
  if (a->expressions[id].kind == DYN_EXPR_FUNCTION) {
    uint32_t fn = (uint32_t)a->expressions[id].integer;
    if ((a->expressions[id].type == DYN_TYPE_VOID || a->expressions[id].type == DYN_TYPE_INFER) &&
        fn < a->function_count) {
      if (!sema_c_abi_function(a, &a->functions[fn])) {
        sema_error_span(a->expressions[id].span, s, errors,
                   "type has no supported C ABI; use C-compatible storage or a pointer adapter");
        return a->expressions[id].type = DYN_TYPE_ERROR;
      }
      return a->expressions[id].type = reported_type(function_pointer_type(a, fn), a->expressions[id].span, s, errors);
    }
    return a->expressions[id].type;
  }
  if (a->expressions[id].kind == DYN_EXPR_TYPE) {
    sema_error_span(a->expressions[id].span, s, errors,
               "a type is not a value; only generic functions take type arguments");
    return DYN_TYPE_ERROR;
  }
  if (a->expressions[id].kind == DYN_EXPR_COMPTIME_MEMBER) {
    DynSpan mspan = a->expressions[id].span;
    const SemaComptimeVar *cv = sema_find_comptime_var(sema, mspan, s);
    if (!cv || (cv->kind != SEMA_CT_FIELD && cv->kind != SEMA_CT_VARIANT)) {
      sema_error_span(mspan, s, errors,
                      "#field / #variant requires a compile-time field or variant from '#for' or '#case'");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    bool is_call = a->expressions[id].boolean;
    if (cv->kind == SEMA_CT_FIELD) {
      if (a->expressions[id].left == DYN_NO_EXPR) {
        sema_error_span(mspan, s, errors, "cannot use a struct field in #variant(f); use #field(value, f)");
        return a->expressions[id].type = DYN_TYPE_ERROR;
      }
      DynSpan fname = a->fields[cv->member_index].name;
      bool prev_ov = sema_report.has_member_override;
      DynSpan prev_tgt = sema_report.member_target_span;
      DynSpan prev_ovr = sema_report.member_override_span;
      sema_report.has_member_override = true;
      sema_report.member_target_span = fname;
      sema_report.member_override_span = mspan;
      if (is_call) {
        DynExprId field_e = sema_push_expr(a, (DynAstExpr){
            .kind = DYN_EXPR_FIELD,
            .type = DYN_TYPE_INFER,
            .span = fname,
            .left = a->expressions[id].left,
            .right = DYN_NO_EXPR});
        if (field_e == DYN_NO_EXPR) {
          sema_report.has_member_override = prev_ov;
          sema_report.member_target_span = prev_tgt;
          sema_report.member_override_span = prev_ovr;
          return a->expressions[id].type = DYN_TYPE_ERROR;
        }
        a->expressions[id].kind = DYN_EXPR_INDIRECT_CALL;
        a->expressions[id].left = field_e;
        a->expressions[id].boolean = false;
        DynType rt = sema_check_expr(sema, a, id, s, errors, expected);
        a->expressions[field_e].span = mspan;
        a->expressions[id].span = mspan;
        sema_report.has_member_override = prev_ov;
        sema_report.member_target_span = prev_tgt;
        sema_report.member_override_span = prev_ovr;
        return rt;
      }
      a->expressions[id].kind = DYN_EXPR_FIELD;
      a->expressions[id].span = fname;
      a->expressions[id].boolean = false;
      DynType rt = sema_check_expr(sema, a, id, s, errors, expected);
      a->expressions[id].span = mspan;
      sema_report.has_member_override = prev_ov;
      sema_report.member_target_span = prev_tgt;
      sema_report.member_override_span = prev_ovr;
      return rt;
    } else {
      DynSpan vname = a->variants[cv->member_index].name;
      DynType target_enum = expected == DYN_TYPE_INFER && a->expressions[id].left == DYN_NO_EXPR
                                ? cv->owner_type
                                : expected;
      /* Compile-time `#variant(T, v)()` with zero args on a payload variant builds a
         fresh zero/default-initialized variant value (Rule 4), enabling
         generic decoders (`json.unmarshal`) and ABI hashers (`reload.abi_hash`)
         to construct and inspect any payload variant via `#case`. */
      if (is_call && a->expressions[id].item_count == 0 &&
          a->variants[cv->member_index].payload_type != DYN_TYPE_VOID) {
        DynType ptype = a->variants[cv->member_index].payload_type;
        if (sema_struct_has_defaults(a, ptype, 0)) {
          DynExprId fresh = sema_fresh_struct(a, ptype, mspan);
          if (fresh == DYN_NO_EXPR) return a->expressions[id].type = DYN_TYPE_ERROR;
          if (a->item_count == a->item_capacity) {
            SEMA_SERIAL_ONLY(return a->expressions[id].type = DYN_TYPE_ERROR);
            size_t nc = a->item_capacity ? a->item_capacity * 2 : 32;
            void *p = realloc(a->items, nc * sizeof(*a->items));
            if (!p) { a->allocation_failed = true; return a->expressions[id].type = DYN_TYPE_ERROR; }
            a->items = p; a->item_capacity = nc;
          }
          a->expressions[id].item_start = (uint32_t)a->item_count;
          a->expressions[id].item_count = 1;
          a->items[a->item_count++] = (DynAstItem){.expression = fresh};
        } else {
          a->expressions[id].kind = DYN_EXPR_ENUM;
          a->expressions[id].left = DYN_NO_EXPR;
          a->expressions[id].right = DYN_NO_EXPR;
          a->expressions[id].span = mspan;
          a->expressions[id].integer = cv->member_index;
          a->expressions[id].boolean = false;
          return a->expressions[id].type = cv->owner_type;
        }
      }
      bool prev_ov = sema_report.has_member_override;
      DynSpan prev_tgt = sema_report.member_target_span;
      DynSpan prev_ovr = sema_report.member_override_span;
      sema_report.has_member_override = true;
      sema_report.member_target_span = vname;
      sema_report.member_override_span = mspan;
      a->expressions[id].kind = DYN_EXPR_ENUM;
      a->expressions[id].span = vname;
      a->expressions[id].boolean = is_call;
      DynType rt = sema_check_expr(sema, a, id, s, errors, target_enum);
      a->expressions[id].span = mspan;
      sema_report.has_member_override = prev_ov;
      sema_report.member_target_span = prev_tgt;
      sema_report.member_override_span = prev_ovr;
      return rt;
    }
  }
  if (a->expressions[id].kind == DYN_EXPR_NAME) {
    const SemaComptimeVar *cv = sema_find_comptime_var(sema, a->expressions[id].span, s);
    if (cv) {
      DynSpan span = a->expressions[id].span;
      if (cv->kind == SEMA_CT_INT) {
        if (cv->is_signed && (int64_t)cv->int_value < 0) {
          uint64_t mag = (uint64_t)(-(int64_t)cv->int_value);
          DynExprId lit = sema_push_expr(a, (DynAstExpr){
              .kind = DYN_EXPR_INT, .type = cv->type, .integer = mag,
              .span = span, .left = DYN_NO_EXPR, .right = DYN_NO_EXPR});
          if (lit == DYN_NO_EXPR) return a->expressions[id].type = DYN_TYPE_ERROR;
          a->expressions[id] = (DynAstExpr){
              .kind = DYN_EXPR_UNARY, .op = DYN_OP_NEG, .type = cv->type,
              .span = span, .left = lit, .right = DYN_NO_EXPR};
          return cv->type;
        }
        a->expressions[id].kind = DYN_EXPR_INT;
        a->expressions[id].integer = cv->int_value;
        return a->expressions[id].type = cv->type;
      }
      if (cv->kind == SEMA_CT_EXPR) {
        DynExprId copy = copy_untyped(a, cv->expr_id);
        if (copy == DYN_NO_EXPR) {
          error_out_of_memory(span, s, errors);
          return a->expressions[id].type = DYN_TYPE_ERROR;
        }
        a->expressions[id] = a->expressions[copy];
        a->expressions[id].span = span;
        return sema_check_expr(sema, a, id, s, errors, expected != DYN_TYPE_INFER ? expected : cv->type);
      }
      DynExprId built = sema_materialize_type_member(a, s, span, cv, errors);
      if (built == DYN_NO_EXPR) return a->expressions[id].type = DYN_TYPE_ERROR;
      a->expressions[id] = a->expressions[built];
      a->expressions[id].span = span;
      return a->expressions[id].type;
    }
    uint32_t l = find_local(sema, a, a->expressions[id].span, s);
    if (l != UINT32_MAX) {
      if (a->locals[l].no_payload_binding) {
        DynSpan vn = a->variants[a->locals[l].no_payload_variant].name;
        DynSpan bn = a->locals[l].name;
        sema_error_format(a->expressions[id].span, s, errors,
                     "variant '%.*s' has no payload to bind to '%.*s'; handle '.%.*s' in its own arm or guard uses with '#if v.type_id != 0'",
                     (int)(vn.end_byte - vn.start_byte), s->text + vn.start_byte,
                     (int)(bn.end_byte - bn.start_byte), s->text + bn.start_byte,
                     (int)(vn.end_byte - vn.start_byte), s->text + vn.start_byte);
        return a->expressions[id].type = DYN_TYPE_ERROR;
      }
      a->locals[l].used = true;
      if (a->locals[l].has_untyped)
        return expand_untyped(sema, a, id, a->locals[l].untyped, s, errors, expected, false, l);
      for (uint32_t bi = 0; bi < sema->borrow_count; ++bi) {
        if (sema->borrows[bi].borrow_local == l && sema->borrows[bi].invalidated) {
          sema_error_span(a->expressions[id].span, s, errors,
                     sema->borrows[bi].is_enum
                         ? "borrowed reference cannot be used after its enum was modified"
                         : "borrowed reference cannot be used after its container was modified");
          break;
        }
      }
      a->expressions[id].integer = l;
      return a->expressions[id].type = a->locals[l].type;
    }
    uint32_t global = sema_find_global_name(sema, a, a->expressions[id].span, s);
    if (global != UINT32_MAX && a->globals[global].has_untyped)
      return expand_untyped(sema, a, id, a->globals[global].untyped, s, errors, expected, true, global);
    if (global != UINT32_MAX) {
      a->expressions[id].kind = DYN_EXPR_GLOBAL;
      a->expressions[id].integer = global;
      return a->expressions[id].type = a->globals[global].type;
    }
    uint32_t fn = sema_find_function(sema, a, a->expressions[id].span, s);
    if (fn != UINT32_MAX) {
      /* A function named without a call is its code pointer, spelled fn(...) R. */
      if (a->functions[fn].is_generic) {
        /* A generic function used where a function type is expected takes
           its type arguments from that type: f: fn(u32) u32 = doubled. */
        uint32_t generic = a->functions[fn].generic;
        DynAstGeneric g = a->generics[generic];
        if (g.variadic) {
          sema_error_span(a->expressions[id].span, s, errors,
                     "native variadic function pointers are not supported");
          return a->expressions[id].type = DYN_TYPE_ERROR;
        }
        /* A function value's type is a pointer to its signature. */
        DynAstPointer *pointer = sema_pointer_info(a, expected);
        DynAstFnType *want = fn_type_info(a, pointer ? pointer->pointee : expected);
        DynType args[DYN_MAX_TYPE_PARAMS];
        for (uint32_t k = 0; k < DYN_MAX_TYPE_PARAMS; ++k) args[k] = DYN_TYPE_INFER;
        bool bound = want && !want->variadic && want->param_count == g.param_count;
        uint32_t conflict = 0;
        for (uint32_t i = 0; bound && i < g.param_count; ++i) {
          DynAstGenericParam p = a->generic_params[g.param_start + i];
          bound = !p.is_type && bind_pattern(a, p.pattern, a->fn_type_params[want->param_start + i], args, &conflict);
        }
        if (bound) bound = bind_pattern(a, g.return_pattern, want->return_type, args, &conflict);
        if (bound) apply_generic_defaults(a, &g, args);
        for (uint32_t k = 0; bound && k < g.type_param_count; ++k)
          bound = args[k] != DYN_TYPE_INFER && args[k] != DYN_TYPE_ERROR;
        if (!bound) {
          sema_error_span(a->expressions[id].span, s, errors,
                     want ? "this generic function does not match the expected function type"
                          : "a generic function used as a value needs a function type to take its types from, as in f: fn(u32) u32 = name");
          return a->expressions[id].type = DYN_TYPE_ERROR;
        }
        return generic_function_value(sema, a, id, generic, args, a->expressions[id].span, s, errors);
      }
      if (a->functions[fn].variadic && !a->functions[fn].foreign) {
        sema_error_span(a->expressions[id].span, s, errors,
                   "native variadic function pointers are not supported");
        return a->expressions[id].type = DYN_TYPE_ERROR;
      }
      if (!sema_c_abi_function(a, &a->functions[fn])) {
        sema_error_span(a->expressions[id].span, s, errors,
                   "type has no supported C ABI; use C-compatible storage or a pointer adapter");
        return a->expressions[id].type = DYN_TYPE_ERROR;
      }
      a->expressions[id].kind = DYN_EXPR_FUNCTION;
      a->expressions[id].integer = fn;
      return a->expressions[id].type = reported_type(function_pointer_type(a, fn), a->expressions[id].span, s, errors);
    }
    char message[256];
    DynSpan name = a->expressions[id].span;
    if (sema->current_function < a->function_count && a->functions[sema->current_function].is_anon) {
      uint32_t cur_fn = sema->current_function;
      DynSpan cur_span = a->functions[cur_fn].span;
      bool captured = false;
      for (uint32_t enc_p1 = a->functions[cur_fn].enclosing_fn_plus1; enc_p1 > 0 && !captured; ) {
        uint32_t enc = enc_p1 - 1;
        if (enc >= a->function_count) break;
        const DynAstFn *ef = &a->functions[enc];
        for (uint32_t pi = 0; pi < ef->param_count; ++pi) {
          if (dyn_span_text_equal(a->params[ef->param_start + pi].name, name, s)) {
            captured = true;
            break;
          }
        }
        if (!captured) {
          for (uint32_t li = 0; li < ef->local_count; ++li) {
            DynSpan ln = a->locals[ef->local_start + li].name;
            if (ln.start_byte < cur_span.start_byte && dyn_span_text_equal(ln, name, s)) {
              captured = true;
              break;
            }
          }
        }
        if (!captured && ef->local_count == 0) {
          for (size_t si = 0; si < a->statement_count; ++si) {
            const DynAstStmt *st = &a->statements[si];
            if (st->kind == DYN_STMT_LOCAL &&
                st->span.start_byte >= ef->span.start_byte &&
                st->span.end_byte <= cur_span.start_byte &&
                dyn_span_text_equal(st->name, name, s)) {
              captured = true;
              break;
            }
          }
        }
        enc_p1 = ef->is_anon ? ef->enclosing_fn_plus1 : 0;
      }
      if (captured) {
        sema_error_format(name, s, errors,
                     "function literal cannot capture enclosing local '%.*s'; pass context explicitly via a pointer parameter",
                     (int)(name.end_byte - name.start_byte), s->text + name.start_byte);
        return a->expressions[id].type = DYN_TYPE_ERROR;
      }
    }
    const char *literal = foreign_literal(s->text + name.start_byte, name.end_byte - name.start_byte);
    if (literal) {
      /* True, None, nullptr and the like: one Dyn spelling each. */
      int nlen = (int)(name.end_byte - name.start_byte);
      dyn_diagnostic_fix(s, name.start_byte, name.start_byte, name.end_byte, literal, true);
      if (!strcmp(literal, "nil"))
        sema_error_format(name, s, errors, "unknown name '%.*s'; Dyn writes 'nil' for null pointers", nlen,
                     s->text + name.start_byte);
      else
        sema_error_format(name, s, errors, "unknown name '%.*s'; did you mean '%s'?", nlen, s->text + name.start_byte,
                     literal);
    } else if (suggest_name(sema, a, name, s, false, message, sizeof(message)))
      sema_error_span(name, s, errors, message);
    else {
      size_t nlen = name.end_byte - name.start_byte;
      {
        bool hinted = false;
        size_t after = name.end_byte;
        while (after < s->length && (s->text[after] == ' ' || s->text[after] == '\t')) ++after;
        if (nlen > 0 && nlen < 64 && after < s->length && s->text[after] == '.') {
          size_t ms = after + 1;
          while (ms < s->length && (s->text[ms] == ' ' || s->text[ms] == '\t')) ++ms;
          size_t me = ms;
          while (me < s->length && (isalnum((unsigned char)s->text[me]) || s->text[me] == '_')) ++me;
          size_t mlen = me - ms;
          if (mlen > 0 && mlen < 64) {
            char mod[64], member[64];
            memcpy(mod, s->text + name.start_byte, nlen); mod[nlen] = 0;
            memcpy(member, s->text + ms, mlen); member[mlen] = 0;
            DynModuleSuggestions sug;
            if (dyn_sdk_suggest_modules(mod, member, &sug) > 0) {
              if (sug.count == 1) {
                dyn_diagnostic_fix_insert_use(s, name.start_byte, sug.paths[0], true);
                sema_error_format(name, s, errors, "unknown name '%s'; add use \"%s\"", mod, sug.paths[0]);
              } else if (sug.count == 2) {
                sema_error_format(name, s, errors, "unknown name '%s'; did you mean use \"%s\" or use \"%s\"?",
                             mod, sug.paths[0], sug.paths[1]);
              } else {
                sema_error_format(name, s, errors,
                             "unknown name '%s'; did you mean use \"%s\", use \"%s\", or use \"%s\"?",
                             mod, sug.paths[0], sug.paths[1], sug.paths[2]);
              }
              hinted = true;
            }
          }
        }
        if (!hinted)
          sema_error_format(name, s, errors, "unknown name '%.*s'", (int)nlen,
                       s->text + name.start_byte);
      }
    }
    return a->expressions[id].type = DYN_TYPE_ERROR;
  }
  if (a->expressions[id].kind == DYN_EXPR_ARRAY) {
    DynAstArray *want = array_info(a, expected);
    DynAstSlice *want_slice = slice_info(a, expected);
    bool want_simd = dyn_type_is_simd(expected);
    if (!a->expressions[id].item_count && want_slice) {
      /* Empty [] where a slice type is expected produces an empty {nil, 0} slice. */
      a->expressions[id].kind = DYN_EXPR_NIL;
      a->expressions[id].integer = 0;
      return a->expressions[id].type = expected;
    }
    if (!a->expressions[id].item_count && !want && !want_simd) {
      sema_error_span(a->expressions[id].span, s, errors,
                 "empty array literal requires expected array or slice type");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    if (want && a->expressions[id].item_count > want->length) {
      sema_error_span(a->expressions[id].span, s, errors, "array literal has too many elements");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    if (want_simd && a->expressions[id].item_count > dyn_simd_lanes(expected)) {
      sema_error_span(a->expressions[id].span, s, errors, "vector literal has too many elements");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    bool coerce_slice = want_slice && want_slice->is_const;
    DynType element = want ? want->element
                      : coerce_slice ? want_slice->element
                      : want_simd ? dyn_simd_elem(expected)
                                  : DYN_TYPE_INFER;
    uint32_t item_start = a->expressions[id].item_start;
    uint32_t item_count = a->expressions[id].item_count;
    if (element == DYN_TYPE_INFER && item_count > 1) {
      /* Two-pass element inference so [0, x_u64], [nil, p], [.A, E.B], [mut_s, "hi"] are order-independent. */
      uint32_t first_concrete = UINT32_MAX;
      for (uint32_t i = 0; i < item_count; ++i) {
        DynExprId ei = a->items[item_start + i].expression;
        DynAstExpr *ee = &a->expressions[ei];
        bool needs_ctx = ee->kind == DYN_EXPR_NIL ||
                         (ee->kind == DYN_EXPR_STRING && !ee->boolean) ||
                         (ee->kind == DYN_EXPR_ENUM && ee->left == DYN_NO_EXPR) ||
                         (ee->kind == DYN_EXPR_STRUCT && ee->boolean) ||
                         untyped_numeric_literal(sema, a, ei, s);
        if (!needs_ctx) { first_concrete = i; break; }
      }
      if (first_concrete != UINT32_MAX && first_concrete != 0) {
        DynType probe = sema_check_expr(sema, a, a->items[item_start + first_concrete].expression, s, errors, DYN_TYPE_INFER);
        if (probe != DYN_TYPE_ERROR) element = probe;
      }
    }
    for (uint32_t i = 0; i < item_count; ++i) {
      uint32_t item_index = item_start + i;
      DynType value = sema_check_expr(sema, a, a->items[item_index].expression, s, errors, element);
      if (!is_const_slice_borrow(a, a->items[item_index].expression, element))
        check_nocopy_value(a, a->items[item_index].expression, s, errors);
      if (element == DYN_TYPE_INFER)
        element = value;
      else if (value != element && value != DYN_TYPE_ERROR) {
        if (can_convert(sema, a, value, element)) {
          a->items[item_index].expression = sema_convert_expr(a, a->items[item_index].expression, element);
        } else if (!want && !coerce_slice && !want_simd && can_convert(sema, a, element, value)) {
          /* Widen earlier elements when a later element has a strictly wider compatible type (e.g. [a_u8, b_u32]). */
          element = value;
          for (uint32_t k = 0; k < i; ++k) {
            uint32_t ki = item_start + k;
            if (a->expressions[a->items[ki].expression].type != element)
              a->items[ki].expression = sema_convert_expr(a, a->items[ki].expression, element);
          }
        } else {
          sema_error_span(a->expressions[a->items[item_index].expression].span, s, errors,
                     "array element type mismatch");
        }
      }
    }
    if (coerce_slice) {
      DynType array_type = sema_intern_array(a, element, item_count);
      if (array_type == DYN_TYPE_ERROR || !sema_reserve_expr(a)) {
        if (a->allocation_failed) error_out_of_memory(a->expressions[id].span, s, errors);
        return a->expressions[id].type = DYN_TYPE_ERROR;
      }
      DynExprId inner = (DynExprId)a->expression_count++;
      a->expressions[inner] = a->expressions[id];
      a->expressions[inner].type = array_type;
      a->expressions[id] = (DynAstExpr){
          .kind = DYN_EXPR_SLICE,
          .span = a->expressions[inner].span,
          .type = expected,
          .left = inner,
          .right = DYN_NO_EXPR,
          .integer = DYN_NO_EXPR,
      };
      return expected;
    }
    return a->expressions[id].type =
               (want || want_simd) ? expected : sema_intern_array(a, element, item_count);
  }
  if (a->expressions[id].kind == DYN_EXPR_INDEX) {
    DynType base = sema_check_expr(sema, a, a->expressions[id].left, s, errors, DYN_TYPE_INFER);
    DynAstPointer *bpi = sema_pointer_info(a, base);
    DynAstStruct *mp = sema_map_info(a, base);
    if (!mp && bpi) mp = sema_map_info(a, bpi->pointee);
    if (mp) {
      sema_error_span(a->expressions[id].span, s, errors,
                      "maps are not indexable with []; use #get(&m, key) to look up or #set(&m, key, value) to insert");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    a->expressions[id].boolean = false;
    DynType index = sema_check_expr(sema, a, a->expressions[id].right, s, errors, DYN_TYPE_USIZE);
    DynExprId idx_op = index_operand(sema, a, a->expressions[id].right, index,
                                     a->expressions[id].span, s, errors, "array index");
    a->expressions[id].right = idx_op;
    DynAstArray *ar = array_info(a, base);
    DynAstSlice *sl = slice_info(a, base);
    DynAstStruct *da = sema_dyn_array_info(a, base);
    if (!da && bpi) da = sema_dyn_array_info(a, bpi->pointee);
    if (!ar && !sl && !da && !dyn_type_is_simd(base) && base != DYN_TYPE_STRING) {
      if (dyn_type_is_pointer(base))
        sema_error_span(a->expressions[id].span, s, errors,
                   "a pointer is not indexable: make a slice with #slice(pointer, count) and index it");
      else
        sema_error_span(a->expressions[id].span, s, errors, "indexing requires array, slice, [..]T, str, or vector");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    if (sl && a->expressions[id].left < a->expression_count &&
        a->expressions[a->expressions[id].left].boolean_reflection &&
        a->expressions[a->expressions[id].left].kind == DYN_EXPR_SLICE &&
        a->expressions[a->expressions[id].left].right == DYN_NO_EXPR &&
        (DynExprId)a->expressions[a->expressions[id].left].integer == DYN_NO_EXPR) {
      DynExprId arr_id = a->expressions[a->expressions[id].left].left;
      ConstantInt ci = constant_int_at(a, a->expressions[id].right, 8);
      if (arr_id < a->expression_count && a->expressions[arr_id].kind == DYN_EXPR_ARRAY &&
          ci.valid && !ci.overflow && ci.value >= 0 &&
          (uint64_t)ci.value < a->expressions[arr_id].item_count) {
        DynExprId elem_id = a->items[a->expressions[arr_id].item_start + (uint32_t)ci.value].expression;
        DynSpan sp = a->expressions[id].span;
        DynAstExpr elem = a->expressions[elem_id];
        elem.span = sp;
        if (elem.kind == DYN_EXPR_STRUCT) elem.boolean_reflection = true;
        a->expressions[id] = elem;
        return a->expressions[id].type;
      }
    }
    return a->expressions[id].type = da ? da->elem_type : ar ? ar->element : sl ? sl->element : base == DYN_TYPE_STRING ? DYN_TYPE_U8 : dyn_simd_elem(base);
  }
  if (a->expressions[id].kind == DYN_EXPR_SLICE) {
    DynType base = sema_check_expr(sema, a, a->expressions[id].left, s, errors, DYN_TYPE_INFER);
    DynAstArray *ar = array_info(a, base);
    DynAstSlice *sl = slice_info(a, base);
    DynAstPointer *pointer = sema_pointer_info(a, base);
    DynAstStruct *da = sema_dyn_array_info(a, base);
    bool da_const = false;
    if (!da && pointer && sema_dyn_array_info(a, pointer->pointee)) {
      da = sema_dyn_array_info(a, pointer->pointee);
      da_const = pointer->is_const;
      pointer = NULL;
    }
    bool is_str = base == DYN_TYPE_STRING;
    if (!ar && !sl && !da && !pointer && !is_str) {
      sema_error_span(a->expressions[id].span, s, errors,
                 "slicing requires array, slice, [..]T, str, or pointer range");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    if (pointer && a->expressions[id].boolean) {
      sema_vet_note(s, a->expressions[id].span, true,
                    "raw: #slice");
      if (!dyn_source_span_is_raw(s, a->expressions[id].span.start_byte, a->expressions[id].span.end_byte))
        sema_error_span(a->expressions[id].span, s, errors,
                        "#slice requires `#raw` at the top of this file");
    }
    if (pointer && !a->expressions[id].boolean) {
      sema_error_span(a->expressions[id].span, s, errors,
                 "slice a pointer with #slice(pointer, count)");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    if (!pointer && a->expressions[id].boolean) {
      sema_error_span(a->expressions[id].span, s, errors, "#slice requires a pointer");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    if (pointer && !sema_type_layout(sema, a, pointer->pointee, false)) {
      sema_error_span(a->expressions[id].span, s, errors, "cannot slice pointer to unsized type");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    DynType element = da ? da->elem_type : ar ? ar->element : sl ? sl->element : is_str ? DYN_TYPE_U8 : pointer->pointee;
    bool element_const = da ? (da_const || sema_lvalue_const(a, a->expressions[id].left))
                            : sl ? sl->is_const : pointer ? pointer->is_const : is_str ? true : sema_lvalue_const(a, a->expressions[id].left);
    if (a->expressions[id].right != DYN_NO_EXPR) {
      DynType t = sema_check_expr(sema, a, a->expressions[id].right, s, errors, DYN_TYPE_USIZE);
      DynExprId bnd = index_operand(sema, a, a->expressions[id].right, t,
                                    a->expressions[id].span, s, errors, "slice bound");
      a->expressions[id].right = bnd;
    }
    if (a->expressions[id].integer != DYN_NO_EXPR) {
      DynType t =
          sema_check_expr(sema, a, (DynExprId)a->expressions[id].integer, s, errors, DYN_TYPE_USIZE);
      DynExprId bnd = index_operand(sema, a, (DynExprId)a->expressions[id].integer, t,
                                    a->expressions[id].span, s, errors, "slice bound");
      a->expressions[id].integer = bnd;
    }
    if (ar && element_const && a->expressions[id].left < a->expression_count &&
        a->expressions[a->expressions[id].left].kind == DYN_EXPR_NAME) {
      uint32_t lid = (uint32_t)a->expressions[a->expressions[id].left].integer;
      if (lid < a->local_count && a->locals[lid].is_const && a->locals[lid].has_const_init) {
        DynExprId ci = a->locals[lid].const_init;
        if (ci < a->expression_count && a->expressions[ci].kind == DYN_EXPR_ARRAY &&
            compile_time_expr(a, ci, s, NULL)) {
          DynExprId copied = copy_untyped(a, ci);
          if (copied != DYN_NO_EXPR) a->expressions[id].left = copied;
        }
      }
    }
    return a->expressions[id].type = is_str ? DYN_TYPE_STRING : sema_intern_slice(a, element, element_const);
  }
  if (a->expressions[id].kind == DYN_EXPR_LEN) {
    DynType base = sema_check_expr(sema, a, a->expressions[id].left, s, errors, DYN_TYPE_INFER);
    if (!dyn_type_is_array(base) && !dyn_type_is_slice(base) && !dyn_type_is_simd(base) && base != DYN_TYPE_STRING) {
      sema_error_span(a->expressions[id].span, s, errors, "#len requires array, slice, str, or vector");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    return a->expressions[id].type = DYN_TYPE_USIZE;
  }
  if (a->expressions[id].kind == DYN_EXPR_METAOF || a->expressions[id].kind == DYN_EXPR_HAS_META) {
    bool is_query = a->expressions[id].kind == DYN_EXPR_HAS_META;
    DynSpan span = a->expressions[id].span;
    DynType want = (DynType)a->expressions[id].type_arg_count;
    uint32_t alias_id = a->expressions[id].boolean && a->expressions[id].item_start
                            ? a->expressions[id].item_start - 1
                            : UINT32_MAX;
    uint32_t mid = UINT32_MAX;
    DynType subject = DYN_TYPE_ERROR;
    const SemaComptimeVar *member_cv = NULL;
    if (!a->expressions[id].boolean && a->expressions[id].left != DYN_NO_EXPR &&
        a->expressions[a->expressions[id].left].kind == DYN_EXPR_NAME) {
      const SemaComptimeVar *cv = sema_find_comptime_var(sema, a->expressions[a->expressions[id].left].span, s);
      if (cv && (cv->kind == SEMA_CT_FIELD || cv->kind == SEMA_CT_VARIANT))
        member_cv = cv;
    }
    if (want == DYN_TYPE_ERROR)
      return a->expressions[id].type = DYN_TYPE_ERROR;
    want = sema_underlying_type(a, want);
    if (member_cv) {
      mid = sema_find_member_meta(sema, a, member_cv, want, s, errors);
      subject = member_cv->owner_type;
    } else {
      if (a->expressions[id].boolean)
        subject = (DynType)a->expressions[id].integer;
      else
        subject = sema_check_expr(sema, a, a->expressions[id].left, s, errors, DYN_TYPE_INFER);
      if (subject == DYN_TYPE_ERROR)
        return a->expressions[id].type = DYN_TYPE_ERROR;
      subject = sema_underlying_type(a, subject);
      if (alias_id != UINT32_MAX && alias_id < a->alias_count) {
        DynAstAlias *al = &a->aliases[alias_id];
        if (al->meta_count && !al->metas_checked) {
          bool done = false;
          sema_ensure_metas_checked(sema, a, al->meta_start, al->meta_count, &done, s, errors);
          al->metas_checked = true;
        }
        for (uint32_t i = 0; i < al->meta_count; ++i)
          if (sema_underlying_type(a, a->metas[al->meta_start + i].type) == want) {
            mid = al->meta_start + i;
            break;
          }
      }
      if (mid == UINT32_MAX)
        mid = sema_find_type_meta(sema, a, subject, want, s, errors);
    }
    if (is_query) {
      a->expressions[id] = (DynAstExpr){
          .kind = DYN_EXPR_BOOL,
          .type = DYN_TYPE_BOOL,
          .boolean = mid != UINT32_MAX,
          .boolean_reflection = true,
          .span = span,
          .left = DYN_NO_EXPR,
          .right = DYN_NO_EXPR};
      return DYN_TYPE_BOOL;
    }
    if (mid == UINT32_MAX) {
      char sname[256], mname[256];
      if (member_cv) {
        DynSpan mn = member_cv->kind == SEMA_CT_FIELD ? a->fields[member_cv->member_index].name
                                                      : a->variants[member_cv->member_index].name;
        snprintf(sname, sizeof(sname), "%.*s", (int)(mn.end_byte - mn.start_byte), s->text + mn.start_byte);
      } else if (alias_id != UINT32_MAX && alias_id < a->alias_count) {
        DynSpan an = a->aliases[alias_id].name;
        snprintf(sname, sizeof(sname), "%.*s", (int)(an.end_byte - an.start_byte), s->text + an.start_byte);
      } else {
        sema_display_type_name(a, subject, s, sname, sizeof(sname));
      }
      sema_display_type_name(a, want, s, mname, sizeof(mname));
      if (!member_cv && sema_find_type_meta(sema, a, want, subject, s, errors) != UINT32_MAX) {
        sema_error_format(span, s, errors, "'%s' has no #meta(%s); did you mean `#metaof(%s, %s)`?",
                     sname, mname, mname, sname);
      } else {
        sema_error_format(span, s, errors, "'%s' has no #meta(%s)", sname, mname);
      }
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    DynExprId copy = copy_untyped(a, a->metas[mid].value);
    if (copy == DYN_NO_EXPR) {
      error_out_of_memory(span, s, errors);
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    a->expressions[id] = a->expressions[copy];
    a->expressions[id].span = span;
    if (a->expressions[id].kind == DYN_EXPR_STRUCT)
      a->expressions[id].boolean_reflection = true;
    return a->expressions[id].type = want;
  }
  if (a->expressions[id].kind == DYN_EXPR_TYPEOF) {
    DynType operand;
    uint32_t reflected_fn = UINT32_MAX;
    if (a->expressions[id].boolean)
      operand = (DynType)a->expressions[id].integer;
    else {
      DynAstExpr *source = &a->expressions[a->expressions[id].left];
      reflected_fn = source->kind == DYN_EXPR_NAME
                         ? sema_find_function(sema, a, source->span, s)
                         : UINT32_MAX;
      operand = reflected_fn == UINT32_MAX
                    ? sema_check_expr(sema, a, a->expressions[id].left, s, errors, DYN_TYPE_INFER)
                    : reported_type(function_signature_type(a, reflected_fn), source->span, s, errors);
    }
    if (!a->expressions[id].boolean && operand == DYN_TYPE_ANY) {
      /* The boxed value's TypeInfo, looked up at run time in the table the
         compiler fills in after checking the program. */
      uint32_t lookup = sema_prelude_function(a, s, "dyn_builtin_type_of");
      if (lookup == UINT32_MAX || !reserve_reflection_items(a, 1)) {
        sema_error_span(a->expressions[id].span, s, errors, "#typeof of an any needs the compiler prelude");
        return a->expressions[id].type = DYN_TYPE_ERROR;
      }
      uint32_t item = (uint32_t)a->item_count++;
      a->items[item] = (DynAstItem){.expression = a->expressions[id].left};
      a->expressions[id].kind = DYN_EXPR_CALL;
      a->expressions[id].integer = lookup;
      a->expressions[id].left = a->expressions[id].right = DYN_NO_EXPR;
      a->expressions[id].item_start = item;
      a->expressions[id].item_count = 1;
      return a->expressions[id].type = a->functions[lookup].return_type;
    }
    DynExprId built = reflection_info(sema, a, operand, reflected_fn, a->expressions[id].span, s, errors);
    if (built == DYN_NO_EXPR) return a->expressions[id].type = DYN_TYPE_ERROR;
    a->expressions[id] = a->expressions[built];
    return a->expressions[id].type;
  }
  if (a->expressions[id].kind == DYN_EXPR_CAST) {
    DynType target = (DynType)a->expressions[id].integer;
    /* #cast(u32, 0x80000000): an integer literal that fits the target takes
       it, rather than the default i32 it may not fit. */
    DynExprId operand = a->expressions[id].left;
    DynType literal_type = dyn_type_is_simd(target) ? dyn_simd_elem(target) : DYN_TYPE_INFER;
    if (operand != DYN_NO_EXPR && sema_integer(sema, target)) {
      const DynAstExpr *oe = &a->expressions[operand];
      if (oe->kind == DYN_EXPR_INT && literal_fits(sema, oe->integer, target))
        literal_type = target;
      else if (oe->kind == DYN_EXPR_INT128 && (target == DYN_TYPE_U128 || target == DYN_TYPE_I128))
        literal_type = target;
      else if (oe->kind == DYN_EXPR_UNARY && oe->op == DYN_OP_NEG &&
               a->expressions[oe->left].kind == DYN_EXPR_INT && signed_int(sema, target)) {
        unsigned w = bits(sema, target);
        if (w == 128) literal_type = target;
        else {
          uint64_t lim = w == 64 ? (UINT64_C(1) << 63) : (UINT64_C(1) << (w - 1));
          if (a->expressions[oe->left].integer <= lim) literal_type = target;
        }
      } else if (oe->kind == DYN_EXPR_UNARY && oe->op == DYN_OP_NEG &&
                 a->expressions[oe->left].kind == DYN_EXPR_INT128 && target == DYN_TYPE_I128) {
        literal_type = target;
      } else if (sema_is_untyped_const(sema, a, operand, s)) {
        literal_type = target;
      }
    }
    if (operand != DYN_NO_EXPR && a->expressions[operand].kind == DYN_EXPR_STRING &&
        !a->expressions[operand].boolean) {
      DynAstSlice *tsl = slice_info(a, target);
      if (target == DYN_TYPE_STRING || target == DYN_TYPE_CSTR ||
          (tsl && tsl->element == DYN_TYPE_U8 && tsl->is_const))
        literal_type = target;
    }
    DynType source = sema_check_expr(sema, a, operand, s, errors, literal_type);
    if (source == DYN_TYPE_ERROR)
      return a->expressions[id].type = DYN_TYPE_ERROR;
    bool source_ptr = dyn_type_is_pointer(source) || source == DYN_TYPE_RAWPTR || source == DYN_TYPE_CSTR;
    bool target_ptr = dyn_type_is_pointer(target) || target == DYN_TYPE_RAWPTR || target == DYN_TYPE_CSTR;
    DynAstSlice *src_sl = slice_info(a, source);
    DynAstSlice *dst_sl = slice_info(a, target);
    bool str_bytes_cast = (source == DYN_TYPE_STRING && dst_sl && dst_sl->element == DYN_TYPE_U8 && dst_sl->is_const) ||
                          (target == DYN_TYPE_STRING && src_sl && src_sl->element == DYN_TYPE_U8);
    /* A plain enum casts to its tag. An integer becomes an enum only through
       enums.from_int, which fails for unknown tags. */
    bool source_tag = dyn_type_is_enum(source) &&
                      !a->enums[source - DYN_TYPE_ENUM_BASE].has_payload;
    bool target_tag = dyn_type_is_enum(target) &&
                      !a->enums[target - DYN_TYPE_ENUM_BASE].has_payload;
    bool simd_splat = dyn_type_is_simd(target) && numeric(sema, source);
    bool valid = (numeric(sema, source) && numeric(sema, target)) ||
                 simd_splat ||
                 str_bytes_cast ||
                 (source_ptr && target_ptr) ||
                 (source_ptr && sema_integer(sema, target)) ||
                 (sema_integer(sema, source) && target_ptr) || source == target ||
                 (source_tag && sema_integer(sema, target));
    if (simd_splat && source != dyn_simd_elem(target)) {
      DynExprId inner = sema_typed_cast(a, a->expressions[id].left, dyn_simd_elem(target), a->expressions[id].span);
      if (inner == DYN_NO_EXPR) return a->expressions[id].type = DYN_TYPE_ERROR;
      a->expressions[id].left = inner;
    }
    if (!valid && sema_integer(sema, source) && target_tag) {
      char to[128];
      type_name_into(a, target, s, to, sizeof(to));
      sema_error_format(a->expressions[id].span, s, errors,
                   "#cast cannot make an enum from an integer; use enums.from_int<%s>(value) from \"core/enums\"",
                   to);
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    if (!valid) {
      char from[128], to[128], message[320];
      type_name_into(a, source, s, from, sizeof(from));
      type_name_into(a, target, s, to, sizeof(to));
      snprintf(message, sizeof(message), "cannot cast %s to %s", from, to);
      sema_error_span(a->expressions[id].span, s, errors, message);
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    if (target_ptr) {
      bool safe_ptr_widening = (source == target) ||
          (target == DYN_TYPE_RAWPTR && dyn_type_is_pointer(source) &&
           !a->pointers[source - DYN_TYPE_POINTER_BASE].is_const) ||
          (dyn_type_is_pointer(source) && dyn_type_is_pointer(target) &&
           a->pointers[target - DYN_TYPE_POINTER_BASE].is_const &&
           a->pointers[target - DYN_TYPE_POINTER_BASE].pointee ==
           a->pointers[source - DYN_TYPE_POINTER_BASE].pointee);
      if (!safe_ptr_widening &&
          !dyn_source_span_is_raw(s, a->expressions[id].span.start_byte, a->expressions[id].span.end_byte))
        sema_error_span(a->expressions[id].span, s, errors,
                        "pointer #cast requires `#raw` at the top of this file");
    }
    return a->expressions[id].type = target;
  }
  if (a->expressions[id].kind == DYN_EXPR_BITCAST) {
    DynType source = sema_check_expr(sema, a, a->expressions[id].left, s, errors, DYN_TYPE_INFER),
            target = (DynType)a->expressions[id].integer;
    if (source == DYN_TYPE_ERROR) return a->expressions[id].type = DYN_TYPE_ERROR;
    if (dyn_type_is_pointer(source) || dyn_type_is_pointer(target) ||
        source == DYN_TYPE_RAWPTR || target == DYN_TYPE_RAWPTR ||
        source == DYN_TYPE_CSTR || target == DYN_TYPE_CSTR) {
      sema_error_span(a->expressions[id].span, s, errors,
                 "#bitcast takes numbers only; convert pointers with #cast");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    bool scalar = (numeric(sema, source) && numeric(sema, target)) ||
                  ((dyn_type_is_simd(source) || dyn_type_is_simd(target)) &&
                   (numeric(sema, source) || dyn_type_is_simd(source) || dyn_type_is_array(source)) &&
                   (numeric(sema, target) || dyn_type_is_simd(target) || dyn_type_is_array(target)));
    uint64_t from = sema_type_layout(sema, a, source, false),
             to = sema_type_layout(sema, a, target, false);
    if (!scalar || !from || from != to) {
      sema_error_span(a->expressions[id].span, s, errors,
                 "#bitcast requires numbers of the same size");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    return a->expressions[id].type = target;
  }
  if (a->expressions[id].kind == DYN_EXPR_ASM_RESULT) {
    /* The assignment that writes an #asm output: the place's type. */
    return a->expressions[id].type = expected == DYN_TYPE_INFER ? DYN_TYPE_ERROR : expected;
  }
  if (a->expressions[id].kind == DYN_EXPR_ASM) return sema_check_asm(sema, a, id, s, errors);
  if (a->expressions[id].kind == DYN_EXPR_CONVERT)
    return a->expressions[id].type;
  if (a->expressions[id].kind == DYN_EXPR_NIL) {
    if (!dyn_type_is_pointer(expected) && expected != DYN_TYPE_RAWPTR && expected != DYN_TYPE_CSTR) {
      if (expected != DYN_TYPE_ERROR)
        sema_error_span(a->expressions[id].span, s, errors, "nil requires expected pointer type");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    return a->expressions[id].type = expected;
  }
  if (a->expressions[id].kind == DYN_EXPR_STRUCT) {
    DynType named = a->expressions[id].type;
    uint32_t sid = dyn_type_is_struct(named) ? named - DYN_TYPE_STRUCT_BASE
                   : a->expressions[id].boolean && dyn_type_is_struct(expected)
                       ? expected - DYN_TYPE_STRUCT_BASE
                       : sema_find_struct(a, a->expressions[id].span, s);
    if (named != DYN_TYPE_INFER && named != DYN_TYPE_ERROR && !dyn_type_is_struct(named)) {
      char name[256];
      sema_display_type_name(a, named, s, name, sizeof(name));
      sema_error_format(a->expressions[id].span, s, errors, "a literal needs a struct type, but this is %s", name);
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    if (sid == UINT32_MAX || sid >= a->struct_count) {
      sema_error_span(a->expressions[id].span, s, errors,
                 a->expressions[id].boolean
                     ? "inferred struct literal requires expected struct type"
                     : "unknown struct type");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    a->expressions[id].integer = sid;
    a->expressions[id].type = DYN_TYPE_STRUCT_BASE + sid;
    if (s->context.fix_pass && !a->expressions[id].boolean && expected == DYN_TYPE_STRUCT_BASE + sid)
      struct_shorthand_fix(a->expressions[id].span, s);
    if (sema_struct_has_defaults(a, DYN_TYPE_STRUCT_BASE + sid, 0)) {
      /* Omitted fields take their defaults; omitted struct fields their own. */
      DynAstStruct *model = &a->structs[sid];
      uint32_t given = a->expressions[id].item_count, extra = 0;
      for (uint32_t f = 0; f < model->field_count; ++f) {
        DynAstField *field = &a->fields[model->field_start + f];
        bool named = false;
        for (uint32_t i = 0; i < given && !named; ++i)
          named = dyn_span_text_equal(a->items[a->expressions[id].item_start + i].name, field->name, s);
        if (!named && (field->has_default || sema_struct_has_defaults(a, field->type, 0))) ++extra;
      }
      if (extra && reserve_reflection_items(a, given + extra)) {
        uint32_t start = (uint32_t)a->item_count;
        a->item_count += given + extra;
        for (uint32_t i = 0; i < given; ++i)
          a->items[start + i] = a->items[a->expressions[id].item_start + i];
        uint32_t out = given;
        model = &a->structs[sid];
        uint32_t field_count = model->field_count;
        uint32_t field_start = model->field_start;
        for (uint32_t f = 0; f < field_count; ++f) {
          DynAstField field = a->fields[field_start + f];
          bool named = false;
          for (uint32_t i = 0; i < given && !named; ++i)
            named = dyn_span_text_equal(a->items[start + i].name, field.name, s);
          if (named || !(field.has_default || sema_struct_has_defaults(a, field.type, 0))) continue;
          DynExprId value = field.has_default ? copy_untyped(a, field.default_value)
                                              : sema_fresh_struct(a, field.type, a->expressions[id].span);
          if (value == DYN_NO_EXPR) break;
          a->items[start + out++] = (DynAstItem){.name = field.name, .expression = value,
                                                 .field_index = UINT32_MAX};
        }
        a->expressions[id].item_start = start;
        a->expressions[id].item_count = out;
      }
    }
    DynAstStruct *st = &a->structs[sid];
    if (st->is_union && a->expressions[id].item_count > 1)
      sema_error_span(a->expressions[id].span, s, errors,
                 "union literal can initialize at most one field");
    for (uint32_t i = 0; i < a->expressions[id].item_count; ++i) {
      uint32_t item_index = a->expressions[id].item_start + i;
      uint32_t field = sema_find_field(a, sid, a->items[item_index].name, s);
      if (field == UINT32_MAX) {
        if (!renamed_member_error(struct_declaration_name(a, sid), a->items[item_index].name, s, errors, false,
                                  "field"))
          sema_error_span(a->items[item_index].name, s, errors, "unknown struct field");
        continue;
      }
      a->items[item_index].field_index = field;
      for (uint32_t j = 0; j < i; ++j)
        if (dyn_span_text_equal(a->items[item_index].name, a->items[a->expressions[id].item_start + j].name,
                                s))
          sema_error_span(a->items[item_index].name, s, errors, "duplicate struct literal field");
      DynType target = a->fields[st->field_start + field].type;
      DynType value = sema_check_expr(sema, a, a->items[item_index].expression, s, errors, target);
      if (!is_const_slice_borrow(a, a->items[item_index].expression, target))
        check_nocopy_value(a, a->items[item_index].expression, s, errors);
      vet_cast(sema, a, s, a->items[item_index].expression, target);
      if (value != target && value != DYN_TYPE_ERROR &&
          target != DYN_TYPE_ERROR) {
        if (can_convert(sema, a, value, target))
          a->items[item_index].expression = sema_convert_expr(a, a->items[item_index].expression, target);
        else
          error_value_types(sema, a, a->items[item_index].name, a->items[item_index].expression, s, errors,
                            "struct field initializer type mismatch", target, value);
      }
    }
    return a->expressions[id].type;
  }
  if (a->expressions[id].kind == DYN_EXPR_FIELD) {
    DynType base = sema_check_expr(sema, a, a->expressions[id].left, s, errors, DYN_TYPE_INFER);
    if (dyn_type_is_pointer(base)) {
      DynAstPointer *p = sema_pointer_info(a, base);
      base = p ? p->pointee : DYN_TYPE_ERROR;
      a->expressions[id].boolean = true;
    }
    DynSpan field_span = a->expressions[id].span;
    if (sema_dyn_array_info(a, base)) {
      if (sema_span_is(field_span, s, "len")) {
        a->expressions[id].integer = 1;
        return a->expressions[id].type = DYN_TYPE_USIZE;
      }
      if (sema_span_is(field_span, s, "cap")) {
        a->expressions[id].integer = 2;
        return a->expressions[id].type = DYN_TYPE_USIZE;
      }
      if (container_method_error(sema, a, id, false, s, errors))
        return a->expressions[id].type = DYN_TYPE_ERROR;
      sema_error_span(field_span, s, errors, "dynamic array '[..]T' only exposes '.len' and '.cap'");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    if (sema_map_info(a, base)) {
      if (sema_span_is(field_span, s, "len")) {
        a->expressions[id].integer = 2;
        return a->expressions[id].type = DYN_TYPE_USIZE;
      }
      if (sema_span_is(field_span, s, "cap")) {
        a->expressions[id].integer = 3;
        return a->expressions[id].type = DYN_TYPE_USIZE;
      }
      if (container_method_error(sema, a, id, true, s, errors))
        return a->expressions[id].type = DYN_TYPE_ERROR;
      sema_error_span(field_span, s, errors, "map 'map[K]V' only exposes '.len' and '.cap'");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    if ((dyn_type_is_array(base) || dyn_type_is_slice(base) || dyn_type_is_simd(base) || base == DYN_TYPE_STRING) &&
        field_span.end_byte - field_span.start_byte == 3 &&
        !memcmp(s->text + field_span.start_byte, "len", 3)) {
      if (!a->expressions[id].boolean && dyn_type_is_slice(base) &&
          a->expressions[id].left < a->expression_count &&
          a->expressions[a->expressions[id].left].boolean_reflection) {
        const DynAstExpr *be = &a->expressions[a->expressions[id].left];
        if (be->kind == DYN_EXPR_NIL) {
          a->expressions[id].kind = DYN_EXPR_INT;
          a->expressions[id].integer = 0;
          a->expressions[id].left = a->expressions[id].right = DYN_NO_EXPR;
          a->expressions[id].boolean = false;
          a->expressions[id].boolean_reflection = false;
          return a->expressions[id].type = DYN_TYPE_USIZE;
        }
        if (be->kind == DYN_EXPR_SLICE && be->right == DYN_NO_EXPR &&
            (DynExprId)be->integer == DYN_NO_EXPR && be->left < a->expression_count &&
            a->expressions[be->left].kind == DYN_EXPR_ARRAY) {
          uint64_t len = a->expressions[be->left].item_count;
          a->expressions[id].kind = DYN_EXPR_INT;
          a->expressions[id].integer = len;
          a->expressions[id].left = a->expressions[id].right = DYN_NO_EXPR;
          a->expressions[id].boolean = false;
          a->expressions[id].boolean_reflection = false;
          return a->expressions[id].type = DYN_TYPE_USIZE;
        }
      }
      if (a->expressions[id].boolean) {
        DynExprId left_id = a->expressions[id].left;
        DynExprId deref = sema_push_expr(a, (DynAstExpr){
            .kind = DYN_EXPR_UNARY, .op = DYN_OP_DEREF, .type = base,
            .left = left_id, .right = DYN_NO_EXPR,
            .span = a->expressions[left_id].span});
        if (deref == DYN_NO_EXPR) return a->expressions[id].type = DYN_TYPE_ERROR;
        a->expressions[id].left = deref;
      }
      a->expressions[id].kind = DYN_EXPR_LEN;
      a->expressions[id].boolean = false;
      return a->expressions[id].type = DYN_TYPE_USIZE;
    }
    if (!dyn_type_is_struct(base)) {
      if (base != DYN_TYPE_ERROR)
        sema_error_span(a->expressions[id].span, s, errors,
                   "field access requires struct or struct pointer");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    uint32_t sid = base - DYN_TYPE_STRUCT_BASE,
             field = sema_find_field(a, sid, a->expressions[id].span, s);
    if (field == UINT32_MAX) {
      char type_text[400], message[512];
      DynSpan name = a->expressions[id].span;
      if (renamed_member_error(struct_declaration_name(a, sid), name, s, errors, false, "field"))
        return a->expressions[id].type = DYN_TYPE_ERROR;
      if (sema->method_target_set && sema->method_target == id && method_call_error(sema, a, id, base, s, errors))
        return a->expressions[id].type = DYN_TYPE_ERROR;
      type_name_into(a, base, s, type_text, sizeof(type_text));
      /* If the missing field lives on an attached #meta(...) struct, teach #metaof. */
      bool meta_hint = false;
      if (a->structs[sid].meta_count) {
        sema_ensure_type_metas(sema, a, base, s, errors);
        for (uint32_t mi = 0; mi < a->structs[sid].meta_count; ++mi) {
          DynType mt = sema_underlying_type(a, a->metas[a->structs[sid].meta_start + mi].type);
          if (dyn_type_is_struct(mt) &&
              sema_find_field(a, mt - DYN_TYPE_STRUCT_BASE, name, s) != UINT32_MAX) {
            char mname[128];
            sema_display_type_name(a, mt, s, mname, sizeof(mname));
            int nlen = (int)(name.end_byte - name.start_byte);
            if (nlen > 64) nlen = 64;
            sema_error_format(name, s, errors,
                         "%s has no field '%.*s'; '%.*s' is on attached #meta(%s) — read it with `#metaof(%s, %s).%.*s`",
                         type_text, nlen, s->text + name.start_byte,
                         nlen, s->text + name.start_byte,
                         mname, type_text, mname,
                         nlen, s->text + name.start_byte);
            meta_hint = true;
            break;
          }
        }
      }
      if (!meta_hint) {
        snprintf(message, sizeof(message), "%s has no field '%.*s'", type_text,
                 (int)(name.end_byte - name.start_byte), s->text + name.start_byte);
        sema_error_span(name, s, errors, message);
      }
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    if (dyn_reflection_prelude_span(a->structs[sid].name, s) &&
        sema_span_is(a->structs[sid].name, s, "TypeInfo") &&
        sema_span_is(a->expressions[id].span, s, "meta"))
      a->uses_type_meta = true;
    a->expressions[id].integer = field;
    if (a->structs[sid].is_union) {
      sema_vet_note(s, a->expressions[id].span, true, "raw: untagged union field access");
      if (!dyn_source_span_is_raw(s, a->expressions[id].span.start_byte, a->expressions[id].span.end_byte))
        sema_error_span(a->expressions[id].span, s, errors,
                        "untagged union field access requires `#raw` at the top of this file");
    }
    if (!a->expressions[id].boolean && a->expressions[id].left < a->expression_count) {
      DynExprId src_id = a->expressions[id].left;
      bool inline_refl = a->expressions[src_id].kind == DYN_EXPR_STRUCT &&
                         a->expressions[src_id].boolean_reflection;
      if (!inline_refl) {
        if (a->expressions[src_id].kind == DYN_EXPR_NAME) {
          uint32_t lid = (uint32_t)a->expressions[src_id].integer;
          if (lid < a->local_count && a->locals[lid].has_const_init)
            src_id = a->locals[lid].const_init;
        } else if (a->expressions[src_id].kind == DYN_EXPR_GLOBAL) {
          uint32_t gid = (uint32_t)a->expressions[src_id].integer;
          if (gid < a->global_count && a->globals[gid].is_const)
            src_id = a->globals[gid].initializer;
        }
      }
      if (src_id < a->expression_count && a->expressions[src_id].kind == DYN_EXPR_STRUCT &&
          a->expressions[src_id].boolean_reflection) {
        const DynAstExpr *re = &a->expressions[src_id];
        for (uint32_t fi = 0; fi < re->item_count; ++fi) {
          DynAstItem it = a->items[re->item_start + fi];
          if (it.field_index != field) continue;
          DynExprId fv = it.expression;
          if (fv < a->expression_count) {
            DynExprKind fk = a->expressions[fv].kind;
            if (fk == DYN_EXPR_INT || fk == DYN_EXPR_BOOL || fk == DYN_EXPR_ENUM ||
                fk == DYN_EXPR_STRING || fk == DYN_EXPR_NIL ||
                (inline_refl && fk == DYN_EXPR_SLICE)) {
              DynSpan sp = a->expressions[id].span;
              DynAstExpr folded = a->expressions[fv];
              folded.span = sp;
              folded.boolean_reflection = true;
              a->expressions[id] = folded;
              return a->expressions[id].type;
            }
          }
          break;
        }
      }
    }
    return a->expressions[id].type = a->fields[a->structs[sid].field_start + field].type;
  }
  if (a->expressions[id].kind == DYN_EXPR_INT) {
    if (expected == DYN_TYPE_F32 || expected == DYN_TYPE_F64) {
      /* An integer literal in a float context is that float when exact. */
      uint64_t value = a->expressions[id].integer;
      uint64_t max_exact = expected == DYN_TYPE_F32 ? (UINT64_C(1) << 24)
                                                    : (UINT64_C(1) << 53);
      if (value > max_exact) {
        sema_error_span(a->expressions[id].span, s, errors,
                   "integer literal is not exactly representable in expected float type");
        return a->expressions[id].type = DYN_TYPE_ERROR;
      }
      a->expressions[id].kind = DYN_EXPR_FLOAT;
      a->expressions[id].floating = (double)value;
      return a->expressions[id].type = expected;
    }
    if (expected != DYN_TYPE_INFER && sema_integer(sema, expected)) {
      if (!literal_fits(sema, a->expressions[id].integer, expected)) {
        error_literal(a, a->expressions[id].span, s, errors,
                      "integer literal is not representable in expected type", expected);
        return a->expressions[id].type = DYN_TYPE_ERROR;
      }
      return a->expressions[id].type = expected;
    }
    if (a->expressions[id].integer > INT32_MAX) {
      /* The operand that gave this context already reported its error. */
      if (expected == DYN_TYPE_ERROR) return a->expressions[id].type = DYN_TYPE_ERROR;
      sema_error_span(a->expressions[id].span, s, errors,
                 "integer literal does not fit default i32");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    return a->expressions[id].type = DYN_TYPE_I32;
  }
  if (a->expressions[id].kind == DYN_EXPR_INT128) {
    DynU128 val = a->expressions[id].integer < a->int128_count
                      ? a->int128s[a->expressions[id].integer]
                      : (DynU128){0, 0};
    if (expected == DYN_TYPE_U128) return a->expressions[id].type = DYN_TYPE_U128;
    if (expected == DYN_TYPE_I128) {
      if (val.hi > INT64_MAX) {
        error_literal(a, a->expressions[id].span, s, errors,
                      "integer literal is not representable in expected type", expected);
        return a->expressions[id].type = DYN_TYPE_ERROR;
      }
      return a->expressions[id].type = DYN_TYPE_I128;
    }
    if (expected == DYN_TYPE_ERROR) return a->expressions[id].type = DYN_TYPE_ERROR;
    if (expected != DYN_TYPE_INFER && sema_integer(sema, expected)) {
      error_literal(a, a->expressions[id].span, s, errors,
                    "integer literal is not representable in expected type", expected);
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    sema_error_span(a->expressions[id].span, s, errors, "integer literal does not fit default i32");
    return a->expressions[id].type = DYN_TYPE_ERROR;
  }
  if (a->expressions[id].kind == DYN_EXPR_FLOAT) {
    return a->expressions[id].type = expected == DYN_TYPE_F32 ? DYN_TYPE_F32
                                                              : DYN_TYPE_F64;
  }
  if (a->expressions[id].kind == DYN_EXPR_CHAR) {
    DynType t = expected != DYN_TYPE_INFER && sema_integer(sema, expected)
                    ? expected
                    : DYN_TYPE_U32;
    if (!literal_fits(sema, a->expressions[id].integer, t)) {
      error_literal(a, a->expressions[id].span, s, errors,
                    "character literal is not representable in expected type", t);
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    return a->expressions[id].type = t;
  }
  if (a->expressions[id].kind == DYN_EXPR_STRING) {
    if (a->expressions[id].boolean) {
      if (expected == DYN_TYPE_STRING) {
        uint32_t sid = (uint32_t)a->expressions[id].integer;
        if (sid < a->string_count) {
          const unsigned char *p = a->strings[sid].data;
          size_t n = a->strings[sid].length, i = 0;
          bool utf8_ok = true;
          while (i < n && utf8_ok) {
            unsigned char b0 = p[i];
            if (b0 < 0x80) { i += 1; continue; }
            if (b0 >= 0xC2 && b0 <= 0xDF && i + 1 < n && (p[i + 1] & 0xC0) == 0x80) {
              i += 2; continue;
            }
            if (b0 >= 0xE0 && b0 <= 0xEF && i + 2 < n &&
                (p[i + 1] & 0xC0) == 0x80 && (p[i + 2] & 0xC0) == 0x80 &&
                !(b0 == 0xE0 && p[i + 1] < 0xA0) && !(b0 == 0xED && p[i + 1] >= 0xA0)) {
              i += 3; continue;
            }
            if (b0 >= 0xF0 && b0 <= 0xF4 && i + 3 < n &&
                (p[i + 1] & 0xC0) == 0x80 && (p[i + 2] & 0xC0) == 0x80 && (p[i + 3] & 0xC0) == 0x80 &&
                !(b0 == 0xF0 && p[i + 1] < 0x90) && !(b0 == 0xF4 && p[i + 1] >= 0x90)) {
              i += 4; continue;
            }
            utf8_ok = false;
          }
          if (!utf8_ok) {
            sema_error_span(a->expressions[id].span, s, errors,
                       "#load into str requires valid UTF-8");
            return a->expressions[id].type = DYN_TYPE_ERROR;
          }
        }
        return a->expressions[id].type = DYN_TYPE_STRING;
      }
      return a->expressions[id].type = sema_intern_slice(a, DYN_TYPE_U8, true);
    }
    /* Untyped string literals default to str, and adapt to cstr or []const u8 when expected. */
    if (expected == DYN_TYPE_INFER || expected == DYN_TYPE_ANY || expected == DYN_TYPE_STRING)
      return a->expressions[id].type = DYN_TYPE_STRING;
    if (expected == DYN_TYPE_CSTR) {
      uint32_t sid = (uint32_t)a->expressions[id].integer;
      if (sid < a->string_count && a->strings[sid].length &&
          memchr(a->strings[sid].data, 0, a->strings[sid].length)) {
        sema_error_span(a->expressions[id].span, s, errors,
                   "cstr literal cannot contain a NUL byte");
        return a->expressions[id].type = DYN_TYPE_ERROR;
      }
      return a->expressions[id].type = DYN_TYPE_CSTR;
    }
    DynAstSlice *target = slice_info(a, expected);
    if (!target || target->element != DYN_TYPE_U8 || !target->is_const) {
      char want[384];
      sema_display_type_name(a, expected, s, want, sizeof(want));
      sema_error_format(a->expressions[id].span, s, errors,
                   "string literal requires str, cstr, or []const u8, but this context expects %s", want);
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    return a->expressions[id].type = expected;
  }
  if (a->expressions[id].kind == DYN_EXPR_BOOL)
    return a->expressions[id].type;
  if (a->expressions[id].kind == DYN_EXPR_UNARY && a->expressions[id].op == DYN_OP_NEG &&
      signed_int(sema, expected) &&
      (a->expressions[a->expressions[id].left].kind == DYN_EXPR_INT ||
       a->expressions[a->expressions[id].left].kind == DYN_EXPR_INT128)) {
    DynAstExpr *operand = &a->expressions[a->expressions[id].left];
    unsigned width = bits(sema, expected);
    if (operand->kind == DYN_EXPR_INT128) {
      DynU128 val = operand->integer < a->int128_count ? a->int128s[operand->integer] : (DynU128){0, 0};
      if (width != 128 || val.hi > (UINT64_C(1) << 63) || (val.hi == (UINT64_C(1) << 63) && val.lo != 0)) {
        error_literal(a, a->expressions[id].span, s, errors,
                      "negative literal is not representable in expected type", expected);
        return a->expressions[id].type = DYN_TYPE_ERROR;
      }
    } else if (width != 128) {
      uint64_t limit =
          width == 64 ? (UINT64_C(1) << 63) : (UINT64_C(1) << (width - 1));
      if (operand->integer > limit) {
        error_literal(a, a->expressions[id].span, s, errors,
                      "negative literal is not representable in expected type", expected);
        return a->expressions[id].type = DYN_TYPE_ERROR;
      }
    }
    operand->type = expected;
    a->expressions[id].boolean = true;
    return a->expressions[id].type = expected;
  }
  if (a->expressions[id].kind == DYN_EXPR_UNARY && a->expressions[id].op == DYN_OP_NEG &&
      sema_integer(sema, expected) && !signed_int(sema, expected) &&
      a->expressions[a->expressions[id].left].kind == DYN_EXPR_INT &&
      a->expressions[a->expressions[id].left].integer != 0) {
    error_literal(a, a->expressions[id].span, s, errors,
                  "negative literal is not representable in expected type", expected);
    return a->expressions[id].type = DYN_TYPE_ERROR;
  }
  if (a->expressions[id].kind == DYN_EXPR_UNARY && a->expressions[id].op == DYN_OP_ADDRESS) {
    DynExprId op_id = a->expressions[id].left;
    DynAstExpr *operand = &a->expressions[op_id];
    if (operand->kind == DYN_EXPR_NAME && find_local(sema, a, operand->span, s) == UINT32_MAX &&
        sema_find_function(sema, a, operand->span, s) != UINT32_MAX) {
      sema_error_span(a->expressions[id].span, s, errors, "a function is already a value; drop the '&'");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    DynType addr_expected = DYN_TYPE_INFER;
    if (operand->kind == DYN_EXPR_STRUCT && operand->boolean && dyn_type_is_pointer(expected)) {
      DynAstPointer *want_ptr = sema_pointer_info(a, expected);
      if (want_ptr) addr_expected = want_ptr->pointee;
    }
    DynType value = sema_check_expr(sema, a, op_id, s, errors, addr_expected);
    DynExprKind kind = a->expressions[a->expressions[id].left].kind;
    /* &T{...} points at the literal's own storage, which lives until the end
       of the function's current block, like a local. */
    bool literal = kind == DYN_EXPR_STRUCT && dyn_type_is_struct(value);
    if (!expr_is_lvalue(a, a->expressions[id].left) && !literal) {
      sema_error_span(a->expressions[id].span, s, errors,
                 kind == DYN_EXPR_CALL || kind == DYN_EXPR_INDIRECT_CALL
                     ? "a call result has no storage to point at; bind it to a name first"
                     : "address operand must be assignable storage or a struct literal");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    return a->expressions[id].type = sema_intern_pointer(a, value, sema_lvalue_const(a, a->expressions[id].left));
  }
  DynType left, literal_right = DYN_TYPE_INFER;
  DynOperator op = a->expressions[id].op;
  bool right_checked = false;
  /* Handle `&&` in `if`/`for` conditions: keep cond_and_here active on BOTH sides
     so `if tok == .Name(n) && bytes.equal(n, "let")` works left-to-right. */
  if (a->expressions[id].kind == DYN_EXPR_BINARY && op == DYN_OP_LOGICAL_AND && cond_and_here) {
    sema->in_cond_and = true;
    left = sema_check_expr(sema, a, a->expressions[id].left, s, errors, DYN_TYPE_BOOL);
    sema->in_cond_and = true;
    DynType right = sema_check_expr(sema, a, a->expressions[id].right, s, errors, DYN_TYPE_BOOL);
    sema->in_cond_and = false;
    if (left == DYN_TYPE_ERROR || right == DYN_TYPE_ERROR)
      return a->expressions[id].type = DYN_TYPE_ERROR;
    if (left != DYN_TYPE_BOOL || right != DYN_TYPE_BOOL) {
      sema_error_span(a->expressions[id].span, s, errors, "&& and || require bool");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    return a->expressions[id].type = DYN_TYPE_BOOL;
  }
  if (a->expressions[id].kind == DYN_EXPR_BINARY && op == DYN_OP_IN) {
    DynType rt = sema_check_expr(sema, a, a->expressions[id].right, s, errors, DYN_TYPE_INFER);
    DynAstPointer *rpi = sema_pointer_info(a, rt);
    DynAstStruct *mp = sema_map_info(a, rt);
    if (!mp && rpi) mp = sema_map_info(a, rpi->pointee);
    if (!mp) {
      if (rt != DYN_TYPE_ERROR)
        sema_error_span(a->expressions[id].span, s, errors, "'in' membership test requires a map[K]V on the right-hand side");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    DynType key_t = mp->key_type;
    DynType lt = sema_check_expr(sema, a, a->expressions[id].left, s, errors, key_t);
    if (lt != key_t && lt != DYN_TYPE_ERROR) {
      if (can_convert(sema, a, lt, key_t)) {
        DynExprId conv = sema_convert_expr(a, a->expressions[id].left, key_t);
        a->expressions[id].left = conv;
      } else
        error_value_types(sema, a, a->expressions[id].span, a->expressions[id].left, s, errors,
                          "map membership key type mismatch", key_t, lt);
    }
    return a->expressions[id].type = DYN_TYPE_BOOL;
  }
  /* Payload-enum matching via `==` / `!=`:
     - `x == .Unit` / `x != .Unit` / `.Unit == x` (tag-only, anywhere bool is expected)
     - `x == .Payload(_)` / `x != .Payload(_)` (tag-only, anywhere bool is expected)
     - `if x == .Payload(v)` / `if x == .Payload(*v)` / `for x == .Next(v)` (with `&&` guards) */
  if (a->expressions[id].kind == DYN_EXPR_BINARY && (op == DYN_OP_EQ || op == DYN_OP_NE)) {
    DynExprId lid = a->expressions[id].left, rid = a->expressions[id].right;
    DynAstExpr *le_raw = &a->expressions[lid], *re_raw = &a->expressions[rid];
    bool rhs_enum_like = (re_raw->kind == DYN_EXPR_ENUM &&
                          (re_raw->left == DYN_NO_EXPR || sema_expr_enum(a, re_raw->left, s) != UINT32_MAX)) ||
                         (re_raw->kind == DYN_EXPR_FIELD && sema_expr_enum(a, re_raw->left, s) != UINT32_MAX);
    bool lhs_enum_like = (le_raw->kind == DYN_EXPR_ENUM &&
                          (le_raw->left == DYN_NO_EXPR || sema_expr_enum(a, le_raw->left, s) != UINT32_MAX)) ||
                         (le_raw->kind == DYN_EXPR_FIELD && sema_expr_enum(a, le_raw->left, s) != UINT32_MAX);
    /* Check normal direction first when LHS isn't a bare shorthand `.Variant`. */
    bool lhs_bare_dot = le_raw->kind == DYN_EXPR_ENUM && le_raw->left == DYN_NO_EXPR;
    if (!lhs_bare_dot && rhs_enum_like) {
      DynType lt = sema_check_expr(sema, a, lid, s, errors, DYN_TYPE_INFER);
      if (dyn_type_is_enum(lt) && a->enums[lt - DYN_TYPE_ENUM_BASE].has_payload) {
        uint32_t eid = lt - DYN_TYPE_ENUM_BASE;
        DynAstExpr *re = &a->expressions[rid];
        bool match_enum = (re->kind == DYN_EXPR_ENUM && re->left == DYN_NO_EXPR) ||
                          ((re->kind == DYN_EXPR_ENUM || re->kind == DYN_EXPR_FIELD) &&
                           re->left != DYN_NO_EXPR && sema_expr_enum(a, re->left, s) == eid);
        if (match_enum) {
          uint32_t variant = sema_find_variant(a, eid, re->span, s);
          if (variant == UINT32_MAX) {
            sema_error_span(re->span, s, errors, "unknown enum variant");
            return a->expressions[id].type = DYN_TYPE_ERROR;
          }
          DynAstVariant *v = &a->variants[variant];
          bool has_parens = re->kind == DYN_EXPR_ENUM && re->boolean;
          if (v->payload_type == DYN_TYPE_VOID) {
            if (has_parens || re->item_count) {
              sema_error_span(re->span, s, errors,
                         "payloadless enum variant takes no binding; write '.Variant'");
              return a->expressions[id].type = DYN_TYPE_ERROR;
            }
            a->expressions[id].enum_match = true;
            a->expressions[id].integer = variant;
            a->expressions[id].catch_local = UINT32_MAX;
            return a->expressions[id].type = DYN_TYPE_BOOL;
          }
          if (!has_parens || re->item_count != 1) {
            sema_error_span(re->span, s, errors,
                       "payload enum variant requires a binding (e.g. .Variant(v) or .Variant(_))");
            return a->expressions[id].type = DYN_TYPE_ERROR;
          }
          DynExprId arg = a->items[re->item_start].expression;
          DynAstExpr *ae = &a->expressions[arg];
          if (ae->kind == DYN_EXPR_NAME && sema_discard_name(ae->span, s)) {
            a->expressions[id].enum_match = true;
            a->expressions[id].integer = variant;
            a->expressions[id].catch_local = UINT32_MAX;
            return a->expressions[id].type = DYN_TYPE_BOOL;
          }
          bool ptr_bind = ae->kind == DYN_EXPR_UNARY && ae->op == DYN_OP_MUL &&
                          ae->left != DYN_NO_EXPR && a->expressions[ae->left].kind == DYN_EXPR_NAME;
          if (ae->kind == DYN_EXPR_NAME || ptr_bind) {
            DynSpan bspan = ptr_bind ? a->expressions[ae->left].span : ae->span;
            if (op == DYN_OP_NE) {
              if (!ne_guard_here) {
                sema_error_span(a->expressions[id].span, s, errors,
                           "payload binding with '!=' is only allowed directly in an 'if' condition (e.g. 'if x != .Variant(v) { return }')");
                return a->expressions[id].type = DYN_TYPE_ERROR;
              }
            } else if (!cond_and_here) {
              sema_error_span(a->expressions[id].span, s, errors,
                         "enum payload binding is only allowed in an 'if' or 'for' condition (and '&&' chains)");
              return a->expressions[id].type = DYN_TYPE_ERROR;
            }
            const char *conflict = local_name_conflict(sema, a, bspan, s, op != DYN_OP_NE);
            if (!conflict && shadows_global(sema, a, bspan, s))
              conflict = "a local cannot shadow a global, function or module name";
            if (conflict) {
              sema_error_span(bspan, s, errors, conflict);
              return a->expressions[id].type = DYN_TYPE_ERROR;
            }
            if (ptr_bind && !expr_is_lvalue(a, lid)) {
              sema_error_span(bspan, s, errors,
                         "pointer payload binding requires addressable subject");
              return a->expressions[id].type = DYN_TYPE_ERROR;
            }
            if (!ptr_bind && sema_type_is_nocopy(a, v->payload_type, 0) && expr_is_lvalue(a, lid)) {
              char pname[256];
              sema_display_type_name(a, v->payload_type, s, pname, sizeof(pname));
              sema_error_format(bspan, s, errors,
                           "cannot copy nocopy type '%s'; bind '*%.*s' or move with '#take(&x)'",
                           pname, (int)(bspan.end_byte - bspan.start_byte), s->text + bspan.start_byte);
              return a->expressions[id].type = DYN_TYPE_ERROR;
            }
            if (!sema_reserve_local(a) || (op != DYN_OP_NE && sema->cond_local_count >= 64)) {
              error_out_of_memory(bspan, s, errors);
              return a->expressions[id].type = DYN_TYPE_ERROR;
            }
            bool ptr_is_mut = ptr_bind && mutable_case_subject(a, lid);
            DynType btype = ptr_bind ? sema_intern_pointer(a, v->payload_type, !ptr_is_mut) : v->payload_type;
            uint32_t loc = (uint32_t)a->local_count;
            a->locals[a->local_count++] = (DynAstLocal){
                .name = bspan, .type = btype, .active = op != DYN_OP_NE,
                .depth = op == DYN_OP_NE ? sema->block_depth : sema->block_depth + 1,
                .owner_function = sema->current_function};
            if (op != DYN_OP_NE) {
              sema->cond_locals[sema->cond_local_count++] = loc;
              if (ptr_bind)
                sema_record_borrow_kind(sema, loc, sema_expr_root_local(a, lid), ptr_is_mut);
            }
            a->expressions[id].enum_match = true;
            a->expressions[id].pointer_binding = ptr_bind;
            a->expressions[id].integer = variant;
            a->expressions[id].catch_local = loc;
            return a->expressions[id].type = DYN_TYPE_BOOL;
          }
          sema_error_span(ae->span, s, errors,
                     "cannot compare enum payloads directly; bind the payload first, e.g. 'x == .Variant(v) && v == ...'");
          return a->expressions[id].type = DYN_TYPE_ERROR;
        }
      }
      /* Not a payload enum match: fall through with left already checked. */
      left = lt;
      goto binary_left_checked;
    } else if (lhs_enum_like) {
      /* Reversed unit-variant check: `.Unit == x` or `Enum.Unit == x`. */
      DynType rt = sema_check_expr(sema, a, rid, s, errors, DYN_TYPE_INFER);
      if (dyn_type_is_enum(rt) && a->enums[rt - DYN_TYPE_ENUM_BASE].has_payload) {
        uint32_t eid = rt - DYN_TYPE_ENUM_BASE;
        DynAstExpr *le = &a->expressions[lid];
        bool match_enum = (le->kind == DYN_EXPR_ENUM && le->left == DYN_NO_EXPR) ||
                          ((le->kind == DYN_EXPR_ENUM || le->kind == DYN_EXPR_FIELD) &&
                           le->left != DYN_NO_EXPR && sema_expr_enum(a, le->left, s) == eid);
        if (match_enum) {
          uint32_t variant = sema_find_variant(a, eid, le->span, s);
          if (variant == UINT32_MAX) {
            sema_error_span(le->span, s, errors, "unknown enum variant");
            return a->expressions[id].type = DYN_TYPE_ERROR;
          }
          DynAstVariant *v = &a->variants[variant];
          bool has_parens = le->kind == DYN_EXPR_ENUM && le->boolean;
          if (v->payload_type == DYN_TYPE_VOID && !has_parens && !le->item_count) {
            a->expressions[id].left = rid;
            a->expressions[id].right = lid;
            a->expressions[id].enum_match = true;
            a->expressions[id].integer = variant;
            a->expressions[id].catch_local = UINT32_MAX;
            return a->expressions[id].type = DYN_TYPE_BOOL;
          }
          if (v->payload_type != DYN_TYPE_VOID && has_parens && le->item_count == 1) {
            DynAstExpr *ae = &a->expressions[a->items[le->item_start].expression];
            if (ae->kind == DYN_EXPR_NAME && sema_discard_name(ae->span, s)) {
              a->expressions[id].left = rid;
              a->expressions[id].right = lid;
              a->expressions[id].enum_match = true;
              a->expressions[id].integer = variant;
              a->expressions[id].catch_local = UINT32_MAX;
              return a->expressions[id].type = DYN_TYPE_BOOL;
            }
          }
          sema_error_span(le->span, s, errors,
                     "put the enum value on the left when binding a payload: 'x == .Variant(v)'");
          return a->expressions[id].type = DYN_TYPE_ERROR;
        }
      }
      literal_right = rt;
      right_checked = true;
      left = sema_check_expr(sema, a, lid, s, errors, literal_right);
      goto binary_left_checked;
    }
  }
  bool literal_left = a->expressions[id].kind == DYN_EXPR_BINARY &&
                      op != DYN_OP_SHL && op != DYN_OP_SHR &&
                      op != DYN_OP_LOGICAL_AND && op != DYN_OP_LOGICAL_OR &&
                      untyped_numeric_literal(sema, a, a->expressions[id].left, s) &&
                      !untyped_numeric_literal(sema, a, a->expressions[id].right, s);
  bool shorthand_enum_left = a->expressions[id].kind == DYN_EXPR_BINARY &&
                             (op == DYN_OP_EQ || op == DYN_OP_NE) &&
                             a->expressions[a->expressions[id].left].kind == DYN_EXPR_ENUM &&
                             a->expressions[a->expressions[id].left].left == DYN_NO_EXPR;
  bool string_lit_left = a->expressions[id].kind == DYN_EXPR_BINARY &&
                         (op == DYN_OP_EQ || op == DYN_OP_NE) &&
                         a->expressions[a->expressions[id].left].kind == DYN_EXPR_STRING &&
                         a->expressions[a->expressions[id].right].kind != DYN_EXPR_STRING;
  if (a->expressions[a->expressions[id].left].kind == DYN_EXPR_NIL &&
      a->expressions[id].kind == DYN_EXPR_BINARY) {
    literal_right = sema_check_expr(sema, a, a->expressions[id].right, s, errors, DYN_TYPE_INFER);
    right_checked = true;
    left = sema_check_expr(sema, a, a->expressions[id].left, s, errors, literal_right);
  } else if (shorthand_enum_left || string_lit_left) {
    literal_right = sema_check_expr(sema, a, a->expressions[id].right, s, errors, DYN_TYPE_INFER);
    right_checked = true;
    left = sema_check_expr(sema, a, a->expressions[id].left, s, errors, literal_right);
  } else if (literal_left) {
    /* A literal adopts the other operand's type, whichever side it is on. */
    bool comparison = op >= DYN_OP_EQ && op <= DYN_OP_GE;
    literal_right = sema_check_expr(sema, a, a->expressions[id].right, s, errors,
                               comparison ? DYN_TYPE_INFER : expected);
    right_checked = true;
    /* Under target-typed arithmetic the literal takes the target's type. */
    bool arithmetic = op == DYN_OP_ADD || op == DYN_OP_SUB || op == DYN_OP_MUL || op == DYN_OP_DIV ||
                      op == DYN_OP_REM || op == DYN_OP_BIT_AND || op == DYN_OP_BIT_OR || op == DYN_OP_BIT_XOR;
    bool rhs_simd_bcast = dyn_type_is_simd(literal_right) &&
        (op == DYN_OP_ADD || op == DYN_OP_SUB || op == DYN_OP_MUL ||
         (op == DYN_OP_DIV && dyn_simd_is_float(literal_right)) ||
         (!dyn_simd_is_float(literal_right) &&
          (op == DYN_OP_BIT_AND || op == DYN_OP_BIT_OR || op == DYN_OP_BIT_XOR)));
    left = sema_check_expr(sema, a, a->expressions[id].left, s, errors,
                      literal_right == DYN_TYPE_ERROR ? expected
                      : rhs_simd_bcast ? dyn_simd_elem(literal_right)
                      : arithmetic && widens_to_target(sema, literal_right, expected) ? expected
                                                                                      : literal_right);
  } else
    left = sema_check_expr(sema, a, a->expressions[id].left, s, errors,
                      (a->expressions[id].kind == DYN_EXPR_BINARY &&
                       op >= DYN_OP_EQ && op <= DYN_OP_GE) ? DYN_TYPE_INFER : expected);
binary_left_checked:
  if (a->expressions[id].kind == DYN_EXPR_UNARY) {
    if (a->expressions[id].op == DYN_OP_MUL) {
      sema_error_span(a->expressions[id].span, s, errors,
                 "prefix '*' is for pointer payload bindings (like .Variant(*x)); dereference with 'x.*'");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    if (a->expressions[id].op == DYN_OP_DEREF) {
      DynAstPointer *p = sema_pointer_info(a, left);
      if (!p) {
        sema_error_span(a->expressions[id].span, s, errors, "dereference requires pointer");
        return a->expressions[id].type = DYN_TYPE_ERROR;
      }
      if (p->pointee == DYN_TYPE_VOID) {
        sema_error_span(a->expressions[id].span, s, errors,
                   "raw *void pointer cannot be dereferenced");
        return a->expressions[id].type = DYN_TYPE_ERROR;
      }
      return a->expressions[id].type = p->pointee;
    }
    if (left == DYN_TYPE_ERROR)
      ; /* Already reported where the operand failed. */
    else if (a->expressions[id].op == DYN_OP_NOT && left != DYN_TYPE_BOOL)
      sema_error_span(a->expressions[id].span, s, errors, "! requires bool");
    else if (a->expressions[id].op == DYN_OP_BIT_NOT &&
             !(sema_integer(sema, left) || (dyn_type_is_simd(left) && !dyn_simd_is_float(left))))
      sema_error_span(a->expressions[id].span, s, errors, "~ requires integer or integer SIMD type");
    else if (a->expressions[id].op == DYN_OP_NEG &&
             !(numeric(sema, left) || (dyn_type_is_simd(left) && (dyn_simd_is_float(left) || dyn_simd_is_signed(left)))))
      sema_error_span(a->expressions[id].span, s, errors, "unary - requires numeric or signed/float SIMD type");
    if (dyn_type_is_simd(left) && !dyn_simd_is_float(left) && a->expressions[id].op == DYN_OP_NEG)
      a->expressions[id].wrap = true;
    return a->expressions[id].type = left;
  }
  if (a->expressions[id].op == DYN_OP_SHL || a->expressions[id].op == DYN_OP_SHR) {
    DynType right = sema_check_expr(sema, a, a->expressions[id].right, s, errors, DYN_TYPE_USIZE);
    if (!sema_integer(sema, left) || !sema_integer(sema, right) ||
        signed_int(sema, right)) {
      sema_error_span(a->expressions[id].span, s, errors, "shift count requires unsigned integer");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    if (widens_to_target(sema, left, expected)) {
      DynExprId conv = sema_convert_expr(a, a->expressions[id].left, expected);
      a->expressions[id].left = conv;
      left = expected;
    }
    ConstantUInt rhs = constant_uint(a, a->expressions[id].right);
    if (rhs.valid && rhs.value >= bits(sema, left)) {
      sema_error_format(a->expressions[id].span, s, errors,
                   "invalid constant shift count: %llu shifts every bit out of a %u-bit value (counts 0 to %u)",
                   (unsigned long long)rhs.value, bits(sema, left), bits(sema, left) - 1);
      /* The result type is still the left operand's, so later uses check. */
      return a->expressions[id].type = left;
    }
    return a->expressions[id].type = left;
  }
  bool target_arithmetic = a->expressions[id].kind == DYN_EXPR_BINARY &&
      (op == DYN_OP_ADD || op == DYN_OP_SUB || op == DYN_OP_MUL || op == DYN_OP_DIV ||
       op == DYN_OP_REM || op == DYN_OP_BIT_AND || op == DYN_OP_BIT_OR || op == DYN_OP_BIT_XOR) &&
      widens_to_target(sema, left, expected);
  DynExprId rid = a->expressions[id].right;
  bool lhs_simd_bcast = dyn_type_is_simd(left) &&
      (op == DYN_OP_ADD || op == DYN_OP_SUB || op == DYN_OP_MUL ||
       (op == DYN_OP_DIV && dyn_simd_is_float(left)) ||
       (!dyn_simd_is_float(left) &&
        (op == DYN_OP_BIT_AND || op == DYN_OP_BIT_OR || op == DYN_OP_BIT_XOR)));
  bool rhs_scalar_lit = !right_checked && rid != DYN_NO_EXPR &&
      (a->expressions[rid].kind == DYN_EXPR_INT || a->expressions[rid].kind == DYN_EXPR_FLOAT ||
       (a->expressions[rid].kind == DYN_EXPR_UNARY && a->expressions[rid].op == DYN_OP_NEG &&
        a->expressions[rid].left != DYN_NO_EXPR &&
        (a->expressions[a->expressions[rid].left].kind == DYN_EXPR_INT ||
         a->expressions[a->expressions[rid].left].kind == DYN_EXPR_FLOAT)));
  DynType right = right_checked
                      ? literal_right
                      : sema_check_expr(sema, a, rid, s, errors,
                                   (lhs_simd_bcast && rhs_scalar_lit) ? dyn_simd_elem(left)
                                   : target_arithmetic ? expected : left);
  if (left == DYN_TYPE_ERROR || right == DYN_TYPE_ERROR)
    return a->expressions[id].type = DYN_TYPE_ERROR;
  if (left != right && (dyn_type_is_pointer(left) || left == DYN_TYPE_RAWPTR || left == DYN_TYPE_CSTR) &&
      (dyn_type_is_pointer(right) || right == DYN_TYPE_RAWPTR || right == DYN_TYPE_CSTR) &&
      a->expressions[id].op >= DYN_OP_EQ && a->expressions[id].op <= DYN_OP_GE) {
    if (can_convert(sema, a, left, right)) {
      DynExprId converted = sema_convert_expr(a, a->expressions[id].left, right);
      a->expressions[id].left = converted;
      left = right;
    } else if (can_convert(sema, a, right, left)) {
      DynExprId converted = sema_convert_expr(a, a->expressions[id].right, left);
      a->expressions[id].right = converted;
      right = left;
    }
  }
  /* Mixed number types meet at the wider one when that widening is lossless
     on every target, as it would be in a typed slot: u32 + u64 is u64,
     u32 < i64 compares as i64. u64 < i64 still needs a cast. */
  if (left != right && numeric(sema, left) && numeric(sema, right) &&
      a->expressions[id].op != DYN_OP_LOGICAL_AND && a->expressions[id].op != DYN_OP_LOGICAL_OR) {
    if (lossless(sema, right, left)) {
      DynExprId conv = sema_convert_expr(a, a->expressions[id].right, left);
      a->expressions[id].right = conv;
      right = left;
    } else if (lossless(sema, left, right)) {
      DynExprId conv = sema_convert_expr(a, a->expressions[id].left, right);
      a->expressions[id].left = conv;
      left = right;
    }
  }
  if (left != right && sema_integer(sema, left) && sema_integer(sema, right) &&
      signed_int(sema, left) != signed_int(sema, right) &&
      a->expressions[id].op >= DYN_OP_EQ && a->expressions[id].op <= DYN_OP_GE) {
    if (!rewrite_mixed_sign_compare(sema, a, id, s, errors))
      return a->expressions[id].type = DYN_TYPE_ERROR;
    return DYN_TYPE_BOOL;
  }
  if (left != right && lhs_simd_bcast && numeric(sema, right) &&
      (right == dyn_simd_elem(left) || lossless(sema, right, dyn_simd_elem(left)))) {
    DynExprId r = a->expressions[id].right;
    if (right != dyn_simd_elem(left)) r = sema_convert_expr(a, r, dyn_simd_elem(left));
    DynExprId casted = sema_typed_cast(a, r, left, a->expressions[r].span);
    a->expressions[id].right = casted;
    right = left;
  } else if (left != right && dyn_type_is_simd(right) && numeric(sema, left) &&
             (op == DYN_OP_ADD || op == DYN_OP_SUB || op == DYN_OP_MUL ||
              (op == DYN_OP_DIV && dyn_simd_is_float(right)) ||
              (!dyn_simd_is_float(right) &&
               (op == DYN_OP_BIT_AND || op == DYN_OP_BIT_OR || op == DYN_OP_BIT_XOR))) &&
             (left == dyn_simd_elem(right) || lossless(sema, left, dyn_simd_elem(right)))) {
    DynExprId l = a->expressions[id].left;
    if (left != dyn_simd_elem(right)) l = sema_convert_expr(a, l, dyn_simd_elem(right));
    DynExprId casted = sema_typed_cast(a, l, right, a->expressions[l].span);
    a->expressions[id].left = casted;
    left = right;
  }
  if (left != right) {
    char lhs[128], rhs[128], message[1024];
    type_name_into(a, left, s, lhs, sizeof(lhs));
    type_name_into(a, right, s, rhs, sizeof(rhs));
    DynSpan l = a->expressions[a->expressions[id].left].span, r = a->expressions[a->expressions[id].right].span;
    int ll = (int)(l.end_byte - l.start_byte), rl = (int)(r.end_byte - r.start_byte);
    bool add = op == DYN_OP_ADD || op == DYN_OP_SUB;
    if ((dyn_type_is_pointer(left) || dyn_type_is_pointer(right)) && add && (sema_integer(sema, left) || sema_integer(sema, right)))
      snprintf(message, sizeof(message), "Dyn has no pointer arithmetic: make a slice with #slice(pointer, count) "
               "and index it");
    else if (numeric(sema, left) && numeric(sema, right) && ll > 0 && ll <= 32 && rl > 0 && rl <= 32)
      snprintf(message, sizeof(message), "operator has mismatched types %s and %s; write #cast(%s, %.*s) or "
               "#cast(%s, %.*s)", lhs, rhs, lhs, rl, s->text + r.start_byte, rhs, ll, s->text + l.start_byte);
    else
      snprintf(message, sizeof(message), "operator has mismatched types %s and %s; cast one operand", lhs, rhs);
    sema_error_span(a->expressions[id].span, s, errors, message);
    return a->expressions[id].type = DYN_TYPE_ERROR;
  }
  if ((op == DYN_OP_ADD || op == DYN_OP_SUB || op == DYN_OP_MUL || op == DYN_OP_DIV ||
       op == DYN_OP_REM || op == DYN_OP_BIT_AND || op == DYN_OP_BIT_OR || op == DYN_OP_BIT_XOR) &&
      a->expressions[id].kind == DYN_EXPR_BINARY && widens_to_target(sema, left, expected)) {
    DynExprId lc = sema_convert_expr(a, a->expressions[id].left, expected);
    a->expressions[id].left = lc;
    DynExprId rc = sema_convert_expr(a, a->expressions[id].right, expected);
    a->expressions[id].right = rc;
    left = right = expected;
  }
  if (numeric(sema, left) && a->expressions[id].op != DYN_OP_LOGICAL_AND &&
      a->expressions[id].op != DYN_OP_LOGICAL_OR) {
    bool target_typed = expected == left &&
        (op == DYN_OP_ADD || op == DYN_OP_SUB || op == DYN_OP_MUL || op == DYN_OP_DIV ||
         op == DYN_OP_REM || op == DYN_OP_BIT_AND || op == DYN_OP_BIT_OR || op == DYN_OP_BIT_XOR);
    vet_operand_cast(sema, a, s, a->expressions[id].left, a->expressions[id].right, target_typed);
    vet_operand_cast(sema, a, s, a->expressions[id].right, a->expressions[id].left, target_typed);
  }
  if (a->expressions[id].op == DYN_OP_LOGICAL_AND || a->expressions[id].op == DYN_OP_LOGICAL_OR) {
    if (left != DYN_TYPE_BOOL)
      sema_error_span(a->expressions[id].span, s, errors, "logical operators require bool");
    return a->expressions[id].type = DYN_TYPE_BOOL;
  }
  if (a->expressions[id].op >= DYN_OP_EQ && a->expressions[id].op <= DYN_OP_GE) {
    if (dyn_type_is_struct(left) &&
        (a->expressions[id].op == DYN_OP_EQ || a->expressions[id].op == DYN_OP_NE) &&
        a->expressions[id].kind == DYN_EXPR_BINARY) {
      if (!rewrite_struct_compare(sema, a, id, s, errors, left))
        return a->expressions[id].type = DYN_TYPE_ERROR;
      return DYN_TYPE_BOOL;
    }
    if (dyn_type_is_array(left) &&
        (a->expressions[id].op == DYN_OP_EQ || a->expressions[id].op == DYN_OP_NE) &&
        a->expressions[id].kind == DYN_EXPR_BINARY) {
      DynSpan bad_field = {0, 0};
      DynType bad_type = DYN_TYPE_ERROR;
      if (!type_comparable(a, left, 0, &bad_field, &bad_type)) {
        char type_text[128];
        type_name_into(a, left, s, type_text, sizeof(type_text));
        sema_error_format(a->expressions[id].span, s, errors,
                     "%s is not comparable with ==: its element type is not comparable with ==", type_text);
        return a->expressions[id].type = DYN_TYPE_ERROR;
      }
      if (sema->current_function == UINT32_MAX) {
        sema_error_span(a->expressions[id].span, s, errors,
                        "== on fixed arrays is supported inside functions");
        return a->expressions[id].type = DYN_TYPE_ERROR;
      }
      return a->expressions[id].type = DYN_TYPE_BOOL;
    }
    if (left == DYN_TYPE_STRING &&
        a->expressions[id].op != DYN_OP_EQ && a->expressions[id].op != DYN_OP_NE) {
      sema_error_span(a->expressions[id].span, s, errors,
                 "str supports == and != only; use strings.compare(a, b) for ordering");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    if (left == DYN_TYPE_ANY || dyn_type_is_struct(left) ||
        dyn_type_is_array(left) || dyn_type_is_slice(left) ||
        (dyn_type_is_enum(left) &&
         a->enums[left - DYN_TYPE_ENUM_BASE].has_payload)) {
      const char *msg = left == DYN_TYPE_ANY ? "any values are not comparable"
                                             : "aggregate values are not comparable";
      if (dyn_type_is_slice(left)) {
        DynAstSlice *sl = slice_info(a, left);
        msg = (sl && sl->element == DYN_TYPE_U8)
                  ? "slices are not comparable with ==; use bytes.equal(a, b) from core/bytes"
                  : "slices are not comparable with ==; use slice.equal(a, b) from core/slice";
      }
      sema_error_span(a->expressions[id].span, s, errors, msg);
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    if (left == DYN_TYPE_BOOL &&
        a->expressions[id].op != DYN_OP_EQ && a->expressions[id].op != DYN_OP_NE) {
      sema_error_span(a->expressions[id].span, s, errors, "bool supports equality only");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    if (dyn_type_is_simd(left) &&
        a->expressions[id].op != DYN_OP_EQ && a->expressions[id].op != DYN_OP_NE) {
      sema_error_span(a->expressions[id].span, s, errors, "SIMD types support equality only");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    if (dyn_type_is_enum(left) &&
        a->expressions[id].op != DYN_OP_EQ && a->expressions[id].op != DYN_OP_NE) {
      sema_error_span(a->expressions[id].span, s, errors, "enums support equality only");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    /* x < 0 and x >= 0 on an unsigned x are constant: almost always a
       leftover -1 sentinel check. */
    bool in_instance = sema->current_function != UINT32_MAX &&
                       a->functions[sema->current_function].is_instance;
    if (sema_integer(sema, left) && !signed_int(sema, left) && !in_instance) {
      DynOperator cmp = a->expressions[id].op;
      const DynAstExpr *l = &a->expressions[a->expressions[id].left];
      const DynAstExpr *r = &a->expressions[a->expressions[id].right];
      bool right_zero = r->kind == DYN_EXPR_INT && r->integer == 0;
      bool left_zero = l->kind == DYN_EXPR_INT && l->integer == 0;
      if ((right_zero && (cmp == DYN_OP_LT || cmp == DYN_OP_GE)) ||
          (left_zero && (cmp == DYN_OP_GT || cmp == DYN_OP_LE))) {
        sema_error_span(a->expressions[id].span, s, errors,
                   "comparison is constant: an unsigned value is never negative");
        return a->expressions[id].type = DYN_TYPE_ERROR;
      }
    }
    return a->expressions[id].type = DYN_TYPE_BOOL;
  }
  if (a->expressions[id].op == DYN_OP_BIT_AND || a->expressions[id].op == DYN_OP_BIT_OR ||
      a->expressions[id].op == DYN_OP_BIT_XOR) {
    if (!sema_integer(sema, left) && left != DYN_TYPE_BOOL &&
        !(dyn_type_is_simd(left) && !dyn_simd_is_float(left)))
      sema_error_span(a->expressions[id].span, s, errors,
                 "bitwise operators require integer, bool, or integer SIMD");
    return a->expressions[id].type = left;
  }
  if (dyn_type_is_simd(left)) {
    DynOperator sop = a->expressions[id].op;
    if (sop == DYN_OP_ADD || sop == DYN_OP_SUB || sop == DYN_OP_MUL) {
      if (!dyn_simd_is_float(left)) a->expressions[id].wrap = true;
      return a->expressions[id].type = left;
    }
    if (sop == DYN_OP_DIV && dyn_simd_is_float(left))
      return a->expressions[id].type = left;
    sema_error_span(a->expressions[id].span, s, errors,
               sop == DYN_OP_DIV ? "vector division requires float SIMD type"
                                 : "unsupported operator for SIMD type");
    return a->expressions[id].type = DYN_TYPE_ERROR;
  }
  if (!numeric(sema, left)) {
    DynType text = sema_underlying_type(a, left);
    if (a->expressions[id].op == DYN_OP_ADD &&
        (text == DYN_TYPE_STRING ||
         (dyn_type_is_slice(text) && text - DYN_TYPE_SLICE_BASE < a->slice_count &&
          a->slices[text - DYN_TYPE_SLICE_BASE].element == DYN_TYPE_U8)))
      sema_error_span(a->expressions[id].span, s, errors,
                 "Dyn has no string +: use strings.format(\"{}{}\", a, b), or strings.Builder");
    else
      sema_error_span(a->expressions[id].span, s, errors, "arithmetic requires numeric operands");
  }
  if (sema_integer(sema, left)) {
    ConstantUInt rhs = constant_uint(a, a->expressions[id].right);
    if ((a->expressions[id].op == DYN_OP_DIV || a->expressions[id].op == DYN_OP_REM) && rhs.valid &&
        rhs.value == 0) {
      sema_error_span(a->expressions[id].span, s, errors, "invalid constant division by zero");
      return a->expressions[id].type = DYN_TYPE_ERROR;
    }
    bool wrap = a->expressions[id].wrap;
    if (!wrap && signed_int(sema, left)) {
      ConstantInt all = constant_int(a, id);
      if (all.overflow ||
          (all.valid && !constant_fits_type(sema, all.value, left))) {
        sema_error_span(a->expressions[id].span, s, errors,
                   "constant arithmetic overflows result type");
        return a->expressions[id].type = DYN_TYPE_ERROR;
      }
    } else if (!wrap) {
      ConstantUInt all = constant_uint(a, id);
      unsigned width = bits(sema, left);
      if (all.overflow || (all.valid && width < 64 &&
                           all.value > ((UINT64_C(1) << width) - 1))) {
        sema_error_span(a->expressions[id].span, s, errors,
                   "constant arithmetic overflows result type");
        return a->expressions[id].type = DYN_TYPE_ERROR;
      }
    }
  }
  return a->expressions[id].type = left;
}
bool sema_lvalue_const(DynAstProgram *a, DynExprId id) {
  if (id == DYN_NO_EXPR)
    return false;
  DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_DEREF) {
    DynAstPointer *p = sema_pointer_info(a, a->expressions[e->left].type);
    return p && p->is_const;
  }
  if (e->kind == DYN_EXPR_FIELD) {
    DynType base = a->expressions[e->left].type;
    if (dyn_type_is_pointer(base)) {
      DynAstPointer *p = sema_pointer_info(a, base);
      return p && p->is_const;
    }
    return sema_lvalue_const(a, e->left);
  }
  if (e->kind == DYN_EXPR_INDEX) {
    if (a->expressions[e->left].type == DYN_TYPE_STRING) return true;
    DynAstSlice *sl = slice_info(a, a->expressions[e->left].type);
    if (sl) return sl->is_const;
    DynAstPointer *p = sema_pointer_info(a, a->expressions[e->left].type);
    if (p && p->is_const) return true;
    return sema_lvalue_const(a, e->left);
  }
  /* Constants live in read-only data; their address is *const T. */
  if (e->kind == DYN_EXPR_GLOBAL)
    return e->integer < a->global_count && a->globals[e->integer].is_const;
  if (e->kind == DYN_EXPR_NAME)
    return e->integer < a->local_count && a->locals[e->integer].is_const;
  return false;
}
static bool mutable_case_subject(DynAstProgram *a, DynExprId id) {
  if (id == DYN_NO_EXPR)
    return false;
  DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_NAME)
    return e->integer < a->local_count && !a->locals[e->integer].is_const;
  if (e->kind == DYN_EXPR_GLOBAL)
    return e->integer < a->global_count && !a->globals[e->integer].is_const;
  if (e->kind == DYN_EXPR_FIELD) {
    DynAstPointer *p = sema_pointer_info(a, a->expressions[e->left].type);
    return p ? !p->is_const : mutable_case_subject(a, e->left);
  }
  if (e->kind == DYN_EXPR_INDEX) {
    DynAstSlice *sl = slice_info(a, a->expressions[e->left].type);
    return sl ? !sl->is_const : mutable_case_subject(a, e->left);
  }
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_DEREF) {
    DynAstPointer *p = sema_pointer_info(a, a->expressions[e->left].type);
    return p && !p->is_const;
  }
  return false;
}
static void validate_pointer_case_bindings(DynAstProgram *a, DynAstStmt *st,
                                           const DynSource *s,
                                           unsigned *errors) {
  for (uint32_t i = 0; i < st->case_arm_count; ++i) {
    DynAstCaseArm *arm = &a->case_arms[st->case_arm_start + i];
    if (arm->pointer_binding && !expr_is_lvalue(a, st->expression))
      sema_error_span(
          arm->binding, s, errors,
          "pointer payload binding requires addressable case subject");
  }
}
static bool valid_defer_stmt(DynAstProgram *a, uint32_t id, const DynSource *s,
                             unsigned *errors);
static bool valid_defer_expr(DynAstProgram *a, DynExprId id, const DynSource *s,
                             unsigned *errors, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 128) return true;
  const DynAstExpr *e = &a->expressions[id];
  bool ok = true;
  if (dyn_expr_has_block(e)) {
    for (uint32_t i = 0; i < e->item_count; ++i)
      ok = valid_defer_stmt(a, a->children[e->item_start + i], s, errors) && ok;
    return valid_defer_expr(a, e->left, s, errors, depth + 1) && ok;
  }
  ok = valid_defer_expr(a, e->left, s, errors, depth + 1) && ok;
  ok = valid_defer_expr(a, e->right, s, errors, depth + 1) && ok;
  if (e->kind == DYN_EXPR_SLICE && (DynExprId)e->integer != DYN_NO_EXPR)
    ok = valid_defer_expr(a, (DynExprId)e->integer, s, errors, depth + 1) && ok;
  if (e->kind != DYN_EXPR_CATCH)
    for (uint32_t i = 0; i < e->item_count; ++i)
      ok = valid_defer_expr(a, a->items[e->item_start + i].expression, s, errors, depth + 1) && ok;
  return ok;
}
static bool valid_defer_stmt(DynAstProgram *a, uint32_t id, const DynSource *s,
                             unsigned *errors) {
  DynAstStmt *st = &a->statements[id];
  if (st->kind == DYN_STMT_RETURN || st->kind == DYN_STMT_FAIL ||
      st->kind == DYN_STMT_BREAK || st->kind == DYN_STMT_CONTINUE ||
      st->kind == DYN_STMT_YIELD ||
      st->kind == DYN_STMT_LOCAL || st->kind == DYN_STMT_DEFER ||
      st->kind == DYN_STMT_ERRDEFER) {
    sema_error_span(st->span, s, errors,
               "deferred block cannot contain control transfer, declaration, "
               "or nested defer");
    return false;
  }
  bool ok = true;
  ok = valid_defer_expr(a, st->expression, s, errors, 0) && ok;
  ok = valid_defer_expr(a, st->target, s, errors, 0) && ok;
  for (uint32_t i = 0; i < st->body_count; ++i)
    ok = valid_defer_stmt(a, a->children[st->body_start + i], s, errors) && ok;
  for (uint32_t i = 0; i < st->else_count; ++i)
    ok = valid_defer_stmt(a, a->children[st->else_start + i], s, errors) && ok;
  if (st->kind == DYN_STMT_CASE)
    for (uint32_t i = 0; i < st->case_arm_count; ++i) {
      DynAstCaseArm *arm = &a->case_arms[st->case_arm_start + i];
      for (uint32_t j = 0; j < arm->body_count; ++j)
        ok = valid_defer_stmt(a, a->children[arm->body_start + j], s, errors) &&
             ok;
    }
  return ok;
}
typedef struct { DynExprId id; bool leave_global; } ConstantFrame;
/* Iterate dependency graphs: expression depth is unrelated to global count,
   and constant cycles must not consume the C stack. Common literals need no
   heap scratch. Completed global dependencies are shared across queries. */
static bool compile_time_expr(DynAstProgram *a, DynExprId id, const DynSource *s,
                              unsigned char *globals) {
  ConstantFrame local[64], *stack = local;
  size_t count = 1, capacity = 64;
  bool ok = false;
  local[0] = (ConstantFrame){id, false};
  while (count) {
    if (!dyn_work_step(&s->context, 1)) goto done;
    ConstantFrame frame = stack[--count];
    if (frame.leave_global) { globals[frame.id] = 2; continue; }
    if (frame.id == DYN_NO_EXPR || frame.id >= a->expression_count) goto done;
    DynAstExpr *e = &a->expressions[frame.id];
    size_t required = count + (size_t)e->item_count + 3;
    if (required > capacity) {
      size_t next_capacity = capacity * 2;
      if (next_capacity < required) next_capacity = required;
      if (next_capacity > SIZE_MAX / sizeof(*stack)) goto allocation_failed;
      ConstantFrame *next = malloc(next_capacity * sizeof(*next));
      if (!next) goto allocation_failed;
      memcpy(next, stack, count * sizeof(*next));
      if (stack != local) free(stack);
      stack = next; capacity = next_capacity;
    }
    if (e->boolean_reflection) continue;
    if (e->kind == DYN_EXPR_FUNCTION || e->kind == DYN_EXPR_INT || e->kind == DYN_EXPR_INT128 || e->kind == DYN_EXPR_FLOAT ||
        e->kind == DYN_EXPR_BOOL || e->kind == DYN_EXPR_CHAR || e->kind == DYN_EXPR_STRING || e->kind == DYN_EXPR_NIL) continue;
    if (e->kind == DYN_EXPR_REGION_CONFIG) {
      for (uint32_t i = 0; i < e->item_count; ++i)
        stack[count++] = (ConstantFrame){a->items[e->item_start + i].expression, false};
      continue;
    }
    if (e->kind == DYN_EXPR_ENUM) {
      for (uint32_t i = 0; i < e->item_count; ++i)
        stack[count++] = (ConstantFrame){a->items[e->item_start + i].expression, false};
      continue;
    }
    if (e->kind == DYN_EXPR_BITCAST) {
      stack[count++] = (ConstantFrame){e->left, false}; continue;
    }
    if (e->kind == DYN_EXPR_GLOBAL) {
      uint32_t g = (uint32_t)e->integer;
      if (g >= a->global_count || !a->globals[g].is_const) goto done;
      if (!globals) continue;
      if (globals[g] == 1) goto done;
      if (globals[g] == 2) continue;
      globals[g] = 1;
      stack[count++] = (ConstantFrame){g, true};
      stack[count++] = (ConstantFrame){a->globals[g].initializer, false};
      continue;
    }
    if (e->kind == DYN_EXPR_CONVERT || (e->kind == DYN_EXPR_UNARY && e->op != DYN_OP_ADDRESS && e->op != DYN_OP_DEREF)) {
      stack[count++] = (ConstantFrame){e->left, false}; continue;
    }
    if (e->kind == DYN_EXPR_CAST) {
      DynType target = sema_underlying_type(a, e->type);
      DynType source = sema_underlying_type(a, a->expressions[e->left].type);
      bool t_num = (target >= DYN_TYPE_I8 && target <= DYN_TYPE_F64) || target == DYN_TYPE_I128 || target == DYN_TYPE_U128;
      bool s_num = (source >= DYN_TYPE_I8 && source <= DYN_TYPE_F64) || source == DYN_TYPE_I128 || source == DYN_TYPE_U128;
      if (dyn_type_is_simd(target) && (s_num || source == target)) {
        stack[count++] = (ConstantFrame){e->left, false}; continue;
      }
      if (!t_num || !s_num) goto done;
      stack[count++] = (ConstantFrame){e->left, false}; continue;
    }
    if (e->kind == DYN_EXPR_BINARY) {
      stack[count++] = (ConstantFrame){e->right, false};
      stack[count++] = (ConstantFrame){e->left, false}; continue;
    }
    if (e->kind == DYN_EXPR_SLICE && e->right == DYN_NO_EXPR &&
        (DynExprId)e->integer == DYN_NO_EXPR &&
        e->left < a->expression_count &&
        a->expressions[e->left].kind == DYN_EXPR_ARRAY) {
      DynAstSlice *sl = slice_info(a, e->type);
      if (sl && sl->is_const) {
        stack[count++] = (ConstantFrame){e->left, false};
        continue;
      }
    }
    if (e->kind == DYN_EXPR_FIELD && e->left != DYN_NO_EXPR &&
        e->left < a->expression_count &&
        a->expressions[e->left].kind == DYN_EXPR_STRUCT &&
        a->expressions[e->left].boolean_reflection) {
      stack[count++] = (ConstantFrame){e->left, false};
      continue;
    }
    if (e->kind == DYN_EXPR_STRUCT || e->kind == DYN_EXPR_ARRAY) {
      for (uint32_t i = 0; i < e->item_count; ++i)
        stack[count++] = (ConstantFrame){a->items[e->item_start + i].expression, false};
      continue;
    }
    goto done;
  }
  ok = true;
  goto done;
allocation_failed:
  a->allocation_failed = true;
done:
  if (stack != local) free(stack);
  if (!ok && globals)
    for (size_t i = 0; i < a->global_count; ++i)
      if (globals[i] == 1) globals[i] = 0;
  return ok;
}

static bool sema_grow_array(void **array, size_t *capacity, size_t need, size_t element);
static bool sema_stmt_checked(Sema *sema, DynAstProgram *a, DynAstStmt *st,
                              const DynSource *s, unsigned *errors);
static bool sema_stmt(Sema *sema, DynAstProgram *a, DynAstStmt *st,
                      const DynSource *s, unsigned *errors) {
  return sema_stmt_checked(sema, a, st, s, errors);
}
/* Places each claimed hoist's declaration just before its statement, in
   every block of the function. */
/* Serial-only growth for the arrays a worker never adds to. */
static bool sema_grow_array(void **array, size_t *capacity, size_t need, size_t element) {
  if (need <= *capacity) return true;
  size_t n = *capacity ? *capacity * 2 : 32;
  while (n < need) n *= 2;
  void *p = realloc(*array, n * element);
  if (!p) return false;
  *array = p;
  *capacity = n;
  return true;
}
static bool hoist_block(Sema *sema, DynAstProgram *a, uint32_t *start, uint32_t *count, unsigned depth) {
  if (depth > 4096) return false;
  uint32_t extra = 0;
  for (uint32_t i = 0; i < *count; ++i) {
    uint32_t id = a->children[*start + i];
    if (id >= a->statement_count) continue;
    DynAstStmt *st = &a->statements[id];
    if (st->body_count && !hoist_block(sema, a, &a->statements[id].body_start, &a->statements[id].body_count, depth + 1)) return false;
    st = &a->statements[id];
    if (st->else_count && !hoist_block(sema, a, &a->statements[id].else_start, &a->statements[id].else_count, depth + 1)) return false;
    st = &a->statements[id];
    for (uint32_t j = 0; j < st->case_arm_count; ++j) {
      DynAstCaseArm *arm = &a->case_arms[a->statements[id].case_arm_start + j];
      if (arm->body_count && !hoist_block(sema, a, &arm->body_start, &arm->body_count, depth + 1)) return false;
    }
    for (size_t h = 0; h < sema->hoist_count; ++h)
      if (sema->hoists[h].stmt == id) ++extra;
  }
  if (!extra) return true;
  uint32_t fresh = (uint32_t)a->child_count;
  for (uint32_t i = 0; i < *count; ++i) {
    uint32_t id = a->children[*start + i];
    for (size_t h = 0; h < sema->hoist_count; ++h) {
      if (sema->hoists[h].stmt != id) continue;
      if (!sema_grow_array((void **)&a->children, &a->child_capacity, a->child_count + 1, sizeof(*a->children))) return false;
      a->children[a->child_count++] = sema->hoists[h].local_stmt;
    }
    if (!sema_grow_array((void **)&a->children, &a->child_capacity, a->child_count + 1, sizeof(*a->children))) return false;
    a->children[a->child_count++] = id;
  }
  *start = fresh;
  *count += extra;
  return true;
}
static void sema_place_hoists(Sema *sema, DynAstProgram *a, DynAstFn *fn, const DynSource *s, unsigned *errors) {
  bool any = false;
  for (size_t h = 0; h < sema->hoist_count; ++h) {
    struct SemaHoist *x = &sema->hoists[h];
    if (x->stmt >= SEMA_HOIST_DROPPED) continue;
    if (!sema_grow_array((void **)&a->statements, &a->statement_capacity, a->statement_count + 1, sizeof(*a->statements))) {
      error_out_of_memory(fn->name, s, errors);
      return;
    }
    x->local_stmt = (uint32_t)a->statement_count;
    a->statements[a->statement_count++] = (DynAstStmt){.kind = DYN_STMT_LOCAL,
                                                       .span = x->init == DYN_NO_EXPR ? a->statements[x->stmt].span
                                                                                      : a->expressions[x->init].span,
                                                       .declared_type = a->locals[x->local].type,
                                                       .expression = x->init, .target = DYN_NO_EXPR,
                                                       .local_id = x->local,
                                                       .loop_depth = a->statements[x->stmt].loop_depth,
                                                       .target_loop_id = UINT32_MAX};
    any = true;
  }
  if (any && !hoist_block(sema, a, &fn->body_start, &fn->body_count, 0)) error_out_of_memory(fn->name, s, errors);
  sema->hoist_count = 0;
}
static bool sema_stmt_checked(Sema *sema, DynAstProgram *a, DynAstStmt *st,
                              const DynSource *s, unsigned *errors) {
  uint32_t stmt_id = (uint32_t)(st - a->statements);
  if (st->kind == DYN_STMT_INVALID)
    return false;
  if (st->kind == DYN_STMT_REGION) {
    bool is_fixed = false;
    if (st->expression != DYN_NO_EXPR) {
      if (a->expressions[st->expression].kind == DYN_EXPR_REGION_CONFIG) {
        is_fixed = a->expressions[st->expression].left != DYN_NO_EXPR;
        (void)sema_check_expr(sema, a, st->expression, s, errors, DYN_TYPE_REGION);
        st = &a->statements[stmt_id];
      } else {
        is_fixed = true;
        DynType bt = sema_check_expr(sema, a, st->expression, s, errors, DYN_TYPE_INFER);
        st = &a->statements[stmt_id];
        DynAstSlice *sl = slice_info(a, bt);
        if (bt != DYN_TYPE_ERROR && (!sl || sl->is_const || sl->element != DYN_TYPE_U8))
          sema_error_span(a->expressions[st->expression].span, s, errors,
                     "fixed-buffer region requires a mutable []u8 slice (such as buf[..])");
      }
    }
    bool named = st->name.end_byte > st->name.start_byte;
    if (named) {
      const char *conflict = local_name_conflict(sema, a, st->name, s, true);
      if (!conflict && shadows_global(sema, a, st->name, s))
        conflict = "a region name cannot shadow a global, function or module name";
      if (conflict) sema_error_span(st->name, s, errors, conflict);
    }
    if (!sema_reserve_local(a)) {
      error_out_of_memory(st->span, s, errors);
      return false;
    }
    uint32_t lid = (uint32_t)a->local_count;
    uint32_t rdepth = sema->block_depth + 2;
    st->local_id = lid;
    a->locals[a->local_count++] = (DynAstLocal){
        .name = st->name, .type = DYN_TYPE_REGION, .active = named, .used = true,
        .depth = sema->block_depth + 1, .region_depth = rdepth, .region_owner = UINT32_MAX,
        .owner_function = sema->current_function};
    if (sema->region_depth < 64) {
      sema->region_stack[sema->region_depth].local_id = lid;
      sema->region_stack[sema->region_depth].depth = rdepth;
      sema->region_stack[sema->region_depth].owner_local = UINT32_MAX;
      sema->region_stack[sema->region_depth].is_caller_param = false;
      sema->region_stack[sema->region_depth].is_fixed_buffer = is_fixed;
      ++sema->region_depth;
    } else {
      sema_error_span(st->span, s, errors, "region nesting limit exceeded");
    }
    bool terminated = sema_block(sema, a, st->body_start, st->body_count, s, errors, true);
    if (sema->region_depth > 0) --sema->region_depth;
    a->locals[lid].active = false;
    return terminated;
  }
  if (st->kind == DYN_STMT_IN) {
    DynType tt = sema_check_expr(sema, a, st->expression, s, errors, DYN_TYPE_INFER);
    st = &a->statements[stmt_id];
    bool valid = tt == DYN_TYPE_REGION;
    if (!valid && dyn_type_is_pointer(tt)) {
      DynAstPointer *pi = sema_pointer_info(a, tt);
      valid = pi && !pi->is_const && sema_underlying_type(a, pi->pointee) == DYN_TYPE_REGION;
    }
    if (tt != DYN_TYPE_ERROR && !valid) {
      sema_error_span(st->span, s, errors, "'in' requires a region or mutable *region");
    } else if (tt == DYN_TYPE_REGION && !expr_is_lvalue(a, st->expression)) {
      sema_error_span(st->span, s, errors, "'in' requires an addressable region (such as a named region or struct field)");
    }
    uint32_t owner_local = UINT32_MAX;
    uint32_t target_depth = sema->block_depth + 2;
    if (st->expression != DYN_NO_EXPR) {
      const DynAstExpr *te = &a->expressions[st->expression];
      if (te->kind == DYN_EXPR_NAME && te->integer < a->local_count) {
        target_depth = a->locals[te->integer].region_depth;
        if (target_depth == 0) target_depth = 1;
      } else if (te->kind == DYN_EXPR_FIELD && te->left != DYN_NO_EXPR) {
        owner_local = sema_expr_root_local(a, te->left);
      } else if (te->kind == DYN_EXPR_UNARY && te->op == DYN_OP_ADDRESS &&
                 a->expressions[te->left].kind == DYN_EXPR_FIELD) {
        owner_local = sema_expr_root_local(a, a->expressions[te->left].left);
      }
    }
    if (!sema_reserve_local(a)) {
      error_out_of_memory(st->span, s, errors);
      return false;
    }
    uint32_t lid = (uint32_t)a->local_count;
    st->local_id = lid;
    a->locals[a->local_count++] = (DynAstLocal){
        .type = DYN_TYPE_REGION, .active = false, .used = true,
        .depth = sema->block_depth + 1, .region_depth = target_depth, .region_owner = owner_local,
        .owner_function = sema->current_function};
    if (sema->region_depth < 64) {
      sema->region_stack[sema->region_depth].local_id = lid;
      sema->region_stack[sema->region_depth].depth = target_depth;
      sema->region_stack[sema->region_depth].owner_local = owner_local;
      sema->region_stack[sema->region_depth].is_caller_param = false;
      sema->region_stack[sema->region_depth].is_fixed_buffer = false;
      ++sema->region_depth;
    }
    bool terminated = sema_block(sema, a, st->body_start, st->body_count, s, errors, true);
    if (sema->region_depth > 0) --sema->region_depth;
    return terminated;
  }
  if (st->kind == DYN_STMT_DEFER || st->kind == DYN_STMT_ERRDEFER) {
    if (st->kind == DYN_STMT_ERRDEFER && !sema_type_is_fallible(a, sema->current_return_type))
      sema_error_span(st->span, s, errors, "errdefer is only allowed in a fallible function");
    bool valid = true;
    for (uint32_t i = 0; i < st->body_count; ++i)
      valid = valid_defer_stmt(a, a->children[st->body_start + i], s, errors) &&
              valid;
    ++sema->defer_depth;
    if (valid)
      (void)sema_block(sema, a, st->body_start, st->body_count, s, errors,
                       true);
    --sema->defer_depth;
    return false;
  }
  if (st->kind == DYN_STMT_FAIL) {
    if (!sema_type_is_fallible(a, sema->current_return_type)) {
      sema_error_span(st->span, s, errors, "fail is only allowed in a fallible function (returning T!E, !E, T!, or !)");
      if (st->expression != DYN_NO_EXPR)
        (void)sema_check_expr(sema, a, st->expression, s, errors, DYN_TYPE_INFER);
      return true;
    }
    DynType err_t = a->enums[sema->current_return_type - DYN_TYPE_ENUM_BASE].err_type;
    if (err_t == DYN_TYPE_VOID) {
      if (st->expression != DYN_NO_EXPR) {
        sema_error_span(st->span, s, errors, "untyped fallible function cannot fail with an error value; use bare 'fail'");
        (void)sema_check_expr(sema, a, st->expression, s, errors, DYN_TYPE_INFER);
      }
    } else if (st->expression == DYN_NO_EXPR) {
      sema_error_span(st->span, s, errors, "fallible function must fail with an error value");
    } else {
      DynType value = sema_check_expr(sema, a, st->expression, s, errors, err_t);
      st = &a->statements[stmt_id];
      check_nocopy_value(a, st->expression, s, errors);
      vet_cast(sema, a, s, st->expression, err_t);
      if (sema_returns_local_address(sema, a, st->expression))
        sema_error_span(st->span, s, errors, "error value holds the address of function-local storage");
      else {
        uint32_t vd = 0, vo = UINT32_MAX;
        sema_expr_region_info(sema, a, st->expression, &vd, &vo, 0);
        uint32_t max_ret = a->functions[sema->current_function].in_region ? 1 : 0;
        if (vd > max_ret)
          sema_error_span(st->span, s, errors, "error value escapes its enclosing region");
      }
      if (value != err_t && value != DYN_TYPE_ERROR) {
        if (can_convert(sema, a, value, err_t))
          st->expression = sema_convert_expr(a, st->expression, err_t);
        else
          error_types(a, st->span, s, errors, "fail error type mismatch", err_t, value);
      }
    }
    return true;
  }
  if (st->kind == DYN_STMT_TYPE_ALIAS) {
    const char *conflict = local_name_conflict(sema, a, st->name, s, false);
    if (!conflict && (shadows_global(sema, a, st->name, s) ||
                      sema_find_function(sema, a, st->name, s) != UINT32_MAX))
      conflict = "local type alias cannot shadow a global, function, type, or module name";
    if (conflict) {
      sema_error_span(st->name, s, errors, conflict);
    } else if (sema->local_alias_count < 32 && st->declared_type != DYN_TYPE_ERROR) {
      sema->local_aliases[sema->local_alias_count].name = st->name;
      sema->local_aliases[sema->local_alias_count].type = st->declared_type;
      ++sema->local_alias_count;
    }
    st->kind = DYN_STMT_EXPR;
    st->expression = sema_push_expr(a, (DynAstExpr){.kind = DYN_EXPR_BOOL, .type = DYN_TYPE_BOOL, .boolean = true,
                                                     .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .span = st->span});
    return false;
  }
  if (st->kind == DYN_STMT_ASSERT) {
    /* Checked when the body is: in a generic function, once per instance.
       What remains is a statement that does nothing. */
    DynType type = sema_check_expr(sema, a, st->expression, s, errors, DYN_TYPE_BOOL);
    st = &a->statements[stmt_id];
    if (type != DYN_TYPE_ERROR) {
      int value = type == DYN_TYPE_BOOL ? assert_value(a, st->expression, 0) : -1;
      if (type != DYN_TYPE_BOOL)
        sema_error_span(st->span, s, errors, "#assert condition must be bool");
      else if (value < 0) {
        sema_error_span(st->span, s, errors, "#assert condition must be a compile-time constant");
        note_span(st->span, s, "for a check at run time, call testing.expect(condition, message) from std/testing "
                               "in a test, or panic.assert(condition, message) from core/panic");
      }
      else if (!value) {
        char message[512];
        DynSpan m = st->label;
        bool quoted = m.end_byte > m.start_byte + 1;
        snprintf(message, sizeof(message), "#assert failed%s%.*s", quoted ? ": " : "",
                 quoted ? (int)(m.end_byte - m.start_byte - 2) : 0, quoted ? s->text + m.start_byte + 1 : "");
        /* The prelude's checks (#sqrt of an integer) belong at the call. */
        if (sema_report.has_origin && dyn_reflection_prelude_span(st->span, s)) {
          bool origin = sema_report.has_origin;
          sema_report.has_origin = false;
          sema_error_span(sema_report.origin, s, errors, quoted ? message + strlen("#assert failed: ") : message);
          sema_report.has_origin = origin;
        } else
          sema_error_span(st->span, s, errors, message);
        sema_report.assert_failed = true;
      }
    }
    st->kind = DYN_STMT_EXPR;
    st->expression = sema_push_expr(a, (DynAstExpr){.kind = DYN_EXPR_BOOL, .type = DYN_TYPE_BOOL, .boolean = true,
                                                     .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .span = st->span});
    return false;
  }
  if (st->kind == DYN_STMT_PANIC) {
    DynType bytes_type = sema_intern_slice(a, DYN_TYPE_U8, true);
    DynType value = sema_check_expr(sema, a, st->expression, s, errors, DYN_TYPE_STRING);
    st = &a->statements[stmt_id];
    if (value != DYN_TYPE_STRING && value != bytes_type && value != DYN_TYPE_ERROR) {
      if (can_convert(sema, a, value, bytes_type))
        st->expression = sema_convert_expr(a, st->expression, bytes_type);
      else
        sema_error_span(st->span, s, errors, "#panic message requires str or []const u8");
    }
    return true;
  }
  if (st->kind == DYN_STMT_CASE) {
    /* The subject's type decides mutability, so check the case first. */
    uint32_t sid = (uint32_t)(st - a->statements);
    bool checked = sema_case_v2(sema, a, st, s, errors);
    validate_pointer_case_bindings(a, &a->statements[sid], s, errors);
    return checked;
  }
  if (st->kind == DYN_STMT_RETURN) {
    DynType ret_t = sema_type_is_fallible(a, sema->current_return_type)
                        ? a->enums[sema->current_return_type - DYN_TYPE_ENUM_BASE].ok_type
                        : sema->current_return_type;
    if (ret_t == DYN_TYPE_VOID) {
      if (st->expression != DYN_NO_EXPR) {
        if (!sema_work && a->expressions[st->expression].kind == DYN_EXPR_INT)
          void_return_fix(sema, a, st, s);
        sema_error_span(st->span, s, errors, "void function cannot return a value");
      }
    } else if (st->expression == DYN_NO_EXPR)
      sema_error_span(st->span, s, errors, "non-void function must return a value");
    else {
      DynType value = sema_check_expr(sema, a, st->expression, s, errors, ret_t);
      st = &a->statements[stmt_id];
      if (!sema_work) nocopy_return_fix(a, st->expression, s);
      if (!is_const_slice_borrow(a, st->expression, ret_t))
        check_nocopy_value(a, st->expression, s, errors);
      vet_cast(sema, a, s, st->expression, ret_t);
      if (value != ret_t && value != DYN_TYPE_ERROR) {
        if (can_convert(sema, a, value, ret_t))
          st->expression = sema_convert_expr(a, st->expression, ret_t);
        else
          error_value_types(sema, a, st->span, st->expression, s, errors, "return type mismatch",
                            ret_t, value);
      }
      if (sema_returns_local_address(sema, a, st->expression))
        sema_error_span(st->span, s, errors,
                   "returns the address of function-local storage");
      else if (sema_expr_captures_thread_local(a, st->expression, 0))
        sema_error_span(st->span, s, errors,
                   "returned thread handle escapes its enclosing region (captures function-local stack storage)");
      else {
        uint32_t vd = 0, vo = UINT32_MAX;
        sema_expr_region_info(sema, a, st->expression, &vd, &vo, 0);
        uint32_t max_ret = a->functions[sema->current_function].in_region ? 1 : 0;
        if (vd > max_ret)
          sema_error_span(st->span, s, errors,
                     "returned value escapes its enclosing region");
      }
    }
    return true;
  }
  if (st->kind == DYN_STMT_YIELD) {
    if (sema->yield_depth == 0) {
      sema_error_span(st->span, s, errors,
                      "`yield` can only be used inside a value-producing `catch`, `if`, or `case` expression");
      return true;
    }
    uint32_t fi = sema->yield_depth - 1;
    if (sema->defer_depth > sema->yield_stack[fi].defer_depth) {
      sema_error_span(st->span, s, errors, "cannot `yield` across a `defer` block");
      return true;
    }
    if (sema->yield_stack[fi].forbid_yield) {
      sema_error_span(st->span, s, errors,
                      "cannot `yield` a value from a void or discarded `catch` block");
      return true;
    }
    if (st->expression == DYN_NO_EXPR) {
      sema_error_span(st->span, s, errors, "`yield` requires a value");
      sema->yield_stack[fi].saw_error = true;
      return true;
    }
    DynType want = sema->yield_stack[fi].expected != DYN_TYPE_INFER
                       ? sema->yield_stack[fi].expected
                       : sema->yield_stack[fi].inferred_untyped
                             ? DYN_TYPE_INFER
                             : sema->yield_stack[fi].inferred;
    bool is_untyped_num = untyped_numeric_literal(sema, a, st->expression, s);
    DynType value = sema_check_expr(sema, a, st->expression, s, errors, want);
    st = &a->statements[stmt_id];
    if (want == DYN_TYPE_INFER || !is_const_slice_borrow(a, st->expression, want))
      check_nocopy_value(a, st->expression, s, errors);
    if (want != DYN_TYPE_INFER) vet_cast(sema, a, s, st->expression, want);
    if (value == DYN_TYPE_VOID) {
      sema_error_span(st->span, s, errors, "cannot `yield` a void value");
      sema->yield_stack[fi].saw_error = true;
      return true;
    }
    if (value == DYN_TYPE_ERROR) {
      sema->yield_stack[fi].saw_error = true;
      return true;
    }
    struct SemaYieldFrame *frame = &sema->yield_stack[fi];
    frame->has_yield = true;
    if (frame->expected != DYN_TYPE_INFER) {
      if (value != frame->expected) {
        if (can_convert(sema, a, value, frame->expected))
          st->expression = sema_convert_expr(a, st->expression, frame->expected);
        else
          error_value_types(sema, a, st->span, st->expression, s, errors,
                            "yield type mismatch", frame->expected, value);
      }
    } else if (frame->inferred == DYN_TYPE_INFER) {
      frame->inferred = value;
      frame->inferred_untyped = is_untyped_num;
    } else if (frame->inferred_untyped && !is_untyped_num && numeric(sema, value)) {
      frame->inferred = value;
      frame->inferred_untyped = false;
    } else if (value != frame->inferred) {
      if (can_convert(sema, a, value, frame->inferred)) {
        st->expression = sema_convert_expr(a, st->expression, frame->inferred);
      } else if (can_convert(sema, a, frame->inferred, value)) {
        frame->inferred = value;
        frame->inferred_untyped = frame->inferred_untyped && is_untyped_num;
      } else {
        error_value_types(sema, a, st->span, st->expression, s, errors,
                          "branch type mismatch", frame->inferred, value);
      }
    } else if (!is_untyped_num) {
      frame->inferred_untyped = false;
    }
    if (sema_yields_inner_local_address(sema, a, st->expression, frame->block_depth)) {
      sema_error_span(st->span, s, errors,
                      "yielded value takes the address of storage local to this block");
    } else {
      uint32_t vd = 0, vo = UINT32_MAX;
      sema_expr_region_info(sema, a, st->expression, &vd, &vo, 0);
      if (vd > frame->region_depth)
        sema_error_span(st->span, s, errors, "yielded value escapes its enclosing region");
    }
    if (!sema_record_yield_stmt(sema, stmt_id))
      error_out_of_memory(st->span, s, errors);
    return true;
  }
  if (st->kind == DYN_STMT_EXPR) {
    DynType value =
        sema_check_expr(sema, a, st->expression, s, errors, DYN_TYPE_INFER);
    st = &a->statements[stmt_id];
    DynExprKind ek = st->expression != DYN_NO_EXPR ? a->expressions[st->expression].kind : DYN_EXPR_INT;
    if (value != DYN_TYPE_VOID &&
        value != DYN_TYPE_ERROR &&
        ek != DYN_EXPR_SET && ek != DYN_EXPR_REMOVE)
      sema_error_span(st->span, s, errors,
                 "discard non-void call result with '_ = call()'");
    return false;
  }
  if (st->kind == DYN_STMT_BREAK || st->kind == DYN_STMT_CONTINUE) {
    (void)resolve_loop_control(sema, a, st, s, errors);
    return true;
  }
  if (st->kind == DYN_STMT_IF && st->is_comptime)
    return sema_expand_comptime_if(sema, a, (uint32_t)(st - a->statements), s, errors);
  if (st->kind == DYN_STMT_FOR && st->is_comptime)
    return sema_expand_comptime_for(sema, a, (uint32_t)(st - a->statements), s, errors);
  if (st->kind == DYN_STMT_IF || st->kind == DYN_STMT_FOR) {
    if (st->kind == DYN_STMT_FOR && st->for_range) {
      /* A typed binding sets both bounds. Otherwise a literal bound adapts to
         the other bound, so `0..count` takes count's type, and all-literal
         ranges count in usize. Bounds evaluate once, in order. */
      DynType type;
      bool first_literal = range_bound_literal(sema, a, st->target, s),
           last_literal = range_bound_literal(sema, a, st->expression, s);
      if (st->declared_type != DYN_TYPE_INFER) {
        type = st->declared_type;
        DynType lt = sema_check_expr(sema, a, st->target, s, errors, type);
        st = &a->statements[stmt_id];
        DynType rt = sema_check_expr(sema, a, st->expression, s, errors, type);
        st = &a->statements[stmt_id];
        if (lt != type && lt != DYN_TYPE_ERROR && can_convert(sema, a, lt, type)) {
          st->target = sema_convert_expr(a, st->target, type); lt = type;
        }
        if (rt != type && rt != DYN_TYPE_ERROR && can_convert(sema, a, rt, type)) {
          st->expression = sema_convert_expr(a, st->expression, type); rt = type;
        }
        if (lt != type || rt != type) type = DYN_TYPE_ERROR;
      } else if (first_literal && last_literal) {
        /* An untyped all-literal range counts in usize, whatever the body
           does with the binding: write `for i: i32 in` for another type. */
        if (a->expressions[st->target].kind == DYN_EXPR_UNARY ||
            a->expressions[st->expression].kind == DYN_EXPR_UNARY) {
          sema_error_span(st->span, s, errors,
                     "negative literal range needs a typed binding, such as 'for i: i32 in'");
          return false;
        }
        type = DYN_TYPE_USIZE;
        DynType lt = sema_check_expr(sema, a, st->target, s, errors, type);
        st = &a->statements[stmt_id];
        DynType rt = sema_check_expr(sema, a, st->expression, s, errors, type);
        st = &a->statements[stmt_id];
        if (lt != type || rt != type)
          type = DYN_TYPE_ERROR;
      } else if (first_literal) {
        type = sema_check_expr(sema, a, st->expression, s, errors, DYN_TYPE_INFER);
        st = &a->statements[stmt_id];
        DynType lt = sema_check_expr(sema, a, st->target, s, errors, type);
        st = &a->statements[stmt_id];
        if (lt != type && lt != DYN_TYPE_ERROR && can_convert(sema, a, lt, type)) {
          st->target = sema_convert_expr(a, st->target, type); lt = type;
        }
        if (lt != type) type = DYN_TYPE_ERROR;
      } else {
        DynType lt = sema_check_expr(sema, a, st->target, s, errors, DYN_TYPE_INFER);
        st = &a->statements[stmt_id];
        DynType rt = sema_check_expr(sema, a, st->expression, s, errors, lt);
        st = &a->statements[stmt_id];
        if (lt == rt) {
          type = lt;
        } else if (lt != DYN_TYPE_ERROR && rt != DYN_TYPE_ERROR && sema_integer(sema, lt) && sema_integer(sema, rt)) {
          if (lossless(sema, rt, lt)) {
            st->expression = sema_convert_expr(a, st->expression, lt);
            type = lt;
          } else if (lossless(sema, lt, rt)) {
            st->target = sema_convert_expr(a, st->target, rt);
            type = rt;
          } else {
            type = DYN_TYPE_ERROR;
          }
        } else {
          type = DYN_TYPE_ERROR;
        }
      }
      if (type == DYN_TYPE_ERROR || !sema_integer(sema, type)) {
        sema_error_span(st->span, s, errors,
                   "range bounds require the same integer type");
        return false;
      }
      if (st->for_pointer) {
        sema_error_span(st->span, s, errors,
                   "range for-in binds values; remove the pointer binding");
        return false;
      }
      bool is_discard = sema_discard_name(st->name, s);
      if (!is_discard && local_name_conflict(sema, a, st->name, s, true)) {
        sema_error_span(st->name, s, errors, local_name_conflict(sema, a, st->name, s, true));
        return false;
      }
      if (!sema_reserve_local(a)) {
        error_out_of_memory(st->span, s, errors);
        return false;
      }
      st->local_id = (uint32_t)a->local_count;
      a->locals[a->local_count++] =
          (DynAstLocal){.name = st->name,
                        .type = type,
                        .active = !is_discard,
                        .used = is_discard,
                        .depth = sema->block_depth + 1,
                        .loop_variable = true,
                        .owner_function = sema->current_function};
      bool pushed = push_loop(sema, a, stmt_id, s, errors);
      (void)sema_block(sema, a, st->body_start, st->body_count, s, errors,
                       true);
      st = &a->statements[stmt_id];
      if (pushed)
        pop_loop(sema);
      a->locals[st->local_id].active = false;
      return false;
    }
    if (st->kind == DYN_STMT_FOR && st->declared_type != DYN_TYPE_INFER) {
      sema_error_span(st->span, s, errors, "only a range for-in takes a typed binding");
      return false;
    }
    if (st->kind == DYN_STMT_FOR && st->target != DYN_NO_EXPR) {
      DynType collection =
          sema_check_expr(sema, a, st->target, s, errors, DYN_TYPE_INFER);
      st = &a->statements[stmt_id];
      DynAstArray *ar = array_info(a, collection);
      DynAstSlice *sl = slice_info(a, collection);
      DynAstStruct *da = sema_dyn_array_info(a, collection);
      DynAstStruct *mp = sema_map_info(a, collection);
      DynAstPointer *dpi = sema_pointer_info(a, collection);
      bool da_const = false;
      if (!da && !mp && dpi) {
        if (sema_dyn_array_info(a, dpi->pointee)) {
          da = sema_dyn_array_info(a, dpi->pointee);
          da_const = dpi->is_const;
        } else if (sema_map_info(a, dpi->pointee)) {
          mp = sema_map_info(a, dpi->pointee);
          da_const = dpi->is_const;
        }
      }
      if (mp) {
        if (!st->for_index && st->for_pointer) {
          sema_error_span(st->span, s, errors, "map keys cannot be mutated by pointer; write 'for k, *v in m' to mutate values");
          return false;
        }
        bool key_discard = sema_discard_name(st->name, s);
        bool val_discard = st->for_index && sema_discard_name(st->index_name, s);
        if (!key_discard && local_name_conflict(sema, a, st->name, s, true)) {
          sema_error_span(st->name, s, errors, local_name_conflict(sema, a, st->name, s, true));
          return false;
        }
        if (st->for_index && !val_discard && local_name_conflict(sema, a, st->index_name, s, true)) {
          sema_error_span(st->index_name, s, errors, local_name_conflict(sema, a, st->index_name, s, true));
          return false;
        }
        if (st->for_index && !key_discard && !val_discard && dyn_span_text_equal(st->name, st->index_name, s)) {
          sema_error_span(st->index_name, s, errors, "the key and value bindings need different names");
          return false;
        }
        bool room = sema_reserve_local(a);
        if (room && st->for_index) { ++a->local_count; room = sema_reserve_local(a); --a->local_count; }
        if (!room) { error_out_of_memory(st->span, s, errors); return false; }
        DynType key_t = mp->key_type, val_t = mp->val_type;
        bool is_c = da_const || sema_lvalue_const(a, st->target);
        DynType val_bind = st->for_pointer ? sema_intern_pointer(a, val_t, is_c) : val_t;
        if (st->for_index && !st->for_pointer && !val_discard && sema_type_is_nocopy(a, val_t, 0)) {
          char vname[256];
          sema_display_type_name(a, val_t, s, vname, sizeof(vname));
          sema_error_format(st->index_name, s, errors,
                       "cannot copy nocopy map value '%s' in for-in loop; use 'for k, *%.*s in ...'",
                       vname, (int)(st->index_name.end_byte - st->index_name.start_byte),
                       s->text + st->index_name.start_byte);
        }
        st->local_id = (uint32_t)a->local_count;
        a->locals[a->local_count++] =
            (DynAstLocal){.name = st->name, .type = key_t, .active = !key_discard, .used = key_discard,
                          .depth = sema->block_depth + 1, .loop_variable = true,
                          .owner_function = sema->current_function};
        if (st->for_index)
          a->locals[a->local_count++] =
              (DynAstLocal){.name = st->index_name, .type = val_bind, .active = !val_discard, .used = val_discard,
                            .depth = sema->block_depth + 1, .loop_variable = true,
                            .owner_function = sema->current_function};
        bool pushed = push_loop(sema, a, stmt_id, s, errors);
        bool locked = sema->iter_lock_depth < 32;
        if (locked) {
          sema->iter_locks[sema->iter_lock_depth].target = st->target;
          sema->iter_locks[sema->iter_lock_depth].is_map = true;
          ++sema->iter_lock_depth;
        }
        (void)sema_block(sema, a, st->body_start, st->body_count, s, errors, true);
        st = &a->statements[stmt_id];
        if (locked) --sema->iter_lock_depth;
        if (pushed) pop_loop(sema);
        a->locals[st->local_id].active = false;
        if (st->for_index) a->locals[st->local_id + 1].active = false;
        return false;
      }
      bool is_str = collection == DYN_TYPE_STRING;
      if (!ar && !sl && !da && !is_str) {
        if (collection != DYN_TYPE_ERROR)
          sema_error_span(st->span, s, errors,
                     "for-in requires an array, a slice, a [..]T, a map[K]V, a str or a range");
        return false;
      }
      if (st->for_pointer && ar) {
        DynExprKind k = a->expressions[st->target].kind;
        if (k != DYN_EXPR_NAME && k != DYN_EXPR_GLOBAL && k != DYN_EXPR_FIELD &&
            k != DYN_EXPR_INDEX && k != DYN_EXPR_UNARY) {
          sema_error_span(
              st->span, s, errors,
              "pointer for-in over array requires assignable collection");
          return false;
        }
      }
      bool elem_discard = sema_discard_name(st->name, s);
      bool idx_discard = st->for_index && sema_discard_name(st->index_name, s);
      if (!elem_discard && local_name_conflict(sema, a, st->name, s, true)) {
        sema_error_span(st->name, s, errors, local_name_conflict(sema, a, st->name, s, true));
        return false;
      }
      if (st->for_index && !idx_discard && local_name_conflict(sema, a, st->index_name, s, true)) {
        sema_error_span(st->index_name, s, errors, local_name_conflict(sema, a, st->index_name, s, true));
        return false;
      }
      if (st->for_index && !elem_discard && !idx_discard && dyn_span_text_equal(st->name, st->index_name, s)) {
        sema_error_span(st->index_name, s, errors, "the element and the index need different names");
        return false;
      }
      bool room = sema_reserve_local(a);
      if (room && st->for_index) {
        /* The index local takes the next slot after the element. */
        ++a->local_count;
        room = sema_reserve_local(a);
        --a->local_count;
      }
      if (!room) {
        error_out_of_memory(st->span, s, errors);
        return false;
      }
      DynType element = da ? da->elem_type : ar ? ar->element : sl ? sl->element : DYN_TYPE_U8,
              binding =
                  st->for_pointer
                      ? sema_intern_pointer(
                            a, element, is_str ? true : da ? (da_const || sema_lvalue_const(a, st->target)) : sl ? sl->is_const : sema_lvalue_const(a, st->target))
                      : element;
      if (!st->for_pointer && !elem_discard && sema_type_is_nocopy(a, element, 0)) {
        char ename[256];
        sema_display_type_name(a, element, s, ename, sizeof(ename));
        sema_error_format(st->name, s, errors,
                     "cannot copy nocopy type '%s' in for-in loop; use 'for *%.*s in ...'",
                     ename, (int)(st->name.end_byte - st->name.start_byte),
                     s->text + st->name.start_byte);
      }
      if (binding == DYN_TYPE_ERROR) {
        error_out_of_memory(st->span, s, errors);
        return false;
      }
      st->local_id = (uint32_t)a->local_count;
      a->locals[a->local_count++] =
          (DynAstLocal){.name = st->name,
                        .type = binding,
                        .active = !elem_discard,
                        .used = elem_discard,
                        .depth = sema->block_depth + 1,
                        .loop_variable = true,
                        .owner_function = sema->current_function};
      if (st->for_index)
        a->locals[a->local_count++] =
            (DynAstLocal){.name = st->index_name,
                          .type = DYN_TYPE_USIZE,
                          .active = !idx_discard,
                          .used = idx_discard,
                          .depth = sema->block_depth + 1,
                          .loop_variable = true,
                          .owner_function = sema->current_function};
      bool pushed = push_loop(sema, a, stmt_id, s, errors);
      bool lock_da = da != NULL;
      if (!lock_da && sl && st->target != DYN_NO_EXPR &&
          a->expressions[st->target].kind == DYN_EXPR_SLICE &&
          a->expressions[st->target].left != DYN_NO_EXPR) {
        DynType sbase = a->expressions[a->expressions[st->target].left].type;
        if (dyn_type_is_pointer(sbase)) sbase = a->pointers[sbase - DYN_TYPE_POINTER_BASE].pointee;
        lock_da = sema_dyn_array_info(a, sbase) != NULL;
      }
      bool locked = lock_da && sema->iter_lock_depth < 32;
      if (locked) {
        sema->iter_locks[sema->iter_lock_depth].target = st->target;
        sema->iter_locks[sema->iter_lock_depth].is_map = false;
        ++sema->iter_lock_depth;
      }
      (void)sema_block(sema, a, st->body_start, st->body_count, s, errors,
                       true);
      st = &a->statements[stmt_id];
      if (locked) --sema->iter_lock_depth;
      if (pushed)
        pop_loop(sema);
      a->locals[st->local_id].active = false;
      if (st->for_index) a->locals[st->local_id + 1].active = false;
      return false;
    }
    uint32_t saved_cond_locals = sema->cond_local_count;
    bool saved_in_cond = sema->in_cond_and;
    bool saved_in_ne = sema->in_if_ne_guard;
    sema->in_cond_and = st->expression != DYN_NO_EXPR && !st->bare_block;
    sema->in_if_ne_guard = st->kind == DYN_STMT_IF && st->expression != DYN_NO_EXPR && !st->bare_block;
    DynType condition =
        st->expression == DYN_NO_EXPR
            ? DYN_TYPE_BOOL
            : sema_check_expr(sema, a, st->expression, s, errors, DYN_TYPE_BOOL);
    st = &a->statements[stmt_id];
    sema->in_cond_and = saved_in_cond;
    sema->in_if_ne_guard = saved_in_ne;
    uint32_t ne_bind_local = UINT32_MAX;
    if (st->kind == DYN_STMT_IF && !st->bare_block && st->expression != DYN_NO_EXPR &&
        a->expressions[st->expression].kind == DYN_EXPR_BINARY &&
        a->expressions[st->expression].op == DYN_OP_NE &&
        a->expressions[st->expression].enum_match &&
        a->expressions[st->expression].catch_local != UINT32_MAX) {
      ne_bind_local = a->expressions[st->expression].catch_local;
    }
    if (condition != DYN_TYPE_BOOL && condition != DYN_TYPE_ERROR) {
      const char *msg = "control-flow condition requires bool";
      if (sema_integer(sema, condition))
        msg = "control-flow condition requires bool; write 'x != 0'";
      else if (dyn_type_is_pointer(sema_underlying_type(a, condition)) ||
               sema_underlying_type(a, condition) == DYN_TYPE_RAWPTR ||
               sema_underlying_type(a, condition) == DYN_TYPE_CSTR)
        msg = "control-flow condition requires bool; write 'x != nil'";
      else if (dyn_type_is_slice(sema_underlying_type(a, condition)))
        msg = "control-flow condition requires bool; write 'x.len != 0'";
      sema_error_span(st->span, s, errors, msg);
    }
    if (st->kind == DYN_STMT_FOR) st->for_broken = false;
    bool pushed = st->kind == DYN_STMT_FOR && push_loop(sema, a, stmt_id, s, errors);
    bool body =
        sema_block(sema, a, st->body_start, st->body_count, s, errors, true);
    st = &a->statements[stmt_id];
    if (pushed)
      pop_loop(sema);
    for (uint32_t ci = saved_cond_locals; ci < sema->cond_local_count; ++ci) {
      a->locals[sema->cond_locals[ci]].active = false;
      sema_clear_borrows_for(sema, sema->cond_locals[ci]);
    }
    sema->cond_local_count = saved_cond_locals;
    if (st->kind == DYN_STMT_FOR) {
      /* for { } with no break leaves only through return or a panic. */
      sema->last_endless = st->expression == DYN_NO_EXPR && !st->for_broken;
      return false;
    }
    if (st->bare_block)
      return body;
    if (ne_bind_local != UINT32_MAX) {
      bool ne_is_ptr = a->expressions[st->expression].pointer_binding;
      uint32_t ne_root = ne_is_ptr ? sema_expr_root_local(a, a->expressions[st->expression].left) : UINT32_MAX;
      if (st->else_count) {
        a->locals[ne_bind_local].active = true;
        a->locals[ne_bind_local].depth = sema->block_depth + 1;
        if (ne_is_ptr) sema_record_borrow_kind(sema, ne_bind_local, ne_root, true);
        bool other = sema_block(sema, a, st->else_start, st->else_count, s, errors, true);
        a->locals[ne_bind_local].active = false;
        if (ne_is_ptr) sema_clear_borrows_for(sema, ne_bind_local);
        return body && other;
      }
      if (!body) {
        sema_error_span(st->span, s, errors,
                   "payload binding in 'if x != .Variant(v)' without 'else' requires the body to exit via return, fail, break, continue, or #panic");
      }
      a->locals[ne_bind_local].active = true;
      a->locals[ne_bind_local].depth = sema->block_depth;
      if (ne_is_ptr) sema_record_borrow_kind(sema, ne_bind_local, ne_root, true);
      return false;
    }
    bool other = st->else_count && sema_block(sema, a, st->else_start,
                                              st->else_count, s, errors, true);
    st = &a->statements[stmt_id];
    return st->else_count && body && other;
  }
  if (st->kind == DYN_STMT_LOCAL) {
    const char *conflict = local_name_conflict(sema, a, st->name, s, false);
    if (!conflict && shadows_global(sema, a, st->name, s))
      conflict = "a local cannot shadow a global, function or module name";
    if (conflict) {
      sema_error_span(st->name, s, errors, conflict);
      return false;
    }
    DynType type = st->declared_type;
    if (type == DYN_TYPE_INFER && st->expression == DYN_NO_EXPR) {
      sema_error_span(st->span, s, errors, "inferred local requires initializer");
      return false;
    }
    /* p: Player starts as Player{}, so declared fields take their defaults. */
    if (st->expression == DYN_NO_EXPR && sema_struct_has_defaults(a, type, 0))
      st->expression = sema_fresh_struct(a, type, st->span);
    DynExprId pristine = DYN_NO_EXPR;
    if (st->expression != DYN_NO_EXPR && st->is_const && type == DYN_TYPE_INFER &&
        untyped_constant(sema, a, st->expression, s, 0))
      pristine = copy_untyped(a, st->expression);
    DynExprId literal = DYN_NO_EXPR;
    if (st->expression != DYN_NO_EXPR && type == DYN_TYPE_INFER && !st->is_const &&
        a->expressions[st->expression].kind == DYN_EXPR_INT)
      literal = st->expression;
    if (st->expression != DYN_NO_EXPR) {
      DynType value = sema_check_expr(sema, a, st->expression, s, errors, type);
      st = &a->statements[stmt_id];
      if (type == DYN_TYPE_INFER || !is_const_slice_borrow(a, st->expression, type))
        check_nocopy_value(a, st->expression, s, errors);
      if (type != DYN_TYPE_INFER)
        vet_cast(sema, a, s, st->expression, type);
      if (type == DYN_TYPE_INFER)
        type = value;
      else if (value != type && value != DYN_TYPE_ERROR) {
        if (can_convert(sema, a, value, type))
          st->expression = sema_convert_expr(a, st->expression, type);
        else
          error_value_types(sema, a, st->span, st->expression, s, errors, "initializer type mismatch", type,
                            value);
      }
    }
    if (type == DYN_TYPE_VOID) {
      sema_error_span(st->span, s, errors, "local cannot have void type");
      type = DYN_TYPE_ERROR;
    }
    if (st->is_const && st->expression != DYN_NO_EXPR && type != DYN_TYPE_ERROR &&
        !a->expressions[st->expression].boolean_reflection &&
        !compile_time_expr(a, st->expression, s, NULL)) {
      SEMA_SERIAL_ONLY(return false);
      unsigned ctfe_err = 0;
      DynExprId mat = DYN_NO_EXPR;
      if (sema_ctfe_eval_expr(sema, a, st->expression, type, s, &ctfe_err, &mat) && mat != DYN_NO_EXPR) {
        st = &a->statements[stmt_id];
        st->expression = mat;
      }
    }
    /* A local whose type failed is still declared, with the error type, so
       its later uses are not reported again as unknown names. */
    if (!sema_reserve_local(a)) {
      error_out_of_memory(st->span, s, errors);
      return false;
    }
    st->local_id = (uint32_t)a->local_count;
    uint32_t val_rdepth = 0, val_rowner = UINT32_MAX;
    if (st->expression != DYN_NO_EXPR) {
      sema_expr_region_info(sema, a, st->expression, &val_rdepth, &val_rowner, 0);
      if (val_rdepth >= 1000) {
        sema_error_span(st->span, s, errors,
                   "cannot store borrowed reference from a temporary region-owning struct in a local; bind the struct to a local first or use 'mem.clone(...)'");
        val_rdepth = 0;
      }
    }
    bool captures_tl = st->expression != DYN_NO_EXPR &&
                       sema_expr_captures_thread_local(a, st->expression, 0);
    bool has_cinit = st->is_const && st->expression != DYN_NO_EXPR;
    bool is_static_typeof = false;
    DynType ctof_type = DYN_TYPE_ERROR;
    if (st->expression != DYN_NO_EXPR && st->expression < a->expression_count) {
      const DynAstExpr *ie = &a->expressions[st->expression];
      if (ie->kind == DYN_EXPR_STRUCT && ie->boolean_reflection &&
          ie->item_count == 18 && ie->item_start < a->item_count) {
        DynExprId id_e = a->items[ie->item_start].expression;
        if (id_e < a->expression_count && a->expressions[id_e].kind == DYN_EXPR_INT) {
          is_static_typeof = true;
          ctof_type = (DynType)a->expressions[id_e].integer;
        }
      }
    }
    bool has_ctof = has_cinit && is_static_typeof;
    a->locals[a->local_count++] =
        (DynAstLocal){.name = st->name,
                      .type = type,
                      .active = true,
                      .is_const = st->is_const,
                      .has_const_init = has_cinit,
                      .has_const_typeof = has_ctof,
                      .from_static_typeof = is_static_typeof,
                      .const_init = has_cinit ? st->expression : DYN_NO_EXPR,
                      .const_typeof_type = ctof_type,
                      .thread_local_capture = captures_tl,
                      .depth = sema->block_depth,
                      .region_depth = val_rdepth,
                      .region_owner = val_rowner,
                      .has_untyped = pristine != DYN_NO_EXPR,
                      .untyped = pristine,
                      .from_literal = literal != DYN_NO_EXPR,
                      .literal = literal,
                      .owner_function = sema->current_function};
    if (st->expression != DYN_NO_EXPR && a->expressions[st->expression].kind == DYN_EXPR_CALL) {
      DynType held = sema_underlying_type(a, type);
      a->locals[st->local_id].from_call = dyn_type_is_pointer(held) || dyn_type_is_slice(held);
    }
    if (st->expression != DYN_NO_EXPR && sema_type_has_pointers(a, type, 0)) {
      sema_record_expr_borrows(sema, a, st->local_id, st->expression, 0);
    }
    return false;
  }
  if (st->target != DYN_NO_EXPR) {
    bool field_shift = st->assignment_op == DYN_OP_SHL || st->assignment_op == DYN_OP_SHR;
    DynType target = sema_check_expr(sema, a, st->target, s, errors, DYN_TYPE_INFER);
    st = &a->statements[stmt_id];
    bool f_simd_bcast = st->assignment_op != DYN_OP_NONE && dyn_type_is_simd(target) &&
        (st->assignment_op == DYN_OP_ADD || st->assignment_op == DYN_OP_SUB || st->assignment_op == DYN_OP_MUL ||
         (st->assignment_op == DYN_OP_DIV && dyn_simd_is_float(target)) ||
         (!dyn_simd_is_float(target) &&
          (st->assignment_op == DYN_OP_BIT_AND || st->assignment_op == DYN_OP_BIT_OR || st->assignment_op == DYN_OP_BIT_XOR)));
    bool f_rhs_lit = st->expression != DYN_NO_EXPR &&
        (a->expressions[st->expression].kind == DYN_EXPR_INT || a->expressions[st->expression].kind == DYN_EXPR_FLOAT ||
         (a->expressions[st->expression].kind == DYN_EXPR_UNARY && a->expressions[st->expression].op == DYN_OP_NEG &&
          a->expressions[st->expression].left != DYN_NO_EXPR &&
          (a->expressions[a->expressions[st->expression].left].kind == DYN_EXPR_INT ||
           a->expressions[a->expressions[st->expression].left].kind == DYN_EXPR_FLOAT)));
    DynType value = sema_check_expr(sema, a, st->expression, s, errors,
                               field_shift ? DYN_TYPE_USIZE
                               : (f_simd_bcast && f_rhs_lit) ? dyn_simd_elem(target) : target);
    st = &a->statements[stmt_id];
    check_nocopy_value(a, st->expression, s, errors);
    if (sema_global_storage(a, st->target) &&
        (sema_returns_local_address(sema, a, st->expression) ||
         (sema_underlying_type(a, target) == DYN_TYPE_ANY && value != DYN_TYPE_ANY && value != DYN_TYPE_ERROR)))
      sema_error_span(st->span, s, errors, "stores the address of function-local storage in a global");
    else if (sema_returns_local_address(sema, a, st->expression) ||
             (sema_underlying_type(a, target) == DYN_TYPE_ANY && value != DYN_TYPE_ANY && value != DYN_TYPE_ERROR))
      sema_vet_local_escape(sema, a, s, st);
    {
      uint32_t vd = 0, vo = UINT32_MAX;
      sema_expr_region_info(sema, a, st->expression, &vd, &vo, 0);
      if (vd > 0) {
        if (sema_global_storage(a, st->target)) {
          sema_error_span(st->span, s, errors, "cannot store region-allocated value into a global");
        } else {
          uint32_t t_local = UINT32_MAX;
          DynExprId walk = st->target;
          for (unsigned d = 0; d < 32 && walk != DYN_NO_EXPR && walk < a->expression_count; ++d) {
            if (a->expressions[walk].kind == DYN_EXPR_NAME) { t_local = (uint32_t)a->expressions[walk].integer; break; }
            if (a->expressions[walk].kind == DYN_EXPR_FIELD || a->expressions[walk].kind == DYN_EXPR_INDEX ||
                (a->expressions[walk].kind == DYN_EXPR_UNARY &&
                 (a->expressions[walk].op == DYN_OP_DEREF || a->expressions[walk].op == DYN_OP_ADDRESS))) {
              walk = a->expressions[walk].left;
              continue;
            }
            break;
          }
          if (vo != UINT32_MAX) {
            if (t_local != vo)
              sema_error_span(st->span, s, errors, "cannot store value allocated in one entity's region into another target");
          } else {
            uint32_t td = (t_local != UINT32_MAX && t_local < a->local_count)
                              ? (a->locals[t_local].depth + 1)
                              : 0;
            /* Function parameters have depth 0 (caller's scope): allow storing depth <= 1 if fn is `in region`. */
            bool is_param = false;
            if (t_local != UINT32_MAX && sema->current_function < a->function_count) {
              const DynAstFn *cf = &a->functions[sema->current_function];
              for (uint32_t pi = 0; pi < cf->param_count; ++pi)
                if (a->params[cf->param_start + pi].local_id == t_local) is_param = true;
            }
            if (is_param) td = a->functions[sema->current_function].in_region ? 1 : 0;
            if (vd > td)
              sema_error_span(st->span, s, errors, "value escapes its enclosing region into an outer target");
          }
        }
      }
    }
    if (target != DYN_TYPE_ERROR && !expr_is_lvalue(a, st->target))
      sema_error_span(st->span, s, errors, "assignment target is not assignable");
    if (!field_shift)
      vet_cast(sema, a, s, st->expression, target);
    if (sema_lvalue_const(a, st->target)) {
      /* s[0] = 'H' on a string: the reader wrote no pointer. */
      const DynAstExpr *written = &a->expressions[st->target];
      DynAstSlice *text = written->kind == DYN_EXPR_INDEX ? slice_info(a, a->expressions[written->left].type) : NULL;
      bool is_str_idx = written->kind == DYN_EXPR_INDEX && a->expressions[written->left].type == DYN_TYPE_STRING;
      if (is_str_idx || (text && text->is_const && text->element == DYN_TYPE_U8)) {
        sema_error_span(st->span, s, errors,
                   is_str_idx ? "a str is read-only: a string's bytes cannot be changed in place"
                              : "a []const u8 is read-only: a string's bytes cannot be changed in place");
        DynSpan view = a->expressions[written->left].span;
        int length = (int)(view.end_byte - view.start_byte);
        const char *name = length > 64 ? "text" : s->text + view.start_byte;
        int nlen = length > 64 ? 4 : length;
        char note[320];
        if (is_str_idx) {
          snprintf(note, sizeof(note),
                   "copy its bytes into a mutable []u8 buffer and change the copy, e.g. "
                   "buf := #alloc_many(u8, %.*s.len); _ = slice.copy(buf, #cast([]const u8, %.*s))",
                   nlen, name, nlen, name);
        } else {
          snprintf(note, sizeof(note),
                   "copy it into a mutable []u8 buffer and change the copy, e.g. "
                   "buf := #alloc_many(u8, %.*s.len); _ = slice.copy(buf, %.*s)",
                   nlen, name, nlen, name);
        }
        note_span(st->span, s, note);
      } else
        sema_error_span(st->span, s, errors, "assignment through *const pointer");
    }
    if (field_shift) {
      if (target != DYN_TYPE_ERROR && value != DYN_TYPE_ERROR) {
        if (!sema_integer(sema, target) || !sema_integer(sema, value) || signed_int(sema, value))
          sema_error_span(st->span, s, errors, "shift count requires unsigned integer");
        else {
          ConstantUInt rhs = constant_uint(a, st->expression);
          if (rhs.valid && rhs.value >= bits(sema, target))
            sema_error_format(st->span, s, errors,
                         "invalid constant shift count: %llu shifts every bit out of a %u-bit value (counts 0 to %u)",
                         (unsigned long long)rhs.value, bits(sema, target), bits(sema, target) - 1);
        }
      }
    } else if (value != target && value != DYN_TYPE_ERROR &&
               target != DYN_TYPE_ERROR) {
      if (f_simd_bcast && numeric(sema, value) &&
          (value == dyn_simd_elem(target) || lossless(sema, value, dyn_simd_elem(target)))) {
        DynExprId r = st->expression;
        if (value != dyn_simd_elem(target)) r = sema_convert_expr(a, r, dyn_simd_elem(target));
        st->expression = sema_typed_cast(a, r, target, st->span);
      } else if ((can_convert(sema, a, value, target) && st->assignment_op == DYN_OP_NONE) ||
          compound_widens(sema, st->assignment_op, value, target))
        st->expression = sema_convert_expr(a, st->expression, target);
      else
        error_value_types(sema, a, st->span, st->expression, s, errors, "field assignment type mismatch",
                          target, value);
    }
    if (st->assignment_op != DYN_OP_NONE) {
      bool valid = numeric(sema, target) && (st->assignment_op >= DYN_OP_ADD &&
                                             st->assignment_op <= DYN_OP_REM);
      valid = valid ||
              (sema_integer(sema, target) && (st->assignment_op == DYN_OP_BIT_AND ||
                                         st->assignment_op == DYN_OP_BIT_OR ||
                                         st->assignment_op == DYN_OP_BIT_XOR ||
                                         st->assignment_op == DYN_OP_SHL ||
                                         st->assignment_op == DYN_OP_SHR));
      valid = valid || (target == DYN_TYPE_BOOL &&
                        (st->assignment_op == DYN_OP_BIT_AND ||
                         st->assignment_op == DYN_OP_BIT_OR ||
                         st->assignment_op == DYN_OP_BIT_XOR));
      valid = valid || (dyn_type_is_simd(target) &&
                        (st->assignment_op == DYN_OP_ADD ||
                         st->assignment_op == DYN_OP_SUB ||
                         st->assignment_op == DYN_OP_MUL ||
                         (st->assignment_op == DYN_OP_DIV && dyn_simd_is_float(target)) ||
                         (!dyn_simd_is_float(target) &&
                          (st->assignment_op == DYN_OP_BIT_AND ||
                           st->assignment_op == DYN_OP_BIT_OR ||
                           st->assignment_op == DYN_OP_BIT_XOR))));
      if (!valid)
        sema_error_span(st->span, s, errors,
                   "compound operator is invalid for field type");
    }
    if (st->assignment_op == DYN_OP_NONE && sema_type_invalidates_borrows(a, target, 0)) {
      sema_check_iter_mutation(sema, a, s, st->target, st->span, errors);
      uint32_t t_root = sema_expr_root_local(a, st->target);
      if (t_root != UINT32_MAX) sema_invalidate_borrows(sema, t_root);
    }
    if (st->assignment_op == DYN_OP_NONE && st->expression != DYN_NO_EXPR &&
        sema_type_has_pointers(a, target, 0)) {
      uint32_t t_root = sema_expr_root_local(a, st->target);
      if (t_root != UINT32_MAX)
        sema_record_expr_borrows(sema, a, t_root, st->expression, 0);
    }
    return false;
  }
  if (sema_discard_name(st->name, s)) {
    bool is_catch = st->expression != DYN_NO_EXPR &&
                    a->expressions[st->expression].kind == DYN_EXPR_CATCH;
    bool prev_discard_catch = sema->discard_catch;
    sema->discard_catch = is_catch;
    DynType discarded = sema_check_expr(sema, a, st->expression, s, errors, DYN_TYPE_INFER);
    sema->discard_catch = prev_discard_catch;
    st = &a->statements[stmt_id];
    if (discarded == DYN_TYPE_VOID && s->context.fix_pass) {
      /* `dyn fix`: `_ = f()` of a call that returns nothing is `f()`. */
      size_t end = st->name.end_byte;
      while (end < st->span.end_byte && (s->text[end] == ' ' || s->text[end] == '=')) ++end;
      dyn_diagnostic_fix(s, st->name.start_byte, st->name.start_byte, end, "", true);
      dyn_diagnostic_source("note", s, st->name.start_byte, st->name.end_byte,
                            "'_ =' discards nothing: the call returns no value");
    }
    return false;
  }
  uint32_t local = find_local(sema, a, st->name, s),
           global = sema_find_global_name(sema, a, st->name, s);
  DynType target;
  if (local != UINT32_MAX) {
    st->local_id = local;
    target = a->locals[local].type;
    if (a->locals[local].is_const)
      sema_error_span(st->name, s, errors, "cannot assign to constant");
  } else if (global != UINT32_MAX) {
    if (a->globals[global].is_const)
      sema_error_span(st->name, s, errors, "cannot assign to constant");
    if (!reserve_expr(a)) {
      error_out_of_memory(st->span, s, errors);
      return false;
    }
    st->target = (DynExprId)a->expression_count;
    a->expressions[a->expression_count++] =
        (DynAstExpr){.kind = DYN_EXPR_GLOBAL,
                     .type = a->globals[global].type,
                     .left = DYN_NO_EXPR,
                     .right = DYN_NO_EXPR,
                     .integer = global};
    st->local_id = UINT32_MAX;
    target = a->globals[global].type;
  } else {
    sema_error_span(st->name, s, errors, "assignment target is not declared");
    return false;
  }
  bool shift =
      st->assignment_op == DYN_OP_SHL || st->assignment_op == DYN_OP_SHR;
  bool v_simd_bcast = st->assignment_op != DYN_OP_NONE && dyn_type_is_simd(target) &&
      (st->assignment_op == DYN_OP_ADD || st->assignment_op == DYN_OP_SUB || st->assignment_op == DYN_OP_MUL ||
       (st->assignment_op == DYN_OP_DIV && dyn_simd_is_float(target)) ||
       (!dyn_simd_is_float(target) &&
        (st->assignment_op == DYN_OP_BIT_AND || st->assignment_op == DYN_OP_BIT_OR || st->assignment_op == DYN_OP_BIT_XOR)));
  bool v_rhs_lit = st->expression != DYN_NO_EXPR &&
      (a->expressions[st->expression].kind == DYN_EXPR_INT || a->expressions[st->expression].kind == DYN_EXPR_FLOAT ||
       (a->expressions[st->expression].kind == DYN_EXPR_UNARY && a->expressions[st->expression].op == DYN_OP_NEG &&
        a->expressions[st->expression].left != DYN_NO_EXPR &&
        (a->expressions[a->expressions[st->expression].left].kind == DYN_EXPR_INT ||
         a->expressions[a->expressions[st->expression].left].kind == DYN_EXPR_FLOAT)));
  DynType value = sema_check_expr(sema, a, st->expression, s, errors,
                             shift ? DYN_TYPE_USIZE
                             : (v_simd_bcast && v_rhs_lit) ? dyn_simd_elem(target) : target);
  st = &a->statements[stmt_id];
  if (!is_const_slice_borrow(a, st->expression, target))
    check_nocopy_value(a, st->expression, s, errors);
  if (global != UINT32_MAX && sema_returns_local_address(sema, a, st->expression))
    sema_error_span(st->span, s, errors, "stores the address of function-local storage in a global");
  if (sema_expr_captures_thread_local(a, st->expression, 0)) {
    if (global != UINT32_MAX)
      sema_error_span(st->span, s, errors, "cannot store a thread handle capturing function-local storage in a global");
    else if (local != UINT32_MAX)
      a->locals[local].thread_local_capture = true;
  }
  {
    uint32_t vd = 0, vo = UINT32_MAX;
    sema_expr_region_info(sema, a, st->expression, &vd, &vo, 0);
    if (vd > 0) {
      if (global != UINT32_MAX) {
        sema_error_span(st->span, s, errors, "cannot store region-allocated value into a global");
      } else if (local != UINT32_MAX) {
        uint32_t td = a->locals[local].depth + 1;
        if (vd > td || (vo != UINT32_MAX && a->locals[local].depth < sema->block_depth))
          sema_error_span(st->span, s, errors, "value escapes its enclosing region into an outer variable");
      }
    }
  }
  if (!shift)
    vet_cast(sema, a, s, st->expression, target);
  if (shift) {
    if (!sema_integer(sema, value) || signed_int(sema, value))
      sema_error_span(st->span, s, errors, "shift count requires unsigned integer");
  } else if (value != target && value != DYN_TYPE_ERROR &&
             target != DYN_TYPE_ERROR) {
    if (v_simd_bcast && numeric(sema, value) &&
        (value == dyn_simd_elem(target) || lossless(sema, value, dyn_simd_elem(target)))) {
      DynExprId r = st->expression;
      if (value != dyn_simd_elem(target)) r = sema_convert_expr(a, r, dyn_simd_elem(target));
      st->expression = sema_typed_cast(a, r, target, st->span);
    } else if ((can_convert(sema, a, value, target) && st->assignment_op == DYN_OP_NONE) ||
        compound_widens(sema, st->assignment_op, value, target))
      st->expression = sema_convert_expr(a, st->expression, target);
    else if (!error_literal_local(sema, a, s, errors, st, local, target, value))
      error_value_types(sema, a, st->span, st->expression, s, errors, "assignment type mismatch", target,
                        value);
  }
  if (st->assignment_op != DYN_OP_NONE) {
    bool valid = numeric(sema, target) && (st->assignment_op >= DYN_OP_ADD &&
                                           st->assignment_op <= DYN_OP_REM);
    valid = valid || (sema_integer(sema, target) &&
                      (st->assignment_op == DYN_OP_BIT_AND ||
                       st->assignment_op == DYN_OP_BIT_OR ||
                       st->assignment_op == DYN_OP_BIT_XOR || shift));
    valid = valid ||
            (target == DYN_TYPE_BOOL && (st->assignment_op == DYN_OP_BIT_AND ||
                                         st->assignment_op == DYN_OP_BIT_OR ||
                                         st->assignment_op == DYN_OP_BIT_XOR));
    valid = valid ||
            (dyn_type_is_simd(target) &&
             (st->assignment_op == DYN_OP_ADD ||
              st->assignment_op == DYN_OP_SUB ||
              st->assignment_op == DYN_OP_MUL ||
              (st->assignment_op == DYN_OP_DIV && dyn_simd_is_float(target)) ||
              (!dyn_simd_is_float(target) &&
               (st->assignment_op == DYN_OP_BIT_AND ||
                st->assignment_op == DYN_OP_BIT_OR ||
                st->assignment_op == DYN_OP_BIT_XOR))));
    if (!valid)
      sema_error_span(st->span, s, errors,
                 "compound operator is invalid for variable type");
  }
  if (st->assignment_op == DYN_OP_NONE && sema_type_invalidates_borrows(a, target, 0))
    sema_check_iter_mutation_root(sema, a, s, local, global, st->span, errors);
  if (local != UINT32_MAX && st->assignment_op == DYN_OP_NONE) {
    sema_invalidate_borrows(sema, local);
    sema_clear_borrows_for(sema, local);
    if (st->expression != DYN_NO_EXPR && sema_type_has_pointers(a, target, 0))
      sema_record_expr_borrows(sema, a, local, st->expression, 0);
  }
  return false;
}
bool sema_block(Sema *sema, DynAstProgram *a, uint32_t start,
                       uint32_t count, const DynSource *s, unsigned *errors,
                       bool scoped) {
  size_t base = a->local_count;
  bool terminated = false, endless = false;
  uint32_t saved_local_aliases = sema->local_alias_count;
  if (scoped) ++sema->block_depth;
  for (uint32_t i = 0; i < count; ++i) {
    DynAstStmt *st = &a->statements[a->children[start + i]];
    /* The assignment of an #asm operand after it: kept when the
       instructions write the operand, an empty block otherwise. */
    if (st->kind == DYN_STMT_ASSIGN && st->expression != DYN_NO_EXPR &&
        a->expressions[st->expression].kind == DYN_EXPR_ASM_RESULT) {
      uint64_t operand = a->expressions[st->expression].integer;
      if (!sema->asm_ok || operand >= 32 || !(sema->asm_written & (UINT32_C(1) << operand))) {
        a->expressions[st->expression] = (DynAstExpr){.kind = DYN_EXPR_BOOL, .type = DYN_TYPE_BOOL, .boolean = true,
                                                      .span = st->span, .left = DYN_NO_EXPR, .right = DYN_NO_EXPR};
        st->kind = DYN_STMT_IF;
        st->bare_block = true;
        st->target = DYN_NO_EXPR;
        st->body_count = st->else_count = 0;
        continue;
      }
    }
    if (terminated) {
      sema_error_span(st->span, s, errors, "unreachable statement");
      continue;
    }
    sema->last_endless = false;
    terminated = sema_stmt(sema, a, st, s, errors);
    st = &a->statements[a->children[start + i]];
    /* Code after an endless loop is allowed, such as a defensive return,
       but the block no longer needs one. */
    if (st->kind == DYN_STMT_FOR && sema->last_endless) endless = true;
  }
  if (scoped) {
    --sema->block_depth;
    sema->local_alias_count = saved_local_aliases;
    for (size_t i = base; i < a->local_count; ++i) {
      a->locals[i].active = false;
      sema_clear_borrows_for(sema, (uint32_t)i);
    }
  }
  return terminated || endless;
}
static bool foreign_symbol_valid(DynSpan name, const DynSource *s) {
  if (name.end_byte <= name.start_byte)
    return false;
  for (uint32_t i = name.start_byte; i < name.end_byte; ++i) {
    unsigned char c = (unsigned char)s->text[i];
    if (!(isalnum(c) || c == '_' || c == '.' || c == '$' || c == '@'))
      return false;
  }
  return true;
}
/* Resolve inferred global types in dependency order before checking their
   users. An explicit stack keeps long forward chains off the C call stack. */
typedef struct { uint32_t id; unsigned char kind; } GlobalTypeFrame;
static uint32_t *global_type_order(Sema *sema, DynAstProgram *a,
                                  const DynSource *s, unsigned *errors) {
  uint32_t *order = malloc((a->global_count ? a->global_count : 1) * sizeof(*order));
  unsigned char *state = calloc(a->global_count ? a->global_count : 1, 1);
  GlobalTypeFrame *stack = NULL;
  size_t count = 0, capacity = 0, ordered = 0;
  if (!order || !state) goto allocation_failed;
  for (uint32_t root = 0; root < a->global_count; ++root) {
    if (state[root] == 2) continue;
    if (!capacity) {
      capacity = 64;
      stack = malloc(capacity * sizeof(*stack));
      if (!stack) goto allocation_failed;
    }
    stack[count++] = (GlobalTypeFrame){root, 1};
    while (count) {
      if (!dyn_work_step(&s->context, 1)) goto failed;
      GlobalTypeFrame f = stack[--count];
      if (f.kind == 2) {
        state[f.id] = 2;
        order[ordered++] = f.id;
        continue;
      }
      if (f.kind == 1 && state[f.id] == 2) continue;
      if (f.kind == 1 && state[f.id] == 1) {
        sema_error_span(a->globals[f.id].name, s, errors,
                   "cyclic inferred global type dependency");
        goto failed;
      }
      DynAstExpr *e = NULL;
      if (!f.kind) {
        if (f.id == DYN_NO_EXPR || f.id >= a->expression_count) continue;
        e = &a->expressions[f.id];
      }
      size_t required = count + (e ? (size_t)e->item_count + 3 : 2);
      if (required > capacity) {
        size_t next = capacity * 2;
        if (next < required) next = required;
        if (next > SIZE_MAX / sizeof(*stack)) goto allocation_failed;
        void *p = realloc(stack, next * sizeof(*stack));
        if (!p) goto allocation_failed;
        stack = p; capacity = next;
      }
      if (f.kind == 1) {
        state[f.id] = 1;
        stack[count++] = (GlobalTypeFrame){f.id, 2};
        stack[count++] = (GlobalTypeFrame){a->globals[f.id].initializer, 0};
      } else {
        if (e->kind == DYN_EXPR_NAME ||
            (e->kind == DYN_EXPR_CALL &&
             sema_find_function(sema, a, e->span, s) == UINT32_MAX)) {
          uint32_t g = sema_find_global_name(sema, a, e->span, s);
          if (g != UINT32_MAX && a->globals[g].type == DYN_TYPE_INFER)
            stack[count++] = (GlobalTypeFrame){g, 1};
        }
        stack[count++] = (GlobalTypeFrame){e->left, 0};
        stack[count++] = (GlobalTypeFrame){e->right, 0};
        for (uint32_t i = 0; i < e->item_count; ++i)
          stack[count++] = (GlobalTypeFrame){a->items[e->item_start + i].expression, 0};
      }
    }
  }
  free(stack); free(state);
  return order;
allocation_failed:
  a->allocation_failed = true;
failed:
  free(stack); free(state); free(order);
  return NULL;
}
/* The instance whose body contains this instance's call, or UINT32_MAX. */
static uint32_t instance_caller(DynAstProgram *a, uint32_t instance) {
  return a->instances[instance].caller;
}
/* Name the instance and the calls that required it, innermost first. */
static void instance_trace(DynAstProgram *a, const DynSource *s, uint32_t instance) {
  for (unsigned line = 0; instance != UINT32_MAX; ++line) {
    DynAstInstance in = a->instances[instance];
    DynAstGeneric g = a->generics[in.generic];
    if (line == 4) {
      note_span(in.call, s, "(further instantiations omitted)");
      return;
    }
    char message[512];
    size_t at = 0;
    DynSpan name = a->functions[g.function].name;
    name.start_byte += (uint32_t)dyn_module_prefix_length(s->text + name.start_byte, name.end_byte - name.start_byte);
    at += (size_t)snprintf(message, sizeof(message), "in instance %.*s(",
                           (int)(name.end_byte - name.start_byte), s->text + name.start_byte);
    for (uint32_t k = 0; k < g.type_param_count && at < sizeof(message); ++k) {
      char type[128];
      dyn_type_format(a, in.args[k], s, type, sizeof(type));
      at += (size_t)snprintf(message + at, sizeof(message) - at, "%s%s", k ? ", " : "", type);
    }
    if (at < sizeof(message))
      snprintf(message + at, sizeof(message) - at, ") required here");
    note_span(in.call, s, message);
    instance = instance_caller(a, instance);
  }
}
/* Folds an #assert operand. Sides of a comparison may be integer literals,
   #typeof(T).size/.alignment, constant names and arithmetic over them. */
static bool assert_signed(DynType t) {
  return (t >= DYN_TYPE_I8 && t <= DYN_TYPE_I64) || t == DYN_TYPE_ISIZE;
}
static DynExprId assert_operand(DynAstProgram *a, DynExprId id) {
  for (unsigned depth = 0; depth < 64 && id != DYN_NO_EXPR; ++depth) {
    DynAstExpr *e = &a->expressions[id];
    if (e->kind == DYN_EXPR_CONVERT)
      id = e->left;
    else if (e->kind == DYN_EXPR_CAST && e->left != DYN_NO_EXPR &&
             e->type == DYN_TYPE_STRING &&
             assert_operand(a, e->left) != DYN_NO_EXPR &&
             a->expressions[assert_operand(a, e->left)].kind == DYN_EXPR_STRING)
      id = assert_operand(a, e->left);
    else if (e->kind == DYN_EXPR_GLOBAL && e->integer < a->global_count &&
             a->globals[e->integer].is_const)
      id = a->globals[e->integer].initializer;
    else if (e->kind == DYN_EXPR_NAME && e->integer < a->local_count &&
             a->locals[e->integer].has_const_init)
      id = a->locals[e->integer].const_init;
    else if (e->kind == DYN_EXPR_FIELD && e->left != DYN_NO_EXPR) {
      DynExprId base = assert_operand(a, e->left);
      if (base == DYN_NO_EXPR || a->expressions[base].kind != DYN_EXPR_STRUCT ||
          !a->expressions[base].boolean_reflection)
        return id;
      /* A field of #typeof(T) (direct or through a const): its compile-time value. */
      const DynAstExpr *info = &a->expressions[base];
      DynExprId field = DYN_NO_EXPR;
      for (uint32_t i = 0; i < info->item_count; ++i)
        if (a->items[info->item_start + i].field_index == e->integer)
          field = a->items[info->item_start + i].expression;
      if (field == DYN_NO_EXPR) return DYN_NO_EXPR;
      id = field;
    } else
      return id;
  }
  return DYN_NO_EXPR;
}
static int assert_value(DynAstProgram *a, DynExprId id, unsigned depth) {
  id = assert_operand(a, id);
  if (id == DYN_NO_EXPR || depth > 64)
    return -1;
  DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_BOOL)
    return e->boolean;
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_NOT) {
    int x = assert_value(a, e->left, depth + 1);
    return x < 0 ? -1 : !x;
  }
  if (e->kind != DYN_EXPR_BINARY)
    return -1;
  if (e->op == DYN_OP_LOGICAL_AND || e->op == DYN_OP_LOGICAL_OR) {
    int l = assert_value(a, e->left, depth + 1), r = assert_value(a, e->right, depth + 1);
    if (l < 0 || r < 0)
      return -1;
    return e->op == DYN_OP_LOGICAL_AND ? l && r : l || r;
  }
  if (e->op < DYN_OP_EQ || e->op > DYN_OP_GE)
    return -1;
  DynExprId left = assert_operand(a, e->left), right = assert_operand(a, e->right);
  if (left == DYN_NO_EXPR || right == DYN_NO_EXPR)
    return -1;
  /* Enum constants, such as #typeof(T).kind == TypeKind.Integer. */
  if (a->expressions[left].kind == DYN_EXPR_ENUM && a->expressions[right].kind == DYN_EXPR_ENUM &&
      (e->op == DYN_OP_EQ || e->op == DYN_OP_NE) && !a->expressions[left].item_count && !a->expressions[right].item_count)
    return (a->expressions[left].integer == a->expressions[right].integer) == (e->op == DYN_OP_EQ);
  if (a->expressions[left].kind == DYN_EXPR_STRING && a->expressions[right].kind == DYN_EXPR_STRING &&
      (e->op == DYN_OP_EQ || e->op == DYN_OP_NE)) {
    const DynAstString *ls = &a->strings[a->expressions[left].integer];
    const DynAstString *rs = &a->strings[a->expressions[right].integer];
    bool same = ls->length == rs->length && (!ls->length || memcmp(ls->data, rs->data, ls->length) == 0);
    return same == (e->op == DYN_OP_EQ);
  }
  int order;
  if (assert_signed(a->expressions[e->left].type) ||
      assert_signed(a->expressions[e->right].type)) {
    ConstantInt l = constant_int_at(a, left, 64), r = constant_int_at(a, right, 64);
    if (!l.valid || !r.valid)
      return -1;
    order = (l.value > r.value) - (l.value < r.value);
  } else {
    ConstantUInt l = constant_uint_at(a, left, 64), r = constant_uint_at(a, right, 64);
    if (!l.valid || !r.valid)
      return -1;
    order = (l.value > r.value) - (l.value < r.value);
  }
  switch (e->op) {
  case DYN_OP_EQ: return order == 0;
  case DYN_OP_NE: return order != 0;
  case DYN_OP_LT: return order < 0;
  case DYN_OP_LE: return order <= 0;
  case DYN_OP_GT: return order > 0;
  default: return order >= 0;
  }
}
/* A local that only ever holds the address of the function's own storage,
   as in `p := &x` with no other assignment and no `&p`, still holds it at
   any return: returning it is the same mistake as `return &x`. One pass over
   the program's statements; no flow is followed. */
static void mark_returned_locals(const DynAstProgram *a, DynExprId id, uint8_t *state, bool *any_returned, unsigned depth) {
  if (depth > 32 || id == DYN_NO_EXPR || id >= a->expression_count) return;
  while (id < a->expression_count && a->expressions[id].kind == DYN_EXPR_CONVERT) id = a->expressions[id].left;
  if (id >= a->expression_count) return;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_NAME && e->integer < a->local_count) {
    state[e->integer] |= 4;
    *any_returned = true;
  } else if (e->kind == DYN_EXPR_STRUCT || e->kind == DYN_EXPR_ARRAY || e->kind == DYN_EXPR_ENUM) {
    if (e->kind == DYN_EXPR_ENUM && e->left != DYN_NO_EXPR)
      mark_returned_locals(a, e->left, state, any_returned, depth + 1);
    for (uint32_t j = 0; j < e->item_count; ++j)
      mark_returned_locals(a, a->items[e->item_start + j].expression, state, any_returned, depth + 1);
  }
}
static bool expr_returns_marked_local(const DynAstProgram *a, DynExprId id, const uint8_t *state, unsigned depth) {
  if (depth > 32 || id == DYN_NO_EXPR || id >= a->expression_count) return false;
  while (id < a->expression_count && a->expressions[id].kind == DYN_EXPR_CONVERT) id = a->expressions[id].left;
  if (id >= a->expression_count) return false;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_NAME && e->integer < a->local_count && state[e->integer] == (4 | 1))
    return true;
  if (e->kind == DYN_EXPR_STRUCT || e->kind == DYN_EXPR_ARRAY || e->kind == DYN_EXPR_ENUM) {
    if (e->kind == DYN_EXPR_ENUM && e->left != DYN_NO_EXPR &&
        expr_returns_marked_local(a, e->left, state, depth + 1))
      return true;
    for (uint32_t j = 0; j < e->item_count; ++j)
      if (expr_returns_marked_local(a, a->items[e->item_start + j].expression, state, depth + 1))
        return true;
  }
  return false;
}
static void sema_returned_local_addresses(Sema *sema, DynAstProgram *a, const DynSource *s, unsigned *errors) {
  if (!a->local_count) return;
  uint8_t *state = calloc(a->local_count, 1); /* bit 1: own storage, bit 2: other/addr-taken, bit 4: returned */
  if (!state) { a->allocation_failed = true; return; }
  bool any_returned = false;
  for (size_t i = 0; i < a->statement_count; ++i) {
    const DynAstStmt *st = &a->statements[i];
    if ((st->kind != DYN_STMT_RETURN && st->kind != DYN_STMT_FAIL) || st->expression >= a->expression_count) continue;
    mark_returned_locals(a, st->expression, state, &any_returned, 0);
  }
  if (!any_returned) { free(state); return; }
  uint32_t saved = sema->current_function;
  for (size_t i = 0; i < a->expression_count; ++i) {
    const DynAstExpr *e = &a->expressions[i];
    if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS && e->left < a->expression_count) {
      const DynAstExpr *named = &a->expressions[e->left];
      if (named->kind == DYN_EXPR_NAME && named->integer < a->local_count && (state[named->integer] & 4))
        state[named->integer] |= 2;
    }
  }
  for (size_t i = 0; i < a->statement_count; ++i) {
    const DynAstStmt *st = &a->statements[i];
    bool sets = st->kind == DYN_STMT_LOCAL ||
                (st->kind == DYN_STMT_ASSIGN && st->target == DYN_NO_EXPR);
    if (!sets || st->local_id >= a->local_count) continue;
    uint8_t cur = state[st->local_id];
    if (!(cur & 4) || (cur & 2)) continue;
    if (st->kind == DYN_STMT_ASSIGN && st->assignment_op != DYN_OP_NONE) { state[st->local_id] |= 2; continue; }
    sema->current_function = a->locals[st->local_id].owner_function;
    state[st->local_id] |= st->expression != DYN_NO_EXPR && sema_returns_local_address(sema, a, st->expression) ? 1 : 2;
  }
  for (size_t i = 0; i < a->statement_count; ++i) {
    const DynAstStmt *st = &a->statements[i];
    if ((st->kind != DYN_STMT_RETURN && st->kind != DYN_STMT_FAIL) || st->expression >= a->expression_count) continue;
    if (expr_returns_marked_local(a, st->expression, state, 0))
      sema_error_span(st->span, s, errors, "returns the address of function-local storage");
  }
  sema->current_function = saved;
  free(state);
}
/* export fn: a C-boundary signature under a symbol no other export, extern
   or runtime name in the build uses. A clash shows both declarations. */
static bool export_symbol_is(DynSpan name, const DynSource *s, const char *word) {
  size_t n = strlen(word);
  return name.end_byte - name.start_byte == n && !memcmp(s->text + name.start_byte, word, n);
}
static void sema_check_export(DynAstProgram *a, const DynSource *s, unsigned *errors, uint32_t f) {
  DynAstFn *fn = &a->functions[f];
  DynSpan symbol = fn->link_name;
  if (!fn->interface_only && !dyn_source_span_is_raw(s, fn->name.start_byte, fn->name.end_byte))
    sema_error_span(fn->name, s, errors, "export fn requires `#raw` at the top of this file");
  if (fn->is_main)
    sema_error_span(fn->name, s, errors, "main cannot be exported: it is the program entry");
  if (fn->variadic)
    sema_error_span(fn->name, s, errors, "export fn cannot be variadic");
  if (!foreign_symbol_valid(symbol, s)) {
    sema_error_span(symbol, s, errors, "export symbol must be a non-empty linker symbol");
    return;
  }
  /* The bare-metal runtime's hooks (docs/guide/bare-metal.md, "Runtime
     none") are the one kind of dyn_ symbol a program defines. */
  static const char *const hooks[] = {"dyn_hook_console_write", "dyn_hook_exit", "dyn_hook_panic", "dyn_hook_trap",
                                      "dyn_hook_interrupt", "dyn_hook_hart_start"};
  bool hook = false;
  for (size_t i = 0; i < sizeof(hooks) / sizeof(*hooks); ++i) hook |= export_symbol_is(symbol, s, hooks[i]);
  if (!hook && symbol.end_byte - symbol.start_byte >= 9 && !memcmp(s->text + symbol.start_byte, "dyn_hook_", 9))
    sema_error_span(symbol, s, errors,
               "unknown runtime hook; the hooks are dyn_hook_console_write, dyn_hook_exit, dyn_hook_panic, "
               "dyn_hook_trap, dyn_hook_interrupt and dyn_hook_hart_start");
  else if (!hook && symbol.end_byte - symbol.start_byte >= 4 && !memcmp(s->text + symbol.start_byte, "dyn_", 4))
    sema_error_span(symbol, s, errors, "export symbols starting with dyn_ are reserved for the Dyn runtime");
  else if (export_symbol_is(symbol, s, "main") || export_symbol_is(symbol, s, "_start"))
    sema_error_span(symbol, s, errors, "export symbol is reserved for the program entry; pick another name");
  if (memchr(s->text + symbol.start_byte, '.', symbol.end_byte - symbol.start_byte))
    sema_error_span(symbol, s, errors, "export symbols cannot contain '.': dotted names are Dyn's own function symbols");
  bool boundary = !dyn_type_is_array(sema_underlying_type(a, fn->return_type)) &&
                  sema_c_abi_type(a, fn->return_type, 0);
  if (!boundary)
    sema_error_span(fn->name, s, errors,
               "export fn result needs a C boundary type: no slices, str, any, arrays or failure results");
  for (uint32_t i = 0; i < fn->param_count; ++i) {
    DynAstParam *p = &a->params[fn->param_start + i];
    if (dyn_type_is_array(sema_underlying_type(a, p->type)) || !sema_c_abi_type(a, p->type, 0))
      sema_error_span(p->name, s, errors,
                 "export fn parameter needs a C boundary type: no slices, str, any or arrays; pass a pointer and a length");
  }
  for (uint32_t other = 0; other < a->function_count; ++other) {
    DynAstFn *o = &a->functions[other];
    if (other == f || (!o->foreign && !o->exported) || !dyn_span_text_equal(symbol, o->link_name, s)) continue;
    if (o->exported && other > f) continue;
    /* A runtime hook is called through an extern fn: core/arch's trap and
       interrupt stubs call the one the program exports. */
    if (o->foreign && hook) continue;
    sema_error_span(symbol, s, errors, o->foreign ? "export symbol is also declared by an extern fn in this build"
                                             : "export symbol is already exported in this build");
    note_span(o->link_name, s, o->foreign ? "the extern fn is declared here" : "first exported here");
    break;
  }
  for (uint32_t g = 0; g < a->global_count; ++g) {
    DynAstGlobal *o = &a->globals[g];
    if (!o->foreign || !dyn_span_text_equal(symbol, o->link_name, s)) continue;
    sema_error_span(symbol, s, errors, "export symbol is also declared as extern data in this build");
    note_span(o->link_name, s, "the extern data is declared here");
    break;
  }
}
/* Checks function f's signature rules and body: one turn of
   sema_program's loop. A continue in the body ends the turn. */
void sema_check_function(Sema *sema, DynAstProgram *a, const DynSource *s, unsigned *errors, uint32_t f) {
  if (a->functions[f].sema_checked && !a->functions[f].is_generic && !a->functions[f].body_pending) return;
  do {
    DynAstFn *fn = &a->functions[f];
    if (fn->return_type == DYN_TYPE_ANY)
      sema_error_span(fn->name, s, errors,
                 "a function cannot return any: an any holds the address of its value");
    if (fn->foreign) {
      if (!fn->interface_only && !dyn_source_span_is_raw(s, fn->name.start_byte, fn->name.end_byte))
        sema_error_span(fn->name, s, errors, "extern fn requires `#raw` at the top of this file");
      if (fn->variadic && fn->param_count == 0)
        sema_error_span(fn->name, s, errors,
                   "C variadic function requires a fixed parameter");
      if (!foreign_symbol_valid(fn->link_name, s))
        sema_error_span(fn->link_name, s, errors,
                   "foreign link name must be a non-empty linker symbol");
      // Several modules may bind the same C symbol (each std backend binds
      // its own errno accessor). That is fine when every binding agrees on
      // the signature; only a conflicting redeclaration is an error.
      for (uint32_t prior = 0; prior < f; ++prior) {
        DynAstFn *other = &a->functions[prior];
        if (!other->foreign ||
            !dyn_span_text_equal(fn->link_name, other->link_name, s))
          continue;
        bool same = other->return_type == fn->return_type &&
                    other->param_count == fn->param_count &&
                    other->variadic == fn->variadic;
        for (uint32_t i = 0; same && i < fn->param_count; ++i)
          same = a->params[fn->param_start + i].type ==
                 a->params[other->param_start + i].type;
        if (!same)
          sema_error_span(fn->link_name, s, errors,
                     "foreign link symbol redeclared with a different signature");
        break;
      }
      if (fn->return_type == DYN_TYPE_ERROR ||
          fn->return_type == DYN_TYPE_INFER)
        sema_error_span(fn->name, s, errors,
                   "foreign function has invalid return type");
      for (uint32_t i = 0; i < fn->param_count; ++i) {
        DynAstParam *p = &a->params[fn->param_start + i];
        if (p->type == DYN_TYPE_ERROR || p->type == DYN_TYPE_INFER ||
            p->type == DYN_TYPE_VOID)
          sema_error_span(p->name, s, errors,
                     "foreign parameter requires a concrete non-void type");
        for (uint32_t j = 0; j < i; ++j)
          if (dyn_span_text_equal(p->name, a->params[fn->param_start + j].name,
                                  s))
            sema_error_span(p->name, s, errors, "duplicate parameter name");
      }
      continue;
    }
    if (fn->exported) sema_check_export(a, s, errors, f);
    /* A cached/imported interface deliberately has no implementation body.
       Its signature was checked while loading declarations; its owner checks
       the body in a separate frontend job. */
    if (fn->interface_only) {
      for (uint32_t i = 0; i < fn->param_count; ++i) {
        DynAstParam *p = &a->params[fn->param_start + i];
        for (uint32_t j = 0; j < i; ++j)
          if (dyn_span_text_equal(p->name, a->params[fn->param_start + j].name,
                                  s))
            sema_error_span(p->name, s, errors, "duplicate parameter name");
      }
      continue;
    }
    unsigned errors_before = *errors;
    if (fn->body_pending) {
      SEMA_SERIAL_ONLY(return);
      dyn_ast_lower_instance(a, s, f, errors);
      fn = &a->functions[f];
    }
    sema->current_function = f;
    sema_report.assert_failed = false;
    sema_report.comptime_depth = 0;
    sema_report.has_member_override = false;
    sema->block_depth = 0;
    sema->comptime_var_count = 0;
    sema->comptime_expanded_stmts = 0;
    sema->comptime_budget_exceeded = false;
    sema->comptime_first_unroll_span = (DynSpan){0};
    sema->comptime_for_depth = 0;
    sema->current_return_type = fn->return_type;
    fn->local_start = (uint32_t)a->local_count;
    for (uint32_t i = 0; i < fn->param_count; ++i) {
      DynAstParam *p = &a->params[fn->param_start + i];
      if (find_local(sema, a, p->name, s) != UINT32_MAX) {
        sema_error_span(p->name, s, errors, "duplicate parameter name");
        continue;
      }
      /* Still declare it, so uses in the body do not report again. */
      if (shadows_global(sema, a, p->name, s))
        sema_error_span(p->name, s, errors,
                   "parameter has the name of a global; shadowing is forbidden");
      if (!sema_reserve_local(a)) {
        error_out_of_memory(p->name, s, errors);
        continue;
      }
      p->local_id = (uint32_t)a->local_count;
      a->locals[a->local_count++] = (DynAstLocal){.name = p->name,
                                                  .type = p->type,
                                                  .active = true,
                                                  .owner_function = f};
    }
    if (fn->variadic &&
        fn->variadic_name.end_byte > fn->variadic_name.start_byte) {
      if (find_local(sema, a, fn->variadic_name, s) != UINT32_MAX)
        sema_error_span(fn->variadic_name, s, errors, "duplicate parameter name");
      else if (shadows_global(sema, a, fn->variadic_name, s))
        sema_error_span(fn->variadic_name, s, errors,
                   "parameter has the name of a global; shadowing is forbidden");
      if (!sema_reserve_local(a))
        error_out_of_memory(fn->variadic_name, s, errors);
      else {
        fn->variadic_local_id = (uint32_t)a->local_count;
        a->locals[a->local_count++] = (DynAstLocal){.name = fn->variadic_name,
                                                    .type = fn->variadic_type,
                                                    .active = true,
                                                    .owner_function = f};
      }
    }
    sema_report.has_origin = false;
    sema_report.instance = fn->is_instance ? fn->instance : UINT32_MAX;
    if (fn->is_instance) {
      uint32_t outer = fn->instance;
      for (unsigned guard = 0; guard < 64; ++guard) {
        uint32_t next = instance_caller(a, outer);
        if (next == UINT32_MAX) break;
        outer = next;
      }
      sema_report.origin = a->instances[outer].call;
      sema_report.has_origin = !span_in_library(s, sema_report.origin);
    }
    sema->hoist_count = 0;
    sema->defer_depth = 0;
    sema->yield_depth = 0;
    sema->yield_stmt_count = 0;
    sema->function_writes_sp = false;
    sema->region_depth = 0;
    sema->borrow_count = 0;
    sema->iter_lock_depth = 0;
    sema->local_alias_count = 0;
    if (fn->in_region) {
      bool named = fn->region_name.end_byte > fn->region_name.start_byte;
      if (named) {
        if (find_local(sema, a, fn->region_name, s) != UINT32_MAX)
          sema_error_span(fn->region_name, s, errors, "duplicate parameter name");
        else if (shadows_global(sema, a, fn->region_name, s))
          sema_error_span(fn->region_name, s, errors, "region name cannot shadow a global");
      }
      if (!sema_reserve_local(a)) {
        error_out_of_memory(fn->name, s, errors);
      } else {
        uint32_t rlid = (uint32_t)a->local_count;
        fn->region_local_id = rlid;
        a->locals[a->local_count++] = (DynAstLocal){
            .name = fn->region_name, .type = DYN_TYPE_REGION, .active = named, .used = true,
            .depth = 0, .region_depth = 1, .region_owner = UINT32_MAX, .owner_function = f};
        sema->region_stack[0].local_id = rlid;
        sema->region_stack[0].depth = 1;
        sema->region_stack[0].owner_local = UINT32_MAX;
        sema->region_stack[0].is_caller_param = true;
        sema->region_stack[0].is_fixed_buffer = false;
        sema->region_depth = 1;
      }
    }
    bool terminated =
        sema_block(sema, a, fn->body_start, fn->body_count, s, errors, false);
    sema_asm_only(sema, a, f, s, errors);
    sema_report.has_origin = false;
    fn = &a->functions[f];
    if (sema->hoist_count && !sema_work) sema_place_hoists(sema, a, fn, s, errors);
    sema->hoist_count = 0;
    fn->local_count = (uint32_t)a->local_count - fn->local_start;
    bool void_return = fn->return_type == DYN_TYPE_VOID ||
                       (sema_type_is_fallible(a, fn->return_type) &&
                        a->enums[fn->return_type - DYN_TYPE_ENUM_BASE].ok_type == DYN_TYPE_VOID);
    if (!void_return && !terminated && !fn->asm_only)
      sema_error_span(fn->name, s, errors,
                 "non-void function may exit without return");
    for (uint32_t i = fn->local_start; i < a->local_count; ++i)
      a->locals[i].active = false;
    free(sema->locals.buckets); free(sema->locals.next);
    sema->locals = (SemaNames){0}; sema->indexed_locals = 0;
    if (!sema_work && s->context.vet && sema->comptime_expanded_stmts > DYN_COMPTIME_VET_THRESHOLD &&
        !sema->comptime_budget_exceeded) {
      ast_record_comptime_vet(a, (DynAstComptimeVet){
          .span = sema->comptime_first_unroll_span.end_byte ? sema->comptime_first_unroll_span : fn->span,
          .fn_id = f,
          .expanded_stmts = sema->comptime_expanded_stmts,
          .kind = DYN_COMPTIME_VET_EXPANSION});
    }
    if (!sema_work && fn->is_instance && *errors != errors_before)
      instance_trace(a, s, fn->instance);
    if (!sema_work && !fn->is_generic && !fn->foreign && !fn->interface_only)
      a->functions[f].sema_checked = true;
    } while (0);
}
static bool sema_program(Sema *sema, DynAstProgram *a, const DynSource *s,
                         unsigned *errors) {
  /* Reserve modest conversion growth up front as an optimization (include
     parallel chunk slack when sema_parallel will run so we only realloc once).
     Reflection may exceed this estimate; recursive checking remains relocation-safe. */
  size_t slack = 64;
#ifndef _WIN32
  unsigned pw = sema_parallel_workers(a, s);
  if (pw) slack = (size_t)(a->function_count < 4u * pw ? a->function_count : 4u * pw) * 512 + 4096 + 512;
#endif
  size_t semantic_capacity = a->expression_count + a->expression_count / 4 + slack;
  if (semantic_capacity > a->expression_capacity) {
    void *expressions =
        realloc(a->expressions, semantic_capacity * sizeof(*a->expressions));
    if (!expressions) {
      ++*errors;
      return false;
    }
    a->expressions = expressions;
    a->expression_capacity = semantic_capacity;
  }
  sema->current_function = UINT32_MAX;
  uint32_t *type_order = global_type_order(sema, a, s, errors);
  if (!type_order) return false;
  for (uint32_t at = 0; at < a->global_count; ++at) {
    uint32_t i = type_order[at];
    DynAstGlobal *g = &a->globals[i];
    if (g->foreign) {
      if (!dyn_source_span_is_raw(s, g->name.start_byte, g->name.end_byte))
        sema_error_span(g->name, s, errors, "extern variable requires `#raw` at the top of this file");
      if (!foreign_symbol_valid(g->link_name, s))
        sema_error_span(g->link_name, s, errors,
                   "foreign link name must be a non-empty linker symbol");
      if (g->type == DYN_TYPE_INFER || g->type == DYN_TYPE_ERROR ||
          g->type == DYN_TYPE_VOID || g->type == DYN_TYPE_ANY)
        sema_error_span(g->name, s, errors,
                   "foreign global requires a concrete non-void type");
      continue;
    }
    if (g->type == DYN_TYPE_ANY)
      sema_error_span(g->name, s, errors,
                 "a global cannot be any: an any holds the address of its value");
    if (g->initializer == DYN_NO_EXPR && !g->is_const && sema_struct_has_defaults(a, g->type, 0)) {
      DynExprId fresh = sema_fresh_struct(a, g->type, g->name);
      g = &a->globals[i];
      g->initializer = fresh;
    }
    if (g->initializer == DYN_NO_EXPR) {
      if (g->is_const)
        sema_error_span(g->name, s, errors, "constant requires initializer");
      if (g->type == DYN_TYPE_INFER)
        sema_error_span(g->name, s, errors, "inferred global requires initializer");
      continue;
    }
    DynExprId pristine = DYN_NO_EXPR;
    if (g->is_const && g->type == DYN_TYPE_INFER &&
        untyped_constant(sema, a, g->initializer, s, 0))
      pristine = copy_untyped(a, g->initializer);
    DynType value = sema_check_expr(sema, a, g->initializer, s, errors, g->type);
    check_nocopy_value(a, g->initializer, s, errors);
    if (pristine != DYN_NO_EXPR && value != DYN_TYPE_ERROR) {
      g = &a->globals[i];
      g->has_untyped = true;
      g->untyped = pristine;
    }
    if (g->type == DYN_TYPE_INFER)
      g->type = value;
    else if (value != g->type && value != DYN_TYPE_ERROR) {
      if (can_convert(sema, a, value, g->type))
        g->initializer = sema_convert_expr(a, g->initializer, g->type);
      else
        sema_error_span(g->name, s, errors, "global initializer type mismatch");
    }
  }
  unsigned char *constant_globals = calloc(a->global_count ? a->global_count : 1, 1);
  if (!constant_globals) { free(type_order); a->allocation_failed = true; return false; }
  /* Resolve all global expressions before following constant dependencies;
     forward references otherwise still contain unresolved name expressions. */
  for (uint32_t at = 0; at < a->global_count && dyn_work_step(&s->context, 1); ++at) {
    uint32_t i = type_order[at];
    DynAstGlobal *g = &a->globals[i];
    if (g->is_const && g->initializer != DYN_NO_EXPR &&
        !compile_time_expr(a, g->initializer, s, constant_globals)) {
      unsigned before = *errors;
      DynExprId mat = DYN_NO_EXPR;
      if (sema_ctfe_eval_expr(sema, a, g->initializer, g->type, s, errors, &mat)) {
        a->globals[i].initializer = mat;
      } else if (*errors == before) {
        sema_error_span(a->globals[i].name, s, errors,
                   "constant initializer must be compile-time expression");
      }
    }
    g = &a->globals[i];
    if (g->is_thread_local && g->initializer != DYN_NO_EXPR &&
        !compile_time_expr(a, g->initializer, s, constant_globals))
      sema_error_span(g->name, s, errors,
                 "thread_local initializer must be a compile-time constant");
  }
  free(type_order);
  /* Each default is checked once on its own copy; uses copy it again. */
  for (uint32_t i = 0; i < a->struct_count && dyn_work_step(&s->context, 1); ++i) {
    if (a->structs[i].is_template) continue;
    for (uint32_t f = 0; f < a->structs[i].field_count; ++f) {
      DynAstField field = a->fields[a->structs[i].field_start + f];
      if (!field.has_default) continue;
      DynExprId copy = copy_untyped(a, field.default_value);
      if (copy == DYN_NO_EXPR) continue;
      DynType value = sema_check_expr(sema, a, copy, s, errors, field.type);
      if (value != field.type && value != DYN_TYPE_ERROR && field.type != DYN_TYPE_ERROR &&
          !can_convert(sema, a, value, field.type))
        error_types(a, a->expressions[copy].span, s, errors, "field default type mismatch",
                    field.type, value);
      else if (value != DYN_TYPE_ERROR && !compile_time_expr(a, copy, s, constant_globals))
        sema_error_span(a->expressions[copy].span, s, errors,
                   "a field default must be a compile-time value");
    }
  }
  /* Check #meta(...) lists on aliases, structs, struct fields (merging transparent aliases
     with field overrides), and enums; enforce compile-time constancy and generic struct/enum constraints. */
  for (uint32_t i = 0; i < a->alias_count && dyn_work_step(&s->context, 1); ++i) {
    if (!a->aliases[i].meta_count) continue;
    bool done = a->aliases[i].metas_checked;
    sema_ensure_metas_checked(sema, a, a->aliases[i].meta_start, a->aliases[i].meta_count, &done, s, errors);
    a->aliases[i].metas_checked = true;
    for (uint32_t k = 0; k < a->aliases[i].meta_count; ++k) {
      DynAstMeta *m = &a->metas[a->aliases[i].meta_start + k];
      if (!m->bare_tag && m->type != DYN_TYPE_ERROR && !compile_time_expr(a, m->value, s, constant_globals))
        sema_error_span(m->span, s, errors, "#meta value must be a compile-time constant");
    }
  }
  for (uint32_t i = 0; i < a->struct_count && dyn_work_step(&s->context, 1); ++i) {
    if (a->structs[i].is_template) continue;
    if (a->structs[i].meta_count) {
      sema_ensure_type_metas(sema, a, DYN_TYPE_STRUCT_BASE + i, s, errors);
      for (uint32_t k = 0; k < a->structs[i].meta_count; ++k) {
        DynAstMeta *m = &a->metas[a->structs[i].meta_start + k];
        if (!m->bare_tag && m->type != DYN_TYPE_ERROR && !compile_time_expr(a, m->value, s, constant_globals))
          sema_error_span(m->span, s, errors, "#meta value must be a compile-time constant");
      }
    }
    for (uint32_t f = 0; f < a->structs[i].field_count; ++f) {
      uint32_t fidx = a->structs[i].field_start + f;
      uint32_t fms = a->fields[fidx].meta_start, fmc = a->fields[fidx].meta_count;
      if (fmc) {
        bool done = false;
        sema_ensure_metas_checked(sema, a, fms, fmc, &done, s, errors);
        for (uint32_t k = 0; k < fmc; ++k) {
          DynAstMeta *m = &a->metas[fms + k];
          if (!m->bare_tag && m->type != DYN_TYPE_ERROR && !compile_time_expr(a, m->value, s, constant_globals))
            sema_error_span(m->span, s, errors, "#meta value must be a compile-time constant");
        }
      }
      uint32_t sa = a->fields[fidx].source_alias;
      if (sa > 0 && sa - 1 < a->alias_count && a->aliases[sa - 1].meta_count > 0) {
        DynAstAlias al = a->aliases[sa - 1];
        /* Merge alias #meta with field #meta: field entries override matching alias #meta types. */
        DynAstMeta merged[32];
        uint32_t mcount = 0;
        for (uint32_t k = 0; k < al.meta_count && mcount < 32; ++k) {
          DynAstMeta am = a->metas[al.meta_start + k];
          bool overridden = false;
          for (uint32_t j = 0; j < fmc; ++j)
            if (a->metas[fms + j].type == am.type) { overridden = true; break; }
          if (!overridden) merged[mcount++] = am;
        }
        for (uint32_t j = 0; j < fmc && mcount < 32; ++j)
          merged[mcount++] = a->metas[fms + j];
        uint32_t nstart = (uint32_t)a->meta_count;
        for (uint32_t j = 0; j < mcount; ++j) {
          if (!ast_reserve_meta(a)) break;
          a->metas[a->meta_count++] = merged[j];
        }
        a->fields[fidx].meta_start = nstart;
        a->fields[fidx].meta_count = (uint32_t)a->meta_count - nstart;
      }
    }
  }
  for (uint32_t i = 0; i < a->enum_count && dyn_work_step(&s->context, 1); ++i) {
    if (a->enums[i].is_template || !a->enums[i].meta_count) continue;
    sema_ensure_type_metas(sema, a, DYN_TYPE_ENUM_BASE + i, s, errors);
    for (uint32_t k = 0; k < a->enums[i].meta_count; ++k) {
      DynAstMeta *m = &a->metas[a->enums[i].meta_start + k];
      if (!m->bare_tag && m->type != DYN_TYPE_ERROR && !compile_time_expr(a, m->value, s, constant_globals))
        sema_error_span(m->span, s, errors, "#meta value must be a compile-time constant");
    }
  }
  /* Validate generic struct and enum template constraints on every concrete instance. */
  for (uint32_t i = 0; i < a->struct_count; ++i) {
    if (!a->structs[i].template_of || a->structs[i].open_instance) continue;
    const DynAstStruct *tp = &a->structs[a->structs[i].template_of - 1];
    bool any_c = false;
    for (uint32_t k = 0; k < tp->type_param_count; ++k)
      if (tp->type_constraints[k].kind_mask | tp->type_constraints[k].type_count | tp->type_constraints[k].meta_count) { any_c = true; break; }
    if (!any_c) continue;
    DynAstStruct st = a->structs[i];
    DynAstStruct tmpl = *tp;
    sema_check_type_constraints(sema, a, tmpl.type_constraints, tmpl.type_param_count,
                                st.type_args, st.span, s, errors);
  }
  for (uint32_t i = 0; i < a->enum_count; ++i) {
    if (!a->enums[i].template_of || a->enums[i].open_instance) continue;
    const DynAstEnum *tp = &a->enums[a->enums[i].template_of - 1];
    bool any_c = false;
    for (uint32_t k = 0; k < tp->type_param_count; ++k)
      if (tp->type_constraints[k].kind_mask | tp->type_constraints[k].type_count | tp->type_constraints[k].meta_count) { any_c = true; break; }
    if (!any_c) continue;
    DynAstEnum en = a->enums[i];
    DynAstEnum tmpl = *tp;
    sema_check_type_constraints(sema, a, tmpl.type_constraints, tmpl.type_param_count,
                                en.type_args, en.span, s, errors);
  }
  free(constant_globals);
  for (size_t i = 0; i < a->assert_count; ++i) {
    DynAstAssert *as = &a->asserts[i];
    DynType type = sema_check_expr(sema, a, as->condition, s, errors, DYN_TYPE_BOOL);
    if (type == DYN_TYPE_ERROR)
      continue;
    if (type != DYN_TYPE_BOOL) {
      sema_error_span(as->span, s, errors, "#assert condition must be bool");
      continue;
    }
    int value = assert_value(a, as->condition, 0);
    if (value < 0) {
      unsigned before = *errors;
      DynExprId mat = DYN_NO_EXPR;
      if (sema_ctfe_eval_expr(sema, a, as->condition, DYN_TYPE_BOOL, s, errors, &mat)) {
        value = a->expressions[mat].boolean ? 1 : 0;
      } else if (*errors > before) {
        continue;
      }
    }
    if (value < 0) {
      sema_error_span(as->span, s, errors, "#assert condition must be a compile-time constant");
    } else if (!value) {
      char message[512];
      snprintf(message, sizeof(message), "#assert failed%s%.*s",
               as->message.end_byte ? ": " : "",
               (int)(as->message.end_byte - as->message.start_byte), s->text + as->message.start_byte);
      sema_error_span(as->span, s, errors, message);
    }
  }
  sema_validate_maps(sema, a, s, errors);
  uint32_t structs_before_fns = (uint32_t)a->struct_count;
  uint32_t enums_before_fns = (uint32_t)a->enum_count;
  uint32_t first = 0;
#ifndef _WIN32
  first = sema_parallel(sema, a, s, errors);
#endif
  for (uint32_t f = first; f < a->function_count && dyn_work_step(&s->context, 1); ++f)
    sema_check_function(sema, a, s, errors, f);
  /* Also validate generic struct/enum instances created lazily inside function bodies. */
  for (uint32_t i = structs_before_fns; i < a->struct_count; ++i) {
    if (!a->structs[i].template_of || a->structs[i].open_instance) continue;
    const DynAstStruct *tp = &a->structs[a->structs[i].template_of - 1];
    bool any_c = false;
    for (uint32_t k = 0; k < tp->type_param_count; ++k)
      if (tp->type_constraints[k].kind_mask | tp->type_constraints[k].type_count | tp->type_constraints[k].meta_count) { any_c = true; break; }
    if (!any_c) continue;
    DynAstStruct st = a->structs[i];
    DynAstStruct tmpl = *tp;
    sema_check_type_constraints(sema, a, tmpl.type_constraints, tmpl.type_param_count,
                                st.type_args, st.span, s, errors);
  }
  for (uint32_t i = enums_before_fns; i < a->enum_count; ++i) {
    if (!a->enums[i].template_of || a->enums[i].open_instance) continue;
    const DynAstEnum *tp = &a->enums[a->enums[i].template_of - 1];
    bool any_c = false;
    for (uint32_t k = 0; k < tp->type_param_count; ++k)
      if (tp->type_constraints[k].kind_mask | tp->type_constraints[k].type_count | tp->type_constraints[k].meta_count) { any_c = true; break; }
    if (!any_c) continue;
    DynAstEnum en = a->enums[i];
    DynAstEnum tmpl = *tp;
    sema_check_type_constraints(sema, a, tmpl.type_constraints, tmpl.type_param_count,
                                en.type_args, en.span, s, errors);
  }
  sema_validate_maps(sema, a, s, errors);
  if (!*errors) sema_returned_local_addresses(sema, a, s, errors);
  sema_fill_type_table(sema, a, s, errors);
  sema_report.assert_failed = false;
  sema->current_function = UINT32_MAX;
  return *errors == 0;
}
DynExprId sema_push_expr(DynAstProgram *a, DynAstExpr e) {
  if (a->expression_count == a->expression_capacity) {
    SEMA_SERIAL_ONLY(return DYN_NO_EXPR);
    size_t c = a->expression_capacity ? a->expression_capacity * 2 : 32;
    void *p = realloc(a->expressions, c * sizeof(*a->expressions));
    if (!p) { a->allocation_failed = true; return DYN_NO_EXPR; }
    a->expressions = p; a->expression_capacity = c;
  }
  a->expressions[a->expression_count] = e;
  return (DynExprId)a->expression_count++;
}
static void strip_mark_block(const DynAstProgram *a, uint32_t start, uint32_t count,
                             uint8_t *used, unsigned depth);
static void strip_mark_expr(const DynAstProgram *a, DynExprId id, uint8_t *used, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 128) return;
  const DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_NAME) {
    if (e->integer < a->local_count) used[e->integer] = 1;
    return;
  }
  strip_mark_expr(a, e->left, used, depth + 1);
  strip_mark_expr(a, e->right, used, depth + 1);
  if (e->kind == DYN_EXPR_SLICE)
    strip_mark_expr(a, (DynExprId)e->integer, used, depth + 1);
  if (dyn_expr_has_block(e)) {
    strip_mark_block(a, e->item_start, e->item_count, used, depth + 1);
    return;
  }
  for (uint32_t i = 0; i < e->item_count; ++i)
    strip_mark_expr(a, a->items[e->item_start + i].expression, used, depth + 1);
}
static void strip_mark_block(const DynAstProgram *a, uint32_t start, uint32_t count,
                             uint8_t *used, unsigned depth) {
  if (depth > 128) return;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t sid = a->children[start + i];
    if (sid >= a->statement_count) continue;
    const DynAstStmt *st = &a->statements[sid];
    if (st->kind == DYN_STMT_LOCAL && st->local_id < a->local_count &&
        a->locals[st->local_id].has_const_typeof)
      continue;
    strip_mark_expr(a, st->expression, used, 0);
    strip_mark_expr(a, st->target, used, 0);
    strip_mark_block(a, st->body_start, st->body_count, used, depth + 1);
    strip_mark_block(a, st->else_start, st->else_count, used, depth + 1);
    if (st->kind == DYN_STMT_CASE) {
      for (uint32_t j = 0; j < st->case_arm_count; ++j) {
        const DynAstCaseArm *arm = &a->case_arms[st->case_arm_start + j];
        for (uint32_t k = 0; k < arm->pattern_count; ++k) {
          const DynAstPattern *pat = &a->patterns[arm->pattern_start + k];
          strip_mark_expr(a, pat->first, used, 0);
          strip_mark_expr(a, pat->last, used, 0);
        }
        strip_mark_block(a, arm->body_start, arm->body_count, used, depth + 1);
      }
    }
  }
}
static void strip_rewrite_block(DynAstProgram *a, uint32_t start, uint32_t count,
                                const uint8_t *used, DynExprId *noop_expr, unsigned depth);
static void strip_rewrite_expr(DynAstProgram *a, DynExprId id, const uint8_t *used,
                               DynExprId *noop_expr, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 128) return;
  const DynAstExpr e = a->expressions[id];
  strip_rewrite_expr(a, e.left, used, noop_expr, depth + 1);
  strip_rewrite_expr(a, e.right, used, noop_expr, depth + 1);
  if (e.kind == DYN_EXPR_SLICE)
    strip_rewrite_expr(a, (DynExprId)e.integer, used, noop_expr, depth + 1);
  if (dyn_expr_has_block(&e)) {
    strip_rewrite_block(a, e.item_start, e.item_count, used, noop_expr, depth + 1);
    return;
  }
  for (uint32_t i = 0; i < e.item_count; ++i)
    strip_rewrite_expr(a, a->items[e.item_start + i].expression, used, noop_expr, depth + 1);
}
static void strip_rewrite_block(DynAstProgram *a, uint32_t start, uint32_t count,
                                const uint8_t *used, DynExprId *noop_expr, unsigned depth) {
  if (depth > 128) return;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t sid = a->children[start + i];
    if (sid >= a->statement_count) continue;
    DynAstStmt *st = &a->statements[sid];
    if (st->kind == DYN_STMT_LOCAL && st->local_id < a->local_count &&
        a->locals[st->local_id].has_const_typeof && !used[st->local_id]) {
      if (*noop_expr == DYN_NO_EXPR) {
        *noop_expr = sema_push_expr(a, (DynAstExpr){.kind = DYN_EXPR_BOOL, .type = DYN_TYPE_BOOL,
                                                    .boolean = false, .left = DYN_NO_EXPR,
                                                    .right = DYN_NO_EXPR, .span = st->span});
        st = &a->statements[sid];
        if (*noop_expr == DYN_NO_EXPR) return;
      }
      uint32_t lid = st->local_id;
      *st = (DynAstStmt){.kind = DYN_STMT_EXPR, .span = st->span, .expression = *noop_expr,
                         .target = DYN_NO_EXPR, .assignment_op = DYN_OP_NONE};
      a->locals[lid].type = DYN_TYPE_BOOL;
      continue;
    }
    DynExprId expr = st->expression, target = st->target;
    uint32_t bs = st->body_start, bc = st->body_count;
    uint32_t es = st->else_start, ec = st->else_count;
    uint8_t kind = st->kind;
    uint32_t cs = st->case_arm_start, cc = st->case_arm_count;
    strip_rewrite_expr(a, expr, used, noop_expr, 0);
    strip_rewrite_expr(a, target, used, noop_expr, 0);
    strip_rewrite_block(a, bs, bc, used, noop_expr, depth + 1);
    strip_rewrite_block(a, es, ec, used, noop_expr, depth + 1);
    if (kind == DYN_STMT_CASE) {
      for (uint32_t j = 0; j < cc; ++j) {
        uint32_t abs = a->case_arms[cs + j].body_start;
        uint32_t abc = a->case_arms[cs + j].body_count;
        strip_rewrite_block(a, abs, abc, used, noop_expr, depth + 1);
      }
    }
  }
}
/* Drop `const info := #typeof(T)` locals that were consumed entirely at compile
   time (#for, #case, #if, #type, or folded scalar fields) so their TypeInfo
   struct and TypeMember tables emit zero runtime code, stack, and .data. */
static void sema_strip_comptime_typeinfo(DynAstProgram *a) {
  bool any = false;
  for (size_t i = 0; i < a->local_count; ++i) {
    if (a->locals[i].has_const_typeof) { any = true; break; }
  }
  if (!any) return;
  uint8_t *used = calloc(a->local_count, 1);
  if (!used) return;
  DynExprId noop_expr = DYN_NO_EXPR;
  for (size_t i = 0; i < a->function_count; ++i) {
    const DynAstFn *f = &a->functions[i];
    if (f->foreign || f->is_generic || !f->body_count || !f->local_count) continue;
    bool fn_has = false;
    for (uint32_t l = 0; l < f->local_count; ++l) {
      if (f->local_start + l < a->local_count && a->locals[f->local_start + l].has_const_typeof) {
        fn_has = true;
        break;
      }
    }
    if (!fn_has) continue;
    strip_mark_block(a, f->body_start, f->body_count, used, 0);
    strip_rewrite_block(a, f->body_start, f->body_count, used, &noop_expr, 0);
  }
  free(used);
}
/* main takes nothing: a program that wants its arguments calls
   process.start() itself, so nothing runs before main's first line. */
static void sema_main_init(DynAstProgram *a, const DynSource *s, unsigned *errors) {
  for (size_t i = 0; i < a->function_count; ++i) {
    DynAstFn *f = &a->functions[i];
    if (f->is_main && f->param_count)
      sema_error_span(f->name, s, errors, "main takes no parameters; call process.start() or process.arguments() for arguments");
    if (f->is_main && sema_type_is_fallible(a, f->return_type)) {
      DynType ok_t = a->enums[f->return_type - DYN_TYPE_ENUM_BASE].ok_type;
      if (ok_t != DYN_TYPE_VOID && ok_t != DYN_TYPE_I32)
        sema_error_span(f->name, s, errors, "fallible main must return !E, !, or i32!E");
    }
  }
}
bool dyn_sema_base(DynAstProgram *a, const DynSource *s, unsigned *errors) {
  sema_type_hashes_reset();
  sema_report.assert_failed = sema_report.has_origin = false;
  dyn_ast_take_gap_module(sema_report.gap_module, sizeof(sema_report.gap_module));
  Sema sema = {.program = a,
               .pointer_bytes = dyn_target_pointer_bytes(dyn_context_target(&s->context)),
               .current_function = UINT32_MAX,
               .current_return_type = DYN_TYPE_VOID};
  for (size_t i = 0; i < a->array_count; ++i) {
    if (a->arrays[i].length && !dyn_ast_type_is_open(a, a->arrays[i].element) &&
        !sema_type_layout(&sema, a, DYN_TYPE_ARRAY_BASE + (DynType)i, false))
      sema_error_span((DynSpan){0}, s, errors, "array layout exceeds target address space or has an unsized element");
  }
  bool ready = sema_names_build(&sema.functions, a, s, true) &&
               sema_names_build(&sema.globals, a, s, false);
  if (!ready) {
    a->allocation_failed = true;
    sema_error_span((DynSpan){0}, s, errors, "out of memory indexing symbols");
  }
  bool ok = ready && sema_program(&sema, a, s, errors);
  /* #typeof(T).kind and the other scalar fields are constants: fold them so
     generic code branching on them compiles to the one branch it takes. */
  for (size_t i = 0; ok && i < a->expression_count; ++i) {
    DynAstExpr *e = &a->expressions[i];
    if (e->kind != DYN_EXPR_FIELD || e->left == DYN_NO_EXPR) continue;
    DynExprId base = e->left;
    if (a->expressions[base].kind == DYN_EXPR_NAME &&
        a->expressions[base].integer < a->local_count &&
        a->locals[a->expressions[base].integer].has_const_init)
      base = a->locals[a->expressions[base].integer].const_init;
    else if (a->expressions[base].kind == DYN_EXPR_GLOBAL &&
             a->expressions[base].integer < a->global_count &&
             a->globals[a->expressions[base].integer].is_const)
      base = a->globals[a->expressions[base].integer].initializer;
    if (base == DYN_NO_EXPR || base >= a->expression_count) continue;
    const DynAstExpr *info = &a->expressions[base];
    if (info->kind != DYN_EXPR_STRUCT || !info->boolean_reflection) continue;
    for (uint32_t k = 0; k < info->item_count; ++k) {
      if (a->items[info->item_start + k].field_index != e->integer) continue;
      const DynAstExpr *value = &a->expressions[a->items[info->item_start + k].expression];
      if (value->kind == DYN_EXPR_INT || value->kind == DYN_EXPR_ENUM ||
          value->kind == DYN_EXPR_BOOL || value->kind == DYN_EXPR_FLOAT ||
          value->kind == DYN_EXPR_STRING) {
        DynSpan span = e->span;
        *e = *value;
        e->span = span;
      }
      break;
    }
  }
  /* An if on a compile-time condition keeps only the branch it takes:
     `if #typeof(K).kind == TypeKind.Slice` in a generic body costs nothing. */
  for (size_t i = 0; ok && i < a->statement_count; ++i) {
    DynAstStmt *st = &a->statements[i];
    if (st->kind != DYN_STMT_IF || st->expression == DYN_NO_EXPR) continue;
    int value = assert_value(a, st->expression, 0);
    if (value < 0) continue;
    DynExprId literal = sema_push_expr(a, (DynAstExpr){.kind = DYN_EXPR_BOOL, .type = DYN_TYPE_BOOL,
                                                        .boolean = value != 0, .left = DYN_NO_EXPR,
                                                        .right = DYN_NO_EXPR, .span = a->expressions[st->expression].span});
    if (literal == DYN_NO_EXPR) break;
    st = &a->statements[i];
    st->expression = literal;
    if (value) st->else_count = 0;
    else st->body_count = 0;
    /* Gone entirely where possible, so inlining costs see only live code. */
    if (value && st->body_count == 1 && a->children[st->body_start] != i)
      *st = a->statements[a->children[st->body_start]];
    else if (!value && st->else_count == 0)
      *st = (DynAstStmt){.kind = DYN_STMT_EXPR, .span = st->span, .expression = literal,
                         .target = DYN_NO_EXPR, .assignment_op = DYN_OP_NONE};
  }
  if (ok) {
    unsigned before = *errors;
    sema_main_init(a, s, errors);
    ok = *errors == before && !a->allocation_failed;
  }
  if (ok) {
    unsigned before = *errors;
    sema_infer_and_check_ties(&sema, a, s, errors);
    if (*errors == before && !a->allocation_failed)
      sema_check_call_exclusivity(a, s, errors);
    if (*errors == before && !a->allocation_failed)
      sema_vet_concurrency(a, s, errors);
    ok = *errors == before && !a->allocation_failed;
  }
  if (ok) {
    sema_run_correctness_passes(a, s);
    if (a->allocation_failed) ok = false;
  }
  if (ok && s->context.vet)
    sema_run_vet_passes(&sema, a, s);
  if (ok && !a->skip_lowering) {
    sema_strip_comptime_typeinfo(a);
    sema_lower_regions_all(&sema, a, s);
    if (a->allocation_failed) {
      sema_error_span((DynSpan){0}, s, errors, "out of memory lowering regions");
      ok = false;
    }
  }
  if (ok && !a->skip_lowering) {
    sema_lower_errors_all(&sema, a, s);
    if (a->allocation_failed) {
      sema_error_span((DynSpan){0}, s, errors, "out of memory lowering error handling");
      ok = false;
    }
  }
  if (a->type_capacity_exceeded) {
    sema_error_span((DynSpan){0}, s, errors, "interned type capacity exceeded");
    ok = false;
  }
  free(sema.functions.buckets);
  free(sema.functions.next);
  free(sema.functions.mods);
  free(sema.globals.buckets);
  free(sema.globals.next);
  free(sema.globals.mods);
  free(sema.locals.buckets);
  free(sema.locals.next);
  free(sema.active_loops);
  free(sema.hoists);
  free(sema.yield_stmts);
  sema_type_hashes_reset();
  return ok;
}

/* Exported wrappers for sema_comptime.c */
void sema_error_out_of_memory(DynSpan span, const DynSource *s, unsigned *e) { error_out_of_memory(span, s, e); }
void sema_note_span(DynSpan span, const DynSource *s, const char *m) { note_span(span, s, m); }
bool sema_signed_int(Sema *sema, DynType t) { return signed_int(sema, t); }
uint32_t sema_find_local(Sema *sema, DynAstProgram *a, DynSpan name, const DynSource *s) { return find_local(sema, a, name, s); }
const char *sema_local_name_conflict(Sema *sema, DynAstProgram *a, DynSpan name, const DynSource *s, bool binding) { return local_name_conflict(sema, a, name, s, binding); }
bool sema_range_bound_literal(Sema *sema, DynAstProgram *a, DynExprId id, const DynSource *s) { return range_bound_literal(sema, a, id, s); }
bool sema_lossless(Sema *sema, DynType from, DynType to) { return lossless(sema, from, to); }
uint32_t sema_error_members(const DynAstProgram *a, DynType t, DynType out[64]) { return error_members(a, t, out); }
DynExprId sema_assert_operand(DynAstProgram *a, DynExprId id) { return assert_operand(a, id); }
int sema_assert_value(DynAstProgram *a, DynExprId id, unsigned depth) { return assert_value(a, id, depth); }
ConstantInt sema_constant_int_at(DynAstProgram *a, DynExprId id, unsigned follow) { return constant_int_at(a, id, follow); }
ConstantUInt sema_constant_uint_at(DynAstProgram *a, DynExprId id, unsigned follow) { return constant_uint_at(a, id, follow); }
uint64_t sema_reflection_type_id(const DynAstProgram *a, DynType type) { return reflection_type_id(a, type); }
bool sema_expr_is_lvalue(const DynAstProgram *a, DynExprId id) { return expr_is_lvalue(a, id); }
bool sema_mutable_case_subject(DynAstProgram *a, DynExprId id) { return mutable_case_subject(a, id); }
