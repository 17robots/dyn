#define _POSIX_C_SOURCE 200809L
#include "lsp_internal.h"

static long request_id(const char *body);
static bool json_hex_quad(const char **input, uint32_t *value);
static bool json_position(const char *body, size_t *line, size_t *character);
static const DynTarget *lsp_target;
const DynTarget *lsp_target_current(void) { return lsp_target; }

#include "lsp_wire.h"
bool lsp_wire_is_utf8(void) { return lsp_wire_utf8; }
#include "lsp_input.h"
#include "lsp_work.h"

void lsp_send_oom(long id) {
  char response[160];
  lsp_bounded_printf(response, sizeof(response),
                     "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"error\":{\"code\":-32603,"
                     "\"message\":\"out of memory\"}}",
                     id);
  lsp_send(response);
}

static bool lsp_is_keyword(const char *word, size_t length) {
  static const char *const keywords[] = {
      "fn",      "pub",    "struct",   "enum",    "union",    "type",
      "const",   "use",    "if",       "else",    "for",      "in",
      "case",    "return", "yield",  "break",    "continue","defer",    "errdefer",
      "try",     "catch",  "fail",     "extern",  "export",   "packed",
      "nocopy",  "align",  "region",   "map",     "thread_local",
      "true",    "false",  "nil",      "any",     "void",     "bool",
      "str",     "cstr",   "rawptr",   "i8",      "i16",      "i32",
      "i64",     "i128",   "isize",    "u8",      "u16",      "u32",
      "u64",     "u128",   "usize",    "f32",     "f64",      "u8x16",
      "i8x16",   "u16x8",  "i16x8",    "u32x4",   "i32x4",    "u64x2",
      "i64x2",   "f32x4",  "f64x2",    NULL};
  for (size_t i = 0; keywords[i]; ++i)
    if (strlen(keywords[i]) == length && !memcmp(keywords[i], word, length))
      return true;
  return false;
}

static char *json_params_uri(const char *body) {
  const char *params = lsp_json_member(body, "\"params\"");
  if (params && *params == '{') {
    const char *td = lsp_json_member(params, "\"textDocument\"");
    if (td && *td == '{') {
      char *uri = json_member_string(td, "\"uri\"", 64u * 1024u);
      if (uri)
        return uri;
    }
  }
  return json_string_after(body, "\"uri\"", 64u * 1024u);
}

static void lsp_append_doc_comment(const DynSource *source, DynSpan span,
                                   char *out, size_t capacity) {
  if (!capacity || span.end_byte <= span.start_byte)
    return;
  const char *path = NULL;
  unsigned mapped_line = 0, mapped_column = 0;
  dyn_source_location(source, span.start_byte, &path, &mapped_line,
                      &mapped_column);
  if (!path || mapped_line <= 1)
    return;
  size_t path_len = strlen(path);
  if (path_len >= 5 && !strcmp(path + path_len - 5, ".dyni"))
    return;
  const char *text = NULL, *text_end = NULL;
  char *owned = NULL;
  for (size_t i = 0; i < source->map_count; ++i)
    if (span.start_byte >= source->maps[i].start &&
        span.start_byte < source->maps[i].end) {
      text = source->text + source->maps[i].start;
      text_end = source->text + source->maps[i].end;
      break;
    }
  if (!text) {
    text = owned = lsp_read_source(path);
    if (text)
      text_end = text + strlen(text);
  }
  if (!text)
    return;
  /* Collect line start pointers up to mapped_line - 1. */
  size_t line_cap = mapped_line + 1;
  const char **lines = malloc(line_cap * sizeof(*lines));
  if (!lines) {
    free(owned);
    return;
  }
  size_t count = 0;
  const char *p = text;
  while (p && p < text_end && count < mapped_line) {
    lines[count++] = p;
    const char *nl = memchr(p, '\n', (size_t)(text_end - p));
    p = nl ? nl + 1 : NULL;
  }
  if (count < mapped_line) {
    free(lines);
    free(owned);
    return;
  }
  /* Walk upward from the line immediately preceding the declaration to collect
     contiguous `///` or `//` doc comments (matching `dyn docs` and the SDK). */
  size_t first = count - 1;
  while (first > 0) {
    const char *row = lines[first - 1];
    while (row < text_end && (*row == ' ' || *row == '\t'))
      ++row;
    if (row + 1 < text_end && row[0] == '/' && row[1] == '/' &&
        ((size_t)(text_end - row) < 11 || strncmp(row, "// targets:", 11) != 0))
      --first;
    else
      break;
  }
  size_t used = strlen(out);
  if (first < count - 1 && used + 2 < capacity) {
    out[used++] = '\n';
    for (size_t i = first; i < count - 1 && used + 2 < capacity; ++i) {
      const char *row = lines[i];
      while (row < text_end && (*row == ' ' || *row == '\t'))
        ++row;
      size_t skip = (row + 2 < text_end && row[2] == '/') ? 3u : 2u;
      if ((size_t)(text_end - row) < skip)
        break;
      row += skip;
      if (row < text_end && *row == ' ')
        ++row;
      const char *end = row;
      while (end < text_end && *end && *end != '\n' && *end != '\r')
        ++end;
      if (i > first && used + 1 < capacity)
        out[used++] = '\n';
      size_t n = (size_t)(end - row);
      if (used + n >= capacity) {
        n = capacity - used - 1;
        while (n > 0 && ((unsigned char)row[n] & 0xC0u) == 0x80u)
          --n;
      }
      memcpy(out + used, row, n);
      used += n;
    }
    out[used] = 0;
  }
  free(lines);
  free(owned);
}

static void lsp_send_signature_help(long id, const char *display,
                                    size_t display_length, size_t active) {
  char *escaped = json_escape(display, display_length);
  if (!escaped) {
    lsp_send_oom(id);
    return;
  }
  /* Extract comma-separated top-level parameters inside the first `(...)`. */
  char params_json[4096];
  size_t pat = 0;
  params_json[0] = 0;
  const char *open = memchr(display, '(', display_length);
  if (open) {
    const char *p = open + 1, *end = display + display_length;
    int depth = 0, angle = 0;
    const char *param_start = p;
    bool first = true;
    while (p < end) {
      char c = *p;
      if (c == '(' || c == '[' || c == '{')
        ++depth;
      else if (c == '<')
        ++angle;
      else if (c == '>') {
        if (!(p > display && p[-1] == '-') && angle > 0)
          --angle;
      } else if (c == ')' || c == ']' || c == '}') {
        if (c == ')' && depth == 0) {
          const char *s = param_start, *e = p;
          while (s < e && isspace((unsigned char)*s))
            ++s;
          while (e > s && isspace((unsigned char)e[-1]))
            --e;
          if (e > s) {
            char *pe = json_escape(s, (size_t)(e - s));
            if (pe) {
              pat += (size_t)lsp_bounded_printf(
                  params_json + pat, sizeof(params_json) - pat,
                  "%s{\"label\":\"%s\"}", first ? "" : ",", pe);
              first = false;
              free(pe);
            }
          }
          break;
        }
        if (depth > 0)
          --depth;
      } else if (c == ',' && depth == 0 && angle == 0) {
        const char *s = param_start, *e = p;
        while (s < e && isspace((unsigned char)*s))
          ++s;
        while (e > s && isspace((unsigned char)e[-1]))
          --e;
        if (e > s) {
          char *pe = json_escape(s, (size_t)(e - s));
          if (pe) {
            pat += (size_t)lsp_bounded_printf(
                params_json + pat, sizeof(params_json) - pat,
                "%s{\"label\":\"%s\"}", first ? "" : ",", pe);
            first = false;
            free(pe);
          }
        }
        param_start = p + 1;
      }
      ++p;
    }
  }
  size_t capacity = strlen(escaped) + pat + 256;
  char *response = malloc(capacity);
  if (response) {
    lsp_bounded_printf(
        response, capacity,
        "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":{"
        "\"signatures\":[{\"label\":\"%s\",\"parameters\":[%s]}],"
        "\"activeSignature\":0,\"activeParameter\":%zu}}",
        id, escaped, params_json, active);
    lsp_send(response);
  } else {
    lsp_send_oom(id);
  }
  free(escaped);
  free(response);
}

bool lsp_is_manifest_uri(const char *uri, bool *is_lock) {
  if (!uri) return false;
  const char *slash = strrchr(uri, '/');
  const char *base = slash ? slash + 1 : uri;
  if (!strcmp(base, "dyn.dcf")) {
    if (is_lock) *is_lock = false;
    return true;
  }
  if (!strcmp(base, "dyn.lock")) {
    if (is_lock) *is_lock = true;
    return true;
  }
  return false;
}

typedef struct {
  char *body;
  size_t capacity;
  size_t at;
  bool comma;
} ManifestPublish;

static void lsp_manifest_diag_sink(const char *path, const char *severity,
                                   unsigned start_line, unsigned start_column,
                                   unsigned end_line, unsigned end_column,
                                   const char *message, void *data) {
  (void)path;
  (void)severity;
  ManifestPublish *pub = data;
  if (!pub || !pub->body || !message) return;
  size_t sl = start_line ? start_line - 1 : 0;
  size_t sc = start_column ? start_column - 1 : 0;
  size_t el = end_line ? end_line - 1 : sl;
  size_t ec = end_column ? end_column - 1 : sc + 1;
  if (el == sl && ec <= sc) ec = sc + 1;
  char *escaped = json_escape(message, strlen(message));
  if (!escaped) return;
  if (pub->at + strlen(escaped) + 192 < pub->capacity) {
    pub->at += (size_t)lsp_bounded_printf(
        pub->body + pub->at, pub->capacity - pub->at,
        "%s{\"range\":{\"start\":{\"line\":%zu,\"character\":%zu},"
        "\"end\":{\"line\":%zu,\"character\":%zu}},\"severity\":1,"
        "\"source\":\"dyn-dcf\",\"message\":\"%s\"}",
        pub->comma ? "," : "", sl, sc, el, ec, escaped);
    pub->comma = true;
  }
  free(escaped);
}

static void lsp_publish_manifest_diagnostics(const LspDocument *document,
                                             bool is_lock) {
  if (!document || !document->uri || !document->text) return;
  char *escaped_uri = json_escape(document->uri, strlen(document->uri));
  if (!escaped_uri) return;
  size_t capacity = 65536;
  char *body = malloc(capacity);
  if (body) {
    char version_field[64] = "";
    if (document->has_version)
      snprintf(version_field, sizeof(version_field), ",\"version\":%lld",
               (long long)document->version);
    ManifestPublish pub = {.body = body, .capacity = capacity, .at = 0, .comma = false};
    pub.at = (size_t)lsp_bounded_printf(
        body, capacity,
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\","
        "\"params\":{\"uri\":\"%s\"%s,\"diagnostics\":[",
        escaped_uri, version_field);
    const char *path = lsp_file_path(document->uri);
    dyn_validate_manifest_text(path && *path ? path : document->uri,
                               document->text, lsp_document_length(document), is_lock,
                               lsp_manifest_diag_sink, &pub);
    lsp_bounded_printf(body + pub.at, capacity - pub.at, "]}}");
    lsp_send(body);
    free(body);
  }
  free(escaped_uri);
}

static void lsp_send_document_links(long id, const LspDocument *document) {
  if (!document) {
    char response[96];
    lsp_bounded_printf(response, sizeof(response),
                       "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":[]}", id);
    lsp_send(response);
    return;
  }
  LspImport imports[LSP_MAX_IMPORTS];
  size_t n = lsp_imports(document, imports, LSP_MAX_IMPORTS);
  char body[65536];
  size_t at = (size_t)lsp_bounded_printf(
      body, sizeof(body), "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":[", id);
  bool comma = false;
  for (size_t i = 0; i < n; ++i) {
    char *dir = lsp_resolve_import(document, imports[i].path);
    if (!dir)
      continue;
    char *file = dyn_path_is_directory(dir) ? lsp_first_dyn_file(dir) : strdup(dir);
    free(dir);
    if (!file)
      continue;
    char *target_uri = lsp_path_uri(file);
    free(file);
    if (!target_uri)
      continue;
    /* Find the quoted string range inside the import span. */
    const char *seg = document->text + imports[i].start;
    size_t seg_len = imports[i].end - imports[i].start;
    const char *q1 = memchr(seg, '"', seg_len);
    const char *q2 = q1 ? memchr(q1 + 1, '"', seg_len - (size_t)(q1 + 1 - seg)) : NULL;
    uint32_t s_off = q1 ? imports[i].start + (uint32_t)(q1 - seg) + 1 : imports[i].start;
    uint32_t e_off = q2 ? imports[i].start + (uint32_t)(q2 - seg) : imports[i].end;
    DynPoint sp = dyn_text_point(document->text, s_off);
    DynPoint ep = dyn_text_point(document->text, e_off);
    char *escaped = json_escape(target_uri, strlen(target_uri));
    free(target_uri);
    if (escaped && at + strlen(escaped) + 160 < sizeof(body)) {
      at += (size_t)lsp_bounded_printf(
          body + at, sizeof(body) - at,
          "%s{\"range\":{\"start\":{\"line\":%zu,\"character\":%zu},"
          "\"end\":{\"line\":%zu,\"character\":%zu}},\"target\":\"%s\"}",
          comma ? "," : "", sp.row, sp.column, ep.row, ep.column, escaped);
      comma = true;
    }
    free(escaped);
  }
  at += (size_t)lsp_bounded_printf(body + at, sizeof(body) - at, "]}");
  lsp_send(body);
}

static long request_id(const char *body) {
  const char *p = lsp_json_member(body, "\"id\"");
  if (!p)
    return -1;
  return 0; /* The exact numeric/string ID is preserved by the wire serializer.
             */
}

static bool json_hex_quad(const char **input, uint32_t *value) {
  const char *p = *input;
  uint32_t code = 0;
  for (unsigned i = 0; i < 4; ++i) {
    unsigned char c = (unsigned char)p[i];
    if (!c)
      return false;
    unsigned digit = c >= '0' && c <= '9'   ? c - '0'
                     : c >= 'a' && c <= 'f' ? c - 'a' + 10
                     : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                            : 16;
    if (digit == 16)
      return false;
    code = (code << 4) | digit;
  }
  *input = p + 4;
  *value = code;
  return true;
}

char *json_string_value(const char *p, size_t maximum) {
  if (!p || *p != '"')
    return NULL;
  ++p;
  size_t remaining = strlen(p);
  if (remaining < maximum)
    maximum = remaining;
  char *out = calloc(maximum + 1, 1);
  if (!out)
    return NULL;
  size_t at = 0;
  while (*p && *p != '"' && at < maximum) {
    if (*p == '\\') {
      ++p;
      if (!*p)
        break;
      if (*p == 'n')
        out[at++] = '\n';
      else if (*p == 'r')
        out[at++] = '\r';
      else if (*p == 't')
        out[at++] = '\t';
      else if (*p == 'b')
        out[at++] = '\b';
      else if (*p == 'f')
        out[at++] = '\f';
      else if (*p == 'u') {
        ++p;
        uint32_t code;
        if (!json_hex_quad(&p, &code)) {
          free(out);
          return NULL;
        }
        if (code >= 0xd800 && code <= 0xdbff) {
          uint32_t low;
          if (strncmp(p, "\\u", 2)) {
            free(out);
            return NULL;
          }
          p += 2;
          if (!json_hex_quad(&p, &low) || low < 0xdc00 || low > 0xdfff) {
            free(out);
            return NULL;
          }
          code = 0x10000 + ((code - 0xd800) << 10) + (low - 0xdc00);
        } else if (code >= 0xdc00 && code <= 0xdfff) {
          free(out);
          return NULL;
        }
        // Document storage is NUL-terminated; embedded NUL cannot be
        // represented.
        if (!code) {
          free(out);
          return NULL;
        }
        unsigned bytes = code < 0x80      ? 1
                         : code < 0x800   ? 2
                         : code < 0x10000 ? 3
                                          : 4;
        if (bytes > maximum - at) {
          free(out);
          return NULL;
        }
        if (bytes == 1)
          out[at++] = (char)code;
        else {
          unsigned shift = 6 * (bytes - 1);
          out[at++] = (char)((bytes == 2   ? 0xc0
                              : bytes == 3 ? 0xe0
                                           : 0xf0) |
                             (code >> shift));
          while (shift) {
            shift -= 6;
            out[at++] = (char)(0x80 | ((code >> shift) & 0x3f));
          }
        }
        continue;
      } else if (*p == '"' || *p == '\\' || *p == '/')
        out[at++] = *p;
      else {
        free(out);
        return NULL;
      }
      ++p;
    } else
      out[at++] = *p++;
  }
  if (*p != '"') {
    free(out);
    return NULL;
  }
  out[at] = 0;
  return out;
}

char *json_member_string(const char *object, const char *key, size_t maximum) {
  return object ? json_string_value(lsp_json_member(object, key), maximum)
                : NULL;
}

char *json_string_after(const char *body, const char *key, size_t maximum) {
  return body ? json_string_value(lsp_json_find(body, key), maximum) : NULL;
}

bool json_point(const char *point, size_t *line, size_t *character) {
  return point && lsp_json_size(lsp_json_member(point, "\"line\""), line) &&
         lsp_json_size(lsp_json_member(point, "\"character\""), character);
}

static bool json_position(const char *body, size_t *line, size_t *character) {
  const char *position = lsp_json_find(body, "\"position\"");
  if (!position) {
    position = lsp_json_find(body, "\"positions\"");
    if (position && *position == '[')
      position = lsp_json_space(position + 1);
  }
  if (!json_point(position, line, character))
    return false;
  *character = lsp_wire_column(lsp_wire_text, *line, *character, true);
  return true;
}

bool json_member_range(const char *object, size_t *sl, size_t *sc, size_t *el,
                       size_t *ec) {
  const char *range = object ? lsp_json_member(object, "\"range\"") : NULL;
  return range && json_point(lsp_json_member(range, "\"start\""), sl, sc) &&
         json_point(lsp_json_member(range, "\"end\""), el, ec);
}

bool json_range_positions(const char *body, size_t *sl, size_t *sc, size_t *el,
                          size_t *ec) {
  const char *range = lsp_json_find(body, "\"range\"");
  return range && json_point(lsp_json_member(range, "\"start\""), sl, sc) &&
         json_point(lsp_json_member(range, "\"end\""), el, ec);
}

char *json_escape(const char *text, size_t length) {
  if (length > (SIZE_MAX - 1) / 6) return NULL;
  char *out = malloc(length * 6 + 1);
  if (!out)
    return NULL;
  size_t at = 0;
  for (size_t i = 0; i < length; ++i) {
    if (text[i] == '"' || text[i] == '\\') {
      out[at++] = '\\';
      out[at++] = text[i];
    } else if (text[i] == '\n') {
      out[at++] = '\\';
      out[at++] = 'n';
    } else if (text[i] == '\r') {
      out[at++] = '\\';
      out[at++] = 'r';
    } else if (text[i] == '\t') {
      out[at++] = '\\';
      out[at++] = 't';
    } else if ((unsigned char)text[i] < 32) {
      static const char hex[] = "0123456789abcdef";
      out[at++] = '\\'; out[at++] = 'u'; out[at++] = '0'; out[at++] = '0';
      out[at++] = hex[(unsigned char)text[i] >> 4];
      out[at++] = hex[(unsigned char)text[i] & 15];
    } else
      out[at++] = text[i];
  }
  out[at] = 0;
  return out;
}

typedef struct {
  const char *name;
  const char *type;
  const char *doc;
  int min_depth;
  int max_depth;
  bool in_manifest;
  bool in_lock;
} LspManifestField;

static const LspManifestField lsp_manifest_fields[] = {
    {"dependencies", "map { { git?, rev?, archive?, sha256?, dir? } }",
     "Each member names a dependency; `dyn get` places its files in `deps/NAME`.",
     0, 0, true, false},
    {"version", "int (1)", "Lockfile schema version (`1`).", 0, 0, false, true},
    {"packages", "map { { git?, rev?, archive?, sha256?, dir?, commit?, hash } }",
     "Locked package entries written by `dyn get`.", 0, 0, false, true},
    {"git", "string",
     "A git repository URL or path. Specify `git` or `archive`, not both.",
     2, 8, true, true},
    {"rev", "string",
     "With `git`: the commit, tag, or branch to pin (defaults to `HEAD`).",
     2, 8, true, true},
    {"archive", "string",
     "A `.tar`, `.tar.gz`, or `.tgz` archive path or `file`/`http`/`https` URL.",
     2, 8, true, true},
    {"sha256", "string",
     "With `archive`: the archive's SHA-256 hex digest, verified on fetch.",
     2, 8, true, true},
    {"dir", "string",
     "Relative subdirectory of the repository or archive containing the package.",
     2, 8, true, true},
    {"commit", "string",
     "With `git`: the exact resolved commit hash recorded in `dyn.lock`.",
     2, 8, false, true},
    {"hash", "string",
     "Content hash (`sha256:...`) of the fetched package files.",
     2, 8, false, true},
};

static int lsp_manifest_brace_depth(const char *text, size_t target_line,
                                    size_t target_col) {
  int depth = 0;
  size_t line = 0, col = 0;
  bool in_quote = false, in_raw = false;
  for (size_t i = 0; text[i]; ++i) {
    if (line > target_line || (line == target_line && col >= target_col))
      break;
    char c = text[i];
    if (in_raw) {
      if (c == '`') in_raw = false;
    } else if (in_quote) {
      if (c == '\\' && text[i + 1]) { ++i; ++col; continue; }
      if (c == '"') in_quote = false;
    } else if (c == '/' && text[i + 1] == '/') {
      while (text[i] && text[i] != '\n') ++i;
      if (!text[i]) break;
      ++line; col = 0;
      continue;
    } else if (c == '"') {
      in_quote = true;
    } else if (c == '`') {
      in_raw = true;
    } else if (c == '{') {
      ++depth;
    } else if (c == '}' && depth > 0) {
      --depth;
    }
    if (c == '\n') { ++line; col = 0; }
    else ++col;
  }
  return depth;
}

static void lsp_manifest_hover(long id, const LspDocument *document,
                               size_t line, size_t character, bool is_lock) {
  const char *word = NULL;
  size_t len = 0;
  if (document && document->text &&
      identifier_at(document->text, line, character, &word, &len)) {
    for (size_t i = 0; i < sizeof(lsp_manifest_fields) / sizeof(lsp_manifest_fields[0]); ++i) {
      const LspManifestField *f = &lsp_manifest_fields[i];
      if ((is_lock ? !f->in_lock : !f->in_manifest)) continue;
      if (strlen(f->name) == len && memcmp(f->name, word, len) == 0) {
        char md[512];
        int md_len = snprintf(md, sizeof(md), "```dcf\n%s: %s\n```\n%s",
                              f->name, f->type, f->doc);
        char *escaped = md_len > 0 ? json_escape(md, (size_t)md_len) : NULL;
        if (escaped) {
          size_t cap = strlen(escaped) + 160;
          char *resp = malloc(cap);
          if (resp) {
            lsp_bounded_printf(resp, cap,
                               "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":{"
                               "\"contents\":{\"kind\":\"markdown\",\"value\":\"%s\"}}}",
                               id, escaped);
            lsp_send(resp);
            free(resp);
          } else {
            lsp_send_oom(id);
          }
          free(escaped);
          return;
        } else if (md_len > 0) {
          lsp_send_oom(id);
          return;
        }
      }
    }
  }
  char response[96];
  lsp_bounded_printf(response, sizeof(response),
                     "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":null}", id);
  lsp_send(response);
}

static void lsp_manifest_completion(long id, const LspDocument *document,
                                    size_t line, size_t character, bool is_lock) {
  char out[4096];
  size_t at = (size_t)snprintf(out, sizeof(out),
                               "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":[", id);
  int depth = document && document->text
                  ? lsp_manifest_brace_depth(document->text, line, character)
                  : 0;
  const char *prefix = NULL;
  size_t prefix_len = 0;
  if (document && document->text && character > 0)
    (void)identifier_at(document->text, line, character - 1, &prefix, &prefix_len);
  bool first = true;
  for (size_t i = 0; i < sizeof(lsp_manifest_fields) / sizeof(lsp_manifest_fields[0]); ++i) {
    const LspManifestField *f = &lsp_manifest_fields[i];
    if ((is_lock ? !f->in_lock : !f->in_manifest)) continue;
    if (depth < f->min_depth || depth > f->max_depth) continue;
    if (prefix && prefix_len > 0 && strncmp(f->name, prefix, prefix_len) != 0)
      continue;
    char *esc_detail = json_escape(f->type, strlen(f->type));
    char *esc_doc = json_escape(f->doc, strlen(f->doc));
    if (esc_detail && esc_doc && at + 256 < sizeof(out)) {
      int n = snprintf(out + at, sizeof(out) - at,
                       "%s{\"label\":\"%s\",\"kind\":5,\"detail\":\"%s\","
                       "\"documentation\":\"%s\"}",
                       first ? "" : ",", f->name, esc_detail, esc_doc);
      if (n > 0 && at + (size_t)n < sizeof(out) - 4) {
        at += (size_t)n;
        first = false;
      }
    }
    free(esc_detail);
    free(esc_doc);
  }
  snprintf(out + at, sizeof(out) - at, "]}");
  lsp_send(out);
}

int dyn_lsp(const DynTarget *target) {
  lsp_target = target;
  dyn_diagnostic_fix_sink(lsp_note_fix, NULL);
  int status = 0;
  LspInput input = {0};
  LspWork work_state = {.input = &input};
  char *pending = NULL;
  bool dirty = false;
  uint64_t coalesced = 0;
  LspDocument *documents = NULL;
  size_t document_count = 0, document_capacity = 0;
  DynAnalysisCache analysis_cache = {0};
  uint64_t revision = 0;
  char *workspace_root = NULL;
  bool shutting_down = false;
  for (;;) {
    char *body = pending ? pending : lsp_work_next(&work_state, true);
    pending = NULL;
    lsp_work_begin(&work_state);
    if (!body) { if (input.failed) status = 2; break; }
    free(lsp_wire_id);
    lsp_wire_id = NULL;
    lsp_wire_text = NULL;
    lsp_wire_documents = documents;
    lsp_wire_count = document_count;
    lsp_declaration_documents(documents, document_count);
    lsp_response_overflow = false;
    lsp_wire_number = -1;
    if (!lsp_json_valid(body)) {
      lsp_send("{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32700,"
               "\"message\":\"invalid JSON\"}}");
      free(body);
      continue;
    }
    long id = request_id(body);
    lsp_wire_number = id;
    const char *wire_id = lsp_json_member(body, "\"id\"");
    if (wire_id) {
      const char *end = lsp_json_end(wire_id, 0);
      if (end)
        lsp_wire_id = strndup(wire_id, (size_t)(end - wire_id));
    }
    work_state.id = lsp_wire_id;
    char *wire_uri = json_params_uri(body);
    for (size_t i = 0; wire_uri && i < document_count; ++i)
      if (!strcmp(wire_uri, documents[i].uri)) {
        lsp_wire_text = documents[i].text;
        break;
      }
    free(wire_uri);
    const char *method_value = lsp_json_member(body, "\"method\"");
    const char *version = lsp_json_member(body, "\"jsonrpc\"");
    if (!method_value || *method_value != '"' || !version ||
        strncmp(version, "\"2.0\"", 5) ||
        (wire_id && *wire_id != '"' && *wire_id != '-' &&
         !isdigit((unsigned char)*wire_id) && strncmp(wire_id, "null", 4))) {
      free(lsp_wire_id);
      lsp_wire_id = NULL;
      lsp_send("{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32600,"
               "\"message\":\"invalid request\"}}");
      free(body);
      lsp_uri_paths_clear();
      continue;
    }
    char *method_name = json_string_value(method_value, 256);
    const char *method = method_name ? method_name : "";
    if (shutting_down && strcmp(method, "exit") != 0) {
      if (id >= 0) {
        char response[160];
        lsp_bounded_printf(response, sizeof(response),
                           "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"error\":{\"code\":"
                           "-32600,\"message\":\"server is shutting down\"}}",
                           id);
        lsp_send(response);
      }
      free(method_name);
      free(body);
      lsp_uri_paths_clear();
      continue;
    }
    if ((!strcmp(method, "initialize"))) {
      const char *encodings = lsp_json_find(body, "\"positionEncodings\"");
      lsp_wire_utf8 = false;
      if (encodings && *encodings == '[') {
        const char *end = lsp_json_end(encodings, 0),
                   *utf8 = strstr(encodings, "\"utf-8\"");
        lsp_wire_utf8 = utf8 && end && utf8 < end;
      }
      char *root_uri = json_string_after(body, "\"rootUri\"", 64u * 1024u);
      if (!root_uri) {
        const char *folders = lsp_json_find(body, "\"workspaceFolders\"");
        if (folders && *folders == '[') {
          const char *fend = lsp_json_end(folders, 0);
          const char *furi = lsp_json_find(folders, "\"uri\"");
          if (furi && (!fend || furi < fend))
            root_uri = json_string_value(furi, 64u * 1024u);
        }
      }
      if (root_uri) {
        const char *root_path = lsp_file_path(root_uri);
        if (*root_path) {
          free(workspace_root);
          workspace_root = strdup(root_path);
        }
        free(root_uri);
      } else {
        char *root_path = json_string_after(body, "\"rootPath\"", 64u * 1024u);
        if (root_path && *root_path) {
          free(workspace_root);
          workspace_root = root_path;
        } else {
          free(root_path);
        }
      }
      char response[2048];
      lsp_bounded_printf(
          response, sizeof(response),
          "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":{\"capabilities\":{"
          "\"positionEncoding\":\"%s\",\"textDocumentSync\":{\"openClose\":"
          "true,\"change\":2,\"save\":true},\"hoverProvider\":true,"
          "\"definitionProvider\":true,\"declarationProvider\":true,"
          "\"implementationProvider\":true,\"typeDefinitionProvider\":true,"
          "\"referencesProvider\":true,\"renameProvider\":{\"prepareProvider\":"
          "true},"
          "\"documentSymbolProvider\":true,\"workspaceSymbolProvider\":true,"
          "\"documentFormattingProvider\":true,\"inlayHintProvider\":true,"
          "\"codeActionProvider\":true,\"documentLinkProvider\":{"
          "\"resolveProvider\":false},"
          "\"documentHighlightProvider\":true,\"foldingRangeProvider\":true,"
          "\"selectionRangeProvider\":true,\"callHierarchyProvider\":true,"
          "\"semanticTokensProvider\":{\"legend\":{\"tokenTypes\":["
          "\"namespace\",\"type\","
          "\"struct\",\"enum\",\"parameter\",\"variable\",\"property\","
          "\"enumMember\",\"function\"],"
          "\"tokenModifiers\":[\"readonly\"]},\"full\":true},"
          "\"completionProvider\":{\"triggerCharacters\":["
          "\".\",\"/\",\"#\",\"\\\"\"]},"
          "\"signatureHelpProvider\":{"
          "\"triggerCharacters\":[\"(\",\",\"]},"
          "\"workspace\":{\"workspaceFolders\":{\"supported\":true,"
          "\"changeNotifications\":true}}}}}",
          id, lsp_wire_utf8 ? "utf-8" : "utf-16");
      lsp_send(response);
    } else if ((!strcmp(method, "textDocument/didClose"))) {
      lsp_wire_text = NULL;
      char *uri = json_string_after(body, "\"uri\"", 64u * 1024u);
      char *closed_root = NULL;
      bool found_closed = false;
      for (size_t i = 0; uri && i < document_count; ++i)
        if (!strcmp(documents[i].uri, uri)) {
          found_closed = true;
          bool is_lock = false;
          if (!lsp_is_manifest_uri(uri, &is_lock))
            closed_root = lsp_project_root(uri);
          char *escaped = json_escape(uri, strlen(uri));
          if (escaped) {
            size_t cap = strlen(escaped) + 160;
            char *response = malloc(cap);
            if (response) {
              lsp_bounded_printf(response, cap,
                                 "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/"
                                 "publishDiagnostics\",\"params\":{\"uri\":\"%"
                                 "s\",\"diagnostics\":[]}}",
                                 escaped);
              lsp_send(response);
              free(response);
            }
          }
          free(escaped);
          free(documents[i].uri);
          free(documents[i].text);
          exp_snapshot_release(documents[i].syntax);
          free(documents[i].line_starts);
          memmove(&documents[i], &documents[i + 1],
                  (document_count - i - 1) * sizeof(*documents));
          --document_count;
          lsp_wire_count = document_count;
          lsp_declaration_documents(documents, document_count);
          memset(&documents[document_count], 0, sizeof(*documents));
          break;
        }
      free(uri);
      if (found_closed && closed_root)
        lsp_publish_semantic_root(documents, document_count, closed_root);
      free(closed_root);
    } else if ((!strcmp(method, "textDocument/didOpen")) ||
               (!strcmp(method, "textDocument/didChange"))) {
      bool changing = (!strcmp(method, "textDocument/didChange"));
      char *uri = json_string_after(body, "\"uri\"", 64u * 1024u);
      LspDocument *document =
          uri ? lsp_document(documents, document_count, uri) : NULL;
      size_t text_length = 0;
      uint32_t *next_line_starts = NULL;
      uint32_t next_line_count = 0;
      char *text = changing
                       ? (document ? lsp_apply_changes(document, body,
                                                       &text_length,
                                                       &next_line_starts,
                                                       &next_line_count)
                                   : NULL)
                       : json_string_after(body, "\"text\"",
                                           DYN_MAX_SOURCE_BYTES);
      if (!changing && text) text_length = strlen(text);
      if (!document && !changing && uri && text && *lsp_file_path(uri)) {
        if (document_count == document_capacity) {
          size_t capacity = document_capacity ? document_capacity * 2 : 32;
          LspDocument *next = capacity > document_capacity &&
                                      capacity <= SIZE_MAX / sizeof(*next)
                                  ? realloc(documents, capacity * sizeof(*next))
                                  : NULL;
          if (!next) {
            lsp_send("{\"jsonrpc\":\"2.0\",\"method\":\"window/logMessage\","
                     "\"params\":{\"type\":1,\"message\":\"Cannot open document: out of memory\"}}");
          } else {
            memset(next + document_capacity, 0,
                   (capacity - document_capacity) * sizeof(*next));
            documents = next;
            document_capacity = capacity;
            lsp_wire_documents = documents;
            lsp_declaration_documents(documents, document_count);
          }
        }
        if (document_count < document_capacity)
          document = &documents[document_count++];
        lsp_wire_count = document_count;
        lsp_declaration_documents(documents, document_count);
      }
      if (document && uri && text) {
        lsp_wire_text = NULL;
        free(document->uri);
        free(document->text);
        document->uri = uri;
        document->text = text;
        document->text_length = text_length;
        document->analysis_cache = &analysis_cache;
        document->revision = ++revision;
        document->content_hash = dyn_analysis_text_hash(text, text_length);
        const char *td = lsp_json_find(body, "\"textDocument\"");
        size_t doc_version = 0;
        if (td && lsp_json_size(lsp_json_member(td, "\"version\""), &doc_version)) {
          document->version = (int64_t)doc_version;
          document->has_version = true;
        }
        /* Requests between a change and its diagnostics must not see the
           previous revision's syntax; defer parsing during didChange bursts
           until coalescing settles or a request lazily parses the document. */
        bool manifest_lock = false;
        if (lsp_is_manifest_uri(document->uri, &manifest_lock)) {
          free(next_line_starts);
          if (changing) { document->dirty = true; dirty = true; }
          else lsp_publish_manifest_diagnostics(document, manifest_lock);
        } else if (changing) {
          exp_snapshot_release(document->syntax);
          document->syntax = NULL;
          free(document->line_starts);
          if (next_line_starts) {
            document->line_starts = next_line_starts;
            document->line_count = next_line_count;
            document->lines_revision = document->revision;
          } else {
            document->line_starts = NULL;
            document->line_count = 0;
            document->lines_revision = 0;
          }
          document->syntax_too_deep = false;
          document->dirty = true;
          dirty = true;
        } else {
          free(next_line_starts);
          bool syntax_error = lsp_publish_syntax(document);
          if (!syntax_error) {
            char *open_root = lsp_project_root(document->uri);
            lsp_publish_semantic_root(documents, document_count, open_root);
            free(open_root);
          }
        }
      } else {
        free(next_line_starts);
        free(uri);
        free(text);
      }
    } else if ((!strcmp(method, "textDocument/documentSymbol"))) {
      char *uri = json_string_after(body, "\"uri\"", 64u * 1024u);
      LspDocument *document =
          uri ? lsp_document(documents, document_count, uri) : NULL;
      if (document) {
        if (document->parsed_revision != document->revision)
          (void)lsp_document_parse(document);
        lsp_document_symbols(id, document);
      } else {
        char response[96];
        lsp_bounded_printf(response, sizeof(response),
                           "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":null}",
                           id);
        lsp_send(response);
      }
      free(uri);
    } else if ((!strcmp(method, "textDocument/documentHighlight"))) {
      char *uri = json_string_after(body, "\"uri\"", 64u * 1024u);
      size_t line = 0, character = 0;
      LspDocument *document =
          uri ? lsp_document(documents, document_count, uri) : NULL;
      (void)json_position(body, &line, &character);
      if (document) {
        if (document->parsed_revision != document->revision)
          (void)lsp_document_parse(document);
        lsp_document_highlight(id, documents, document_count, document, line,
                               character);
      } else {
        char response[96];
        lsp_bounded_printf(response, sizeof(response),
                           "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":[]}",
                           id);
        lsp_send(response);
      }
      free(uri);
    } else if ((!strcmp(method, "textDocument/foldingRange"))) {
      char *uri = json_string_after(body, "\"uri\"", 64u * 1024u);
      LspDocument *document =
          uri ? lsp_document(documents, document_count, uri) : NULL;
      if (document) {
        if (document->parsed_revision != document->revision)
          (void)lsp_document_parse(document);
        lsp_folding_ranges(id, document);
      } else {
        char response[96];
        lsp_bounded_printf(response, sizeof(response),
                           "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":[]}",
                           id);
        lsp_send(response);
      }
      free(uri);
    } else if ((!strcmp(method, "textDocument/selectionRange"))) {
      char *uri = json_string_after(body, "\"uri\"", 64u * 1024u);
      size_t line = 0, character = 0;
      LspDocument *document =
          uri ? lsp_document(documents, document_count, uri) : NULL;
      (void)json_position(body, &line, &character);
      if (document) {
        if (document->parsed_revision != document->revision)
          (void)lsp_document_parse(document);
        lsp_selection_range(id, document, body);
      } else {
        char response[96];
        lsp_bounded_printf(response, sizeof(response),
                           "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":[]}",
                           id);
        lsp_send(response);
      }
      free(uri);
    } else if ((!strcmp(method, "textDocument/semanticTokens/full"))) {
      char *uri = json_string_after(body, "\"uri\"", 64u * 1024u);
      LspDocument *document =
          uri ? lsp_document(documents, document_count, uri) : NULL;
      if (document) {
        if (document->parsed_revision != document->revision)
          (void)lsp_document_parse(document);
        lsp_semantic_tokens(id, documents, document_count, document);
      } else {
        char response[96];
        lsp_bounded_printf(response, sizeof(response),
                           "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":null}",
                           id);
        lsp_send(response);
      }
      free(uri);
    } else if ((!strcmp(method, "workspace/symbol"))) {
      char *query = json_string_after(body, "\"query\"", 1024), *derived = NULL;
      if (!workspace_root && document_count)
        derived = lsp_project_root(documents[0].uri);
      lsp_workspace_symbols(id, documents, document_count,
                            workspace_root ? workspace_root : derived, query);
      free(derived);
      free(query);
    } else if ((!strcmp(method, "workspace/didChangeWatchedFiles")) ||
               (!strcmp(method, "workspace/didChangeConfiguration"))) {
      if (!strcmp(method, "workspace/didChangeConfiguration"))
        dyn_analysis_cache_clear(&analysis_cache);
      lsp_declarations_clear();
      lsp_completion_cache_clear();
      lsp_workspace_symbols_clear();
      lsp_publish_semantic(documents, document_count);
    } else if ((!strcmp(method, "textDocument/didSave"))) {
      lsp_declarations_clear();
      lsp_completion_cache_clear();
      lsp_workspace_symbols_clear();
    } else if ((!strcmp(method, "workspace/didChangeWorkspaceFolders"))) {
      const char *added = lsp_json_find(body, "\"added\"");
      const char *added_end = added ? lsp_json_end(added, 0) : NULL;
      const char *added_uri_val =
          added ? lsp_json_find(added, "\"uri\"") : NULL;
      char *uri = (added_uri_val && (!added_end || added_uri_val < added_end))
                      ? json_string_value(added_uri_val, 64u * 1024u)
                      : NULL;
      if (uri) {
        const char *root_path = lsp_file_path(uri);
        if (*root_path) {
          free(workspace_root);
          workspace_root = strdup(root_path);
        }
        free(uri);
      } else {
        const char *removed = lsp_json_find(body, "\"removed\"");
        const char *rem_end = removed ? lsp_json_end(removed, 0) : NULL;
        const char *rem_uri_val =
            removed ? lsp_json_find(removed, "\"uri\"") : NULL;
        char *ruri = (rem_uri_val && (!rem_end || rem_uri_val < rem_end))
                         ? json_string_value(rem_uri_val, 64u * 1024u)
                         : NULL;
        if (ruri && workspace_root &&
            !strcmp(workspace_root, lsp_file_path(ruri))) {
          free(workspace_root);
          workspace_root = NULL;
        }
        free(ruri);
      }
      lsp_workspace_symbols_clear();
      lsp_publish_semantic(documents, document_count);
    } else if ((!strcmp(method, "textDocument/codeAction"))) {
      char *uri = json_params_uri(body);
      LspDocument *document =
          uri ? lsp_document(documents, document_count, uri) : NULL;
      if (document) {
        if (document->parsed_revision != document->revision)
          (void)lsp_document_parse(document);
        lsp_code_actions(id, documents, document_count, document, body);
      } else {
        char response[96];
        lsp_bounded_printf(response, sizeof(response),
                           "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":[]}",
                           id);
        lsp_send(response);
      }
      free(uri);
    } else if ((!strcmp(method, "textDocument/formatting"))) {
      char *uri = json_string_after(body, "\"uri\"", 64u * 1024u);
      LspDocument *document =
          uri ? lsp_document(documents, document_count, uri) : NULL;
      lsp_format(id, document);
      free(uri);
    } else if ((!strcmp(method, "textDocument/documentLink"))) {
      char *uri = json_string_after(body, "\"uri\"", 64u * 1024u);
      LspDocument *document =
          uri ? lsp_document(documents, document_count, uri) : NULL;
      if (document && document->parsed_revision != document->revision)
        (void)lsp_document_parse(document);
      lsp_send_document_links(id, document);
      free(uri);
    } else if ((!strcmp(method, "textDocument/inlayHint"))) {
      char *uri = json_string_after(body, "\"uri\"", 64u * 1024u);
      size_t first = 0, a = 0, last = SIZE_MAX, b = 0;
      (void)json_range_positions(body, &first, &a, &last, &b);
      LspDocument *document =
          uri ? lsp_document(documents, document_count, uri) : NULL;
      if (document)
        lsp_inlay_hints(id, documents, document_count, document, first, last);
      else {
        char response[96];
        lsp_bounded_printf(response, sizeof(response),
                           "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":[]}",
                           id);
        lsp_send(response);
      }
      free(uri);
    } else if ((!strcmp(method, "textDocument/completion"))) {
      char *uri = json_string_after(body, "\"uri\"", 64u * 1024u);
      size_t line = 0, character = 0;
      LspDocument *requested =
          uri ? lsp_document(documents, document_count, uri) : NULL;
      (void)json_position(body, &line, &character);
      bool manifest_lock = false;
      if (requested && lsp_is_manifest_uri(requested->uri, &manifest_lock))
        lsp_manifest_completion(id, requested, line, character, manifest_lock);
      else
        lsp_completion(id, documents, document_count, requested, line, character);
      free(uri);
    } else if ((!strcmp(method, "textDocument/typeDefinition"))) {
      char *uri = json_string_after(body, "\"uri\"", 64u * 1024u);
      size_t line = 0, character = 0;
      LspDocument *requested =
          uri ? lsp_document(documents, document_count, uri) : NULL;
      (void)json_position(body, &line, &character);
      LspSemantic semantic =
          requested ? lsp_semantic_project(documents, document_count, requested,
                                           requested->text)
                    : (LspSemantic){0};
      if (requested && !semantic.ok) {
        lsp_semantic_free(&semantic);
        semantic =
            lsp_semantic_build_related(documents, document_count, requested);
      }
      uint32_t offset = 0;
      DynSpan span = {0};
      LspOrigin origin;
      bool found =
          requested && semantic.ok &&
          lsp_semantic_offset(&semantic, requested, line, character, &offset) &&
          lsp_type_definition_span(&semantic, offset, &span) &&
          lsp_origin_identifier(&semantic.source, span, &origin);
      char response[2048];
      char *escaped =
          found ? json_escape(origin.uri, strlen(origin.uri)) : NULL;
      if (escaped) {
        lsp_bounded_printf(
            response, sizeof(response),
            "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":{\"uri\":\"%s\","
            "\"range\":{\"start\":{\"line\":%zu,\"character\":%zu},\"end\":{"
            "\"line\":%zu,\"character\":%zu}}}}",
            id, escaped, origin.line, origin.column, origin.line,
            origin.column + origin.length);
        lsp_send(response);
      } else if (found) {
        lsp_send_oom(id);
      } else {
        lsp_bounded_printf(response, sizeof(response),
                           "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":null}",
                           id);
        lsp_send(response);
      }
      free(escaped);
      lsp_semantic_free(&semantic);
      free(uri);
    } else if ((!strcmp(method, "textDocument/prepareCallHierarchy"))) {
      char *uri = json_string_after(body, "\"uri\"", 64u * 1024u);
      size_t line = 0, character = 0;
      LspDocument *requested =
          uri ? lsp_document(documents, document_count, uri) : NULL;
      (void)json_position(body, &line, &character);
      if (requested)
        lsp_prepare_call_hierarchy(id, documents, document_count, requested,
                                   line, character);
      else {
        char response[96];
        lsp_bounded_printf(response, sizeof(response),
                           "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":null}",
                           id);
        lsp_send(response);
      }
      free(uri);
    } else if ((!strcmp(method, "callHierarchy/incomingCalls"))) {
      lsp_call_hierarchy(id, documents, document_count, body, true);
    } else if ((!strcmp(method, "callHierarchy/outgoingCalls"))) {
      lsp_call_hierarchy(id, documents, document_count, body, false);
    } else if ((!strcmp(method, "textDocument/prepareRename"))) {
      char *uri = json_params_uri(body);
      size_t line = 0, character = 0;
      const char *word = NULL;
      size_t length = 0;
      LspDocument *document =
          uri ? lsp_document(documents, document_count, uri) : NULL;
      (void)json_position(body, &line, &character);
      bool manifest_lock = false;
      if (document && !lsp_is_manifest_uri(document->uri, &manifest_lock) &&
          identifier_at(document->text, line, character, &word, &length) &&
          length > 0 && (isalpha((unsigned char)word[0]) || word[0] == '_') &&
          !lsp_is_keyword(word, length)) {
        const char *row = document->text;
        for (size_t i = 0; i < line; ++i) {
          row = strchr(row, '\n');
          if (row)
            ++row;
        }
        size_t column = (size_t)(word - row);
        char *escaped = json_escape(word, length);
        char response[1024];
        if (escaped) {
          lsp_bounded_printf(
              response, sizeof(response),
              "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":{\"range\":{"
              "\"start\":{\"line\":%zu,\"character\":%zu},\"end\":{\"line\":%"
              "zu,\"character\":%zu}},\"placeholder\":\"%s\"}}",
              id, line, column, line, column + length, escaped);
          lsp_send(response);
        } else {
          lsp_send_oom(id);
        }
        free(escaped);
      } else {
        char response[96];
        lsp_bounded_printf(response, sizeof(response),
                           "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":null}",
                           id);
        lsp_send(response);
      }
      free(uri);
    } else if ((!strcmp(method, "textDocument/hover")) ||
               (!strcmp(method, "textDocument/definition")) ||
               (!strcmp(method, "textDocument/declaration")) ||
               (!strcmp(method, "textDocument/implementation")) ||
               (!strcmp(method, "textDocument/references")) ||
               (!strcmp(method, "textDocument/rename")) ||
               (!strcmp(method, "textDocument/signatureHelp"))) {
      char *uri = json_params_uri(body);
      size_t line = 0, character = 0;
      const char *word = NULL, *display = NULL;
      size_t word_length = 0, display_length = 0, found_line = 0,
             found_column = 0;
      LspDocument *requested =
          uri ? lsp_document(documents, document_count, uri) : NULL;
      LspDocument *definition = NULL, external = {0};
      bool import_found = false, builtin_found = false;
      char import_hover[2048] = {0}, signature[512] = {0};
      bool positioned = requested && requested->text &&
                        json_position(body, &line, &character);
      bool manifest_lock = false;
      if (requested && lsp_is_manifest_uri(requested->uri, &manifest_lock)) {
        if (!strcmp(method, "textDocument/hover") && positioned)
          lsp_manifest_hover(id, requested, line, character, manifest_lock);
        else {
          char response[96];
          lsp_bounded_printf(response, sizeof(response),
                             "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":null}", id);
          lsp_send(response);
        }
        goto manifest_nav_done;
      }
      bool is_hover = !strcmp(method, "textDocument/hover");
      bool is_signature_help = !strcmp(method, "textDocument/signatureHelp");
      bool is_rename = !strcmp(method, "textDocument/rename");
      bool navigation = (!strcmp(method, "textDocument/definition")) ||
                        (!strcmp(method, "textDocument/declaration")) ||
                        (!strcmp(method, "textDocument/implementation"));
      const char *builtin =
          positioned && is_hover
              ? lsp_builtin_hover(requested->text, line, character)
              : NULL;
      bool found = builtin != NULL;
      if (found) {
        display = builtin;
        display_length = strlen(builtin);
        builtin_found = true;
      }
      if (!found)
        found = positioned &&
                (is_signature_help
                     ? lsp_call_identifier(requested->text, line, character,
                                           &word, &word_length)
                     : identifier_at(requested->text, line, character, &word,
                                     &word_length));
      if (found && !builtin_found) {
        char *requested_root = lsp_project_root(requested->uri);
        for (size_t i = 0; i <= document_count; ++i) {
          LspDocument *doc = i == 0 ? requested : &documents[i - 1];
          if (i && doc == requested)
            continue;
          char *candidate_root = lsp_project_root(doc->uri);
          bool same = requested_root && candidate_root &&
                      !strcmp(requested_root, candidate_root);
          free(candidate_root);
          if (same && doc->text &&
              lsp_document_find_declaration(doc, word, word_length, &found_line,
                                            &found_column, &display,
                                            &display_length)) {
            definition = doc;
            break;
          }
        }
        free(requested_root);
        found = definition != NULL;
      }
      if (!builtin_found && positioned &&
          (navigation || is_hover || is_signature_help)) {
        if (requested->parsed_revision != requested->revision)
          (void)lsp_document_parse(requested);
        size_t target_length = 0;
        import_found = lsp_import_definition(
            documents, document_count, requested, line, character,
            is_signature_help, &external.uri, &found_line, &found_column,
            &target_length);
        if (import_found) {
          definition = &external;
          word_length = target_length;
          found = true;
          if (is_hover || is_signature_help) {
            lsp_import_hover_text(documents, document_count,
                                  lsp_file_path(external.uri), found_line,
                                  import_hover, sizeof(import_hover));
            display = import_hover;
            display_length = strlen(import_hover);
            if (!display_length) {
              import_found = false;
              found = false;
            }
          }
        }
      }
      if (found && !import_found && is_signature_help) {
        lsp_completion_signature(display, signature, sizeof(signature));
        display = signature;
        display_length = strlen(signature);
        if (!display_length)
          found = false;
      }
      bool skip_semantic =
          is_signature_help || import_found || (builtin_found && is_hover);
      bool use_modular = is_hover || navigation;
      LspSemantic semantic =
          (requested && !skip_semantic)
              ? (use_modular
                     ? lsp_semantic_module(documents, document_count, requested)
                     : lsp_semantic_project(documents, document_count,
                                            requested, requested->text))
              : (LspSemantic){0};
      char typed_hover[1024];
      DynSpan typed_definition = {0};
      uint32_t typed_offset = 0;
      if (requested && !skip_semantic && !semantic.ok) {
        lsp_semantic_free(&semantic);
        semantic =
            lsp_semantic_build_related(documents, document_count, requested);
      }
      bool typed = positioned && semantic.ok &&
                   lsp_semantic_offset(&semantic, requested, line, character,
                                       &typed_offset) &&
                   lsp_typed_symbol(&semantic, typed_offset, typed_hover,
                                    sizeof(typed_hover), &typed_definition);
      if (!builtin_found && !import_found && typed &&
          is_hover &&
          (!found || typed_definition.end_byte > typed_definition.start_byte)) {
        lsp_append_doc_comment(&semantic.source, typed_definition, typed_hover,
                               sizeof(typed_hover));
        display = typed_hover;
        display_length = strlen(typed_hover);
        found = display_length > 0;
      }
      if (!import_found && typed && navigation &&
          typed_definition.end_byte > typed_definition.start_byte) {
        const char *path = NULL;
        unsigned mapped_line = 0, mapped_column = 0;
        dyn_source_location(&semantic.source, typed_definition.start_byte,
                            &path, &mapped_line, &mapped_column);
        if (use_modular && path && *path && path[0] != '<' &&
            !lsp_same_module_path(path, lsp_file_path(requested->uri))) {
          /* Foreign-module target in a modular snapshot comes from a
             synthesized DynInterface; resolve against the full project for
             exact coordinates in the dependency file. */
          LspSemantic full = lsp_semantic_project(documents, document_count,
                                                  requested, requested->text);
          uint32_t full_offset = 0;
          DynSpan full_def = {0};
          char full_hover[8];
          if (full.ok &&
              lsp_semantic_offset(&full, requested, line, character,
                                  &full_offset) &&
              lsp_typed_symbol(&full, full_offset, full_hover,
                               sizeof(full_hover), &full_def) &&
              full_def.end_byte > full_def.start_byte) {
            lsp_semantic_free(&semantic);
            semantic = full;
            typed_definition = full_def;
            path = NULL;
            mapped_line = mapped_column = 0;
            dyn_source_location(&semantic.source, typed_definition.start_byte,
                                &path, &mapped_line, &mapped_column);
          } else {
            lsp_semantic_free(&full);
          }
        }
        if (path && *path && path[0] != '<') {
          free(external.uri);
          external.uri =
              !strncmp(path, "file://", 7) ? strdup(path) : lsp_path_uri(path);
          definition = &external;
          found = external.uri != NULL;
          found_line = mapped_line ? mapped_line - 1 : 0;
          found_column = mapped_column ? mapped_column - 1 : 0;
          LspOrigin origin;
          if (lsp_origin_identifier(&semantic.source, typed_definition,
                                    &origin) &&
              origin.length > 0)
            word_length = origin.length;
        } else if (path && path[0] == '<') {
          found = false;
        }
      }
      if (typed && typed_definition.end_byte > typed_definition.start_byte &&
          ((!strcmp(method, "textDocument/references")) || is_rename))
        found = true;
      if (is_rename) {
        char *new_name = json_string_after(body, "\"newName\"", 1024);
        bool semantic_target =
            typed && typed_definition.end_byte > typed_definition.start_byte;
        if (!new_name || !lsp_valid_identifier(new_name) ||
            lsp_is_keyword(new_name, strlen(new_name))) {
          char response[192];
          lsp_bounded_printf(
              response, sizeof(response),
              "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"error\":{\"code\":-32602,"
              "\"message\":\"rename requires a valid Dyn identifier\"}}",
              id);
          lsp_send(response);
        } else if (!found) {
          char response[96];
          lsp_bounded_printf(response, sizeof(response),
                             "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":null}",
                             id);
          lsp_send(response);
        } else if (semantic_target) {
          lsp_semantic_rename(id, &semantic, documents, document_count,
                              typed_definition, new_name);
        } else {
          char *root = lsp_project_root(requested->uri);
          lsp_rename(id, documents, document_count, word, word_length, new_name,
                     root);
          free(root);
        }
        free(new_name);
      } else if (found && !strcmp(method, "textDocument/references")) {
        bool semantic_target =
            typed && typed_definition.end_byte > typed_definition.start_byte;
        if (semantic_target)
          lsp_semantic_references(id, &semantic, documents, document_count,
                                  typed_definition);
        else {
          char *root = lsp_project_root(requested->uri);
          lsp_references(id, documents, document_count, word, word_length, NULL,
                         root);
          free(root);
        }
      } else if (!found) {
        char response[96];
        lsp_bounded_printf(response, sizeof(response),
                           "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":null}",
                           id);
        lsp_send(response);
      } else if (is_hover) {
        size_t sig_len = display_length;
        int brace_depth = 0;
        for (size_t k = 0; k < display_length; ++k) {
          if (display[k] == '{')
            ++brace_depth;
          else if (display[k] == '}' && brace_depth > 0)
            --brace_depth;
          else if (display[k] == '\n' && brace_depth == 0) {
            sig_len = k;
            break;
          }
        }
        size_t md_cap = display_length + 32;
        char *md = malloc(md_cap);
        char *escaped = NULL;
        if (md) {
          size_t md_len = sig_len < display_length
              ? (size_t)snprintf(md, md_cap, "```dyn\n%.*s\n```\n%.*s",
                                 (int)sig_len, display,
                                 (int)(display_length - sig_len - 1), display + sig_len + 1)
              : (size_t)snprintf(md, md_cap, "```dyn\n%.*s\n```", (int)display_length, display);
          escaped = json_escape(md, md_len);
          free(md);
        }
        size_t capacity = (escaped ? strlen(escaped) : 0) + 160;
        char *response = malloc(capacity);
        if (escaped && response) {
          lsp_bounded_printf(
              response, capacity,
              "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":{\"contents\":{"
              "\"kind\":\"markdown\",\"value\":\"%s\"}}}",
              id, escaped);
          lsp_send(response);
        } else {
          lsp_send_oom(id);
        }
        free(escaped);
        free(response);
      } else if (is_signature_help) {
        size_t active = lsp_active_parameter(requested->text, line, character);
        lsp_send_signature_help(id, display, display_length, active);
      } else {
        char *escaped_uri =
            json_escape(definition->uri, strlen(definition->uri));
        size_t capacity = (escaped_uri ? strlen(escaped_uri) : 0) + 256;
        char *response = malloc(capacity);
        if (escaped_uri && response) {
          lsp_bounded_printf(
              response, capacity,
              "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":{\"uri\":\"%s\","
              "\"range\":{\"start\":{\"line\":%zu,\"character\":%zu},\"end\":{"
              "\"line\":%zu,\"character\":%zu}}}}",
              id, escaped_uri, found_line, found_column, found_line,
              found_column + word_length);
          lsp_send(response);
        } else {
          lsp_send_oom(id);
        }
        free(escaped_uri);
        free(response);
      }
      lsp_semantic_free(&semantic);
      free(external.uri);
    manifest_nav_done:
      free(uri);
    } else if ((!strcmp(method, "shutdown"))) {
      shutting_down = true;
      char response[96];
      lsp_bounded_printf(response, sizeof(response),
                         "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":null}",
                         id);
      lsp_send(response);
    } else if ((!strcmp(method, "exit"))) {
      if (!shutting_down)
        status = 1;
      free(method_name);
      free(body);
      break;
    } else if (id >= 0) {
      char response[160];
      lsp_bounded_printf(response, sizeof(response),
                         "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"error\":{\"code\":-"
                         "32601,\"message\":\"method not supported\"}}",
                         id);
      lsp_send(response);
    }
    if (dirty) {
      bool had_budget_error = work_state.work.status != DYN_WORK_RUNNING;
      free(lsp_wire_id);
      lsp_wire_id = NULL;
      work_state.id = NULL;
      lsp_wire_text = NULL;
      lsp_wire_number = -1;
      if (!had_budget_error)
        id = -1;
      pending = lsp_work_next(&work_state, false);
      char *next_method = pending && lsp_json_valid(pending)
          ? json_member_string(pending, "\"method\"", 256) : NULL;
      const char *next_version = next_method ? lsp_json_member(pending, "\"jsonrpc\"") : NULL;
      bool more_changes = next_method && !strcmp(next_method, "textDocument/didChange") &&
          next_version && !strncmp(next_version, "\"2.0\"", 5) &&
          !lsp_json_member(pending, "\"id\"");
      /* Answer one already queued completion before background diagnostics.
         Document changes are already applied; analysis must not hold up typing.
         Flush after that reply even if another completion is queued. */
      bool completion_waiting = next_method &&
          !strcmp(next_method, "textDocument/completion") &&
          strcmp(method, "textDocument/completion") && next_version &&
          !strncmp(next_version, "\"2.0\"", 5) &&
          lsp_json_member(pending, "\"id\"");
      free(next_method);
      if (more_changes) ++coalesced;
      else if (completion_waiting) {
        /* Refresh syntax for context-sensitive completion without wiping
           existing diagnostics; semantic diagnostics flush right after. */
        for (size_t i = 0; i < document_count; ++i) if (documents[i].dirty) {
          (void)lsp_document_parse(&documents[i]);
        }
      }
      else {
        if (had_budget_error)
          lsp_work_begin(&work_state);
        bool stack_dirty[64];
        bool *dirty_docs = document_count <= 64
                               ? stack_dirty
                               : calloc(document_count, sizeof(bool));
        if (dirty_docs) {
          for (size_t i = 0; i < document_count; ++i)
            dirty_docs[i] = documents[i].dirty;
        }
        /* Preemptively cancel stale didChange flushes when a newer didChange
           or didClose arrives at queue head with no preceding request. */
        work_state.cancel_on_change = (pending == NULL);
        bool any_clean = false;
        for (size_t i = 0; i < document_count; ++i) {
          bool is_lock = false;
          if (lsp_is_manifest_uri(documents[i].uri, &is_lock)) {
            if (documents[i].dirty) {
              lsp_publish_manifest_diagnostics(&documents[i], is_lock);
              documents[i].dirty = false;
            }
            continue;
          }
          if (documents[i].dirty) {
            bool syntax_error = lsp_publish_syntax(&documents[i]);
            if (work_state.work.status == DYN_WORK_CANCELLED) break;
            documents[i].dirty = false;
            if (!syntax_error) any_clean = true;
          } else if (!documents[i].syntax_too_deep &&
                     !(lsp_tree(&documents[i]) && lsp_tree(&documents[i])->error_count)) {
            any_clean = true;
          }
        }
        if (work_state.work.status != DYN_WORK_CANCELLED && any_clean)
          lsp_publish_semantic_dirty(documents, document_count, dirty_docs);
        work_state.cancel_on_change = false;
        if (work_state.work.status == DYN_WORK_CANCELLED) {
          if (dirty_docs) {
            for (size_t i = 0; i < document_count; ++i)
              if (dirty_docs[i]) documents[i].dirty = true;
          }
          dirty = true;
          ++coalesced;
          work_state.work.status = DYN_WORK_RUNNING;
        } else {
          dirty = false;
        }
        if (dirty_docs && dirty_docs != stack_dirty) free(dirty_docs);
      }
    }
    if (work_state.work.status == DYN_WORK_LIMIT && id < 0) {
      char *uri = json_string_after(body, "\"uri\"", 64u * 1024u);
      char *escaped = uri ? json_escape(uri, strlen(uri)) : NULL;
      if (escaped) {
        size_t capacity = strlen(escaped) + 512;
        char *message = malloc(capacity);
        if (message) {
          snprintf(message, capacity, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":\"%s\",\"diagnostics\":[{\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":0,\"character\":0}},\"severity\":2,\"source\":\"dyn\",\"message\":\"Analysis budget exceeded; diagnostics are incomplete\"}]}}", escaped);
          work_state.work.status = DYN_WORK_RUNNING;
          work_state.work.until_poll = UINT64_MAX;
          lsp_send(message); free(message);
        }
      }
      free(uri); free(escaped);
    }
    free(method_name);
    free(body);
    lsp_uri_paths_clear();
  }
  for (size_t i = 0; i < document_count; ++i) {
    free(documents[i].uri);
    free(documents[i].text);
    exp_snapshot_release(documents[i].syntax);
    free(documents[i].line_starts);
  }
  if (getenv("DYN_LSP_ANALYSIS_STATS"))
    fprintf(stderr, "analysis-cache hits=%llu misses=%llu syntax-hits=%llu syntax-misses=%llu\n",
            (unsigned long long)analysis_cache.hits,
            (unsigned long long)analysis_cache.misses,
            (unsigned long long)analysis_cache.syntax.hits,
            (unsigned long long)analysis_cache.syntax.misses);
  if (getenv("DYN_LSP_ANALYSIS_STATS"))
    fprintf(stderr, "coalesced-edits=%llu\n", (unsigned long long)coalesced);
  if (getenv("DYN_LSP_ANALYSIS_STATS"))
    fprintf(stderr, "module-analysis hits=%llu misses=%llu\n",
        (unsigned long long)analysis_cache.module_hits,
        (unsigned long long)analysis_cache.module_misses);
  if (getenv("DYN_LSP_ANALYSIS_STATS"))
    fprintf(stderr, "interface-cache hits=%llu misses=%llu\n",
        (unsigned long long)analysis_cache.interface_hits,
        (unsigned long long)analysis_cache.interface_misses);
  free(input.data);
  free(pending);
  while (work_state.head) { char *queued = lsp_work_next(&work_state, false); free(queued); }
  lsp_active_work = NULL;
  free(documents);
  lsp_wire_documents = NULL;
  lsp_wire_count = 0;
  lsp_declaration_documents(NULL, 0);
  lsp_declarations_clear();
  lsp_completion_cache_clear();
  lsp_workspace_symbols_clear();
  dyn_analysis_cache_clear(&analysis_cache);
  free(workspace_root);
  lsp_uri_paths_clear();
  free(lsp_wire_id);
  lsp_wire_id = NULL;
  return status;
}
