#define _POSIX_C_SOURCE 200809L
#include "lsp_internal.h"
#include "dyn_compact.h"
extern char *realpath(const char *, char *);

typedef struct {
  const char *text;
  size_t length;
} LspIdentifier;
typedef struct {
  size_t offset;
  bool in_doc;
  bool used;
} LspBinding;
typedef struct {
  LspIdentifier *items;
  size_t count, capacity;
  DynSources sources;
  LspSemantic semantic;
  LspBinding *bindings;
  size_t binding_count;
  bool complete, borrowed;
} LspUsage;
static void lsp_collect_diagnostic(const char *severity, const char *path,
                                   unsigned line, unsigned column,
                                   unsigned end_line, unsigned end_column,
                                   const char *message, void *context);
static int lsp_identifier_compare(const void *left, const void *right);
static bool lsp_usage_collect(LspUsage *usage, const ExpSnapshotTree *tree, const char *text);
static int lsp_binding_compare(const void *left, const void *right);
static void lsp_binding_index(LspUsage *usage, const LspDocument *document);
static LspUsage lsp_usage_build(LspDocument *documents, size_t count,
                                LspDocument *document, const LspSemantic *semantic,
                                const LspImport *imports, size_t import_count);
static size_t lsp_usage_count(const LspUsage *usage, const char *name);
static void lsp_usage_free(LspUsage *usage);
static bool lsp_binding_used(const LspUsage *usage, LspDocument *document,
                             DynNode name);
static void lsp_unused_nodes(const ExpSnapshotTree *tree, LspDocument *document,
                             const LspUsage *usage, char *body, size_t capacity,
                             size_t *at, bool *comma);
static LspSemantic lsp_snapshot_view(DynAnalysisSnapshot *snapshot);
static LspSemantic lsp_semantic_project_with_loaded(
    LspDocument *documents, size_t count, LspDocument *requested,
    const char *replacement, DynSources *preloaded,
    LspDiagnostics *preloaded_diags);

/* The fix the core reported for the diagnostic that comes next. */
static DYN_THREAD_LOCAL struct {
  bool set, certain, has_also;
  char path[4096], replacement[256], also[256];
  unsigned line, column, end_line, end_column;
  unsigned also_line, also_column, also_end_line, also_end_column;
} lsp_pending_fix;
void lsp_note_fix(const DynFixReport *fix, void *data) {
  (void)data;
  lsp_pending_fix.set = fix->path && strlen(fix->path) < sizeof(lsp_pending_fix.path) &&
                        strlen(fix->replacement) < sizeof(lsp_pending_fix.replacement) &&
                        (!fix->also || strlen(fix->also) < sizeof(lsp_pending_fix.also));
  if (!lsp_pending_fix.set) return;
  snprintf(lsp_pending_fix.path, sizeof(lsp_pending_fix.path), "%s", fix->path);
  snprintf(lsp_pending_fix.replacement, sizeof(lsp_pending_fix.replacement), "%s", fix->replacement);
  lsp_pending_fix.certain = fix->certain;
  lsp_pending_fix.line = fix->line;
  lsp_pending_fix.column = fix->column;
  lsp_pending_fix.end_line = fix->end_line;
  lsp_pending_fix.end_column = fix->end_column;
  lsp_pending_fix.has_also = fix->also != NULL;
  snprintf(lsp_pending_fix.also, sizeof(lsp_pending_fix.also), "%s", fix->also ? fix->also : "");
  lsp_pending_fix.also_line = fix->also_line;
  lsp_pending_fix.also_column = fix->also_column;
  lsp_pending_fix.also_end_line = fix->also_end_line;
  lsp_pending_fix.also_end_column = fix->also_end_column;
}
size_t lsp_fix_data(char *out, size_t capacity, bool has_fix, bool certain, unsigned line, unsigned column,
                    unsigned end_line, unsigned end_column, const char *replacement, const LspFixAlso *also) {
  if (!capacity) return 0;
  out[0] = 0;
  if (!has_fix) return 0;
  char *escaped = json_escape(replacement, strlen(replacement));
  char *escaped_also = also ? json_escape(also->text, strlen(also->text)) : NULL;
  if (!escaped || (also && !escaped_also)) { free(escaped); free(escaped_also); return 0; }
  char second[512] = "";
  if (also)
    lsp_bounded_printf(second, sizeof(second),
        ",\"also\":{\"range\":{\"start\":{\"line\":%u,\"character\":%u},\"end\":{\"line\":%u,"
        "\"character\":%u}},\"newText\":\"%s\"}",
        also->line ? also->line - 1 : 0, also->column ? also->column - 1 : 0,
        also->end_line ? also->end_line - 1 : 0, also->end_column ? also->end_column - 1 : 0, escaped_also);
  /* Byte columns, like every range here; lsp_send converts them. */
  int written = lsp_bounded_printf(out, capacity,
      ",\"data\":{\"fix\":{\"range\":{\"start\":{\"line\":%u,\"character\":%u},\"end\":{\"line\":%u,"
      "\"character\":%u}},\"newText\":\"%s\",\"certain\":%s%s}}",
      line ? line - 1 : 0, column ? column - 1 : 0, end_line ? end_line - 1 : 0, end_column ? end_column - 1 : 0,
      escaped, certain ? "true" : "false", second);
  free(escaped);
  free(escaped_also);
  return written > 0 ? (size_t)written : 0;
}
static void lsp_collect_diagnostic(const char *severity, const char *path,
                                   unsigned line, unsigned column,
                                   unsigned end_line, unsigned end_column,
                                   const char *message, void *context) {
  LspDiagnostics *all = context;
  bool fixed = lsp_pending_fix.set && path && !strcmp(path, lsp_pending_fix.path);
  lsp_pending_fix.set = false;
  if (all->allocation_failed) return;
  if (all->count == all->capacity) {
    size_t capacity = all->capacity ? all->capacity * 2 : 64;
    if (capacity < all->capacity || capacity > SIZE_MAX / sizeof(*all->items)) {
      all->allocation_failed = true; return;
    }
    LspDiagnostic *items = realloc(all->items, capacity * sizeof(*items));
    if (!items) { all->allocation_failed = true; return; }
    all->items = items; all->capacity = capacity;
  }
  LspDiagnostic *item = &all->items[all->count++];
  snprintf(item->severity, sizeof(item->severity), "%s",
           severity ? severity : "error");
  snprintf(item->path, sizeof(item->path), "%s", path ? path : "");
  snprintf(item->message, sizeof(item->message), "%s",
           message ? message : "diagnostic");
  item->line = line;
  item->column = column;
  item->end_line = end_line;
  item->end_column = end_column;
  item->has_fix = fixed;
  item->fix_certain = fixed && lsp_pending_fix.certain;
  item->fix_line = lsp_pending_fix.line;
  item->fix_column = lsp_pending_fix.column;
  item->fix_end_line = lsp_pending_fix.end_line;
  item->fix_end_column = lsp_pending_fix.end_column;
  snprintf(item->replacement, sizeof(item->replacement), "%s", fixed ? lsp_pending_fix.replacement : "");
  item->has_also = fixed && lsp_pending_fix.has_also;
  item->also_line = lsp_pending_fix.also_line;
  item->also_column = lsp_pending_fix.also_column;
  item->also_end_line = lsp_pending_fix.also_end_line;
  item->also_end_column = lsp_pending_fix.also_end_column;
  snprintf(item->also, sizeof(item->also), "%s", item->has_also ? lsp_pending_fix.also : "");
}

static int lsp_identifier_compare(const void *left, const void *right) {
  const LspIdentifier *a = left, *b = right;
  size_t length = a->length < b->length ? a->length : b->length;
  int result = memcmp(a->text, b->text, length);
  return result ? result : (a->length > b->length) - (a->length < b->length);
}

/* Qualifiers: the first name of a field access or qualified type. */
static bool lsp_usage_collect(LspUsage *usage, const ExpSnapshotTree *tree, const char *text) {
  for (uint32_t id = 0; tree && id < tree->count; ++id) {
    DynNode node = dyn_node(tree, id), parent = dyn_node_parent(node);
    bool qualified_struct = dyn_node_is(parent, EXP_STRUCT) &&
                            dyn_node_is(dyn_node_next(node), EXP_NAME);
    if (!dyn_node_is(node, EXP_NAME) || dyn_node_null(parent) ||
        (!dyn_node_is(parent, EXP_FIELD) && !dyn_node_is(parent, EXP_FIELD_TYPE) &&
         !qualified_struct) ||
        dyn_node_first(parent).id != id || dyn_node_child_count(parent) < 2)
      continue;
    bool imported = false;
    for (DynNode up = parent; !dyn_node_null(up); up = dyn_node_parent(up))
      if (dyn_node_is(up, SRC_USE)) imported = true;
    if (imported)
      continue;
    if (usage->count == usage->capacity) {
      size_t capacity = usage->capacity ? usage->capacity * 2 : 128;
      LspIdentifier *items = realloc(usage->items, capacity * sizeof(*items));
      if (!items)
        return false;
      usage->items = items;
      usage->capacity = capacity;
    }
    uint32_t start = dyn_node_start(node), end = dyn_node_end(node);
    usage->items[usage->count++] = (LspIdentifier){text + start, end - start};
  }
  return true;
}

static int lsp_binding_compare(const void *left, const void *right) {
  const LspBinding *a = left, *b = right;
  return (a->offset > b->offset) - (a->offset < b->offset);
}

static void lsp_binding_index(LspUsage *usage, const LspDocument *document) {
  DynAstProgram *ast = &usage->semantic.ast;
  size_t count = ast->local_count + ast->global_count + ast->function_count;
  if (!count || !usage->semantic.checked)
    return;
  usage->bindings = calloc(count, sizeof(*usage->bindings));
  if (!usage->bindings) {
    usage->semantic.checked = false;
    return;
  }
  const char *doc_path = lsp_file_path(document->uri);
  size_t map_starts[32], map_ends[32], map_count = 0;
  for (size_t i = 0; i < usage->semantic.source.map_count; ++i) {
    const DynSourceMap *m = &usage->semantic.source.maps[i];
    const char *mp = lsp_source_path(m->path);
    if (mp[0] && !strcmp(mp, doc_path)) {
      if (map_count < 32) {
        map_starts[map_count] = m->start;
        map_ends[map_count] = m->end;
      }
      ++map_count;
    }
  }
  bool filter_maps = usage->semantic.source.map_count > 0 && map_count <= 32;
  usage->binding_count = count;
  for (size_t i = 0; i < count; ++i) {
    DynSpan span =
        i < ast->local_count ? ast->locals[i].name
        : i < ast->local_count + ast->global_count
            ? ast->globals[i - ast->local_count].name
            : ast->functions[i - ast->local_count - ast->global_count].name;
    LspBinding *binding = &usage->bindings[i];
    if (span.end_byte <= span.start_byte)
      continue;
    if (filter_maps) {
      bool hit = false;
      for (size_t m = 0; m < map_count; ++m)
        if (span.start_byte >= map_starts[m] && span.start_byte <= map_ends[m]) {
          binding->offset = span.start_byte - map_starts[m];
          binding->in_doc = true;
          hit = true;
          break;
        }
      if (!hit)
        continue;
    } else {
      const char *path = NULL, *original = NULL;
      size_t original_length = 0, original_offset = 0;
      dyn_source_position(&usage->semantic.source, span.start_byte,
                          &path, &original, &original_length, &original_offset);
      path = lsp_source_path(path);
      if (!path[0] || strcmp(path, doc_path))
        continue;
      if (original_offset > original_length)
        original_offset = original_length;
      binding->offset = original_offset;
      binding->in_doc = true;
    }
  }
  for (size_t i = 0; i < ast->expression_count; ++i) {
    DynAstExpr *expression = &ast->expressions[i];
    if (expression->type == DYN_TYPE_ERROR ||
        expression->type == DYN_TYPE_INFER)
      continue;
    size_t id = (size_t)expression->integer;
    if (expression->kind == DYN_EXPR_NAME && id < ast->local_count)
      usage->bindings[id].used = true;
    else if (expression->kind == DYN_EXPR_GLOBAL && id < ast->global_count)
      usage->bindings[ast->local_count + id].used = true;
    else if ((expression->kind == DYN_EXPR_FUNCTION ||
              expression->kind == DYN_EXPR_CALL) &&
             id < ast->function_count)
      usage->bindings[ast->local_count + ast->global_count + id].used = true;
  }
  for (size_t i = 0; i < ast->expansion_count; ++i) {
    uint32_t target = ast->expansions[i].target;
    if (ast->expansions[i].global && target < ast->global_count)
      usage->bindings[ast->local_count + target].used = true;
    else if (!ast->expansions[i].global && target < ast->local_count)
      usage->bindings[target].used = true;
  }
  size_t live = 0;
  for (size_t i = 0; i < count; ++i)
    if (usage->bindings[i].in_doc)
      usage->bindings[live++] = usage->bindings[i];
  usage->binding_count = live;
  qsort(usage->bindings, live, sizeof(*usage->bindings), lsp_binding_compare);
}

static bool lsp_usage_all_imports_seen(const LspUsage *usage,
                                       const LspImport *imports,
                                       size_t import_count) {
  for (size_t i = 0; i < import_count; ++i) {
    if (!lsp_usage_count(usage, imports[i].alias))
      return false;
  }
  return true;
}

static LspUsage lsp_usage_build(LspDocument *documents, size_t count,
                                LspDocument *document, const LspSemantic *semantic,
                                const LspImport *imports, size_t import_count) {
  LspUsage usage = {.complete = true, .borrowed = semantic != NULL};
  usage.semantic = semantic ? *semantic :
      lsp_semantic_project(documents, count, document, document->text);
  if (!usage.semantic.ok && !usage.borrowed) {
    lsp_semantic_free(&usage.semantic);
    usage.semantic = lsp_semantic_build_related(documents, count, document);
  }
  lsp_binding_index(&usage, document);
  if (import_count == 0)
    return usage;
  if (document->parsed_revision != document->revision)
    (void)lsp_document_parse(document);
  if (document->syntax &&
      !lsp_usage_collect(&usage, lsp_tree(document), document->text))
    usage.complete = false;
  if (usage.complete && usage.count) {
    qsort(usage.items, usage.count, sizeof(*usage.items),
          lsp_identifier_compare);
    if (lsp_usage_all_imports_seen(&usage, imports, import_count))
      return usage;
  }
  char *directory = lsp_directory(lsp_file_path(document->uri));
  if (!directory) {
    usage.complete = false;
    return usage;
  }
  for (size_t i = 0; i < count; ++i) {
    if (&documents[i] == document)
      continue;
    char *other = lsp_directory(lsp_file_path(documents[i].uri));
    if (!other)
      usage.complete = false;
    else if (!strcmp(directory, other)) {
      if (documents[i].parsed_revision != documents[i].revision)
        (void)lsp_document_parse(&documents[i]);
      if (documents[i].syntax &&
          !lsp_usage_collect(&usage, lsp_tree(&documents[i]),
                             documents[i].text))
        usage.complete = false;
    }
    free(other);
  }
  if (usage.complete && usage.count) {
    qsort(usage.items, usage.count, sizeof(*usage.items),
          lsp_identifier_compare);
    if (lsp_usage_all_imports_seen(&usage, imports, import_count)) {
      free(directory);
      return usage;
    }
  }
  if (dyn_path_is_directory(directory)) {
    DynContext usage_context = {
        .target = lsp_target_current(),
        .work = lsp_work_current(),
        .syntax_cache = document->analysis_cache
                            ? &document->analysis_cache->syntax
                            : NULL};
    if (dyn_sources_load(&usage_context, directory, &usage.sources))
      usage.complete = false;
    else {
      for (size_t i = 0; i < usage.sources.count && usage.complete; ++i) {
        DynSource *source = &usage.sources.items[i];
        bool opened = false;
        for (size_t j = 0; j < count; ++j)
          if (!strcmp(source->path, lsp_file_path(documents[j].uri)))
            opened = true;
        if (opened)
          continue;
        const ExpSnapshotTree *tree = dyn_compact_tree(source);
        usage.complete = tree && lsp_usage_collect(&usage, tree, source->text);
      }
    }
  }
  free(directory);
  if (usage.complete && usage.count)
    qsort(usage.items, usage.count, sizeof(*usage.items),
          lsp_identifier_compare);
  return usage;
}

static size_t lsp_usage_count(const LspUsage *usage, const char *name) {
  if (!usage->complete)
    return 2; /* Incomplete evidence cannot justify an unused warning. */
  LspIdentifier key = {name, strlen(name)};
  size_t first = 0, end = usage->count;
  while (first < end) {
    size_t middle = first + (end - first) / 2;
    if (lsp_identifier_compare(&usage->items[middle], &key) < 0)
      first = middle + 1;
    else
      end = middle;
  }
  if (first == usage->count ||
      lsp_identifier_compare(&usage->items[first], &key))
    return 0;
  return first + 1 < usage->count &&
                 !lsp_identifier_compare(&usage->items[first + 1], &key)
             ? 2
             : 1;
}

static void lsp_usage_free(LspUsage *usage) {
  free(usage->bindings);
  if (!usage->borrowed) lsp_semantic_free(&usage->semantic);
  free(usage->items);
  dyn_sources_free(&usage->sources);
}

static bool lsp_binding_used(const LspUsage *usage, LspDocument *document,
                             DynNode name) {
  (void)document;
  if (!usage->semantic.checked)
    return true;
  LspBinding key = {.offset = dyn_node_start(name)};
  size_t first = 0, end = usage->binding_count;
  while (first < end) {
    size_t middle = first + (end - first) / 2;
    if (usage->bindings[middle].offset < key.offset)
      first = middle + 1;
    else
      end = middle;
  }
  if (first == usage->binding_count ||
      usage->bindings[first].offset != key.offset)
    return true; /* No resolved declaration is evidence against an unused warning.
                  */
  for (size_t i = first;
       i < usage->binding_count &&
       usage->bindings[i].offset == key.offset;
       ++i)
    if (usage->bindings[i].used)
      return true;
  return false;
}

static void lsp_unused_nodes(const ExpSnapshotTree *tree, LspDocument *document,
                             const LspUsage *usage, char *body, size_t capacity,
                             size_t *at, bool *comma) {
  size_t text_len = lsp_document_length(document);
  for (uint32_t id = 0; id < tree->count && *at + 1024 < capacity; ++id) {
    DynNode node = dyn_node(tree, id);
    /* Recovering parses can leave detached nodes behind; skip them. */
    if (id != tree->root && dyn_node_null(dyn_node_parent(node)))
      continue;
    unsigned kind = dyn_node_kind(node);
    DynNode names[16];
    size_t name_count = 0;
    const char *label = NULL;
    DynNode ancestor = node;
    bool exported = false, foreign = false;
    for (unsigned depth = 0; depth < 3 && !dyn_node_null(ancestor); ++depth) {
      if (dyn_node_is(ancestor, SRC_EXTERN_FN))
        foreign = true;
      if (dyn_node_is(ancestor, SRC_DECLARATION)) {
        exported = (dyn_node_flags(ancestor) & EXP_PUBLIC) != 0;
        if (!exported) {
          uint32_t start = dyn_node_start(ancestor);
          exported = start + 4 <= text_len &&
                     !memcmp(document->text + start, "pub ", 4);
        }
      }
      ancestor = dyn_node_parent(ancestor);
    }
    if (kind == SRC_VARIABLE) {
      DynNode name = dyn_node_first(node);
      if (dyn_node_is(name, EXP_NAME))
        names[name_count++] = name;
      label = dyn_node_is(dyn_node_parent(node), SRC_CONST) ? "constant" : "variable";
    } else if (kind == SRC_FN_PARAM && !foreign) {
      for (DynNode child = dyn_node_first(node); !dyn_node_null(child) && name_count < 16;
           child = dyn_node_next(child))
        if (dyn_node_is(child, EXP_NAME))
          names[name_count++] = child;
      label = "parameter";
    } else if (kind == SRC_FN && !exported && !(dyn_node_flags(node) & EXP_EXPORT)) {
      DynNode name = dyn_node_field(node, EXP_ROLE_NAME);
      if (!dyn_node_null(name)) {
        names[name_count++] = name;
        label = "function";
      }
    }
    if (exported && label &&
        (!strcmp(label, "variable") || !strcmp(label, "constant")))
      name_count = 0;
    for (size_t i = 0; i < name_count && *at + 1024 < capacity; ++i) {
      uint32_t a = dyn_node_start(names[i]), b = dyn_node_end(names[i]);
      size_t n = b - a;
      if (!n || n >= 128 || document->text[a] == '_')
        continue;
      char name[128];
      memcpy(name, document->text + a, n);
      name[n] = 0;
      if (!strcmp(name, "main") || lsp_binding_used(usage, document, names[i]))
        continue;
      DynPoint p = lsp_point(document, a), e = lsp_point(document, b);
      *at += (size_t)lsp_bounded_printf(
          body + *at, capacity - *at,
          "%s{\"range\":{\"start\":{\"line\":%u,\"character\":%u},\"end\":{"
          "\"line\":%u,\"character\":%u}},\"severity\":2,\"source\":\"dyn\","
          "\"code\":\"unused-%s\",\"message\":\"unused %s '%s'\"}",
          *comma ? "," : "", p.row, p.column, e.row, e.column, label, label,
          name);
      *comma = true;
    }
  }
}

static int lsp_root_source_compare(const void *left, const void *right) {
  return strcmp(((const DynSource *)left)->path,
                ((const DynSource *)right)->path);
}

static bool lsp_init_open_source(DynSource *dst, const char *path,
                                 const LspDocument *doc, bool is_requested,
                                 const char *replacement, DynContext context) {
  memset(dst, 0, sizeof(*dst));
  const char *src_text = is_requested ? replacement : doc->text;
  size_t length = is_requested && replacement != doc->text
                      ? strlen(replacement)
                      : lsp_document_length(doc);
  dst->path = strdup(path);
  dst->text = malloc(length + 1);
  if (!dst->path || !dst->text) {
    free(dst->path);
    free(dst->text);
    memset(dst, 0, sizeof(*dst));
    return false;
  }
  memcpy(dst->text, src_text, length + 1);
  dst->length = length;
  dst->context = context;
  if ((!is_requested || replacement == doc->text) && doc->syntax &&
      doc->parsed_revision == doc->revision && exp_snapshot_retain(doc->syntax))
    dst->compact = doc->syntax;
  if (!dyn_source_prepare(dst)) {
    dyn_source_free(dst);
    return false;
  }
  return true;
}

static bool lsp_is_test_path(const char *path) {
  if (!path)
    return false;
  size_t n = strlen(path);
  return n >= 9 && !strcmp(path + n - 9, "_test.dyn");
}

static bool lsp_any_open_test(LspDocument *documents, size_t count,
                              const LspDocument *requested) {
  if (requested && lsp_is_test_path(lsp_file_path(requested->uri)))
    return true;
  for (size_t i = 0; i < count; ++i)
    if (lsp_is_test_path(lsp_file_path(documents[i].uri)))
      return true;
  return false;
}

static bool lsp_same_canonical_path(const char *a, const char *b) {
  if (!a || !b)
    return false;
  if (!strcmp(a, b))
    return true;
  char *ra = realpath(a, NULL);
  char *rb = realpath(b, NULL);
  bool same = ra && rb && !strcmp(ra, rb);
  free(ra);
  free(rb);
  return same;
}

static const LspDocument *lsp_find_open_by_path(LspDocument *documents,
                                                size_t count,
                                                const char *path) {
  for (size_t i = 0; i < count; ++i)
    if (lsp_same_canonical_path(lsp_file_path(documents[i].uri), path))
      return &documents[i];
  return NULL;
}

static int lsp_load_root_sources(LspDocument *documents, size_t count,
                                 LspDocument *requested,
                                 const char *replacement, const char *root,
                                 DynContext context, DynSources *roots) {
  memset(roots, 0, sizeof(*roots));
  size_t root_len = strlen(root);
  if (root_len > 4 && !strcmp(root + root_len - 4, ".dyn") &&
      !dyn_path_is_directory(root)) {
    const LspDocument *open_doc = lsp_find_open_by_path(documents, count, root);
    if (open_doc) {
      roots->items = calloc(1, sizeof(*roots->items));
      if (!roots->items) return 2;
      if (!lsp_init_open_source(&roots->items[0], root, open_doc,
                                open_doc == requested, replacement, context)) {
        free(roots->items);
        roots->items = NULL;
        return 2;
      }
      roots->count = 1;
      return 0;
    }
    return dyn_sources_load(&context, root, roots);
  }
  DIR *d = opendir(root);
  if (!d) return dyn_sources_load(&context, root, roots);
  size_t cap = 0;
  struct dirent *entry;
  int rc = 0;
  while (!rc && (entry = readdir(d))) {
    size_t n = strlen(entry->d_name);
    if (n < 5 || strcmp(entry->d_name + n - 4, ".dyn") != 0) continue;
    if (!context.include_tests && n >= 9 &&
        strcmp(entry->d_name + n - 9, "_test.dyn") == 0)
      continue;
    if (n >= 12 && strcmp(entry->d_name + n - 12, "_checker.dyn") == 0)
      continue;
    char *joined = dyn_path_join(root, entry->d_name);
    if (!joined) { rc = 2; break; }
    if (roots->count == cap) {
      size_t ncap = cap ? cap * 2 : 16;
      DynSource *grown = realloc(roots->items, ncap * sizeof(*grown));
      if (!grown) { free(joined); rc = 2; break; }
      roots->items = grown;
      cap = ncap;
    }
    const LspDocument *open_doc = lsp_find_open_by_path(documents, count, joined);
    if (open_doc) {
      if (!lsp_init_open_source(&roots->items[roots->count], joined, open_doc,
                                open_doc == requested, replacement, context))
        rc = 2;
      else
        ++roots->count;
    } else {
      DynSources single = {0};
      rc = dyn_sources_load(&context, joined, &single);
      if (!rc && single.count == 1) {
        roots->items[roots->count++] = single.items[0];
        free(single.items);
      } else {
        dyn_sources_free(&single);
      }
    }
    free(joined);
  }
  closedir(d);
  /* Include unsaved open buffers in this root directory even before they exist on disk. */
  for (size_t i = 0; !rc && i < count; ++i) {
    const char *p = lsp_file_path(documents[i].uri);
    size_t n = strlen(p);
    if (n < 5 || strcmp(p + n - 4, ".dyn") != 0) continue;
    if (!context.include_tests && lsp_is_test_path(p)) continue;
    if (n >= 12 && !strcmp(p + n - 12, "_checker.dyn")) continue;
    char *dir = lsp_directory(p);
    bool in_root = dir && lsp_same_canonical_path(dir, root);
    free(dir);
    if (!in_root) continue;
    bool seen = false;
    for (size_t j = 0; j < roots->count; ++j)
      if (lsp_same_canonical_path(roots->items[j].path, p)) {
        seen = true;
        break;
      }
    if (seen) continue;
    if (roots->count == cap) {
      size_t ncap = cap ? cap * 2 : 16;
      DynSource *grown = realloc(roots->items, ncap * sizeof(*grown));
      if (!grown) { rc = 2; break; }
      roots->items = grown;
      cap = ncap;
    }
    if (!lsp_init_open_source(&roots->items[roots->count], p, &documents[i],
                              &documents[i] == requested, replacement, context))
      rc = 2;
    else
      ++roots->count;
  }
  if (rc) {
    dyn_sources_free(roots);
    return rc;
  }
  if (roots->count > 1)
    qsort(roots->items, roots->count, sizeof(*roots->items),
          lsp_root_source_compare);
  return 0;
}

static int lsp_load_semantic_project(LspDocument *documents, size_t count,
    LspDocument *requested, const char *replacement, const char *root,
    DynContext context, DynSources *project) {
  DynSources roots = {0};
  DynSource *override_items = calloc(count ? count : 1, sizeof(*override_items));
  if (!override_items) return 2;
  for (size_t i = 0; i < count; ++i) {
    bool is_req = &documents[i] == requested;
    const char *text = is_req ? replacement : documents[i].text;
    size_t len = is_req && replacement != requested->text
                     ? strlen(replacement)
                     : lsp_document_length(&documents[i]);
    override_items[i] = (DynSource){
        .path = (char *)lsp_file_path(documents[i].uri),
        .text = (char *)text,
        .length = len,
        .compact = (!is_req || replacement == requested->text) &&
                   documents[i].parsed_revision == documents[i].revision
                       ? documents[i].syntax : NULL,
        .context = context};
  }
  DynSources overrides = {.items = override_items, .count = count};
  int loaded = lsp_load_root_sources(documents, count, requested, replacement,
                                     root, context, &roots);
  if (!loaded) {
    /* Imports resolve from the directory, also for a lone program file. */
    char *directory = lsp_root_directory(root);
    DynModuleDepCache *dep_cache = NULL;
    if (requested && requested->analysis_cache) {
      if (!requested->analysis_cache->dep_cache) {
        requested->analysis_cache->dep_cache = dyn_module_dep_cache_create();
        requested->analysis_cache->dep_cache_free = dyn_module_dep_cache_free;
      }
      dep_cache = requested->analysis_cache->dep_cache;
    }
    loaded = directory
                 ? dyn_module_load_project_overlay_cached(
                       directory, &roots, &overrides, dep_cache, project)
                 : 2;
    free(directory);
  }
  free(override_items); dyn_sources_free(&roots);
  return loaded;
}

/* Diagnostics use independently retained module analyses. Cross-project
   navigation still requests a complete AST so reference/rename results remain
   complete. Unsupported interfaces or errors fall back to canonical analysis. */
typedef struct {
  DynSources project;
  DynInterface *interfaces;
  LspSemantic *modules;
  size_t *firsts, *counts, count;
  LspDiagnostics diagnostics;
} LspModuleAnalyses;
static bool lsp_same_module(const char *a, const char *b) {
  const char *x = strrchr(a, '/'), *y = strrchr(b, '/');
  size_t an = x ? (size_t)(x - a) : 0, bn = y ? (size_t)(y - b) : 0;
  return an == bn && !memcmp(a, b, an);
}
bool lsp_same_module_path(const char *a, const char *b) {
  return a && b && lsp_same_module(lsp_source_path(a), lsp_source_path(b));
}
static bool lsp_module_needs(const DynSources *project, size_t owner_first,
                             size_t dep_first) {
  const DynSource *owner = &project->items[owner_first];
  if (!owner->dependency_hash)
    return true;
  for (size_t i = 0; i < owner->dependency_count; ++i)
    if (owner->dependency_sources[i] == dep_first)
      return true;
  return false;
}
static bool lsp_module_owner_key(const char *path, const char *root,
                                 char owner[8200]) {
  char *dir = lsp_directory(path);
  if (!dir) return false;
  char module_path[4096] = "";
  char *root_dir = lsp_root_directory(root);
  /* As the rewrite computes it, from canonical paths. */
  char *canonical_dir = realpath(dir, NULL),
       *canonical_root = root_dir ? realpath(root_dir, NULL) : NULL;
  bool named = dyn_module_symbol_path(canonical_dir ? canonical_dir : dir,
                                      canonical_root ? canonical_root : root_dir,
                                      module_path, sizeof(module_path));
  free(canonical_dir);
  free(canonical_root);
  bool at_root = root_dir && !strcmp(dir, root_dir);
  free(root_dir);
  if (at_root || !named) strcpy(owner, "root");
  else snprintf(owner, 8200, "%s", module_path);
  free(dir);
  return true;
}
static void lsp_module_analyses_free(LspModuleAnalyses *all) {
  for (size_t i = 0; i < all->count; ++i) {
    if (all->interfaces) dyn_interface_free(&all->interfaces[i]);
    if (all->modules) lsp_semantic_free(&all->modules[i]);
  }
  free(all->interfaces); free(all->modules); free(all->firsts); free(all->counts);
  free(all->diagnostics.items);
  dyn_sources_free(&all->project); memset(all, 0, sizeof(*all));
}
static bool lsp_modular_errors_are_local(const LspDiagnostics *diags,
                                         const char *module_path) {
  if (!diags->count || diags->allocation_failed) return false;
  bool has_error = false;
  for (size_t i = 0; i < diags->count; ++i) {
    const LspDiagnostic *d = &diags->items[i];
    if (!d->path[0] || !lsp_same_module_path(d->path, module_path))
      return false;
    if (!strcmp(d->severity, "note") &&
        !strncmp(d->message, "in instance ", 12))
      return false;
    if (strstr(d->message, "is not Send") ||
        strstr(d->message, "compile-time callee contains errors"))
      return false;
    if (!strcmp(d->severity, "error"))
      has_error = true;
  }
  return has_error;
}
static bool lsp_module_analyses(LspModuleAnalyses *all, LspDocument *documents,
    size_t count, LspDocument *requested, const char *root) {
  DynAnalysisCache *cache = requested->analysis_cache;
  if (!cache || access(root, F_OK)) return false;
  static DynVetCasts no_casts = {.confirm = true};
  DynContext load_context = {.target = lsp_target_current(),
                             .work = lsp_work_current(),
                             .diagnostic = lsp_collect_diagnostic,
                             .diagnostic_data = &all->diagnostics,
                             .vet = true,
                             .include_tests =
                                 lsp_any_open_test(documents, count, requested),
                             .is_lsp = true,
                             .vet_casts = &no_casts,
                             .syntax_cache = &cache->syntax};
  if (lsp_load_semantic_project(documents, count, requested, requested->text,
                                 root, load_context, &all->project)) return false;
  size_t capacity = all->project.count;
  all->interfaces = calloc(capacity, sizeof(*all->interfaces));
  all->modules = calloc(capacity, sizeof(*all->modules));
  all->firsts = calloc(capacity, sizeof(*all->firsts));
  all->counts = calloc(capacity, sizeof(*all->counts));
  if (!all->interfaces || !all->modules || !all->firsts || !all->counts) return false;
  for (size_t first = 0; first < capacity;) {
    size_t end = first + 1;
    while (end < capacity && lsp_same_module(all->project.items[first].path,
                                            all->project.items[end].path)) ++end;
    size_t index = all->count++;
    all->firsts[index] = first; all->counts[index] = end - first;
    first = end;
  }
  bool *is_open = calloc(all->count ? all->count : 1, sizeof(*is_open));
  bool *needs_iface = calloc(all->count ? all->count : 1, sizeof(*needs_iface));
  if (!is_open || !needs_iface) {
    free(is_open); free(needs_iface);
    return false;
  }
  for (size_t i = 0; i < all->count; ++i) {
    const char *mpath = all->project.items[all->firsts[i]].path;
    for (size_t d = 0; d < count; ++d) {
      if (lsp_same_module(lsp_file_path(documents[d].uri), mpath)) {
        is_open[i] = true;
        break;
      }
    }
  }
  for (size_t o = 0; o < all->count; ++o) {
    if (!is_open[o]) continue;
    for (size_t i = 0; i < all->count; ++i) {
      if (i != o && lsp_module_needs(&all->project, all->firsts[o], all->firsts[i]))
        needs_iface[i] = true;
    }
  }
  for (size_t i = 0; i < all->count; ++i) {
    if (!needs_iface[i]) continue;
    DynSources slice = {.items = all->project.items + all->firsts[i], .count = all->counts[i]};
    if (!dyn_analysis_interface_get(cache, &slice, &all->interfaces[i])) {
      if (dyn_interface_build(&slice, &all->interfaces[i])) {
        free(is_open); free(needs_iface);
        return false;
      }
      dyn_analysis_interface_put(cache, &slice, &all->interfaces[i]);
    }
  }
  free(needs_iface);
  for (size_t i = 0; i < all->count; ++i) {
    if (!is_open[i]) continue;
    size_t first = all->firsts[i];
    const char *path = all->project.items[first].path;
    LspSemantic *semantic = &all->modules[i];
    if (dyn_interface_compose(&all->project, first, all->counts[i],
        all->interfaces, all->count, path, &semantic->source)) {
      free(is_open);
      return false;
    }
    DynAnalysisSnapshot *hit = dyn_analysis_module_get(cache, &semantic->source);
    if (hit) {
      dyn_source_free(&semantic->source); *semantic = lsp_snapshot_view(hit); continue;
    }
    char owner[8200];
    if (!lsp_module_owner_key(path, root, owner)) {
      free(is_open);
      return false;
    }
    char *main_path = dyn_path_join(root, "main.dyn");
    char *module_path = dyn_path_join(root, "module.dyn");
    size_t root_length = strlen(root);
    bool lone = root_length > 4 && !strcmp(root + root_length - 4, ".dyn");
    const char *entry = lone ? root
        : (main_path && !access(main_path, F_OK)) ? main_path
        : (module_path && !access(module_path, F_OK)) ? module_path
        : main_path ? main_path : "";
    LspDiagnostics module_diags = {0};
    semantic->source.context = (DynContext){
        .target = lsp_target_current(),
        .work = lsp_work_current(),
        .diagnostic = lsp_collect_diagnostic,
        .diagnostic_data = &module_diags,
        .vet = true,
        .vet_casts = &no_casts,
        .is_lsp = true,
        .syntax_cache = &cache->syntax};
    DynAnalysisResult result = dyn_analyze(&semantic->source, &semantic->ast,
        (DynAnalysisOptions){.recover = true, .owner_key = owner, .main_path = entry,
                             .skip_lowering = true});
    free(main_path);
    free(module_path);
    semantic->source.context.diagnostic = NULL;
    semantic->source.context.diagnostic_data = NULL;
    if (!result.parsed) {
      free(module_diags.items);
      free(is_open);
      return false;
    }
    semantic->ok = result.parsed;
    semantic->checked = result.checked;
    if (result.checked) {
      hit = dyn_analysis_module_put(cache, &semantic->source, &semantic->ast, result);
      if (hit) {
        hit->diagnostics = module_diags;
        *semantic = lsp_snapshot_view(hit);
      } else {
        semantic->diagnostics = module_diags;
      }
    } else if (all->count == 1 && !dyn_path_in_library(path)) {
      /* Single-module non-library project with semantic errors: reuse this
         analysis directly in cache->entries without running dyn_analyze twice. */
      DynAnalysisInput *inputs = calloc(count ? count : 1, sizeof(*inputs));
      if (inputs) {
        for (size_t k = 0; k < count; ++k)
          inputs[k] = (DynAnalysisInput){
              lsp_file_path(documents[k].uri), documents[k].text,
              lsp_document_length(&documents[k]), documents[k].revision,
              documents[k].content_hash};
        DynAnalysisSnapshot *existing = dyn_analysis_cache_get(cache, root, inputs, count);
        if (existing) {
          free(module_diags.items);
          lsp_semantic_free(semantic);
          *semantic = lsp_snapshot_view(existing);
        } else {
          LspDiagnostics combined = module_diags;
          bool combined_owned = false;
          if (all->diagnostics.count) {
            size_t total_d = all->diagnostics.count + module_diags.count;
            LspDiagnostic *items = malloc(total_d * sizeof(*items));
            if (items) {
              memcpy(items, all->diagnostics.items, all->diagnostics.count * sizeof(*items));
              if (module_diags.count)
                memcpy(items + all->diagnostics.count, module_diags.items,
                       module_diags.count * sizeof(*items));
              combined = (LspDiagnostics){
                  .items = items, .count = total_d, .capacity = total_d,
                  .allocation_failed = all->diagnostics.allocation_failed ||
                                       module_diags.allocation_failed};
              combined_owned = true;
            }
          }
          DynAnalysisSnapshot *snap = dyn_analysis_cache_put(
              cache, root, &all->project, inputs, count,
              &semantic->source, &semantic->ast, result, &combined);
          if (combined_owned) free(combined.items);
          if (snap) {
            free(module_diags.items);
            *semantic = lsp_snapshot_view(snap);
            all->diagnostics.count = 0;
          } else {
            semantic->diagnostics = module_diags;
          }
        }
        free(inputs);
      } else {
        semantic->diagnostics = module_diags;
      }
    } else if (all->count > 1 && !dyn_path_in_library(path) &&
               lsp_modular_errors_are_local(&module_diags, path)) {
      /* Multi-module project where all dependency interfaces built cleanly and
         every error is strictly local to this open module (no interface-stub
         generic/Send/comptime fallout): keep modular diagnostics directly. */
      semantic->diagnostics = module_diags;
    } else {
      free(module_diags.items);
      free(is_open);
      return false;
    }
  }
  free(is_open);
  return true;
}

static void lsp_emit_diagnostics(const LspDiagnostics *diagnostics,
                                 const LspDocument *document, char *body,
                                 size_t capacity, size_t *at, bool *comma) {
  const char *doc_path = lsp_file_path(document->uri);
  for (size_t i = 0; i < diagnostics->count && *at + 4096 < capacity; ++i) {
    const LspDiagnostic *item = &diagnostics->items[i];
    if (strcmp(item->path, document->uri) && strcmp(item->path, doc_path))
      continue;
    char *message = json_escape(item->message, strlen(item->message));
    if (!message)
      continue;
    unsigned line = item->line ? item->line - 1 : 0,
             column = item->column ? item->column - 1 : 0;
    unsigned end_line = item->end_line ? item->end_line - 1 : line,
             end_column =
                 item->end_column ? item->end_column - 1 : column + 1;
    char data[1024];
    LspFixAlso also = {item->also_line, item->also_column, item->also_end_line,
                       item->also_end_column, item->also};
    lsp_fix_data(data, sizeof(data), item->has_fix, item->fix_certain,
                 item->fix_line, item->fix_column, item->fix_end_line,
                 item->fix_end_column, item->replacement,
                 item->has_also ? &also : NULL);
    *at += (size_t)lsp_bounded_printf(
        body + *at, capacity - *at,
        "%s{\"range\":{\"start\":{\"line\":%u,\"character\":%u},\"end\":{"
        "\"line\":%u,\"character\":%u}},\"severity\":%u,\"source\":\"dyn\","
        "\"message\":\"%s\"%s}",
        *comma ? "," : "", line, column, end_line, end_column,
        !strcmp(item->severity, "error") ? 1u
        : !strcmp(item->severity, "note") ? 3u
        : 2u, message, data);
    *comma = true;
    free(message);
  }
}

static void lsp_publish_semantic_filtered(LspDocument *documents, size_t count,
                                          const char *only_root,
                                          const bool *dirty_docs) {
  if (!count)
    return;
  char **roots = calloc(count, sizeof(*roots));
  if (!roots)
    return;
  for (size_t i = 0; i < count; ++i) {
    bool is_lock = false;
    if (!lsp_is_manifest_uri(documents[i].uri, &is_lock))
      roots[i] = lsp_project_root(documents[i].uri);
  }
  DynAnalysisInput *all_inputs = calloc(count, sizeof(*all_inputs));
  if (all_inputs) {
    for (size_t i = 0; i < count; ++i)
      all_inputs[i] = (DynAnalysisInput){
          lsp_file_path(documents[i].uri), documents[i].text,
          lsp_document_length(&documents[i]), documents[i].revision,
          documents[i].content_hash};
  }
  for (size_t group = 0; group < count; ++group) {
    const char *root = roots[group];
    if (!root)
      continue;
    if (only_root && strcmp(root, only_root) != 0)
      continue;
    bool seen = false;
    for (size_t before = 0; before < group && !seen; ++before)
      seen = roots[before] && !strcmp(root, roots[before]);
    if (seen)
      continue;
    if (dirty_docs) {
      bool group_dirty = false;
      bool group_has_clean = false;
      for (size_t d = 0; d < count; ++d) {
        if (!roots[d] || strcmp(root, roots[d])) continue;
        if (dirty_docs[d]) group_dirty = true;
        if (!documents[d].syntax_too_deep &&
            !(lsp_tree(&documents[d]) && lsp_tree(&documents[d])->error_count))
          group_has_clean = true;
      }
      if (!group_dirty || !group_has_clean)
        continue;
    }
    LspModuleAnalyses modules = {0};
    LspSemantic semantic = {0};
    LspSemantic *fast_views = NULL;
    bool modular = false;
    bool fast_hit = false;
    DynAnalysisCache *group_cache = documents[group].analysis_cache;
    if (group_cache && all_inputs) {
      if (dyn_analysis_cache_has_root(group_cache, root)) {
        DynAnalysisSnapshot *snap =
            dyn_analysis_cache_get(group_cache, root, all_inputs, count);
        if (snap) {
          semantic = lsp_snapshot_view(snap);
          fast_hit = true;
        }
      } else {
        /* Try fingerprint-validated module bindings for every open doc in root
           so identical didChanges avoid reloading the project completely. */
        fast_views = calloc(count, sizeof(*fast_views));
        if (fast_views) {
          bool all_bound = true;
          for (size_t d = 0; d < count; ++d) {
            if (!roots[d] || strcmp(root, roots[d])) continue;
            const char *dp = lsp_file_path(documents[d].uri);
            /* Reuse an already-fetched snapshot for another open file in the same module. */
            DynAnalysisSnapshot *snap = NULL;
            for (size_t prev = 0; prev < d; ++prev) {
              if (fast_views[prev].snapshot &&
                  lsp_same_module(dp, lsp_file_path(documents[prev].uri))) {
                snap = fast_views[prev].snapshot;
                ++snap->references;
                break;
              }
            }
            if (!snap && dp && dp[0])
              snap = dyn_analysis_module_fast_get(group_cache, root, dp,
                                                  all_inputs, count);
            if (snap) {
              fast_views[d] = lsp_snapshot_view(snap);
            } else {
              all_bound = false;
              break;
            }
          }
          if (all_bound) {
            fast_hit = true;
          } else {
            for (size_t d = 0; d < count; ++d) lsp_semantic_free(&fast_views[d]);
            free(fast_views);
            fast_views = NULL;
          }
        }
      }
    }
    DynWork *work = lsp_work_current();
    if (!fast_hit) {
      modular = lsp_module_analyses(&modules, documents, count, &documents[group], root);
      if (modular) {
        semantic = (LspSemantic){.ok = true, .checked = true};
      } else if (!work || work->status == DYN_WORK_RUNNING) {
        if (modules.project.count > 0) {
          DynSources preloaded = modules.project;
          LspDiagnostics preloaded_diags = modules.diagnostics;
          modules.project = (DynSources){0};
          modules.diagnostics = (LspDiagnostics){0};
          semantic = lsp_semantic_project_with_loaded(
              documents, count, &documents[group], documents[group].text,
              &preloaded, &preloaded_diags);
        } else {
          semantic = lsp_semantic_project(documents, count, &documents[group],
                                          documents[group].text);
        }
        if ((!work || work->status == DYN_WORK_RUNNING) &&
            !semantic.ok && !dyn_path_is_directory(root)) {
          lsp_semantic_free(&semantic);
          semantic =
              lsp_semantic_build_related(documents, count, &documents[group]);
        }
      }
    }
    if (work && work->status != DYN_WORK_RUNNING) {
      if (fast_views) {
        for (size_t d = 0; d < count; ++d) lsp_semantic_free(&fast_views[d]);
        free(fast_views);
      }
      lsp_semantic_free(&semantic);
      lsp_module_analyses_free(&modules);
      break;
    }
    bool diag_oom = modular ? modules.diagnostics.allocation_failed
                            : semantic.diagnostics.allocation_failed;
    if (modular)
      for (size_t i = 0; i < modules.count; ++i)
        if (modules.modules[i].diagnostics.allocation_failed)
          diag_oom = true;
    if (fast_views)
      for (size_t d = 0; d < count; ++d)
        if (fast_views[d].diagnostics.allocation_failed)
          diag_oom = true;
    if (diag_oom)
      lsp_send("{\"jsonrpc\":\"2.0\",\"method\":\"window/logMessage\",\"params\":{\"type\":1,\"message\":\"Diagnostic allocation failed; results are incomplete\"}}");
    /* Bind once per unique (root, module_dir) rather than once per open file. */
    if (modular && !modules.diagnostics.count && all_inputs && group_cache) {
      for (size_t i = 0; i < modules.count; ++i) {
        if (!modules.modules[i].checked || !modules.modules[i].snapshot)
          continue;
        const char *mpath = modules.project.items[modules.firsts[i]].path;
        bool has_open_in_root = false;
        for (size_t d = 0; d < count; ++d) {
          if (roots[d] && !strcmp(root, roots[d]) &&
              lsp_same_module(lsp_file_path(documents[d].uri), mpath)) {
            has_open_in_root = true;
            break;
          }
        }
        if (has_open_in_root)
          dyn_analysis_module_bind(group_cache, root, mpath, &modules.project,
                                   all_inputs, count, modules.modules[i].snapshot);
      }
    }
    for (size_t d = 0; d < count; ++d) {
      if (!roots[d] || strcmp(root, roots[d]))
        continue;
      if (documents[d].parsed_revision != documents[d].revision)
        (void)lsp_document_parse(&documents[d]);
      if (documents[d].syntax_too_deep || (lsp_tree(&documents[d]) &&
          lsp_tree(&documents[d])->error_count)) {
        (void)lsp_publish_syntax(&documents[d]);
        continue;
      }
      char *uri = json_escape(documents[d].uri, strlen(documents[d].uri));
      char *body = uri ? malloc(strlen(uri) + 64 * 512 + 256) : NULL;
      if (!body) {
        free(uri);
        continue;
      }
      char version_field[64] = "";
      if (documents[d].has_version)
        snprintf(version_field, sizeof(version_field), ",\"version\":%lld", (long long)documents[d].version);
      size_t capacity = strlen(uri) + 64 * 512 + 256;
      size_t at = (size_t)lsp_bounded_printf(
          body, capacity,
          "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/"
          "publishDiagnostics\",\"params\":{\"uri\":\"%s\"%s,\"diagnostics\":[",
          uri, version_field);
      bool comma = false;
      const LspSemantic *view = fast_views ? &fast_views[d] : &semantic;
      if (modular)
        for (size_t i = 0; i < modules.count; ++i)
          if (lsp_same_module(lsp_file_path(documents[d].uri),
                              modules.project.items[modules.firsts[i]].path)) {
            view = &modules.modules[i]; break;
          }
      if (modular) {
        lsp_emit_diagnostics(&modules.diagnostics, &documents[d], body,
                             capacity, &at, &comma);
        if (view != &semantic)
          lsp_emit_diagnostics(&view->diagnostics, &documents[d], body,
                               capacity, &at, &comma);
      } else {
        lsp_emit_diagnostics(&view->diagnostics, &documents[d], body,
                             capacity, &at, &comma);
      }
      LspImport imports[LSP_MAX_IMPORTS];
      size_t import_count = lsp_imports(&documents[d], imports, LSP_MAX_IMPORTS);
      LspUsage usage = lsp_usage_build(documents, count, &documents[d], view,
                                       imports, import_count);
      const ExpSnapshotTree *tree = lsp_tree(&documents[d]);
      for (size_t i = 0; i < import_count && at + 4096 < capacity; ++i)
        if (tree && !lsp_usage_count(&usage, imports[i].alias)) {
          DynPoint a = lsp_point(&documents[d], imports[i].has_alias ? imports[i].alias_start : imports[i].start),
                   b = lsp_point(&documents[d], imports[i].has_alias ? imports[i].alias_end : imports[i].end);
          char *escaped_path = json_escape(imports[i].path, strlen(imports[i].path));
          char *escaped_alias = json_escape(imports[i].alias, strlen(imports[i].alias));
          if (!escaped_path || !escaped_alias) { free(escaped_path); free(escaped_alias); continue; }
          at += (size_t)lsp_bounded_printf(
              body + at, capacity - at,
              "%s{\"range\":{\"start\":{\"line\":%u,\"character\":%u},\"end\":{"
              "\"line\":%u,\"character\":%u}},\"severity\":2,\"source\":"
              "\"dyn\",\"code\":\"unused-use\",\"message\":\"unused use '%s' "
              "(alias '%s')\"}",
              comma ? "," : "", a.row, a.column, b.row, b.column,
              escaped_path, escaped_alias);
          free(escaped_path); free(escaped_alias);
          comma = true;
        }
      if (tree)
        lsp_unused_nodes(tree, &documents[d], &usage, body, capacity, &at,
                         &comma);
      lsp_usage_free(&usage);
      lsp_bounded_printf(body + at, capacity - at, "]}}");
      lsp_send(body);
      free(body);
      free(uri);
    }
    if (fast_views) {
      for (size_t d = 0; d < count; ++d) lsp_semantic_free(&fast_views[d]);
      free(fast_views);
    }
    lsp_semantic_free(&semantic);
    lsp_module_analyses_free(&modules);
  }
  free(all_inputs);
  for (size_t i = 0; i < count; ++i)
    free(roots[i]);
  free(roots);
}

void lsp_publish_semantic(LspDocument *documents, size_t count) {
  lsp_publish_semantic_filtered(documents, count, NULL, NULL);
}

void lsp_publish_semantic_root(LspDocument *documents, size_t count,
                               const char *only_root) {
  lsp_publish_semantic_filtered(documents, count, only_root, NULL);
}

void lsp_publish_semantic_dirty(LspDocument *documents, size_t count,
                                const bool *dirty_docs) {
  lsp_publish_semantic_filtered(documents, count, NULL, dirty_docs);
}

void lsp_ignore_diagnostic(const char *a, const char *b, unsigned c, unsigned d,
                           unsigned e, unsigned f, const char *g, void *h) {
  (void)a;
  (void)b;
  (void)c;
  (void)d;
  (void)e;
  (void)f;
  (void)g;
  (void)h;
}

LspSemantic lsp_semantic_build(LspDocument *documents, size_t count) {
  LspSemantic semantic = {0};
  DynSource *items = calloc(count ? count : 1, sizeof(*items));
  if (!items) return semantic;
  for (size_t i = 0; i < count; ++i)
    items[i] = (DynSource){.path = documents[i].uri,
                           .context = {.target = lsp_target_current(),
                                       .work = lsp_work_current()},
                           .text = documents[i].text,
                           .length = lsp_document_length(&documents[i]),
                           .compact = documents[i].parsed_revision == documents[i].revision
                                          ? documents[i].syntax : NULL};
  DynSources sources = {.items = items, .count = count};
  int merged = dyn_sources_merge(&sources, "<lsp>", &semantic.source);
  free(items);
  if (merged) return semantic;
  semantic.source.context.diagnostic = lsp_collect_diagnostic;
  semantic.source.context.diagnostic_data = &semantic.diagnostics;
  DynAnalysisResult analysis = dyn_analyze(
      &semantic.source, &semantic.ast,
      (DynAnalysisOptions){.recover = true, .skip_lowering = true});
  semantic.source.context.diagnostic = NULL;
  semantic.source.context.diagnostic_data = NULL;
  semantic.ok = analysis.parsed;
  semantic.checked = analysis.checked;
  return semantic;
}

LspSemantic lsp_semantic_build_related(LspDocument *documents, size_t count,
                                       LspDocument *requested) {
  LspDocument *related = calloc(count ? count : 1, sizeof(*related));
  if (!related) return (LspSemantic){0};
  size_t related_count = 0;
  char *root = lsp_project_root(requested->uri);
  for (size_t i = 0; i < count; ++i) {
    char *candidate = lsp_project_root(documents[i].uri);
    bool same = root && candidate && !strcmp(root, candidate);
    free(candidate);
    if (same)
      related[related_count++] = documents[i];
  }
  free(root);
  LspSemantic result = lsp_semantic_build(related, related_count);
  free(related);
  return result;
}

static LspSemantic lsp_snapshot_view(DynAnalysisSnapshot *snapshot) {
  return (LspSemantic){.source = snapshot->source,
                       .ast = snapshot->ast,
                       .ok = snapshot->result.parsed,
                       .checked = snapshot->result.checked,
                       .snapshot = snapshot,
                       .diagnostics = snapshot->diagnostics};
}

/* Speculative completion probe fast-path: compose only the edited module
   against cached DynInterfaces for all sibling/imported modules, avoiding a
   full monolithic merge+typecheck of large projects (e.g. DNA). */
static bool lsp_semantic_module_probe(DynSources *project,
                                      LspDocument *requested, const char *root,
                                      DynContext context,
                                      LspSemantic *semantic) {
  DynAnalysisCache *cache = requested->analysis_cache;
  if (!cache || project->count < 2)
    return false;
  const char *req_path = lsp_file_path(requested->uri);
  if (!req_path || !req_path[0])
    return false;
  size_t capacity = project->count;
  DynInterface *interfaces = calloc(capacity, sizeof(*interfaces));
  size_t *firsts = calloc(capacity, sizeof(*firsts));
  size_t *counts = calloc(capacity, sizeof(*counts));
  if (!interfaces || !firsts || !counts) {
    free(interfaces); free(firsts); free(counts);
    return false;
  }
  size_t mod_count = 0, target_mod = SIZE_MAX;
  bool ok = true;
  for (size_t first = 0; first < capacity && ok;) {
    size_t end = first + 1;
    while (end < capacity && lsp_same_module(project->items[first].path,
                                             project->items[end].path))
      ++end;
    size_t idx = mod_count++;
    firsts[idx] = first;
    counts[idx] = end - first;
    if (lsp_same_module(project->items[first].path, req_path))
      target_mod = idx;
    first = end;
  }
  if (mod_count < 2 || target_mod == SIZE_MAX) {
    free(interfaces); free(firsts); free(counts);
    return false;
  }
  for (size_t i = 0; i < mod_count && ok; ++i) {
    if (i == target_mod ||
        !lsp_module_needs(project, firsts[target_mod], firsts[i]))
      continue;
    DynSources slice = {.items = project->items + firsts[i], .count = counts[i]};
    if (!dyn_analysis_interface_get(cache, &slice, &interfaces[i])) {
      if (dyn_interface_build(&slice, &interfaces[i]))
        ok = false;
      else
        dyn_analysis_interface_put(cache, &slice, &interfaces[i]);
    }
  }
  bool analyzed = false;
  if (ok) {
    const char *path = project->items[firsts[target_mod]].path;
    if (dyn_interface_compose(project, firsts[target_mod], counts[target_mod],
                              interfaces, mod_count, path,
                              &semantic->source) == 0) {
      char owner[8200] = "root";
      (void)lsp_module_owner_key(path, root, owner);
      size_t root_length = strlen(root);
      char *entry = root_length > 4 && !strcmp(root + root_length - 4, ".dyn")
                        ? strdup(root)
                        : dyn_path_join(root, "main.dyn");
      semantic->source.context = context;
      DynAnalysisResult analysis = dyn_analyze(
          &semantic->source, &semantic->ast,
          (DynAnalysisOptions){.recover = true,
                               .owner_key = owner,
                               .main_path = entry ? entry : "",
                               .skip_lowering = true});
      free(entry);
      semantic->source.context.diagnostic = NULL;
      semantic->source.context.diagnostic_data = NULL;
      if (analysis.parsed) {
        semantic->ok = analysis.parsed;
        semantic->checked = analysis.checked;
        analyzed = true;
      } else {
        lsp_semantic_free(semantic);
      }
    }
  }
  for (size_t i = 0; i < mod_count; ++i)
    dyn_interface_free(&interfaces[i]);
  free(interfaces); free(firsts); free(counts);
  return analyzed;
}

LspSemantic lsp_semantic_module_cached(LspDocument *documents, size_t count,
                                       LspDocument *requested) {
  LspSemantic semantic = {0};
  DynAnalysisCache *cache = requested ? requested->analysis_cache : NULL;
  if (!cache)
    return semantic;
  char *root = lsp_project_root(requested->uri);
  if (!root)
    return semantic;
  const char *req_path = lsp_file_path(requested->uri);
  DynAnalysisInput *inputs = calloc(count ? count : 1, sizeof(*inputs));
  if (!inputs) {
    free(root);
    return semantic;
  }
  for (size_t i = 0; i < count; ++i)
    inputs[i] =
        (DynAnalysisInput){lsp_file_path(documents[i].uri), documents[i].text,
                           lsp_document_length(&documents[i]), documents[i].revision,
                           documents[i].content_hash};
  if (dyn_analysis_cache_has_root(cache, root)) {
    DynAnalysisSnapshot *snapshot =
        dyn_analysis_cache_get(cache, root, inputs, count);
    if (snapshot) {
      free(inputs);
      free(root);
      return lsp_snapshot_view(snapshot);
    }
  }
  if (req_path && req_path[0]) {
    DynAnalysisSnapshot *snapshot =
        dyn_analysis_module_fast_get(cache, root, req_path, inputs, count);
    if (snapshot) {
      free(inputs);
      free(root);
      return lsp_snapshot_view(snapshot);
    }
  }
  free(inputs);
  free(root);
  return semantic;
}

/* Interactive single-module semantic view: reuses retained modular snapshots
   from cache->modules (via fingerprint binding or direct composed lookup) so
   edits do not trigger a second whole-project monolithic analysis. Falls back
   to lsp_semantic_project when modular analysis is unavailable. */
LspSemantic lsp_semantic_module(LspDocument *documents, size_t count,
                                LspDocument *requested) {
  LspSemantic semantic = {0};
  DynAnalysisCache *cache = requested ? requested->analysis_cache : NULL;
  if (!cache)
    return requested ? lsp_semantic_project(documents, count, requested,
                                            requested->text)
                     : semantic;
  char *root = lsp_project_root(requested->uri);
  if (!root)
    return semantic;
  const char *req_path = lsp_file_path(requested->uri);
  DynAnalysisInput *inputs = calloc(count ? count : 1, sizeof(*inputs));
  if (!inputs) {
    free(root);
    return semantic;
  }
  for (size_t i = 0; i < count; ++i)
    inputs[i] =
        (DynAnalysisInput){lsp_file_path(documents[i].uri), documents[i].text,
                           lsp_document_length(&documents[i]), documents[i].revision,
                           documents[i].content_hash};
  if (dyn_analysis_cache_has_root(cache, root)) {
    DynAnalysisSnapshot *snapshot =
        dyn_analysis_cache_get(cache, root, inputs, count);
    if (snapshot) {
      free(inputs);
      free(root);
      return lsp_snapshot_view(snapshot);
    }
  }
  if (req_path && req_path[0]) {
    DynAnalysisSnapshot *snapshot =
        dyn_analysis_module_fast_get(cache, root, req_path, inputs, count);
    if (snapshot) {
      free(inputs);
      free(root);
      return lsp_snapshot_view(snapshot);
    }
  }
  if (access(root, F_OK) || !req_path || !req_path[0]) {
    free(inputs);
    free(root);
    return semantic;
  }
  DynSources project = {0};
  static DynVetCasts no_casts = {.confirm = true};
  DynContext context = {.target = lsp_target_current(),
                        .work = lsp_work_current(),
                        .diagnostic = lsp_ignore_diagnostic,
                        .vet = true,
                        .include_tests =
                            lsp_any_open_test(documents, count, requested),
                        .vet_casts = &no_casts,
                        .is_lsp = true,
                        .syntax_cache = &cache->syntax};
  if (lsp_load_semantic_project(documents, count, requested, requested->text,
                                root, context, &project) == 0 &&
      project.count > 0) {
    size_t capacity = project.count;
    DynInterface *interfaces = calloc(capacity, sizeof(*interfaces));
    size_t *firsts = calloc(capacity, sizeof(*firsts));
    size_t *counts = calloc(capacity, sizeof(*counts));
    if (interfaces && firsts && counts) {
      size_t mod_count = 0, target_mod = SIZE_MAX;
      for (size_t first = 0; first < capacity;) {
        size_t end = first + 1;
        while (end < capacity && lsp_same_module(project.items[first].path,
                                                 project.items[end].path))
          ++end;
        size_t idx = mod_count++;
        firsts[idx] = first;
        counts[idx] = end - first;
        if (lsp_same_module(project.items[first].path, req_path))
          target_mod = idx;
        first = end;
      }
      bool ok = target_mod != SIZE_MAX;
      for (size_t i = 0; i < mod_count && ok; ++i) {
        if (i == target_mod ||
            !lsp_module_needs(&project, firsts[target_mod], firsts[i]))
          continue;
        DynSources slice = {.items = project.items + firsts[i], .count = counts[i]};
        if (!dyn_analysis_interface_get(cache, &slice, &interfaces[i])) {
          if (dyn_interface_build(&slice, &interfaces[i]))
            ok = false;
          else
            dyn_analysis_interface_put(cache, &slice, &interfaces[i]);
        }
      }
      if (ok) {
        const char *path = project.items[firsts[target_mod]].path;
        if (dyn_interface_compose(&project, firsts[target_mod],
                                  counts[target_mod], interfaces, mod_count,
                                  path, &semantic.source) == 0) {
          DynAnalysisSnapshot *hit =
              dyn_analysis_module_get(cache, &semantic.source);
          if (hit) {
            dyn_source_free(&semantic.source);
            dyn_analysis_module_bind(cache, root, req_path, &project, inputs,
                                     count, hit);
            semantic = lsp_snapshot_view(hit);
          } else {
            char owner[8200] = "root";
            (void)lsp_module_owner_key(path, root, owner);
            size_t root_length = strlen(root);
            char *entry =
                root_length > 4 && !strcmp(root + root_length - 4, ".dyn")
                    ? strdup(root)
                    : dyn_path_join(root, "main.dyn");
            LspDiagnostics module_diags = {0};
            semantic.source.context = (DynContext){
                .target = lsp_target_current(),
                .work = lsp_work_current(),
                .diagnostic = lsp_collect_diagnostic,
                .diagnostic_data = &module_diags,
                .vet = true,
                .vet_casts = &no_casts,
                .is_lsp = true,
                .syntax_cache = &cache->syntax};
            DynAnalysisResult analysis = dyn_analyze(
                &semantic.source, &semantic.ast,
                (DynAnalysisOptions){.recover = true,
                                     .owner_key = owner,
                                     .main_path = entry ? entry : "",
                                     .skip_lowering = true});
            free(entry);
            semantic.source.context.diagnostic = NULL;
            semantic.source.context.diagnostic_data = NULL;
            if (analysis.checked) {
              semantic.ok = analysis.parsed;
              semantic.checked = analysis.checked;
              hit = dyn_analysis_module_put(cache, &semantic.source,
                                            &semantic.ast, analysis);
              if (hit) {
                hit->diagnostics = module_diags;
                dyn_analysis_module_bind(cache, root, req_path, &project,
                                         inputs, count, hit);
                semantic = lsp_snapshot_view(hit);
              } else {
                semantic.diagnostics = module_diags;
              }
            } else if (analysis.parsed) {
              free(module_diags.items);
              semantic.ok = true;
              semantic.checked = false;
            } else {
              free(module_diags.items);
              lsp_semantic_free(&semantic);
            }
          }
        }
      }
      for (size_t i = 0; i < mod_count; ++i)
        dyn_interface_free(&interfaces[i]);
    }
    free(interfaces);
    free(firsts);
    free(counts);
  }
  free(inputs);
  free(root);
  if (semantic.ok) {
    dyn_sources_free(&project);
    return semantic;
  }
  lsp_semantic_free(&semantic);
  DynWork *work = lsp_work_current();
  if (work && work->status != DYN_WORK_RUNNING) {
    dyn_sources_free(&project);
    return (LspSemantic){0};
  }
  if (project.count > 0)
    return lsp_semantic_project_with_loaded(documents, count, requested,
                                            requested->text, &project, NULL);
  dyn_sources_free(&project);
  return lsp_semantic_project(documents, count, requested, requested->text);
}

static LspSemantic lsp_semantic_project_with_loaded(
    LspDocument *documents, size_t count, LspDocument *requested,
    const char *replacement, DynSources *preloaded,
    LspDiagnostics *preloaded_diags) {
  LspSemantic semantic = {0};
  char *root = lsp_project_root(requested->uri);
  if (!root) {
    if (preloaded) dyn_sources_free(preloaded);
    if (preloaded_diags) free(preloaded_diags->items);
    return semantic;
  }
  DynAnalysisInput *inputs = calloc(count ? count : 1, sizeof(*inputs));
  if (!inputs) {
    free(root);
    if (preloaded) dyn_sources_free(preloaded);
    if (preloaded_diags) free(preloaded_diags->items);
    return semantic;
  }
  for (size_t i = 0; i < count; ++i)
    inputs[i] =
        (DynAnalysisInput){lsp_file_path(documents[i].uri), documents[i].text,
                           lsp_document_length(&documents[i]), documents[i].revision,
                           documents[i].content_hash};
  bool cacheable =
      requested->analysis_cache && !strcmp(replacement, requested->text);
  if (cacheable) {
    DynAnalysisSnapshot *snapshot =
        dyn_analysis_cache_get(requested->analysis_cache, root, inputs, count);
    if (snapshot) {
      free(inputs);
      free(root);
      if (preloaded) dyn_sources_free(preloaded);
      if (preloaded_diags) free(preloaded_diags->items);
      return lsp_snapshot_view(snapshot);
    }
  }
  if (!preloaded && access(root, F_OK)) {
    free(inputs);
    free(root);
    if (preloaded_diags) free(preloaded_diags->items);
    return semantic;
  }
  DynSources project = {0};
  LspDiagnostics diagnostics = {0};
  if (preloaded_diags) {
    diagnostics = *preloaded_diags;
    *preloaded_diags = (LspDiagnostics){0};
  }
  /* A confirm-mode collector with no candidates reports no casts: the cast
     check needs every target, so it runs in dyn vet, not on each edit. */
  static DynVetCasts no_casts = {.confirm = true};
  // Editors show vet findings as warnings, as gopls does. Speculative
  // completion probes (!cacheable) skip vet and keep syntax_cache read-only
  // so they never evict the real document's parsed tree.
  DynContext context = {.target = lsp_target_current(), .work = lsp_work_current(),
                        .diagnostic = cacheable ? lsp_collect_diagnostic : lsp_ignore_diagnostic,
                        .diagnostic_data = cacheable ? &diagnostics : NULL,
                        .vet = cacheable, .vet_casts = &no_casts,
                        .include_tests =
                            lsp_any_open_test(documents, count, requested),
                        .is_lsp = true,
                        .syntax_cache = requested->analysis_cache
                            ? &requested->analysis_cache->syntax : NULL,
                        .syntax_cache_readonly = !cacheable};
  int loaded = 0;
  if (preloaded) {
    project = *preloaded;
    *preloaded = (DynSources){0};
  } else {
    loaded = lsp_load_semantic_project(documents, count, requested, replacement,
                                       root, context, &project);
  }
  if (!loaded && !cacheable &&
      lsp_semantic_module_probe(&project, requested, root, context, &semantic)) {
    free(inputs);
    dyn_sources_free(&project);
    free(root);
    return semantic;
  }
  if (!loaded &&
      dyn_sources_merge(&project, "<lsp-completion>", &semantic.source) == 0) {
    semantic.source.context = context;
    char *main_path = dyn_path_join(root, "main.dyn");
    char *module_path = dyn_path_join(root, "module.dyn");
    size_t root_length = strlen(root);
    bool lone = root_length > 4 && !strcmp(root + root_length - 4, ".dyn");
    const char *entry = lone ? root : main_path && !access(main_path, F_OK) ? main_path
                        : module_path && !access(module_path, F_OK)
                            ? module_path
                            : "";
    DynAnalysisResult analysis =
        dyn_analyze(&semantic.source, &semantic.ast,
                    (DynAnalysisOptions){.recover = true,
                                         .main_path = entry,
                                         .lazy_library = true,
                                         .skip_lowering = true});
    free(main_path);
    free(module_path);
    semantic.source.context.diagnostic = NULL;
    semantic.source.context.diagnostic_data = NULL;
    semantic.ok = analysis.parsed;
    semantic.checked = analysis.checked;
    if (cacheable) {
      DynAnalysisSnapshot *snapshot = dyn_analysis_cache_put(
          requested->analysis_cache, root, &project, inputs, count,
          &semantic.source, &semantic.ast, analysis, &diagnostics);
      if (snapshot) {
        free(diagnostics.items);
        diagnostics = (LspDiagnostics){0};
        semantic = lsp_snapshot_view(snapshot);
      }
    }
  }
  if (!semantic.snapshot) semantic.diagnostics = diagnostics;
  free(inputs);
  dyn_sources_free(&project);
  free(root);
  semantic.source.context.diagnostic = NULL;
  semantic.source.context.diagnostic_data = NULL;
  return semantic;
}

LspSemantic lsp_semantic_project(LspDocument *documents, size_t count,
                                 LspDocument *requested,
                                 const char *replacement) {
  return lsp_semantic_project_with_loaded(documents, count, requested,
                                          replacement, NULL, NULL);
}

void lsp_semantic_free(LspSemantic *semantic) {
  if (semantic->snapshot) {
    dyn_analysis_snapshot_release(semantic->snapshot);
    memset(semantic, 0, sizeof(*semantic));
    return;
  }
  dyn_ast_program_free(&semantic->ast);
  dyn_source_free(&semantic->source);
  free(semantic->diagnostics.items);
  memset(semantic, 0, sizeof(*semantic));
}

bool lsp_semantic_offset(LspSemantic *semantic, LspDocument *document,
                         size_t line, size_t character, uint32_t *offset) {
  const char *word = NULL;
  size_t length = 0;
  if (!identifier_at(document->text, line, character, &word, &length))
    return false;
  const char *row = document->text;
  for (size_t i = 0; i < line; ++i) {
    row = strchr(row, '\n');
    if (!row)
      return false;
    ++row;
  }
  size_t column = (size_t)(word - row),
         original = (size_t)(word - document->text);
  for (size_t i = 0; i < semantic->source.map_count; ++i) {
    DynSourceMap *map = &semantic->source.maps[i];
    if (strcmp(map->path, document->uri) &&
        strcmp(map->path, lsp_file_path(document->uri)))
      continue;
    if (original <= map->end - map->start) {
      *offset = (uint32_t)(map->start + original);
      return true;
    }
  }
  for (size_t i = 0; i + length <= semantic->source.length; ++i)
    if (!memcmp(semantic->source.text + i, word, length) &&
        (i == 0 || !(isalnum((unsigned char)semantic->source.text[i - 1]) ||
                     semantic->source.text[i - 1] == '_')) &&
        (i + length == semantic->source.length ||
         !(isalnum((unsigned char)semantic->source.text[i + length]) ||
           semantic->source.text[i + length] == '_'))) {
      const char *path = NULL;
      unsigned found_line = 0, found_column = 0;
      dyn_source_location(&semantic->source, i, &path, &found_line,
                          &found_column);
      if (path &&
          (!strcmp(path, document->uri) ||
           !strcmp(path, lsp_file_path(document->uri))) &&
          found_line == line + 1 && found_column == column + 1) {
        *offset = (uint32_t)i;
        return true;
      }
    }
  return false;
}
