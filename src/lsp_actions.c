#define _POSIX_C_SOURCE 200809L
#include "lsp_internal.h"
extern char *realpath(const char *, char *);

typedef struct {
  const char *name;
  size_t length;
} LspImportSymbol;
static bool lsp_import_symbol_matches(const char *name, size_t length,
                                      DynDeclarationKind kind, void *context);
typedef struct { char paths[32][1024]; size_t count; } LspImportChoices;
static void lsp_find_public_import(const char *directory, const char *import_path,
                                  const char *symbol, size_t symbol_length,
                                  LspImportChoices *choices, unsigned depth);
static void lsp_missing_import(const LspDocument *document, const char *symbol,
                               size_t length, LspImportChoices *choices);
static bool lsp_default_value(LspSemantic *semantic,
                              const LspDocument *document, DynType type,
                              char *out, size_t capacity, size_t *at,
                              unsigned depth);
static bool lsp_fill_struct_fields(LspDocument *documents, size_t count,
                                   LspDocument *document, size_t line,
                                   size_t character, char *text,
                                   size_t capacity, DynPoint *edit);
static bool lsp_action_diagnostic(const char *body, const char *key,
                                  const char *value);

static bool lsp_import_symbol_matches(const char *name, size_t length,
                                      DynDeclarationKind kind, void *context) {
  (void)kind;
  LspImportSymbol *symbol = context;
  return length == symbol->length && !memcmp(name, symbol->name, length);
}

static void lsp_add_import_choice(LspImportChoices *choices, const char *path) {
  if (strlen(path) >= sizeof(choices->paths[0]) || !lsp_import_path_representable(path))
    return;
  size_t at = 0;
  while (at < choices->count && strcmp(choices->paths[at], path) < 0) ++at;
  if (at < choices->count && !strcmp(choices->paths[at], path)) return;
  if (at == 32) return;
  if (choices->count < 32) ++choices->count;
  for (size_t i = choices->count - 1; i > at; --i)
    memcpy(choices->paths[i], choices->paths[i - 1], sizeof(choices->paths[i]));
  strcpy(choices->paths[at], path);
}
static void lsp_find_public_import(const char *directory, const char *import_path,
                                  const char *symbol, size_t symbol_length,
                                  LspImportChoices *choices, unsigned depth) {
  if (depth > 16) return;
  DIR *dir = opendir(directory);
  if (!dir) return;
  struct dirent *entry;
  while ((entry = readdir(dir))) {
    if (entry->d_name[0] == '.' || !strcmp(entry->d_name, "build") ||
        !strcmp(entry->d_name, "target") ||
        !strcmp(entry->d_name, "node_modules") ||
        !strcmp(entry->d_name, "dist") ||
        !lsp_import_path_representable(entry->d_name)) continue;
    char *path = dyn_path_join(directory, entry->d_name);
    if (!path) continue;
    if (dyn_path_is_directory(path)) {
      char child[1024];
      int n = snprintf(child, sizeof(child), "%s/%s", import_path, entry->d_name);
      if (n > 0 && (size_t)n < sizeof(child))
        lsp_find_public_import(path, child, symbol, symbol_length, choices, depth + 1);
    } else {
      size_t n = strlen(path);
      LspImportSymbol wanted = {symbol, symbol_length};
      if (n >= 4 && !strcmp(path + n - 4, ".dyn") &&
          lsp_public_declarations(path, lsp_import_symbol_matches, &wanted))
        lsp_add_import_choice(choices, import_path);
    }
    free(path);
  }
  closedir(dir);
}
static size_t lsp_utf8_clip(const char *s, size_t len, size_t max_bytes) {
  if (len <= max_bytes) return len;
  size_t n = max_bytes;
  while (n > 0 && (((unsigned char)s[n] & 0xc0u) == 0x80u)) --n;
  return n;
}
static size_t lsp_use_insert_line(const char *text) {
  if (!text) return 0;
  size_t line = 0;
  const char *p = text;
  if (p[0] == '#' && p[1] == '!') {
    const char *nl = strchr(p, '\n');
    if (!nl) return 1;
    p = nl + 1;
    ++line;
  }
  while (*p) {
    const char *q = p;
    while (*q == ' ' || *q == '\t') ++q;
    if (!strncmp(q, "#file", 5) && (q[5] == '(' || q[5] == ' ' || q[5] == '\t')) {
      int depth = 0;
      bool in_str = false;
      for (; *p; ++p) {
        if (in_str) {
          if (*p == '\\' && p[1]) { ++p; continue; }
          if (*p == '"') in_str = false;
          continue;
        }
        if (*p == '"') in_str = true;
        else if (*p == '(') ++depth;
        else if (*p == ')' && depth > 0) --depth;
        else if (*p == '\n') {
          ++line;
          ++p;
          if (depth == 0) break;
        }
      }
      continue;
    }
    break;
  }
  return line;
}
static void lsp_missing_import(const LspDocument *document, const char *symbol,
                               size_t length, LspImportChoices *choices) {
  LspImportChoices raw = {0};
  for (size_t i = 0; i < LSP_LIBRARY_COUNT; ++i) {
    char *root = lsp_library_root(i);
    if (root) lsp_find_public_import(root, lsp_library_names[i], symbol, length, &raw, 0);
    free(root);
  }
  LspImport existing[LSP_MAX_IMPORTS];
  size_t existing_count = document ? lsp_imports(document, existing, LSP_MAX_IMPORTS) : 0;
  for (size_t i = 0; i < raw.count; ++i) {
    bool already = false;
    for (size_t j = 0; j < existing_count; ++j)
      if (!strcmp(existing[j].path, raw.paths[i])) { already = true; break; }
    if (!already) lsp_add_import_choice(choices, raw.paths[i]);
  }
}
static bool lsp_send_import_choices(long id, const LspImportChoices *choices,
                                    const char *uri, const char *text, const char *word, size_t length,
                                    size_t line, size_t start, size_t end) {
  /* Each bounded import path occurs twice. URI and identifier sizes are shared. */
  size_t uri_length = strlen(uri);
  if (uri_length > SIZE_MAX / 64 || length > SIZE_MAX / 128) return false;
  size_t per_item = uri_length + length * 2 + 9000;
  if (per_item > (SIZE_MAX - 128) / 32) return false;
  size_t capacity = per_item * choices->count + 128;
  char *response = malloc(capacity);
  if (!response) return false;
  size_t at = (size_t)snprintf(response, capacity,
      "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":[", id);
  size_t insert_line = lsp_use_insert_line(text);
  for (size_t i = 0; i < choices->count; ++i) {
    const char *path = choices->paths[i], *slash = strrchr(path, '/');
    const char *alias = slash ? slash + 1 : path;
    int n = snprintf(response + at, capacity - at,
      "%s{\"title\":\"Import %.*s from %s\",\"kind\":\"quickfix\","
      "\"isPreferred\":%s,\"edit\":{\"changes\":{\"%s\":["
      "{\"range\":{\"start\":{\"line\":%zu,\"character\":0},"
      "\"end\":{\"line\":%zu,\"character\":0}},\"newText\":\"use \\\"%s\\\"\\n\"},"
      "{\"range\":{\"start\":{\"line\":%zu,\"character\":%zu},"
      "\"end\":{\"line\":%zu,\"character\":%zu}},\"newText\":\"%s.%.*s\"}]}}}",
      i ? "," : "", (int)length, word, path, choices->count == 1 ? "true" : "false",
      uri, insert_line, insert_line, path, line, start, line, end, alias, (int)length, word);
    if (n < 0 || (size_t)n >= capacity - at) { free(response); return false; }
    at += (size_t)n;
  }
  snprintf(response + at, capacity - at, "]}");
  lsp_send(response); free(response); return true;
}

/* Whether two directories are the same one on disk. */
static bool lsp_same_directory(const char *a, const char *b) {
  char *x = realpath(a, NULL), *y = realpath(b, NULL);
  bool same = x && y && !strcmp(x, y);
  free(x);
  free(y);
  return same;
}

/* How `document` spells struct `index`: Name inside its own module,
   alias.Name through an import. False when the document cannot name it. */
static bool lsp_struct_spelling(LspSemantic *semantic,
                                const LspDocument *document, uint32_t index,
                                char *out, size_t capacity) {
  DynAstStruct *structure = &semantic->ast.structs[index];
  if (structure->template_of)
    structure = &semantic->ast.structs[structure->template_of - 1];
  char name[256];
  lsp_type_format(semantic, DYN_TYPE_STRUCT_BASE + index, name, sizeof(name));
  const char *path = NULL;
  unsigned line = 0, column = 0;
  dyn_source_location(&semantic->source, structure->name.start_byte, &path,
                      &line, &column);
  if (!path)
    return false;
  char *owner = lsp_directory(lsp_source_path(path)),
       *here = lsp_directory(lsp_file_path(document->uri));
  bool found = owner && here && lsp_same_directory(owner, here);
  if (found) {
    int written = snprintf(out, capacity, "%s", name);
    found = written > 0 && (size_t)written < capacity;
  }
  if (owner && !found) {
    LspImport *imports = malloc(LSP_MAX_IMPORTS * sizeof(*imports));
    size_t n = imports ? lsp_imports(document, imports, LSP_MAX_IMPORTS) : 0;
    for (size_t i = 0; i < n && !found; ++i) {
      char *target = lsp_resolve_import(document, imports[i].path);
      if (target && lsp_same_directory(target, owner)) {
        int written = snprintf(out, capacity, "%s.%s", imports[i].alias, name);
        found = written > 0 && (size_t)written < capacity;
        free(target);
        break;
      }
      free(target);
    }
    free(imports);
  }
  free(owner);
  free(here);
  return found;
}

static bool lsp_default_value(LspSemantic *semantic,
                              const LspDocument *document, DynType type,
                              char *out, size_t capacity, size_t *at,
                              unsigned depth) {
  if (depth > 16)
    return false;
  DynAstProgram *a = &semantic->ast;
#define DEFAULT_APPEND(...)                                                    \
  do {                                                                         \
    int n = snprintf(out + *at, capacity - *at, __VA_ARGS__);                  \
    if (n < 0 || (size_t)n >= capacity - *at) {                                \
      return false;                                                            \
    }                                                                          \
    *at += (size_t)n;                                                          \
  } while (0)
  if (type == DYN_TYPE_BOOL) {
    DEFAULT_APPEND("false");
  } else if (type == DYN_TYPE_STRING) {
    DEFAULT_APPEND("\"\"");
  } else if (dyn_type_is_pointer(type) || type == DYN_TYPE_RAWPTR || type == DYN_TYPE_CSTR || type == DYN_TYPE_REGION) {
    DEFAULT_APPEND("nil");
  } else if ((type >= DYN_TYPE_I8 && type <= DYN_TYPE_F64) ||
             type == DYN_TYPE_I128 || type == DYN_TYPE_U128) {
    DEFAULT_APPEND("0");
  } else if (dyn_type_is_slice(type)) {
    uint32_t index = type - DYN_TYPE_SLICE_BASE;
    if (index >= a->slice_count)
      return false;
    DynType element = a->slices[index].element;
    if (a->slices[index].is_const && element == DYN_TYPE_U8) {
      DEFAULT_APPEND("\"\"");
    } else if (element == DYN_TYPE_BOOL) {
      DEFAULT_APPEND("([false])[..0]");
    } else if (element >= DYN_TYPE_I8 && element <= DYN_TYPE_F64) {
      DEFAULT_APPEND("([#cast(%s, 0)])[..0]", dyn_type_name(element));
    } else
      return false;
  } else if (dyn_type_is_array(type)) {
    uint32_t index = type - DYN_TYPE_ARRAY_BASE;
    if (index >= a->array_count || a->arrays[index].length > 64)
      return false;
    DEFAULT_APPEND("[");
    for (uint64_t i = 0; i < a->arrays[index].length; ++i) {
      if (i) {
        DEFAULT_APPEND(", ");
      }
      if (!lsp_default_value(semantic, document, a->arrays[index].element, out, capacity,
                             at, depth + 1))
        return false;
    }
    DEFAULT_APPEND("]");
  } else if (dyn_type_is_struct(type)) {
    uint32_t index = type - DYN_TYPE_STRUCT_BASE;
    if (index >= a->struct_count)
      return false;
    /* A struct literal names its type, Type{...} not .{...}; its
       omitted fields take their defaults. */
    char name[256];
    if (!lsp_struct_spelling(semantic, document, index, name, sizeof(name)))
      return false;
    DEFAULT_APPEND("%s{}", name);
  } else if (dyn_type_is_enum(type)) {
    uint32_t index = type - DYN_TYPE_ENUM_BASE;
    if (index >= a->enum_count || !a->enums[index].variant_count)
      return false;
    DynAstVariant *variant = &a->variants[a->enums[index].variant_start];
    DEFAULT_APPEND(".%.*s",
                   (int)(variant->name.end_byte - variant->name.start_byte),
                   semantic->source.text + variant->name.start_byte);
    if (variant->payload_type != DYN_TYPE_VOID) {
      DEFAULT_APPEND("(");
      if (!lsp_default_value(semantic, document, variant->payload_type, out, capacity, at,
                             depth + 1))
        return false;
      DEFAULT_APPEND(")");
    }
  } else
    return false;
#undef DEFAULT_APPEND
  return true;
}

static bool lsp_fill_struct_fields(LspDocument *documents, size_t count,
                                   LspDocument *document, size_t line,
                                   size_t character, char *text,
                                   size_t capacity, DynPoint *edit) {
  const ExpSnapshotTree *tree = lsp_tree(document);
  if (!tree || !capacity)
    return false;
  uint32_t cursor = lsp_offset(document, line, character);
  DynNode literal = dyn_node_at(tree, cursor, cursor);
  while (!dyn_node_null(literal) && !dyn_node_is(literal, EXP_STRUCT))
    literal = dyn_node_parent(literal);
  /* A cursor just past the closing brace is outside the literal. */
  if (dyn_node_null(literal) || cursor >= dyn_node_end(literal) ||
      dyn_node_end(literal) <= dyn_node_start(literal) ||
      document->text[dyn_node_end(literal) - 1] != '}')
    return false;
  uint32_t close = dyn_node_end(literal) - 1;
  DynNode last = dyn_node_last(literal);
  bool has_members = dyn_node_is(last, EXP_MEMBER), comma = false;
  /* A separator after the last member, past whitespace and comments. */
  for (uint32_t at = has_members ? dyn_node_end(last) : close; at < close;) {
    const char *text = document->text;
    if (isspace((unsigned char)text[at])) ++at;
    else if (text[at] == '/' && text[at + 1] == '/')
      while (at < close && text[at] != '\n') ++at;
    else if (text[at] == '/' && text[at + 1] == '*') {
      at += 2;
      while (at < close && !(text[at] == '*' && text[at + 1] == '/')) ++at;
      at += 2;
    } else {
      comma = text[at] == ',';
      break;
    }
  }
  LspSemantic semantic =
      lsp_semantic_module(documents, count, document);
  uint32_t offset;
  DynPoint start = lsp_point(document, dyn_node_start(literal));
  bool ok = semantic.ok && lsp_semantic_offset(&semantic, document, start.row,
                                               start.column, &offset);
  DynType type = DYN_TYPE_ERROR;
  if (ok)
    for (size_t i = 0; i < semantic.ast.expression_count; ++i) {
      DynAstExpr *expression = &semantic.ast.expressions[i];
      if (expression->kind == DYN_EXPR_STRUCT &&
          expression->span.start_byte == offset) {
        type = expression->type;
        break;
      }
    }
  size_t at = 0;
  if (dyn_type_is_struct(type) &&
      type - DYN_TYPE_STRUCT_BASE < semantic.ast.struct_count) {
    DynAstStruct *structure =
        &semantic.ast.structs[type - DYN_TYPE_STRUCT_BASE];
    if (structure->is_union || structure->is_dyn_array || structure->is_map) {
      lsp_semantic_free(&semantic);
      return false;
    }
    for (uint32_t i = 0; i < structure->field_count; ++i) {
      DynAstField *field = &semantic.ast.fields[structure->field_start + i];
      size_t length = field->name.end_byte - field->name.start_byte;
      const char *name = semantic.source.text + field->name.start_byte;
      bool present = false;
      for (DynNode member = dyn_node_first(literal); !dyn_node_null(member);
           member = dyn_node_next(member)) {
        if (!dyn_node_is(member, EXP_MEMBER))
          continue;
        DynNode named = dyn_node_first(member);
        size_t a = dyn_node_start(named), b = dyn_node_end(named);
        if (b - a == length && !memcmp(document->text + a, name, length)) {
          present = true;
          break;
        }
      }
      if (present)
        continue;
      int n = snprintf(text + at, capacity - at,
                       "%s%.*s: ", at || (has_members && !comma) ? ", " : "",
                       (int)length, name);
      if (n < 0 || (size_t)n >= capacity - at) {
        ok = false;
        break;
      }
      at += (size_t)n;
      if (!lsp_default_value(&semantic, document, field->type, text, capacity, &at, 0)) {
        ok = false;
        break;
      }
    }
  }
  *edit = lsp_point(document, close);
  lsp_semantic_free(&semantic);
  return ok && at > 0;
}

static bool lsp_action_diagnostic(const char *body, const char *key,
                                  const char *value) {
  const char *params = lsp_json_member(body, "\"params\"");
  const char *context = params ? lsp_json_member(params, "\"context\"") : NULL;
  const char *items =
      context ? lsp_json_member(context, "\"diagnostics\"") : NULL;
  if (!items || *items != '[')
    return false;
  for (const char *item = lsp_json_space(items + 1); *item && *item != ']';) {
    char *field = json_member_string(item, key, 4096);
    bool match = field && strstr(field, value);
    free(field);
    if (match)
      return true;
    item = lsp_json_end(item, 0);
    if (!item)
      break;
    item = lsp_json_space(item);
    if (*item != ',')
      break;
    item = lsp_json_space(item + 1);
  }
  return false;
}

/* Quick fixes from the fixes published in each diagnostic's data: the
   preferred action when the fix is certain, a plain suggestion otherwise.
   Sends the response and returns true when there is at least one. */
static bool lsp_fix_actions(long id, const LspDocument *document, const char *uri, const char *body_text) {
  const char *params = lsp_json_member(body_text, "\"params\"");
  const char *context = params ? lsp_json_member(params, "\"context\"") : NULL;
  const char *items = context ? lsp_json_member(context, "\"diagnostics\"") : NULL;
  if (!items || *items != '[') return false;
  size_t capacity = 64 * 1024, at = 0, found = 0;
  char *response = malloc(capacity);
  if (!response) return false;
  at += (size_t)lsp_bounded_printf(response, capacity, "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":[", id);
  for (const char *item = lsp_json_space(items + 1); *item && *item != ']' && found < 16;) {
    const char *end = lsp_json_end(item, 0);
    if (!end) break;
    const char *data = lsp_json_member(item, "\"data\"");
    const char *fix = data ? lsp_json_member(data, "\"fix\"") : NULL;
    const char *fix_end = fix ? lsp_json_end(fix, 0) : NULL;
    size_t line = 0, character = 0, end_line = 0, end_character = 0;
    char *text = fix ? json_member_string(fix, "\"newText\"", 4096) : NULL;
    if (fix_end && text &&
        json_member_range(fix, &line, &character, &end_line, &end_character)) {
      const char *certain_value = lsp_json_member(fix, "\"certain\"");
      bool certain = certain_value && certain_value < fix_end && !strncmp(certain_value, "true", 4);
      /* Clients send UTF-16 columns; lsp_send converts byte columns back. */
      character = lsp_wire_column(document->text, line, character, true);
      end_character = lsp_wire_column(document->text, end_line, end_character, true);
      char *escaped = json_escape(text, strlen(text));
      char title[160];
      size_t shown = strlen(text);
      while (shown > 0 && (text[shown - 1] == '\n' || text[shown - 1] == '\r')) --shown;
      shown = lsp_utf8_clip(text, shown, 100);
      if (!shown) snprintf(title, sizeof(title), "%s: delete", certain ? "Fix" : "Suggestion");
      else snprintf(title, sizeof(title), "%s: write '%.*s'", certain ? "Fix" : "Suggestion",
                    (int)shown, text);
      char *escaped_title = json_escape(title, strlen(title));
      /* A second edit, such as the `use` line a moved member needs, goes in
         the same workspace edit. */
      const char *also = lsp_json_member(fix, "\"also\"");
      if (also && also >= fix_end) also = NULL;
      size_t also_line = 0, also_character = 0, also_end_line = 0, also_end_character = 0;
      char *also_text =
          also ? json_member_string(also, "\"newText\"", 4096) : NULL;
      char *escaped_also = NULL;
      char second[2048] = "";
      bool second_ok = false;
      if (also_text && json_member_range(also, &also_line, &also_character,
                                         &also_end_line, &also_end_character)) {
        also_character = lsp_wire_column(document->text, also_line, also_character, true);
        also_end_character = lsp_wire_column(document->text, also_end_line, also_end_character, true);
        escaped_also = json_escape(also_text, strlen(also_text));
        if (escaped_also) {
          int sn = snprintf(second, sizeof(second),
              ",{\"range\":{\"start\":{\"line\":%zu,\"character\":%zu},"
              "\"end\":{\"line\":%zu,\"character\":%zu}},\"newText\":\"%s\"}",
              also_line, also_character, also_end_line, also_end_character, escaped_also);
          second_ok = sn > 0 && (size_t)sn < sizeof(second);
          if (!second_ok) second[0] = 0;
        }
      }
      /* Without its second edit the fix is not the fix. */
      bool whole = !also || second_ok;
      if (escaped && escaped_title && whole)
        at += (size_t)lsp_bounded_printf(response + at, capacity - at,
            "%s{\"title\":\"%s\",\"kind\":\"quickfix\",\"isPreferred\":%s,"
            "\"edit\":{\"changes\":{\"%s\":[{\"range\":{\"start\":{\"line\":%zu,\"character\":%zu},"
            "\"end\":{\"line\":%zu,\"character\":%zu}},\"newText\":\"%s\"}%s]}}}",
            found ? "," : "", escaped_title, certain ? "true" : "false", uri,
            line, character, end_line, end_character, escaped, second);
      if (escaped && escaped_title && whole) ++found;
      free(escaped);
      free(escaped_title);
      free(also_text);
      free(escaped_also);
    }
    free(text);
    item = lsp_json_space(end);
    if (*item == ',') item = lsp_json_space(item + 1);
  }
  if (found && at + 4 < capacity) {
    lsp_bounded_printf(response + at, capacity - at, "]}");
    lsp_send(response);
  }
  free(response);
  return found && at + 4 < capacity;
}

void lsp_code_actions(long id, LspDocument *documents, size_t count,
                      LspDocument *document, const char *body_text) {
  size_t line = 0, character = 0, end_line = 0, end_character = 0;
  const char *params = lsp_json_member(body_text, "\"params\"");
  if (!params || !json_member_range(params, &line, &character, &end_line, &end_character))
    (void)json_range_positions(body_text, &line, &character, &end_line, &end_character);
  character = lsp_wire_column(document->text, line, character, true);
  bool unused = lsp_action_diagnostic(body_text, "\"code\"", "unused-use");
  bool unknown =
      lsp_action_diagnostic(body_text, "\"message\"", "unknown name") ||
      lsp_action_diagnostic(body_text, "\"message\"", "unknown function");
  const LspImport *use = NULL;
  LspImport imports[LSP_MAX_IMPORTS];
  size_t import_count = lsp_imports(document, imports, LSP_MAX_IMPORTS);
  uint32_t cursor = lsp_offset(document, line, character);
  for (size_t i = 0; i < import_count; ++i)
    if (cursor >= imports[i].start && cursor <= imports[i].end) {
      use = &imports[i];
      break;
    }
  char *uri = json_escape(document->uri, strlen(document->uri));
  if (uri && lsp_fix_actions(id, document, uri, body_text)) {
    free(uri);
    return;
  }
  char response[8192];
  const char *word = NULL;
  size_t word_length = 0;
  char fields[2048] = {0};
  LspImportChoices choices = {0};
  DynPoint insert = {0, 0};
  if (unknown && identifier_at(document->text, line, character, &word, &word_length))
    lsp_missing_import(document, word, word_length, &choices);
  bool can_import = choices.count != 0;
  bool can_fill = !(unused && use) && !can_import &&
      lsp_fill_struct_fields(documents, count, document, line, character,
                             fields, sizeof(fields), &insert);
  if (unused && use && uri) {
    /* One import of several: also remove the comma joining it to a neighbor. */
    DynPoint start = lsp_point(document, use->remove_start),
             end = lsp_point(document, use->remove_end);
    lsp_bounded_printf(
        response, sizeof(response),
        "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":[{\"title\":\"Remove "
        "unused "
        "use\",\"kind\":\"quickfix\",\"isPreferred\":true,\"edit\":{"
        "\"changes\":{\"%s\":[{\"range\":{\"start\":{\"line\":%u,\"character\":"
        "%u},\"end\":{\"line\":%u,\"character\":%u}},\"newText\":\"\"}]}}}]}",
        id, uri, start.row, start.column, end.row, end.column);
  } else if (can_import && uri) {
    const char *line_start = word;
    while (line_start > document->text && line_start[-1] != '\n')
      --line_start;
    size_t word_column = (size_t)(word - line_start);
    /* Keep byte columns here; lsp_send converts every outgoing range once. */
    if (lsp_send_import_choices(id, &choices, uri, document->text, word, word_length, line,
                                word_column, word_column + word_length)) {
      free(uri);
      return;
    }
    lsp_bounded_printf(response, sizeof(response),
                       "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":[]}", id);
  } else if (can_fill && uri) {
    char *escaped_fields = json_escape(fields, strlen(fields));
    if (escaped_fields) {
      lsp_bounded_printf(
          response, sizeof(response),
          "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":[{\"title\":\"Fill "
          "missing struct "
          "fields\",\"kind\":\"refactor.rewrite\",\"edit\":{\"changes\":{\"%"
          "s\":[{\"range\":{\"start\":{\"line\":%zu,\"character\":%zu},\"end\":"
          "{\"line\":%zu,\"character\":%zu}},\"newText\":\"%s\"}]}}}]}",
          id, uri, (size_t)insert.row, (size_t)insert.column,
          (size_t)insert.row, (size_t)insert.column, escaped_fields);
      free(escaped_fields);
    } else
      lsp_bounded_printf(response, sizeof(response),
                         "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":[]}", id);
  } else
    lsp_bounded_printf(response, sizeof(response),
                       "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":[]}", id);
  lsp_send(response);
  free(uri);
}

/* Replace only the changed lines so editors keep cursor, folds and undo
   history outside the edit; an already formatted document yields no edits. */
void lsp_format(long id, const LspDocument *document) {
  char empty[96];
  if (!document) {
    lsp_bounded_printf(empty, sizeof(empty),
                       "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":null}", id);
    lsp_send(empty);
    return;
  }
  DynSource source = {.path = document->uri,
                      .context = {.target = lsp_target_current(),
                                  .work = lsp_work_current()},
                      .text = document->text,
                      .length = strlen(document->text)};
  char *formatted = NULL;
  size_t length = 0;
  /* Match `dyn fmt`, which refuses malformed sources. */
  if (!dyn_format_syntax_ok(&source, false) ||
      !dyn_format_source(&source, &formatted, &length)) {
    lsp_bounded_printf(empty, sizeof(empty),
                       "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":null}", id);
    lsp_send(empty);
    return;
  }
  const char *text = source.text;
  size_t prefix = 0, suffix = 0;
  while (prefix < source.length && prefix < length && text[prefix] == formatted[prefix])
    ++prefix;
  if (prefix == source.length && prefix == length) {
    lsp_bounded_printf(empty, sizeof(empty),
                       "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":[]}", id);
    lsp_send(empty);
    free(formatted);
    return;
  }
  while (prefix && text[prefix - 1] != '\n')
    --prefix;
  while (suffix < source.length - prefix && suffix < length - prefix &&
         text[source.length - suffix - 1] == formatted[length - suffix - 1])
    ++suffix;
  while (suffix && !(suffix < source.length && suffix < length &&
                     text[source.length - suffix - 1] == '\n' &&
                     formatted[length - suffix - 1] == '\n'))
    --suffix;
  DynPoint start = dyn_text_advance((DynPoint){0, 0}, text, prefix);
  DynPoint end = dyn_text_advance(start, text + prefix,
                                   source.length - suffix - prefix);
  char *escaped = json_escape(formatted + prefix, length - suffix - prefix);
  size_t capacity = (escaped ? strlen(escaped) : 0) + 256;
  char *body = malloc(capacity);
  if (body && escaped) {
    lsp_bounded_printf(body, capacity,
                       "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":[{\"range\":"
                       "{\"start\":{\"line\":%u,\"character\":%u},\"end\":{"
                       "\"line\":%u,\"character\":%u}},\"newText\":\"%s\"}]}",
                       id, start.row, start.column, end.row, end.column, escaped);
    lsp_send(body);
  } else {
    lsp_send_oom(id);
  }
  free(body);
  free(escaped);
  free(formatted);
}
