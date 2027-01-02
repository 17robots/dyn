#ifndef DYN_LSP_WIRE_H
#define DYN_LSP_WIRE_H
/* Protocol columns are converted at the boundary; compiler/parser columns stay
 * bytes. */
static bool lsp_wire_utf8;
static LspDocument *lsp_wire_documents;
static size_t lsp_wire_count;
static const char *lsp_wire_text;
static char *lsp_wire_id;
static bool lsp_response_overflow;
static long lsp_wire_number;
typedef struct {
  const char *text, *row;
  size_t line, bytes, units;
} LspWireCursor;
/* A transform owns its cursor; a nested source gets a separate cursor whose
   lifetime ends before that source is freed. No cached document pointers escape. */
static size_t lsp_wire_column_at(LspWireCursor *cursor, const char *text,
                                  size_t line, size_t column, bool to_bytes) {
  if (!text || lsp_wire_utf8) return column;
  if (cursor->text != text || line < cursor->line) {
    *cursor = (LspWireCursor){.text = text, .row = text};
  }
  while (cursor->line < line) {
    const char *end = strchr(cursor->row, '\n');
    if (!end) return column;
    cursor->row = end + 1;
    ++cursor->line;
    cursor->bytes = cursor->units = 0;
  }
  if ((to_bytes ? cursor->units : cursor->bytes) > column)
    cursor->bytes = cursor->units = 0;
  const unsigned char *p = (const unsigned char *)cursor->row;
  size_t bytes = cursor->bytes, units = cursor->units;
  while (p[bytes] && p[bytes] != '\n' && (to_bytes ? units : bytes) < column) {
    unsigned width = p[bytes] < 0x80   ? 1
                     : p[bytes] < 0xe0 ? 2
                     : p[bytes] < 0xf0 ? 3
                                       : 4;
    unsigned valid = 1;
    while (valid < width && p[bytes + valid] &&
           (p[bytes + valid] & 0xc0) == 0x80)
      ++valid;
    if (valid != width) width = 1;
    unsigned step = width == 4 ? 2 : 1;
    if (to_bytes && units + step > column) break;
    if (!to_bytes && bytes + width > column) break;
    bytes += width;
    units += step;
  }
  cursor->bytes = bytes; cursor->units = units;
  return to_bytes ? bytes : units;
}
size_t lsp_wire_column(const char *text, size_t line, size_t column,
                       bool to_bytes) {
  LspWireCursor cursor = {0};
  return lsp_wire_column_at(&cursor, text, line, column, to_bytes);
}
int lsp_bounded_printf(char *out, size_t capacity, const char *format, ...) {
  va_list arguments;
  va_start(arguments, format);
  int n = vsnprintf(out, capacity, format, arguments);
  va_end(arguments);
  if (n < 0 || (size_t)n >= capacity) {
    lsp_response_overflow = true;
    if (capacity)
      out[0] = 0;
    return 0; /* Never advance a caller's cursor beyond its allocation. */
  }
  return n;
}
typedef struct {
  char *text;
  size_t length, capacity;
  bool failed;
  const char *failure;
} LspWireBuffer;
static void lsp_wire_append(LspWireBuffer *out, const char *text,
                            size_t length) {
  if (out->failed)
    return;
  if (length > 16u * 1024u * 1024u - out->length) {
    out->failed = true;
    out->failure = "response exceeds server capacity";
    return;
  }
  size_t needed = out->length + length + 1;
  if (needed > out->capacity) {
    size_t capacity = out->capacity ? out->capacity * 2 : 1024;
    if (capacity < needed)
      capacity = needed;
    char *next = realloc(out->text, capacity);
    if (!next) {
      out->failed = true;
      out->failure = "response allocation failed";
      return;
    }
    out->text = next;
    out->capacity = capacity;
  }
  memcpy(out->text + out->length, text, length);
  out->length += length;
  out->text[out->length] = 0;
}
typedef struct {
  char *path;
  char *text;
} LspWireCacheEntry;
typedef struct {
  LspWireCacheEntry *entries;
  size_t count, capacity;
} LspWireCache;
static void lsp_wire_cache_free(LspWireCache *cache) {
  for (size_t i = 0; i < cache->count; ++i) {
    free(cache->entries[i].path);
    free(cache->entries[i].text);
  }
  free(cache->entries);
  cache->entries = NULL;
  cache->count = cache->capacity = 0;
}
static const char *lsp_wire_source_for_uri(LspWireCache *cache, const char *uri) {
  if (!uri)
    return NULL;
  const char *path = lsp_file_path(uri);
  if (!path || !*path)
    return NULL;
  for (size_t i = 0; i < lsp_wire_count; ++i)
    if (!strcmp(path, lsp_file_path(lsp_wire_documents[i].uri)))
      return lsp_wire_documents[i].text;
  if (cache) {
    for (size_t i = 0; i < cache->count; ++i)
      if (!strcmp(path, cache->entries[i].path))
        return cache->entries[i].text;
  }
  char *text = NULL;
  FILE *file = lsp_open_regular(path);
  if (file) {
    if (!fseek(file, 0, SEEK_END)) {
      long length = ftell(file);
      if (length >= 0 && length <= 16 * 1024 * 1024 &&
          !fseek(file, 0, SEEK_SET)) {
        text = malloc((size_t)length + 1);
        if (text && fread(text, 1, (size_t)length, file) == (size_t)length)
          text[length] = 0;
        else {
          free(text);
          text = NULL;
        }
      }
    }
    fclose(file);
  }
  if (!cache) {
    free(text);
    return NULL;
  }
  if (cache->count == cache->capacity) {
    size_t ncap = cache->capacity ? cache->capacity * 2 : 16;
    LspWireCacheEntry *grown = realloc(cache->entries, ncap * sizeof(*grown));
    if (!grown) {
      free(text);
      return NULL;
    }
    cache->entries = grown;
    cache->capacity = ncap;
  }
  char *path_copy = strdup(path);
  if (!path_copy) {
    free(text);
    return NULL;
  }
  cache->entries[cache->count++] = (LspWireCacheEntry){path_copy, text};
  return text;
}
static const char *lsp_wire_source_from_json(LspWireCache *cache,
                                             const char *json_str,
                                             size_t json_len) {
  if (!json_str || json_len < 2 || json_len > 64u * 1024u * 6u)
    return NULL;
  LspWireBuffer wrapper = {0};
  lsp_wire_append(&wrapper, "{\"uri\":", 7);
  lsp_wire_append(&wrapper, json_str, json_len);
  lsp_wire_append(&wrapper, "}", 1);
  const char *text = NULL;
  if (!wrapper.failed && wrapper.text) {
    char *uri = json_string_after(wrapper.text, "\"uri\"", 64u * 1024u);
    if (uri) {
      text = lsp_wire_source_for_uri(cache, uri);
      free(uri);
    }
  }
  free(wrapper.text);
  return text;
}
static const char *lsp_wire_transform(LspWireBuffer *out, const char *input,
                                      const char *text, LspWireCursor *cursor,
                                      LspWireCache *cache, unsigned depth) {
  if (depth > 128) {
    out->failed = true;
    return input;
  }
  input = lsp_json_space(input);
  bool object = *input == '{';
  if (!object && *input != '[') {
    const char *end = lsp_json_end(input, 0);
    if (!end) {
      out->failed = true;
      return input;
    }
    lsp_wire_append(out, input, (size_t)(end - input));
    return end;
  }
  const char *p = lsp_json_space(input + 1);
  if (object && text &&
      (!strncmp(p, "\"line\"", 6) || !strncmp(p, "\"character\"", 11))) {
    size_t line, column;
    if (json_point(input, &line, &column)) {
      const char *end = lsp_json_end(input, 0);
      if (!end) {
        out->failed = true;
        return input;
      }
      char point[128];
      int n = snprintf(point, sizeof(point), "{\"line\":%zu,\"character\":%zu}",
                       line, lsp_wire_column_at(cursor, text, line, column, false));
      lsp_wire_append(out, point, (size_t)n);
      return end;
    }
  }
  LspWireCursor owned_cursor = {0};
  lsp_wire_append(out, input, 1);
  bool comma = false;
  bool has_start_line = false, has_end_line = false;
  size_t start_line = 0, end_line = 0;
  char close_char = object ? '}' : ']';
  while (*p && *p != close_char && !out->failed) {
    if (comma)
      lsp_wire_append(out, ",", 1);
    const char *key = NULL, *key_end = NULL;
    if (object) {
      key = p;
      key_end = lsp_json_end(p, 0);
      if (!key_end) {
        out->failed = true;
        return p;
      }
      lsp_wire_append(out, p, (size_t)(key_end - p));
      lsp_wire_append(out, ":", 1);
      p = lsp_json_space(key_end);
      if (*p++ != ':') {
        out->failed = true;
        return p;
      }
      p = lsp_json_space(p);
    }
    if (key && key_end - key == 5 && !memcmp(key, "\"uri\"", 5) && *p == '"') {
      const char *val_end = lsp_json_end(p, 0);
      if (!val_end) {
        out->failed = true;
        return p;
      }
      lsp_wire_append(out, p, (size_t)(val_end - p));
      const char *uri_text =
          lsp_wire_source_from_json(cache, p, (size_t)(val_end - p));
      text = uri_text;
      owned_cursor = (LspWireCursor){0};
      cursor = &owned_cursor;
      p = val_end;
    } else if (key && key_end - key == 6 && !memcmp(key, "\"from\"", 6) &&
               *p == '{') {
      const char *from_uri = lsp_json_member(p, "\"uri\"");
      const char *from_uri_end =
          from_uri && *from_uri == '"' ? lsp_json_end(from_uri, 0) : NULL;
      if (from_uri_end) {
        text = lsp_wire_source_from_json(
            cache, from_uri, (size_t)(from_uri_end - from_uri));
        owned_cursor = (LspWireCursor){0};
        cursor = &owned_cursor;
      }
      p = lsp_wire_transform(out, p, text, cursor, cache, depth + 1);
    } else if (key && key_end - key == 11 && !memcmp(key, "\"startLine\"", 11) &&
               lsp_json_size(p, &start_line)) {
      has_start_line = true;
      p = lsp_wire_transform(out, p, text, cursor, cache, depth + 1);
    } else if (key && key_end - key == 9 && !memcmp(key, "\"endLine\"", 9) &&
               lsp_json_size(p, &end_line)) {
      has_end_line = true;
      p = lsp_wire_transform(out, p, text, cursor, cache, depth + 1);
    } else if (key && text &&
               ((key_end - key == 16 && !memcmp(key, "\"startCharacter\"", 16)) ||
                (key_end - key == 14 && !memcmp(key, "\"endCharacter\"", 14)))) {
      bool is_start = key_end - key == 16;
      size_t fold_line = is_start ? start_line : end_line;
      bool have_line = is_start ? has_start_line : has_end_line;
      if (!have_line) {
        const char *line_key = is_start ? "\"startLine\"" : "\"endLine\"";
        have_line = lsp_json_size(lsp_json_member(input, line_key), &fold_line);
      }
      size_t fold_column;
      if (have_line && lsp_json_size(p, &fold_column)) {
        char number[32];
        int n = snprintf(number, sizeof(number), "%zu",
                         lsp_wire_column_at(cursor, text, fold_line, fold_column, false));
        lsp_wire_append(out, number, (size_t)n);
        p = lsp_json_end(p, 0);
      } else
        p = lsp_wire_transform(out, p, text, cursor, cache, depth + 1);
    } else if (depth == 0 && key && key_end - key == 4 &&
               !memcmp(key, "\"id\"", 4) && lsp_wire_id) {
      lsp_wire_append(out, lsp_wire_id, strlen(lsp_wire_id));
      p = lsp_json_end(p, 0);
    } else if (key && key_end - key == 6 && !memcmp(key, "\"data\"", 6) &&
               *p == '[' && text) {
      /* Semantic tokens use byte deltas internally; convert absolute positions
         before deriving wire deltas and lengths. */
      const char *q = lsp_json_space(p + 1);
      size_t row = 0, byte = 0, previous_row = 0, previous_column = 0;
      bool first = true;
      lsp_wire_append(out, "[", 1);
      while (*q && *q != ']') {
        size_t values[5];
        for (unsigned i = 0; i < 5; ++i) {
          if (!lsp_json_size(q, &values[i])) {
            out->failed = true;
            break;
          }
          q = lsp_json_end(q, 0);
          if (!q) {
            out->failed = true;
            break;
          }
          q = lsp_json_space(q);
          if (i != 4) {
            if (*q != ',') {
              out->failed = true;
              break;
            }
            q = lsp_json_space(q + 1);
          }
        }
        if (out->failed)
          break;
        row += values[0];
        byte = values[0] ? values[1] : byte + values[1];
        size_t col = lsp_wire_column_at(cursor, text, row, byte, false),
               limit = lsp_wire_column_at(cursor, text, row, byte + values[2], false);
        size_t delta_row = row >= previous_row ? row - previous_row : 0;
        size_t delta_col =
            row != previous_row
                ? col
                : (col >= previous_column ? col - previous_column : 0);
        size_t tok_len = limit >= col ? limit - col : 0;
        char token[160];
        int n = snprintf(token, sizeof(token), "%s%zu,%zu,%zu,%zu,%zu",
                         first ? "" : ",", delta_row, delta_col, tok_len,
                         values[3], values[4]);
        lsp_wire_append(out, token, (size_t)n);
        first = false;
        previous_row = row;
        previous_column = col;
        if (*q == ']')
          break;
        if (*q != ',') {
          out->failed = true;
          break;
        }
        q = lsp_json_space(q + 1);
      }
      if (*q != ']') {
        out->failed = true;
        return q;
      }
      lsp_wire_append(out, "]", 1);
      p = q + 1;
    } else if (key && key_end - key > 9 && !memcmp(key + 1, "file://", 7)) {
      const char *document_text =
          lsp_wire_source_from_json(cache, key, (size_t)(key_end - key));
      LspWireCursor document_cursor = {0};
      p = lsp_wire_transform(out, p, document_text ? document_text : text,
                             document_text ? &document_cursor : cursor,
                             cache, depth + 1);
    } else
      p = lsp_wire_transform(out, p, text, cursor, cache, depth + 1);
    if (!p || out->failed) {
      out->failed = true;
      return p ? p : input;
    }
    p = lsp_json_space(p);
    comma = true;
    if (*p == ',')
      p = lsp_json_space(p + 1);
    else
      break;
  }
  if (*p != close_char) {
    out->failed = true;
    return p;
  }
  lsp_wire_append(out, p, 1);
  return p + 1;
}
void lsp_send(const char *body) {
  DynWork *work = lsp_work_current();
  char stopped[256];
  if (work) {
    DynContext context = {.target = lsp_target_current(), .work = work};
    if (lsp_json_member(body, "\"id\"")) { work->until_poll = 0; (void)dyn_work_step(&context, 0); }
    if (work->status) {
      if (!lsp_json_member(body, "\"id\"")) return;
      snprintf(stopped, sizeof(stopped), "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"error\":{\"code\":%d,\"message\":\"%s\"}}", lsp_wire_number,
          work->status == DYN_WORK_CANCELLED ? -32800 : -32803,
          work->status == DYN_WORK_CANCELLED ? "Request cancelled" : "Analysis budget exceeded");
      body = stopped;
      lsp_response_overflow = false;
    }
  }
  LspWireBuffer out = {0};
  LspWireCursor cursor = {0};
  LspWireCache cache = {0};
  const char *failure = lsp_response_overflow ? "response exceeds server capacity" :
      !lsp_json_valid(body) ? "invalid server response JSON" : "invalid response transformation";
  if (!lsp_response_overflow && lsp_json_valid(body))
    lsp_wire_transform(&out, body, lsp_wire_text, &cursor, &cache, 0);
  else
    out.failed = true;
  if (out.failed) {
    if (out.failure) failure = out.failure;
    free(out.text);
    out = (LspWireBuffer){0};
    if (lsp_wire_number < 0) {
      lsp_wire_cache_free(&cache);
      lsp_response_overflow = false;
      return;
    }
    char error[256];
    snprintf(error, sizeof(error),
             "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"error\":{\"code\":-32603,"
             "\"message\":\"%s\"}}",
             lsp_wire_number, failure);
    lsp_response_overflow = false;
    lsp_wire_transform(&out, error, NULL, &cursor, &cache, 0);
  }
  if (out.text && !out.failed) {
    printf("Content-Length: %zu\r\n\r\n%s", out.length, out.text);
    fflush(stdout);
  }
  lsp_wire_cache_free(&cache);
  free(out.text);
  lsp_response_overflow = false;
}
#endif
