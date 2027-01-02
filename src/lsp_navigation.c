#define _POSIX_C_SOURCE 200809L
#include "lsp_internal.h"
#include "dyn_location.h"
#include "builtins.h"

static void lsp_identifier_edits(const ExpSnapshotTree *tree, const LspDocument *document,
                                 const char *word, size_t word_length,
                                 const char *uri, const char *replacement,
                                 char *body, size_t capacity, size_t *at,
                                 bool *comma);
static void lsp_rename_edits(const ExpSnapshotTree *tree, const LspDocument *document,
                             const char *word, size_t word_length,
                             const char *replacement, char *body,
                             size_t capacity, size_t *at, bool *comma);
static void lsp_symbols(const LspDocument *document, const char *uri,
                        const char *query, char *body, size_t capacity,
                        size_t *at, bool *comma);
static bool lsp_foldable(unsigned kind);
static void lsp_folding_nodes(const LspDocument *document, char *body, size_t capacity,
                              size_t *at, bool *comma);
static void lsp_selection_node(const LspDocument *document, DynNode node, char *body,
                               size_t capacity, size_t *at);
static bool lsp_symbol_matches(const char *name, size_t length,
                               const char *query);
static DynSpan lsp_expr_definition(DynAstProgram *a, DynAstExpr *e);
static bool lsp_same_span(DynSpan a, DynSpan b);
static size_t lsp_semantic_origins(LspSemantic *semantic, DynSpan target,
                                   LspOrigin **origins_out, size_t max_count,
                                   bool *oom);
static bool lsp_function_origin(LspSemantic *semantic,
                                const DynLocationIndex *locations,
                                uint32_t index, LspOrigin *origin);
static size_t lsp_call_item(LspSemantic *semantic,
                            const DynLocationIndex *locations,
                            uint32_t function, const char *data, char *body,
                            size_t capacity, size_t at);
static uint32_t lsp_function_for_span(LspSemantic *semantic, DynSpan span);
static bool lsp_call_data(const char *body, uint32_t *function, char **uri);
static void lsp_function_hover(LspSemantic *semantic, uint32_t index, char *out,
                               size_t capacity);
static void lsp_struct_hover(LspSemantic *semantic, uint32_t index, char *out,
                             size_t capacity);
static void lsp_enum_hover(LspSemantic *semantic, uint32_t index, char *out,
                           size_t capacity);
static void lsp_alias_hover(LspSemantic *semantic, uint32_t index, char *out,
                            size_t capacity);
static void lsp_global_hover(LspSemantic *semantic, uint32_t index, char *out,
                             size_t capacity);

const char *lsp_builtin_hover(const char *text, size_t line, size_t character) {
  const char *row = text;
  for (size_t i = 0; i < line; ++i) {
    row = strchr(row, '\n');
    if (!row)
      return NULL;
    ++row;
  }
  const char *end = strchr(row, '\n');
  if (!end)
    end = row + strlen(row);
  if (row == end)
    return NULL;
  const char *at =
      row +
      (character < (size_t)(end - row) ? character : (size_t)(end - row) - 1);
  if (!isalnum((unsigned char)*at) && *at != '_' && *at != '#' && at > row)
    --at;
  const char *a = at, *b = at + 1;
  while (a > row &&
         (isalnum((unsigned char)a[-1]) || a[-1] == '_' || a[-1] == '#'))
    --a;
  while (b < end && (isalnum((unsigned char)*b) || *b == '_'))
    ++b;
  /* The signature, a newline and what it does (builtins.inc). */
  static char hover[512];
  size_t n = (size_t)(b - a);
  for (size_t i = 0; i < sizeof(dyn_builtins) / sizeof(dyn_builtins[0]); ++i)
    if (strlen(dyn_builtins[i].name) == n && !memcmp(a, dyn_builtins[i].name, n)) {
      snprintf(hover, sizeof(hover), "%s\n%s", dyn_builtins[i].signature, dyn_builtins[i].doc);
      return hover;
    }
  return NULL;
}

size_t lsp_active_parameter(const char *text, size_t line, size_t character) {
  if (!text)
    return 0;
  const char *cursor = text;
  for (size_t i = 0; i < line; ++i) {
    cursor = strchr(cursor, '\n');
    if (!cursor)
      return 0;
    ++cursor;
  }
  const char *line_end = strchr(cursor, '\n');
  if (!line_end)
    line_end = cursor + strlen(cursor);
  size_t line_len = (size_t)(line_end - cursor);
  cursor += character < line_len ? character : line_len;
  const char *open = NULL;
  int depth = 0;
  for (const char *p = cursor; p > text;) {
    --p;
    if (*p == ')')
      ++depth;
    else if (*p == '(') {
      if (!depth) {
        open = p;
        break;
      }
      --depth;
    }
  }
  if (!open)
    return 0;
  size_t active = 0;
  depth = 0;
  for (const char *p = open + 1; p < cursor; ++p) {
    if (*p == '(' || *p == '[' || *p == '{')
      ++depth;
    else if ((*p == ')' || *p == ']' || *p == '}') && depth)
      --depth;
    else if (*p == ',' && !depth)
      ++active;
  }
  return active;
}

bool lsp_call_identifier(const char *text, size_t line, size_t character,
                         const char **start, size_t *length) {
  if (!text)
    return false;
  const char *cursor = text;
  for (size_t i = 0; i < line; ++i) {
    cursor = strchr(cursor, '\n');
    if (!cursor)
      return false;
    ++cursor;
  }
  const char *line_end = strchr(cursor, '\n');
  if (!line_end)
    line_end = cursor + strlen(cursor);
  size_t line_len = (size_t)(line_end - cursor);
  cursor += character < line_len ? character : line_len;
  const char *open = NULL;
  int depth = 0;
  for (const char *p = cursor; p > text;) {
    --p;
    if (*p == ')')
      ++depth;
    else if (*p == '(') {
      if (!depth) {
        open = p;
        break;
      }
      --depth;
    }
  }
  if (!open)
    return false;
  const char *end = open;
  while (end > text && isspace((unsigned char)end[-1]))
    --end;
  if (end > text && end[-1] == '>') {
    const char *gt = end - 1;
    int adepth = 1;
    while (gt > text && adepth > 0) {
      --gt;
      if (*gt == '>')
        ++adepth;
      else if (*gt == '<')
        --adepth;
      else if (*gt == ';' || *gt == '{' || *gt == '}')
        break;
    }
    if (adepth == 0) {
      end = gt;
      while (end > text && isspace((unsigned char)end[-1]))
        --end;
    }
  }
  const char *begin = end;
  while (begin > text &&
         (isalnum((unsigned char)begin[-1]) || begin[-1] == '_'))
    --begin;
  if (begin == end)
    return false;
  *start = begin;
  *length = (size_t)(end - begin);
  return true;
}

static void lsp_identifier_edits(const ExpSnapshotTree *tree, const LspDocument *document,
                                 const char *word, size_t word_length,
                                 const char *uri, const char *replacement,
                                 char *body, size_t capacity, size_t *at,
                                 bool *comma) {
  DynNode root = dyn_node_root(tree);
  for (DynNode node = root; !dyn_node_null(node); node = dyn_node_preorder(node, root)) {
    if (!dyn_node_is(node, EXP_NAME) ||
        dyn_node_end(node) - dyn_node_start(node) != word_length ||
        memcmp(document->text + dyn_node_start(node), word, word_length))
      continue;
    DynPoint a = lsp_point(document, dyn_node_start(node)),
             b = lsp_point(document, dyn_node_end(node));
    *at += (size_t)lsp_bounded_printf(
        body + *at, capacity - *at,
        "%s{\"uri\":\"%s\",\"range\":{\"start\":{\"line\":%u,\"character\":%u},"
        "\"end\":{\"line\":%u,\"character\":%u}}%s%s%s}",
        *comma ? "," : "", uri, a.row, a.column, b.row, b.column,
        replacement ? ",\"newText\":\"" : "", replacement ? replacement : "",
        replacement ? "\"" : "");
    *comma = true;
  }
}

void lsp_references(long id, LspDocument *documents, size_t count,
                    const char *word, size_t word_length,
                    const char *replacement, const char *project_root) {
  size_t capacity = 1024u * 1024u, at = 0;
  char *body = malloc(capacity);
  if (!body) {
    lsp_send_oom(id);
    return;
  }
  at = (size_t)lsp_bounded_printf(
      body, capacity, "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":[", id);
  bool comma = false;
  for (size_t i = 0; i < count; ++i) {
    if (project_root) {
      char *doc_root = lsp_project_root(documents[i].uri);
      bool same = doc_root && !strcmp(doc_root, project_root);
      free(doc_root);
      if (!same)
        continue;
    }
    if (documents[i].parsed_revision != documents[i].revision)
      (void)lsp_document_parse(&documents[i]);
    if (lsp_tree(&documents[i])) {
      char *uri = json_escape(documents[i].uri, strlen(documents[i].uri));
      if (uri)
        lsp_identifier_edits(lsp_tree(&documents[i]),
                             &documents[i], word, word_length, uri, replacement,
                             body, capacity, &at, &comma);
      free(uri);
    }
  }
  DIR *dir = project_root ? opendir(project_root) : NULL;
  struct dirent *entry;
  while (dir && lsp_work_step(1) && (entry = readdir(dir))) {
    size_t n = strlen(entry->d_name);
    if (n < 4 || strcmp(entry->d_name + n - 4, ".dyn"))
      continue;
    char *path = dyn_path_join(project_root, entry->d_name);
    if (!path)
      continue;
    bool opened = false;
    for (size_t i = 0; i < count; ++i)
      if (!strcmp(lsp_file_path(documents[i].uri), path)) {
        opened = true;
        break;
      }
    if (opened) {
      free(path);
      continue;
    }
    char *source = lsp_read_source(path);
    if (!source) {
      free(path);
      continue;
    }
    size_t length = strlen(source);
    ExpSnapshot *tree = lsp_parse(source, length);
    char *uri = lsp_path_uri(path),
         *escaped = uri ? json_escape(uri, strlen(uri)) : NULL;
    LspDocument disk = {.uri = uri, .text = source, .syntax = tree};
    lsp_document_lines(&disk);
    if (tree && escaped)
      lsp_identifier_edits(exp_snapshot_tree(tree), &disk, word, word_length,
                           escaped, replacement, body, capacity, &at, &comma);
    free(disk.line_starts);
    free(escaped);
    free(uri);
    exp_snapshot_release(tree);
    free(source);
    free(path);
  }
  if (dir)
    closedir(dir);
  lsp_bounded_printf(body + at, capacity - at, "]}");
  lsp_send(body);
  free(body);
}

static void lsp_rename_edits(const ExpSnapshotTree *tree, const LspDocument *document,
                             const char *word, size_t word_length,
                             const char *replacement, char *body,
                             size_t capacity, size_t *at, bool *comma) {
  DynNode root = dyn_node_root(tree);
  for (DynNode node = root; !dyn_node_null(node); node = dyn_node_preorder(node, root)) {
    if (!dyn_node_is(node, EXP_NAME) ||
        dyn_node_end(node) - dyn_node_start(node) != word_length ||
        memcmp(document->text + dyn_node_start(node), word, word_length))
      continue;
    DynPoint a = lsp_point(document, dyn_node_start(node)),
             b = lsp_point(document, dyn_node_end(node));
    *at += (size_t)lsp_bounded_printf(
        body + *at, capacity - *at,
        "%s{\"range\":{\"start\":{\"line\":%u,\"character\":%u},\"end\":{"
        "\"line\":%u,\"character\":%u}},\"newText\":\"%s\"}",
        *comma ? "," : "", a.row, a.column, b.row, b.column, replacement);
    *comma = true;
  }
}

void lsp_rename(long id, LspDocument *documents, size_t count, const char *word,
                size_t word_length, const char *replacement,
                const char *project_root) {
  size_t capacity = 1024u * 1024u;
  char *body = malloc(capacity);
  if (!body) {
    lsp_send_oom(id);
    return;
  }
  size_t at = (size_t)lsp_bounded_printf(
      body, capacity,
      "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":{\"changes\":{", id);
  bool document_comma = false;
  for (size_t i = 0; i < count; ++i) {
    if (project_root) {
      char *doc_root = lsp_project_root(documents[i].uri);
      bool same = doc_root && !strcmp(doc_root, project_root);
      free(doc_root);
      if (!same)
        continue;
    }
    if (documents[i].parsed_revision != documents[i].revision)
      (void)lsp_document_parse(&documents[i]);
    if (lsp_tree(&documents[i])) {
      char *uri = json_escape(documents[i].uri, strlen(documents[i].uri));
      if (!uri)
        continue;
      at += (size_t)lsp_bounded_printf(body + at, capacity - at, "%s\"%s\":[",
                                       document_comma ? "," : "", uri);
      bool edit_comma = false;
      lsp_rename_edits(lsp_tree(&documents[i]), &documents[i],
                       word, word_length, replacement, body, capacity, &at,
                       &edit_comma);
      at += (size_t)lsp_bounded_printf(body + at, capacity - at, "]");
      document_comma = true;
      free(uri);
    }
  }
  DIR *dir = project_root ? opendir(project_root) : NULL;
  struct dirent *entry;
  while (dir && lsp_work_step(1) && (entry = readdir(dir))) {
    size_t n = strlen(entry->d_name);
    if (n < 4 || strcmp(entry->d_name + n - 4, ".dyn"))
      continue;
    char *path = dyn_path_join(project_root, entry->d_name);
    if (!path)
      continue;
    bool opened = false;
    for (size_t i = 0; i < count; ++i)
      if (!strcmp(lsp_file_path(documents[i].uri), path)) {
        opened = true;
        break;
      }
    if (opened) {
      free(path);
      continue;
    }
    char *source = lsp_read_source(path);
    if (!source) {
      free(path);
      continue;
    }
    size_t length = strlen(source);
    ExpSnapshot *tree = lsp_parse(source, length);
    char edits[65536];
    size_t edit_at = 0;
    bool edit_comma = false;
    LspDocument disk = {.text = source, .syntax = tree};
    lsp_document_lines(&disk);
    if (tree)
      lsp_rename_edits(exp_snapshot_tree(tree), &disk, word, word_length,
                       replacement, edits, sizeof(edits), &edit_at,
                       &edit_comma);
    free(disk.line_starts);
    if (edit_comma) {
      char *uri = lsp_path_uri(path),
           *escaped = uri ? json_escape(uri, strlen(uri)) : NULL;
      if (escaped)
        at += (size_t)lsp_bounded_printf(
            body + at, capacity - at, "%s\"%s\":[%s]",
            document_comma ? "," : "", escaped, edits),
            document_comma = true;
      free(escaped);
      free(uri);
    }
    exp_snapshot_release(tree);
    free(source);
    free(path);
  }
  if (dir)
    closedir(dir);
  lsp_bounded_printf(body + at, capacity - at, "}}}");
  lsp_send(body);
  free(body);
}

static void lsp_symbols(const LspDocument *document, const char *uri,
                        const char *query, char *body, size_t capacity,
                        size_t *at, bool *comma) {
  const ExpSnapshotTree *tree = lsp_tree(document);
  if (!tree)
    return;
  static const unsigned kinds[] = {12, 23, 10, 5, 14, 13};
  const char *text = document->text;
  char *escaped = uri ? json_escape(uri, strlen(uri)) : NULL;
  if (uri && !escaped)
    return;
  for (DynNode wrapper = dyn_node_first(dyn_node_root(tree)); !dyn_node_null(wrapper);
       wrapper = dyn_node_next(wrapper)) {
    DynDeclaration decl;
    if (!dyn_node_declaration(wrapper, &decl))
      continue;
    const char *name = text + dyn_node_start(decl.name);
    size_t length = dyn_node_end(decl.name) - dyn_node_start(decl.name);
    if (!lsp_symbol_matches(name, length, query))
      continue;
    DynPoint a = lsp_point(document, dyn_node_start(decl.name)),
             b = lsp_point(document, dyn_node_end(decl.name));
    *at += (size_t)lsp_bounded_printf(
        body + *at, capacity - *at, "%s{\"name\":\"%.*s\",\"kind\":%u,",
        *comma ? "," : "", (int)length, name, kinds[decl.kind]);
    if (uri) {
      *at += (size_t)lsp_bounded_printf(
          body + *at, capacity - *at, "\"location\":{\"uri\":\"%s\",", escaped);
    } else {
      DynPoint start = lsp_point(document, dyn_node_start(decl.node)),
               end = lsp_point(document, dyn_node_end(decl.node));
      *at += (size_t)lsp_bounded_printf(
          body + *at, capacity - *at,
          "\"range\":{\"start\":{\"line\":%u,\"character\":%u},\"end\":{"
          "\"line\":%u,\"character\":%u}},",
          start.row, start.column, end.row, end.column);
    }
    *at += (size_t)lsp_bounded_printf(
        body + *at, capacity - *at,
        "\"%s\":{\"start\":{\"line\":%u,\"character\":%u},\"end\":{\"line\":%u,"
        "\"character\":%u}}}%s",
        uri ? "range" : "selectionRange", a.row, a.column, b.row, b.column,
        uri ? "}" : "");
    *comma = true;
  }
  free(escaped);
}

void lsp_document_symbols(long id, const LspDocument *document) {
  size_t capacity = 1024u * 1024u;
  char *body = malloc(capacity);
  if (!body) {
    lsp_send_oom(id);
    return;
  }
  size_t at = (size_t)lsp_bounded_printf(
      body, capacity, "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":[", id);
  bool comma = false;
  lsp_symbols(document, NULL, NULL, body, capacity, &at, &comma);
  lsp_bounded_printf(body + at, capacity - at, "]}");
  lsp_send(body);
  free(body);
}

static bool lsp_foldable(unsigned kind) {
  return kind == SRC_FN || kind == SRC_EXTERN_FN || kind == SRC_STRUCT ||
         kind == SRC_ENUM || kind == SRC_BLOCK || kind == SRC_CASE ||
         kind == EXP_CASE || kind == SRC_DEFER || kind == SRC_ERRDEFER ||
         kind == SRC_REGION || kind == SRC_IN;
}

static void lsp_folding_nodes(const LspDocument *document, char *body, size_t capacity,
                              size_t *at, bool *comma) {
  DynNode root = dyn_node_root(lsp_tree(document));
  for (DynNode node = root; !dyn_node_null(node); node = dyn_node_preorder(node, root)) {
    if (!lsp_foldable(dyn_node_kind(node)))
      continue;
    DynPoint a = lsp_point(document, dyn_node_start(node)),
             b = lsp_point(document, dyn_node_end(node));
    if (b.row <= a.row)
      continue;
    *at += (size_t)lsp_bounded_printf(
        body + *at, capacity - *at,
        "%s{\"startLine\":%u,\"startCharacter\":%u,\"endLine\":%u,"
        "\"endCharacter\":%u,\"kind\":\"region\"}",
        *comma ? "," : "", a.row, a.column, b.row, b.column);
    *comma = true;
  }
}

void lsp_folding_ranges(long id, const LspDocument *document) {
  char body[65536];
  size_t at = (size_t)lsp_bounded_printf(
      body, sizeof(body), "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":[", id);
  bool comma = false;
  if (lsp_tree(document))
    lsp_folding_nodes(document, body, sizeof(body), &at, &comma);
  lsp_bounded_printf(body + at, sizeof(body) - at, "]}");
  lsp_send(body);
}

static void lsp_selection_node(const LspDocument *document, DynNode node, char *body,
                               size_t capacity, size_t *at) {
  DynPoint a = lsp_point(document, dyn_node_start(node)),
           b = lsp_point(document, dyn_node_end(node));
  *at += (size_t)lsp_bounded_printf(
      body + *at, capacity - *at,
      "{\"range\":{\"start\":{\"line\":%u,\"character\":%u},\"end\":{\"line\":%"
      "u,\"character\":%u}}",
      a.row, a.column, b.row, b.column);
  /* Wrappers spanning the same text add nothing to expand to. */
  DynNode parent = dyn_node_parent(node);
  while (!dyn_node_null(parent) && dyn_node_start(parent) == dyn_node_start(node) &&
         dyn_node_end(parent) == dyn_node_end(node))
    parent = dyn_node_parent(parent);
  if (!dyn_node_null(parent)) {
    *at +=
        (size_t)lsp_bounded_printf(body + *at, capacity - *at, ",\"parent\":");
    lsp_selection_node(document, parent, body, capacity, at);
  }
  *at += (size_t)lsp_bounded_printf(body + *at, capacity - *at, "}");
}

void lsp_selection_range(long id, const LspDocument *document,
                         const char *request) {
  char body[65536];
  size_t at = (size_t)lsp_bounded_printf(
      body, sizeof(body), "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":[", id);
  const char *positions = lsp_json_find(request, "\"positions\"");
  const char *position =
      positions && *positions == '[' ? lsp_json_space(positions + 1) : NULL;
  bool comma = false;
  while (position && *position != ']' && lsp_tree(document)) {
    size_t line, character;
    if (!json_point(position, &line, &character))
      break;
    character = lsp_wire_column(document->text, line, character, true);
    uint32_t cursor = lsp_offset(document, line, character);
    DynNode node = dyn_node_at(lsp_tree(document), cursor, cursor);
    if (comma)
      at += (size_t)lsp_bounded_printf(body + at, sizeof(body) - at, ",");
    if (!dyn_node_null(node))
      lsp_selection_node(document, node, body, sizeof(body), &at);
    else
      at += (size_t)lsp_bounded_printf(
          body + at, sizeof(body) - at,
          "{\"range\":{\"start\":{\"line\":%zu,\"character\":%zu},\"end\":{"
          "\"line\":%zu,\"character\":%zu}}}",
          line, character, line, character);
    comma = true;
    position = lsp_json_end(position, 0);
    if (!position)
      break;
    position = lsp_json_space(position);
    if (*position != ',')
      break;
    position = lsp_json_space(position + 1);
  }
  lsp_bounded_printf(body + at, sizeof(body) - at, "]}");
  lsp_send(body);
}

static bool lsp_name_is_import_alias(const LspDocument *document, DynNode node,
                                     const LspImport *imports, size_t import_count) {
  uint32_t start = dyn_node_start(node), end = dyn_node_end(node);
  size_t len = end - start;
  for (size_t i = 0; i < import_count; ++i)
    if (strlen(imports[i].alias) == len && !memcmp(imports[i].alias, document->text + start, len))
      return true;
  return false;
}

static void lsp_semantic_token_nodes(const LspDocument *document, char *body,
                                     size_t capacity, size_t *at, bool *comma,
                                     const uint32_t *constants, size_t constant_count) {
  LspImport imports[LSP_MAX_IMPORTS];
  size_t import_count = lsp_imports(document, imports, LSP_MAX_IMPORTS);
  unsigned previous_line = 0, previous_column = 0;
  bool first = true;
  DynNode root = dyn_node_root(lsp_tree(document));
  for (DynNode node = root; !dyn_node_null(node) && *at + 128 < capacity;
       node = dyn_node_preorder(node, root)) {
    if (!dyn_node_is(node, EXP_NAME))
      continue;
    DynNode parent = dyn_node_parent(node);
    unsigned kind = dyn_node_kind(parent);
    unsigned type = 5, modifiers = 0;
    if (kind == SRC_VARIABLE && dyn_node_is(dyn_node_parent(parent), SRC_CONST))
      modifiers = 1;
    if (kind == SRC_IMPORT || kind == SRC_USE) {
      type = 0;
    } else if (kind == SRC_FN || kind == SRC_EXTERN_FN) {
      if (dyn_node_field(parent, EXP_ROLE_NAME).id == node.id)
        type = 8;
    } else if (kind == SRC_FN_PARAM || kind == SRC_VARIADIC_PARAM) {
      type = 4;
    } else if (kind == SRC_STRUCT) {
      type = 2;
    } else if (kind == SRC_ENUM) {
      type = 3;
    } else if (kind == SRC_ALIAS || kind == EXP_TYPE_PARAMETER) {
      type = 1;
    } else if (kind == SRC_STRUCT_MEMBER ||
               (kind == EXP_MEMBER && dyn_node_first(parent).id == node.id)) {
      type = 6;
    } else if (kind == SRC_ENUM_MEMBER || kind == EXP_DOT_NAME) {
      bool is_ct = kind == EXP_DOT_NAME &&
                   dyn_node_start(node) > 0 && document->text &&
                   document->text[dyn_node_start(node) - 1] == '(';
      type = is_ct ? 5 : 7;
    } else if (kind == EXP_CALL && dyn_node_first(parent).id == node.id) {
      type = 8;
    } else if (kind == EXP_GENERIC_TYPE && dyn_node_first(parent).id == node.id) {
      DynNode gp = dyn_node_parent(parent);
      unsigned gkind = dyn_node_null(gp) ? 0 : dyn_node_kind(gp);
      if (gkind == EXP_CALL && dyn_node_first(gp).id == parent.id)
        type = 8;
      else if (gkind == EXP_STRUCT)
        type = 2;
      else
        type = 1;
    } else if (kind == EXP_STRUCT) {
      DynNode first_child = dyn_node_first(parent);
      DynNode second_child = dyn_node_null(first_child) ? first_child : dyn_node_next(first_child);
      if (first_child.id == node.id)
        type = (!dyn_node_null(second_child) && dyn_node_is(second_child, EXP_NAME)) ? 0 : 2;
      else if (!dyn_node_null(second_child) && second_child.id == node.id)
        type = 2;
    } else if (kind == EXP_FIELD) {
      if (dyn_node_first(parent).id == node.id) {
        if (lsp_name_is_import_alias(document, node, imports, import_count))
          type = 0;
      } else {
        DynNode gp = dyn_node_parent(parent);
        bool is_call = !dyn_node_null(gp) &&
            ((dyn_node_is(gp, EXP_CALL) && dyn_node_first(gp).id == parent.id) ||
             (dyn_node_is(gp, EXP_GENERIC_TYPE) && dyn_node_first(gp).id == parent.id &&
              !dyn_node_null(dyn_node_parent(gp)) && dyn_node_is(dyn_node_parent(gp), EXP_CALL) &&
              dyn_node_first(dyn_node_parent(gp)).id == gp.id));
        type = is_call ? 8 : 6;
        if (dyn_node_start(node) > 0 && document->text &&
            document->text[dyn_node_start(node) - 1] == '(')
          type = 5;
      }
    } else if (kind == EXP_FIELD_TYPE) {
      DynNode first_child = dyn_node_first(parent);
      DynNode second_child = dyn_node_null(first_child) ? first_child : dyn_node_next(first_child);
      if (first_child.id == node.id && !dyn_node_null(second_child) &&
          dyn_node_is(second_child, EXP_NAME) &&
          lsp_name_is_import_alias(document, node, imports, import_count))
        type = 0;
      else
        type = 1;
    } else if (kind == EXP_TYPE) {
      type = 1;
    }
    uint32_t byte = dyn_node_start(node);
    size_t low = 0, high = constant_count;
    while (low < high) {
      size_t mid = low + (high - low) / 2;
      if (constants[mid] < byte) low = mid + 1;
      else high = mid;
    }
    if (low < constant_count && constants[low] == byte) modifiers = 1;
    DynPoint p = lsp_point(document, byte);
    uint32_t end_byte = dyn_node_end(node);
    if (end_byte <= byte)
      continue;
    if (!first && (p.row < previous_line ||
                   (p.row == previous_line && p.column < previous_column)))
      continue;
    unsigned delta_line = first ? p.row : p.row - previous_line;
    unsigned delta_column =
        (first || delta_line) ? p.column : p.column - previous_column;
    *at += (size_t)lsp_bounded_printf(
        body + *at, capacity - *at, "%s%u,%u,%u,%u,%u", *comma ? "," : "",
        delta_line, delta_column, end_byte - byte, type, modifiers);
    *comma = true;
    first = false;
    previous_line = p.row;
    previous_column = p.column;
  }
}

static int lsp_offset_compare(const void *left, const void *right) {
  uint32_t a = *(const uint32_t *)left, b = *(const uint32_t *)right;
  return (a > b) - (a < b);
}
static uint32_t *lsp_const_offsets(LspSemantic *semantic, LspDocument *document,
                                   size_t *count) {
  *count = 0;
  if (!semantic->ok) return NULL;
  DynAstProgram *a = &semantic->ast;
  size_t capacity = a->global_count + a->local_count + a->expression_count;
  if (!capacity || capacity > SIZE_MAX / sizeof(uint32_t)) return NULL;
  uint32_t *offsets = malloc(capacity * sizeof(*offsets));
  if (!offsets) return NULL;
  size_t ends = 0;
  for (size_t i = 0; i < a->global_count; ++i)
    if (a->globals[i].is_const) offsets[ends++] = a->globals[i].name.end_byte;
  for (size_t i = 0; i < a->local_count; ++i)
    if (a->locals[i].is_const) offsets[ends++] = a->locals[i].name.end_byte;
  for (size_t i = 0; i < a->expression_count; ++i) {
    DynAstExpr *e = &a->expressions[i];
    if (e->type == DYN_TYPE_ERROR || e->type == DYN_TYPE_INFER) continue;
    if ((e->kind == DYN_EXPR_NAME && e->integer < a->local_count &&
         a->locals[e->integer].is_const) ||
        (e->kind == DYN_EXPR_GLOBAL && e->integer < a->global_count &&
         a->globals[e->integer].is_const)) offsets[ends++] = e->span.end_byte;
  }
  DynSource *source = &semantic->source;
  for (size_t i = 0; i < ends; ++i) {
    size_t byte = offsets[i], length = source->length;
    const char *path = source->path;
    const char *text = source->text;
    if (source->map_count) {
      size_t low = 0, high = source->map_count;
      while (low < high) {
        size_t mid = low + (high - low) / 2;
        if (source->maps[mid].end < byte) low = mid + 1;
        else high = mid;
      }
      if (low == source->map_count || source->maps[low].start > byte) continue;
      DynSourceMap *map = &source->maps[low];
      path = map->path; text = source->text + map->start; length = map->end - map->start;
      byte = byte - map->start;
    }
    if (!path || strcmp(lsp_source_path(path), lsp_file_path(document->uri)) ||
        !text || byte > length) continue;
    size_t end = byte;
    while (byte && (isalnum((unsigned char)text[byte - 1]) || text[byte - 1] == '_')) --byte;
    if (byte != end && byte <= UINT32_MAX) offsets[(*count)++] = (uint32_t)byte;
  }
  qsort(offsets, *count, sizeof(*offsets), lsp_offset_compare);
  return offsets;
}

void lsp_semantic_tokens(long id, LspDocument *documents, size_t count,
                         LspDocument *document) {
  LspSemantic semantic =
      lsp_semantic_module(documents, count, document);
  DynWork *work = lsp_work_current();
  if (work && work->status == DYN_WORK_CANCELLED) {
    lsp_semantic_free(&semantic);
    char response[128];
    lsp_bounded_printf(response, sizeof(response),
                       "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"error\":{\"code\":-32800,\"message\":\"request cancelled\"}}",
                       id);
    lsp_send(response);
    return;
  }
  if (!semantic.ok) {
    lsp_semantic_free(&semantic);
    semantic = lsp_semantic_build_related(documents, count, document);
  }
  size_t capacity = 1024u * 1024u, at = 0;
  char *body = malloc(capacity);
  if (!body) {
    lsp_semantic_free(&semantic);
    lsp_send_oom(id);
    return;
  }
  at = (size_t)lsp_bounded_printf(
      body, capacity, "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":{\"data\":[",
      id);
  size_t constant_count = 0;
  uint32_t *constants = lsp_const_offsets(&semantic, document, &constant_count);
  bool comma = false;
  if (lsp_tree(document))
    lsp_semantic_token_nodes(document, body, capacity, &at, &comma, constants,
                             constant_count);
  lsp_bounded_printf(body + at, capacity - at, "]}}");
  lsp_send(body);
  free(body);
  free(constants);
  lsp_semantic_free(&semantic);
}

static bool lsp_symbol_matches(const char *name, size_t length,
                               const char *query) {
  if (!query || !*query)
    return true;
  size_t q = strlen(query);
  if (q > length)
    return false;
  for (size_t i = 0; i + q <= length; ++i)
    if (!strncasecmp(name + i, query, q))
      return true;
  return false;
}

typedef struct {
  char *name;
  size_t name_length;
  unsigned kind;
  unsigned start_row, start_col, end_row, end_col;
} LspCachedSymbol;

typedef struct {
  char *path;
  char *escaped_uri;
  LspCachedSymbol *symbols;
  size_t count, capacity;
} LspWorkspaceFileSymbols;

static struct {
  char *root;
  LspWorkspaceFileSymbols *files;
  size_t file_count, file_capacity;
  bool valid;
} lsp_ws_symbol_cache;

void lsp_workspace_symbols_clear(void) {
  for (size_t i = 0; i < lsp_ws_symbol_cache.file_count; ++i) {
    LspWorkspaceFileSymbols *f = &lsp_ws_symbol_cache.files[i];
    for (size_t j = 0; j < f->count; ++j)
      free(f->symbols[j].name);
    free(f->symbols);
    free(f->path);
    free(f->escaped_uri);
  }
  free(lsp_ws_symbol_cache.files);
  free(lsp_ws_symbol_cache.root);
  memset(&lsp_ws_symbol_cache, 0, sizeof(lsp_ws_symbol_cache));
}

static bool lsp_workspace_symbol_index_file(const char *path) {
  char *text = lsp_read_source(path);
  if (!text)
    return true;
  char *uri = lsp_path_uri(path);
  char *escaped_uri = uri ? json_escape(uri, strlen(uri)) : NULL;
  free(uri);
  if (!escaped_uri) {
    free(text);
    return false;
  }
  if (lsp_ws_symbol_cache.file_count == lsp_ws_symbol_cache.file_capacity) {
    size_t next_cap = lsp_ws_symbol_cache.file_capacity
                          ? lsp_ws_symbol_cache.file_capacity * 2
                          : 32;
    LspWorkspaceFileSymbols *grown =
        realloc(lsp_ws_symbol_cache.files, next_cap * sizeof(*grown));
    if (!grown) {
      free(escaped_uri);
      free(text);
      return false;
    }
    lsp_ws_symbol_cache.files = grown;
    lsp_ws_symbol_cache.file_capacity = next_cap;
  }
  char *path_copy = strdup(path);
  if (!path_copy) {
    free(escaped_uri);
    free(text);
    return false;
  }
  LspWorkspaceFileSymbols *f =
      &lsp_ws_symbol_cache.files[lsp_ws_symbol_cache.file_count++];
  *f = (LspWorkspaceFileSymbols){.path = path_copy, .escaped_uri = escaped_uri};
  LspDocument disk = {.text = text, .syntax = lsp_parse(text, strlen(text))};
  lsp_document_lines(&disk);
  const ExpSnapshotTree *tree = lsp_tree(&disk);
  static const unsigned kinds[] = {12, 23, 10, 5, 14, 13};
  bool ok = true;
  if (tree) {
    for (DynNode wrapper = dyn_node_first(dyn_node_root(tree));
         !dyn_node_null(wrapper); wrapper = dyn_node_next(wrapper)) {
      DynDeclaration decl;
      if (!dyn_node_declaration(wrapper, &decl))
        continue;
      uint32_t start = dyn_node_start(decl.name), end = dyn_node_end(decl.name);
      if (end <= start)
        continue;
      size_t len = end - start;
      if (f->count == f->capacity) {
        size_t next_cap = f->capacity ? f->capacity * 2 : 16;
        LspCachedSymbol *grown =
            realloc(f->symbols, next_cap * sizeof(*grown));
        if (!grown) {
          ok = false;
          break;
        }
        f->symbols = grown;
        f->capacity = next_cap;
      }
      char *name = strndup(text + start, len);
      if (!name) {
        ok = false;
        break;
      }
      DynPoint a = lsp_point(&disk, start), b = lsp_point(&disk, end);
      f->symbols[f->count++] = (LspCachedSymbol){
          .name = name,
          .name_length = len,
          .kind = kinds[decl.kind],
          .start_row = a.row,
          .start_col = a.column,
          .end_row = b.row,
          .end_col = b.column};
    }
  }
  free(disk.line_starts);
  exp_snapshot_release(disk.syntax);
  free(text);
  return ok;
}

static bool lsp_workspace_symbol_index_dir(const char *directory,
                                           unsigned depth) {
  if (depth > 16)
    return true;
  DIR *dir = opendir(directory);
  if (!dir)
    return true;
  struct dirent *entry;
  bool ok = true;
  while (ok && lsp_work_step(1) && (entry = readdir(dir))) {
    if (entry->d_name[0] == '.' || !strcmp(entry->d_name, "build"))
      continue;
    char *path = dyn_path_join(directory, entry->d_name);
    if (!path)
      continue;
    if (dyn_path_is_directory(path)) {
      ok = lsp_workspace_symbol_index_dir(path, depth + 1);
      free(path);
      continue;
    }
    size_t n = strlen(path);
    if (n >= 4 && !strcmp(path + n - 4, ".dyn"))
      ok = lsp_workspace_symbol_index_file(path);
    free(path);
  }
  closedir(dir);
  return ok;
}

void lsp_workspace_symbols(long id, LspDocument *documents, size_t count,
                           const char *workspace_root, const char *query) {
  size_t capacity = 1024u * 1024u, at = 0;
  char *body = malloc(capacity);
  if (!body) {
    lsp_send_oom(id);
    return;
  }
  at = (size_t)lsp_bounded_printf(
      body, capacity, "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":[", id);
  bool comma = false;
  if (workspace_root) {
    if (!lsp_ws_symbol_cache.valid || !lsp_ws_symbol_cache.root ||
        strcmp(lsp_ws_symbol_cache.root, workspace_root)) {
      lsp_workspace_symbols_clear();
      lsp_ws_symbol_cache.root = strdup(workspace_root);
      if (lsp_ws_symbol_cache.root) {
        bool ok = lsp_workspace_symbol_index_dir(workspace_root, 0);
        DynWork *work = lsp_work_current();
        if (ok && (!work || work->status == DYN_WORK_RUNNING))
          lsp_ws_symbol_cache.valid = true;
      }
    }
    for (size_t fi = 0;
         fi < lsp_ws_symbol_cache.file_count && at + 4096 < capacity; ++fi) {
      const LspWorkspaceFileSymbols *f = &lsp_ws_symbol_cache.files[fi];
      LspDocument *open_doc = NULL;
      for (size_t i = 0; i < count; ++i)
        if (!strcmp(lsp_file_path(documents[i].uri), f->path)) {
          open_doc = &documents[i];
          break;
        }
      if (open_doc) {
        if (open_doc->parsed_revision != open_doc->revision)
          (void)lsp_document_parse(open_doc);
        lsp_symbols(open_doc, open_doc->uri, query, body, capacity, &at,
                    &comma);
      } else {
        for (size_t si = 0; si < f->count && at + 4096 < capacity; ++si) {
          const LspCachedSymbol *sym = &f->symbols[si];
          if (!lsp_symbol_matches(sym->name, sym->name_length, query))
            continue;
          at += (size_t)lsp_bounded_printf(
              body + at, capacity - at,
              "%s{\"name\":\"%.*s\",\"kind\":%u,\"location\":{\"uri\":\"%s\","
              "\"range\":{\"start\":{\"line\":%u,\"character\":%u},\"end\":{"
              "\"line\":%u,\"character\":%u}}}}",
              comma ? "," : "", (int)sym->name_length, sym->name, sym->kind,
              f->escaped_uri, sym->start_row, sym->start_col, sym->end_row,
              sym->end_col);
          comma = true;
        }
      }
    }
    if (!lsp_ws_symbol_cache.valid)
      lsp_workspace_symbols_clear();
  } else {
    for (size_t d = 0; d < count && at + 4096 < capacity; ++d) {
      if (documents[d].parsed_revision != documents[d].revision)
        (void)lsp_document_parse(&documents[d]);
      lsp_symbols(&documents[d], documents[d].uri, query, body, capacity, &at,
                  &comma);
    }
  }
  lsp_bounded_printf(body + at, capacity - at, "]}");
  lsp_send(body);
  free(body);
}

typedef struct {
  size_t start, end;
} LspByteSpan;

static size_t lsp_doc_byte_spans(const DynSource *source, const char *uri,
                                 const char *req_path, LspByteSpan *out,
                                 size_t capacity) {
  size_t n = 0;
  for (size_t i = 0; i < source->map_count; ++i) {
    const DynSourceMap *m = &source->maps[i];
    if (!m->path)
      continue;
    if ((uri && !strcmp(m->path, uri)) ||
        (req_path && !strcmp(m->path, req_path))) {
      if (n < capacity) {
        out[n].start = m->start;
        out[n].end = m->end;
      }
      ++n;
    }
  }
  return n;
}

static bool lsp_in_byte_spans(const LspByteSpan *spans, size_t count,
                              size_t byte) {
  for (size_t i = 0; i < count; ++i)
    if (byte >= spans[i].start && byte <= spans[i].end)
      return true;
  return false;
}

void lsp_inlay_hints(long id, LspDocument *documents, size_t count,
                     LspDocument *requested, size_t range_start,
                     size_t range_end) {
  LspSemantic semantic =
      lsp_semantic_module(documents, count, requested);
  bool from_project = semantic.ok;
  if (!semantic.ok) {
    lsp_semantic_free(&semantic);
    semantic = lsp_semantic_build_related(documents, count, requested);
  }
  const char *req_path = lsp_file_path(requested->uri);
  if (!requested->line_starts && requested->text)
    lsp_document_lines(requested);
  LspByteSpan doc_spans[32];
  size_t doc_span_count =
      semantic.ok && semantic.source.map_count
          ? lsp_doc_byte_spans(&semantic.source, requested->uri, req_path,
                               doc_spans, 32)
          : 0;
  bool filter_spans = semantic.ok && semantic.source.map_count > 0 &&
                      doc_span_count <= 32;
  DynLocationIndex locations = {0};
  if (semantic.ok)
    (void)dyn_location_build(&locations, &semantic.source);
  bool has_req_span = false;
  size_t req_base = 0, req_length = 0;
  if (semantic.ok && !from_project) {
    size_t base = 0;
    for (size_t i = 0; i < count; ++i) {
      size_t len = strlen(documents[i].text);
      if (&documents[i] == requested) {
        has_req_span = true;
        req_base = base;
        req_length = len;
        break;
      }
      base += len + 1;
    }
  }
  char body[65536];
  size_t at = (size_t)lsp_bounded_printf(
      body, sizeof(body), "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":[", id);
  bool comma = false;
  for (size_t i = 0; semantic.ok && i < semantic.ast.local_count; ++i) {
    DynAstLocal *local = &semantic.ast.locals[i];
    if (local->type == DYN_TYPE_ERROR || local->type == DYN_TYPE_INFER)
      continue;
    if (filter_spans &&
        !lsp_in_byte_spans(doc_spans, doc_span_count, local->name.start_byte))
      continue;
    size_t line = 0, column = 0;
    if (from_project || semantic.source.map_count > 0) {
      const char *path = NULL;
      unsigned mapped_line = 0, mapped_column = 0;
      dyn_location_get(&locations, &semantic.source, local->name.start_byte,
                       &path, &mapped_line, &mapped_column);
      if (!path || !req_path ||
          (strcmp(path, req_path) && strcmp(path, requested->uri)) ||
          !mapped_line || !mapped_column)
        continue;
      line = mapped_line - 1;
      column = mapped_column - 1;
      if (line < range_start || line > range_end)
        continue;
    } else {
      if (!has_req_span || local->name.start_byte < req_base ||
          local->name.start_byte >= req_base + req_length)
        continue;
      size_t local_offset = local->name.start_byte - req_base;
      if (requested->line_starts && local_offset <= UINT32_MAX) {
        DynPoint p = lsp_point(requested, (uint32_t)local_offset);
        line = p.row;
        column = p.column;
      } else {
        for (size_t j = 0; j < local_offset; ++j) {
          if (requested->text[j] == '\n') {
            ++line;
            column = 0;
          } else
            ++column;
        }
      }
      if (line < range_start || line > range_end)
        continue;
    }
    if (local->name.end_byte < local->name.start_byte)
      continue;
    size_t length = local->name.end_byte - local->name.start_byte;
    const char *row = NULL, *row_end = NULL;
    if (requested->line_starts && line < requested->line_count) {
      row = requested->text + requested->line_starts[line];
      if (line + 1 < requested->line_count) {
        row_end = requested->text + requested->line_starts[line + 1] - 1;
        if (row_end > row && row_end[-1] == '\r')
          --row_end;
      } else {
        row_end = row + strlen(row);
      }
    } else {
      row = requested->text;
      for (size_t r = 0; r < line && row; ++r) {
        row = strchr(row, '\n');
        if (row)
          ++row;
      }
      if (!row)
        continue;
      row_end = strchr(row, '\n');
      if (!row_end)
        row_end = row + strlen(row);
    }
    size_t row_len = (size_t)(row_end - row);
    if (column > row_len || length > row_len - column)
      continue;
    const char *after = row + column + length;
    while (after < row_end && (*after == ' ' || *after == '\t'))
      ++after;
    if (after + 2 > row_end || after[0] != ':' || after[1] != '=')
      continue;
    char type[128];
    lsp_type_format(&semantic, local->type, type,
                    sizeof(type));
    at += (size_t)lsp_bounded_printf(
        body + at, sizeof(body) - at,
        "%s{\"position\":{\"line\":%zu,\"character\":%zu},\"label\":\": "
        "%s\",\"kind\":1,\"paddingLeft\":true}",
        comma ? "," : "", line, column + length, type);
    comma = true;
    if (at + 512 >= sizeof(body))
      break;
  }
  for (size_t i = 0; semantic.ok && i < semantic.ast.expression_count &&
                     at + 512 < sizeof(body);
       ++i) {
    DynAstExpr *call = &semantic.ast.expressions[i];
    if (call->kind != DYN_EXPR_CALL ||
        call->integer >= semantic.ast.function_count)
      continue;
    if (filter_spans &&
        !lsp_in_byte_spans(doc_spans, doc_span_count, call->span.start_byte))
      continue;
    DynAstFn *callee = &semantic.ast.functions[call->integer];
    const char *cname = semantic.source.text + callee->name.start_byte;
    size_t clen = callee->name.end_byte - callee->name.start_byte;
    if ((clen >= 11 && !memcmp(cname, "dyn_region_", 11)) ||
        (clen >= 12 && !memcmp(cname, "dyn_builtin_", 12)))
      continue;
    uint32_t arguments = call->item_count < callee->param_count
                             ? call->item_count
                             : callee->param_count;
    for (uint32_t j = 0; j < arguments && at + 512 < sizeof(body); ++j) {
      DynAstItem *item = &semantic.ast.items[call->item_start + j];
      if (item->expression >= semantic.ast.expression_count)
        continue;
      DynAstExpr *argument = &semantic.ast.expressions[item->expression];
      while (argument->kind == DYN_EXPR_CONVERT &&
             argument->left < semantic.ast.expression_count)
        argument = &semantic.ast.expressions[argument->left];
      /* Synthesized lowering calls (region enter/leave, #push, etc.)
         reuse the enclosing statement span, so their argument start_byte is
         never strictly past the call start_byte. */
      if (argument->span.start_byte <= call->span.start_byte)
        continue;
      if (filter_spans &&
          !lsp_in_byte_spans(doc_spans, doc_span_count,
                             argument->span.start_byte))
        continue;
      DynAstParam *parameter = &semantic.ast.params[callee->param_start + j];
      const char *path = NULL;
      unsigned line = 0, column = 0;
      dyn_location_get(&locations, &semantic.source, argument->span.start_byte,
                       &path, &line, &column);
      size_t zero_line = line ? line - 1 : 0;
      if (!path ||
          (strcmp(path, requested->uri) &&
           strcmp(path, req_path)) ||
          zero_line < range_start || zero_line > range_end)
        continue;
      size_t length = parameter->name.end_byte - parameter->name.start_byte;
      if (!length)
        continue;
      at += (size_t)lsp_bounded_printf(
          body + at, sizeof(body) - at,
          "%s{\"position\":{\"line\":%zu,\"character\":%u},\"label\":\"%.*s:\","
          "\"kind\":2,\"paddingRight\":true}",
          comma ? "," : "", zero_line, column ? column - 1 : 0, (int)length,
          semantic.source.text + parameter->name.start_byte);
      comma = true;
    }
  }
  lsp_bounded_printf(body + at, sizeof(body) - at, "]}");
  lsp_send(body);
  dyn_location_free(&locations);
  lsp_semantic_free(&semantic);
}

static DynSpan lsp_expr_definition(DynAstProgram *a, DynAstExpr *e) {
  if (e->type == DYN_TYPE_ERROR || e->type == DYN_TYPE_INFER)
    return (DynSpan){0};
  bool global;
  uint32_t target;
  if (dyn_ast_expansion(a, (size_t)(e - a->expressions), &global, &target))
    return global ? (target < a->global_count ? a->globals[target].name : (DynSpan){0})
                  : (target < a->local_count ? a->locals[target].name : (DynSpan){0});
  if (e->kind == DYN_EXPR_NAME && e->integer < a->local_count)
    return a->locals[e->integer].name;
  if (e->kind == DYN_EXPR_GLOBAL && e->integer < a->global_count)
    return a->globals[e->integer].name;
  if (e->kind == DYN_EXPR_FUNCTION && e->integer < a->function_count)
    return a->functions[e->integer].is_anon ? (DynSpan){0} : a->functions[e->integer].name;
  if (e->kind == DYN_EXPR_CALL && e->integer < a->function_count)
    return a->functions[e->integer].name;
  if (e->kind == DYN_EXPR_ENUM && e->integer < a->variant_count)
    return a->variants[e->integer].name;
  if (e->kind == DYN_EXPR_FIELD && e->left < a->expression_count) {
    DynType base = a->expressions[e->left].type;
    if (dyn_type_is_pointer(base)) {
      uint32_t p = base - DYN_TYPE_POINTER_BASE;
      if (p < a->pointer_count)
        base = a->pointers[p].pointee;
    }
    if (dyn_type_is_struct(base) &&
        base - DYN_TYPE_STRUCT_BASE < a->struct_count) {
      DynAstStruct *s = &a->structs[base - DYN_TYPE_STRUCT_BASE];
      if (e->integer < s->field_count)
        return a->fields[s->field_start + (uint32_t)e->integer].name;
    }
  }
  return (DynSpan){0};
}

static bool lsp_same_span(DynSpan a, DynSpan b) {
  return a.start_byte == b.start_byte && a.end_byte == b.end_byte;
}

bool lsp_valid_identifier(const char *name) {
  if (!name || !(*name == '_' || isalpha((unsigned char)*name)))
    return false;
  for (++name; *name; ++name)
    if (!(*name == '_' || isalnum((unsigned char)*name)))
      return false;
  return true;
}

static bool lsp_origin_identifier_indexed(const DynLocationIndex *loc,
                                          const DynSource *source, DynSpan span,
                                          LspOrigin *origin) {
  const char *path;
  unsigned line, column;
  if (loc)
    dyn_location_get(loc, source, span.end_byte, &path, &line, &column);
  else
    dyn_source_location(source, span.end_byte, &path, &line, &column);
  if (!path || !line || !column)
    return false;
  const char *text = source->text;
  size_t length = source->length;
  size_t mi = dyn_source_map_index(source, span.end_byte);
  if (mi != SIZE_MAX) {
    text = source->text + source->maps[mi].start;
    length = source->maps[mi].end - source->maps[mi].start;
  }
  if (!text)
    return false;
  const char *text_end = text + length;
  const char *row = NULL;
  const char *row_end = NULL;
  size_t fi = mi != SIZE_MAX ? mi + 1 : 0;
  if (loc && fi < loc->count && line <= loc->files[fi].count) {
    const DynLocationFile *file = &loc->files[fi];
    row = file->text + file->lines[line - 1];
    row_end = line < file->count ? file->text + file->lines[line] - 1 : text_end;
  } else {
    row = text;
    for (unsigned i = 1; row && i < line; ++i) {
      const char *nl = memchr(row, '\n', (size_t)(text_end - row));
      row = nl ? nl + 1 : NULL;
    }
    if (!row)
      return false;
    row_end = memchr(row, '\n', (size_t)(text_end - row));
    if (!row_end)
      row_end = text_end;
  }
  if ((size_t)(column - 1) > (size_t)(row_end - row))
    return false;
  const char *end = row + (column - 1), *start = end;
  while (start > row && (isalnum((unsigned char)start[-1]) || start[-1] == '_'))
    --start;
  if (start == end)
    return false;
  char *owned = !strncmp(path, "file://", 7) ? NULL : lsp_path_uri(path);
  const char *uri = owned ? owned : path;
  bool valid = strlen(uri) < sizeof(origin->uri);
  if (valid) {
    strcpy(origin->uri, uri);
    origin->line = line - 1;
    origin->column = (size_t)(start - row);
    origin->length = (size_t)(end - start);
  }
  free(owned);
  return valid;
}

bool lsp_origin_identifier(const DynSource *source, DynSpan span,
                           LspOrigin *origin) {
  return lsp_origin_identifier_indexed(NULL, source, span, origin);
}

static bool lsp_target_is_type_decl(const DynAstProgram *a, DynSpan target) {
  for (size_t i = 0; i < a->struct_count; ++i)
    if (lsp_same_span(a->structs[i].name, target))
      return true;
  for (size_t i = 0; i < a->enum_count; ++i)
    if (lsp_same_span(a->enums[i].name, target))
      return true;
  for (size_t i = 0; i < a->alias_count; ++i)
    if (lsp_same_span(a->aliases[i].name, target))
      return true;
  return false;
}

static size_t lsp_semantic_origins(LspSemantic *semantic, DynSpan target,
                                   LspOrigin **origins_out, size_t max_count,
                                   bool *oom) {
  *origins_out = NULL;
  if (oom) *oom = false;
  DynSpan spans[4096];
  size_t span_count = 0, count = 0, capacity = 0;
  LspOrigin *origins = NULL;
  spans[span_count++] = target;
  for (size_t i = 0; i < semantic->ast.expression_count && span_count < 4096;
       ++i) {
    DynAstExpr *e = &semantic->ast.expressions[i];
    if (lsp_same_span(lsp_expr_definition(&semantic->ast, e), target) &&
        !lsp_same_span(e->span, target))
      spans[span_count++] = e->span;
    if (e->kind == DYN_EXPR_STRUCT && dyn_type_is_struct(e->type) &&
        e->type - DYN_TYPE_STRUCT_BASE < semantic->ast.struct_count) {
      DynAstStruct *s = &semantic->ast.structs[e->type - DYN_TYPE_STRUCT_BASE];
      if (s->template_of && s->template_of - 1 < semantic->ast.struct_count)
        s = &semantic->ast.structs[s->template_of - 1];
      for (uint32_t k = 0; k < e->item_count && span_count < 4096; ++k) {
        DynAstItem *it = &semantic->ast.items[e->item_start + k];
        if (it->name.end_byte <= it->name.start_byte)
          continue;
        size_t flen = it->name.end_byte - it->name.start_byte;
        for (uint32_t f = 0; f < s->field_count; ++f) {
          DynSpan fn = semantic->ast.fields[s->field_start + f].name;
          if (lsp_same_span(fn, target) &&
              fn.end_byte - fn.start_byte == flen &&
              !memcmp(semantic->source.text + fn.start_byte,
                      semantic->source.text + it->name.start_byte, flen) &&
              !lsp_same_span(it->name, target)) {
            spans[span_count++] = it->name;
            break;
          }
        }
      }
    }
  }
  /* Struct/enum/type-alias names appear in type annotations, struct literals,
     and enum paths, which aren't lowered into separate name expressions. */
  if (lsp_target_is_type_decl(&semantic->ast, target) &&
      target.end_byte > target.start_byte &&
      target.end_byte <= semantic->source.length) {
    const char *tname = semantic->source.text + target.start_byte;
    size_t tlen = target.end_byte - target.start_byte;
    size_t prefix = dyn_module_prefix_length(tname, tlen);
    tname += prefix;
    tlen -= prefix;
    for (size_t m = 0; m < semantic->source.map_count && span_count < 4096; ++m) {
      const char *mpath = semantic->source.maps[m].path;
      if (!mpath || mpath[0] == '<')
        continue;
      size_t mplen = strlen(mpath);
      if (mplen >= 5 && !strcmp(mpath + mplen - 5, ".dyni"))
        continue;
      size_t mstart = semantic->source.maps[m].start;
      size_t mend = semantic->source.maps[m].end;
      if (mend <= mstart || mend > semantic->source.length)
        continue;
      ExpSnapshot *snap = lsp_parse(semantic->source.text + mstart, mend - mstart);
      if (!snap)
        continue;
      const ExpSnapshotTree *tree = exp_snapshot_tree(snap);
      DynNode root = dyn_node_root(tree);
      for (DynNode n = root; !dyn_node_null(n) && span_count < 4096;
           n = dyn_node_preorder(n, root)) {
        if (!dyn_node_is(n, EXP_NAME))
          continue;
        uint32_t ns = dyn_node_start(n), ne = dyn_node_end(n);
        if (ne - ns != tlen ||
            memcmp(semantic->source.text + mstart + ns, tname, tlen))
          continue;
        DynNode parent = dyn_node_parent(n);
        if (!dyn_node_null(parent)) {
          unsigned pk = dyn_node_kind(parent);
          if ((pk == SRC_VARIABLE || pk == SRC_STRUCT_MEMBER ||
               pk == EXP_MEMBER || pk == SRC_FN_PARAM || pk == SRC_FN) &&
              dyn_node_first(parent).id == n.id)
            continue;
          if (pk == EXP_FIELD && dyn_node_first(parent).id != n.id) {
            /* `mod.MyType` is valid, but `val.MyType` on an expression isn't a type
               unless it's a qualified struct/enum/type; allow only if parent is
               inside a type or struct or enum-style capitalized qualifier. */
            DynNode gp = dyn_node_parent(parent);
            if (!dyn_node_null(gp) && !dyn_node_is(gp, EXP_FIELD_TYPE) &&
                !dyn_node_is(gp, EXP_STRUCT) && !dyn_node_is(gp, EXP_FIELD))
              continue;
          }
        }
        DynSpan found = {(uint32_t)(mstart + ns), (uint32_t)(mstart + ne)};
        if (!lsp_same_span(found, target))
          spans[span_count++] = found;
      }
      exp_snapshot_release(snap);
    }
  }
  DynLocationIndex locations = {0};
  if (span_count > 1)
    (void)dyn_location_build(&locations, &semantic->source);
  const DynLocationIndex *loc_ptr = locations.files ? &locations : NULL;
  for (size_t i = 0; i < span_count && count < max_count; ++i) {
    LspOrigin candidate;
    if (!lsp_origin_identifier_indexed(loc_ptr, &semantic->source, spans[i],
                                       &candidate))
      continue;
    bool duplicate = false;
    for (size_t j = 0; j < count; ++j)
      if (candidate.line == origins[j].line &&
          candidate.column == origins[j].column &&
          !strcmp(candidate.uri, origins[j].uri)) {
        duplicate = true;
        break;
      }
    if (!duplicate) {
      if (count == capacity) {
        size_t next_cap = capacity ? capacity * 2 : 16;
        if (next_cap > max_count) next_cap = max_count;
        LspOrigin *grown = realloc(origins, next_cap * sizeof(*grown));
        if (!grown) {
          free(origins);
          dyn_location_free(&locations);
          if (oom) *oom = true;
          return 0;
        }
        origins = grown;
        capacity = next_cap;
      }
      origins[count++] = candidate;
    }
  }
  dyn_location_free(&locations);
  *origins_out = origins;
  return count;
}

static void lsp_navigation_allocation_error(long id) {
  char response[160];
  lsp_bounded_printf(response, sizeof(response),
      "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"error\":{\"code\":-32603,"
      "\"message\":\"navigation allocation failed\"}}", id);
  lsp_send(response);
}

void lsp_document_highlight(long id, LspDocument *documents, size_t count,
                            LspDocument *document, size_t line,
                            size_t character) {
  LspSemantic semantic =
      lsp_semantic_module(documents, count, document);
  if (!semantic.ok) {
    lsp_semantic_free(&semantic);
    semantic = lsp_semantic_build_related(documents, count, document);
  }
  uint32_t offset;
  DynSpan target = {0};
  char hover[8];
  char body[65536];
  size_t at = (size_t)lsp_bounded_printf(
      body, sizeof(body), "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":[", id);
  bool comma = false;
  if (semantic.ok &&
      lsp_semantic_offset(&semantic, document, line, character, &offset) &&
      lsp_typed_symbol(&semantic, offset, hover, sizeof(hover), &target) &&
      target.end_byte > target.start_byte) {
    LspOrigin *origins = NULL;
    bool oom = false;
    size_t found = lsp_semantic_origins(&semantic, target, &origins, 4096, &oom);
    if (oom) {
      lsp_navigation_allocation_error(id);
      lsp_semantic_free(&semantic);
      return;
    }
    for (size_t i = 0; i < found; ++i) {
      LspOrigin *origin = &origins[i];
      if (strcmp(lsp_file_path(origin->uri), lsp_file_path(document->uri)))
        continue;
      at += (size_t)lsp_bounded_printf(
          body + at, sizeof(body) - at,
          "%s{\"range\":{\"start\":{\"line\":%zu,\"character\":%zu},\"end\":{"
          "\"line\":%zu,\"character\":%zu}},\"kind\":2}",
          comma ? "," : "", origin->line, origin->column, origin->line,
          origin->column + origin->length);
      comma = true;
    }
    free(origins);
  }
  lsp_bounded_printf(body + at, sizeof(body) - at, "]}");
  lsp_send(body);
  lsp_semantic_free(&semantic);
}

void lsp_semantic_references(long id, LspSemantic *semantic,
                             LspDocument *documents, size_t count,
                             DynSpan target) {
  (void)documents;
  (void)count;
  size_t capacity = 1024u * 1024u, at = 0;
  char *body = malloc(capacity);
  if (!body) {
    lsp_send_oom(id);
    return;
  }
  at = (size_t)lsp_bounded_printf(
      body, capacity, "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":[", id);
  bool comma = false;
  LspOrigin *origins = NULL;
  bool oom = false;
  size_t origin_count =
      lsp_semantic_origins(semantic, target, &origins, 4096, &oom);
  if (oom) {
    lsp_navigation_allocation_error(id);
    free(body);
    return;
  }
  for (size_t i = 0; i < origin_count; ++i) {
    char *uri = json_escape(origins[i].uri, strlen(origins[i].uri));
    if (uri) {
      at += (size_t)lsp_bounded_printf(
          body + at, capacity - at,
          "%s{\"uri\":\"%s\",\"range\":{\"start\":{\"line\":%zu,\"character\":%"
          "zu},\"end\":{\"line\":%zu,\"character\":%zu}}}",
          comma ? "," : "", uri, origins[i].line, origins[i].column,
          origins[i].line, origins[i].column + origins[i].length);
      comma = true;
    }
    free(uri);
  }
  lsp_bounded_printf(body + at, capacity - at, "]}");
  lsp_send(body);
  free(origins);
  free(body);
}

void lsp_semantic_rename(long id, LspSemantic *semantic, LspDocument *documents,
                         size_t count, DynSpan target,
                         const char *replacement) {
  (void)documents;
  (void)count;
  size_t capacity = 1024u * 1024u, at = 0;
  char *body = malloc(capacity);
  if (!body) {
    lsp_send_oom(id);
    return;
  }
  at = (size_t)lsp_bounded_printf(
      body, capacity,
      "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":{\"changes\":{", id);
  LspOrigin *origins = NULL;
  bool oom = false;
  size_t origin_count =
      lsp_semantic_origins(semantic, target, &origins, 4096, &oom);
  if (oom) {
    lsp_navigation_allocation_error(id);
    free(body);
    return;
  }
  bool document_comma = false;
  for (size_t d = 0; d < origin_count; ++d) {
    bool seen = false;
    for (size_t p = 0; p < d; ++p)
      if (!strcmp(origins[p].uri, origins[d].uri)) {
        seen = true;
        break;
      }
    if (seen)
      continue;
    char *uri = json_escape(origins[d].uri, strlen(origins[d].uri));
    if (!uri)
      continue;
    at += (size_t)lsp_bounded_printf(body + at, capacity - at, "%s\"%s\":[",
                                     document_comma ? "," : "", uri);
    bool edit_comma = false;
    for (size_t i = 0; i < origin_count; ++i)
      if (!strcmp(origins[i].uri, origins[d].uri)) {
        at += (size_t)lsp_bounded_printf(
            body + at, capacity - at,
            "%s{\"range\":{\"start\":{\"line\":%zu,\"character\":%zu},\"end\":{"
            "\"line\":%zu,\"character\":%zu}},\"newText\":\"%s\"}",
            edit_comma ? "," : "", origins[i].line, origins[i].column,
            origins[i].line, origins[i].column + origins[i].length,
            replacement);
        edit_comma = true;
      }
    at += (size_t)lsp_bounded_printf(body + at, capacity - at, "]");
    document_comma = true;
    free(uri);
  }
  lsp_bounded_printf(body + at, capacity - at, "}}}");
  lsp_send(body);
  free(origins);
  free(body);
}

static bool lsp_function_origin(LspSemantic *semantic,
                                const DynLocationIndex *locations,
                                uint32_t index, LspOrigin *origin) {
  return index < semantic->ast.function_count &&
         lsp_origin_identifier_indexed(locations, &semantic->source,
                                       semantic->ast.functions[index].name,
                                       origin);
}

static size_t lsp_call_item(LspSemantic *semantic,
                            const DynLocationIndex *locations,
                            uint32_t function, const char *data, char *body,
                            size_t capacity, size_t at) {
  LspOrigin origin;
  if (!lsp_function_origin(semantic, locations, function, &origin))
    return at;
  DynAstFn *fn = &semantic->ast.functions[function];
  char *name = json_escape(semantic->source.text + fn->name.end_byte -
                               origin.length,
                           origin.length),
       *uri = json_escape(origin.uri, strlen(origin.uri)),
       *escaped_data = data ? json_escape(data, strlen(data)) : NULL;
  if (name && uri)
    at += (size_t)lsp_bounded_printf(
        body + at, capacity - at,
        "{\"name\":\"%s\",\"kind\":12,\"uri\":\"%s\",\"range\":{\"start\":{"
        "\"line\":%zu,\"character\":%zu},\"end\":{\"line\":%zu,\"character\":%"
        "zu}},\"selectionRange\":{\"start\":{\"line\":%zu,\"character\":%zu},"
        "\"end\":{\"line\":%zu,\"character\":%zu}}%s%s%s}",
        name, uri, origin.line, origin.column, origin.line,
        origin.column + origin.length, origin.line, origin.column, origin.line,
        origin.column + origin.length, escaped_data ? ",\"data\":\"" : "",
        escaped_data ? escaped_data : "", escaped_data ? "\"" : "");
  free(name);
  free(uri);
  free(escaped_data);
  return at;
}

static uint32_t lsp_function_for_span(LspSemantic *semantic, DynSpan span) {
  for (uint32_t i = 0; i < semantic->ast.function_count; ++i)
    if (lsp_same_span(semantic->ast.functions[i].name, span))
      return i;
  return UINT32_MAX;
}

void lsp_prepare_call_hierarchy(long id, LspDocument *documents, size_t count,
                                LspDocument *requested, size_t line,
                                size_t character) {
  LspSemantic semantic =
      lsp_semantic_project(documents, count, requested, requested->text);
  if (!semantic.ok) {
    lsp_semantic_free(&semantic);
    semantic = lsp_semantic_build_related(documents, count, requested);
  }
  uint32_t offset = 0;
  DynSpan definition = {0};
  char hover[8];
  uint32_t function = UINT32_MAX;
  bool found =
      semantic.ok &&
      lsp_semantic_offset(&semantic, requested, line, character, &offset) &&
      lsp_typed_symbol(&semantic, offset, hover, sizeof(hover), &definition) &&
      (function = lsp_function_for_span(&semantic, definition)) != UINT32_MAX;
  size_t uri_len = strlen(requested->uri);
  size_t data_cap = uri_len + 32;
  size_t body_cap = uri_len * 6 + 4096;
  char *body = malloc(body_cap);
  char *data = found ? malloc(data_cap) : NULL;
  if (!body || (found && !data)) {
    free(data);
    free(body);
    lsp_semantic_free(&semantic);
    lsp_send_oom(id);
    return;
  }
  size_t at = (size_t)lsp_bounded_printf(
      body, body_cap, "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":", id);
  if (found) {
    snprintf(data, data_cap, "%u|%s", function, requested->uri);
    at += (size_t)lsp_bounded_printf(body + at, body_cap - at, "[");
    at = lsp_call_item(&semantic, NULL, function, data, body, body_cap, at);
    at += (size_t)lsp_bounded_printf(body + at, body_cap - at, "]");
  } else
    at += (size_t)lsp_bounded_printf(body + at, body_cap - at, "null");
  lsp_bounded_printf(body + at, body_cap - at, "}");
  lsp_send(body);
  free(data);
  free(body);
  lsp_semantic_free(&semantic);
}

static bool lsp_call_data(const char *body, uint32_t *function, char **uri) {
  char *data = json_string_after(body, "\"data\"", 64u * 1024u);
  if (!data)
    return false;
  char *bar = strchr(data, '|');
  if (!bar) {
    free(data);
    return false;
  }
  *bar = 0;
  *function = (uint32_t)strtoul(data, NULL, 10);
  *uri = strdup(bar + 1);
  free(data);
  return *uri != NULL;
}

void lsp_call_hierarchy(long id, LspDocument *documents, size_t count,
                        const char *request, bool incoming) {
  uint32_t target = UINT32_MAX;
  char *source_uri = NULL;
  LspDocument *requested = NULL;
  bool parsed = lsp_call_data(request, &target, &source_uri);
  if (parsed)
    requested = lsp_document(documents, count, source_uri);
  LspSemantic semantic =
      requested
          ? lsp_semantic_project(documents, count, requested, requested->text)
          : (LspSemantic){0};
  if (requested && !semantic.ok) {
    lsp_semantic_free(&semantic);
    semantic = lsp_semantic_build_related(documents, count, requested);
  }
  size_t capacity = 1024u * 1024u, at = 0;
  char *body = malloc(capacity);
  size_t data_cap = source_uri ? strlen(source_uri) + 32 : 32;
  char *data = malloc(data_cap);
  if (!body || !data) {
    free(data);
    free(body);
    free(source_uri);
    lsp_semantic_free(&semantic);
    lsp_send_oom(id);
    return;
  }
  at = (size_t)lsp_bounded_printf(
      body, capacity, "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":[", id);
  bool comma = false;
  if (semantic.ok && target < semantic.ast.function_count) {
    DynLocationIndex locations = {0};
    (void)dyn_location_build(&locations, &semantic.source);
    const DynLocationIndex *loc_ptr = locations.files ? &locations : NULL;
    for (uint32_t i = 0; i < semantic.ast.expression_count; ++i) {
      DynAstExpr *call = &semantic.ast.expressions[i];
      if (call->kind != DYN_EXPR_CALL ||
          call->integer >= semantic.ast.function_count)
        continue;
      uint32_t item_function = incoming ? UINT32_MAX : (uint32_t)call->integer;
      if (incoming) {
        if (call->integer != target &&
            !lsp_same_span(semantic.ast.functions[call->integer].name,
                           semantic.ast.functions[target].name))
          continue;
        for (uint32_t f = 0; f < semantic.ast.function_count; ++f)
          if (!semantic.ast.functions[f].is_anon &&
              call->span.start_byte >=
                  semantic.ast.functions[f].span.start_byte &&
              call->span.end_byte <= semantic.ast.functions[f].span.end_byte) {
            item_function = f;
            break;
          }
      } else if (!(call->span.start_byte >=
                       semantic.ast.functions[target].span.start_byte &&
                   call->span.end_byte <=
                       semantic.ast.functions[target].span.end_byte))
        continue;
      if (item_function == UINT32_MAX)
        continue;
      const char *path = NULL;
      unsigned line = 0, column = 0;
      dyn_location_get(&locations, &semantic.source, call->span.start_byte,
                       &path, &line, &column);
      if (!path)
        continue;
      const char *end_path = NULL;
      unsigned end_line = 0, end_column = 0;
      dyn_location_get(&locations, &semantic.source, call->span.end_byte,
                       &end_path, &end_line, &end_column);
      unsigned start_l = line ? line - 1 : 0;
      unsigned start_c = column ? column - 1 : 0;
      unsigned end_l = start_l, end_c = start_c;
      if (end_path && !strcmp(end_path, path) && end_line) {
        end_l = end_line - 1;
        end_c = end_column ? end_column - 1 : 0;
        if (end_l < start_l || (end_l == start_l && end_c < start_c)) {
          end_l = start_l;
          end_c = start_c;
        }
      } else if (call->span.end_byte >= call->span.start_byte) {
        end_c = start_c + (call->span.end_byte - call->span.start_byte);
      }
      snprintf(data, data_cap, "%u|%s", item_function, source_uri);
      char item_buf[2048];
      size_t item_len = lsp_call_item(&semantic, loc_ptr, item_function, data,
                                      item_buf, sizeof(item_buf), 0);
      if (!item_len)
        continue;
      at += (size_t)lsp_bounded_printf(
          body + at, capacity - at,
          "%s{\"%s\":%s,\"fromRanges\":[{\"start\":{\"line\":%u,\"character\":"
          "%u},\"end\":{\"line\":%u,\"character\":%u}}]}",
          comma ? "," : "", incoming ? "from" : "to", item_buf, start_l,
          start_c, end_l, end_c);
      comma = true;
    }
    dyn_location_free(&locations);
  }
  lsp_bounded_printf(body + at, capacity - at, "]}");
  lsp_send(body);
  free(data);
  free(body);
  free(source_uri);
  lsp_semantic_free(&semantic);
}

void lsp_type_format(LspSemantic *semantic, DynType type, char *out,
                     size_t capacity) {
  if (!capacity)
    return;
  dyn_type_format(&semantic->ast, type, &semantic->source, out, capacity);
}

static void lsp_unmangle_name(const char *text, size_t length,
                              const char **out_text, size_t *out_length) {
  size_t prefix = dyn_module_prefix_length(text, length);
  *out_text = text + prefix;
  *out_length = length - prefix;
}

static void lsp_function_hover(LspSemantic *semantic, uint32_t index, char *out,
                               size_t capacity) {
  DynAstProgram *a = &semantic->ast;
  DynAstFn *fn = &a->functions[index];
  size_t at = 0;
#define APPEND(...)                                                            \
  do {                                                                         \
    if (at < capacity) {                                                       \
      int n = snprintf(out + at, capacity - at, __VA_ARGS__);                  \
      if (n > 0)                                                               \
        at += (size_t)n < capacity - at ? (size_t)n : capacity - at - 1;       \
    }                                                                          \
  } while (0)
  if (fn->is_generic) {
    /* A generic's parameters are patterns; show them as declared. */
    const char *text = semantic->source.text;
    uint32_t end = fn->span.start_byte;
    while (end < fn->span.end_byte && text[end] != '{')
      ++end;
    while (end > fn->span.start_byte && text[end - 1] == ' ')
      --end;
    APPEND("%s%.*s", fn->is_public && strncmp(text + fn->span.start_byte, "pub", 3) ? "pub " : "",
           (int)(end - fn->span.start_byte), text + fn->span.start_byte);
    return;
  }
  const char *fn_name = semantic->source.text + fn->name.start_byte;
  size_t fn_name_len = fn->name.end_byte - fn->name.start_byte;
  lsp_unmangle_name(fn_name, fn_name_len, &fn_name, &fn_name_len);
  int symbol_len = fn->exported ? (int)(fn->link_name.end_byte - fn->link_name.start_byte) : 0;
  APPEND("%s%sfn %.*s%s%.*s%s(", fn->is_public ? "pub " : "",
         fn->foreign ? "extern " : fn->exported ? "export " : "", (int)fn_name_len, fn_name,
         fn->exported ? " \"" : "", symbol_len, semantic->source.text + fn->link_name.start_byte,
         fn->exported ? "\"" : "");
  for (uint32_t i = 0; i < fn->param_count; ++i) {
    DynAstParam *p = &a->params[fn->param_start + i];
    char type[128];
    lsp_type_format(semantic, p->type, type, sizeof(type));
    APPEND("%s%.*s: %s", i ? ", " : "",
           (int)(p->name.end_byte - p->name.start_byte),
           semantic->source.text + p->name.start_byte, type);
    if (p->meta_count > 0) {
      APPEND(" #meta(");
      for (uint32_t mi = 0; mi < p->meta_count; ++mi) {
        DynSpan ms = a->metas[p->meta_start + mi].span;
        if (mi) APPEND(", ");
        APPEND("%.*s", (int)(ms.end_byte - ms.start_byte),
               semantic->source.text + ms.start_byte);
      }
      APPEND(")");
    }
  }
  if (fn->variadic) {
    if (fn->param_count)
      APPEND(", ");
    if (fn->variadic_name.end_byte > fn->variadic_name.start_byte) {
      DynType t = fn->variadic_type;
      if (dyn_type_is_slice(t)) {
        uint32_t i = t - DYN_TYPE_SLICE_BASE;
        if (i < a->slice_count)
          t = a->slices[i].element;
      }
      char type[128];
      lsp_type_format(semantic, t, type, sizeof(type));
      APPEND("%.*s: ...%s",
             (int)(fn->variadic_name.end_byte - fn->variadic_name.start_byte),
             semantic->source.text + fn->variadic_name.start_byte, type);
    } else
      APPEND("...");
  }
  APPEND(")");
  if (fn->return_type != DYN_TYPE_VOID) {
    char type[128];
    lsp_type_format(semantic, fn->return_type, type, sizeof(type));
    APPEND(" %s", type);
  }
  if (fn->in_region)
    APPEND(" in region");
#undef APPEND
}

static bool lsp_type_is_nocopy(const DynAstProgram *a, DynType t, unsigned depth) {
  if (depth > 32 || t == DYN_TYPE_ERROR || t == DYN_TYPE_VOID) return false;
  if (t == DYN_TYPE_REGION) return true;
  if (dyn_type_is_struct(t)) {
    uint32_t sid = t - DYN_TYPE_STRUCT_BASE;
    if (sid >= a->struct_count) return false;
    const DynAstStruct *st = &a->structs[sid];
    if (st->nocopy) return true;
    for (uint32_t i = 0; i < st->field_count; ++i)
      if (lsp_type_is_nocopy(a, a->fields[st->field_start + i].type, depth + 1)) return true;
    return false;
  }
  if (dyn_type_is_array(t)) {
    uint32_t aid = t - DYN_TYPE_ARRAY_BASE;
    return aid < a->array_count && lsp_type_is_nocopy(a, a->arrays[aid].element, depth + 1);
  }
  if (dyn_type_is_enum(t)) {
    uint32_t eid = t - DYN_TYPE_ENUM_BASE;
    if (eid >= a->enum_count) return false;
    const DynAstEnum *en = &a->enums[eid];
    if (en->nocopy) return true;
    for (uint32_t i = 0; i < en->variant_count; ++i) {
      DynType pt = a->variants[en->variant_start + i].payload_type;
      if (pt != DYN_TYPE_VOID && lsp_type_is_nocopy(a, pt, depth + 1)) return true;
    }
  }
  return false;
}

static bool lsp_field_source_type_with_tree(LspSemantic *semantic,
                                            DynAstField *field,
                                            const char *cached_path,
                                            const char *cached_text,
                                            size_t cached_length,
                                            ExpSnapshot *cached_tree,
                                            char *out, size_t capacity) {
  if (!capacity || field->name.end_byte >= semantic->source.length)
    return false;
  const char *text = semantic->source.text, *p = text + field->name.end_byte;
  size_t length = semantic->source.length;
  const char *path = NULL, *ignored_text = NULL;
  size_t ignored_length = 0, ignored_offset = 0;
  dyn_source_position(&semantic->source, field->name.end_byte, &path,
                      &ignored_text, &ignored_length, &ignored_offset);
  for (size_t i = 0; i < semantic->source.map_count; ++i) {
    DynSourceMap *map = &semantic->source.maps[i];
    if (strcmp(map->path, path))
      continue;
    text = semantic->source.text + map->start;
    length = map->end - map->start;
    if (field->name.end_byte < map->start || field->name.end_byte > map->end)
      return false;
    p = semantic->source.text + field->name.end_byte;
    break;
  }
  bool owned_tree = false;
  ExpSnapshot *tree = NULL;
  if (cached_tree && cached_path && path && !strcmp(cached_path, path) &&
      cached_text == text && cached_length == length) {
    tree = cached_tree;
  } else {
    tree = lsp_parse(text, length);
    owned_tree = true;
  }
  if (!tree)
    return false;
  uint32_t offset = (uint32_t)(p - text);
  DynNode member = dyn_node_at(exp_snapshot_tree(tree), offset, offset);
  while (!dyn_node_null(member) && !dyn_node_is(member, SRC_STRUCT_MEMBER))
    member = dyn_node_parent(member);
  DynNode type = dyn_node_null(member) ? member : lsp_type_node(member);
  bool found = !dyn_node_null(type);
  if (found) {
    size_t start = dyn_node_start(type), n = dyn_node_end(type) - start;
    if (!n || n >= capacity)
      found = false;
    else {
      memcpy(out, text + start, n);
      out[n] = 0;
    }
  }
  if (owned_tree)
    exp_snapshot_release(tree);
  return found;
}

static void lsp_append_metas(LspSemantic *semantic, uint32_t meta_start,
                             uint32_t meta_count, char *out, size_t capacity,
                             size_t *at) {
  DynAstProgram *a = &semantic->ast;
  if (!meta_count || meta_start + meta_count > a->meta_count || *at >= capacity)
    return;
  int n = snprintf(out + *at, capacity - *at, " #meta(");
  if (n > 0) *at += (size_t)n < capacity - *at ? (size_t)n : capacity - *at - 1;
  for (uint32_t i = 0; i < meta_count && *at < capacity; ++i) {
    DynAstMeta *m = &a->metas[meta_start + i];
    if (i > 0) {
      n = snprintf(out + *at, capacity - *at, ", ");
      if (n > 0) *at += (size_t)n < capacity - *at ? (size_t)n : capacity - *at - 1;
    }
    if (m->span.end_byte > m->span.start_byte && m->span.end_byte <= semantic->source.length) {
      size_t len = m->span.end_byte - m->span.start_byte;
      if (len > 96) len = 96;
      n = snprintf(out + *at, capacity - *at, "%.*s", (int)len,
                   semantic->source.text + m->span.start_byte);
    } else {
      char tbuf[128];
      lsp_type_format(semantic, m->type, tbuf, sizeof(tbuf));
      n = snprintf(out + *at, capacity - *at, "%s", tbuf);
    }
    if (n > 0) *at += (size_t)n < capacity - *at ? (size_t)n : capacity - *at - 1;
  }
  if (*at < capacity) {
    n = snprintf(out + *at, capacity - *at, ")");
    if (n > 0) *at += (size_t)n < capacity - *at ? (size_t)n : capacity - *at - 1;
  }
}

static void lsp_struct_hover(LspSemantic *semantic, uint32_t index, char *out,
                             size_t capacity) {
  DynAstProgram *a = &semantic->ast;
  DynAstStruct *s = &a->structs[index];
  size_t at = 0;
#define APPEND_STRUCT(...)                                                     \
  do {                                                                         \
    if (at < capacity) {                                                       \
      int n = snprintf(out + at, capacity - at, __VA_ARGS__);                  \
      if (n > 0)                                                               \
        at += (size_t)n < capacity - at ? (size_t)n : capacity - at - 1;       \
    }                                                                          \
  } while (0)
  const char *sname = semantic->source.text + s->name.start_byte;
  size_t sname_len = s->name.end_byte - s->name.start_byte;
  if (s->is_template) {
    const char *gt = strchr(semantic->source.text + s->name.end_byte, '>');
    if (gt)
      sname_len = (size_t)(gt + 1 - sname);
  }
  lsp_unmangle_name(sname, sname_len, &sname, &sname_len);
  char align_buf[32] = {0};
  if (s->explicit_align)
    snprintf(align_buf, sizeof(align_buf), "align(%llu) ", (unsigned long long)s->explicit_align);
  APPEND_STRUCT("%s%s%s%s%s %.*s", s->is_public ? "pub " : "", align_buf,
                s->nocopy ? "nocopy " : "", s->packed ? "packed " : "",
                s->is_union ? "union" : "struct", (int)sname_len, sname);
  lsp_append_metas(semantic, s->meta_start, s->meta_count, out, capacity, &at);
  APPEND_STRUCT(" {");
  uint32_t shown = s->field_count < 8 ? s->field_count : 8;
  /* Parse the struct's defining source file at most once for all shown fields. */
  const char *cached_path = NULL, *cached_text = NULL;
  size_t cached_length = 0;
  ExpSnapshot *cached_tree = NULL;
  if (shown > 0) {
    DynAstField *first_field = &a->fields[s->field_start];
    if (first_field->name.end_byte < semantic->source.length) {
      const char *ignored_text = NULL;
      size_t ignored_length = 0, ignored_offset = 0;
      dyn_source_position(&semantic->source, first_field->name.end_byte,
                          &cached_path, &ignored_text, &ignored_length,
                          &ignored_offset);
      cached_text = semantic->source.text;
      cached_length = semantic->source.length;
      for (size_t i = 0; cached_path && i < semantic->source.map_count; ++i) {
        DynSourceMap *map = &semantic->source.maps[i];
        if (!strcmp(map->path, cached_path)) {
          cached_text = semantic->source.text + map->start;
          cached_length = map->end - map->start;
          break;
        }
      }
      if (cached_text)
        cached_tree = lsp_parse(cached_text, cached_length);
    }
  }
  for (uint32_t i = 0; i < shown; ++i) {
    DynAstField *field = &a->fields[s->field_start + i];
    char type[128];
    if (!lsp_field_source_type_with_tree(semantic, field, cached_path,
                                         cached_text, cached_length,
                                         cached_tree, type, sizeof(type)))
      lsp_type_format(semantic, field->type, type, sizeof(type));
    APPEND_STRUCT("\n  %.*s: %s",
                  (int)(field->name.end_byte - field->name.start_byte),
                  semantic->source.text + field->name.start_byte, type);
    lsp_append_metas(semantic, field->meta_start, field->meta_count, out,
                     capacity, &at);
  }
  if (cached_tree)
    exp_snapshot_release(cached_tree);
  if (shown < s->field_count)
    APPEND_STRUCT("\n  ... %u more", s->field_count - shown);
  APPEND_STRUCT("\n}");
  if (!s->is_template && s->alignment > 0) {
    APPEND_STRUCT("\n// size: %llu B, align: %llu B",
                  (unsigned long long)s->size, (unsigned long long)s->alignment);
    if (!s->nocopy) {
      for (uint32_t i = 0; i < s->field_count; ++i) {
        DynAstField *field = &a->fields[s->field_start + i];
        if (lsp_type_is_nocopy(a, field->type, 0)) {
          APPEND_STRUCT(", nocopy (via '%.*s')",
                        (int)(field->name.end_byte - field->name.start_byte),
                        semantic->source.text + field->name.start_byte);
          break;
        }
      }
    }
  }
#undef APPEND_STRUCT
}

static void lsp_enum_hover(LspSemantic *semantic, uint32_t index, char *out,
                           size_t capacity) {
  DynAstProgram *a = &semantic->ast;
  DynAstEnum *e = &a->enums[index];
  const char *ename = semantic->source.text + e->name.start_byte;
  size_t ename_len = e->name.end_byte - e->name.start_byte;
  lsp_unmangle_name(ename, ename_len, &ename, &ename_len);
  size_t at = (size_t)snprintf(out, capacity, "%senum %.*s",
                               e->is_public ? "pub " : "",
                               (int)ename_len, ename);
  lsp_append_metas(semantic, e->meta_start, e->meta_count, out, capacity, &at);
  if (at < capacity) {
    int n = snprintf(out + at, capacity - at, " {");
    if (n > 0) at += (size_t)n < capacity - at ? (size_t)n : capacity - at - 1;
  }
  uint32_t shown = e->variant_count < 8 ? e->variant_count : 8;
  for (uint32_t i = 0; i < shown && at < capacity; ++i) {
    DynAstVariant *v = &a->variants[e->variant_start + i];
    char payload[128] = {0};
    if (v->payload_type != DYN_TYPE_VOID)
      lsp_type_format(semantic, v->payload_type, payload,
                      sizeof(payload));
    int n = snprintf(out + at, capacity - at, "\n  %.*s%s%s",
                     (int)(v->name.end_byte - v->name.start_byte),
                     semantic->source.text + v->name.start_byte,
                     *payload ? " " : "", payload);
    if (n > 0)
      at += (size_t)n < capacity - at ? (size_t)n : capacity - at - 1;
  }
  if (shown < e->variant_count && at < capacity) {
    int n = snprintf(out + at, capacity - at, "\n  ... %u more",
                     e->variant_count - shown);
    if (n > 0)
      at += (size_t)n < capacity - at ? (size_t)n : capacity - at - 1;
  }
  if (at < capacity)
    snprintf(out + at, capacity - at, "\n}");
}

static void lsp_alias_hover(LspSemantic *semantic, uint32_t index, char *out,
                            size_t capacity) {
  DynAstAlias *alias = &semantic->ast.aliases[index];
  char target[256];
  if (alias->is_type_set) {
    size_t tat = 0;
    target[0] = 0;
    for (uint32_t k = 0; k < alias->set_count && tat + 4 < sizeof(target); ++k) {
      char member[128];
      lsp_type_format(semantic, semantic->ast.type_set_members[alias->set_start + k],
                      member, sizeof(member));
      int n = snprintf(target + tat, sizeof(target) - tat, "%s%s",
                       k ? " | " : "", member);
      if (n > 0)
        tat += (size_t)n < sizeof(target) - tat ? (size_t)n : sizeof(target) - tat - 1;
    }
  } else {
    lsp_type_format(semantic, alias->target, target, sizeof(target));
  }
  const char *aname = semantic->source.text + alias->name.start_byte;
  size_t aname_len = alias->name.end_byte - alias->name.start_byte;
  lsp_unmangle_name(aname, aname_len, &aname, &aname_len);
  size_t at = (size_t)snprintf(out, capacity, "%stype %.*s = %s",
                               alias->is_public ? "pub " : "",
                               (int)aname_len, aname, target);
  lsp_append_metas(semantic, alias->meta_start, alias->meta_count, out,
                   capacity, &at);
}

static void lsp_global_hover(LspSemantic *semantic, uint32_t index, char *out,
                             size_t capacity) {
  DynAstGlobal *global = &semantic->ast.globals[index];
  char type[256];
  lsp_type_format(semantic, global->type, type,
                  sizeof(type));
  const char *gname = semantic->source.text + global->name.start_byte;
  size_t gname_len = global->name.end_byte - global->name.start_byte;
  lsp_unmangle_name(gname, gname_len, &gname, &gname_len);
  char align_buf[32] = {0};
  if (global->explicit_align)
    snprintf(align_buf, sizeof(align_buf), "align(%u) ", global->explicit_align);
  snprintf(out, capacity, "%s%s%s %.*s: %s", global->is_public ? "pub " : "",
           align_buf,
           global->is_const ? "const" : global->is_thread_local ? "thread_local" : "global",
           (int)gname_len, gname, type);
}

bool lsp_typed_symbol(LspSemantic *semantic, uint32_t offset, char *hover,
                      size_t capacity, DynSpan *definition) {
  DynAstProgram *a = &semantic->ast;
  DynAstExpr *best = NULL;
  for (size_t i = 0; i < a->expression_count; ++i) {
    DynAstExpr *e = &a->expressions[i];
    if (offset >= e->span.start_byte && offset < e->span.end_byte &&
        e->type != DYN_TYPE_INFER && e->type != DYN_TYPE_ERROR)
      if (!best || e->span.end_byte - e->span.start_byte <
                       best->span.end_byte - best->span.start_byte)
        best = e;
  }
  DynType type = DYN_TYPE_ERROR;
  DynSpan declared = {0};
  const char *kind = "value";
  uint32_t function = UINT32_MAX, structure = UINT32_MAX,
           enumeration = UINT32_MAX, alias = UINT32_MAX, global = UINT32_MAX;
  bool expanded = false;
  if (best) {
    type = best->type;
    /* A constant that adapted to its use was replaced by a copy of its value;
       hover still names the constant. */
    for (size_t i = 0; i < a->expansion_count && !expanded; ++i) {
      DynExprId id = a->expansions[i].expression;
      if (id >= a->expression_count)
        continue;
      DynSpan use = a->expressions[id].span;
      if (offset < use.start_byte || offset >= use.end_byte)
        continue;
      uint32_t target = a->expansions[i].target;
      type = a->expressions[id].type;
      if (a->expansions[i].global && target < a->global_count) {
        global = target;
        declared = a->globals[target].name;
        kind = a->globals[target].is_const ? "const" : "global";
        expanded = true;
      } else if (!a->expansions[i].global && target < a->local_count) {
        declared = a->locals[target].name;
        kind = a->locals[target].is_const ? "const" : "variable";
        expanded = true;
      }
    }
  }
  if (best && !expanded) {
    if (best->kind == DYN_EXPR_NAME && best->integer < a->local_count) {
      declared = a->locals[best->integer].name;
      kind = a->locals[best->integer].is_const ? "const" : "variable";
    } else if (best->kind == DYN_EXPR_GLOBAL &&
               best->integer < a->global_count) {
      global = (uint32_t)best->integer;
      declared = a->globals[global].name;
      kind = a->globals[global].is_const ? "const" : "global";
    } else if ((best->kind == DYN_EXPR_FUNCTION || best->kind == DYN_EXPR_CALL) &&
               best->integer < a->function_count) {
      function = (uint32_t)best->integer;
      declared = a->functions[function].is_anon ? (DynSpan){0} : a->functions[function].name;
      kind = "function";
    } else if (best->kind == DYN_EXPR_FIELD &&
               best->left < a->expression_count) {
      DynType base = a->expressions[best->left].type;
      if (dyn_type_is_pointer(base)) {
        uint32_t pointer = base - DYN_TYPE_POINTER_BASE;
        if (pointer < a->pointer_count)
          base = a->pointers[pointer].pointee;
      }
      if (dyn_type_is_struct(base) &&
          base - DYN_TYPE_STRUCT_BASE < a->struct_count) {
        DynAstStruct *s = &a->structs[base - DYN_TYPE_STRUCT_BASE];
        if (best->integer < s->field_count)
          declared = a->fields[s->field_start + (uint32_t)best->integer].name;
        kind = "field";
      }
    } else if (best->kind == DYN_EXPR_ENUM && best->integer < a->variant_count) {
      declared = a->variants[best->integer].name;
      kind = "variant";
    } else if (best->kind == DYN_EXPR_STRUCT &&
               dyn_type_is_struct(best->type) &&
               best->type - DYN_TYPE_STRUCT_BASE < a->struct_count) {
      uint32_t sid = best->type - DYN_TYPE_STRUCT_BASE;
      DynAstStruct *s = &a->structs[sid];
      if (s->template_of && s->template_of - 1 < a->struct_count) {
        sid = s->template_of - 1;
        s = &a->structs[sid];
      }
      bool matched_field = false;
      for (uint32_t k = 0; k < best->item_count; ++k) {
        DynAstItem *it = &a->items[best->item_start + k];
        if (offset >= it->name.start_byte && offset < it->name.end_byte) {
          size_t flen = it->name.end_byte - it->name.start_byte;
          for (uint32_t f = 0; f < s->field_count; ++f) {
            DynAstField *fld = &a->fields[s->field_start + f];
            if (fld->name.end_byte - fld->name.start_byte == flen &&
                !memcmp(semantic->source.text + fld->name.start_byte,
                        semantic->source.text + it->name.start_byte, flen)) {
              type = fld->type;
              declared = fld->name;
              kind = "field";
              matched_field = true;
              break;
            }
          }
          break;
        }
      }
      if (!matched_field) {
        structure = sid;
        declared = s->name;
        kind = "struct";
      }
    }
  }
  /* Direct declaration-site hits take precedence over raw-spelling fallback. */
  if (declared.end_byte == 0) {
    for (size_t i = 0; i < a->function_count && function == UINT32_MAX; ++i)
      if (offset >= a->functions[i].name.start_byte &&
          offset < a->functions[i].name.end_byte) {
        function = (uint32_t)i;
        type = DYN_TYPE_VOID;
        declared = a->functions[i].name;
        kind = "function";
      }
    for (size_t i = 0; i < a->struct_count && declared.end_byte == 0; ++i)
      if (offset >= a->structs[i].name.start_byte &&
          offset < a->structs[i].name.end_byte) {
        structure = (uint32_t)i;
        type = DYN_TYPE_STRUCT_BASE + (DynType)i;
        declared = a->structs[i].name;
        kind = "struct";
      }
    for (size_t i = 0; i < a->enum_count && declared.end_byte == 0; ++i)
      if (offset >= a->enums[i].name.start_byte &&
          offset < a->enums[i].name.end_byte) {
        enumeration = (uint32_t)i;
        type = DYN_TYPE_ENUM_BASE + (DynType)i;
        declared = a->enums[i].name;
        kind = "enum";
      }
    for (size_t i = 0; i < a->alias_count && declared.end_byte == 0; ++i)
      if (offset >= a->aliases[i].name.start_byte &&
          offset < a->aliases[i].name.end_byte) {
        alias = (uint32_t)i;
        type = a->aliases[i].is_type_set ? DYN_TYPE_VOID : a->aliases[i].target;
        declared = a->aliases[i].name;
        kind = "type";
      }
    for (size_t i = 0; i < a->global_count && declared.end_byte == 0; ++i)
      if (offset >= a->globals[i].name.start_byte &&
          offset < a->globals[i].name.end_byte) {
        global = (uint32_t)i;
        type = a->globals[i].type;
        declared = a->globals[i].name;
        kind = a->globals[i].is_const ? "const" : "global";
      }
    for (size_t i = 0; i < a->field_count && declared.end_byte == 0; ++i)
      if (offset >= a->fields[i].name.start_byte &&
          offset < a->fields[i].name.end_byte) {
        type = a->fields[i].type;
        declared = a->fields[i].name;
        kind = "field";
      }
    for (size_t i = 0; i < a->variant_count && declared.end_byte == 0; ++i)
      if (offset >= a->variants[i].name.start_byte &&
          offset < a->variants[i].name.end_byte) {
        type = DYN_TYPE_VOID;
        declared = a->variants[i].name;
        kind = "variant";
      }
  }
  for (size_t i = 0; i < a->local_count; ++i)
    if (a->locals[i].name.end_byte > a->locals[i].name.start_byte &&
        offset >= a->locals[i].name.start_byte &&
        offset < a->locals[i].name.end_byte) {
      size_t lspan = a->locals[i].name.end_byte - a->locals[i].name.start_byte;
      if (type == DYN_TYPE_ERROR || !best ||
          lspan < best->span.end_byte - best->span.start_byte) {
        type = a->locals[i].type;
        declared = a->locals[i].name;
        kind = a->locals[i].is_const ? "const" : "variable";
        function = structure = enumeration = alias = global = UINT32_MAX;
        break;
      }
    }
  /* Raw-spelling fallback only when neither expression nor declaration resolved
     (e.g. a type annotation `x: Point`). */
  if (declared.end_byte == 0 && function == UINT32_MAX &&
      structure == UINT32_MAX && enumeration == UINT32_MAX &&
      alias == UINT32_MAX && global == UINT32_MAX &&
      offset < semantic->source.length) {
    uint32_t start = offset, end = offset;
    while (start && ((unsigned char)semantic->source.text[start - 1] == '_' ||
                     isalnum((unsigned char)semantic->source.text[start - 1])))
      --start;
    while (end < semantic->source.length &&
           ((unsigned char)semantic->source.text[end] == '_' ||
            isalnum((unsigned char)semantic->source.text[end])))
      ++end;
    if (end > start) {
      for (size_t i = 0; i < a->struct_count && declared.end_byte == 0; ++i) {
        DynSpan name = a->structs[i].name;
        const char *sname = semantic->source.text + name.start_byte;
        size_t slen = name.end_byte - name.start_byte;
        lsp_unmangle_name(sname, slen, &sname, &slen);
        if (slen == end - start &&
            !memcmp(sname, semantic->source.text + start, end - start)) {
          structure = (uint32_t)i;
          type = DYN_TYPE_STRUCT_BASE + (DynType)i;
          declared = name;
          kind = "struct";
        }
      }
      for (size_t i = 0; i < a->enum_count && declared.end_byte == 0; ++i) {
        DynSpan name = a->enums[i].name;
        const char *ename = semantic->source.text + name.start_byte;
        size_t elen = name.end_byte - name.start_byte;
        lsp_unmangle_name(ename, elen, &ename, &elen);
        if (elen == end - start &&
            !memcmp(ename, semantic->source.text + start, end - start)) {
          enumeration = (uint32_t)i;
          type = DYN_TYPE_ENUM_BASE + (DynType)i;
          declared = name;
          kind = "enum";
        }
      }
      for (size_t i = 0; i < a->alias_count && declared.end_byte == 0; ++i) {
        DynSpan name = a->aliases[i].name;
        const char *aname = semantic->source.text + name.start_byte;
        size_t alen = name.end_byte - name.start_byte;
        lsp_unmangle_name(aname, alen, &aname, &alen);
        if (alen == end - start &&
            !memcmp(aname, semantic->source.text + start, end - start)) {
          alias = (uint32_t)i;
          type = a->aliases[i].is_type_set ? DYN_TYPE_VOID : a->aliases[i].target;
          declared = name;
          kind = "type";
        }
      }
      for (size_t i = 0; i < a->function_count && declared.end_byte == 0; ++i) {
        DynSpan name = a->functions[i].name;
        const char *fname = semantic->source.text + name.start_byte;
        size_t flen = name.end_byte - name.start_byte;
        lsp_unmangle_name(fname, flen, &fname, &flen);
        if (flen == end - start &&
            !memcmp(fname, semantic->source.text + start, end - start)) {
          function = (uint32_t)i;
          type = DYN_TYPE_VOID;
          declared = name;
          kind = "function";
        }
      }
      for (size_t i = 0; i < a->global_count && declared.end_byte == 0; ++i) {
        DynSpan name = a->globals[i].name;
        const char *gname = semantic->source.text + name.start_byte;
        size_t glen = name.end_byte - name.start_byte;
        lsp_unmangle_name(gname, glen, &gname, &glen);
        if (glen == end - start &&
            !memcmp(gname, semantic->source.text + start, end - start)) {
          global = (uint32_t)i;
          type = a->globals[i].type;
          declared = name;
          kind = a->globals[i].is_const ? "const" : "global";
        }
      }
    }
  }
  if (type == DYN_TYPE_ERROR)
    return false;
  if (function != UINT32_MAX) {
    lsp_function_hover(semantic, function, hover, capacity);
    *definition = declared;
    return true;
  }
  if (structure != UINT32_MAX) {
    lsp_struct_hover(semantic, structure, hover, capacity);
    *definition = declared;
    return true;
  }
  if (enumeration != UINT32_MAX) {
    lsp_enum_hover(semantic, enumeration, hover, capacity);
    *definition = declared;
    return true;
  }
  if (alias != UINT32_MAX) {
    lsp_alias_hover(semantic, alias, hover, capacity);
    *definition = declared;
    return true;
  }
  if (global != UINT32_MAX) {
    lsp_global_hover(semantic, global, hover, capacity);
    *definition = declared;
    return true;
  }
  char name[384];
  lsp_type_format(semantic, type, name, sizeof(name));
  if (declared.end_byte > declared.start_byte) {
    size_t declared_length = declared.end_byte - declared.start_byte;
    if (declared_length > 96)
      declared_length = 96;
    snprintf(hover, capacity, "%s %.*s: %.*s", kind, (int)declared_length,
             semantic->source.text + declared.start_byte, 383, name);
  } else
    snprintf(hover, capacity, "%s: %.*s", kind, 383, name);
  *definition = declared;
  return true;
}

bool lsp_type_definition_span(LspSemantic *semantic, uint32_t offset,
                              DynSpan *definition) {
  DynAstProgram *a = &semantic->ast;
  DynType type = DYN_TYPE_ERROR;
  DynAstExpr *best = NULL;
  for (size_t i = 0; i < a->expression_count; ++i) {
    DynAstExpr *e = &a->expressions[i];
    if (offset >= e->span.start_byte && offset < e->span.end_byte &&
        e->type != DYN_TYPE_INFER && e->type != DYN_TYPE_ERROR)
      if (!best || e->span.end_byte - e->span.start_byte <
                       best->span.end_byte - best->span.start_byte)
        best = e;
  }
  if (best)
    type = best->type;
  for (size_t i = 0; i < a->local_count; ++i)
    if (a->locals[i].name.end_byte > a->locals[i].name.start_byte &&
        offset >= a->locals[i].name.start_byte &&
        offset < a->locals[i].name.end_byte) {
      size_t lspan = a->locals[i].name.end_byte - a->locals[i].name.start_byte;
      if (type == DYN_TYPE_ERROR || !best ||
          lspan < best->span.end_byte - best->span.start_byte) {
        type = a->locals[i].type;
        break;
      }
    }
  for (size_t i = 0; i < a->global_count && type == DYN_TYPE_ERROR; ++i)
    if (a->globals[i].name.end_byte > a->globals[i].name.start_byte &&
        offset >= a->globals[i].name.start_byte &&
        offset < a->globals[i].name.end_byte) {
      type = a->globals[i].type;
      break;
    }
  for (int step = 0; step < 8; ++step) {
    if (dyn_type_is_pointer(type) &&
        type - DYN_TYPE_POINTER_BASE < a->pointer_count) {
      type = a->pointers[type - DYN_TYPE_POINTER_BASE].pointee;
    } else if (dyn_type_is_slice(type) &&
               type - DYN_TYPE_SLICE_BASE < a->slice_count) {
      type = a->slices[type - DYN_TYPE_SLICE_BASE].element;
    } else if (dyn_type_is_array(type) &&
               type - DYN_TYPE_ARRAY_BASE < a->array_count) {
      type = a->arrays[type - DYN_TYPE_ARRAY_BASE].element;
    } else if (dyn_type_is_enum(type) &&
               type - DYN_TYPE_ENUM_BASE < a->enum_count &&
               a->enums[type - DYN_TYPE_ENUM_BASE].is_fallible) {
      type = a->enums[type - DYN_TYPE_ENUM_BASE].ok_type;
    } else if (dyn_type_is_struct(type) &&
               type - DYN_TYPE_STRUCT_BASE < a->struct_count) {
      DynAstStruct *s = &a->structs[type - DYN_TYPE_STRUCT_BASE];
      if (s->is_dyn_array) {
        type = s->elem_type;
        continue;
      }
      if (s->is_map) {
        type = s->val_type;
        continue;
      }
      if (s->template_of && s->template_of - 1 < a->struct_count)
        *definition = a->structs[s->template_of - 1].name;
      else
        *definition = s->name;
      return definition->end_byte > definition->start_byte;
    } else {
      break;
    }
  }
  if (dyn_type_is_enum(type)) {
    uint32_t i = type - DYN_TYPE_ENUM_BASE;
    if (i < a->enum_count) {
      *definition = a->enums[a->enums[i].template_of ? a->enums[i].template_of - 1 : i].name;
      return definition->end_byte > definition->start_byte;
    }
  }
  return false;
}

bool lsp_import_definition(LspDocument *documents, size_t document_count,
                           LspDocument *document, size_t line, size_t character,
                           bool for_signature_help, char **uri,
                           size_t *out_line, size_t *out_column,
                           size_t *out_length) {
  if (!document || !document->text)
    return false;
  const char *row = document->text;
  for (size_t i = 0; i < line; ++i) {
    row = strchr(row, '\n');
    if (!row)
      return false;
    ++row;
  }
  const char *row_end = strchr(row, '\n');
  if (!row_end)
    row_end = row + strlen(row);
  uint32_t offset =
      (uint32_t)(row - document->text +
                 (character > (size_t)(row_end - row) ? (size_t)(row_end - row)
                                                      : character));
  LspImport imports[LSP_MAX_IMPORTS];
  size_t count = lsp_imports(document, imports, LSP_MAX_IMPORTS);
  LspImport *import = NULL;
  char member[128] = {0};
  if (!for_signature_help) {
    for (size_t i = 0; i < count; ++i)
      if (offset >= imports[i].start && offset <= imports[i].end) {
        import = &imports[i];
        break;
      }
  }
  if (!import) {
    const char *word = NULL;
    size_t length = 0;
    if (for_signature_help) {
      if (!lsp_call_identifier(document->text, line, character, &word, &length))
        return false;
    } else if (!identifier_at(document->text, line, character, &word, &length) &&
               !lsp_call_identifier(document->text, line, character, &word, &length)) {
      return false;
    }
    const char *word_row = word;
    while (word_row > document->text && word_row[-1] != '\n')
      --word_row;
    const char *word_row_end = strchr(word, '\n');
    if (!word_row_end)
      word_row_end = word + strlen(word);
    const char *dot = NULL, *member_start = NULL;
    size_t member_length = 0;
    if (word > word_row && word[-1] == '.') {
      dot = word - 1;
      member_start = word;
      member_length = length;
    } else if (!for_signature_help && word + length < word_row_end &&
               word[length] == '.') {
      dot = word + length;
      member_start = dot + 1;
      while (member_start + member_length < word_row_end &&
             (isalnum((unsigned char)member_start[member_length]) ||
              member_start[member_length] == '_'))
        ++member_length;
    }
    if (!dot || !member_length || member_length >= sizeof(member))
      return false;
    const char *alias_end = dot, *alias_start = alias_end;
    while (alias_start > word_row &&
           (isalnum((unsigned char)alias_start[-1]) || alias_start[-1] == '_'))
      --alias_start;
    for (size_t i = 0; i < count; ++i)
      if (strlen(imports[i].alias) == (size_t)(alias_end - alias_start) &&
          !memcmp(imports[i].alias, alias_start,
                  (size_t)(alias_end - alias_start))) {
        import = &imports[i];
        break;
      }
    if (!import)
      return false;
    memcpy(member, member_start, member_length);
    member[member_length] = 0;
  }
  char *target = lsp_resolve_import(document, import->path);
  if (!target)
    return false;
  if (!*member) {
    char *path = lsp_first_dyn_file(target);
    free(target);
    if (!path)
      return false;
    *uri = lsp_path_uri(path);
    free(path);
    *out_line = *out_column = 0;
    *out_length = 1;
    return *uri != NULL;
  }
  bool found = false;
  size_t mlen = strlen(member);
  for (size_t i = 0; i < document_count && !found; ++i) {
    const char *dpath = lsp_file_path(documents[i].uri);
    char *ddir = lsp_directory(dpath);
    bool match = (!strcmp(dpath, target)) || (ddir && !strcmp(ddir, target));
    free(ddir);
    if (!match || !documents[i].text)
      continue;
    const char *display = NULL;
    size_t display_length = 0;
    if (lsp_document_find_declaration(&documents[i], member, mlen, out_line,
                                      out_column, &display, &display_length)) {
      *uri = strdup(documents[i].uri);
      *out_length = mlen;
      found = *uri != NULL;
    }
  }
  if (!found) {
    DynSources sources = {0};
    if (!dyn_sources_load(NULL, target, &sources))
      for (size_t i = 0; i < sources.count && !found; ++i) {
        bool is_open = false;
        for (size_t j = 0; j < document_count; ++j)
          if (!strcmp(lsp_file_path(documents[j].uri), sources.items[i].path)) {
            is_open = true;
            break;
          }
        if (is_open)
          continue;
        const char *display = NULL;
        size_t display_length = 0;
        if (find_declaration(sources.items[i].text, member, mlen,
                             out_line, out_column, &display, &display_length)) {
          *uri = lsp_path_uri(sources.items[i].path);
          *out_length = mlen;
          found = *uri != NULL;
        }
      }
    dyn_sources_free(&sources);
  }
  free(target);
  return found;
}

void lsp_import_hover_text(LspDocument *documents, size_t document_count,
                           const char *path, size_t line, char *out,
                           size_t capacity) {
  if (!capacity)
    return;
  out[0] = 0;
  char *owned = NULL;
  const char *text = NULL;
  for (size_t i = 0; i < document_count; ++i)
    if (!strcmp(lsp_file_path(documents[i].uri), path) && documents[i].text) {
      text = documents[i].text;
      break;
    }
  if (!text)
    text = owned = lsp_read_source(path);
  if (!text)
    return;
  ExpSnapshot *tree = lsp_parse(text, strlen(text));
  LspDocument disk = {.text = (char *)text};
  lsp_document_lines(&disk);
  for (DynNode wrapper = dyn_node_first(dyn_node_root(exp_snapshot_tree(tree)));
       !dyn_node_null(wrapper); wrapper = dyn_node_next(wrapper)) {
    DynDeclaration decl;
    if (!dyn_node_declaration(wrapper, &decl) ||
        lsp_point(&disk, dyn_node_start(decl.name)).row != line)
      continue;
    size_t start = dyn_node_start(wrapper), end = dyn_node_end(wrapper);
    if (decl.kind == DYN_DECL_FUNCTION) {
      DynNode block = dyn_node_child_kind(decl.node, SRC_BLOCK);
      if (!dyn_node_null(block))
        end = dyn_node_start(block);
    }
    while (end > start && isspace((unsigned char)text[end - 1]))
      --end;
    snprintf(out, capacity, "%.*s", (int)(end - start), text + start);
    if (decl.kind == DYN_DECL_STRUCT || decl.kind == DYN_DECL_ENUM) {
      /* Omit optional end-of-line separators in the hover presentation.
         Later members first, so earlier offsets stay valid. */
      uint32_t members = dyn_node_child_count(decl.node);
      for (uint32_t j = members; j; --j) {
        DynNode m = dyn_node_child(decl.node, j - 1);
        if (!dyn_node_is(m, SRC_STRUCT_MEMBER) && !dyn_node_is(m, SRC_ENUM_MEMBER))
          continue;
        size_t comma = dyn_node_end(m);
        while (comma < dyn_node_end(decl.node) && isspace((unsigned char)text[comma]) &&
               text[comma] != '\n')
          ++comma;
        if (text[comma] != ',' || comma < start)
          continue;
        size_t offset = comma - start;
        if (offset >= strlen(out))
          continue;
        size_t after = offset + 1;
        while (out[after] == ' ' || out[after] == '\t' || out[after] == '\r')
          ++after;
        if (!out[after] || out[after] == '\n')
          memmove(out + offset, out + offset + 1, strlen(out + offset));
      }
    }
    /* Append contiguous `///` or `//` doc comments right above the declaration. */
    size_t line_start = start;
    while (line_start > 0 && text[line_start - 1] != '\n')
      --line_start;
    if (line_start > 0) {
      const char *doc_lines[32];
      size_t doc_count = 0;
      size_t cursor = line_start;
      while (cursor > 0 && doc_count < 32) {
        size_t prev_end = cursor - 1;
        if (prev_end > 0 && text[prev_end - 1] == '\r')
          --prev_end;
        size_t prev_start = prev_end;
        while (prev_start > 0 && text[prev_start - 1] != '\n')
          --prev_start;
        const char *row = text + prev_start;
        while (row < text + prev_end && (*row == ' ' || *row == '\t'))
          ++row;
        if (row + 2 <= text + prev_end && row[0] == '/' && row[1] == '/') {
          doc_lines[doc_count++] = row;
          cursor = prev_start;
        } else {
          break;
        }
      }
      size_t used_doc = strlen(out);
      if (doc_count > 0 && used_doc + 2 < capacity) {
        out[used_doc++] = '\n';
        for (size_t j = doc_count; j > 0 && used_doc + 2 < capacity; --j) {
          const char *row = doc_lines[j - 1];
          row += (row[2] == '/') ? 3 : 2;
          if (*row == ' ')
            ++row;
          const char *row_end = row;
          while (*row_end && *row_end != '\n' && *row_end != '\r')
            ++row_end;
          if (j < doc_count && used_doc + 1 < capacity)
            out[used_doc++] = '\n';
          size_t n = (size_t)(row_end - row);
          if (used_doc + n >= capacity) {
            n = capacity - used_doc - 1;
            while (n > 0 && ((unsigned char)row[n] & 0xC0u) == 0x80u)
              --n;
          }
          memcpy(out + used_doc, row, n);
          used_doc += n;
        }
        out[used_doc] = 0;
      }
    }
    break;
  }
  free(disk.line_starts);
  exp_snapshot_release(tree);
  free(owned);
  /* A module with platform files names the targets it serves. */
  const char *slash = strrchr(path, '/');
  if (!slash || (size_t)(slash - path) >= 4096)
    return;
  char directory[4096], targets[1100];
  memcpy(directory, path, (size_t)(slash - path));
  directory[slash - path] = 0;
  DynSources sources = {0};
  if (dyn_sources_load_quiet(NULL, directory, &sources))
    return;
  dyn_module_targets(&sources, targets, sizeof(targets));
  dyn_sources_free(&sources);
  size_t used = strlen(out);
  if (!strncmp(targets, "for ", 4) && used < capacity)
    snprintf(out + used, capacity - used, "%s// targets: %s", used ? "\n" : "", targets + 4);
}
