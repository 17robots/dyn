#define _POSIX_C_SOURCE 200809L
#include "lsp_internal.h"
#include "builtins.h"

static const unsigned lsp_completion_kinds[] = {3, 22, 13, 25, 21, 6};
typedef struct {
  const char *import_path, *prefix;
  char *body;
  size_t capacity, *at;
  bool *comma;
  size_t emitted, max_results, insert_line;
} LspAutoImport;
static void lsp_completion_packages(const char *directory, char *body,
                                    size_t capacity, size_t *at, bool *comma);
static void lsp_completion_namespace(const char *label, char *body,
                                     size_t capacity, size_t *at, bool *comma);
static void lsp_completion_imports(const LspDocument *document,
                                   const char *typed, char *body,
                                   size_t capacity, size_t *at, bool *comma);
static bool lsp_completion_has_label(const char *body, size_t length,
                                     const char *label, size_t label_length);
static bool lsp_auto_import_declaration(const char *name, size_t length,
                                        DynDeclarationKind kind, void *context);
static void lsp_completion_auto_imports(const LspDocument *document,
                                        const char *prefix, char *body,
                                        size_t capacity, size_t *at,
                                        bool *comma);
static void lsp_call_snippet(const char *name, size_t name_length,
                             DynNode declaration, const char *source, char *out,
                             size_t capacity);
static void lsp_completion_decls_tree(const char *text,
                                      const ExpSnapshotTree *snap_tree,
                                      bool public_only, char *body,
                                      size_t capacity, size_t *at,
                                      bool *comma);
static void lsp_completion_module(LspDocument *documents, size_t count,
                                  LspDocument *requested,
                                  const char *directory, bool public_only,
                                  char *body, size_t capacity, size_t *at,
                                  bool *comma);
static bool lsp_completion_import_prefix(const char *row, const char *cursor,
                                         char *out, size_t capacity);
static void lsp_completion_type_fields(LspSemantic *semantic, DynType type,
                                       char *body, size_t capacity, size_t *at,
                                       bool *comma);
static void lsp_completion_fields(LspDocument *documents, size_t count,
                                  const char *name, char *body, size_t capacity,
                                  size_t *at, bool *comma);
static void lsp_completion_expression_fields(
    LspDocument *documents, size_t count, LspDocument *requested, size_t line,
    size_t character, const char *qualifier, bool *had_semantic, char *body,
    size_t capacity, size_t *at, bool *comma);
static void lsp_completion_locals(LspDocument *documents, size_t count,
                                  LspDocument *requested, size_t line,
                                  size_t character, char *body, size_t capacity,
                                  size_t *at, bool *comma);
static void lsp_completion_struct_fields(LspDocument *documents, size_t count,
                                         LspDocument *requested, size_t line,
                                         size_t character, char *body,
                                         size_t capacity, size_t *at,
                                         bool *comma);
static void lsp_completion_enum_items(LspSemantic *semantic, uint32_t index,
                                      const char *prefix, char *body,
                                      size_t capacity, size_t *at,
                                      bool *comma);
static void lsp_completion_enum_variants(LspDocument *documents, size_t count,
                                         LspDocument *requested,
                                         const char *name, const char *prefix,
                                         char *body, size_t capacity,
                                         size_t *at, bool *comma);
static void lsp_completion_expected_enum(LspDocument *documents, size_t count,
                                         LspDocument *requested, size_t line,
                                         size_t character, char *body,
                                         size_t capacity, size_t *at,
                                         bool *comma);
static bool lsp_completion_shorthand_enum(LspDocument *documents, size_t count,
                                          LspDocument *requested, size_t line,
                                          size_t character, char *body,
                                          size_t capacity, size_t *at,
                                          bool *comma);
static bool lsp_type_name(DynNode node, const char *text, char *out,
                          size_t capacity);
static bool lsp_expected_enum_name(LspDocument *documents, size_t count,
                                   LspDocument *requested, size_t line,
                                   size_t character, char *out,
                                   size_t capacity);

bool lsp_import_path_representable(const char *path) {
  for (const unsigned char *p = (const unsigned char *)path; *p; ++p)
    if (*p < 32 || *p == '"' || *p == '\\') return false;
  return true;
}

static void lsp_completion_packages(const char *directory, char *body,
                                    size_t capacity, size_t *at, bool *comma) {
  DIR *dir = opendir(directory);
  if (!dir)
    return;
  struct dirent *entry;
  while (lsp_work_step(1) && (entry = readdir(dir))) {
    if (entry->d_name[0] == '.' || !lsp_import_path_representable(entry->d_name))
      continue;
    char *path = dyn_path_join(directory, entry->d_name);
    if (!path || !dyn_path_is_directory(path) ||
        !lsp_directory_contains_dyn(path, 0)) {
      free(path);
      continue;
    }
    bool package = lsp_directory_has_dyn(path);
    *at += (size_t)lsp_bounded_printf(
        body + *at, capacity - *at,
        "%s{\"label\":\"%s\",\"kind\":19,\"detail\":\"Dyn "
        "%s\",\"insertText\":\"%s\"}",
        *comma ? "," : "", entry->d_name, package ? "package" : "package group",
        entry->d_name);
    *comma = true;
    free(path);
  }
  closedir(dir);
}

static void lsp_completion_namespace(const char *label, char *body,
                                     size_t capacity, size_t *at, bool *comma) {
  *at +=
      (size_t)lsp_bounded_printf(body + *at, capacity - *at,
                                 "%s{\"label\":\"%s\",\"kind\":19,\"detail\":"
                                 "\"Dyn package root\",\"insertText\":\"%s\"}",
                                 *comma ? "," : "", label, label);
  *comma = true;
}

static void lsp_completion_sdk_by_name(const char *directory, const char *import_path,
                                       const char *typed, size_t typed_len, char *body,
                                       size_t capacity, size_t *at, bool *comma, unsigned depth) {
  if (depth > 6 || *at + 512 >= capacity) return;
  if (depth > 0 && lsp_directory_has_dyn(directory)) {
    const char *base = strrchr(import_path, '/');
    base = base ? base + 1 : import_path;
    const char *after_root = strchr(import_path, '/');
    after_root = after_root ? after_root + 1 : import_path;
    if (!strncasecmp(base, typed, typed_len) || !strncasecmp(after_root, typed, typed_len)) {
      *at += (size_t)lsp_bounded_printf(
          body + *at, capacity - *at,
          "%s{\"label\":\"%s\",\"kind\":19,\"detail\":\"Dyn SDK module\",\"insertText\":\"%s\"}",
          *comma ? "," : "", import_path, import_path);
      *comma = true;
    }
  }
  DIR *dir = opendir(directory);
  if (!dir) return;
  struct dirent *entry;
  while (lsp_work_step(1) && *at + 512 < capacity && (entry = readdir(dir))) {
    if (entry->d_name[0] == '.' || !lsp_import_path_representable(entry->d_name)) continue;
    char *path = dyn_path_join(directory, entry->d_name);
    if (!path || !dyn_path_is_directory(path)) { free(path); continue; }
    char child[1024];
    int n = snprintf(child, sizeof(child), "%s/%s", import_path, entry->d_name);
    if (n > 0 && (size_t)n < sizeof(child))
      lsp_completion_sdk_by_name(path, child, typed, typed_len, body, capacity, at, comma, depth + 1);
    free(path);
  }
  closedir(dir);
}

static void lsp_completion_imports(const LspDocument *document,
                                   const char *typed, char *body,
                                   size_t capacity, size_t *at, bool *comma) {
  char *project = lsp_project_root(document->uri),
       *workspace = lsp_workspace_root(document->uri),
       *current = lsp_directory(lsp_file_path(document->uri));
  char *directory = NULL;
  if (!*typed) {
    for (size_t i = 0; i < LSP_LIBRARY_COUNT; ++i)
      lsp_completion_namespace(lsp_library_names[i], body, capacity, at, comma);
    *at += (size_t)lsp_bounded_printf(
        body + *at, capacity - *at,
        "%s{\"label\":\".\",\"kind\":19,\"insertText\":\".\"}",
        *comma ? "," : "");
    *comma = true;
    const char *outer = workspace ? workspace : project;
    if (current && outer && strcmp(current, outer)) {
      *at += (size_t)lsp_bounded_printf(
          body + *at, capacity - *at,
          ",{\"label\":\"..\",\"kind\":19,\"insertText\":\"..\"}");
    }
    directory = project ? strdup(project) : NULL;
  } else {
    const char *slash = strrchr(typed, '/');
    size_t library = LSP_LIBRARY_COUNT;
    for (size_t i = 0; i < LSP_LIBRARY_COUNT; ++i) {
      size_t n = strlen(lsp_library_names[i]);
      if (!strncmp(typed, lsp_library_names[i], n) && (slash ? slash == typed + n : !typed[n]))
        library = i;
    }
    if (slash) {
      size_t n = (size_t)(slash - typed);
      char path[1024];
      if (n < sizeof(path)) {
        memcpy(path, typed, n);
        path[n] = 0;
        if (library < LSP_LIBRARY_COUNT)
          directory = lsp_library_root(library);
        else if (!strcmp(path, "."))
          directory = current ? strdup(current) : NULL;
        else if (!strcmp(path, ".."))
          directory = current ? lsp_directory(current) : NULL;
        else
          directory = lsp_resolve_import(document, path);
      }
    } else if (library < LSP_LIBRARY_COUNT)
      lsp_completion_namespace(lsp_library_names[library], body, capacity, at, comma);
    else {
      directory = project ? strdup(project) : NULL;
      size_t tlen = strlen(typed);
      if (tlen >= 2 && typed[0] != '.') {
        for (size_t i = 0; i < LSP_LIBRARY_COUNT; ++i) {
          char *root = lsp_library_root(i);
          if (root)
            lsp_completion_sdk_by_name(root, lsp_library_names[i], typed, tlen, body, capacity, at, comma, 0);
          free(root);
        }
      }
    }
  }
  if (directory)
    lsp_completion_packages(directory, body, capacity, at, comma);
  free(directory);
  free(project);
  free(workspace);
  free(current);
}

/* Fast O(1) label deduplication table for completion responses (avoids O(N^2)
   linear rescans of a multi-hundred-KiB JSON buffer on large modules like DNA). */
enum { LSP_LABEL_SLOTS = 8192 };
typedef struct {
  uint64_t hashes[LSP_LABEL_SLOTS];
  size_t count;
} LspLabelSet;

static LspLabelSet *lsp_active_labels = NULL;

static uint64_t lsp_label_hash(const char *label, size_t len) {
  uint64_t h = UINT64_C(14695981039346656037);
  for (size_t i = 0; i < len; ++i) {
    h ^= (unsigned char)label[i];
    h *= UINT64_C(1099511628211);
  }
  return h ? h : 1;
}

static void lsp_label_set_insert(LspLabelSet *set, const char *label,
                                 size_t len) {
  if (!set || set->count * 2 >= LSP_LABEL_SLOTS)
    return;
  uint64_t h = lsp_label_hash(label, len);
  size_t idx = (size_t)(h & (LSP_LABEL_SLOTS - 1));
  while (set->hashes[idx]) {
    if (set->hashes[idx] == h)
      return;
    idx = (idx + 1) & (LSP_LABEL_SLOTS - 1);
  }
  set->hashes[idx] = h;
  ++set->count;
}

static bool lsp_completion_has_label(const char *body, size_t length,
                                     const char *label, size_t label_length) {
  if (lsp_active_labels && lsp_active_labels->count * 2 < LSP_LABEL_SLOTS) {
    uint64_t h = lsp_label_hash(label, label_length);
    size_t idx = (size_t)(h & (LSP_LABEL_SLOTS - 1));
    bool maybe = false;
    while (lsp_active_labels->hashes[idx]) {
      if (lsp_active_labels->hashes[idx] == h) {
        maybe = true;
        break;
      }
      idx = (idx + 1) & (LSP_LABEL_SLOTS - 1);
    }
    if (!maybe)
      return false;
  }
  const char prefix[] = "\"label\":\"";
  const char *p = body, *end = body + length;
  while (p < end && (p = memchr(p, '"', (size_t)(end - p)))) {
    if ((size_t)(end - p) >= sizeof(prefix) - 1 + label_length + 1 &&
        !memcmp(p, prefix, sizeof(prefix) - 1) &&
        !memcmp(p + sizeof(prefix) - 1, label, label_length) &&
        p[sizeof(prefix) - 1 + label_length] == '"')
      return true;
    ++p;
  }
  return false;
}

static const char *lsp_document_row(const LspDocument *document, size_t line,
                                    const char **row_end) {
  if (!document || !document->text)
    return NULL;
  const char *row = NULL;
  if (document->line_starts) {
    if (line >= document->line_count)
      return NULL;
    row = document->text + document->line_starts[line];
    if (row_end) {
      if (line + 1 < document->line_count)
        *row_end = document->text + document->line_starts[line + 1] - 1;
      else
        *row_end = row + strlen(row);
    }
    return row;
  }
  row = document->text;
  for (size_t i = 0; i < line && row; ++i) {
    row = strchr(row, '\n');
    if (row)
      ++row;
  }
  if (row && row_end) {
    const char *end = strchr(row, '\n');
    *row_end = end ? end : row + strlen(row);
  }
  return row;
}

static bool lsp_auto_import_declaration(const char *name, size_t length,
                                        DynDeclarationKind kind,
                                        void *context) {
  LspAutoImport *out = context;
  if (out->emitted >= out->max_results)
    return true;
  size_t prefix_length = strlen(out->prefix);
  if (!length || prefix_length > length ||
      strncasecmp(name, out->prefix, prefix_length))
    return false;
  const char *slash = strrchr(out->import_path, '/');
  const char *alias = slash ? slash + 1 : out->import_path;
  /* Paths with escapes cannot currently be represented by the module loader.
     Omit that candidate rather than emitting malformed protocol JSON. */
  if (!lsp_import_path_representable(out->import_path)) return false;
  if (!(isalpha((unsigned char)*alias) || *alias == '_')) return false;
  for (const unsigned char *p = (const unsigned char *)alias; *p; ++p)
    if (!(isalnum(*p) || *p == '_')) return false;
  *out->at += (size_t)lsp_bounded_printf(
      out->body + *out->at, out->capacity - *out->at,
      "%s{\"label\":\"%.*s\",\"kind\":%u,\"detail\":\"auto import "
      "%s\",\"insertText\":\"%s.%.*s\",\"additionalTextEdits\":[{\"range\":{"
      "\"start\":{\"line\":%zu,\"character\":0},\"end\":{\"line\":%zu,"
      "\"character\":0}},\"newText\":\"use \\\"%s\\\"\\n\"}]}",
      *out->comma ? "," : "", (int)length, name, lsp_completion_kinds[kind],
      out->import_path, alias, (int)length, name, out->insert_line,
      out->insert_line, out->import_path);
  *out->comma = true;
  ++out->emitted;
  return out->emitted >= out->max_results || *out->at + 4096 >= out->capacity;
}

enum {
  LSP_AUTO_IMPORT_MAX_DEPTH = 6,
  LSP_AUTO_IMPORT_MAX_DIRS = 512,
  LSP_AUTO_IMPORT_MAX_FILES = 1024,
  LSP_AUTO_IMPORT_MAX_RESULTS = 64,
  LSP_AUTO_IMPORT_CACHE_LIMIT = 8
};
typedef struct {
  char *path;
  char *import_path;
} LspAutoImportFile;
typedef struct {
  char *path;
  struct stat stamp;
} LspAutoImportDir;
typedef struct LspAutoImportTree {
  char *root;
  char *prefix_path;
  bool check_dirs;
  LspAutoImportFile *files;
  size_t file_count, file_cap;
  LspAutoImportDir *dirs;
  size_t dir_count, dir_cap;
  size_t scanned_dirs;
  struct LspAutoImportTree *next;
} LspAutoImportTree;
static LspAutoImportTree *lsp_auto_import_trees;

static void lsp_auto_import_tree_free(LspAutoImportTree *tree) {
  if (!tree)
    return;
  for (size_t i = 0; i < tree->file_count; ++i) {
    free(tree->files[i].path);
    free(tree->files[i].import_path);
  }
  free(tree->files);
  for (size_t i = 0; i < tree->dir_count; ++i)
    free(tree->dirs[i].path);
  free(tree->dirs);
  free(tree->root);
  free(tree->prefix_path);
  free(tree);
}

void lsp_completion_cache_clear(void) {
  while (lsp_auto_import_trees) {
    LspAutoImportTree *next = lsp_auto_import_trees->next;
    lsp_auto_import_tree_free(lsp_auto_import_trees);
    lsp_auto_import_trees = next;
  }
}

static bool lsp_dir_stamp_equal(const struct stat *a, const struct stat *b) {
  return a->st_dev == b->st_dev && a->st_ino == b->st_ino &&
         a->st_mtim.tv_sec == b->st_mtim.tv_sec &&
         a->st_mtim.tv_nsec == b->st_mtim.tv_nsec &&
         a->st_ctim.tv_sec == b->st_ctim.tv_sec &&
         a->st_ctim.tv_nsec == b->st_ctim.tv_nsec;
}

static bool lsp_auto_import_tree_valid(const LspAutoImportTree *tree) {
  if (!tree->check_dirs)
    return true;
  for (size_t i = 0; i < tree->dir_count; ++i) {
    struct stat st;
    if (stat(tree->dirs[i].path, &st) != 0 ||
        !lsp_dir_stamp_equal(&tree->dirs[i].stamp, &st))
      return false;
  }
  return true;
}

static bool lsp_auto_import_tree_scan(LspAutoImportTree *tree,
                                      const char *directory,
                                      const char *import_path,
                                      unsigned depth) {
  if (depth > LSP_AUTO_IMPORT_MAX_DEPTH ||
      tree->scanned_dirs >= LSP_AUTO_IMPORT_MAX_DIRS ||
      tree->file_count >= LSP_AUTO_IMPORT_MAX_FILES)
    return true;
  if (!lsp_work_step(1))
    return false;
  ++tree->scanned_dirs;
  if (tree->check_dirs) {
    struct stat st;
    if (stat(directory, &st) != 0)
      return true;
    if (tree->dir_count == tree->dir_cap) {
      size_t ncap = tree->dir_cap ? tree->dir_cap * 2 : 32;
      LspAutoImportDir *grown = realloc(tree->dirs, ncap * sizeof(*grown));
      if (!grown)
        return false;
      tree->dirs = grown;
      tree->dir_cap = ncap;
    }
    char *copy = strdup(directory);
    if (!copy)
      return false;
    tree->dirs[tree->dir_count++] = (LspAutoImportDir){copy, st};
  }
  DIR *dir = opendir(directory);
  if (!dir)
    return true;
  struct dirent *entry;
  bool ok = true;
  while (ok && tree->file_count < LSP_AUTO_IMPORT_MAX_FILES &&
         lsp_work_step(1) && (entry = readdir(dir))) {
    if (entry->d_name[0] == '.' || !strcmp(entry->d_name, "build") ||
        !strcmp(entry->d_name, "target") ||
        !strcmp(entry->d_name, "node_modules") ||
        !strcmp(entry->d_name, "dist"))
      continue;
    char *path = dyn_path_join(directory, entry->d_name);
    if (!path)
      continue;
    if (dyn_path_is_directory(path)) {
      char child_import[1024];
      int n = snprintf(child_import, sizeof(child_import), "%s%s%s",
                       import_path, *import_path ? "/" : "", entry->d_name);
      if (n > 0 && (size_t)n < sizeof(child_import))
        ok = lsp_auto_import_tree_scan(tree, path, child_import, depth + 1);
      free(path);
      continue;
    }
    size_t path_length = strlen(path);
    if (path_length < 4 || strcmp(path + path_length - 4, ".dyn") ||
        (path_length >= 9 && !strcmp(path + path_length - 9, "_test.dyn")) ||
        (path_length >= 12 && !strcmp(path + path_length - 12, "_checker.dyn")) ||
        !*import_path) {
      free(path);
      continue;
    }
    if (tree->file_count == tree->file_cap) {
      size_t ncap = tree->file_cap ? tree->file_cap * 2 : 64;
      LspAutoImportFile *grown = realloc(tree->files, ncap * sizeof(*grown));
      if (!grown) {
        free(path);
        ok = false;
        break;
      }
      tree->files = grown;
      tree->file_cap = ncap;
    }
    char *imp_copy = strdup(import_path);
    if (!imp_copy) {
      free(path);
      ok = false;
      break;
    }
    tree->files[tree->file_count++] = (LspAutoImportFile){path, imp_copy};
  }
  closedir(dir);
  return ok && lsp_work_step(0);
}

static const LspAutoImportTree *lsp_auto_import_tree_get(
    const char *root, const char *prefix_path, bool check_dirs) {
  size_t count = 0;
  for (LspAutoImportTree **link = &lsp_auto_import_trees; *link;) {
    LspAutoImportTree *entry = *link;
    if (entry->check_dirs == check_dirs && !strcmp(entry->root, root) &&
        !strcmp(entry->prefix_path, prefix_path)) {
      if (lsp_auto_import_tree_valid(entry))
        return entry;
      *link = entry->next;
      lsp_auto_import_tree_free(entry);
      continue;
    }
    ++count;
    link = &entry->next;
  }
  LspAutoImportTree *tree = calloc(1, sizeof(*tree));
  if (!tree)
    return NULL;
  tree->root = strdup(root);
  tree->prefix_path = strdup(prefix_path);
  tree->check_dirs = check_dirs;
  if (!tree->root || !tree->prefix_path ||
      !lsp_auto_import_tree_scan(tree, root, prefix_path, 0)) {
    lsp_auto_import_tree_free(tree);
    return NULL;
  }
  while (count >= LSP_AUTO_IMPORT_CACHE_LIMIT && lsp_auto_import_trees) {
    LspAutoImportTree **last = &lsp_auto_import_trees;
    while ((*last)->next)
      last = &(*last)->next;
    LspAutoImportTree *evicted = *last;
    *last = NULL;
    lsp_auto_import_tree_free(evicted);
    --count;
  }
  tree->next = lsp_auto_import_trees;
  lsp_auto_import_trees = tree;
  return tree;
}

static bool lsp_imports_contain(const LspImport *imports, size_t import_count,
                                const char *path) {
  for (size_t i = 0; i < import_count; ++i)
    if (!strcmp(imports[i].path, path))
      return true;
  return false;
}

static size_t lsp_completion_use_insert_line(const LspDocument *document) {
  if (!document || !document->text)
    return 0;
  const char *p = document->text;
  size_t line = 0;
  while (*p) {
    const char *row = p;
    while (*row == ' ' || *row == '\t')
      ++row;
    if ((line == 0 && row[0] == '#' && row[1] == '!') ||
        !strncmp(row, "#file(", 6)) {
      const char *nl = strchr(p, '\n');
      if (!nl)
        return line + 1;
      p = nl + 1;
      ++line;
      continue;
    }
    break;
  }
  return line;
}

static void lsp_completion_auto_import_tree(const LspAutoImportTree *tree,
                                            const LspImport *imports,
                                            size_t import_count,
                                            const char *self_dir,
                                            size_t insert_line,
                                            const char *prefix, char *body,
                                            size_t capacity, size_t *at,
                                            bool *comma, size_t *emitted,
                                            size_t max_results) {
  if (!tree)
    return;
  for (size_t i = 0; i < tree->file_count && *emitted < max_results &&
                     *at + 4096 < capacity && lsp_work_step(1);
       ++i) {
    const char *import_path = tree->files[i].import_path;
    if (lsp_imports_contain(imports, import_count, import_path))
      continue;
    if (self_dir) {
      char *fdir = lsp_directory(tree->files[i].path);
      bool same = fdir && !strcmp(fdir, self_dir);
      free(fdir);
      if (same)
        continue;
    }
    LspAutoImport out = {import_path, prefix, body, capacity, at, comma,
                         *emitted, max_results, insert_line};
    lsp_public_declarations(tree->files[i].path, lsp_auto_import_declaration,
                            &out);
    *emitted = out.emitted;
  }
}

static void lsp_completion_auto_imports(const LspDocument *document,
                                        const char *prefix, char *body,
                                        size_t capacity, size_t *at,
                                        bool *comma) {
  if (strlen(prefix) < 2)
    return;
  LspImport imports[LSP_MAX_IMPORTS];
  size_t import_count = lsp_imports(document, imports, LSP_MAX_IMPORTS);
  size_t insert_line = lsp_completion_use_insert_line(document);
  char *self_dir = lsp_directory(lsp_file_path(document->uri));
  char *project = lsp_project_root(document->uri);
  if (project) {
    size_t project_emitted = 0;
    const LspAutoImportTree *tree =
        lsp_auto_import_tree_get(project, "", true);
    lsp_completion_auto_import_tree(tree, imports, import_count, self_dir,
                                    insert_line, prefix, body, capacity, at,
                                    comma, &project_emitted,
                                    LSP_AUTO_IMPORT_MAX_RESULTS);
  }
  free(project);
  size_t sdk_emitted = 0;
  for (size_t i = 0;
       i < LSP_LIBRARY_COUNT && sdk_emitted < LSP_AUTO_IMPORT_MAX_RESULTS &&
       *at + 4096 < capacity;
       ++i) {
    char *root = lsp_library_root(i);
    if (root) {
      const LspAutoImportTree *tree =
          lsp_auto_import_tree_get(root, lsp_library_names[i], false);
      lsp_completion_auto_import_tree(tree, imports, import_count, self_dir,
                                      insert_line, prefix, body, capacity, at,
                                      comma, &sdk_emitted,
                                      LSP_AUTO_IMPORT_MAX_RESULTS);
    }
    free(root);
  }
  free(self_dir);
}

void lsp_completion_signature(const char *start, char *out, size_t capacity) {
  size_t at = 0;
  bool space = false;
  for (const char *p = start; *p && *p != '{'; ++p) {
    if (isspace((unsigned char)*p)) {
      space = at > 0;
      continue;
    }
    if (space && at + 1 < capacity)
      out[at++] = ' ';
    space = false;
    // Callers JSON-escape the result; escaping here too doubled quotes.
    if (at + 1 < capacity)
      out[at++] = *p;
  }
  while (at && out[at - 1] == ' ')
    --at;
  out[at] = 0;
}

static void lsp_call_snippet(const char *name, size_t name_length,
                             DynNode declaration, const char *source, char *out,
                             size_t capacity) {
  size_t at = (size_t)lsp_bounded_printf(out, capacity, "%.*s(",
                                         (int)name_length, name);
  unsigned slot = 1;
  for (DynNode param = dyn_node_first(declaration); !dyn_node_null(param);
       param = dyn_node_next(param)) {
    if (!dyn_node_is(param, SRC_FN_PARAM) && !dyn_node_is(param, SRC_VARIADIC_PARAM))
      continue;
    for (DynNode label = dyn_node_first(param); !dyn_node_null(label);
         label = dyn_node_next(label)) {
      if (!dyn_node_is(label, EXP_NAME))
        continue;
      size_t start = dyn_node_start(label),
             length = dyn_node_end(label) - start;
      at += (size_t)lsp_bounded_printf(out + at, capacity - at, "%s${%u:%.*s}",
                                       slot > 1 ? ", " : "", slot, (int)length,
                                       source + start);
      ++slot;
    }
  }
  lsp_bounded_printf(out + at, capacity - at, ")");
}

static void lsp_completion_decls_tree(const char *text,
                                      const ExpSnapshotTree *snap_tree,
                                      bool public_only, char *body,
                                      size_t capacity, size_t *at,
                                      bool *comma) {
  if (!snap_tree)
    return;
  static const char *details[] = {"function", "struct",   "enum",
                                  "type",     "constant", "global"};
  for (DynNode wrapper = dyn_node_first(dyn_node_root(snap_tree));
       !dyn_node_null(wrapper) && lsp_work_step(1); wrapper = dyn_node_next(wrapper)) {
    if (*at + 256 >= capacity)
      break;
    DynDeclaration decl;
    if (!dyn_node_declaration(wrapper, &decl) ||
        (public_only && !decl.is_public))
      continue;
    DynNode declaration = decl.node;
    unsigned item_kind = lsp_completion_kinds[decl.kind];
    const char *detail = details[decl.kind];
    const char *name = text + dyn_node_start(decl.name);
    size_t length = dyn_node_end(decl.name) - dyn_node_start(decl.name);
    if (!length || lsp_completion_has_label(body, *at, name, length))
      continue;
    lsp_label_set_insert(lsp_active_labels, name, length);
    if (item_kind == 3) {
      size_t start = dyn_node_start(declaration),
             end = dyn_node_end(declaration);
      DynNode block = dyn_node_child_kind(declaration, SRC_BLOCK);
      if (!dyn_node_null(block) && dyn_node_start(block) > start &&
          dyn_node_start(block) < end)
        end = dyn_node_start(block);
      size_t hdr_len = end - start;
      if (hdr_len >= 512)
        hdr_len = 511;
      char header[512];
      memcpy(header, text + start, hdr_len);
      header[hdr_len] = 0;
      char signature[512], snippet[512];
      lsp_completion_signature(header, signature, sizeof(signature));
      lsp_call_snippet(name, length, declaration, text, snippet,
                       sizeof(snippet));
      char *escaped_signature = json_escape(signature, strlen(signature));
      char *escaped_snippet = json_escape(snippet, strlen(snippet));
      if (escaped_signature && escaped_snippet) {
        *at += (size_t)lsp_bounded_printf(
            body + *at, capacity - *at,
            "%s{\"label\":\"%.*s\",\"kind\":3,\"detail\":\"%s\","
            "\"documentation\":{\"kind\":\"plaintext\",\"value\":\"%s\"},"
            "\"insertText\":\"%s\",\"insertTextFormat\":2,\"sortText\":\"2_%.*"
            "s\"}",
            *comma ? "," : "", (int)length, name, escaped_signature,
            escaped_signature, escaped_snippet, (int)length, name);
        *comma = true;
      }
      free(escaped_signature);
      free(escaped_snippet);
    } else {
      *at += (size_t)lsp_bounded_printf(
          body + *at, capacity - *at,
          "%s{\"label\":\"%.*s\",\"kind\":%u,\"detail\":\"%s\",\"sortText\":"
          "\"2_%.*s\"}",
          *comma ? "," : "", (int)length, name, item_kind, detail, (int)length,
          name);
      *comma = true;
    }
  }
}

static int lsp_completion_path_cmp(const void *a, const void *b) {
  return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void lsp_completion_module(LspDocument *documents, size_t count,
                                  LspDocument *requested,
                                  const char *directory, bool public_only,
                                  char *body, size_t capacity, size_t *at,
                                  bool *comma) {
  if (!directory)
    return;
  DynSources sources = {0};
  DynContext context = {
      .target = lsp_target_current(),
      .work = lsp_work_current(),
      .diagnostic = lsp_ignore_diagnostic,
      .syntax_cache = (requested && requested->analysis_cache)
                          ? &requested->analysis_cache->syntax
                          : NULL};
  if (dyn_path_is_directory(directory)) {
    DIR *dir = opendir(directory);
    if (dir) {
      char **paths = NULL;
      size_t path_count = 0, path_cap = 0;
      struct dirent *entry;
      while (lsp_work_step(1) && (entry = readdir(dir))) {
        size_t n = strlen(entry->d_name);
        if (n < 5 || strcmp(entry->d_name + n - 4, ".dyn") != 0)
          continue;
        if (n >= 9 && strcmp(entry->d_name + n - 9, "_test.dyn") == 0)
          continue;
        char *joined = dyn_path_join(directory, entry->d_name);
        if (!joined)
          continue;
        bool opened = false;
        for (size_t j = 0; j < count; ++j)
          if (!strcmp(joined, lsp_file_path(documents[j].uri))) {
            opened = true;
            break;
          }
        if (opened) {
          free(joined);
          continue;
        }
        if (path_count == path_cap) {
          size_t ncap = path_cap ? path_cap * 2 : 16;
          char **grown = realloc(paths, ncap * sizeof(*grown));
          if (!grown) { free(joined); break; }
          paths = grown;
          path_cap = ncap;
        }
        paths[path_count++] = joined;
      }
      closedir(dir);
      if (path_count > 1)
        qsort(paths, path_count, sizeof(*paths), lsp_completion_path_cmp);
      for (size_t p = 0; p < path_count; ++p) {
        if (!dyn_sources_load(&context, paths[p], &sources)) {
          for (size_t i = 0; i < sources.count; ++i) {
            if (!sources.items[i].compact)
              (void)dyn_source_prepare(&sources.items[i]);
            const ExpSnapshotTree *snap_tree =
                exp_snapshot_tree(sources.items[i].compact);
            if (snap_tree) {
              lsp_completion_decls_tree(sources.items[i].text, snap_tree,
                                        public_only, body, capacity, at, comma);
            } else {
              ExpSnapshot *parsed =
                  lsp_parse(sources.items[i].text, sources.items[i].length);
              lsp_completion_decls_tree(sources.items[i].text,
                                        exp_snapshot_tree(parsed), public_only,
                                        body, capacity, at, comma);
              exp_snapshot_release(parsed);
            }
          }
          dyn_sources_free(&sources);
        }
        free(paths[p]);
      }
      free(paths);
    }
  }
  for (size_t i = 0; i < count; ++i) {
    char *parent = lsp_directory(lsp_file_path(documents[i].uri));
    if (parent && !strcmp(parent, directory)) {
      if (documents[i].parsed_revision != documents[i].revision)
        (void)lsp_document_parse(&documents[i]);
      lsp_completion_decls_tree(documents[i].text, lsp_tree(&documents[i]),
                                public_only, body, capacity, at, comma);
    }
    free(parent);
  }
}

typedef enum {
  LSP_STR_NONE = 0,
  LSP_STR_INSIDE,
  LSP_STR_AFTER_CLOSE,
} LspStringState;

static LspStringState lsp_completion_string_state(const char *row,
                                                  const char *cursor) {
  bool in_string = false, in_char = false;
  const char *last_close = NULL;
  for (const char *p = row; p < cursor; ++p) {
    if (in_string) {
      if (*p == '\\' && p + 1 < cursor) {
        ++p;
      } else if (*p == '"') {
        in_string = false;
        last_close = p;
      }
    } else if (in_char) {
      if (*p == '\\' && p + 1 < cursor) {
        ++p;
      } else if (*p == '\'') {
        in_char = false;
      }
    } else if (*p == '/' && p + 1 < cursor && p[1] == '/') {
      return LSP_STR_NONE;
    } else if (*p == '"') {
      in_string = true;
    } else if (*p == '\'') {
      in_char = true;
    }
  }
  if (in_string)
    return LSP_STR_INSIDE;
  if (last_close && last_close + 1 == cursor)
    return LSP_STR_AFTER_CLOSE;
  return LSP_STR_NONE;
}

static const char *lsp_skip_ws_comments(const char *p, const char *cursor) {
  for (;;) {
    while (p < cursor && isspace((unsigned char)*p))
      ++p;
    if (cursor - p < 2 || p[0] != '/' || p[1] != '*')
      break;
    p += 2;
    while (cursor - p >= 2 && !(p[0] == '*' && p[1] == '/'))
      ++p;
    if (cursor - p < 2)
      return NULL;
    p += 2;
  }
  return p;
}

static bool lsp_completion_import_prefix(const char *row, const char *cursor,
                                         char *out, size_t capacity) {
  const char *p = row;
  while (p < cursor && isspace((unsigned char)*p))
    ++p;
  if (cursor - p < 3 || memcmp(p, "use", 3))
    return false;
  p += 3;
  if (p < cursor && (isalnum((unsigned char)*p) || *p == '_'))
    return false;
  for (;;) {
    p = lsp_skip_ws_comments(p, cursor);
    if (!p || p == cursor)
      return false;
    /* Optional import alias: use alias "path" */
    if (isalpha((unsigned char)*p) || *p == '_') {
      while (p < cursor && (isalnum((unsigned char)*p) || *p == '_'))
        ++p;
      p = lsp_skip_ws_comments(p, cursor);
      if (!p || p == cursor)
        return false;
    }
    if (*p++ != '"')
      return false;
    const char *close = memchr(p, '"', (size_t)(cursor - p));
    if (!close) {
      size_t length = (size_t)(cursor - p);
      if (length >= capacity)
        return false;
      memcpy(out, p, length);
      out[length] = 0;
      return true;
    }
    p = lsp_skip_ws_comments(close + 1, cursor);
    if (!p || p == cursor || *p != ',')
      return false;
    ++p;
  }
}

void lsp_completion(long id, LspDocument *documents, size_t count,
                    LspDocument *requested, size_t line, size_t character) {
  if (requested && requested->parsed_revision != requested->revision)
    (void)lsp_document_parse(requested);
  size_t capacity = 1024u * 1024u, at = 0;
  char *body = malloc(capacity);
  LspLabelSet *labels = calloc(1, sizeof(*labels));
  if (!body) {
    free(labels);
    lsp_send_oom(id);
    return;
  }
  LspLabelSet *prev_labels = lsp_active_labels;
  lsp_active_labels = labels;
  at = (size_t)lsp_bounded_printf(
      body, capacity, "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":[", id);
  bool comma = false;
  char qualifier[128] = {0}, word_prefix[128] = {0};
  bool qualified = false, hash_trigger = false;
  bool import_path = false;
  LspStringState string_state = LSP_STR_NONE;
  char import_typed[1024] = {0};
  const char *end = NULL;
  const char *p = lsp_document_row(requested, line, &end);
  const char *dot = NULL;
  size_t hash_col = 0, cur_col = 0;
  if (p) {
    const char *cursor =
        p + ((size_t)(end - p) < character ? (size_t)(end - p) : character);
    cur_col = (size_t)(cursor - p);
    dot = cursor;
    while (dot > p && (isalnum((unsigned char)dot[-1]) || dot[-1] == '_'))
      --dot;
    if (dot > p && dot[-1] == '#') {
      hash_trigger = true;
      hash_col = (size_t)(dot - 1 - p);
    } else if (dot > p && dot[-1] == '.') {
      qualified = true;
      const char *q = dot - 1, *start = q;
      while (start > p &&
             (isalnum((unsigned char)start[-1]) || start[-1] == '_'))
        --start;
      size_t n = (size_t)(q - start);
      if (n && n < sizeof(qualifier)) {
        memcpy(qualifier, start, n);
        qualifier[n] = 0;
      }
    }
    import_path = lsp_completion_import_prefix(p, cursor, import_typed,
                                               sizeof(import_typed));
    string_state = lsp_completion_string_state(p, cursor);
    size_t n = (size_t)(cursor - dot);
    if (n < sizeof(word_prefix)) {
      memcpy(word_prefix, dot, n);
      word_prefix[n] = 0;
    }
  }
  if (import_path)
    lsp_completion_imports(requested, import_typed, body, capacity, &at,
                           &comma);
  else if (string_state == LSP_STR_INSIDE ||
           string_state == LSP_STR_AFTER_CLOSE) {
    /* Never spam keywords/snippets inside ordinary string literals or
       immediately after typing a closing quote (e.g. `use "std/console"`). */
  } else if (qualified) {
    LspImport imports[LSP_MAX_IMPORTS];
    size_t n = lsp_imports(requested, imports, LSP_MAX_IMPORTS);
    bool imported = false;
    for (size_t i = 0; i < n; ++i)
      if (!strcmp(imports[i].alias, qualifier)) {
        char *target = lsp_resolve_import(requested, imports[i].path);
        lsp_completion_module(documents, count, requested, target, true, body,
                              capacity, &at, &comma);
        free(target);
        imported = true;
        break;
      }
    if (!imported && !qualifier[0] && requested) {
      /* Detect `#typeof(...).` and offer TypeInfo reflection fields even in generic bodies. */
      bool after_typeof = false;
      if (dot && dot >= p + 2 && dot[-1] == '.' && dot[-2] == ')') {
        int pd = 1;
        const char *scan = dot - 2;
        while (scan > p && pd > 0) {
          --scan;
          if (*scan == ')') ++pd;
          else if (*scan == '(') --pd;
        }
        if (pd == 0 && (size_t)(scan - p) >= 7 && !memcmp(scan - 7, "#typeof", 7))
          after_typeof = true;
      }
      if (after_typeof) {
        static const struct { const char *label, *detail; } ti_fields[] = {
          {"id", "u64"}, {"kind", "TypeKind"}, {"name", "str"},
          {"size", "usize"}, {"alignment", "usize"}, {"signed", "bool"},
          {"element_id", "u64"}, {"key_id", "u64"}, {"length", "usize"},
          {"is_const", "bool"}, {"fields", "[]const TypeMember"},
          {"variants", "[]const TypeMember"}, {"arguments", "[]const TypeMember"},
          {"has_pointers", "bool"}, {"nocopy", "bool"}, {"unique_bytes", "bool"},
          {"has_region_ptr", "bool"},
        };
        for (size_t i = 0; i < sizeof(ti_fields) / sizeof(ti_fields[0]); ++i) {
          if (!lsp_completion_has_label(body, at, ti_fields[i].label, strlen(ti_fields[i].label))) {
            lsp_label_set_insert(lsp_active_labels, ti_fields[i].label, strlen(ti_fields[i].label));
            at += (size_t)lsp_bounded_printf(
                body + at, capacity - at,
                "%s{\"label\":\"%s\",\"kind\":5,\"detail\":\"%s\",\"sortText\":\"0_%s\"}",
                comma ? "," : "", ti_fields[i].label, ti_fields[i].detail, ti_fields[i].label);
            comma = true;
          }
        }
        imported = true;
      }
    }
    if (!imported && !qualifier[0] && requested)
      imported = lsp_completion_shorthand_enum(documents, count, requested, line,
                                               character, body, capacity, &at,
                                               &comma);
    if (!imported) {
      bool had_semantic = false;
      lsp_completion_expression_fields(documents, count, requested, line,
                                       character, qualifier, &had_semantic,
                                       body, capacity, &at, &comma);
      if (!comma && !had_semantic)
        lsp_completion_enum_variants(documents, count, requested, qualifier,
                                     "", body, capacity, &at, &comma);
      if (!comma && !had_semantic)
        lsp_completion_fields(documents, count, qualifier, body, capacity, &at,
                              &comma);
    }
  } else {
    bool in_constraint = false;
    if (requested) {
      /* Offer constraint atoms (`struct`, `enum`, `#has_meta(...)`)
         when cursor is inside a generic type-parameter constraint `<T: ...>`. */
      const char *row = requested->text;
      for (size_t ln = 0; row && ln < line; ++ln) {
        const char *nl = strchr(row, '\n');
        row = nl ? nl + 1 : NULL;
      }
      if (row) {
        const char *row_end = strchr(row, '\n');
        size_t row_len = row_end ? (size_t)(row_end - row) : strlen(row);
        size_t col = character < row_len ? character : row_len;
        int angle = 0;
        int paren = 0;
        bool saw_colon = false;
        for (size_t i = col; i > 0; --i) {
          char ch = row[i - 1];
          if (ch == ')') ++paren;
          else if (ch == '(') {
            if (paren == 0 && angle == 0) break;
            if (paren > 0) --paren;
          } else if (paren > 0) {
            continue;
          } else if (ch == '>') ++angle;
          else if (ch == '<') {
            if (angle == 0) { in_constraint = saw_colon; break; }
            --angle;
          } else if (angle == 0 && ch == ':' && (i < 2 || row[i - 2] != ':')) {
            saw_colon = true;
          } else if (angle == 0 && (ch == '{' || ch == ';')) {
            break;
          }
        }
        if (in_constraint) {
          static const struct { const char *label, *detail, *ins; int kind, fmt; } catoms[] = {
            {"struct", "structural constraint: any struct type", "struct", 14, 1},
            {"enum", "structural constraint: any enum type", "enum", 14, 1},
            {"#has_meta", "metadata constraint: requires #meta(M)", "#has_meta(${1:Tag})", 3, 2},
          };
          for (size_t i = 0; i < sizeof(catoms) / sizeof(catoms[0]); ++i) {
            if (hash_trigger && catoms[i].label[0] != '#')
              continue;
            if (!lsp_completion_has_label(body, at, catoms[i].label, strlen(catoms[i].label))) {
              lsp_label_set_insert(lsp_active_labels, catoms[i].label, strlen(catoms[i].label));
              if (hash_trigger)
                at += (size_t)lsp_bounded_printf(
                    body + at, capacity - at,
                    "%s{\"label\":\"%s\",\"kind\":%d,\"detail\":\"%s\","
                    "\"textEdit\":{\"range\":{\"start\":{\"line\":%zu,\"character\":%zu},"
                    "\"end\":{\"line\":%zu,\"character\":%zu}},\"newText\":\"%s\"},"
                    "\"insertTextFormat\":%d,\"sortText\":\"0_%s\"}",
                    comma ? "," : "", catoms[i].label, catoms[i].kind, catoms[i].detail,
                    line, hash_col, line, cur_col, catoms[i].ins, catoms[i].fmt, catoms[i].label);
              else
                at += (size_t)lsp_bounded_printf(
                    body + at, capacity - at,
                    "%s{\"label\":\"%s\",\"kind\":%d,\"detail\":\"%s\","
                    "\"insertText\":\"%s\",\"insertTextFormat\":%d,\"sortText\":\"0_%s\"}",
                    comma ? "," : "", catoms[i].label, catoms[i].kind, catoms[i].detail,
                    catoms[i].ins, catoms[i].fmt, catoms[i].label);
              comma = true;
            }
          }
        }
      }
      if (!in_constraint && !hash_trigger) {
        lsp_completion_expression_fields(documents, count, requested, line,
                                         character, NULL, NULL, body, capacity,
                                         &at, &comma);
        lsp_completion_struct_fields(documents, count, requested, line, character,
                                     body, capacity, &at, &comma);
        lsp_completion_expected_enum(documents, count, requested, line, character,
                                     body, capacity, &at, &comma);
        lsp_completion_locals(documents, count, requested, line, character, body,
                              capacity, &at, &comma);
      }
    }
    if (!hash_trigger) {
      char *directory =
          requested ? lsp_directory(lsp_file_path(requested->uri)) : NULL;
      lsp_completion_module(documents, count, requested, directory, false, body,
                            capacity, &at, &comma);
      free(directory);
      if (requested) {
        LspImport imports[LSP_MAX_IMPORTS];
        size_t n = lsp_imports(requested, imports, LSP_MAX_IMPORTS);
        for (size_t i = 0; i < n; ++i) {
          size_t length = strlen(imports[i].alias);
          if (!lsp_completion_has_label(body, at, imports[i].alias, length)) {
            lsp_label_set_insert(lsp_active_labels, imports[i].alias, length);
            char *label = json_escape(imports[i].alias, length);
            if (label) {
              at += (size_t)lsp_bounded_printf(
                  body + at, capacity - at,
                  "%s{\"label\":\"%s\",\"kind\":9,\"detail\":\"import\"}",
                  comma ? "," : "", label);
              comma = true;
              free(label);
            }
          }
        }
      }
      if (requested)
        lsp_completion_auto_imports(requested, word_prefix, body, capacity, &at,
                                    &comma);
      const char *words[] = {"pub",          "type",         "const",
                             "else",         "return",       "true",
                             "false",        "nil",          "try",
                             "fail",         "nocopy",       "packed",
                             "align",        "thread_local", "break",
                             "continue",     "yield",        "region",
                             "in",           "extern",       "export",
                             "map",          "void"};
      if (!in_constraint) {
        for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); ++i) {
          lsp_label_set_insert(lsp_active_labels, words[i], strlen(words[i]));
          at += (size_t)lsp_bounded_printf(
              body + at, capacity - at,
              "%s{\"label\":\"%s\",\"kind\":14,\"detail\":\"keyword\"}",
              comma ? "," : "", words[i]);
          comma = true;
        }
      }
      const char *primitives[] = {
          "i8",    "i16",   "i32",   "i64",   "i128",  "u8",    "u16",
          "u32",   "u64",   "u128",  "f32",   "f64",   "isize",
          "usize", "bool",  "str",   "cstr",  "rawptr","any",   "u8x16", "i8x16",
          "u16x8", "i16x8", "u32x4", "i32x4", "u64x2", "i64x2", "f32x4",
          "f64x2"};
      for (size_t i = 0; i < sizeof(primitives) / sizeof(primitives[0]); ++i)
        if (!lsp_completion_has_label(body, at, primitives[i], strlen(primitives[i]))) {
          lsp_label_set_insert(lsp_active_labels, primitives[i], strlen(primitives[i]));
          at += (size_t)lsp_bounded_printf(
              body + at, capacity - at,
              "%s{\"label\":\"%s\",\"kind\":25,\"detail\":\"type\"}",
              comma ? "," : "", primitives[i]);
          comma = true;
        }
    }
    if (!in_constraint) {
      for (size_t i = 0; i < sizeof(dyn_builtins) / sizeof(dyn_builtins[0]); ++i) {
        const DynBuiltin *builtin = &dyn_builtins[i];
        char *signature = json_escape(builtin->signature, strlen(builtin->signature));
        char *doc = json_escape(builtin->doc, strlen(builtin->doc));
        char *snippet = json_escape(builtin->snippet, strlen(builtin->snippet));
        if (signature && doc && snippet) {
          lsp_label_set_insert(lsp_active_labels, builtin->name, strlen(builtin->name));
          if (hash_trigger)
            at += (size_t)lsp_bounded_printf(
                body + at, capacity - at,
                "%s{\"label\":\"%s\",\"kind\":3,\"detail\":\"%s\",\"documentation\":{"
                "\"kind\":\"plaintext\",\"value\":\"%s\"},\"textEdit\":{\"range\":{"
                "\"start\":{\"line\":%zu,\"character\":%zu},\"end\":{\"line\":%zu,"
                "\"character\":%zu}},\"newText\":\"%s\"},\"insertTextFormat\":2}",
                comma ? "," : "", builtin->name, signature, doc, line, hash_col,
                line, cur_col, snippet);
          else
            at += (size_t)lsp_bounded_printf(
                body + at, capacity - at,
                "%s{\"label\":\"%s\",\"kind\":3,\"detail\":\"%s\",\"documentation\":{"
                "\"kind\":\"plaintext\",\"value\":\"%s\"},\"insertText\":\"%s\","
                "\"insertTextFormat\":2}",
                comma ? "," : "", builtin->name, signature, doc, snippet);
          comma = true;
        }
        free(signature);
        free(doc);
        free(snippet);
      }
    }
    if (!hash_trigger && !in_constraint) {
      const char *labels[] = {"fn",     "main", "if",       "for",   "case",
                              "struct", "union", "enum",    "use",   "defer",
                              "errdefer", "catch"};
      const char *snippets[] = {
          "fn ${1:name}(${2}) {\\n  $0\\n}",
          "fn main() {\\n  $0\\n}",
          "if ${1:condition} {\\n  $0\\n}",
          "for ${1:item} in ${2:items} {\\n  $0\\n}",
          "case ${1:value} {\\n  ${2:_ => { $0 }}\\n}",
          "struct ${1:Name} {\\n  ${2:field}: ${3:type},\\n}",
          "union ${1:Name} {\\n  ${2:field}: ${3:type},\\n}",
          "enum ${1:Name} {\\n  ${2:Value},\\n}",
          "use \\\"${1:std/package}\\\"$0",
          "defer {\\n  $0\\n}",
          "errdefer {\\n  $0\\n}",
          "catch ${1:err} {\\n  $0\\n}"};
      for (size_t i = 0; i < sizeof(labels) / sizeof(labels[0]); ++i)
        if (!lsp_completion_has_label(body, at, labels[i], strlen(labels[i]))) {
          lsp_label_set_insert(lsp_active_labels, labels[i], strlen(labels[i]));
          at += (size_t)lsp_bounded_printf(
              body + at, capacity - at,
              "%s{\"label\":\"%s\",\"kind\":15,\"detail\":\"Dyn "
              "snippet\",\"insertText\":\"%s\",\"insertTextFormat\":2,"
              "\"filterText\":\"%s\",\"sortText\":\"5_%s\"}",
              comma ? "," : "", labels[i], snippets[i], labels[i], labels[i]);
          comma = true;
        }
    }
  }
  lsp_bounded_printf(body + at, capacity - at, "]}");
  lsp_send(body);
  lsp_active_labels = prev_labels;
  free(labels);
  free(body);
}

static void lsp_completion_type_fields(LspSemantic *semantic, DynType type,
                                       char *body, size_t capacity, size_t *at,
                                       bool *comma) {
  if (dyn_type_is_pointer(type)) {
    uint32_t p = type - DYN_TYPE_POINTER_BASE;
    if (p < semantic->ast.pointer_count)
      type = semantic->ast.pointers[p].pointee;
  }
  if (dyn_type_is_array(type) || dyn_type_is_slice(type) ||
      dyn_type_is_simd(type) || type == DYN_TYPE_STRING) {
    *at += (size_t)lsp_bounded_printf(
        body + *at, capacity - *at,
        "%s{\"label\":\"len\",\"kind\":5,\"detail\":\"usize\"}",
        *comma ? "," : "");
    *comma = true;
    return;
  }
  if (!dyn_type_is_struct(type))
    return;
  uint32_t sid = type - DYN_TYPE_STRUCT_BASE;
  if (sid >= semantic->ast.struct_count)
    return;
  DynAstStruct *s = &semantic->ast.structs[sid];
  if (s->is_dyn_array || s->is_map) {
    *at += (size_t)lsp_bounded_printf(
        body + *at, capacity - *at,
        "%s{\"label\":\"len\",\"kind\":5,\"detail\":\"usize\"},"
        "{\"label\":\"cap\",\"kind\":5,\"detail\":\"usize\"}",
        *comma ? "," : "");
    *comma = true;
    return;
  }
  for (uint32_t i = 0; i < s->field_count; ++i) {
    DynAstField *field = &semantic->ast.fields[s->field_start + i];
    char field_type[128];
    lsp_type_format(semantic, field->type, field_type,
                    sizeof(field_type));
    *at += (size_t)lsp_bounded_printf(
        body + *at, capacity - *at,
        "%s{\"label\":\"%.*s\",\"kind\":5,\"detail\":\"%s\"}",
        *comma ? "," : "", (int)(field->name.end_byte - field->name.start_byte),
        semantic->source.text + field->name.start_byte, field_type);
    *comma = true;
  }
}

static bool lsp_line_has_token(const char *from, const char *to,
                               const char *needle) {
  size_t n = strlen(needle);
  if (!n || (size_t)(to - from) < n)
    return false;
  for (const char *p = from; p + n <= to; ++p)
    if (!memcmp(p, needle, n))
      return true;
  return false;
}

/* Computes closing delimiters (and ` {}` for incomplete if/for/case headers)
   needed so an in-progress line parses when a completion marker is spliced in. */
static void lsp_completion_line_closers(const char *row, const char *start,
                                        const char *end, const char *row_end,
                                        char *out, size_t capacity) {
  char stack[32];
  size_t depth = 0;
  bool in_str = false, in_chr = false;
  const char *first = row;
  while (first < start && isspace((unsigned char)*first))
    ++first;
  bool block_header =
      ((size_t)(start - first) >= 3 && !memcmp(first, "if ", 3)) ||
      ((size_t)(start - first) >= 4 && !memcmp(first, "for ", 4)) ||
      ((size_t)(start - first) >= 5 && !memcmp(first, "case ", 5));
  for (const char *p = row; p < start; ++p) {
    if (in_str) {
      if (*p == '\\' && p + 1 < start) ++p;
      else if (*p == '"') in_str = false;
      continue;
    }
    if (in_chr) {
      if (*p == '\\' && p + 1 < start) ++p;
      else if (*p == '\'') in_chr = false;
      continue;
    }
    if (*p == '/' && p + 1 < start && p[1] == '/') break;
    if (*p == '"') { in_str = true; continue; }
    if (*p == '\'') { in_chr = true; continue; }
    if (*p == '(' || *p == '[') {
      if (depth < sizeof(stack)) stack[depth++] = *p == '(' ? ')' : ']';
    } else if (*p == '{') {
      const char *prev = p;
      while (prev > row && isspace((unsigned char)prev[-1])) --prev;
      bool looks_struct = !block_header && prev > row &&
          (isalnum((unsigned char)prev[-1]) || prev[-1] == '_' || prev[-1] == '>');
      if (looks_struct && depth < sizeof(stack))
        stack[depth++] = '}';
    } else if (*p == ')' || *p == ']' || *p == '}') {
      if (depth && stack[depth - 1] == *p) --depth;
    }
  }
  for (const char *p = end; p < row_end; ++p) {
    if (*p == ')' || *p == ']' || *p == '}') {
      if (depth && stack[depth - 1] == *p) --depth;
    }
  }
  size_t at = 0;
  while (depth && at + 1 < capacity)
    out[at++] = stack[--depth];
  if (block_header && !memchr(end, '{', (size_t)(row_end - end)) &&
      at + 3 < capacity) {
    memcpy(out + at, " {}", 3);
    at += 3;
  }
  out[at] = 0;
}

static void lsp_completion_fields(LspDocument *documents, size_t count,
                                  const char *name, char *body, size_t capacity,
                                  size_t *at, bool *comma) {
  LspSemantic semantic = lsp_semantic_build(documents, count);
  DynType type = DYN_TYPE_ERROR;
  for (size_t i = semantic.ast.local_count; i > 0; --i) {
    DynAstLocal *local = &semantic.ast.locals[i - 1];
    size_t n = local->name.end_byte - local->name.start_byte;
    if (strlen(name) == n &&
        !memcmp(semantic.source.text + local->name.start_byte, name, n)) {
      type = local->type;
      break;
    }
  }
  lsp_completion_type_fields(&semantic, type, body, capacity, at, comma);
  lsp_semantic_free(&semantic);
}

static size_t lsp_completion_syntax_errors(const char *text, size_t length) {
  ExpSnapshot *snapshot = lsp_parse(text, length);
  if (!snapshot)
    return SIZE_MAX;
  const ExpSnapshotTree *tree = exp_snapshot_tree(snapshot);
  size_t errors = tree ? tree->error_count : SIZE_MAX;
  exp_snapshot_release(snapshot);
  return errors;
}

static bool lsp_completion_probe_fields(
    LspDocument *documents, size_t count, LspDocument *requested,
    const char *patched, const char *marker, size_t marker_len,
    LspSemantic *fallback_out, char *body, size_t capacity, size_t *at,
    bool *comma) {
  bool found = false;
  LspSemantic semantic =
      lsp_semantic_project(documents, count, requested, patched);
  if (semantic.ok)
    for (size_t i = semantic.ast.expression_count; i > 0; --i) {
      DynAstExpr *e = &semantic.ast.expressions[i - 1];
      size_t n = e->span.end_byte - e->span.start_byte;
      if (e->kind == DYN_EXPR_FIELD && n == marker_len &&
          !memcmp(semantic.source.text + e->span.start_byte, marker, n) &&
          e->left < semantic.ast.expression_count) {
        DynType lhs = semantic.ast.expressions[e->left].type;
        if (lhs != DYN_TYPE_ERROR && lhs != DYN_TYPE_INFER) {
          lsp_completion_type_fields(&semantic, lhs, body, capacity, at, comma);
          found = true;
        }
        break;
      }
    }
  if (!found && fallback_out && semantic.ok && !fallback_out->ok) {
    *fallback_out = semantic;
    return false;
  }
  lsp_semantic_free(&semantic);
  return found;
}

static void lsp_completion_expression_fields(
    LspDocument *documents, size_t count, LspDocument *requested, size_t line,
    size_t character, const char *qualifier, bool *had_semantic, char *body,
    size_t capacity, size_t *at, bool *comma) {
  const char *row_end = NULL;
  const char *row = lsp_document_row(requested, line, &row_end);
  if (!row)
    return;
  const char *cursor = row + (character > (size_t)(row_end - row)
                                  ? (size_t)(row_end - row)
                                  : character),
             *start = cursor;
  while (start > row && (isalnum((unsigned char)start[-1]) || start[-1] == '_'))
    --start;
  if (start <= row || start[-1] != '.')
    return;
  const char *end = cursor;
  while (end < row_end && (isalnum((unsigned char)*end) || *end == '_'))
    ++end;
  /* Fast path: reuse the already-cached modular semantic snapshot when the
     receiver expression before '.' is already parsed and typed (e.g. `app.foo`
     or `a.b.c` in a valid file), avoiding a speculative full-project probe. */
  if (requested && requested->analysis_cache) {
    const char *recv_end = start - 1;
    while (recv_end > row && isspace((unsigned char)recv_end[-1]))
      --recv_end;
    if (recv_end > row) {
      LspSemantic cached =
          lsp_semantic_module_cached(documents, count, requested);
      if (cached.ok) {
        const char *req_path = lsp_file_path(requested->uri);
        const DynSourceMap *doc_map = NULL;
        for (size_t m = 0; m < cached.source.map_count; ++m) {
          const DynSourceMap *map = &cached.source.maps[m];
          if (!map->path)
            continue;
          if (!strcmp(map->path, requested->uri) ||
              (req_path && !strcmp(map->path, req_path))) {
            doc_map = map;
            break;
          }
        }
        if (doc_map && doc_map->end <= cached.source.length) {
          const char *base = cached.source.text + doc_map->start;
          const char *limit = cached.source.text + doc_map->end;
          const char *lp = base;
          size_t ln = 0;
          while (ln < line && lp < limit) {
            const char *nl = memchr(lp, '\n', (size_t)(limit - lp));
            if (!nl) {
              lp = limit;
              break;
            }
            lp = nl + 1;
            ++ln;
          }
          if (ln == line && lp < limit) {
            const char *le = memchr(lp, '\n', (size_t)(limit - lp));
            if (!le)
              le = limit;
            if (le > lp && le[-1] == '\r')
              --le;
            size_t ls_off = (size_t)(lp - cached.source.text);
            size_t le_off = (size_t)(le - cached.source.text);
            size_t row_len = (size_t)(row_end - row);
            DynType resolved = DYN_TYPE_ERROR;
            if ((size_t)(le - lp) == row_len && !memcmp(lp, row, row_len)) {
              uint32_t recv_off =
                  (uint32_t)(ls_off + (size_t)((recv_end - 1) - row));
              DynAstExpr *best = NULL;
              for (size_t i = 0; i < cached.ast.expression_count; ++i) {
                DynAstExpr *e = &cached.ast.expressions[i];
                if (e->type == DYN_TYPE_ERROR || e->type == DYN_TYPE_INFER)
                  continue;
                if (recv_off >= e->span.start_byte &&
                    e->span.end_byte == recv_off + 1) {
                  if (!best || e->span.end_byte - e->span.start_byte <
                                   best->span.end_byte - best->span.start_byte)
                    best = e;
                }
              }
              if (best)
                resolved = best->type;
            } else if (end > start) {
              size_t flen = (size_t)(end - start);
              size_t qlen = qualifier ? strlen(qualifier) : 0;
              size_t hits = 0;
              DynType hit_type = DYN_TYPE_ERROR;
              for (size_t i = 0; i < cached.ast.expression_count; ++i) {
                DynAstExpr *e = &cached.ast.expressions[i];
                if (e->kind != DYN_EXPR_FIELD ||
                    e->left >= cached.ast.expression_count)
                  continue;
                if (e->span.start_byte < ls_off || e->span.end_byte > le_off)
                  continue;
                if (e->span.end_byte - e->span.start_byte != flen ||
                    memcmp(cached.source.text + e->span.start_byte, start, flen))
                  continue;
                DynAstExpr *left = &cached.ast.expressions[e->left];
                if (left->type == DYN_TYPE_ERROR || left->type == DYN_TYPE_INFER)
                  continue;
                if (qlen &&
                    (left->span.end_byte - left->span.start_byte < qlen ||
                     memcmp(cached.source.text + left->span.end_byte - qlen,
                            qualifier, qlen)))
                  continue;
                hit_type = left->type;
                ++hits;
              }
              if (hits == 1)
                resolved = hit_type;
            }
            if (resolved != DYN_TYPE_ERROR && resolved != DYN_TYPE_INFER) {
              size_t before_at = *at;
              lsp_completion_type_fields(&cached, resolved, body, capacity, at,
                                         comma);
              if (*at > before_at) {
                if (had_semantic)
                  *had_semantic = true;
                lsp_semantic_free(&cached);
                return;
              }
            }
          }
        }
      }
      lsp_semantic_free(&cached);
    }
  }
  const char marker[] = "__dyn_completion_field";
  size_t before = (size_t)(start - requested->text), after = strlen(end);
  char *patched = malloc(before + sizeof(marker) - 1 + after + 1);
  if (!patched)
    return;
  memcpy(patched, requested->text, before);
  memcpy(patched + before, marker, sizeof(marker) - 1);
  memcpy(patched + before + sizeof(marker) - 1, end, after + 1);
  const char *first = row;
  while (first < cursor && isspace((unsigned char)*first))
    ++first;
  bool contextual =
      ((size_t)(cursor - first) >= 3 && !memcmp(first, "if ", 3)) ||
      ((size_t)(cursor - first) >= 4 && !memcmp(first, "for ", 4)) ||
      ((size_t)(cursor - first) >= 5 && !memcmp(first, "case ", 5)) ||
      ((size_t)(cursor - first) >= 4 && !memcmp(first, "#if ", 4)) ||
      ((size_t)(cursor - first) >= 5 && !memcmp(first, "#for ", 5)) ||
      ((size_t)(cursor - first) >= 6 && !memcmp(first, "#case ", 6));
  const char *chain = start - 1;
  while (chain > row && (isalnum((unsigned char)chain[-1]) ||
                         chain[-1] == '_' || chain[-1] == '.'))
    --chain;
  const char *previous = chain;
  while (previous > row && isspace((unsigned char)previous[-1]))
    --previous;
  if (!contextual && previous > row &&
      (previous[-1] == '{' || previous[-1] == '}'))
    first = chain;
  bool standalone = !contextual && first < cursor &&
                    (isalpha((unsigned char)*first) || *first == '_');
  for (const char *p = first; p < start - 1 && standalone; ++p)
    if (*p == '=' || *p == '(' || *p == '{' || isspace((unsigned char)*p))
      standalone = false;
  if (standalone) {
    size_t insert = (size_t)(first - requested->text), length = strlen(patched);
    char *wrapped = malloc(length + 5);
    if (!wrapped) {
      free(patched);
      return;
    }
    memcpy(wrapped, patched, insert);
    memcpy(wrapped + insert, "_ = ", 4);
    memcpy(wrapped + insert + 4, patched + insert, length - insert + 1);
    free(patched);
    patched = wrapped;
  }
  char closers[64];
  lsp_completion_line_closers(row, start, end, row_end, closers,
                              sizeof(closers));
  char *repaired = NULL;
  if (closers[0]) {
    size_t clen = strlen(closers);
    repaired = malloc(before + sizeof(marker) - 1 + clen + after + 1);
    if (repaired) {
      memcpy(repaired, requested->text, before);
      memcpy(repaired + before, marker, sizeof(marker) - 1);
      memcpy(repaired + before + sizeof(marker) - 1, closers, clen);
      memcpy(repaired + before + sizeof(marker) - 1 + clen, end, after + 1);
    }
  }
  bool try_repaired_first = false;
  if (repaired) {
    size_t patched_errs = lsp_completion_syntax_errors(patched, strlen(patched));
    if (patched_errs > 0) {
      size_t repaired_errs =
          lsp_completion_syntax_errors(repaired, strlen(repaired));
      try_repaired_first = repaired_errs < patched_errs;
    }
  }
  LspSemantic fallback = {0};
  const char *first_probe = try_repaired_first ? repaired : patched;
  const char *second_probe = try_repaired_first ? patched : repaired;
  bool found = lsp_completion_probe_fields(
      documents, count, requested, first_probe, marker, sizeof(marker) - 1,
      qualifier ? &fallback : NULL, body, capacity, at, comma);
  if (!found && second_probe)
    found = lsp_completion_probe_fields(
        documents, count, requested, second_probe, marker, sizeof(marker) - 1,
        qualifier ? &fallback : NULL, body, capacity, at, comma);
  free(patched);
  free(repaired);
  if (!found && qualifier && qualifier[0] && fallback.ok) {
    if (had_semantic)
      *had_semantic = true;
    size_t qlen = strlen(qualifier);
    for (uint32_t i = 0; i < fallback.ast.enum_count; ++i) {
      DynAstEnum *value = &fallback.ast.enums[i];
      size_t n = value->name.end_byte - value->name.start_byte;
      if (qlen != n ||
          memcmp(fallback.source.text + value->name.start_byte, qualifier, n))
        continue;
      lsp_completion_enum_items(&fallback, i, "", body, capacity, at, comma);
      break;
    }
    if (!*comma) {
      DynType type = DYN_TYPE_ERROR;
      for (size_t i = fallback.ast.local_count; i > 0; --i) {
        DynAstLocal *local = &fallback.ast.locals[i - 1];
        size_t n = local->name.end_byte - local->name.start_byte;
        if (qlen == n &&
            !memcmp(fallback.source.text + local->name.start_byte, qualifier,
                    n)) {
          type = local->type;
          break;
        }
      }
      lsp_completion_type_fields(&fallback, type, body, capacity, at, comma);
    }
  }
  lsp_semantic_free(&fallback);
}

static void lsp_completion_locals(LspDocument *documents, size_t count,
                                  LspDocument *requested, size_t line,
                                  size_t character, char *body, size_t capacity,
                                  size_t *at, bool *comma) {
  const char *row_end = NULL;
  const char *row = lsp_document_row(requested, line, &row_end);
  if (!row)
    return;
  const char *cursor = row + (character > (size_t)(row_end - row)
                                  ? (size_t)(row_end - row)
                                  : character),
             *start = cursor, *end = cursor;
  while (start > row && (isalnum((unsigned char)start[-1]) || start[-1] == '_'))
    --start;
  while (end < row_end && (isalnum((unsigned char)*end) || *end == '_'))
    ++end;
  const char marker[] = "__dyn_completion_local";
  size_t before = (size_t)(start - requested->text), after = strlen(end);
  char *patched = malloc(before + sizeof(marker) - 1 + after + 1);
  if (!patched)
    return;
  memcpy(patched, requested->text, before);
  memcpy(patched + before, marker, sizeof(marker) - 1);
  memcpy(patched + before + sizeof(marker) - 1, end, after + 1);
  const char *first = row;
  while (first < cursor && isspace((unsigned char)*first))
    ++first;
  bool contextual =
      ((size_t)(cursor - first) >= 3 && !memcmp(first, "if ", 3)) ||
      ((size_t)(cursor - first) >= 4 && !memcmp(first, "for ", 4)) ||
      ((size_t)(cursor - first) >= 5 && !memcmp(first, "case ", 5)) ||
      ((size_t)(cursor - first) >= 4 && !memcmp(first, "#if ", 4)) ||
      ((size_t)(cursor - first) >= 5 && !memcmp(first, "#for ", 5)) ||
      ((size_t)(cursor - first) >= 6 && !memcmp(first, "#case ", 6));
  if (contextual && !memchr(cursor, '{', (size_t)(row_end - cursor))) {
    size_t prefix = (size_t)(first - requested->text), suffix = strlen(row_end);
    char *repaired = malloc(prefix + 4 + sizeof(marker) - 1 + suffix + 1);
    if (!repaired) {
      free(patched);
      return;
    }
    memcpy(repaired, requested->text, prefix);
    memcpy(repaired + prefix, "_ = ", 4);
    memcpy(repaired + prefix + 4, marker, sizeof(marker) - 1);
    memcpy(repaired + prefix + 4 + sizeof(marker) - 1, row_end, suffix + 1);
    free(patched);
    patched = repaired;
  } else if (first == start && end == row_end) {
    size_t insert = (size_t)(first - requested->text), length = strlen(patched);
    char *repaired = malloc(length + 5);
    if (!repaired) {
      free(patched);
      return;
    }
    memcpy(repaired, patched, insert);
    memcpy(repaired + insert, "_ = ", 4);
    memcpy(repaired + insert + 4, patched + insert, length - insert + 1);
    free(patched);
    patched = repaired;
  }
  ExpSnapshot *scope_snapshot = lsp_parse(patched, strlen(patched));
  const ExpSnapshotTree *scope_tree = exp_snapshot_tree(scope_snapshot);
  /* Top-level completion has no local scope. Avoid rebuilding the entire
     project with a synthetic local identifier just to discover that fact. */
  const char *scope_marker = strstr(patched, marker);
  if (scope_tree && scope_marker) {
    uint32_t moff = (uint32_t)(scope_marker - patched);
    DynNode scope = dyn_node_at(scope_tree, moff, moff);
    if (!dyn_node_is(scope, SRC_FN) && dyn_node_null(dyn_node_ancestor(scope, SRC_FN))) {
      exp_snapshot_release(scope_snapshot);
      free(patched);
      return;
    }
    /* Emit visible `#for` compile-time bindings from the syntax tree even in
       uninstantiated generic bodies or mid-edit incomplete expressions. */
    size_t patched_len = strlen(patched);
    for (uint32_t id = 0; id < scope_tree->count; ++id) {
      DynNode node = dyn_node(scope_tree, id);
      if (!dyn_node_is(node, EXP_NAME) || dyn_node_start(node) >= moff)
        continue;
      DynNode parent = dyn_node_parent(node);
      if (dyn_node_null(parent) || !dyn_node_is(parent, SRC_FOR_CONDITION))
        continue;
      bool first_child = dyn_node_first(parent).id == id;
      bool second_child = !dyn_node_null(dyn_node_first(parent)) &&
                          dyn_node_next(dyn_node_first(parent)).id == id;
      if (!((first_child && dyn_node_child_count(parent) > 1) ||
            (second_child && dyn_node_child_count(parent) >= 3)))
        continue;
      DynNode fnode = dyn_node_parent(parent);
      if (dyn_node_null(fnode) || !dyn_node_is(fnode, SRC_FOR))
        continue;
      size_t fs = dyn_node_start(fnode), fe = dyn_node_end(fnode);
      if (moff < fs || moff > fe || fs >= patched_len || patched[fs] != '#')
        continue;
      size_t ns = dyn_node_start(node), ne = dyn_node_end(node);
      if (ne <= ns || ne > patched_len) continue;
      const char *ntext = patched + ns;
      size_t nlen = ne - ns;
      if (nlen == 1 && ntext[0] == '_') continue;
      if (!lsp_completion_has_label(body, *at, ntext, nlen)) {
        lsp_label_set_insert(lsp_active_labels, ntext, nlen);
        *at += (size_t)lsp_bounded_printf(
            body + *at, capacity - *at,
            "%s{\"label\":\"%.*s\",\"kind\":6,\"detail\":\"comptime\",\"sortText\":\"0_%.*s\"}",
            *comma ? "," : "", (int)nlen, ntext, (int)nlen, ntext);
        *comma = true;
      }
    }
  }
  /* Fast path: reuse the already-cached unpatched modular snapshot when the
     cursor lies inside a parsed function body, avoiding a speculative rebuild. */
  LspSemantic semantic = {0};
  uint32_t offset = 0, owner = UINT32_MAX;
  if (requested->analysis_cache) {
    LspSemantic cached =
        lsp_semantic_module_cached(documents, count, requested);
    uint32_t cached_offset = 0;
    if (cached.ok &&
        lsp_semantic_offset(&cached, requested, line, character, &cached_offset)) {
      uint32_t best_span = UINT32_MAX;
      for (uint32_t i = 0; i < cached.ast.function_count; ++i) {
        DynAstFn *fn = &cached.ast.functions[i];
        if (cached_offset >= fn->span.start_byte &&
            cached_offset <= fn->span.end_byte) {
          uint32_t slen = fn->span.end_byte - fn->span.start_byte;
          if (owner == UINT32_MAX || slen < best_span) {
            best_span = slen;
            owner = i;
          }
        }
      }
      if (owner != UINT32_MAX) {
        semantic = cached;
        offset = cached_offset;
      }
    }
    if (owner == UINT32_MAX)
      lsp_semantic_free(&cached);
  }
  if (owner == UINT32_MAX) {
    semantic = lsp_semantic_project(documents, count, requested, patched);
    if (!semantic.ok) {
      exp_snapshot_release(scope_snapshot);
      free(patched);
      lsp_semantic_free(&semantic);
      return;
    }
    const char *position = strstr(semantic.source.text, marker);
    if (!position) {
      exp_snapshot_release(scope_snapshot);
      free(patched);
      lsp_semantic_free(&semantic);
      return;
    }
    offset = (uint32_t)(position - semantic.source.text);
    uint32_t best_span = UINT32_MAX;
    for (uint32_t i = 0; i < semantic.ast.function_count; ++i) {
      DynAstFn *fn = &semantic.ast.functions[i];
      if (offset >= fn->span.start_byte && offset <= fn->span.end_byte) {
        uint32_t slen = fn->span.end_byte - fn->span.start_byte;
        if (owner == UINT32_MAX || slen < best_span) {
          best_span = slen;
          owner = i;
        }
      }
    }
  }
  const char *scope_position = strstr(patched, marker);
  if (!scope_position) {
    exp_snapshot_release(scope_snapshot);
    free(patched);
    lsp_semantic_free(&semantic);
    return;
  }
  uint32_t document_offset = (uint32_t)(scope_position - patched);
  if (owner != UINT32_MAX && scope_tree) {
    /* Collect all declaration names visible at document_offset in one O(N)
       pass over scope_tree so each local lookup is O(1). */
    typedef struct {
      const char *text;
      size_t length;
      uint64_t hash;
    } LspVisibleSlot;
    size_t vis_cap = 64, vis_count = 0;
    LspVisibleSlot *vis = calloc(vis_cap, sizeof(*vis));
    if (vis) {
      for (uint32_t id = 0; id < scope_tree->count; ++id) {
        DynNode node = dyn_node(scope_tree, id);
        if (!dyn_node_is(node, EXP_NAME) ||
            dyn_node_start(node) >= document_offset)
          continue;
        DynNode parent = dyn_node_parent(node);
        if (dyn_node_null(parent))
          continue;
        size_t start_off = dyn_node_start(node), end_off = dyn_node_end(node);
        if (end_off <= start_off)
          continue;
        unsigned parent_kind = dyn_node_kind(parent);
        bool first_child = dyn_node_first(parent).id == id;
        bool second_child = !dyn_node_null(dyn_node_first(parent)) &&
                            dyn_node_next(dyn_node_first(parent)).id == id;
        bool is_for_binding =
            parent_kind == SRC_FOR_CONDITION &&
            ((first_child && dyn_node_child_count(parent) > 1) ||
             (second_child && dyn_node_child_count(parent) >= 3));
        bool declaration =
            (parent_kind == SRC_VARIABLE && first_child) ||
            parent_kind == SRC_FN_PARAM || parent_kind == SRC_VARIADIC_PARAM ||
            is_for_binding ||
            (parent_kind == EXP_CATCH && second_child) ||
            parent_kind == SRC_CASE_ARM || parent_kind == SRC_TYPE_PATTERN;
        if (!declaration)
          continue;
        DynNode scope = parent;
        while (!dyn_node_null(scope) && !dyn_node_is(scope, SRC_BLOCK) &&
               !dyn_node_is(scope, SRC_FN) && !dyn_node_is(scope, EXP_FN_LITERAL) &&
               !dyn_node_is(scope, SRC_FOR) && !dyn_node_is(scope, SRC_CASE_ARM) &&
               !dyn_node_is(scope, EXP_CATCH))
          scope = dyn_node_parent(scope);
        if (dyn_node_null(scope) || document_offset < dyn_node_start(scope) ||
            document_offset > dyn_node_end(scope))
          continue;
        const char *ntext = patched + start_off;
        size_t nlen = end_off - start_off;
        if (is_for_binding && (nlen != 1 || ntext[0] != '_') &&
            dyn_node_is(scope, SRC_FOR) && dyn_node_start(scope) < strlen(patched) &&
            patched[dyn_node_start(scope)] == '#') {
          if (!lsp_completion_has_label(body, *at, ntext, nlen)) {
            lsp_label_set_insert(lsp_active_labels, ntext, nlen);
            *at += (size_t)lsp_bounded_printf(
                body + *at, capacity - *at,
                "%s{\"label\":\"%.*s\",\"kind\":6,\"detail\":\"comptime\",\"sortText\":\"0_%.*s\"}",
                *comma ? "," : "", (int)nlen, ntext, (int)nlen, ntext);
            *comma = true;
          }
        }
        uint64_t nh = lsp_label_hash(ntext, nlen);
        if (vis_count * 2 >= vis_cap) {
          size_t next_cap = vis_cap * 2;
          LspVisibleSlot *grown = calloc(next_cap, sizeof(*grown));
          if (!grown)
            break;
          for (size_t s = 0; s < vis_cap; ++s) {
            if (!vis[s].hash) continue;
            size_t slot = (size_t)(vis[s].hash & (next_cap - 1));
            while (grown[slot].hash) slot = (slot + 1) & (next_cap - 1);
            grown[slot] = vis[s];
          }
          free(vis);
          vis = grown;
          vis_cap = next_cap;
        }
        size_t slot = (size_t)(nh & (vis_cap - 1));
        bool dup = false;
        while (vis[slot].hash) {
          if (vis[slot].hash == nh && vis[slot].length == nlen &&
              !memcmp(vis[slot].text, ntext, nlen)) {
            dup = true;
            break;
          }
          slot = (slot + 1) & (vis_cap - 1);
        }
        if (!dup) {
          vis[slot] = (LspVisibleSlot){ntext, nlen, nh};
          ++vis_count;
        }
      }
      for (size_t i = 0; i < semantic.ast.local_count; ++i) {
        DynAstLocal *local = &semantic.ast.locals[i];
        if (local->owner_function != owner || local->name.start_byte >= offset)
          continue;
        size_t length = local->name.end_byte - local->name.start_byte;
        if (!length)
          continue;
        const char *name = semantic.source.text + local->name.start_byte;
        uint64_t nh = lsp_label_hash(name, length);
        size_t slot = (size_t)(nh & (vis_cap - 1));
        bool visible = false;
        while (vis[slot].hash) {
          if (vis[slot].hash == nh && vis[slot].length == length &&
              !memcmp(vis[slot].text, name, length)) {
            visible = true;
            break;
          }
          slot = (slot + 1) & (vis_cap - 1);
        }
        if (!visible)
          continue;
        char type[128];
        lsp_type_format(&semantic, local->type, type,
                        sizeof(type));
        if (!lsp_completion_has_label(body, *at, name, length)) {
          lsp_label_set_insert(lsp_active_labels, name, length);
          *at += (size_t)lsp_bounded_printf(
              body + *at, capacity - *at,
              "%s{\"label\":\"%.*s\",\"kind\":6,\"detail\":\"%s\",\"sortText\":"
              "\"0_%.*s\"}",
              *comma ? "," : "", (int)length, name, type, (int)length, name);
          *comma = true;
        }
      }
      free(vis);
    }
  }
  exp_snapshot_release(scope_snapshot);
  free(patched);
  lsp_semantic_free(&semantic);
}

static void lsp_completion_struct_fields(LspDocument *documents, size_t count,
                                         LspDocument *requested, size_t line,
                                         size_t character, char *body,
                                         size_t capacity, size_t *at,
                                         bool *comma) {
  const char *row_end = NULL;
  const char *row = lsp_document_row(requested, line, &row_end);
  if (!row)
    return;
  const char *cursor = row + (character > (size_t)(row_end - row)
                                  ? (size_t)(row_end - row)
                                  : character),
             *brace = cursor;
  int brace_depth = 0;
  size_t scan_limit = 4096;
  while (brace > requested->text && scan_limit-- > 0) {
    char prev = brace[-1];
    if (prev == '}') {
      ++brace_depth;
      --brace;
    } else if (prev == '{') {
      if (brace_depth == 0)
        break;
      --brace_depth;
      --brace;
    } else if (prev == ';' && brace_depth == 0) {
      return;
    } else {
      --brace;
    }
  }
  if (brace <= requested->text + 1 || brace[-1] != '{')
    return;
  const char *type_end = brace - 2;
  while (type_end > requested->text && isspace((unsigned char)*type_end))
    --type_end;
  if (!(isalnum((unsigned char)*type_end) || *type_end == '.' ||
        *type_end == '_' || *type_end == '>'))
    return;
  if (isalpha((unsigned char)*type_end) || *type_end == '_') {
    const char *wstart = type_end;
    while (wstart > requested->text &&
           (isalnum((unsigned char)wstart[-1]) || wstart[-1] == '_'))
      --wstart;
    size_t wlen = (size_t)(type_end - wstart + 1);
    static const char *const non_struct_kw[] = {
        "if", "else", "for", "case", "defer", "errdefer",
        "region", "in", "catch", "fn", "struct", "enum", "union", NULL};
    for (size_t k = 0; non_struct_kw[k]; ++k)
      if (strlen(non_struct_kw[k]) == wlen &&
          !memcmp(non_struct_kw[k], wstart, wlen))
        return;
  }
  const char *start = cursor, *end = cursor;
  while (start > brace &&
         (isalnum((unsigned char)start[-1]) || start[-1] == '_'))
    --start;
  while (end < row_end && (isalnum((unsigned char)*end) || *end == '_'))
    ++end;
  const char marker[] = "__dyn_completion_member";
  size_t before = (size_t)(start - requested->text), after = strlen(end);
  char *patched = malloc(before + sizeof(marker) - 1 + 3 + after + 1);
  if (!patched)
    return;
  memcpy(patched, requested->text, before);
  memcpy(patched + before, marker, sizeof(marker) - 1);
  memcpy(patched + before + sizeof(marker) - 1, ": 0", 3);
  memcpy(patched + before + sizeof(marker) - 1 + 3, end, after + 1);
  LspSemantic semantic =
      lsp_semantic_project(documents, count, requested, patched);
  free(patched);
  if (semantic.ok) {
    uint32_t item = UINT32_MAX;
    for (uint32_t i = 0; i < semantic.ast.item_count; ++i) {
      DynAstItem *candidate = &semantic.ast.items[i];
      size_t n = candidate->name.end_byte - candidate->name.start_byte;
      if (n == sizeof(marker) - 1 &&
          !memcmp(semantic.source.text + candidate->name.start_byte, marker,
                  n)) {
        item = i;
        break;
      }
    }
    if (item != UINT32_MAX)
      for (size_t i = semantic.ast.expression_count; i > 0; --i) {
        DynAstExpr *expression = &semantic.ast.expressions[i - 1];
        if (expression->kind == DYN_EXPR_STRUCT &&
            item >= expression->item_start &&
            item < expression->item_start + expression->item_count) {
          lsp_completion_type_fields(&semantic, expression->type, body,
                                     capacity, at, comma);
          break;
        }
      }
  }
  lsp_semantic_free(&semantic);
}

/* One completion item per variant of enum `index`. prefix leads each
   insertion: "" after a typed dot, "." where the enum is expected. */
static void lsp_completion_enum_items(LspSemantic *semantic, uint32_t index,
                                      const char *prefix, char *body,
                                      size_t capacity, size_t *at,
                                      bool *comma) {
  DynAstEnum *value = &semantic->ast.enums[index];
  for (uint32_t j = 0; j < value->variant_count; ++j) {
    DynAstVariant *variant = &semantic->ast.variants[value->variant_start + j];
    size_t length = variant->name.end_byte - variant->name.start_byte;
    const char *label = semantic->source.text + variant->name.start_byte;
    if (variant->payload_type == DYN_TYPE_VOID)
      *at += (size_t)lsp_bounded_printf(
          body + *at, capacity - *at,
          "%s{\"label\":\"%.*s\",\"kind\":20,\"detail\":\"enum "
          "variant\",\"insertText\":\"%s%.*s\"}",
          *comma ? "," : "", (int)length, label, prefix, (int)length, label);
    else {
      char type[128];
      lsp_type_format(semantic, variant->payload_type, type, sizeof(type));
      *at += (size_t)lsp_bounded_printf(
          body + *at, capacity - *at,
          "%s{\"label\":\"%.*s\",\"kind\":20,\"detail\":\"%s\","
          "\"insertText\":\"%s%.*s(${1:value})\",\"insertTextFormat\":2}",
          *comma ? "," : "", (int)length, label, type, prefix, (int)length,
          label);
    }
    *comma = true;
  }
}

static void lsp_completion_enum_variants(LspDocument *documents, size_t count,
                                         LspDocument *requested,
                                         const char *name, const char *prefix,
                                         char *body, size_t capacity,
                                         size_t *at, bool *comma) {
  LspSemantic semantic =
      lsp_semantic_module(documents, count, requested);
  if (semantic.ok)
    for (uint32_t i = 0; i < semantic.ast.enum_count; ++i) {
      DynAstEnum *value = &semantic.ast.enums[i];
      size_t n = value->name.end_byte - value->name.start_byte;
      if (strlen(name) != n ||
          memcmp(semantic.source.text + value->name.start_byte, name, n))
        continue;
      lsp_completion_enum_items(&semantic, i, prefix, body, capacity, at,
                                comma);
      break;
    }
  lsp_semantic_free(&semantic);
}

static bool lsp_completion_probe_shorthand_text(
    LspDocument *documents, size_t count, LspDocument *requested,
    const char *patched, const char *marker, size_t marker_len, char *body,
    size_t capacity, size_t *at, bool *comma) {
  LspSemantic semantic =
      lsp_semantic_project(documents, count, requested, patched);
  bool found = false;
  if (semantic.ok)
    for (size_t i = 0; i < semantic.ast.expression_count && !found; ++i) {
      DynAstExpr *e = &semantic.ast.expressions[i];
      size_t n = e->span.end_byte - e->span.start_byte;
      if (e->kind != DYN_EXPR_ENUM || e->type != DYN_TYPE_ERROR ||
          n != marker_len ||
          memcmp(semantic.source.text + e->span.start_byte, marker, n) ||
          !dyn_type_is_enum((DynType)e->integer) ||
          e->integer - DYN_TYPE_ENUM_BASE >= semantic.ast.enum_count)
        continue;
      lsp_completion_enum_items(&semantic,
                                (uint32_t)(e->integer - DYN_TYPE_ENUM_BASE), "",
                                body, capacity, at, comma);
      found = true;
    }
  lsp_semantic_free(&semantic);
  return found;
}

/* `.` with nothing before it is the .Variant shorthand. The checker resolves
   the enum from context (fail, case arms, ==, assignments, arguments, returns),
   so the dot is completed by checking a probe variant in its place and reading
   back the enum the probe was checked against. */
static bool lsp_completion_shorthand_enum(LspDocument *documents, size_t count,
                                          LspDocument *requested, size_t line,
                                          size_t character, char *body,
                                          size_t capacity, size_t *at,
                                          bool *comma) {
  const char *row_end = NULL;
  const char *row = lsp_document_row(requested, line, &row_end);
  if (!row)
    return false;
  const char *cursor = row + (character > (size_t)(row_end - row)
                                  ? (size_t)(row_end - row)
                                  : character),
             *start = cursor;
  while (start > row && (isalnum((unsigned char)start[-1]) || start[-1] == '_'))
    --start;
  if (start <= row || start[-1] != '.')
    return false;
  const char *dot = start - 1;
  if (dot > row && (isalnum((unsigned char)dot[-1]) || dot[-1] == '_' ||
                    dot[-1] == ')' || dot[-1] == ']' || dot[-1] == '.' ||
                    dot[-1] == '"' || dot[-1] == '\'' || dot[-1] == '>'))
    return false;
  const char marker[] = "__dyn_completion_variant";
  const size_t marker_len = sizeof(marker) - 1;
  const char *end = cursor;
  while (end < row_end && (isalnum((unsigned char)*end) || *end == '_'))
    ++end;
  size_t before = (size_t)(start - requested->text), after = strlen(end);
  char closers[64];
  lsp_completion_line_closers(row, start, end, row_end, closers,
                              sizeof(closers));
  struct {
    const char *tail;
    size_t tail_len;
    const char *suffix;
    char *patched;
    size_t errors;
    bool tried;
  } probes[4] = {0};
  size_t probe_count = 0;
  probes[probe_count++].tail = end;
  probes[0].tail_len = after;
  probes[0].suffix = "";
  if (closers[0]) {
    probes[probe_count].tail = end;
    probes[probe_count].tail_len = after;
    probes[probe_count].suffix = closers;
    ++probe_count;
  }
  /* Incomplete case arm: `  .`, `  .A, .`, `  . =>`, or unclosed `case` block. */
  const char *arm_tail = end;
  size_t arm_tail_len = after;
  if (lsp_line_has_token(end, row_end, "=>")) {
    arm_tail = row_end;
    arm_tail_len = strlen(row_end);
  }
  probes[probe_count].tail = arm_tail;
  probes[probe_count].tail_len = arm_tail_len;
  probes[probe_count].suffix = " => {}";
  ++probe_count;
  probes[probe_count].tail = arm_tail;
  probes[probe_count].tail_len = arm_tail_len;
  probes[probe_count].suffix = " => {}\n}";
  ++probe_count;
  /* Pre-screen candidates with a cheap single-file parse so clean parses run
     their semantic probe first instead of trying failing shapes in sequence. */
  bool found = false;
  for (size_t i = 0; i < probe_count && !found; ++i) {
    size_t slen = strlen(probes[i].suffix);
    size_t total = before + marker_len + slen + probes[i].tail_len;
    probes[i].patched = malloc(total + 1);
    if (!probes[i].patched) {
      probes[i].errors = SIZE_MAX;
      continue;
    }
    memcpy(probes[i].patched, requested->text, before);
    memcpy(probes[i].patched + before, marker, marker_len);
    memcpy(probes[i].patched + before + marker_len, probes[i].suffix, slen);
    memcpy(probes[i].patched + before + marker_len + slen, probes[i].tail,
           probes[i].tail_len + 1);
    probes[i].errors = lsp_completion_syntax_errors(probes[i].patched, total);
    if (probes[i].errors == 0) {
      probes[i].tried = true;
      found = lsp_completion_probe_shorthand_text(
          documents, count, requested, probes[i].patched, marker, marker_len,
          body, capacity, at, comma);
    }
  }
  while (!found) {
    size_t best = SIZE_MAX;
    for (size_t i = 0; i < probe_count; ++i)
      if (!probes[i].tried && probes[i].patched &&
          (best == SIZE_MAX || probes[i].errors < probes[best].errors))
        best = i;
    if (best == SIZE_MAX)
      break;
    probes[best].tried = true;
    found = lsp_completion_probe_shorthand_text(
        documents, count, requested, probes[best].patched, marker, marker_len,
        body, capacity, at, comma);
  }
  for (size_t i = 0; i < probe_count; ++i)
    free(probes[i].patched);
  return found;
}

static void lsp_completion_expected_enum(LspDocument *documents, size_t count,
                                         LspDocument *requested, size_t line,
                                         size_t character, char *body,
                                         size_t capacity, size_t *at,
                                         bool *comma) {
  char name[128];
  if (lsp_expected_enum_name(documents, count, requested, line, character, name,
                             sizeof(name)))
    lsp_completion_enum_variants(documents, count, requested, name, ".", body,
                                 capacity, at, comma);
}

DynNode lsp_type_node(DynNode node) {
  for (DynNode child = dyn_node_first(node); !dyn_node_null(child); child = dyn_node_next(child)) {
    if (dyn_node_is(child, EXP_TYPE))
      return child;
    if (dyn_node_is(child, SRC_QUALIFIER))
      return lsp_type_node(child);
  }
  return (DynNode){node.tree, UINT32_MAX};
}

static bool lsp_type_name(DynNode node, const char *text, char *out,
                          size_t capacity) {
  if (dyn_node_null(node))
    return false;
  while (dyn_node_child_count(node) == 1)
    node = dyn_node_first(node);
  if (!dyn_node_is(node, EXP_NAME))
    return false;
  size_t start = dyn_node_start(node),
         length = dyn_node_end(node) - start;
  if (!length || length >= capacity)
    return false;
  memcpy(out, text + start, length);
  out[length] = 0;
  return true;
}

static bool lsp_expected_enum_name(LspDocument *documents, size_t count,
                                   LspDocument *requested, size_t line,
                                   size_t character, char *out,
                                   size_t capacity) {
  const ExpSnapshotTree *tree = lsp_tree(requested);
  if (!tree)
    return false;
  uint32_t cursor = lsp_offset(requested, line, character ? character - 1 : 0);
  DynNode node = dyn_node_at(tree, cursor, cursor);
  for (; !dyn_node_null(node); node = dyn_node_parent(node)) {
    unsigned kind = dyn_node_kind(node);
    if (kind == SRC_VARIABLE)
      return lsp_type_name(lsp_type_node(node), requested->text, out, capacity);
    if (kind == SRC_RETURN) {
      DynNode fn = dyn_node_ancestor(node, SRC_FN);
      return !dyn_node_null(fn) &&
             lsp_type_name(lsp_type_node(fn), requested->text, out, capacity);
    }
    if (kind != EXP_CALL)
      continue;
    DynNode callee = dyn_node_first(node);
    while (dyn_node_child_count(callee) == 1)
      callee = dyn_node_first(callee);
    if (!dyn_node_is(callee, EXP_NAME))
      return false;
    size_t start = dyn_node_start(callee),
           length = dyn_node_end(callee) - start;
    size_t active = 0;
    /* Arguments are the call's operands after the callee. */
    for (DynNode arg = dyn_node_next(dyn_node_first(node)); !dyn_node_null(arg);
         arg = dyn_node_next(arg))
      if (dyn_node_end(arg) <= cursor)
        ++active;
    char *root = lsp_project_root(requested->uri);
    bool found = false;
    for (size_t d = 0; d < count && !found; ++d) {
      char *other = lsp_project_root(documents[d].uri);
      bool same = root && other && !strcmp(root, other);
      free(other);
      if (!same)
        continue;
      if (documents[d].parsed_revision != documents[d].revision)
        (void)lsp_document_parse(&documents[d]);
      if (!lsp_tree(&documents[d]))
        continue;
      for (DynNode wrapper = dyn_node_first(dyn_node_root(lsp_tree(&documents[d])));
           !dyn_node_null(wrapper) && !found; wrapper = dyn_node_next(wrapper)) {
        DynDeclaration decl;
        if (!dyn_node_declaration(wrapper, &decl) || decl.kind != DYN_DECL_FUNCTION)
          continue;
        size_t first = dyn_node_start(decl.name), last = dyn_node_end(decl.name);
        if (last - first != length ||
            memcmp(documents[d].text + first, requested->text + start, length))
          continue;
        size_t parameter = 0;
        for (DynNode param = dyn_node_first(decl.node); !dyn_node_null(param) && !found;
             param = dyn_node_next(param)) {
          if (!dyn_node_is(param, SRC_FN_PARAM))
            continue;
          for (DynNode name = dyn_node_first(param); !dyn_node_null(name); name = dyn_node_next(name))
            if (dyn_node_is(name, EXP_NAME) && parameter++ == active)
              found = lsp_type_name(lsp_type_node(param), documents[d].text,
                                    out, capacity);
        }
      }
    }
    free(root);
    return found;
  }
  return false;
}
