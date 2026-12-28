#include <ctype.h>
#include "dyn.h"
#include "dyn_compact.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static void quote(const char *s) {
  fputc('"', stderr);
  for (; s && *s; ++s) {
    unsigned char c = (unsigned char)*s;
    if (c == '"' || c == '\\') {
      fputc('\\', stderr);
      fputc(c, stderr);
    } else if (c == '\n')
      fputs("\\n", stderr);
    else if (c == '\r')
      fputs("\\r", stderr);
    else if (c == '\t')
      fputs("\\t", stderr);
    else if (c < 32)
      fprintf(stderr, "\\u%04x", c);
    else
      fputc(c, stderr);
  }
  fputc('"', stderr);
}
/* The fix waiting for its diagnostic; see dyn_diagnostic_fix. */
typedef struct PendingFix {
  const DynSource *source;
  size_t at, start, end;
  /* A call rewritten whole keeps its arguments, which can run long. */
  char replacement[4096];
  bool set, certain, insert_use;
  /* The second edit; see dyn_diagnostic_fix_also. */
  size_t also_start, also_end;
  char also[256];
  bool also_set;
} PendingFix;
static DYN_THREAD_LOCAL PendingFix pending_fix;
static DYN_THREAD_LOCAL DynFixSink fix_sink;
static DYN_THREAD_LOCAL void *fix_sink_data;
void dyn_diagnostic_fix_sink(DynFixSink sink, void *data) {
  fix_sink = sink;
  fix_sink_data = data;
}
void dyn_diagnostic_fix_sink_get(DynFixSink *sink, void **data) {
  if (sink) *sink = fix_sink;
  if (data) *data = fix_sink_data;
}
void dyn_diagnostic_fix(const DynSource *source, size_t at, size_t start, size_t end, const char *replacement,
                        bool certain) {
  size_t length = replacement ? strlen(replacement) : 0;
  if (!source || end < start || length >= sizeof(pending_fix.replacement)) return;
  if (dyn_source_in_prelude(source, at) || dyn_source_in_prelude(source, start)) return;
  pending_fix = (PendingFix){.source = source, .at = at, .start = start, .end = end, .set = true, .certain = certain};
  memcpy(pending_fix.replacement, replacement ? replacement : "", length + 1);
}
void dyn_diagnostic_fix_insert_use(const DynSource *source, size_t at, const char *module, bool certain) {
  if (!source || !module || !module[0] || dyn_source_in_prelude(source, at)) return;
  char line[256];
  int written = snprintf(line, sizeof(line), "use \"%s\"\n", module);
  if (written <= 0 || (size_t)written >= sizeof(line)) return;
  pending_fix = (PendingFix){.source = source, .at = at, .start = at, .end = at, .set = true, .certain = certain,
                             .insert_use = true};
  memcpy(pending_fix.replacement, line, (size_t)written + 1);
}
void dyn_diagnostic_fix_also(const DynSource *source, size_t start, size_t end, const char *replacement) {
  size_t length = replacement ? strlen(replacement) : 0;
  if (!pending_fix.set || pending_fix.source != source || end < start || length >= sizeof(pending_fix.also)) {
    /* A fix that cannot carry its second edit is not the fix: drop both. */
    pending_fix.set = false;
    return;
  }
  pending_fix.also_start = start;
  pending_fix.also_end = end;
  pending_fix.also_set = true;
  memcpy(pending_fix.also, replacement ? replacement : "", length + 1);
}
/* A located fix, for output. */
typedef struct Fix {
  const char *replacement, *path, *text;
  size_t start, end;
  unsigned line, column, end_line, end_column;
  bool certain;
  /* The second edit, in the same file, when also is set. */
  const char *also;
  size_t also_start, also_end;
  unsigned also_line, also_column, also_end_line, also_end_column;
} Fix;
static void report(const DynContext *context, const char *severity,
                   const char *path, unsigned line, unsigned column,
                   unsigned end_line, unsigned end_column,
                   const char *message, const Fix *fix);
void dyn_diagnostic(const DynContext *context, const char *severity,
                    const char *path, unsigned line, unsigned column,
                    unsigned end_line, unsigned end_column,
                    const char *message) {
  report(context, severity, path, line, column, end_line, end_column, message, NULL);
}
bool dyn_use_color(FILE *stream) {
  const char *force = getenv("CLICOLOR_FORCE");
  if (force && force[0] && strcmp(force, "0")) return true;
  const char *no_color = getenv("NO_COLOR");
  if (no_color && no_color[0]) return false;
  const char *term = getenv("TERM");
  if (term && !strcmp(term, "dumb")) return false;
#ifdef _WIN32
  return _isatty(_fileno(stream)) != 0;
#else
  return isatty(fileno(stream)) != 0;
#endif
}
static bool diagnostic_use_color(FILE *stream) {
  return dyn_use_color(stream);
}
static const char *severity_color(const char *severity) {
  if (!severity) return "\x1b[1m";
  if (!strcmp(severity, "error")) return "\x1b[1;31m";
  if (!strcmp(severity, "warning")) return "\x1b[1;33m";
  if (!strcmp(severity, "note") || !strcmp(severity, "help")) return "\x1b[1;36m";
  if (!strcmp(severity, "fix")) return "\x1b[1;32m";
  if (!strcmp(severity, "suggestion")) return "\x1b[1;36m";
  return "\x1b[1m";
}
static void print_diagnostic_message(const char *message, bool color) {
  if (!color || !message) {
    fputs(message ? message : "", stderr);
    return;
  }
  const char *help = strstr(message, "; help: ");
  if (help) {
    fwrite(message, 1, (size_t)(help - message), stderr);
    fputs("; \x1b[1;36mhelp:\x1b[0m ", stderr);
    fputs(help + 8, stderr);
    return;
  }
  fputs(message, stderr);
}
void dyn_diagnostic_module(const DynContext *context, const char *severity, const char *path, const char *message) {
  /* Editors and JSON readers need a place: the module's first line. */
  if (context && (context->diagnostic || context->json_diagnostics || (context->work && context->work->status))) {
    report(context, severity, path, 1, 1, 1, 1, message, NULL);
    return;
  }
  bool color = diagnostic_use_color(stderr);
  if (color) {
    fprintf(stderr, "%s%s:\x1b[0m ", severity_color(severity), severity);
    print_diagnostic_message(message, true);
    fputc('\n', stderr);
  } else {
    fprintf(stderr, "%s: %s\n", severity, message);
  }
}
static void report(const DynContext *context, const char *severity,
                   const char *path, unsigned line, unsigned column,
                   unsigned end_line, unsigned end_column,
                   const char *message, const Fix *fix) {
  if (context && context->work && context->work->status) {
    if (context->work->reported) return;
    context->work->reported = true;
    severity = "error";
    message = context->work->status == DYN_WORK_CANCELLED ? "analysis cancelled" : "analysis work budget exceeded";
  }
  if (context && context->diagnostic) {
    context->diagnostic(severity, path, line, column, end_line, end_column,
                        message, context->diagnostic_data);
    return;
  }
  if (!context || !context->json_diagnostics) {
    bool color = diagnostic_use_color(stderr);
    if (color) {
      fprintf(stderr, "\x1b[1m%s:%u:%u:\x1b[0m %s%s:\x1b[0m ", path ? path : "<compiler>", line,
              column, severity_color(severity), severity);
      print_diagnostic_message(message, true);
      fputc('\n', stderr);
    } else {
      fprintf(stderr, "%s:%u:%u: %s: %s\n", path ? path : "<compiler>", line,
              column, severity, message);
    }
    return;
  }
  fputs("{\"severity\":", stderr);
  quote(severity);
  fputs(",\"message\":", stderr);
  quote(message);
  fputs(",\"path\":", stderr);
  quote(path ? path : "");
  fprintf(stderr,
          ",\"range\":{\"start\":{\"line\":%u,\"column\":%u},"
          "\"end\":{\"line\":%u,\"column\":%u}}",
          line, column, end_line ? end_line : line,
          end_column ? end_column : column);
  if (fix) {
    fputs(",\"fix\":{\"replacement\":", stderr);
    quote(fix->replacement);
    fputs(",\"path\":", stderr);
    quote(fix->path ? fix->path : "");
    fprintf(stderr, ",\"certain\":%s", fix->certain ? "true" : "false");
    fprintf(stderr,
            ",\"offset\":%zu,\"length\":%zu,\"range\":{\"start\":{\"line\":%u,\"column\":%u},"
            "\"end\":{\"line\":%u,\"column\":%u}}",
            fix->start, fix->end - fix->start, fix->line, fix->column, fix->end_line, fix->end_column);
    if (fix->also) {
      fputs(",\"also\":{\"replacement\":", stderr);
      quote(fix->also);
      fprintf(stderr,
              ",\"offset\":%zu,\"length\":%zu,\"range\":{\"start\":{\"line\":%u,\"column\":%u},"
              "\"end\":{\"line\":%u,\"column\":%u}}}",
              fix->also_start, fix->also_end - fix->also_start, fix->also_line, fix->also_column,
              fix->also_end_line, fix->also_end_column);
    }
    fputs("}", stderr);
  }
  fputs("}\n", stderr);
}

/* The source line under a text diagnostic, with the span underlined:

     8 |   total := count + "a"
       |                    ^~~

   Tabs in the line are kept under the caret so the marks line up. A span
   that continues past its first line is underlined to the line's end. */
static void diagnostic_snippet(const char *text, size_t length, size_t at, size_t end_at, unsigned line,
                               const char *severity) {
  if (!text || at > length) return;
  size_t first = at;
  while (first && text[first - 1] != '\n') --first;
  size_t last = at;
  while (last < length && text[last] != '\n' && text[last] != '\r') ++last;
  if (last - first > 400) return;
  if (end_at < at || end_at > last) end_at = last;
  if (end_at == at) end_at = at + 1;
  bool color = diagnostic_use_color(stderr);
  char number[16];
  int width = snprintf(number, sizeof(number), "%u", line);
  if (color)
    fprintf(stderr, " \x1b[1;34m%s |\x1b[0m ", number);
  else
    fprintf(stderr, " %s | ", number);
  for (size_t i = first; i < last;) {
    unsigned char c = (unsigned char)text[i];
    if (c == '\t') {
      fputc('\t', stderr);
      ++i;
    } else if (c < 0x20 || c == 0x7f) {
      fputc('?', stderr);
      ++i;
    } else if (c < 0x80) {
      fputc(c, stderr);
      ++i;
    } else if (c == 0xc2 && i + 1 < last &&
               (unsigned char)text[i + 1] >= 0x80 && (unsigned char)text[i + 1] <= 0x9f) {
      fputc('?', stderr);
      i += 2;
    } else if ((c & 0xe0) == 0xc0 && c >= 0xc2 && i + 1 < last &&
               ((unsigned char)text[i + 1] & 0xc0) == 0x80) {
      fwrite(text + i, 1, 2, stderr);
      i += 2;
    } else if ((c & 0xf0) == 0xe0 && i + 2 < last &&
               ((unsigned char)text[i + 1] & 0xc0) == 0x80 &&
               ((unsigned char)text[i + 2] & 0xc0) == 0x80) {
      fwrite(text + i, 1, 3, stderr);
      i += 3;
    } else if ((c & 0xf8) == 0xf0 && c <= 0xf4 && i + 3 < last &&
               ((unsigned char)text[i + 1] & 0xc0) == 0x80 &&
               ((unsigned char)text[i + 2] & 0xc0) == 0x80 &&
               ((unsigned char)text[i + 3] & 0xc0) == 0x80) {
      fwrite(text + i, 1, 4, stderr);
      i += 4;
    } else {
      fputc('?', stderr);
      ++i;
    }
  }
  if (color)
    fprintf(stderr, "\n \x1b[1;34m%*s |\x1b[0m ", width, "");
  else
    fprintf(stderr, "\n %*s | ", width, "");
  for (size_t i = first; i < at; ++i) {
    unsigned char c = (unsigned char)text[i];
    if ((c & 0xc0) == 0x80) continue;
    fputc(c == '\t' ? '\t' : ' ', stderr);
  }
  if (color) fputs(severity_color(severity), stderr);
  fputc('^', stderr);
  for (size_t i = at + 1; i < end_at; ++i)
    if (((unsigned char)text[i] & 0xc0) != 0x80) fputc('~', stderr);
  if (color) fputs("\x1b[0m", stderr);
  fputc('\n', stderr);
}
/* One edit of a text fix line: "insert 'x' at 3:1", "delete 'y'" or
   "replace 'y' with 'x'". A whole line inserted or deleted is shown
   without its line break. */
static int fix_shown(const char *text, size_t length) {
  if (length && text[length - 1] == '\n') --length;
  if (length && text[length - 1] == '\r') --length;
  return (int)length;
}
static void fix_edit_text(const char *text, size_t start, size_t end, const char *replacement, unsigned line,
                          unsigned column) {
  if (start == end)
    fprintf(stderr, "insert '%.*s' at %u:%u", fix_shown(replacement, strlen(replacement)), replacement, line, column);
  else if (!replacement[0])
    fprintf(stderr, "delete '%.*s'", fix_shown(text + start, end - start), text + start);
  else
    fprintf(stderr, "replace '%.*s' with '%s'", (int)(end - start), text + start, replacement);
}
DYN_THREAD_LOCAL DynDiagnosticCapture *dyn_diagnostic_capture;
static bool diagnostic_keep(DynDiagnosticCapture *capture, const char *severity, const DynSource *source,
                            size_t start, size_t end, const char *message, const PendingFix *fix) {
  if (capture->count == capture->capacity) {
    size_t capacity = capture->capacity ? 2 * capture->capacity : 16;
    DynDiagnosticRecord *grown = realloc(capture->items, capacity * sizeof(*grown));
    if (!grown) return false;
    capture->items = grown; capture->capacity = capacity;
  }
  char *kept_severity = strdup(severity), *kept_message = strdup(message);
  char *kept_fix = fix ? strdup(fix->replacement) : NULL;
  char *kept_also = fix && fix->also_set ? strdup(fix->also) : NULL;
  if (!kept_severity || !kept_message || (fix && !kept_fix) || (fix && fix->also_set && !kept_also)) {
    free(kept_severity); free(kept_message); free(kept_fix); free(kept_also);
    return false;
  }
  capture->items[capture->count++] = (DynDiagnosticRecord){source, start, end, kept_severity, kept_message,
                                                           fix ? fix->start : 0, fix ? fix->end : 0, kept_fix,
                                                           fix && fix->certain, fix && fix->insert_use,
                                                           kept_also ? fix->also_start : 0,
                                                           kept_also ? fix->also_end : 0, kept_also};
  return true;
}
void dyn_diagnostic_replay(DynDiagnosticCapture *capture, size_t first, size_t count) {
  DynDiagnosticCapture *kept = dyn_diagnostic_capture;
  dyn_diagnostic_capture = NULL;
  for (size_t i = first; i < first + count && i < capture->count; ++i) {
    DynDiagnosticRecord *r = &capture->items[i];
    if (r->replacement) {
      dyn_diagnostic_fix(r->source, r->start, r->fix_start, r->fix_end, r->replacement, r->certain);
      pending_fix.insert_use = r->insert_use;
    }
    if (r->replacement && r->also) dyn_diagnostic_fix_also(r->source, r->also_start, r->also_end, r->also);
    dyn_diagnostic_source(r->severity, r->source, r->start, r->end, r->message);
  }
  dyn_diagnostic_capture = kept;
}
/* Byte offset in an original file where a new `use` line belongs: right after
   the last leading `use` line, or after leading #! / #target lines. */
static size_t file_use_insert_offset(const char *text, size_t length, unsigned *line_out) {
  size_t at = 0, after_header = 0, after_use = 0;
  bool seen_code = false;
  while (at < length && !seen_code) {
    size_t line_start = at;
    size_t nl = at;
    while (nl < length && text[nl] != '\n') ++nl;
    size_t next = nl < length ? nl + 1 : nl;
    size_t trim = line_start;
    while (trim < nl && (text[trim] == ' ' || text[trim] == '\t' || text[trim] == '\r')) ++trim;
    if (trim == nl || (trim + 1 < nl && text[trim] == '/' && text[trim + 1] == '/')) {
      at = next;
      continue;
    }
    if (line_start == 0 && trim + 1 < nl && text[trim] == '#' && text[trim + 1] == '!') {
      after_header = next;
      at = next;
      continue;
    }
    if ((trim + 7 <= nl && !memcmp(text + trim, "#target", 7)) ||
        (trim + 4 <= nl && !memcmp(text + trim, "#raw", 4)) ||
        (trim + 14 <= nl && !memcmp(text + trim, "#no_race_check", 14))) {
      after_header = next;
      at = next;
      continue;
    }
    if (trim + 4 <= nl && !memcmp(text + trim, "use", 3) &&
        (text[trim + 3] == ' ' || text[trim + 3] == '\t')) {
      after_use = next;
      at = next;
      continue;
    }
    seen_code = true;
  }
  size_t insert = after_use ? after_use : after_header;
  unsigned line = 1;
  for (size_t i = 0; i < insert && i < length; ++i)
    if (text[i] == '\n') ++line;
  *line_out = line;
  return insert;
}
void dyn_diagnostic_capture_free(DynDiagnosticCapture *capture) {
  for (size_t i = 0; i < capture->count; ++i) {
    free(capture->items[i].severity);
    free(capture->items[i].message);
    free(capture->items[i].replacement);
    free(capture->items[i].also);
  }
  free(capture->items);
  *capture = (DynDiagnosticCapture){0};
}
void dyn_diagnostic_source(const char *severity, const DynSource *source,
                           size_t start, size_t end, const char *message) {
  PendingFix pending = pending_fix;
  pending_fix.set = false;
  const PendingFix *fix = pending.set && pending.source == source && pending.at == start ? &pending : NULL;
  /* Without memory to keep it, report it now: out of order beats lost. */
  if (dyn_diagnostic_capture && diagnostic_keep(dyn_diagnostic_capture, severity, source, start, end, message, fix)) return;
  const char *path, *end_path;
  unsigned line, column, end_line, end_column;
  dyn_source_location(source, start, &path, &line, &column);
  dyn_source_location(source, end, &end_path, &end_line, &end_column);
  if (end < start ||
      (path != end_path && (!path || !end_path || strcmp(path, end_path)))) {
    end_line = line;
    end_column = column + 1;
  }
  /* A fix inside one file, located in that file's own bytes. */
  Fix located = {0};
  bool has_fix = false;
  if (fix && fix->insert_use) {
    const char *fix_path, *text;
    size_t length, orig_at;
    dyn_source_position(source, start, &fix_path, &text, &length, &orig_at);
    if (fix_path && text) {
      unsigned ins_line = 1;
      size_t ins_at = file_use_insert_offset(text, length, &ins_line);
      located = (Fix){.replacement = fix->replacement, .path = fix_path, .text = text, .start = ins_at, .end = ins_at,
                      .line = ins_line, .column = 1, .end_line = ins_line, .end_column = 1, .certain = fix->certain};
      has_fix = true;
      if (fix_sink) {
        DynFixReport reported = {fix_path, fix->replacement, ins_at, 0, ins_line, 1, ins_line, 1, fix->certain,
                                 NULL, 0, 0, 0, 0, 0, 0};
        fix_sink(&reported, fix_sink_data);
      }
    }
  } else if (fix) {
    const char *fix_path, *fix_end_path, *text;
    size_t length, fix_at, fix_end_at;
    dyn_source_position(source, fix->start, &fix_path, &text, &length, &fix_at);
    dyn_source_position(source, fix->end, &fix_end_path, &text, &length, &fix_end_at);
    /* The second edit must land in the same file, or the fix is dropped. */
    const char *also_path = NULL, *also_end_path = NULL;
    size_t also_at = 0, also_end_at = 0;
    bool also_ok = true;
    if (fix->also_set) {
      const char *also_text;
      size_t also_length;
      dyn_source_position(source, fix->also_start, &also_path, &also_text, &also_length, &also_at);
      dyn_source_position(source, fix->also_end, &also_end_path, &also_text, &also_length, &also_end_at);
      also_ok = also_path && also_end_path && fix_path && !strcmp(also_path, fix_path) &&
                !strcmp(also_end_path, fix_path) && also_at <= also_end_at;
    }
    if (also_ok && fix_path && fix_end_path && !strcmp(fix_path, fix_end_path) && fix_at <= fix_end_at) {
      located = (Fix){.replacement = fix->replacement, .path = fix_path, .text = text, .start = fix_at, .end = fix_end_at,
                      .certain = fix->certain};
      const char *ignored;
      dyn_source_location(source, fix->start, &ignored, &located.line, &located.column);
      dyn_source_location(source, fix->end, &ignored, &located.end_line, &located.end_column);
      if (fix->also_set) {
        located.also = fix->also;
        located.also_start = also_at;
        located.also_end = also_end_at;
        dyn_source_location(source, fix->also_start, &ignored, &located.also_line, &located.also_column);
        dyn_source_location(source, fix->also_end, &ignored, &located.also_end_line, &located.also_end_column);
      }
      has_fix = true;
      if (fix_sink) {
        DynFixReport reported = {fix_path, fix->replacement, fix_at, fix_end_at - fix_at, located.line,
                                 located.column, located.end_line, located.end_column, fix->certain,
                                 located.also, also_at, also_end_at - also_at, located.also_line,
                                 located.also_column, located.also_end_line, located.also_end_column};
        fix_sink(&reported, fix_sink_data);
      }
    }
  }
  const DynContext *context = &source->context;
  if (context->work && context->work->status) {
    dyn_diagnostic(context, severity, path, line, column, end_line, end_column, message);
    return;
  }
  report(context, severity, path, line, column, end_line, end_column, message, has_fix ? &located : NULL);
  if (context->diagnostic || context->json_diagnostics)
    return;
  const char *text;
  size_t length, at, end_at;
  dyn_source_position(source, start, &path, &text, &length, &at);
  dyn_source_position(source, end, &end_path, &text, &length, &end_at);
  if (path != end_path && (!path || !end_path || strcmp(path, end_path))) end_at = at;
  /* The compiler's prelude is not the reader's source. */
  if (!dyn_source_in_prelude(source, start)) diagnostic_snippet(text, length, at, end_at, line, severity);
  if (has_fix) {
    /* dyn fix applies a fix; a suggestion is a guess to check by hand. */
    const char *label = located.certain ? "fix" : "suggestion";
    if (diagnostic_use_color(stderr))
      fprintf(stderr, " %s%s:\x1b[0m ", severity_color(label), label);
    else
      fprintf(stderr, " %s: ", label);
    fix_edit_text(located.text, located.start, located.end, located.replacement, located.line, located.column);
    if (located.also) {
      fputs(", and ", stderr);
      fix_edit_text(located.text, located.also_start, located.also_end, located.also, located.also_line,
                    located.also_column);
    }
    fputc('\n', stderr);
  }
}

/* Parser diagnostics name the offending token and what was expected. */
static size_t syntax_token_end(const char *text, size_t length, size_t at) {
  unsigned char c = (unsigned char)text[at];
  size_t end = at + 1;
  if (c == '_' || (c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'z')) {
    while (end < length) {
      c = (unsigned char)text[end];
      if (c != '_' && !(c >= '0' && c <= '9') && !((c | 32) >= 'a' && (c | 32) <= 'z')) break;
      ++end;
    }
  } else if (c >= 0x80)
    while (end < length && ((unsigned char)text[end] & 0xc0) == 0x80) ++end;
  else if (strchr(":=<>!&|+-*/%^.~", c))
    while (end < length && end - at < 3 && text[end] && strchr(":=<>!&|+-*/%^.~", text[end])) ++end;
  return end - at > 32 ? at + 32 : end;
}
void dyn_syntax_error_message(const char *text, size_t length, uint32_t offset,
                              const char *error, const char *expected,
                              char *message, size_t capacity, uint32_t *token_end) {
  size_t start = offset;
  if (start > length) start = length;
  size_t end = start;
  char found[48];
  if (start == length) snprintf(found, sizeof(found), "end of file");
  else {
    end = syntax_token_end(text, length, start);
    unsigned char c = (unsigned char)text[start];
    if (c == '\n') snprintf(found, sizeof(found), "end of line");
    else if (c < 0x20 || c == 0x7f) snprintf(found, sizeof(found), "U+%04X", c);
    else if (c >= 0x80) {
      /* Name the code point: it may be invisible or a line separator. */
      unsigned value = c >= 0xf0 ? c & 7 : c >= 0xe0 ? c & 15 : c & 31;
      for (size_t i = start + 1; i < end; ++i)
        value = value << 6 | ((unsigned char)text[i] & 63);
      snprintf(found, sizeof(found), "U+%04X", value);
    } else snprintf(found, sizeof(found), "'%.*s'", (int)(end - start), text + start);
  }
  /* A list item on the next line where the list should close: a comma is
     missing at the end of the line above. */
  bool next_line = false;
  if (expected && !strcmp(expected, "}") &&
      start < length && (isalnum((unsigned char)text[start]) || text[start] == '_' || text[start] == '.' ||
                         text[start] == '"' || text[start] == '-')) {
    size_t back = start;
    while (back && (text[back - 1] == ' ' || text[back - 1] == '\t' || text[back - 1] == '\r')) --back;
    next_line = back && text[back - 1] == '\n';
  }
  if (next_line)
    snprintf(message, capacity, "expected ',' or '%s', found %s: is a comma missing at the end of the line above?",
             expected, found);
  else if (expected)
    snprintf(message, capacity, "expected '%s', found %s", expected, found);
  else if (!strcmp(error, "unexpected token"))
    snprintf(message, capacity, "unexpected %s", found);
  else if (!strcmp(error, "unexpected character"))
    snprintf(message, capacity, "unexpected character %s", found);
  else if (!strncmp(error, "expected ", 9))
    snprintf(message, capacity, "%s, found %s", error, found);
  else
    snprintf(message, capacity, "%s", error);
  *token_end = (uint32_t)end;
}
/* Whether the line holding at ends with `name++` or `name--`, as in C; a
   newline does not end a Dyn expression, so the error can land anywhere on
   that line. operator_at is the first + or -. */
static bool increment_at(const char *text, size_t length, size_t at, size_t *operator_at) {
  if (at > length) return false;
  size_t end = at;
  while (end < length && text[end] != '\n') ++end;
  while (end > at && (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\r')) --end;
  if (end < at + 3) {
    size_t line = at;
    while (line && text[line - 1] != '\n') --line;
    if (end < line + 3) return false;
  }
  char sign = text[end - 1];
  if ((sign != '+' && sign != '-') || text[end - 2] != sign) return false;
  char before = text[end - 3];
  if (!(isalnum((unsigned char)before) || before == '_' || before == ']' || before == ')')) return false;
  *operator_at = end - 2;
  return true;
}
/* `let name = value`, `var name: T = value` or `let mut name = value` at at:
   the name, and where its `:` or `=` is. */
static bool declaration_at(const char *text, size_t length, size_t at, size_t *name_at, size_t *name_end,
                           size_t *after) {
  if (length - at < 6 || (memcmp(text + at, "let ", 4) && memcmp(text + at, "var ", 4))) return false;
  size_t k = at + 4;
  while (k < length && text[k] == ' ') ++k;
  if (length - k > 4 && !memcmp(text + k, "mut ", 4)) {
    k += 4;
    while (k < length && text[k] == ' ') ++k;
  }
  *name_at = k;
  while (k < length && (isalnum((unsigned char)text[k]) || text[k] == '_')) ++k;
  if (k == *name_at) return false;
  *name_end = k;
  while (k < length && text[k] == ' ') ++k;
  if (k >= length) return false;
  if (text[k] == ':' || (text[k] == '=' && k + 1 < length && text[k + 1] != '=')) {
    *after = k;
    return true;
  }
  return false;
}
static bool name_byte(char c) {
  return isalnum((unsigned char)c) || c == '_';
}
/* Whether text at at is the word w and not part of a longer name. */
static bool word_is(const char *text, size_t length, size_t at, const char *w) {
  size_t n = strlen(w);
  if (at > length || length - at < n || memcmp(text + at, w, n)) return false;
  if (at && name_byte(text[at - 1])) return false;
  return at + n == length || !name_byte(text[at + n]);
}
/* The first non-blank byte of at's line, and where the line's text ends. */
static void line_text(const char *text, size_t length, size_t at, size_t *first, size_t *end) {
  size_t s = at > length ? length : at;
  while (s && text[s - 1] != '\n') --s;
  size_t e = s;
  while (e < length && text[e] != '\n') ++e;
  while (e > s && (text[e - 1] == '\r' || text[e - 1] == ' ' || text[e - 1] == '\t')) --e;
  while (s < e && (text[s] == ' ' || text[s] == '\t')) ++s;
  *first = s;
  *end = e;
}
static size_t skip_blanks(const char *text, size_t end, size_t at) {
  while (at < end && (text[at] == ' ' || text[at] == '\t')) ++at;
  return at;
}
static size_t skip_blanks_back(const char *text, size_t floor, size_t at) {
  while (at > floor && (text[at - 1] == ' ' || text[at - 1] == '\t')) --at;
  return at;
}
static size_t word_end(const char *text, size_t end, size_t at) {
  while (at < end && name_byte(text[at])) ++at;
  return at;
}
/* `value as T`. The fix is certain when value is one name, field, call or
   index chain right after `=`, `(`, `,` or `return`, and T ends the line or
   the argument: other languages bind `as` tighter than any operator there. */
static bool as_cast_hint(const char *text, size_t length, size_t start, char *message, size_t capacity,
                         DynSyntaxFix *fix) {
  if (!word_is(text, length, start, "as")) return false;
  size_t first, end;
  line_text(text, length, start, &first, &end);
  if (word_is(text, length, first, "use") || start + 2 >= end) return false;
  size_t value_end = skip_blanks_back(text, first, start);
  if (value_end == start || value_end == first) return false;
  char last = text[value_end - 1];
  if (!name_byte(last) && last != ')' && last != ']') return false;
  size_t value = value_end;
  bool whole = true;
  while (value > first) {
    char c = text[value - 1];
    if (name_byte(c) || c == '.') {
      --value;
      continue;
    }
    if (c != ')' && c != ']') break;
    char open = c == ')' ? '(' : '[';
    size_t k = value;
    int depth = 0;
    do {
      --k;
      if (text[k] == c) ++depth;
      else if (text[k] == open) --depth;
    } while (depth && k > first);
    if (depth) {
      whole = false;
      break;
    }
    value = k;
  }
  size_t type = skip_blanks(text, end, start + 2), type_end = type;
  while (type_end < end && text[type_end] != ')' && text[type_end] != ',') ++type_end;
  type_end = skip_blanks_back(text, type, type_end);
  for (size_t i = type; i < type_end; ++i)
    if (!name_byte(text[i]) && !strchr("*[]. ", text[i])) return false;
  if (type == type_end) return false;
  size_t before = skip_blanks_back(text, first, value);
  bool placed = before > first && strchr("=(,", text[before - 1]);
  if (!placed && before >= first + 6 && word_is(text, length, before - 6, "return")) placed = true;
  int value_length = (int)(value_end - value), type_length = (int)(type_end - type);
  if (value == value_end || value_length > 40 || type_length > 32) {
    snprintf(message, capacity, "Dyn has no 'as' casts: write #cast(T, value)");
    return true;
  }
  snprintf(message, capacity, "Dyn has no 'as' casts: write #cast(%.*s, %.*s)", type_length, text + type,
           value_length, text + value);
  if (whole && placed) {
    *fix = (DynSyntaxFix){.start = value, .end = type_end, .set = true};
    snprintf(fix->replacement, sizeof(fix->replacement), "#cast(%.*s, %.*s)", type_length, text + type,
             value_length, text + value);
  }
  return true;
}
/* `} elif x {`, as in Python, Perl and the C preprocessor. */
static bool elif_hint(const char *text, size_t length, size_t start, char *message, size_t capacity,
                      DynSyntaxFix *fix) {
  static const char *const words[] = {"elif", "elsif", "elseif"};
  for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); ++i) {
    if (!word_is(text, length, start, words[i])) continue;
    size_t first, end;
    line_text(text, length, start, &first, &end);
    size_t before = skip_blanks_back(text, first, start);
    bool after_brace = before > first && text[before - 1] == '}';
    if (!after_brace && before != first) return false;
    snprintf(message, capacity, "Dyn writes 'else if', not '%s'", words[i]);
    if (after_brace)
      *fix = (DynSyntaxFix){.start = start, .end = start + strlen(words[i]), .replacement = "else if", .set = true};
    return true;
  }
  return false;
}
/* Whether [at, end) starts with s after blanks; at moves past both. */
static bool take_text(const char *text, size_t end, size_t *at, const char *s) {
  size_t k = skip_blanks(text, end, *at), n = strlen(s);
  if (end - k < n || memcmp(text + k, s, n)) return false;
  *at = skip_blanks(text, end, k + n);
  return true;
}
/* The text up to the next ';' with blanks trimmed. */
static bool take_clause(const char *text, size_t end, size_t *at, size_t *clause, size_t *clause_end) {
  size_t k = skip_blanks(text, end, *at), stop = k;
  while (stop < end && text[stop] != ';') ++stop;
  if (stop == end) return false;
  *clause = k;
  *clause_end = skip_blanks_back(text, k, stop);
  *at = stop + 1;
  return *clause < *clause_end;
}
/* `for i := 0; i < n; i++ {`. The fix is certain for that exact counting
   form, with `<` or `<=`, `i++` or `i += 1`, and optional parentheses. */
static bool c_for_hint(const char *text, size_t length, size_t start, char *message, size_t capacity,
                       DynSyntaxFix *fix) {
  size_t first, end;
  line_text(text, length, start, &first, &end);
  if (!word_is(text, length, first, "for") || !memchr(text + first, ';', end - first)) return false;
  snprintf(message, capacity,
           "Dyn has no C-style for loop: write 'for i in first..last {', or a condition loop 'for i < last {'");
  size_t k = first + 3, low, low_end, high, high_end;
  bool paren = take_text(text, end, &k, "(");
  size_t name = skip_blanks(text, end, k), name_stop = word_end(text, end, name);
  int n = (int)(name_stop - name);
  if (!n || n > 24) return true;
  k = name_stop;
  if (!take_text(text, end, &k, ":=") && !take_text(text, end, &k, "=")) return true;
  if (!take_clause(text, end, &k, &low, &low_end)) return true;
  k = skip_blanks(text, end, k);
  if (word_end(text, end, k) != k + (size_t)n || memcmp(text + k, text + name, (size_t)n)) return true;
  k += (size_t)n;
  bool inclusive = take_text(text, end, &k, "<=");
  if (!inclusive && !take_text(text, end, &k, "<")) return true;
  if (!take_clause(text, end, &k, &high, &high_end)) return true;
  k = skip_blanks(text, end, k);
  if (word_end(text, end, k) != k + (size_t)n || memcmp(text + k, text + name, (size_t)n)) return true;
  k += (size_t)n;
  if (!take_text(text, end, &k, "++") && !(take_text(text, end, &k, "+=") && take_text(text, end, &k, "1")))
    return true;
  if (paren && !take_text(text, end, &k, ")")) return true;
  if (!take_text(text, end, &k, "{") || k != end) return true;
  int low_length = (int)(low_end - low), high_length = (int)(high_end - high);
  if (low_length > 24 || high_length > 24 || memchr(text + low, ',', (size_t)low_length)) return true;
  const char *range = inclusive ? "..=" : "..";
  snprintf(message, capacity, "Dyn has no C-style for loop: write 'for %.*s in %.*s%s%.*s {'", n, text + name,
           low_length, text + low, range, high_length, text + high);
  *fix = (DynSyntaxFix){.start = first, .end = end, .set = true};
  snprintf(fix->replacement, sizeof(fix->replacement), "for %.*s in %.*s%s%.*s {", n, text + name, low_length,
           text + low, range, high_length, text + high);
  return true;
}
/* `|x| x + 1` closure syntax or malformed inline `fn(...)`. */
static bool closure_hint(const char *text, size_t length, size_t start, const char *error, char *message,
                         size_t capacity) {
  bool closure = false;
  if (start < length && text[start] == '|' && !strncmp(error, "expected expression", 19)) closure = true;
  if (!strncmp(message, "expected ')'", 12) && start < length && text[start] == ':') {
    size_t first, end;
    line_text(text, length, start, &first, &end);
    size_t k = skip_blanks_back(text, first, start);
    while (k > first && name_byte(text[k - 1])) --k;
    k = skip_blanks_back(text, first, k);
    if (k > first && text[k - 1] == '(') {
      k = skip_blanks_back(text, first, k - 1);
      closure = k >= first + 2 && word_is(text, length, k - 2, "fn") && k - 2 > first;
    }
  }
  if (closure)
    snprintf(message, capacity,
             "Dyn has no closures: use a non-capturing fn(params) R { ... } literal or pass state as arguments");
  return closure;
}
/* `func main()`, `def main()`, `function main()`: a declaration keyword
   from another language, read as the name of a global. */
static bool fn_keyword_hint(const char *text, size_t length, size_t start, char *message, size_t capacity,
                            DynSyntaxFix *fix) {
  static const char *const words[] = {"func", "def", "function", "fun"};
  size_t first, end;
  line_text(text, length, start, &first, &end);
  size_t at = first;
  if (word_is(text, length, at, "pub")) at = skip_blanks(text, end, at + 3);
  for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); ++i) {
    size_t n = strlen(words[i]);
    if (!word_is(text, length, at, words[i]) || skip_blanks(text, end, at + n) != start) continue;
    snprintf(message, capacity, "write 'fn', not '%s'", words[i]);
    *fix = (DynSyntaxFix){.start = at, .end = at + n, .replacement = "fn", .set = true};
    return true;
  }
  return false;
}
/* `fn bump(...)` inside a struct declaration. */
static bool method_hint(const char *text, size_t length, size_t start, char *message, size_t capacity) {
  size_t first, end;
  line_text(text, length, start, &first, &end);
  size_t at = first;
  if (word_is(text, length, at, "pub")) at = skip_blanks(text, end, at + 3);
  if (!word_is(text, length, at, "fn") || skip_blanks(text, end, at + 2) != start) return false;
  size_t line = first;
  while (line && text[line - 1] != '\n') --line;
  if (line == first) return false;
  int method = (int)(word_end(text, length, start) - start);
  if (!method || method > 40) return false;
  /* The declaration the fn sits in: the nearest line above at column zero. */
  while (line) {
    size_t above = line - 1;
    while (above && text[above - 1] != '\n') --above;
    line = above;
    if (text[line] == ' ' || text[line] == '\t' || text[line] == '\n' || text[line] == '\r' || text[line] == '}')
      continue;
    break;
  }
  size_t k = line, stop, ignored;
  line_text(text, length, line, &ignored, &stop);
  if (word_is(text, length, k, "pub")) k = skip_blanks(text, stop, k + 3);
  if (word_is(text, length, k, "packed")) k = skip_blanks(text, stop, k + 6);
  if (!word_is(text, length, k, "struct")) {
    snprintf(message, capacity, "Dyn has no methods: declare 'fn %.*s(...)' at module level", method, text + start);
    return true;
  }
  k = skip_blanks(text, stop, k + 6);
  size_t type_end = word_end(text, stop, k);
  if (type_end == k || type_end - k > 40) return false;
  char parameter[96];
  size_t used = 0;
  for (size_t i = k; i < type_end && used + 2 < sizeof(parameter); ++i) {
    char c = text[i];
    if (isupper((unsigned char)c)) {
      if (i > k && !isupper((unsigned char)text[i - 1])) parameter[used++] = '_';
      c = (char)tolower((unsigned char)c);
    }
    parameter[used++] = c;
  }
  parameter[used] = 0;
  snprintf(message, capacity, "structs hold only fields: declare 'fn %.*s(%s: *%.*s)' at module level", method,
           text + start, parameter, (int)(type_end - k), text + k);
  return true;
}
/* `const limit = 10`: a constant takes `:=`, or `: T =` with its type. */
static bool const_hint(const char *text, size_t length, size_t start, char *message, size_t capacity,
                       DynSyntaxFix *fix) {
  if (start + 1 >= length || text[start] != '=' || text[start + 1] == '=') return false;
  size_t first, end;
  line_text(text, length, start, &first, &end);
  size_t at = first;
  if (word_is(text, length, at, "pub")) at = skip_blanks(text, end, at + 3);
  if (!word_is(text, length, at, "const")) return false;
  size_t name = skip_blanks(text, end, at + 5), stop = word_end(text, end, name);
  if (stop == name || skip_blanks(text, end, stop) != start) return false;
  size_t value = skip_blanks(text, end, start + 1);
  int name_length = (int)(stop - name), value_length = (int)(end - value);
  if (name_length > 40 || value_length > 40 || !value_length)
    snprintf(message, capacity, "a constant takes ':=': write 'const name := value'");
  else
    snprintf(message, capacity, "a constant takes ':=': write 'const %.*s := %.*s'", name_length, text + name,
             value_length, text + value);
  *fix = (DynSyntaxFix){.start = start, .end = start + 1, .replacement = ":=", .set = true};
  return true;
}
/* `a and not b`, as in Python. The fix rewrites every such word on the line
   unless the line holds a string, character or comment. */
static bool word_operator_hint(const char *text, size_t length, size_t start, char *message, size_t capacity,
                               DynSyntaxFix *fix) {
  size_t first, end;
  line_text(text, length, start, &first, &end);
  if (start > end) return false;
  size_t word_first = SIZE_MAX, word_last = 0;
  bool plain = true;
  for (size_t k = first; k < end; ++k) {
    char c = text[k];
    if (c == '"' || c == '\'' || c == '`' || (c == '/' && k + 1 < end && text[k + 1] == '/')) {
      plain = false;
      break;
    }
    if (!name_byte(c) || (k > first && name_byte(text[k - 1]))) continue;
    size_t stop = word_end(text, end, k);
    if (word_is(text, length, k, "and") || word_is(text, length, k, "or") || word_is(text, length, k, "not")) {
      if (word_first == SIZE_MAX) word_first = k;
      word_last = stop;
    }
    k = stop - 1;
  }
  if (word_first == SIZE_MAX || word_first > start) return false;
  if (word_last >= 3 && word_is(text, length, word_last - 3, "not")) word_last = skip_blanks(text, end, word_last);
  snprintf(message, capacity, "Dyn has no 'and', 'or' or 'not': write &&, || and !");
  if (!plain) return true;
  char replacement[sizeof(fix->replacement)];
  size_t used = 0;
  for (size_t k = word_first; k < word_last; ++k) {
    const char *with = NULL;
    size_t skip = 0;
    if (word_is(text, length, k, "and")) with = "&&", skip = 3;
    else if (word_is(text, length, k, "or")) with = "||", skip = 2;
    else if (word_is(text, length, k, "not")) with = "!", skip = 3;
    if (used + 4 >= sizeof(replacement)) return true;
    if (with) {
      memcpy(replacement + used, with, strlen(with));
      used += strlen(with);
      k += skip - 1;
      if (skip == 3 && with[0] == '!') k = skip_blanks(text, word_last, k + 1) - 1;
      continue;
    }
    if (name_byte(text[k]) && (k == word_first || !name_byte(text[k - 1]))) {
      size_t stop = word_end(text, word_last, k);
      if (used + (stop - k) + 1 >= sizeof(replacement)) return true;
      memcpy(replacement + used, text + k, stop - k);
      used += stop - k;
      k = stop - 1;
      continue;
    }
    replacement[used++] = text[k];
  }
  replacement[used] = 0;
  *fix = (DynSyntaxFix){.start = word_first, .end = word_last, .set = true};
  memcpy(fix->replacement, replacement, used + 1);
  return true;
}
/* Mistakes the parser meets as some other error: other languages' spellings
   of a cast, else-if, a counting loop, a closure, a method, a function, a
   constant and the logic operators. */
static bool foreign_syntax_hint(const char *text, size_t length, size_t start, const char *error, char *message,
                                size_t capacity, DynSyntaxFix *fix) {
  if (as_cast_hint(text, length, start, message, capacity, fix)) return true;
  if (elif_hint(text, length, start, message, capacity, fix)) return true;
  if (c_for_hint(text, length, start, message, capacity, fix)) return true;
  if (closure_hint(text, length, start, error, message, capacity)) return true;
  if (!strncmp(message, "expected ':'", 12)) {
    if (fn_keyword_hint(text, length, start, message, capacity, fix)) return true;
    if (method_hint(text, length, start, message, capacity)) return true;
    if (const_hint(text, length, start, message, capacity, fix)) return true;
  }
  return word_operator_hint(text, length, start, message, capacity, fix);
}
/* Whether at starts a module-level declaration at column zero. */
static bool declaration_start(const char *text, size_t length, size_t at) {
  static const char *const words[] = {"fn", "pub", "struct", "enum", "union", "use", "extern", "export", "type",
                                      "const", "packed", "nocopy", "align", "thread_local"};
  if (at >= length || (at && text[at - 1] != '\n')) return false;
  for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); ++i)
    if (word_is(text, length, at, words[i])) return true;
  return false;
}
/* An open brace the indentation says was left open. */
typedef struct OpenBrace {
  size_t at, indent;
} OpenBrace;
enum { OPEN_BRACE_LIMIT = 256 };
bool dyn_syntax_unclosed(const char *text, size_t length, size_t start, const char *expected, size_t *open_at) {
  if (start > length) start = length;
  bool at_end = start == length && expected && !strcmp(expected, "}");
  if (!at_end) {
    while (start && text[start - 1] != '\n') --start;
    if (!declaration_start(text, length, start)) return false;
  }
  /* Braces as the parser counts them, past strings and comments, and blocks
     as the indentation lays them out: a line indented no deeper than an open
     block's own line, other than its '}', means that block never closed.
     Both start over at each declaration outside every brace. */
  OpenBrace real[OPEN_BRACE_LIMIT], shown[OPEN_BRACE_LIMIT];
  size_t real_depth = 0, shown_depth = 0, found = SIZE_MAX;
  bool raw = false;
  size_t line = 0, depth_before = 0;
  for (;;) {
    size_t stop = line;
    while (stop < length && text[stop] != '\n') ++stop;
    bool raw_line = raw;
    size_t first = line;
    depth_before = real_depth;
    while (first < stop && (text[first] == ' ' || text[first] == '\t')) ++first;
    size_t last_brace = SIZE_MAX, last_code = SIZE_MAX;
    for (size_t k = line; k < stop; ++k) {
      char c = text[k];
      if (raw) {
        if (c == '`') raw = false;
        continue;
      }
      if (c == '/' && k + 1 < stop && text[k + 1] == '/') break;
      if (c == '`') {
        raw = true;
        continue;
      }
      if (c == '"' || c == '\'') {
        for (++k; k < stop && text[k] != c; ++k)
          if (text[k] == '\\') ++k;
        last_code = k;
        continue;
      }
      if (c == ' ' || c == '\t' || c == '\r') continue;
      last_code = k;
      if (c == '{') {
        if (real_depth < OPEN_BRACE_LIMIT) real[real_depth] = (OpenBrace){k, first - line};
        ++real_depth;
        last_brace = k;
      } else if (c == '}' && real_depth)
        --real_depth;
    }
    if (!raw_line && first < stop && last_code != SIZE_MAX) {
      size_t indent = first - line;
      if (!indent && !depth_before) {
        shown_depth = 0;
        found = SIZE_MAX;
      }
      if (text[first] == '}') {
        for (; shown_depth && shown[shown_depth - 1].indent > indent; --shown_depth)
          if (found == SIZE_MAX) found = shown[shown_depth - 1].at;
        if (shown_depth && shown[shown_depth - 1].indent == indent) --shown_depth;
      } else
        for (; shown_depth && shown[shown_depth - 1].indent >= indent; --shown_depth)
          if (found == SIZE_MAX) found = shown[shown_depth - 1].at;
      if (last_brace != SIZE_MAX && last_brace == last_code && shown_depth < OPEN_BRACE_LIMIT)
        shown[shown_depth++] = (OpenBrace){last_brace, indent};
    }
    if (line >= start || stop >= length) break;
    line = stop + 1;
  }
  /* Inside no block, the declaration is where it belongs. */
  size_t open = at_end ? real_depth : depth_before;
  if (!open) return false;
  if (found != SIZE_MAX) {
    *open_at = found;
    return true;
  }
  if (open <= OPEN_BRACE_LIMIT) {
    *open_at = real[open - 1].at;
    return true;
  }
  return false;
}
/* Whether at's line starts with `loop`, as in Rust; line_at is where. */
static bool loop_line_at(const char *text, size_t length, size_t at, size_t *line_at) {
  size_t ls = at;
  while (ls > 0 && text[ls - 1] != '\n') --ls;
  while (ls < at && (text[ls] == ' ' || text[ls] == '\t')) ++ls;
  *line_at = ls;
  return ls + 5 <= length && !memcmp(text + ls, "loop", 4) &&
         (text[ls + 4] == ' ' || text[ls + 4] == '\t' || text[ls + 4] == '{');
}
/* `if p == Point{ x: 1 } {`: in an if or for condition, `{` after a name
   opens the block, so a struct literal there needs parentheses. When the
   error at at sits inside such a literal on a condition line, *type_at is
   where the literal's type name starts and *close_at its closing brace. */
static bool struct_condition_at(const char *text, size_t length, size_t at, size_t *type_at, size_t *close_at) {
  size_t ls = at;
  while (ls > 0 && text[ls - 1] != '\n') --ls;
  while (ls < at && (text[ls] == ' ' || text[ls] == '\t' || text[ls] == '}')) ++ls;
  if (at - ls > 5 && !memcmp(text + ls, "else ", 5)) ls += 5;
  if (!((at - ls > 3 && !memcmp(text + ls, "if ", 3)) || (at - ls > 4 && !memcmp(text + ls, "for ", 4))))
    return false;
  /* The nearest `{` before at that follows a type name, with no `}` between; or an empty `{}`
     just before at, which the parser took as the loop or if body. */
  size_t brace = at, back = at;
  while (back > ls && (text[back - 1] == ' ' || text[back - 1] == '\t')) --back;
  bool empty = back - ls >= 2 && text[back - 1] == '}' && text[back - 2] == '{';
  if (empty) brace = back - 1;
  while (!empty && brace > ls && text[brace - 1] != '{' && text[brace - 1] != '}' && text[brace - 1] != '\n') --brace;
  if (brace <= ls || text[brace - 1] != '{') return false;
  size_t name_end = brace - 1;
  while (name_end > ls && text[name_end - 1] == ' ') --name_end;
  size_t name = name_end;
  while (name > ls && (isalnum((unsigned char)text[name - 1]) || text[name - 1] == '_' || text[name - 1] == '.'))
    --name;
  if (name == name_end || !isupper((unsigned char)text[name])) {
    /* A qualified name: the type is the part after the last dot. */
    size_t dot = name_end;
    while (dot > name && text[dot - 1] != '.') --dot;
    if (dot == name || !isupper((unsigned char)text[dot])) return false;
  }
  size_t depth = 1, k = brace;
  for (; k < length && text[k] != '\n'; ++k) {
    if (text[k] == '{') ++depth;
    else if (text[k] == '}' && --depth == 0) break;
  }
  if (k >= length || text[k] != '}') return false;
  *type_at = name;
  *close_at = k;
  return true;
}
/* Syntax from other languages, or removed Dyn syntax, gets Dyn's spelling:
   message is rewritten, and fix is set when the rewrite is mechanical. */
void dyn_syntax_hint(const char *text, size_t length, size_t start, const char *error, char *message,
                     size_t capacity, DynSyntaxFix *fix) {
  *fix = (DynSyntaxFix){0};
  if (!error || start > length) return;
  size_t rest = length - start, operator_at = 0, name_at = 0, name_end = 0, after = 0, line_at = 0;
  if (!strcmp(error, "expression is not a statement") &&
      declaration_at(text, length, start, &name_at, &name_end, &after)) {
    if (text[after] == ':') {
      snprintf(message, capacity, "Dyn has no let or var: write `name: T = value`");
      *fix = (DynSyntaxFix){.start = start, .end = name_at, .set = true};
    } else if (name_end - name_at < 64) {
      snprintf(message, capacity, "Dyn has no let or var: write `name := value`");
      *fix = (DynSyntaxFix){.start = start, .end = after + 1, .set = true};
      snprintf(fix->replacement, sizeof(fix->replacement), "%.*s :=", (int)(name_end - name_at), text + name_at);
    }
  } else if (!strcmp(error, "expression is not a statement") && rest > 6 && !memcmp(text + start, "while", 5) &&
             (text[start + 5] == ' ' || text[start + 5] == '(')) {
    snprintf(message, capacity, "Dyn has no while: write `for condition {`");
    *fix = (DynSyntaxFix){.start = start, .end = start + 5, .replacement = "for", .set = true};
  } else if ((!strncmp(error, "expected", 8) || !strcmp(error, "unexpected token") ||
              !strcmp(error, "each statement must start on its own line")) &&
             struct_condition_at(text, length, start, &name_at, &name_end)) {
    snprintf(message, capacity,
             "a struct literal in an if or for condition needs parentheses: `(%.*s)`, since `{` there opens "
             "the block",
             (int)(name_end + 1 - name_at < 48 ? name_end + 1 - name_at : 48), text + name_at);
    if (name_end + 1 - name_at + 3 < sizeof(fix->replacement)) {
      *fix = (DynSyntaxFix){.start = name_at, .end = name_end + 1, .set = true};
      snprintf(fix->replacement, sizeof(fix->replacement), "(%.*s)", (int)(name_end + 1 - name_at),
               text + name_at);
    }
  } else if (increment_at(text, length, start, &operator_at)) {
    bool add = text[operator_at] == '+';
    snprintf(message, capacity, "Dyn has no %s: write `x %s= 1`", add ? "++" : "--", add ? "+" : "-");
    *fix = (DynSyntaxFix){.start = operator_at, .end = operator_at + 2, .set = true};
    snprintf(fix->replacement, sizeof(fix->replacement), "%s", add ? " += 1" : " -= 1");
  } else if (!strcmp(error, "expression is not a statement") && rest >= 5 && !memcmp(text + start, "loop", 4) &&
             (text[start + 4] == ' ' || text[start + 4] == '\t' || text[start + 4] == '{')) {
    snprintf(message, capacity, "Dyn has no loop: write `for {`");
    *fix = (DynSyntaxFix){.start = start, .end = start + 4, .replacement = "for", .set = true};
  } else if (start > 0 && strstr(message, "expected ':'") && loop_line_at(text, length, start, &line_at)) {
    snprintf(message, capacity, "Dyn has no loop: write `for {`");
    *fix = (DynSyntaxFix){.start = line_at, .end = line_at + 4, .replacement = "for", .set = true};
  } else if (!strcmp(error, "expression is not a statement") &&
             ((rest >= 6 && !memcmp(text + start, "match", 5) && (text[start + 5] == ' ' || text[start + 5] == '(')) ||
              (rest >= 7 && !memcmp(text + start, "switch", 6) && (text[start + 6] == ' ' || text[start + 6] == '(')))) {
    snprintf(message, capacity, "Dyn has no match or switch: write `case value {`");
  } else if (!strcmp(error, "unexpected character") && rest && text[start] == '?') {
    bool postfix = start > 0 && (isalnum((unsigned char)text[start - 1]) ||
                                 text[start - 1] == '_' || text[start - 1] == ')' || text[start - 1] == ']');
    bool end_of_expr = rest == 1 || text[start + 1] == '\n' || text[start + 1] == '\r' ||
                       text[start + 1] == ';' || text[start + 1] == ')' || text[start + 1] == ',' ||
                       text[start + 1] == '.';
    if (postfix && end_of_expr)
      snprintf(message, capacity, "Dyn propagates errors with prefix `try`, not postfix `?` (write `try expr`)");
    else
      snprintf(message, capacity, "Dyn has no `? :`: assign in each branch of an if/else");
  } else if (!strncmp(error, "write `for *value in`", 21) && rest >= 5 && !memcmp(text + start, "const", 5)) {
    /* `for *const value in`: the const goes, the pointer stays. */
    size_t past = start + 5;
    while (past < length && (text[past] == ' ' || text[past] == '\t')) ++past;
    *fix = (DynSyntaxFix){.start = start, .end = past, .set = true};
  } else
    foreign_syntax_hint(text, length, start, error, message, capacity, fix);
}
/* The brace last reported as unclosed, so the end of file that follows
   does not report it again. */
static DYN_THREAD_LOCAL struct {
  const DynSource *source;
  const char *text;
  size_t length;
  DynDiagnosticSink diagnostic;
  size_t at;
  bool valid;
} unclosed_reported;
void dyn_report_syntax_error(const DynSource *source, uint32_t offset,
                             const char *error, const char *expected) {
  size_t open_at;
  if (dyn_syntax_unclosed(source->text, source->length, offset, expected, &open_at)) {
    if (unclosed_reported.valid &&
        unclosed_reported.source == source &&
        unclosed_reported.text == source->text &&
        unclosed_reported.length == source->length &&
        unclosed_reported.diagnostic == source->context.diagnostic &&
        unclosed_reported.at == open_at)
      return;
    unclosed_reported.source = source;
    unclosed_reported.text = source->text;
    unclosed_reported.length = source->length;
    unclosed_reported.diagnostic = source->context.diagnostic;
    unclosed_reported.at = open_at;
    unclosed_reported.valid = true;
    bool at_end = offset >= source->length;
    dyn_diagnostic_source("error", source, open_at, open_at + 1, "unclosed '{': no '}' closes this block");
    dyn_diagnostic_source("note", source, offset, offset, at_end ? "the file ends inside that block"
                                                                 : "this declaration is still inside that block");
    return;
  }
  char message[256];
  uint32_t end;
  dyn_syntax_error_message(source->text, source->length, offset, error, expected,
                           message, sizeof(message), &end);
  size_t start = offset > source->length ? source->length : offset;
  DynSyntaxFix fix;
  dyn_syntax_hint(source->text, source->length, start, error, message, sizeof(message), &fix);
  if (fix.set) dyn_diagnostic_fix(source, start, fix.start, fix.end, fix.replacement, true);
  dyn_diagnostic_source("error", source, start, end, message);
}
bool dyn_source_report_syntax(const DynSource *source) {
  if (!source->syntax_error) return false;
  unclosed_reported.valid = false;
  const ExpSnapshotTree *tree = dyn_compact_tree(source);
  if (!tree || !tree->error_count) {
    dyn_report_syntax_error(source, source->syntax_error_offset, source->syntax_error,
                        source->syntax_expected);
    unclosed_reported.valid = false;
    return true;
  }
  /* Later errors can follow from recovery; report a bounded prefix. */
  for (uint32_t i = 0; i < tree->error_count && i < DYN_SYNTAX_ERROR_LIMIT; ++i)
    dyn_report_syntax_error(source, tree->errors[i].offset, tree->errors[i].message,
                        tree->errors[i].expected);
  unclosed_reported.valid = false;
  return true;
}
