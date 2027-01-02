#define _POSIX_C_SOURCE 200809L
#include "lsp_internal.h"
#include "syntax_depth.h"

static bool lsp_parse_work(void *data, uint64_t units) {
  return dyn_work_step(data, units);
}
ExpSnapshot *lsp_parse(const char *text, size_t length) {
  DynContext context = {.target = lsp_target_current(), .work = lsp_work_current()};
  ExpOptions options = {.work = lsp_parse_work, .data = &context, .recover = true};
  ExpSnapshot *snapshot = exp_snapshot_create(text, length, &options, NULL);
  if (snapshot && !exp_depth_certified(exp_snapshot_tree(snapshot), DYN_SYNTAX_DEPTH_LIMIT)) {
    exp_snapshot_release(snapshot);
    return NULL;
  }
  return snapshot;
}
uint32_t lsp_offset(const LspDocument *document, size_t row, size_t column) {
  size_t start = 0;
  size_t length = lsp_document_length(document);
  if (document->line_starts) {
    if (row >= document->line_count) return (uint32_t)length;
    start = document->line_starts[row];
  } else
    for (size_t r = 0; r < row; ++r) {
      const char *newline = strchr(document->text + start, '\n');
      if (!newline) return (uint32_t)length;
      start = (size_t)(newline - document->text) + 1;
    }
  size_t at = start;
  while (at - start < column && document->text[at] && document->text[at] != '\n') ++at;
  return (uint32_t)at;
}
DynPoint lsp_point(const LspDocument *document, uint32_t offset) {
  if (!document->line_starts) return dyn_text_point(document->text, offset);
  uint32_t low = 0, high = document->line_count;
  while (high - low > 1) {
    uint32_t middle = low + (high - low) / 2;
    if (document->line_starts[middle] <= offset) low = middle;
    else high = middle;
  }
  return (DynPoint){low, offset - document->line_starts[low]};
}

typedef struct LspUriPath {
  char *uri, *path;
  struct LspUriPath *next;
} LspUriPath;
static LspUriPath *lsp_uri_paths;
static unsigned lsp_hex(unsigned char c);

LspDocument *lsp_document(LspDocument *documents, size_t count,
                          const char *uri) {
  for (size_t i = 0; i < count; ++i)
    if (documents[i].uri && !strcmp(documents[i].uri, uri))
      return &documents[i];
  return NULL;
}

void lsp_uri_paths_clear(void) {
  while (lsp_uri_paths) {
    LspUriPath *next = lsp_uri_paths->next;
    free(lsp_uri_paths->uri);
    free(lsp_uri_paths->path);
    free(lsp_uri_paths);
    lsp_uri_paths = next;
  }
}

static unsigned lsp_hex(unsigned char c) {
  return c >= '0' && c <= '9'   ? c - '0'
         : c >= 'a' && c <= 'f' ? c - 'a' + 10
         : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                : 16;
}

const char *lsp_file_path(const char *uri) {
  if (!uri || strlen(uri) < 7 || strncmp(uri, "file://", 7))
    return "";
  for (LspUriPath *entry = lsp_uri_paths; entry; entry = entry->next)
    if (!strcmp(entry->uri, uri))
      return entry->path;
  const char *input = uri + 7;
  if (strlen(input) >= 10 && !strncmp(input, "localhost/", 10))
    input += 9;
  if (*input != '/')
    return ""; /* Remote authorities are not local paths. */
  LspUriPath *entry = calloc(1, sizeof(*entry));
  if (!entry)
    return "";
  entry->uri = strdup(uri);
  entry->path = malloc(strlen(input) + 1);
  if (!entry->uri || !entry->path) {
    free(entry->uri);
    free(entry->path);
    free(entry);
    return "";
  }
  size_t at = 0;
  while (*input) {
    unsigned char value = (unsigned char)*input++;
    if (value == '%') {
      if (!input[0] || !input[1] || lsp_hex(input[0]) == 16 ||
          lsp_hex(input[1]) == 16) {
        at = 0;
        break;
      }
      value = (unsigned char)(lsp_hex(input[0]) * 16 + lsp_hex(input[1]));
      input += 2;
      if (!value) {
        at = 0;
        break;
      }
    }
    entry->path[at++] = (char)value;
  }
  entry->path[at] = 0;
#ifdef _WIN32
  if (at >= 3 && entry->path[0] == '/' &&
      isalpha((unsigned char)entry->path[1]) && entry->path[2] == ':')
    memmove(entry->path, entry->path + 1, at);
#endif
  entry->next = lsp_uri_paths;
  lsp_uri_paths = entry;
  return entry->path;
}

char *lsp_directory(const char *path) {
  if (!path || !*path)
    return strdup(".");
  char *r = strdup(path);
  if (!r)
    return NULL;
  char *slash = strrchr(r, '/');
  if (slash) {
    if (slash == r) {
      free(r);
      return strdup("/");
    }
    *slash = 0;
  } else {
    free(r);
    return strdup(".");
  }
  return r;
}

FILE *lsp_open_regular(const char *path) {
  if (!path || !*path)
    return NULL;
#ifndef _WIN32
  int fd = open(path, O_RDONLY | O_NONBLOCK);
  if (fd < 0)
    return NULL;
  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    close(fd);
    return NULL;
  }
  FILE *file = fdopen(fd, "rb");
  if (!file) {
    close(fd);
    return NULL;
  }
  return file;
#else
  struct stat st;
  if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
    return NULL;
  FILE *file = fopen(path, "rb");
  if (!file)
    return NULL;
  HANDLE handle = (HANDLE)_get_osfhandle(_fileno(file));
  if (handle == INVALID_HANDLE_VALUE || GetFileType(handle) != FILE_TYPE_DISK) {
    fclose(file);
    return NULL;
  }
  return file;
#endif
}

/* Whether a file on disk other than main.dyn declares `fn main`. */
static bool lsp_declares_main(const char *path) {
  const char *slash = strrchr(path, '/');
  const char *name = slash ? slash + 1 : path;
  size_t n = strlen(name);
  if (n < 5 || strcmp(name + n - 4, ".dyn") || !strcmp(name, "main.dyn")) return false;
  FILE *f = lsp_open_regular(path);
  if (!f) return false;
  char line[512];
  bool found = false;
  while (!found && fgets(line, sizeof(line), f)) {
    const char *at = line;
    if (!strncmp(at, "pub ", 4)) at += 4;
    found = !strncmp(at, "fn main(", 8);
  }
  fclose(f);
  return found;
}

/* A root naming a .dyn file is a lone program; its directory holds it. */
char *lsp_root_directory(const char *root) {
  size_t n = strlen(root);
  if (n > 4 && !strcmp(root + n - 4, ".dyn")) return lsp_directory(root);
  return strdup(root);
}

static bool lsp_directory_has_module_dyn(const char *directory) {
  DIR *dir = opendir(directory);
  if (!dir)
    return false;
  struct dirent *entry;
  bool found = false;
  while (lsp_work_step(1) && (entry = readdir(dir))) {
    size_t n = strlen(entry->d_name);
    if (n < 5 || strcmp(entry->d_name + n - 4, ".dyn"))
      continue;
    if (n >= 9 && !strcmp(entry->d_name + n - 9, "_test.dyn"))
      continue;
    found = true;
    break;
  }
  closedir(dir);
  return found;
}

char *lsp_workspace_root(const char *uri) {
  const char *path = lsp_file_path(uri);
  if (!*path)
    return NULL;
  char *at = lsp_directory(path);
  if (!at)
    return NULL;
  for (;;) {
    char *manifest = dyn_path_join(at, "dyn.project");
    bool found = manifest && !access(manifest, F_OK);
    free(manifest);
    if (!found) {
      char *dcf = dyn_path_join(at, "dyn.dcf");
      found = dcf && !access(dcf, F_OK);
      free(dcf);
    }
    if (found)
      return at;
    char *slash = strrchr(at, '/');
    if (!slash || slash == at)
      break;
    *slash = 0;
  }
  free(at);
  return lsp_project_root(uri);
}

char *lsp_project_root(const char *uri) {
  const char *path = lsp_file_path(uri);
  if (!*path)
    return NULL;
  char *at = lsp_directory(path), *candidate = NULL;
  if (!at)
    return NULL;
  for (;;) {
    char *manifest = dyn_path_join(at, "dyn.project");
    bool found = manifest && !access(manifest, F_OK);
    free(manifest);
    if (!found) {
      char *dcf = dyn_path_join(at, "dyn.dcf");
      found = dcf && !access(dcf, F_OK);
      free(dcf);
    }
    if (found) {
      if (!candidate && lsp_directory_has_module_dyn(at))
        return at;
      break;
    }
    char *main_path = dyn_path_join(at, "main.dyn");
    bool has_main = main_path && !access(main_path, F_OK);
    free(main_path);
    if (has_main && !candidate)
      candidate = strdup(at);
    char *slash = strrchr(at, '/');
    if (!slash || slash == at)
      break;
    *slash = 0;
  }
  free(at);
  if (candidate) return candidate;
  /* No project and no main.dyn: a file that declares main is a program of
     its own, as `dyn run hello.dyn` treats it, and its neighbours are other
     programs. The file path itself is then the root. */
  if (lsp_declares_main(path)) return strdup(path);
  return lsp_directory(path);
}

size_t lsp_imports(const LspDocument *document, LspImport *imports,
                   size_t capacity) {
  const ExpSnapshotTree *tree = lsp_tree(document);
  size_t count = 0;
  for (DynNode wrapper = dyn_node_first(dyn_node_root(tree));
       !dyn_node_null(wrapper) && count < capacity; wrapper = dyn_node_next(wrapper)) {
    DynNode u = dyn_node_first(wrapper);
    if (!dyn_node_is(wrapper, SRC_DECLARATION) || !dyn_node_is(u, SRC_USE))
      continue;
    bool lone = dyn_node_child_count(u) == 1;
    for (DynNode im = dyn_node_first(u); !dyn_node_null(im) && count < capacity;
         im = dyn_node_next(im)) {
      DynNode string = dyn_node_field(im, EXP_ROLE_PATH),
              alias = dyn_node_field(im, EXP_ROLE_ALIAS);
      uint32_t a = dyn_node_start(string) + 1, b = dyn_node_end(string) - 1;
      if (dyn_node_null(string) || b <= a || b - a >= sizeof(imports[count].path))
        continue;
      memcpy(imports[count].path, document->text + a, b - a);
      imports[count].path[b - a] = 0;
      /* A lone import owns its whole use, so removing it removes the line. */
      DynNode owner = lone ? wrapper : im;
      imports[count].start = imports[count].remove_start = dyn_node_start(owner);
      imports[count].end = imports[count].remove_end = dyn_node_end(owner);
      if (!lone) {
        DynNode previous = {im.tree, UINT32_MAX}, next = dyn_node_next(im);
        for (DynNode c = dyn_node_first(u); c.id != im.id; c = dyn_node_next(c)) previous = c;
        if (!dyn_node_null(previous)) imports[count].remove_start = dyn_node_end(previous);
        else if (!dyn_node_null(next)) imports[count].remove_end = dyn_node_start(next);
      }
      imports[count].has_alias = !dyn_node_null(alias);
      imports[count].alias_start = dyn_node_start(alias);
      imports[count].alias_end = dyn_node_end(alias);
      if (!dyn_node_null(alias)) {
        a = dyn_node_start(alias);
        b = dyn_node_end(alias);
      } else {
        const char *base = strrchr(imports[count].path, '/');
        const char *name = base ? base + 1 : imports[count].path;
        b = (uint32_t)strlen(name);
        if (b >= sizeof(imports[count].alias))
          continue;
        memcpy(imports[count].alias, name, b);
        imports[count].alias[b] = 0;
        ++count;
        continue;
      }
      if (b - a < sizeof(imports[count].alias)) {
        memcpy(imports[count].alias, document->text + a, b - a);
        imports[count].alias[b - a] = 0;
        ++count;
      }
    }
  }
  return count;
}

char *lsp_resolve_import(const LspDocument *document, const char *path) {
  char *root = lsp_project_root(document->uri),
       *current = lsp_directory(lsp_file_path(document->uri));
  DynContext context = {.target = lsp_target_current(), .work = lsp_work_current(), .diagnostic = lsp_ignore_diagnostic};
  char *result = root && current
                     ? dyn_module_resolve_import(&context, root, current, path)
                     : NULL;
  free(root);
  free(current);
  return result;
}

const char *const lsp_library_names[LSP_LIBRARY_COUNT] = {"core", "std", "vendor"};
char *lsp_library_root(size_t index) {
  char path[16];
  snprintf(path, sizeof(path), "%s/", lsp_library_names[index]);
  return dyn_module_resolve_sdk(path);
}

char *lsp_first_dyn_file(const char *directory) {
  DIR *dir = opendir(directory);
  if (!dir)
    return NULL;
  struct dirent *entry;
  char *best = NULL;
  while (lsp_work_step(1) && (entry = readdir(dir))) {
    size_t n = strlen(entry->d_name);
    if (n < 4 || strcmp(entry->d_name + n - 4, ".dyn"))
      continue;
    if (!best || !strcmp(entry->d_name, "main.dyn") ||
        strcmp(entry->d_name, best) < 0) {
      free(best);
      best = strdup(entry->d_name);
      if (best && !strcmp(best, "main.dyn"))
        break;
    }
  }
  closedir(dir);
  if (!best)
    return NULL;
  char *path = dyn_path_join(directory, best);
  free(best);
  return path;
}

char *lsp_path_uri(const char *path) {
  size_t n = strlen(path);
  if (n > (SIZE_MAX - 8) / 3)
    return NULL;
  char *uri = malloc(n * 3 + 9);
  if (!uri)
    return NULL;
  memcpy(uri, "file://", 7);
  size_t at = 7;
#ifdef _WIN32
  if (n > 1 && path[1] == ':') uri[at++] = '/';
#endif
  const char *hex = "0123456789ABCDEF";
  for (size_t i = 0; i < n; ++i) {
    unsigned char c = (unsigned char)path[i];
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || strchr("/:-._~", c))
      uri[at++] = (char)c;
    else {
      uri[at++] = '%';
      uri[at++] = hex[c >> 4];
      uri[at++] = hex[c & 15];
    }
  }
  uri[at] = 0;
  return uri;
}

bool lsp_directory_has_dyn(const char *directory) {
  DIR *dir = opendir(directory);
  if (!dir)
    return false;
  struct dirent *entry;
  bool found = false;
  while (lsp_work_step(1) && (entry = readdir(dir))) {
    size_t n = strlen(entry->d_name);
    if (n >= 4 && !strcmp(entry->d_name + n - 4, ".dyn")) {
      found = true;
      break;
    }
  }
  closedir(dir);
  return found;
}

bool lsp_directory_contains_dyn(const char *directory, unsigned depth) {
  if (depth > 8)
    return false;
  if (lsp_directory_has_dyn(directory))
    return true;
  DIR *dir = opendir(directory);
  if (!dir)
    return false;
  struct dirent *entry;
  bool found = false;
  while (!found && lsp_work_step(1) && (entry = readdir(dir))) {
    if (entry->d_name[0] == '.' || !strcmp(entry->d_name, "build") ||
        !strcmp(entry->d_name, "target") ||
        !strcmp(entry->d_name, "node_modules") ||
        !strcmp(entry->d_name, "dist"))
      continue;
    char *path = dyn_path_join(directory, entry->d_name);
    if (path && dyn_path_is_directory(path))
      found = lsp_directory_contains_dyn(path, depth + 1);
    free(path);
  }
  closedir(dir);
  return found;
}

bool lsp_has_import(const LspDocument *document, const char *path) {
  LspImport imports[LSP_MAX_IMPORTS];
  size_t count = lsp_imports(document, imports, LSP_MAX_IMPORTS);
  for (size_t i = 0; i < count; ++i)
    if (!strcmp(imports[i].path, path))
      return true;
  return false;
}

char *lsp_read_source(const char *path) {
  FILE *file = lsp_open_regular(path);
  if (!file)
    return NULL;
  char *text = NULL;
  if (!fseek(file, 0, SEEK_END)) {
    long length = ftell(file);
    if (length >= 0 && (unsigned long)length <= 64u * 1024u * 1024u &&
        lsp_work_step((uint64_t)length + 1) && !fseek(file, 0, SEEK_SET)) {
      text = malloc((size_t)length + 1);
      if (text) {
        if (fread(text, 1, (size_t)length, file) != (size_t)length ||
            ferror(file)) {
          free(text);
          text = NULL;
        } else
          text[length] = 0;
      }
    }
  }
  if (fclose(file)) {
    free(text);
    text = NULL;
  }
  return text;
}

/* Cache only declaration names/kinds, never semantic decisions. Every lookup
   checks file identity/timestamps; open documents bypass disk and cache entirely.
   Discovery still runs per request, so additions/deletions, SDK and target changes
   cannot leave an obsolete candidate inventory. Retention is bounded. */
typedef struct LspExportName {
  char *name;
  size_t length;
  DynDeclarationKind kind;
} LspExportName;
enum {
  LSP_EXPORT_BUCKETS = 1024,
  LSP_EXPORT_MAX_ENTRIES = 4096,
  LSP_EXPORT_MAX_BYTES = 16 * 1024 * 1024
};
typedef struct LspExportEntry {
  char *path;
  uint64_t hash;
  struct stat stamp;
  LspExportName *names;
  size_t count, capacity, bytes;
  struct LspExportEntry *prev, *next;
  struct LspExportEntry *hash_next;
} LspExportEntry;
static LspExportEntry *lsp_exports_head, *lsp_exports_tail;
static LspExportEntry *lsp_exports_buckets[LSP_EXPORT_BUCKETS];
static size_t lsp_exports_count, lsp_exports_bytes;
static LspDocument *lsp_export_documents;
static size_t lsp_export_document_count;
static uint64_t lsp_export_hash(const char *path) {
  uint64_t h = UINT64_C(14695981039346656037);
  for (const unsigned char *p = (const unsigned char *)path; *p; ++p)
    h = (h ^ *p) * UINT64_C(1099511628211);
  return h;
}
static void lsp_export_unlink_lru(LspExportEntry *entry) {
  if (entry->prev) entry->prev->next = entry->next;
  else lsp_exports_head = entry->next;
  if (entry->next) entry->next->prev = entry->prev;
  else lsp_exports_tail = entry->prev;
  entry->prev = entry->next = NULL;
}
static void lsp_export_push_front(LspExportEntry *entry) {
  entry->prev = NULL;
  entry->next = lsp_exports_head;
  if (lsp_exports_head) lsp_exports_head->prev = entry;
  else lsp_exports_tail = entry;
  lsp_exports_head = entry;
}
static void lsp_export_unlink_hash(LspExportEntry *entry) {
  size_t slot = (size_t)entry->hash & (LSP_EXPORT_BUCKETS - 1);
  LspExportEntry **link = &lsp_exports_buckets[slot];
  while (*link && *link != entry) link = &(*link)->hash_next;
  if (*link) *link = entry->hash_next;
  entry->hash_next = NULL;
}
void lsp_declaration_documents(LspDocument *documents, size_t count) {
  lsp_export_documents = documents;
  lsp_export_document_count = count;
}
static void lsp_export_free(LspExportEntry *entry) {
  for (size_t i = 0; i < entry->count; ++i) free(entry->names[i].name);
  free(entry->names);
  free(entry->path);
  free(entry);
}
void lsp_declarations_clear(void) {
  while (lsp_exports_head) {
    LspExportEntry *next = lsp_exports_head->next;
    lsp_export_free(lsp_exports_head);
    lsp_exports_head = next;
  }
  lsp_exports_tail = NULL;
  memset(lsp_exports_buckets, 0, sizeof(lsp_exports_buckets));
  lsp_exports_count = lsp_exports_bytes = 0;
}
static bool lsp_export_stamp(const struct stat *a, const struct stat *b) {
  return a->st_dev == b->st_dev && a->st_ino == b->st_ino &&
      a->st_size == b->st_size && a->st_mtim.tv_sec == b->st_mtim.tv_sec &&
      a->st_mtim.tv_nsec == b->st_mtim.tv_nsec &&
      a->st_ctim.tv_sec == b->st_ctim.tv_sec && a->st_ctim.tv_nsec == b->st_ctim.tv_nsec;
}
static bool lsp_visit_exports(const ExpSnapshot *snapshot, const char *text,
                              LspPublicVisitor visit, void *context) {
  if (!snapshot) return false;
  for (DynNode wrapper = dyn_node_first(dyn_node_root(exp_snapshot_tree(snapshot)));
       !dyn_node_null(wrapper); wrapper = dyn_node_next(wrapper)) {
    if (!lsp_work_step(1)) return true;
    DynDeclaration decl;
    if (!dyn_node_declaration(wrapper, &decl) || !decl.is_public) continue;
    size_t start = dyn_node_start(decl.name);
    if (visit(text + start, dyn_node_end(decl.name) - start, decl.kind, context)) return true;
  }
  return false;
}
static bool lsp_export_collect(const char *name, size_t length,
                                DynDeclarationKind kind, void *context) {
  LspExportEntry *entry = context;
  if (entry->count == entry->capacity) {
    size_t next_cap = entry->capacity ? entry->capacity * 2 : 16;
    if (next_cap < entry->capacity || next_cap > SIZE_MAX / sizeof(*entry->names))
      return true;
    LspExportName *names = realloc(entry->names, next_cap * sizeof(*names));
    if (!names) return true;
    entry->names = names;
    entry->bytes += (next_cap - entry->capacity) * sizeof(*names);
    entry->capacity = next_cap;
  }
  char *copy = strndup(name, length);
  if (!copy) return true;
  entry->names[entry->count++] = (LspExportName){copy, length, kind};
  entry->bytes += length + 1;
  return false;
}
bool lsp_public_declarations(const char *path, LspPublicVisitor visit,
                             void *context) {
  if (!lsp_work_step(1)) return true;
  for (size_t i = 0; i < lsp_export_document_count; ++i) {
    LspDocument *document = &lsp_export_documents[i];
    if (!strcmp(path, lsp_file_path(document->uri))) {
      ExpSnapshot *tree = document->syntax &&
                          document->parsed_revision == document->revision &&
                          exp_snapshot_retain(document->syntax)
          ? document->syntax : lsp_parse(document->text, lsp_document_length(document));
      bool stop = lsp_visit_exports(tree, document->text, visit, context);
      exp_snapshot_release(tree);
      return stop;
    }
  }
  struct stat stamp;
  if (stat(path, &stamp)) return false;
  uint64_t hash = lsp_export_hash(path);
  size_t slot = (size_t)hash & (LSP_EXPORT_BUCKETS - 1);
  for (LspExportEntry **link = &lsp_exports_buckets[slot]; *link; link = &(*link)->hash_next) {
    LspExportEntry *entry = *link;
    if (entry->hash != hash || strcmp(path, entry->path)) continue;
    if (lsp_export_stamp(&stamp, &entry->stamp)) {
      if (entry != lsp_exports_head) {
        lsp_export_unlink_lru(entry);
        lsp_export_push_front(entry);
      }
      for (size_t i = 0; i < entry->count; ++i) {
        if (!lsp_work_step(1)) return true;
        LspExportName *name = &entry->names[i];
        if (visit(name->name, name->length, name->kind, context)) return true;
      }
      return false;
    }
    *link = entry->hash_next;
    lsp_export_unlink_lru(entry);
    --lsp_exports_count; lsp_exports_bytes -= entry->bytes;
    lsp_export_free(entry);
    break;
  }
  char *text = lsp_read_source(path);
  if (!text) return false;
  ExpSnapshot *tree = lsp_parse(text, strlen(text));
  bool stop = lsp_visit_exports(tree, text, visit, context);
  LspExportEntry *entry = tree ? calloc(1, sizeof(*entry)) : NULL;
  if (entry) {
    entry->path = strdup(path);
    entry->hash = hash;
    entry->bytes = sizeof(*entry) + strlen(path) + 1;
    struct stat after;
    if (!entry->path || !lsp_work_step(1) || lsp_visit_exports(tree, text, lsp_export_collect, entry) ||
        entry->bytes > LSP_EXPORT_MAX_BYTES || stat(path, &after) || !lsp_export_stamp(&stamp, &after)) {
      lsp_export_free(entry);
    } else {
      while (lsp_exports_tail &&
             (lsp_exports_count >= LSP_EXPORT_MAX_ENTRIES ||
              lsp_exports_bytes + entry->bytes > LSP_EXPORT_MAX_BYTES)) {
        LspExportEntry *removed = lsp_exports_tail;
        lsp_export_unlink_hash(removed);
        lsp_export_unlink_lru(removed);
        --lsp_exports_count; lsp_exports_bytes -= removed->bytes;
        lsp_export_free(removed);
      }
      entry->stamp = stamp;
      entry->hash_next = lsp_exports_buckets[slot];
      lsp_exports_buckets[slot] = entry;
      lsp_export_push_front(entry);
      ++lsp_exports_count; lsp_exports_bytes += entry->bytes;
    }
  }
  exp_snapshot_release(tree);
  free(text);
  return stop;
}

typedef struct {
  char *buf;
  size_t cap, gap_start, gap_end;
} LspGapText;

static inline size_t gap_text_len(const LspGapText *g) {
  return g->gap_start + (g->cap - g->gap_end);
}

static inline unsigned char gap_text_at(const LspGapText *g, size_t pos) {
  return (unsigned char)(pos < g->gap_start ? g->buf[pos]
                                            : g->buf[pos + (g->gap_end - g->gap_start)]);
}

static bool gap_text_init(LspGapText *g, const char *src, size_t len) {
  if (len > DYN_MAX_SOURCE_BYTES) return false;
  size_t slack = len / 4 + 4096;
  if (slack > 1024u * 1024u) slack = 1024u * 1024u;
  size_t cap = len + slack + 1;
  char *buf = malloc(cap);
  if (!buf) return false;
  if (len) memcpy(buf, src, len);
  *g = (LspGapText){.buf = buf, .cap = cap, .gap_start = len, .gap_end = cap};
  return true;
}

static void gap_text_move(LspGapText *g, size_t pos) {
  if (pos < g->gap_start) {
    size_t move = g->gap_start - pos;
    g->gap_end -= move;
    memmove(g->buf + g->gap_end, g->buf + pos, move);
    g->gap_start = pos;
  } else if (pos > g->gap_start) {
    size_t move = pos - g->gap_start;
    memmove(g->buf + g->gap_start, g->buf + g->gap_end, move);
    g->gap_start += move;
    g->gap_end += move;
  }
}

static bool gap_text_reserve(LspGapText *g, size_t need) {
  if (g->gap_end - g->gap_start >= need) return true;
  size_t tail = g->cap - g->gap_end;
  size_t len = g->gap_start + tail;
  if (need > SIZE_MAX - len - 1) return false;
  size_t min_cap = len + need + 1;
  size_t cap = g->cap ? g->cap : 4096;
  while (cap < min_cap) {
    if (cap > SIZE_MAX / 2) { cap = min_cap; break; }
    cap *= 2;
  }
  char *nbuf = realloc(g->buf, cap);
  if (!nbuf) return false;
  size_t new_gap_end = cap - tail;
  if (tail) memmove(nbuf + new_gap_end, nbuf + g->gap_end, tail);
  g->buf = nbuf;
  g->cap = cap;
  g->gap_end = new_gap_end;
  return true;
}

typedef struct {
  uint32_t *items;
  size_t cap, gap_start, gap_end;
  int64_t after_delta;
} LspGapLines;

static inline size_t gap_lines_count(const LspGapLines *l) {
  return l->gap_start + (l->cap - l->gap_end);
}

static inline uint32_t gap_lines_get(const LspGapLines *l, size_t row) {
  if (row < l->gap_start) return l->items[row];
  return (uint32_t)((int64_t)l->items[row + (l->gap_end - l->gap_start)] + l->after_delta);
}

static bool gap_lines_init(LspGapLines *l, const char *text, size_t len,
                           const uint32_t *existing, uint32_t existing_count) {
  size_t count = existing && existing_count ? (size_t)existing_count : 1;
  if (!existing || !existing_count) {
    const char *p = text, *end = text + len;
    while (p < end) {
      const char *nl = memchr(p, '\n', (size_t)(end - p));
      if (!nl) break;
      ++count;
      p = nl + 1;
    }
  }
  size_t slack = count / 4 + 256;
  if (slack > 65536) slack = 65536;
  size_t cap = count + slack;
  if (cap < count || cap > SIZE_MAX / sizeof(*l->items)) return false;
  uint32_t *items = malloc(cap * sizeof(*items));
  if (!items) return false;
  if (existing && existing_count) {
    memcpy(items, existing, count * sizeof(*items));
  } else {
    items[0] = 0;
    size_t at = 1;
    const char *p = text, *end = text + len;
    while (p < end) {
      const char *nl = memchr(p, '\n', (size_t)(end - p));
      if (!nl) break;
      items[at++] = (uint32_t)((size_t)(nl - text) + 1);
      p = nl + 1;
    }
  }
  *l = (LspGapLines){.items = items, .cap = cap, .gap_start = count, .gap_end = cap, .after_delta = 0};
  return true;
}

static void gap_lines_move(LspGapLines *l, size_t pos) {
  if (pos < l->gap_start) {
    size_t move = l->gap_start - pos;
    size_t dst_base = l->gap_end - move;
    int64_t delta = l->after_delta;
    for (size_t i = move; i > 0; --i)
      l->items[dst_base + i - 1] = (uint32_t)((int64_t)l->items[pos + i - 1] - delta);
    l->gap_start = pos;
    l->gap_end = dst_base;
  } else if (pos > l->gap_start) {
    size_t move = pos - l->gap_start;
    int64_t delta = l->after_delta;
    for (size_t i = 0; i < move; ++i)
      l->items[l->gap_start + i] = (uint32_t)((int64_t)l->items[l->gap_end + i] + delta);
    l->gap_start += move;
    l->gap_end += move;
  }
  if (l->gap_end == l->cap) l->after_delta = 0;
}

static bool gap_lines_reserve(LspGapLines *l, size_t need) {
  if (l->gap_end - l->gap_start >= need) return true;
  size_t tail = l->cap - l->gap_end;
  size_t count = l->gap_start + tail;
  if (need > SIZE_MAX / sizeof(*l->items) - count) return false;
  size_t min_cap = count + need;
  size_t cap = l->cap ? l->cap : 256;
  while (cap < min_cap) {
    if (cap > SIZE_MAX / (2 * sizeof(*l->items))) { cap = min_cap; break; }
    cap *= 2;
  }
  uint32_t *nitems = realloc(l->items, cap * sizeof(*nitems));
  if (!nitems) return false;
  size_t new_gap_end = cap - tail;
  if (tail) memmove(nitems + new_gap_end, nitems + l->gap_end, tail * sizeof(*nitems));
  l->items = nitems;
  l->cap = cap;
  l->gap_end = new_gap_end;
  return true;
}

static bool gap_text_offset(const LspGapText *g, const LspGapLines *l,
                            size_t line, size_t character, bool utf8,
                            size_t *offset_out) {
  size_t lc = gap_lines_count(l);
  size_t total = gap_text_len(g);
  if (line > lc) return false;
  if (line == lc) {
    if (character == 0) {
      *offset_out = total;
      return true;
    }
    return false;
  }
  size_t line_start = gap_lines_get(l, line);
  size_t line_end = line + 1 < lc ? (size_t)gap_lines_get(l, line + 1) - 1 : total;
  size_t line_len = line_end - line_start;
  if (utf8) {
    size_t col = character < line_len ? character : line_len;
    *offset_out = line_start + col;
    return true;
  }
  size_t bytes = 0, units = 0;
  while (bytes < line_len && units < character) {
    unsigned char c = gap_text_at(g, line_start + bytes);
    unsigned width = c < 0x80 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
    unsigned valid = 1;
    while (valid < width && bytes + valid < line_len &&
           (gap_text_at(g, line_start + bytes + valid) & 0xc0) == 0x80)
      ++valid;
    if (valid != width) width = 1;
    unsigned step = width == 4 ? 2 : 1;
    if (units + step > character) break;
    bytes += width;
    units += step;
  }
  *offset_out = line_start + bytes;
  return true;
}

static bool gap_apply_change(LspGapText *gt, LspGapLines *gl,
                             const char *replacement, size_t rep_len,
                             size_t sl, size_t sc, size_t el, size_t ec,
                             bool utf8) {
  size_t start_off = 0, end_off = 0;
  if (!gap_text_offset(gt, gl, sl, sc, utf8, &start_off) ||
      !gap_text_offset(gt, gl, el, ec, utf8, &end_off) ||
      end_off < start_off)
    return false;
  size_t old_len = gap_text_len(gt);
  size_t tail_len = old_len - end_off;
  if (start_off > DYN_MAX_SOURCE_BYTES ||
      rep_len > DYN_MAX_SOURCE_BYTES - start_off ||
      tail_len > DYN_MAX_SOURCE_BYTES - start_off - rep_len)
    return false;
  /* Update text gap buffer. */
  gap_text_move(gt, start_off);
  gt->gap_end += end_off - start_off;
  if (!gap_text_reserve(gt, rep_len)) return false;
  if (rep_len) {
    memcpy(gt->buf + gt->gap_start, replacement, rep_len);
    gt->gap_start += rep_len;
  }
  /* Update line_starts gap buffer. */
  size_t lc = gap_lines_count(gl);
  size_t first_removed = sl < lc ? sl + 1 : lc;
  size_t last_removed_excl = el < lc ? el + 1 : lc;
  size_t del_lines = last_removed_excl > first_removed
                         ? last_removed_excl - first_removed
                         : 0;
  size_t rep_newlines = 0;
  for (const char *p = replacement, *e = replacement + rep_len; p < e;) {
    const char *nl = memchr(p, '\n', (size_t)(e - p));
    if (!nl) break;
    ++rep_newlines;
    p = nl + 1;
  }
  gap_lines_move(gl, first_removed);
  gl->gap_end += del_lines;
  if (rep_newlines) {
    if (!gap_lines_reserve(gl, rep_newlines)) return false;
    for (const char *p = replacement, *e = replacement + rep_len; p < e;) {
      const char *nl = memchr(p, '\n', (size_t)(e - p));
      if (!nl) break;
      gl->items[gl->gap_start++] = (uint32_t)(start_off + (size_t)(nl - replacement) + 1);
      p = nl + 1;
    }
  }
  int64_t byte_delta = (int64_t)rep_len - (int64_t)(end_off - start_off);
  if (gl->gap_end < gl->cap) gl->after_delta += byte_delta;
  return true;
}

typedef struct {
  char *start, *end;
  bool has_range;
} LspChangeSpan;

char *lsp_apply_changes(LspDocument *document, char *body,
                        size_t *out_length, uint32_t **out_line_starts,
                        uint32_t *out_line_count) {
  if (out_length) *out_length = 0;
  if (out_line_starts) *out_line_starts = NULL;
  if (out_line_count) *out_line_count = 0;
  char *changes = (char *)lsp_json_find(body, "\"contentChanges\"");
  if (!changes || *changes++ != '[')
    return NULL;
  LspChangeSpan stack_spans[16];
  LspChangeSpan *spans = stack_spans;
  size_t span_count = 0, span_cap = 16;
  size_t last_full = SIZE_MAX;
  bool valid_list = true;
  for (;;) {
    while (isspace((unsigned char)*changes)) ++changes;
    if (*changes == ']') break;
    if (*changes != '{') { valid_list = false; break; }
    char *end = changes;
    unsigned depth = 0;
    bool quoted = false;
    for (; *end; ++end) {
      if (quoted) {
        if (*end == '\\') {
          if (!end[1]) break;
          ++end;
        } else if (*end == '"')
          quoted = false;
        continue;
      }
      if (*end == '"') { quoted = true; continue; }
      if (*end == '{') ++depth;
      else if (*end == '}' && !--depth) { ++end; break; }
    }
    if (depth || quoted) { valid_list = false; break; }
    char saved = *end;
    *end = 0;
    const char *range_val = lsp_json_member(changes, "\"range\"");
    bool has_range = range_val != NULL && strncmp(range_val, "null", 4) != 0;
    *end = saved;
    if (span_count == span_cap) {
      size_t ncap = span_cap * 2;
      if (ncap < span_cap || ncap > SIZE_MAX / sizeof(*spans)) { valid_list = false; break; }
      LspChangeSpan *grown = spans == stack_spans ? malloc(ncap * sizeof(*grown))
                                                  : realloc(spans, ncap * sizeof(*grown));
      if (!grown) { valid_list = false; break; }
      if (spans == stack_spans) memcpy(grown, stack_spans, span_count * sizeof(*grown));
      spans = grown;
      span_cap = ncap;
    }
    spans[span_count] = (LspChangeSpan){changes, end, has_range};
    if (!has_range) last_full = span_count;
    ++span_count;
    changes = end;
    while (isspace((unsigned char)*changes)) ++changes;
    if (*changes == ']') break;
    if (*changes++ != ',') { valid_list = false; break; }
  }
  if (!valid_list) {
    if (spans != stack_spans) free(spans);
    return NULL;
  }
  if (span_count == 0) {
    if (spans != stack_spans) free(spans);
    size_t len = lsp_document_length(document);
    char *copy = malloc(len + 1);
    if (!copy) return NULL;
    memcpy(copy, document->text, len + 1);
    if (out_length) *out_length = len;
    return copy;
  }
  /* Validate skipped earlier items before the last full-text replacement so
     malformed changes are still rejected, without allocating or copying old text. */
  if (last_full != SIZE_MAX) {
    for (size_t i = 0; i < last_full; ++i) {
      char saved = *spans[i].end;
      *spans[i].end = 0;
      bool ok = lsp_json_member(spans[i].start, "\"text\"") != NULL;
      if (ok && spans[i].has_range) {
        size_t sl, sc, el, ec;
        ok = json_member_range(spans[i].start, &sl, &sc, &el, &ec);
      }
      *spans[i].end = saved;
      if (!ok) {
        if (spans != stack_spans) free(spans);
        return NULL;
      }
    }
    /* Fast path: last change is a full-text replacement — skip strdup(document->text). */
    if (last_full == span_count - 1) {
      char saved = *spans[last_full].end;
      *spans[last_full].end = 0;
      char *replacement = json_member_string(spans[last_full].start, "\"text\"", DYN_MAX_SOURCE_BYTES);
      *spans[last_full].end = saved;
      if (spans != stack_spans) free(spans);
      if (!replacement) return NULL;
      size_t rlen = strlen(replacement);
      if (rlen > DYN_MAX_SOURCE_BYTES) { free(replacement); return NULL; }
      if (out_length) *out_length = rlen;
      return replacement;
    }
  }
  /* Seed gap buffer from either the last full replacement or document->text. */
  LspGapText gt = {0};
  LspGapLines gl = {0};
  size_t first_inc = 0;
  bool seeded = false;
  if (last_full != SIZE_MAX) {
    char saved = *spans[last_full].end;
    *spans[last_full].end = 0;
    char *base = json_member_string(spans[last_full].start, "\"text\"", DYN_MAX_SOURCE_BYTES);
    *spans[last_full].end = saved;
    if (base) {
      size_t blen = strlen(base);
      if (blen <= DYN_MAX_SOURCE_BYTES)
        seeded = gap_text_init(&gt, base, blen) && gap_lines_init(&gl, base, blen, NULL, 0);
      free(base);
    }
    first_inc = last_full + 1;
  } else {
    size_t dlen = lsp_document_length(document);
    const uint32_t *existing_ls = (document->line_starts && document->lines_revision == document->revision)
                                      ? document->line_starts : NULL;
    uint32_t existing_lc = existing_ls ? document->line_count : 0;
    seeded = gap_text_init(&gt, document->text, dlen) &&
             gap_lines_init(&gl, document->text, dlen, existing_ls, existing_lc);
    first_inc = 0;
  }
  bool utf8 = lsp_wire_is_utf8();
  bool ok = seeded;
  for (size_t i = first_inc; ok && i < span_count; ++i) {
    char saved = *spans[i].end;
    *spans[i].end = 0;
    size_t sl = 0, sc = 0, el = 0, ec = 0;
    char *replacement = json_member_string(spans[i].start, "\"text\"", DYN_MAX_SOURCE_BYTES);
    if (!replacement || !json_member_range(spans[i].start, &sl, &sc, &el, &ec)) {
      ok = false;
    } else {
      ok = gap_apply_change(&gt, &gl, replacement, strlen(replacement), sl, sc, el, ec, utf8);
    }
    free(replacement);
    *spans[i].end = saved;
  }
  if (spans != stack_spans) free(spans);
  if (!ok || !gap_text_reserve(&gt, 1)) {
    free(gt.buf);
    free(gl.items);
    return NULL;
  }
  /* Compact text gap buffer into a NUL-terminated string. */
  size_t final_len = gap_text_len(&gt);
  size_t tail = gt.cap - gt.gap_end;
  if (tail) memmove(gt.buf + gt.gap_start, gt.buf + gt.gap_end, tail);
  gt.buf[final_len] = 0;
  if (gt.cap > final_len + 4096) {
    char *shrunk = realloc(gt.buf, final_len + 1);
    if (shrunk) gt.buf = shrunk;
  }
  /* Compact line_starts gap buffer and apply any remaining after_delta. */
  size_t final_lines = gap_lines_count(&gl);
  gap_lines_move(&gl, final_lines);
  if (gl.cap > final_lines + 512) {
    uint32_t *shrunk = realloc(gl.items, final_lines * sizeof(*shrunk));
    if (shrunk) gl.items = shrunk;
  }
  if (out_length) *out_length = final_len;
  if (out_line_starts && out_line_count) {
    *out_line_starts = gl.items;
    *out_line_count = (uint32_t)final_lines;
  } else {
    free(gl.items);
  }
  return gt.buf;
}

bool identifier_at(const char *text, size_t line, size_t character,
                   const char **start, size_t *length) {
  if (!text)
    return false;
  const char *p = text;
  for (size_t n = 0; n < line; ++n) {
    p = strchr(p, '\n');
    if (!p)
      return false;
    ++p;
  }
  const char *end = strchr(p, '\n');
  if (!end)
    end = p + strlen(p);
  if ((size_t)(end - p) <= character)
    return false;
  const char *at = p + character;
  if (!(isalnum((unsigned char)*at) || *at == '_'))
    return false;
  const char *a = at, *b = at + 1;
  while (a > p && (isalnum((unsigned char)a[-1]) || a[-1] == '_'))
    --a;
  while (b < end && (isalnum((unsigned char)*b) || *b == '_'))
    ++b;
  *start = a;
  *length = (size_t)(b - a);
  return true;
}

static bool find_declaration_in_tree(const ExpSnapshotTree *tree,
                                     const LspDocument *document,
                                     const char *text, const char *word,
                                     size_t word_length, size_t *line,
                                     size_t *column, const char **display,
                                     size_t *display_length) {
  if (!tree)
    return false;
  for (DynNode wrapper = dyn_node_first(dyn_node_root(tree));
       !dyn_node_null(wrapper); wrapper = dyn_node_next(wrapper)) {
    DynDeclaration decl;
    if (!dyn_node_declaration(wrapper, &decl))
      continue;
    size_t start = dyn_node_start(decl.name);
    if (dyn_node_end(decl.name) - start != word_length ||
        memcmp(text + start, word, word_length))
      continue;
    DynPoint point = document ? lsp_point(document, (uint32_t)start)
                              : dyn_text_point(text, (uint32_t)start);
    *line = point.row;
    *column = point.column;
    *display = text + dyn_node_start(decl.node);
    const char *p = *display;
    const char *limit = text + dyn_node_end(decl.node);
    int paren = 0;
    while (p < limit && *p) {
      if (*p == '(') ++paren;
      else if (*p == ')' && paren > 0) --paren;
      else if (*p == '\n' && paren == 0) break;
      else if (*p == '{' && paren == 0) break;
      ++p;
    }
    while (p > *display && (p[-1] == ' ' || p[-1] == '\t' || p[-1] == '\r')) --p;
    *display_length = (size_t)(p - *display);
    return true;
  }
  return false;
}

bool lsp_document_find_declaration(LspDocument *document, const char *word,
                                   size_t word_length, size_t *line,
                                   size_t *column, const char **display,
                                   size_t *display_length) {
  if (!document || !document->text)
    return false;
  if (document->parsed_revision != document->revision)
    (void)lsp_document_parse(document);
  return find_declaration_in_tree(lsp_tree(document), document, document->text,
                                  word, word_length, line, column, display,
                                  display_length);
}

bool find_declaration(const char *text, const char *word, size_t word_length,
                      size_t *line, size_t *column, const char **display,
                      size_t *display_length) {
  if (!text)
    return false;
  for (size_t i = 0; i < lsp_export_document_count; ++i) {
    LspDocument *document = &lsp_export_documents[i];
    if (document->text == text)
      return lsp_document_find_declaration(document, word, word_length, line,
                                           column, display, display_length);
  }
  ExpSnapshot *tree = lsp_parse(text, strlen(text));
  if (!tree)
    return false;
  bool found = find_declaration_in_tree(exp_snapshot_tree(tree), NULL, text,
                                        word, word_length, line, column,
                                        display, display_length);
  exp_snapshot_release(tree);
  return found;
}

DynPoint lsp_text_end(const char *text) {
  DynPoint point = {0, 0};
  for (; *text; ++text) {
    if (*text == '\n') {
      ++point.row;
      point.column = 0;
    } else
      ++point.column;
  }
  return point;
}

void lsp_document_lines(LspDocument *document) {
  free(document->line_starts);
  document->line_starts = NULL; document->line_count = 0;
  size_t length = lsp_document_length(document);
  uint32_t count = 1;
  const char *p = document->text, *end = document->text + length;
  while (p < end) {
    const char *nl = memchr(p, '\n', (size_t)(end - p));
    if (!nl) break;
    ++count;
    p = nl + 1;
  }
  uint32_t *starts = malloc(count * sizeof(*starts));
  if (!starts) return;
  starts[0] = 0;
  uint32_t at = 1;
  p = document->text;
  while (p < end) {
    const char *nl = memchr(p, '\n', (size_t)(end - p));
    if (!nl) break;
    starts[at++] = (uint32_t)((size_t)(nl - document->text) + 1);
    p = nl + 1;
  }
  document->line_starts = starts;
  document->line_count = count;
  document->lines_revision = document->revision;
}

bool lsp_document_parse(LspDocument *document) {
  if (document->parsed_revision == document->revision &&
      (document->syntax || document->syntax_too_deep))
    return true;
  DynContext parse_context = {.target = lsp_target_current(), .work = lsp_work_current()};
  ExpSnapshot *tree = lsp_parse(document->text, lsp_document_length(document));
  exp_snapshot_release(document->syntax);
  document->syntax = tree;
  if (!document->line_starts || document->lines_revision != document->revision)
    lsp_document_lines(document);
  document->parsed_revision = document->revision;
  if (!tree && !dyn_work_step(&parse_context, 0)) {
    document->syntax_too_deep = false;
    return false;
  }
  document->syntax_too_deep = !tree;
  return true;
}

bool lsp_publish_syntax(LspDocument *document) {
  if (!document->uri || !document->text)
    return false;
  if (!lsp_document_parse(document))
    return false;
  size_t length = lsp_document_length(document);
  ExpSnapshot *tree = document->syntax;
  const ExpSnapshotTree *syntax = exp_snapshot_tree(tree);
  uint32_t errors = !document->syntax_too_deep && syntax
                        ? (syntax->error_count < DYN_SYNTAX_ERROR_LIMIT ? syntax->error_count : DYN_SYNTAX_ERROR_LIMIT)
                        : 0;
  /* Never flash an empty publishDiagnostics before semantic analysis finishes:
     only send syntax diagnostics early when syntax errors actually exist. */
  if (!document->syntax_too_deep && !errors)
    return false;
  if (document->published_syntax_revision == document->revision)
    return true;
  char *uri = json_escape(document->uri, strlen(document->uri));
  if (!uri) return true;
  char version_field[64] = "";
  if (document->has_version)
    snprintf(version_field, sizeof(version_field), ",\"version\":%lld", (long long)document->version);
  if (document->syntax_too_deep) {
    size_t capacity = strlen(uri) + 448;
    char *body = malloc(capacity);
    if (body) {
      snprintf(body, capacity, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":\"%s\"%s,\"diagnostics\":[{\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":0,\"character\":0}},\"severity\":1,\"message\":\"syntax nesting exceeds 1024 tree levels\"}]}}", uri, version_field);
      lsp_send(body); free(body);
    }
    document->published_syntax_revision = document->revision;
    free(uri);
    return true;
  }
  /* Every recovered error, with the parser's message for its token. */
  size_t capacity = strlen(uri) + 320 + (size_t)errors * 1024;
  char *body = malloc(capacity);
  if (body) {
    size_t at = (size_t)lsp_bounded_printf(body, capacity,
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\","
        "\"params\":{\"uri\":\"%s\"%s,\"diagnostics\":[", uri, version_field);
    size_t unclosed_at = SIZE_MAX;
    bool first = true;
    for (uint32_t i = 0; i < errors; ++i) {
      const ExpSyntaxError *error = &syntax->errors[i];
      char message[256];
      uint32_t end, offset = error->offset;
      dyn_syntax_error_message(document->text, length, error->offset, error->message,
                               error->expected, message, sizeof(message), &end);
      DynSyntaxFix fix;
      dyn_syntax_hint(document->text, length, error->offset, error->message, message, sizeof(message), &fix);
      /* An unclosed block is reported once, at its '{'. */
      size_t open_at;
      if (dyn_syntax_unclosed(document->text, length, error->offset, error->expected, &open_at)) {
        if (open_at == unclosed_at) continue;
        unclosed_at = open_at;
        snprintf(message, sizeof(message), "unclosed '{': no '}' closes this block");
        fix = (DynSyntaxFix){0};
        offset = (uint32_t)open_at;
        end = offset + 1;
      }
      char data[512];
      DynPoint fix_start = lsp_point(document, (uint32_t)fix.start), fix_end = lsp_point(document, (uint32_t)fix.end);
      lsp_fix_data(data, sizeof(data), fix.set, true, fix_start.row + 1, fix_start.column + 1, fix_end.row + 1,
                   fix_end.column + 1, fix.replacement, NULL);
      char *escaped = json_escape(message, strlen(message));
      DynPoint a = lsp_point(document, offset), b = lsp_point(document, end);
      if (a.row == b.row && a.column == b.column)
        ++b.column;
      at += (size_t)lsp_bounded_printf(body + at, capacity - at,
          "%s{\"range\":{\"start\":{\"line\":%u,\"character\":%u},\"end\":{"
          "\"line\":%u,\"character\":%u}},\"severity\":1,\"source\":\"dyn\","
          "\"code\":\"syntax\",\"message\":\"%s\"%s}",
          first ? "" : ",", a.row, a.column, b.row, b.column, escaped ? escaped : "syntax error", data);
      first = false;
      free(escaped);
    }
    lsp_bounded_printf(body + at, capacity - at, "]}}");
    lsp_send(body);
  }
  document->published_syntax_revision = document->revision;
  free(body);
  free(uri);
  return syntax->error_count != 0;
}
