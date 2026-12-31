#define _POSIX_C_SOURCE 200809L
#include "dyn.h"
#include "dyn_compact.h"
#include "dyn_pool.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifndef _WIN32
#include <fcntl.h>
#endif
#include "host.h"
#ifndef _WIN32
extern char *realpath(const char *, char *);
#endif
#ifndef _WIN32
#include <pthread.h>
#include <stdatomic.h>
#endif

/* Bound compiler memory from accidental/generated hostile source inputs. */
#define DYN_MAX_SOURCE_BYTES (64u * 1024u * 1024u)
#define DYN_MAX_MODULE_BYTES (256u * 1024u * 1024u)
#define DYN_MAX_MODULE_SOURCES 4096u

char *dyn_path_join(const char *a, const char *b) {
  size_t an = strlen(a), bn = strlen(b);
  bool slash = an && a[an - 1] != '/';
  char *r = malloc(an + (size_t)slash + bn + 1);
  if (!r)
    return NULL;
  memcpy(r, a, an);
  if (slash)
    r[an++] = '/';
  memcpy(r + an, b, bn + 1);
  return r;
}
char *dyn_path_basename(const char *path) {
  char resolved[4096];
  if ((strcmp(path, ".") == 0 || strcmp(path, "..") == 0) &&
      getcwd(resolved, sizeof(resolved))) {
#ifdef _WIN32
    dyn_host_slashes(resolved);
#endif
    if (strcmp(path, "..") == 0) {
      char *slash = strrchr(resolved, '/');
      if (slash && slash != resolved)
        *slash = 0;
    }
    path = resolved;
  }
  size_t n = strlen(path);
  while (n > 1 && (path[n - 1] == '/'
#ifdef _WIN32
                   || path[n - 1] == '\\'
#endif
                   ))
    --n;
  size_t start = n;
  while (start && path[start - 1] != '/'
#ifdef _WIN32
         && path[start - 1] != '\\'
#endif
         )
    --start;
  char *r = malloc(n - start + 1);
  if (!r)
    return NULL;
  memcpy(r, path + start, n - start);
  r[n - start] = 0;
  return r;
}
bool dyn_path_is_directory(const char *path) {
  struct stat st;
  return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}
/* Prepares a loaded source and records its #target answer for this text. */
static bool source_prepare(DynSource *source) {
  dyn_source_target_record(source);
  return dyn_source_prepare(source);
}
static int source_compare(const void *a, const void *b) {
  return strcmp(((const DynSource *)a)->path, ((const DynSource *)b)->path);
}
static int prepare_failure(DynSource *s, bool quiet) {
  if (!dyn_work_step(&s->context, 0)) {
    if (!quiet) dyn_diagnostic(&s->context, "error", s->path, 1, 1, 1, 1, "analysis work budget exceeded");
    return 1;
  }
  if (s->syntax_too_deep)
    if (!quiet) dyn_diagnostic(&s->context, "error", s->path, 1, 1, 1, 1,
                   "syntax nesting exceeds 1024 tree levels");
  bool syntax_error = quiet ? s->syntax_error != NULL : dyn_source_report_syntax(s);
  return s->syntax_too_deep || syntax_error ? 1 : 2;
}
#ifndef _WIN32
typedef struct {
  DynSources *sources;
  bool *prepared;
  atomic_size_t next;
} PrepareJobs;
static void prepare_worker(void *raw, unsigned id, unsigned total) {
  (void)id; (void)total;
  PrepareJobs *jobs = raw;
  for (;;) {
    size_t i = atomic_fetch_add(&jobs->next, 1);
    if (i >= jobs->sources->count) return;
    jobs->prepared[i] = source_prepare(&jobs->sources->items[i]);
  }
}
#endif
/* Parses every file read by sources_load on several threads, then reports
   the first failure in directory order, as the serial loop would have. */
static int prepare_parallel(DynSources *out, bool quiet) {
  bool *prepared = calloc(out->count ? out->count : 1, sizeof(bool));
  if (!prepared) return 2;
#ifndef _WIN32
  PrepareJobs jobs = {.sources = out, .prepared = prepared};
  atomic_init(&jobs.next, 0);
  unsigned workers = dyn_pool_online();
  if (workers > out->count) workers = (unsigned)out->count;
  dyn_pool_run(prepare_worker, &jobs, workers);
#else
  for (size_t i = 0; i < out->count; ++i) prepared[i] = source_prepare(&out->items[i]);
#endif
  int result = 0;
  for (size_t i = 0; i < out->count && !result; ++i)
    if (!prepared[i]) result = prepare_failure(&out->items[i], quiet);
  free(prepared);
  return result;
}
/* Set by `dyn run file.dyn`: in that directory, load only that file. */
static const char *single_directory, *single_name;
void dyn_sources_single_file(const char *directory, const char *name) {
  single_directory = directory;
  single_name = name;
}
static int read_source_file(DynSource *s, const DynContext *context, const char *path,
                            bool parallel, bool quiet) {
  memset(s, 0, sizeof(*s));
  if (context)
    s->context = *context;
  s->path = strdup(path);
  if (!s->path) return 2;
#if !defined(_WIN32) && !defined(fread) && !defined(fseek)
  int fd = open(s->path, O_RDONLY);
  if (fd < 0) {
    if (!quiet) fprintf(stderr, "error: cannot read '%s'\n", s->path);
    return 1;
  }
  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
    close(fd);
    if (!quiet) fprintf(stderr, "error: cannot read '%s'\n", s->path);
    return 1;
  }
  uint64_t size = (uint64_t)st.st_size;
  if (size > DYN_MAX_SOURCE_BYTES) {
    if (!quiet) fprintf(stderr, "error: source '%s' exceeds 64 MiB limit\n", s->path);
    close(fd);
    return 1;
  }
  if (!dyn_work_step(&s->context, size + 1)) {
    if (!quiet) dyn_diagnostic(&s->context, "error", s->path, 1, 1, 1, 1, "analysis work budget exceeded or cancelled");
    close(fd);
    return 1;
  }
  s->text = malloc((size_t)size + 1);
  if (!s->text) {
    close(fd);
    return 2;
  }
  size_t got = 0;
  bool failed = false;
  while (got < (size_t)size) {
    ssize_t n = read(fd, s->text + got, (size_t)size - got);
    if (n < 0) {
      if (errno == EINTR) continue;
      failed = true;
      break;
    }
    if (n == 0) { failed = true; break; }
    got += (size_t)n;
  }
  s->length = got;
  s->text[got] = 0;
  if (close(fd) != 0) failed = true;
#else
  FILE *f = fopen(s->path, "rb");
  if (!f) {
    if (!quiet) fprintf(stderr, "error: cannot read '%s'\n", s->path);
    return 1;
  }
  if (fseek(f, 0, SEEK_END)) { fclose(f); return 1; }
  long size = ftell(f);
  if (size < 0 || fseek(f, 0, SEEK_SET)) { fclose(f); return 1; }
  if ((unsigned long)size > DYN_MAX_SOURCE_BYTES) {
    if (!quiet) fprintf(stderr, "error: source '%s' exceeds 64 MiB limit\n", s->path);
    fclose(f);
    return 1;
  }
  if (!dyn_work_step(&s->context, (uint64_t)size + 1)) {
    if (!quiet) dyn_diagnostic(&s->context, "error", s->path, 1, 1, 1, 1, "analysis work budget exceeded or cancelled");
    fclose(f);
    return 1;
  }
  s->text = malloc((size_t)size + 1);
  if (!s->text) { fclose(f); return 2; }
  s->length = fread(s->text, 1, (size_t)size, f);
  s->text[s->length] = 0;
  bool failed = s->length != (size_t)size || ferror(f);
  if (fclose(f)) failed = true;
#endif
  if (failed) {
    if (!quiet) fprintf(stderr, "error: cannot completely read '%s'\n", s->path);
    return 1;
  }
  if (!parallel && !source_prepare(s))
    return prepare_failure(s, quiet);
  return 0;
}
static int sources_load(const DynContext *context, const char *dir,
                        DynSources *out, bool quiet) {
  /* A path naming one .dyn file loads that file alone, as a module of one:
     the editor's view of `dyn run hello.dyn`. */
  char parent[4096];
  const char *only = NULL;
  size_t dir_length = strlen(dir);
  if (dir_length > 4 && !strcmp(dir + dir_length - 4, ".dyn") && !dyn_path_is_directory(dir)) {
    const char *slash = strrchr(dir, '/');
    if (slash && (size_t)(slash - dir) < sizeof(parent)) {
      snprintf(parent, sizeof(parent), "%.*s", slash == dir ? 1 : (int)(slash - dir), dir);
      only = slash + 1;
      dir = parent;
    }
  }
  bool single = only || (single_directory && !strcmp(dir, single_directory));
  const char *single_file = only ? only : single_name;
  memset(out, 0, sizeof(*out));
  /* Budgeted and cached editor analysis share mutable context state, so
     only plain command loads parse on several threads. */
  bool parallel = !quiet && context && !context->work && !context->syntax_cache;
  if (single && single_file) {
    size_t fn_len = strlen(single_file);
    if (fn_len >= 5 && strcmp(single_file + fn_len - 4, ".dyn") == 0) {
      char *joined = dyn_path_join(dir, single_file);
      if (!joined) return 2;
      if (access(joined, F_OK) == 0) {
        DynSource *items = malloc(sizeof(*items));
        if (!items) { free(joined); return 2; }
        out->items = items;
        out->count = 1;
        int rc = read_source_file(&out->items[0], context, joined, false, quiet);
        free(joined);
        return rc;
      }
      free(joined);
      if (!dyn_path_is_directory(dir)) {
        if (!quiet) fprintf(stderr, "error: cannot open module directory '%s'\n", dir);
        return 1;
      }
      return 0;
    }
    return 0;
  }
  /* An error stops the serial loop after parsing every earlier file; report
     an earlier syntax error first here too. */
#define EARLIER(skip) do { if (parallel) { size_t all = out->count; out->count -= (skip); \
    int earlier = prepare_parallel(out, quiet); out->count = all; if (earlier) return earlier; } } while (0)
  DIR *d = opendir(dir);
  if (!d) {
    if (!quiet) fprintf(stderr, "error: cannot open module directory '%s'\n", dir);
    return 1;
  }
  size_t capacity = 0;
  struct dirent *entry;
  while ((entry = readdir(d))) {
    size_t n = strlen(entry->d_name);
    if (n < 5 || strcmp(entry->d_name + n - 4, ".dyn") != 0)
      continue;
    if (single && strcmp(entry->d_name, single_file)) continue;
    if (!single && !(context && context->include_tests) &&
        n >= 9 && strcmp(entry->d_name + n - 9, "_test.dyn") == 0)
      continue;
    if (!single && !(context && context->include_checkers) &&
        n >= 12 && strcmp(entry->d_name + n - 12, "_checker.dyn") == 0)
      continue;
    if (out->count == DYN_MAX_MODULE_SOURCES) {
      closedir(d);
      EARLIER(0);
      if (!quiet) fprintf(stderr, "error: module exceeds 4096 source-file limit\n");
      return 1;
    }
    if (out->count == capacity) {
      size_t next = capacity ? capacity * 2 : 16;
      DynSource *items = realloc(out->items, next * sizeof(*items));
      if (!items) {
        closedir(d);
        return 2;
      }
      out->items = items;
      capacity = next;
    }
    char *joined = dyn_path_join(dir, entry->d_name);
    if (!joined) {
      closedir(d);
      return 2;
    }
    DynSource *s = &out->items[out->count++];
    int rc = read_source_file(s, context, joined, parallel, quiet);
    free(joined);
    if (rc) {
      closedir(d);
      if (rc == 1) EARLIER(1);
      return rc;
    }
  }
  closedir(d);
  if (parallel) {
    int result = prepare_parallel(out, quiet);
    if (result) return result;
  }
#undef EARLIER
  if (out->count > 1)
    qsort(out->items, out->count, sizeof(*out->items), source_compare);
  return 0;
}
int dyn_sources_load(const DynContext *context, const char *dir,
                     DynSources *out) {
  int result = sources_load(context, dir, out, false);
  if (result)
    dyn_sources_free(out);
  return result;
}
int dyn_sources_load_quiet(const DynContext *context, const char *dir,
                           DynSources *out) {
  int result = sources_load(context, dir, out, true);
  if (result)
    dyn_sources_free(out);
  return result;
}
void dyn_module_table_free(DynModuleTable *t) {
  if (!t) return;
  for (size_t i = 0; i < t->count; ++i) {
    free(t->modules[i].dir);
    free(t->modules[i].symbol_path);
    for (size_t j = 0; j < t->modules[i].alias_count; ++j)
      free(t->modules[i].aliases[j].name);
    free(t->modules[i].aliases);
  }
  free(t->modules);
  t->modules = NULL;
  t->count = 0;
}
bool dyn_module_table_copy(const DynModuleTable *src, DynModuleTable *dst) {
  memset(dst, 0, sizeof(*dst));
  if (!src || !src->count) return true;
  dst->modules = calloc(src->count, sizeof(*dst->modules));
  if (!dst->modules) return false;
  dst->count = src->count;
  for (size_t i = 0; i < src->count; ++i) {
    const DynModuleInfo *sm = &src->modules[i];
    DynModuleInfo *dm = &dst->modules[i];
    dm->owner_hash = sm->owner_hash;
    dm->is_root = sm->is_root;
    if (sm->dir && !(dm->dir = strdup(sm->dir))) { dyn_module_table_free(dst); return false; }
    if (sm->symbol_path && !(dm->symbol_path = strdup(sm->symbol_path))) { dyn_module_table_free(dst); return false; }
    if (sm->alias_count) {
      dm->aliases = calloc(sm->alias_count, sizeof(*dm->aliases));
      if (!dm->aliases) { dyn_module_table_free(dst); return false; }
      dm->alias_count = sm->alias_count;
      for (size_t j = 0; j < sm->alias_count; ++j) {
        dm->aliases[j].module_id = sm->aliases[j].module_id;
        dm->aliases[j].name_len = sm->aliases[j].name_len;
        if (sm->aliases[j].name && !(dm->aliases[j].name = strdup(sm->aliases[j].name))) {
          dyn_module_table_free(dst);
          return false;
        }
      }
    }
  }
  return true;
}
void dyn_sources_free(DynSources *sources) {
  for (size_t i = 0; i < sources->count; ++i)
    dyn_source_free(&sources->items[i]);
  free(sources->items);
  dyn_module_table_free(&sources->modules);
  memset(sources, 0, sizeof(*sources));
}
/* Target filtering precedes parsing, including for files excluded from this
   target. Ignore comment and literal contents without requiring an otherwise
   valid AST. */
static const char *source_skip_trivia(const char *p) {
  for (;;) {
    while (isspace((unsigned char)*p))
      ++p;
    if (p[0] == '/' && p[1] == '/') {
      p += 2;
      while (*p && *p != '\n')
        ++p;
    } else if (p[0] == '/' && p[1] == '*') {
      p += 2;
      while (*p && !(p[0] == '*' && p[1] == '/'))
        ++p;
      if (*p)
        p += 2;
    } else
      return p;
  }
}
static const char *source_target_directive(const char *p) {
  if (!p || !strstr(p, "#file"))
    return NULL;
  while (*(p = source_skip_trivia(p))) {
    if (p[0] == '#' && p[1] == '!') {
      while (*p && *p != '\n') ++p;
      continue;
    }
    if (p[0] == '#' && !strncmp(p, "#file", 5) &&
        !(isalnum((unsigned char)p[5]) || p[5] == '_')) {
      p = source_skip_trivia(p + 5);
      if (*p != '(') return NULL;
      ++p;
      int depth = 1;
      while (*p && depth > 0) {
        p = source_skip_trivia(p);
        if (!*p) break;
        if (*p == '"' || *p == '\'') {
          char quote = *p++;
          while (*p && *p != quote) {
            if (*p == '\\' && p[1]) ++p;
            ++p;
          }
          if (*p) ++p;
          continue;
        }
        if (*p == '(') { ++depth; ++p; continue; }
        if (*p == ')') { --depth; ++p; continue; }
        if (depth == 1 && (isalpha((unsigned char)*p) || *p == '_')) {
          const char *ws = p;
          while (isalnum((unsigned char)*p) || *p == '_') ++p;
          if ((size_t)(p - ws) == 6 && !memcmp(ws, "target", 6))
            return p;
          continue;
        }
        ++p;
      }
      continue;
    }
    break;
  }
  return NULL;
}
static int source_target_scan(const DynSource *s);
/* Called for every source several times per command; the answer recorded
   when the text was prepared saves rescanning whole files. */
int dyn_source_target_enabled(const DynSource *s) {
  if (s->target_text && s->target_text == s->text && s->target_length == s->length &&
      s->target_for == dyn_context_target(&s->context))
    return s->target_state;
  return source_target_scan(s);
}
void dyn_source_target_record(DynSource *s) {
  s->target_state = source_target_scan(s);
  s->target_text = s->text;
  s->target_length = s->length;
  s->target_for = dyn_context_target(&s->context);
}
static int source_target_scan_for(const char *text, const DynTarget *target);
static int source_target_scan(const DynSource *s) {
  return source_target_scan_for(s->text, dyn_context_target(&s->context));
}
static int source_target_scan_for(const char *text, const DynTarget *target) {
  /* Most files have no target directive. The substring test is only a
     rejection fast path; the lexer below still excludes comments/literals. */
  if (!text) return 1;
  if (!strstr(text, "#file")) return 1;
  const char *p = source_target_directive(text);
  if (!p)
    return 1;
  p = source_skip_trivia(p);
  if (*p != '(')
    return -1;
  ++p;
  while (*p && *p != ')') {
    p = source_skip_trivia(p);
    if (*p == ',')
      p = source_skip_trivia(p + 1);
    char key[32] = {0}, value[32] = {0};
    size_t k = 0, v = 0;
    while ((*p == '_' || isalnum((unsigned char)*p)) && k + 1 < sizeof(key))
      key[k++] = *p++;
    p = source_skip_trivia(p);
    if (*p++ != ':')
      return -1;
    p = source_skip_trivia(p);
    while ((*p == '_' || isalnum((unsigned char)*p)) && v + 1 < sizeof(value))
      value[v++] = *p++;
    const char *want = dyn_target_property(target, key);
    if (!want)
      return -1;
    if (strcmp(value, want))
      return 0;
    p = source_skip_trivia(p);
  }
  return *p == ')' ? 1 : -1;
}
/* Whether byte lies in a module that has platform files but none for the
   current target. Every error inside such a module follows from that, so
   callers report it once per module. name receives the module, shortened to
   its import path for standard modules. Cached per thread: errors cluster. */
bool dyn_source_target_gap(const DynSource *s, size_t byte, char *name, size_t capacity) {
  /* Only the path: dyn_source_location would also count lines up to byte. */
  const char *path = NULL, *text = NULL;
  size_t length = 0, offset = 0;
  dyn_source_position(s, byte, &path, &text, &length, &offset);
  const char *slash = path ? strrchr(path, '/') : NULL;
  if (!slash || (size_t)(slash - path) >= 4096) return false;
  char directory[4096];
  memcpy(directory, path, (size_t)(slash - path));
  directory[slash - path] = 0;
  return dyn_module_target_gap(&s->context, directory, name, capacity);
}
/* The targets a module with platform files serves: "x86_64 targets
   (x86_64-linux, x86_64-none, ...)" when they are every target of one
   architecture, else the list. Empty for a module with no platform files
   or one that serves every target. With only below sources->count, the
   targets of that one file. */
static void module_target_support(const DynSources *sources, size_t only, char *out, size_t capacity) {
  bool gated = false;
  for (size_t i = 0; i < sources->count; ++i)
    if ((only >= sources->count || i == only) && source_target_directive(sources->items[i].text)) gated = true;
  if (!gated) {
    snprintf(out, capacity, "%s", "");
    return;
  }
  bool served[64] = {false};
  const DynTarget *target;
  for (size_t t = 0; t < 64 && (target = dyn_target_at(t)); ++t)
    for (size_t i = 0; i < sources->count && !served[t]; ++i)
      served[t] = (only >= sources->count || i == only) && source_target_directive(sources->items[i].text) &&
                  source_target_scan_for(sources->items[i].text, target) == 1;
  char list[1024] = "";
  size_t used = 0, count = 0;
  const char *arch = NULL;
  bool one_arch = true;
  for (size_t t = 0; t < 64 && (target = dyn_target_at(t)); ++t) {
    if (!served[t]) continue;
    if (arch && strcmp(arch, target->arch)) one_arch = false;
    arch = target->arch;
    int n = snprintf(list + used, sizeof(list) - used, "%s%s", count ? ", " : "", target->name);
    if (n > 0 && (size_t)n < sizeof(list) - used) used += (size_t)n;
    ++count;
  }
  /* "x86_64 targets" only when the module serves every target of that architecture. */
  for (size_t t = 0; one_arch && arch && t < 64 && (target = dyn_target_at(t)); ++t)
    if (!served[t] && !strcmp(target->arch, arch)) one_arch = false;
  size_t total = 0;
  while (total < 64 && dyn_target_at(total)) ++total;
  if (count == total) snprintf(out, capacity, "%s", "");
  else if (!count) snprintf(out, capacity, "%s", "for no target");
  else if (one_arch && count > 1) snprintf(out, capacity, "for %s targets (%s)", arch, list);
  else snprintf(out, capacity, "for %s", list);
}
static DYN_THREAD_LOCAL char gap_cached[4096];
static DYN_THREAD_LOCAL const DynTarget *gap_cached_target;
static DYN_THREAD_LOCAL bool gap_cached_gap;
static DYN_THREAD_LOCAL char gap_cached_support[1100];
static bool module_gap(const DynContext *context, const char *directory) {
  size_t length = strlen(directory);
  if (!length || length >= 4096) return false;
  /* Per directory and target: dyn fix --all-targets checks one tree for
     each target in turn. */
  if (strcmp(gap_cached, directory) || gap_cached_target != dyn_context_target(context)) {
    memcpy(gap_cached, directory, length + 1);
    gap_cached_target = dyn_context_target(context);
    DynSources sources = {0};
    size_t gated = 0, enabled = 0;
    gap_cached_support[0] = 0;
    if (!dyn_sources_load_quiet(context, gap_cached, &sources)) {
      for (size_t i = 0; i < sources.count; ++i) {
        if (!source_target_directive(sources.items[i].text)) continue;
        ++gated;
        if (dyn_source_target_enabled(&sources.items[i]) == 1) ++enabled;
      }
      if (gated && !enabled) module_target_support(&sources, SIZE_MAX, gap_cached_support, sizeof(gap_cached_support));
      dyn_sources_free(&sources);
    }
    gap_cached_gap = gated && !enabled;
  }
  return gap_cached_gap;
}
bool dyn_module_target_gap(const DynContext *context, const char *directory, char *name, size_t capacity) {
  if (!module_gap(context, directory)) return false;
  const char *shown = dyn_library_import_path(gap_cached);
  int n = snprintf(name, capacity, "%s", shown ? shown : gap_cached);
  return n > 0 && (size_t)n < capacity;
}
bool dyn_module_target_message(const DynContext *context, const char *directory, char *message, size_t capacity) {
  char name[4096];
  if (!dyn_module_target_gap(context, directory, name, sizeof(name))) return false;
  int n = snprintf(message, capacity, "%s is %s; this build targets %s", name, gap_cached_support,
                   dyn_context_target(context)->name);
  return n > 0 && (size_t)n < capacity;
}
bool dyn_source_target_message(const DynSource *s, size_t byte, char *message, size_t capacity) {
  const char *path = NULL, *text = NULL;
  size_t length = 0, offset = 0;
  dyn_source_position(s, byte, &path, &text, &length, &offset);
  const char *slash = path ? strrchr(path, '/') : NULL;
  if (!slash || (size_t)(slash - path) >= 4096) return false;
  char directory[4096];
  memcpy(directory, path, (size_t)(slash - path));
  directory[slash - path] = 0;
  return dyn_module_target_message(&s->context, directory, message, capacity);
}
size_t dyn_module_targets(const DynSources *sources, char *out, size_t capacity) {
  module_target_support(sources, SIZE_MAX, out, capacity);
  return strlen(out);
}
/* Whether text declares pub member at the start of a line: `pub fn NAME`,
   `pub struct NAME`, `pub NAME: T` and the like. */
static bool source_declares_pub(const char *text, const char *member) {
  static const char *const words[] = {"fn", "struct", "enum", "union", "const", "nocopy", "extern", "inline"};
  size_t length = strlen(member);
  for (const char *line = text; line && *line; line = strchr(line, '\n'), line = line ? line + 1 : NULL) {
    if (strncmp(line, "pub ", 4)) continue;
    const char *p = line + 4;
    for (bool again = true; again;) {
      again = false;
      for (size_t w = 0; w < sizeof(words) / sizeof(*words); ++w) {
        size_t n = strlen(words[w]);
        if (!strncmp(p, words[w], n) && p[n] == ' ') {
          p += n + 1;
          again = true;
        }
      }
    }
    if (!strncmp(p, member, length) && !(isalnum((unsigned char)p[length]) || p[length] == '_')) return true;
  }
  return false;
}
bool dyn_module_member_gap(const DynContext *context, const char *directory, const char *qualifier, const char *member,
                           char *message, size_t capacity) {
  DynSources sources = {0};
  if (dyn_sources_load_quiet(context, directory, &sources)) return false;
  bool found = false;
  for (size_t i = 0; i < sources.count && !found; ++i) {
    if (!source_target_directive(sources.items[i].text) || dyn_source_target_enabled(&sources.items[i]) == 1) continue;
    if (!source_declares_pub(sources.items[i].text, member)) continue;
    char support[1100];
    module_target_support(&sources, i, support, sizeof(support));
    int n = snprintf(message, capacity, "'%s.%s' is %s; this build targets %s", qualifier, member, support,
                     dyn_context_target(context)->name);
    found = n > 0 && (size_t)n < capacity;
  }
  dyn_sources_free(&sources);
  return found;
}
#include "prelude_data.h"
static const char instrumentation_prelude[] =
    "extern fn dyn_race_read \"dyn_race_read\"(address: u64, size: u64)\n"
    "extern fn dyn_race_write \"dyn_race_write\"(address: u64, size: u64)\n"
    "extern fn dyn_set_memory_checks \"dyn_set_memory_checks\"(enabled: u64)\n"
    "extern fn dyn_memory_exit \"dyn_memory_exit\"()\n"
    "extern fn dyn_debug_frame \"dyn_debug_frame\"(size: usize) usize\n"
    "extern fn dyn_debug_frame_end \"dyn_debug_frame_end\"(base: usize, size: usize)\n"
    "extern fn dyn_debug_zero \"dyn_debug_zero\"(address: usize, size: usize)\n";
static const char region_prelude[] =
    "extern fn dyn_region_init \"dyn_region_init\"(hdr: rawptr, block: usize, limit: usize, label_ptr: *const u8, label_len: usize, from: rawptr)\n"
    "extern fn dyn_region_init_buffer \"dyn_region_init_buffer\"(hdr: rawptr, buf_ptr: *u8, buf_len: usize, label_ptr: *const u8, label_len: usize)\n"
    "extern fn dyn_region_leave \"dyn_region_leave\"(hdr: rawptr)\n"
    "extern fn dyn_region_new \"dyn_region_new\"(block: usize, limit: usize, label_ptr: *const u8, label_len: usize, from: rawptr) rawptr\n"
    "extern fn dyn_region_ensure \"dyn_region_ensure\"(slot: *rawptr, label_ptr: *const u8, label_len: usize) rawptr\n"
    "extern fn dyn_region_destroy \"dyn_region_destroy\"(slot: *rawptr)\n"
    "extern fn dyn_region_pin \"dyn_region_pin\"(hdr: rawptr)\n"
    "extern fn dyn_region_unpin \"dyn_region_unpin\"(hdr: rawptr)\n"
    "extern fn dyn_region_alloc \"dyn_region_alloc\"(hdr: rawptr, size: usize, align: usize) rawptr\n"
    "extern fn dyn_region_try_alloc \"dyn_region_try_alloc\"(hdr: rawptr, size: usize, align: usize) rawptr\n"
    "extern fn dyn_region_set_zero_on_exit \"dyn_region_set_zero_on_exit\"(hdr: rawptr)\n"
    "extern fn dyn_region_alloc_buf \"dyn_region_alloc_buf\"(hdr: rawptr, size: usize, align: usize) rawptr\n"
    "extern fn dyn_region_realloc_buf \"dyn_region_realloc_buf\"(hdr: rawptr, old_ptr: rawptr, old_size: usize, new_size: usize, align: usize, pinned: u64) rawptr\n"
    "extern fn dyn_region_free_buf \"dyn_region_free_buf\"(hdr: rawptr, old_ptr: rawptr, old_size: usize)\n"
    "extern fn dyn_region_clear \"dyn_region_clear\"(hdr: rawptr)\n"
    "extern fn dyn_region_clone_bytes \"dyn_region_clone_bytes\"(hdr: rawptr, src: *const u8, len: usize) *u8\n"
    "extern fn dyn_region_memmove \"dyn_region_memmove\"(dst: rawptr, src: rawptr, len: usize)\n"
    "extern fn dyn_region_map_seed \"dyn_region_map_seed\"() u64\n"
    "extern fn dyn_region_hash_bytes \"dyn_region_hash_bytes\"(seed: u64, ptr: rawptr, len: usize) u64\n"
    "extern fn dyn_region_bytes_eq \"dyn_region_bytes_eq\"(a: rawptr, b: rawptr, len: usize) bool\n"
    "extern fn dyn_region_set_stats \"dyn_region_set_stats\"(enabled: u64)\n"
    "extern fn dyn_region_report_stats \"dyn_region_report_stats\"()\n"
    "extern fn dyn_region_used \"dyn_region_used\"(hdr: rawptr) usize\n"
    "extern fn dyn_region_allocs \"dyn_region_allocs\"(hdr: rawptr) u64\n"
    "extern fn dyn_region_total_allocs \"dyn_region_total_allocs\"() u64\n"
    "extern fn dyn_region_total_bytes \"dyn_region_total_bytes\"() u64\n";
static const char *const str_eq_prelude[] = {
    "fn dyn_builtin_str_eq(dyn_builtin_a: str, dyn_builtin_b: str) bool {\n",
    "  dyn_builtin_n := dyn_builtin_a.len\n",
    "  if dyn_builtin_n != dyn_builtin_b.len { return false }\n",
    "  if dyn_builtin_n == 0 { return true }\n",
    "  if &dyn_builtin_a[0] == &dyn_builtin_b[0] { return true }\n",
    "  if dyn_builtin_n < 8 {\n",
    "    if dyn_builtin_n >= 4 {\n",
    "      dyn_builtin_a0 := #cast(u32, dyn_builtin_a[0]) | (#cast(u32, dyn_builtin_a[1]) << 8) | (#cast(u32, dyn_builtin_a[2]) << 16) | (#cast(u32, dyn_builtin_a[3]) << 24)\n",
    "      dyn_builtin_b0 := #cast(u32, dyn_builtin_b[0]) | (#cast(u32, dyn_builtin_b[1]) << 8) | (#cast(u32, dyn_builtin_b[2]) << 16) | (#cast(u32, dyn_builtin_b[3]) << 24)\n",
    "      if dyn_builtin_a0 != dyn_builtin_b0 { return false }\n",
    "      dyn_builtin_t := dyn_builtin_n - 4\n",
    "      dyn_builtin_sa := dyn_builtin_a[dyn_builtin_t..dyn_builtin_n]\n",
    "      dyn_builtin_sb := dyn_builtin_b[dyn_builtin_t..dyn_builtin_n]\n",
    "      dyn_builtin_a1 := #cast(u32, dyn_builtin_sa[0]) | (#cast(u32, dyn_builtin_sa[1]) << 8) | (#cast(u32, dyn_builtin_sa[2]) << 16) | (#cast(u32, dyn_builtin_sa[3]) << 24)\n",
    "      dyn_builtin_b1 := #cast(u32, dyn_builtin_sb[0]) | (#cast(u32, dyn_builtin_sb[1]) << 8) | (#cast(u32, dyn_builtin_sb[2]) << 16) | (#cast(u32, dyn_builtin_sb[3]) << 24)\n",
    "      return dyn_builtin_a1 == dyn_builtin_b1\n",
    "    }\n",
    "    if dyn_builtin_n >= 2 {\n",
    "      dyn_builtin_a0 := #cast(u16, dyn_builtin_a[0]) | (#cast(u16, dyn_builtin_a[1]) << 8)\n",
    "      dyn_builtin_b0 := #cast(u16, dyn_builtin_b[0]) | (#cast(u16, dyn_builtin_b[1]) << 8)\n",
    "      return dyn_builtin_a0 == dyn_builtin_b0 && dyn_builtin_a[dyn_builtin_n - 1] == dyn_builtin_b[dyn_builtin_n - 1]\n",
    "    }\n",
    "    return dyn_builtin_a[0] == dyn_builtin_b[0]\n",
    "  }\n",
    "  if dyn_builtin_n <= 16 {\n",
    "    dyn_builtin_w0 := #cast(u64, dyn_builtin_a[0]) | (#cast(u64, dyn_builtin_a[1]) << 8) | (#cast(u64, dyn_builtin_a[2]) << 16) | (#cast(u64, dyn_builtin_a[3]) << 24) | (#cast(u64, dyn_builtin_a[4]) << 32) | (#cast(u64, dyn_builtin_a[5]) << 40) | (#cast(u64, dyn_builtin_a[6]) << 48) | (#cast(u64, dyn_builtin_a[7]) << 56)\n",
    "    dyn_builtin_v0 := #cast(u64, dyn_builtin_b[0]) | (#cast(u64, dyn_builtin_b[1]) << 8) | (#cast(u64, dyn_builtin_b[2]) << 16) | (#cast(u64, dyn_builtin_b[3]) << 24) | (#cast(u64, dyn_builtin_b[4]) << 32) | (#cast(u64, dyn_builtin_b[5]) << 40) | (#cast(u64, dyn_builtin_b[6]) << 48) | (#cast(u64, dyn_builtin_b[7]) << 56)\n",
    "    if dyn_builtin_w0 != dyn_builtin_v0 { return false }\n",
    "    dyn_builtin_t := dyn_builtin_n - 8\n",
    "    dyn_builtin_sa := dyn_builtin_a[dyn_builtin_t..dyn_builtin_n]\n",
    "    dyn_builtin_sb := dyn_builtin_b[dyn_builtin_t..dyn_builtin_n]\n",
    "    dyn_builtin_w1 := #cast(u64, dyn_builtin_sa[0]) | (#cast(u64, dyn_builtin_sa[1]) << 8) | (#cast(u64, dyn_builtin_sa[2]) << 16) | (#cast(u64, dyn_builtin_sa[3]) << 24) | (#cast(u64, dyn_builtin_sa[4]) << 32) | (#cast(u64, dyn_builtin_sa[5]) << 40) | (#cast(u64, dyn_builtin_sa[6]) << 48) | (#cast(u64, dyn_builtin_sa[7]) << 56)\n",
    "    dyn_builtin_v1 := #cast(u64, dyn_builtin_sb[0]) | (#cast(u64, dyn_builtin_sb[1]) << 8) | (#cast(u64, dyn_builtin_sb[2]) << 16) | (#cast(u64, dyn_builtin_sb[3]) << 24) | (#cast(u64, dyn_builtin_sb[4]) << 32) | (#cast(u64, dyn_builtin_sb[5]) << 40) | (#cast(u64, dyn_builtin_sb[6]) << 48) | (#cast(u64, dyn_builtin_sb[7]) << 56)\n",
    "    return dyn_builtin_w1 == dyn_builtin_v1\n",
    "  }\n",
    "  dyn_builtin_i: usize = 0\n",
    "  for dyn_builtin_n - dyn_builtin_i >= 16 {\n",
    "    dyn_builtin_sa := dyn_builtin_a[dyn_builtin_i..dyn_builtin_i + 16]\n",
    "    dyn_builtin_sb := dyn_builtin_b[dyn_builtin_i..dyn_builtin_i + 16]\n",
    "    dyn_builtin_w0 := #cast(u64, dyn_builtin_sa[0]) | (#cast(u64, dyn_builtin_sa[1]) << 8) | (#cast(u64, dyn_builtin_sa[2]) << 16) | (#cast(u64, dyn_builtin_sa[3]) << 24) | (#cast(u64, dyn_builtin_sa[4]) << 32) | (#cast(u64, dyn_builtin_sa[5]) << 40) | (#cast(u64, dyn_builtin_sa[6]) << 48) | (#cast(u64, dyn_builtin_sa[7]) << 56)\n",
    "    dyn_builtin_v0 := #cast(u64, dyn_builtin_sb[0]) | (#cast(u64, dyn_builtin_sb[1]) << 8) | (#cast(u64, dyn_builtin_sb[2]) << 16) | (#cast(u64, dyn_builtin_sb[3]) << 24) | (#cast(u64, dyn_builtin_sb[4]) << 32) | (#cast(u64, dyn_builtin_sb[5]) << 40) | (#cast(u64, dyn_builtin_sb[6]) << 48) | (#cast(u64, dyn_builtin_sb[7]) << 56)\n",
    "    if dyn_builtin_w0 != dyn_builtin_v0 { return false }\n",
    "    dyn_builtin_w1 := #cast(u64, dyn_builtin_sa[8]) | (#cast(u64, dyn_builtin_sa[9]) << 8) | (#cast(u64, dyn_builtin_sa[10]) << 16) | (#cast(u64, dyn_builtin_sa[11]) << 24) | (#cast(u64, dyn_builtin_sa[12]) << 32) | (#cast(u64, dyn_builtin_sa[13]) << 40) | (#cast(u64, dyn_builtin_sa[14]) << 48) | (#cast(u64, dyn_builtin_sa[15]) << 56)\n",
    "    dyn_builtin_v1 := #cast(u64, dyn_builtin_sb[8]) | (#cast(u64, dyn_builtin_sb[9]) << 8) | (#cast(u64, dyn_builtin_sb[10]) << 16) | (#cast(u64, dyn_builtin_sb[11]) << 24) | (#cast(u64, dyn_builtin_sb[12]) << 32) | (#cast(u64, dyn_builtin_sb[13]) << 40) | (#cast(u64, dyn_builtin_sb[14]) << 48) | (#cast(u64, dyn_builtin_sb[15]) << 56)\n",
    "    if dyn_builtin_w1 != dyn_builtin_v1 { return false }\n",
    "    dyn_builtin_i += 16\n",
    "  }\n",
    "  if dyn_builtin_n - dyn_builtin_i >= 8 {\n",
    "    dyn_builtin_sa := dyn_builtin_a[dyn_builtin_i..dyn_builtin_i + 8]\n",
    "    dyn_builtin_sb := dyn_builtin_b[dyn_builtin_i..dyn_builtin_i + 8]\n",
    "    dyn_builtin_w0 := #cast(u64, dyn_builtin_sa[0]) | (#cast(u64, dyn_builtin_sa[1]) << 8) | (#cast(u64, dyn_builtin_sa[2]) << 16) | (#cast(u64, dyn_builtin_sa[3]) << 24) | (#cast(u64, dyn_builtin_sa[4]) << 32) | (#cast(u64, dyn_builtin_sa[5]) << 40) | (#cast(u64, dyn_builtin_sa[6]) << 48) | (#cast(u64, dyn_builtin_sa[7]) << 56)\n",
    "    dyn_builtin_v0 := #cast(u64, dyn_builtin_sb[0]) | (#cast(u64, dyn_builtin_sb[1]) << 8) | (#cast(u64, dyn_builtin_sb[2]) << 16) | (#cast(u64, dyn_builtin_sb[3]) << 24) | (#cast(u64, dyn_builtin_sb[4]) << 32) | (#cast(u64, dyn_builtin_sb[5]) << 40) | (#cast(u64, dyn_builtin_sb[6]) << 48) | (#cast(u64, dyn_builtin_sb[7]) << 56)\n",
    "    if dyn_builtin_w0 != dyn_builtin_v0 { return false }\n",
    "    dyn_builtin_i += 8\n",
    "  }\n",
    "  if dyn_builtin_i < dyn_builtin_n {\n",
    "    dyn_builtin_t := dyn_builtin_n - 8\n",
    "    dyn_builtin_sa := dyn_builtin_a[dyn_builtin_t..dyn_builtin_n]\n",
    "    dyn_builtin_sb := dyn_builtin_b[dyn_builtin_t..dyn_builtin_n]\n",
    "    dyn_builtin_w0 := #cast(u64, dyn_builtin_sa[0]) | (#cast(u64, dyn_builtin_sa[1]) << 8) | (#cast(u64, dyn_builtin_sa[2]) << 16) | (#cast(u64, dyn_builtin_sa[3]) << 24) | (#cast(u64, dyn_builtin_sa[4]) << 32) | (#cast(u64, dyn_builtin_sa[5]) << 40) | (#cast(u64, dyn_builtin_sa[6]) << 48) | (#cast(u64, dyn_builtin_sa[7]) << 56)\n",
    "    dyn_builtin_v0 := #cast(u64, dyn_builtin_sb[0]) | (#cast(u64, dyn_builtin_sb[1]) << 8) | (#cast(u64, dyn_builtin_sb[2]) << 16) | (#cast(u64, dyn_builtin_sb[3]) << 24) | (#cast(u64, dyn_builtin_sb[4]) << 32) | (#cast(u64, dyn_builtin_sb[5]) << 40) | (#cast(u64, dyn_builtin_sb[6]) << 48) | (#cast(u64, dyn_builtin_sb[7]) << 56)\n",
    "    return dyn_builtin_w0 == dyn_builtin_v0\n",
    "  }\n",
    "  return true\n",
    "}\n",
};
static size_t str_eq_prelude_length(void) {
  size_t total = 0;
  for (size_t i = 0; i < sizeof(str_eq_prelude) / sizeof(str_eq_prelude[0]); ++i)
    total += strlen(str_eq_prelude[i]);
  return total;
}
static bool source_mentions_str_eq(const char *text, size_t len) {
  if (!text || len < 2) return false;
  return strstr(text, "==") != NULL || strstr(text, "!=") != NULL ||
         strstr(text, "map[") != NULL || strstr(text, "#get") != NULL ||
         strstr(text, "#set") != NULL || strstr(text, "#delete") != NULL ||
         strstr(text, "#remove") != NULL;
}
static bool source_mentions_region(const char *text, size_t len) {
  if (!text || len < 4) return false;
  return strstr(text, "region") != NULL || strstr(text, "[..]") != NULL ||
         strstr(text, "map[") != NULL || strstr(text, "#get") != NULL ||
         strstr(text, "#set") != NULL ||
         strstr(text, "#alloc") != NULL ||
         strstr(text, "#clear") != NULL ||
         strstr(text, "#push") != NULL || strstr(text, "#pop") != NULL ||
         strstr(text, "#delete") != NULL || strstr(text, "#remove") != NULL ||
         strstr(text, "#reserve") != NULL;
}
static size_t compiler_prelude_length(void) {
  size_t total = 0;
  for (size_t i = 0; i < dyn_compiler_prelude_count; ++i)
    total += strlen(dyn_compiler_prelude[i]);
  return total;
}
static int sources_merge_impl(DynSources *sources, bool move_owned, const char *module_name,
                              DynSource *out) {
  memset(out, 0, sizeof(*out));
  if (sources->count)
    out->context = sources->items[0].context;
  size_t total = 0;
  bool reflection = false;
  bool str_eq = false;
  bool regions = out->context.optimization &&
                 out->context.optimization->region_stats &&
                 !out->context.runtime_support;
  bool instrumentation = out->context.optimization &&
                         (out->context.optimization->check_memory ||
                          out->context.optimization->race) &&
                         !out->context.runtime_support;
  for (size_t i = 0; i < sources->count; ++i) {
    int enabled = dyn_source_target_enabled(&sources->items[i]);
    if (enabled < 0) {
      fprintf(stderr, "%s: error: invalid or unknown #target condition\n",
              sources->items[i].path);
      return 1;
    }
    if (!enabled)
      continue;
    reflection |= sources->items[i].needs_reflection;
    if (!reflection && !dyn_source_reflection(&sources->items[i], &reflection)) return 2;
    if (!str_eq && !out->context.runtime_support &&
        source_mentions_str_eq(sources->items[i].text, sources->items[i].length))
      str_eq = true;
    if (!regions && !out->context.runtime_support &&
        source_mentions_region(sources->items[i].text, sources->items[i].length))
      regions = true;
    if (SIZE_MAX - total < sources->items[i].length + 1)
      return 2;
    total += sources->items[i].length + 1;
    if (total > DYN_MAX_MODULE_BYTES) {
      fprintf(stderr, "error: merged module exceeds 256 MiB limit\n");
      return 1;
    }
  }
  size_t prelude = (reflection ? compiler_prelude_length() : 0) +
                   (str_eq ? str_eq_prelude_length() : 0) +
                   (instrumentation ? sizeof(instrumentation_prelude) - 1 : 0) +
                   (regions ? sizeof(region_prelude) - 1 : 0);
  if (SIZE_MAX - total < prelude)
    return 2;
  total += prelude;
  out->text = malloc(total + 1);
  out->path = strdup(module_name ? module_name : "<module>");
  out->maps = calloc(sources->count, sizeof(*out->maps));
  if (!out->text || !out->path || (sources->count && !out->maps)) {
    dyn_source_free(out);
    return 2;
  }
  size_t at = 0;
  if (prelude) {
    if (reflection) {
      for (size_t i = 0; i < dyn_compiler_prelude_count; ++i) {
        size_t n = strlen(dyn_compiler_prelude[i]);
        memcpy(out->text + at, dyn_compiler_prelude[i], n);
        at += n;
      }
    }
    if (str_eq) {
      for (size_t i = 0; i < sizeof(str_eq_prelude) / sizeof(str_eq_prelude[0]); ++i) {
        size_t n = strlen(str_eq_prelude[i]);
        memcpy(out->text + at, str_eq_prelude[i], n);
        at += n;
      }
    }
    if (instrumentation) {
      size_t n = sizeof(instrumentation_prelude) - 1;
      memcpy(out->text + at, instrumentation_prelude, n);
      at += n;
    }
    if (regions) {
      size_t n = sizeof(region_prelude) - 1;
      memcpy(out->text + at, region_prelude, n);
      at += n;
    }
  }
  if (sources->modules.count) {
    if (move_owned) {
      out->modules = sources->modules;
      sources->modules = (DynModuleTable){0};
    } else if (!dyn_module_table_copy(&sources->modules, &out->modules)) {
      dyn_source_free(out);
      return 2;
    }
  }
  for (size_t i = 0; i < sources->count; ++i) {
    if (!dyn_source_target_enabled(&sources->items[i]))
      continue;
    DynSource *input = &sources->items[i];
    DynSourceMap *map = &out->maps[out->map_count++];
    if (move_owned) {
      map->path = input->path;
      input->path = NULL;
    } else {
      map->path = strdup(input->path);
    }
    map->module_id = input->module_id;
    map->no_race_check = input->no_race_check;
    map->raw = input->raw;
    if ((!map->no_race_check || !map->raw) && input->text)
      dyn_source_scan_file_directives(input->text, &map->no_race_check, &map->raw);
    if (!map->path) {
      dyn_source_free(out);
      return 2;
    }
    map->start = at;
    memcpy(out->text + at, input->text, input->length);
    at += input->length;
    map->end = at;
    out->text[at++] = '\n';
    if (move_owned) {
      free(input->text);
      input->text = NULL;
      input->length = 0;
    }
  }
  out->text[at] = 0;
  out->length = at;
  /* No enabled source: certify the empty text directly. */
  if (!out->map_count && !prelude) {
    if (!source_prepare(out)) { dyn_source_free(out); return 2; }
    return 0;
  }
  /* Each enabled input keeps its own snapshot: concatenating files can change
     how imports or optional return types parse across a file boundary. */
  size_t count = (prelude ? 1 : 0) + out->map_count;
  out->compact_parts = calloc(count, sizeof(*out->compact_parts));
  if (!out->compact_parts) { dyn_source_free(out); return 2; }
  out->compact_only = out->compact_validated = true;
  if (prelude) {
    char prelude_key[32];
    snprintf(prelude_key, sizeof(prelude_key), "<dyn:prelude:%d%d%d%d>",
             reflection ? 1 : 0, str_eq ? 1 : 0, instrumentation ? 1 : 0, regions ? 1 : 0);
    DynSource part = {.path = prelude_key, .text = out->text, .length = prelude, .context = out->context};
    if (!dyn_source_prepare(&part) || !part.compact_validated) {
      exp_snapshot_release(part.compact); dyn_source_free(out); return 2;
    }
    out->compact_parts[out->syntax_part_count++] = part.compact;
    out->compact_root_start = part.compact_root_start;
    out->compact_root_end = part.compact_root_end;
  }
  for (size_t i = 0, map = 0; i < sources->count; ++i) {
    DynSource *input = &sources->items[i];
    if (!dyn_source_target_enabled(input)) continue;
    size_t start = out->maps[map].start;
    size_t end = out->maps[map].end;
    ++map;
    if (input->compact && input->compact_validated && !input->context.work) {
      if (move_owned) {
        if (!out->syntax_part_count) {
          out->compact_root_start = (uint32_t)start + input->compact_root_start;
          out->compact_root_end = (uint32_t)start + input->compact_root_end;
        }
        out->compact_parts[out->syntax_part_count++] = input->compact;
        input->compact = NULL;
        continue;
      }
      if (!exp_snapshot_retain(input->compact)) {
        dyn_source_free(out); return 2;
      }
      if (!out->syntax_part_count) {
        out->compact_root_start = (uint32_t)start + input->compact_root_start;
        out->compact_root_end = (uint32_t)start + input->compact_root_end;
      }
      out->compact_parts[out->syntax_part_count++] = input->compact;
      continue;
    }
    /* Synthetic inputs (interfaces) arrive as text only. Give them a distinct
       virtual cache key so they hit syntax_cache without colliding with the
       raw source file at map->path. */
    const char *map_path = out->maps[map - 1].path;
    char part_key_buf[512];
    char *part_key_heap = NULL;
    char *part_path = NULL;
    if (!input->compact && map_path && input->context.syntax_cache) {
      size_t mlen = strlen(map_path);
      if (mlen + 12 <= sizeof(part_key_buf)) {
        memcpy(part_key_buf, "<dyn:part:", 10);
        memcpy(part_key_buf + 10, map_path, mlen);
        part_key_buf[10 + mlen] = '>';
        part_key_buf[11 + mlen] = 0;
        part_path = part_key_buf;
      } else {
        part_key_heap = malloc(mlen + 12);
        if (part_key_heap) {
          memcpy(part_key_heap, "<dyn:part:", 10);
          memcpy(part_key_heap + 10, map_path, mlen);
          part_key_heap[10 + mlen] = '>';
          part_key_heap[11 + mlen] = 0;
          part_path = part_key_heap;
        }
      }
    }
    DynSource part = {.path = part_path, .text = out->text + start, .length = end - start,
                      .context = input->context, .compact = input->compact};
    if (part.compact ? (move_owned ? false : !exp_snapshot_retain(part.compact)) : false) {
      free(part_key_heap);
      dyn_source_free(out); return 2;
    }
    if (move_owned) input->compact = NULL;
    if (!dyn_source_prepare(&part)) {
      free(part_key_heap);
      exp_snapshot_release(part.compact); dyn_source_free(out); return 2;
    }
    free(part_key_heap);
    if (!out->syntax_part_count) {
      out->compact_root_start = (uint32_t)start + part.compact_root_start;
      out->compact_root_end = (uint32_t)start + part.compact_root_end;
    }
    out->compact_validated &= part.compact_validated;
    out->compact_only = out->compact_validated;
    out->compact_parts[out->syntax_part_count++] = part.compact;
  }
  return 0;
}
int dyn_sources_merge(const DynSources *sources, const char *module_name,
                      DynSource *out) {
  DynSources view = *sources;
  return sources_merge_impl(&view, false, module_name, out);
}
int dyn_sources_merge_owned(DynSources *sources, const char *module_name,
                            DynSource *out) {
  return sources_merge_impl(sources, true, module_name, out);
}
/* Original offset of local inside the first span containing it, if any.
   Spans ascend and meet only at their ends. */
bool dyn_source_span_is_raw(const DynSource *s, size_t start_byte, size_t end_byte) {
  if (!s || s->context.runtime_support) return true;
  if (start_byte == 0 && end_byte == 0) return true;
  if (dyn_source_in_prelude(s, start_byte)) return true;
  if (s->map_count == 0) return s->raw;
  size_t mi = dyn_source_map_index(s, start_byte);
  if (mi != SIZE_MAX) return s->maps[mi].raw;
  return false;
}
size_t dyn_source_map_index(const DynSource *s, size_t byte) {
  if (!s->map_count) return SIZE_MAX;
  static DYN_THREAD_LOCAL const DynSourceMap *last_maps;
  static DYN_THREAD_LOCAL size_t last_map_idx;
  size_t lo;
  if (s->maps == last_maps && last_map_idx < s->map_count &&
      byte <= s->maps[last_map_idx].end &&
      (last_map_idx == 0 || s->maps[last_map_idx - 1].end < byte)) {
    lo = last_map_idx;
  } else if (s->maps == last_maps && last_map_idx + 1 < s->map_count &&
             s->maps[last_map_idx].end < byte && byte <= s->maps[last_map_idx + 1].end) {
    lo = last_map_idx + 1;
    last_map_idx = lo;
  } else {
    lo = 0;
    size_t hi = s->map_count;
    while (lo < hi) {
      size_t mid = lo + (hi - lo) / 2;
      if (s->maps[mid].end < byte) lo = mid + 1; else hi = mid;
    }
    last_maps = s->maps;
    last_map_idx = lo;
  }
  if (lo < s->map_count && byte >= s->maps[lo].start) return lo;
  return SIZE_MAX;
}
uint32_t dyn_source_module_at(const DynSource *s, size_t byte) {
  if (s->map_count) {
    if (byte < s->maps[0].start) return DYN_MODULE_PRELUDE;
    size_t mi = dyn_source_map_index(s, byte);
    if (mi != SIZE_MAX) return s->maps[mi].module_id;
    return 0;
  }
  return s->module_id;
}
uint32_t dyn_source_module_alias(const DynSource *s, uint32_t mod_id, const char *name, size_t len) {
  if (!s || mod_id >= s->modules.count || !len) return UINT32_MAX;
  const DynModuleInfo *m = &s->modules.modules[mod_id];
  for (size_t i = 0; i < m->alias_count; ++i) {
    const DynModuleAlias *a = &m->aliases[i];
    if (a->name && a->name_len == len && !memcmp(a->name, name, len))
      return a->module_id;
  }
  return UINT32_MAX;
}
bool dyn_source_resolve_name(const DynSource *s, size_t start, size_t end,
                             uint32_t *out_mod, const char **out_name, size_t *out_len) {
  if (!s || !s->text || start > end || end > s->length) return false;
  const char *p = s->text + start;
  size_t len = end - start;
  const char *dot = memchr(p, '.', len);
  if (!dot) {
    *out_mod = dyn_source_module_at(s, start);
    *out_name = p;
    *out_len = len;
    return true;
  }
  size_t alen = (size_t)(dot - p);
  while (alen && (p[alen - 1] == ' ' || p[alen - 1] == '\t')) --alen;
  const char *mstart = dot + 1;
  size_t mlen = (size_t)((p + len) - mstart);
  while (mlen && (*mstart == ' ' || *mstart == '\t')) { ++mstart; --mlen; }
  uint32_t use_mod = dyn_source_module_at(s, start);
  uint32_t target = dyn_source_module_alias(s, use_mod, p, alen);
  if (target == UINT32_MAX) return false;
  *out_mod = target;
  *out_name = mstart;
  *out_len = mlen;
  return true;
}
const char *dyn_source_module_symbol_path(const DynSource *s, uint32_t mod_id) {
  if (!s || mod_id >= s->modules.count) return NULL;
  const DynModuleInfo *m = &s->modules.modules[mod_id];
  return m->is_root ? NULL : m->symbol_path;
}
void dyn_source_position(const DynSource *s, size_t byte, const char **path,
                         const char **original, size_t *original_length, size_t *original_offset) {
  size_t mi = dyn_source_map_index(s, byte);
  if (mi != SIZE_MAX) {
    const DynSourceMap *m = &s->maps[mi];
    *path = m->path;
    *original = s->text + m->start;
    *original_length = m->end - m->start;
    *original_offset = byte - m->start;
    return;
  }
  *path = s->path;
  *original = s->text;
  *original_length = s->length;
  *original_offset = byte;
}
const char *dyn_source_written(const DynSource *s, size_t start, size_t end, size_t *length) {
  *length = end > start ? end - start : 0;
  return s->text + start;
}
bool dyn_source_in_prelude(const DynSource *s, size_t byte) {
  return s->map_count && byte < s->maps[0].start;
}
void dyn_source_location(const DynSource *s, size_t byte, const char **path,
                         unsigned *line, unsigned *column) {
  const char *text;
  size_t length, offset;
  dyn_source_position(s, byte, path, &text, &length, &offset);
  if (offset > length)
    offset = length;
  /* Columns count bytes after the last newline before offset. */
  unsigned lines = 1;
  const char *start = text, *end = text + offset, *newline;
  while (start < end && (newline = memchr(start, '\n', (size_t)(end - start)))) {
    ++lines;
    start = newline + 1;
  }
  *line = lines;
  *column = (unsigned)(end - start) + 1;
}
void dyn_source_free(DynSource *s) {
  dyn_source_discard_syntax(s);
  if (s->compact_parts) {
    for (size_t i = 0; i < s->syntax_part_count; ++i)
      exp_snapshot_release(s->compact_parts[i]);
    free(s->compact_parts);
  }
  free(s->path);
  free(s->text);
  free(s->dependency_sources);
  for (size_t i = 0; i < s->map_count; ++i) {
    free(s->maps[i].path);
  }
  free(s->maps);
  dyn_module_table_free(&s->modules);
  memset(s, 0, sizeof(*s));
}

/* SDK paths: `use "core/..."`, `use "heap/..."`, `use "std/..."` and
   `use "vendor/..."` resolve against DYN_SDK, or else against the
   directories around the running compiler: a checkout keeps them under
   compiler/, an installed SDK under share/dyn/. */
static bool sdk_within(const char *root, const char *path) {
  size_t n = strlen(root);
  if (n == 1 && root[0] == '/') return path[0] == '/';
  return !strncmp(root, path, n) && (path[n] == 0 || path[n] == '/');
}
static char *source_path_join_buf(const char *a, const char *b, char *buf, size_t cap, bool *heap) {
  size_t an = strlen(a), bn = strlen(b);
  bool slash = an && a[an - 1] != '/';
  size_t need = an + (size_t)slash + bn + 1;
  if (need <= cap) {
    memcpy(buf, a, an);
    if (slash) buf[an++] = '/';
    memcpy(buf + an, b, bn + 1);
    *heap = false;
    return buf;
  }
  *heap = true;
  return dyn_path_join(a, b);
}
static DYN_THREAD_LOCAL char cached_dyn_sdk_env[4096];
static DYN_THREAD_LOCAL char cached_dyn_sdk_root[4096];
static DYN_THREAD_LOCAL bool cached_dyn_sdk_valid;
static char *resolve_configured_sdk(const char *path, bool *oom) {
  const char *configured = getenv("DYN_SDK");
  if (!configured || !*configured)
    return NULL;
  const char *root = NULL;
  char *owned_root = NULL;
  size_t clen = strlen(configured);
  if (cached_dyn_sdk_valid && clen < sizeof(cached_dyn_sdk_env) && !strcmp(cached_dyn_sdk_env, configured)) {
    root = cached_dyn_sdk_root[0] ? cached_dyn_sdk_root : NULL;
  } else {
    owned_root = realpath(configured, NULL);
    if (clen < sizeof(cached_dyn_sdk_env)) {
      memcpy(cached_dyn_sdk_env, configured, clen + 1);
      if (owned_root && strlen(owned_root) < sizeof(cached_dyn_sdk_root)) {
        strcpy(cached_dyn_sdk_root, owned_root);
        cached_dyn_sdk_valid = true;
      } else if (!owned_root) {
        cached_dyn_sdk_root[0] = 0;
        cached_dyn_sdk_valid = true;
      } else {
        cached_dyn_sdk_valid = false;
      }
    }
    root = owned_root;
  }
  if (!root) {
    free(owned_root);
    return NULL;
  }
  char stack_candidate[4096];
  bool candidate_heap = false;
  char *candidate = source_path_join_buf(root, path, stack_candidate, sizeof(stack_candidate), &candidate_heap);
  if (!candidate)
    *oom = true;
  char *result = candidate ? realpath(candidate, NULL) : NULL;
  if (candidate_heap) free(candidate);
  if (!result || !sdk_within(root, result)) {
    free(result);
    result = NULL;
  }
  free(owned_root);
  return result;
}
bool dyn_sdk_path(const char *path) {
  static const char *const roots[] = {"core/", "std/", "vendor/"};
  if (!path || strchr(path, '\\'))
    return false;
  bool matched = false;
  for (size_t i = 0; i < sizeof(roots) / sizeof(roots[0]); ++i)
    if (!strncmp(path, roots[i], strlen(roots[i]))) {
      matched = true;
      break;
    }
  if (!matched)
    return false;
  for (const char *at = path; *at;) {
    const char *end = strchr(at, '/');
    size_t len = end ? (size_t)(end - at) : strlen(at);
    if (len == 2 && at[0] == '.' && at[1] == '.')
      return false;
    at += len + (end ? 1 : 0);
  }
  return true;
}
static DYN_THREAD_LOCAL bool sdk_bases_ready;
static DYN_THREAD_LOCAL char sdk_base_roots[5][4096];
static DYN_THREAD_LOCAL size_t sdk_base_count;
static void sdk_bases_init(void) {
  if (sdk_bases_ready) return;
  sdk_bases_ready = true;
  sdk_base_count = 0;
  char executable[4096];
  ssize_t n = dyn_host_executable(executable, sizeof(executable) - 1);
  if (n < 0) return;
  executable[n] = 0;
  char *slash = strrchr(executable, '/');
  if (!slash) return;
  *slash = 0;
  static const char *const bases[] = {"%s/../compiler", "%s/../sdk", "%s/..", "%s/../share/dyn", "%s/../.."};
  for (size_t i = 0; i < sizeof(bases) / sizeof(bases[0]); ++i) {
    char base_rel[4096];
    if (snprintf(base_rel, sizeof(base_rel), bases[i], executable) >= (int)sizeof(base_rel))
      continue;
    char *base_root = realpath(base_rel, NULL);
    if (!base_root) continue;
    size_t len = strlen(base_root);
    if (len < sizeof(sdk_base_roots[0])) {
      bool dup = false;
      for (size_t j = 0; j < sdk_base_count; ++j)
        if (!strcmp(sdk_base_roots[j], base_root)) { dup = true; break; }
      if (!dup) memcpy(sdk_base_roots[sdk_base_count++], base_root, len + 1);
    }
    free(base_root);
  }
}
char *dyn_sdk_resolve(const char *path, bool *oom) {
  if (!dyn_sdk_path(path)) return NULL;
  char *configured = resolve_configured_sdk(path, oom);
  if (configured)
    return configured;
  sdk_bases_init();
  for (size_t i = 0; i < sdk_base_count; ++i) {
    const char *base_root = sdk_base_roots[i];
    char stack_candidate[4096];
    bool candidate_heap = false;
    char *candidate = source_path_join_buf(base_root, path, stack_candidate, sizeof(stack_candidate), &candidate_heap);
    if (!candidate) {
      *oom = true;
      return NULL;
    }
    char *found = realpath(candidate, NULL);
    if (candidate_heap) free(candidate);
    if (found && sdk_within(base_root, found))
      return found;
    free(found);
  }
  return NULL;
}
char *dyn_module_resolve_sdk(const char *path) {
  bool oom = false;
  return dyn_sdk_resolve(path, &oom);
}
/* The SDK's core, std and vendor directories, found the way `use`
   finds them. Each thread resolves them once into fixed storage so worker
   threads never leak heap allocations on exit. */
static DYN_THREAD_LOCAL char library_roots[3][4096];
static DYN_THREAD_LOCAL bool library_ready;
static void library_roots_ready(void) {
  if (!library_ready) {
    static const char *const names[3] = {"core/", "std/", "vendor/"};
    for (size_t i = 0; i < 3; ++i) {
      library_roots[i][0] = 0;
      char *resolved = dyn_module_resolve_sdk(names[i]);
      if (resolved) {
        size_t len = strlen(resolved);
        if (len < sizeof(library_roots[i])) memcpy(library_roots[i], resolved, len + 1);
        free(resolved);
      }
    }
    library_ready = true;
  }
}
bool dyn_path_in_library(const char *path) {
  if (!path) return false;
  library_roots_ready();
  /* The SDK's files are always opened by the canonical path the resolver
     returns, so the path compares as it is. */
  for (size_t i = 0; i < sizeof(library_roots) / sizeof(library_roots[0]); ++i) {
    const char *root = library_roots[i];
    if (!root[0]) continue;
    size_t n = strlen(root);
    if (!strncmp(root, path, n) && path[n] == '/') return true;
  }
  return false;
}
const char *dyn_library_import_path(const char *path) {
  if (!path) return NULL;
  library_roots_ready();
  for (size_t i = 0; i < sizeof(library_roots) / sizeof(library_roots[0]); ++i) {
    const char *root = library_roots[i];
    if (!root[0]) continue;
    size_t n = strlen(root);
    if (strncmp(root, path, n) || (path[n] != '/' && path[n] != 0)) continue;
    const char *name = strrchr(root, '/');
    return name ? path + (name + 1 - root) : path;
  }
  return NULL;
}

static bool sdk_directory_has_sources(const char *directory) {
  DIR *d = opendir(directory);
  if (!d) return false;
  bool found = false;
  for (struct dirent *entry; !found && (entry = readdir(d));) {
    size_t length = strlen(entry->d_name);
    found = length > 4 && !strcmp(entry->d_name + length - 4, ".dyn");
  }
  closedir(d);
  return found;
}

static bool sdk_ident_char(unsigned char c) { return isalnum(c) || c == '_'; }

/* Whether a .dyn file in directory declares a public top-level symbol named member. */
static bool sdk_file_declares_pub(const char *file_path, const char *member, size_t mlen) {
  FILE *f = fopen(file_path, "rb");
  if (!f) return false;
  char line[1024];
  bool found = false;
  while (!found && fgets(line, sizeof(line), f)) {
    const char *p = line;
    while (*p == ' ' || *p == '\t') ++p;
    if (strncmp(p, "pub", 3) != 0 || (p[3] != ' ' && p[3] != '\t')) continue;
    p += 3;
    for (;;) {
      while (*p == ' ' || *p == '\t') ++p;
      static const char *const mods[] = {"nocopy", "packed", "extern", "thread_local",
                                         "fn", "struct", "enum", "union", "type", "const"};
      bool skipped = false;
      for (size_t i = 0; i < sizeof(mods) / sizeof(mods[0]); ++i) {
        size_t kl = strlen(mods[i]);
        if (!strncmp(p, mods[i], kl) && (p[kl] == ' ' || p[kl] == '\t' || p[kl] == '(')) {
          p += kl;
          if (*p == '(') {
            while (*p && *p != ')') ++p;
            if (*p == ')') ++p;
          }
          skipped = true;
          break;
        }
      }
      if (!skipped) break;
    }
    while (*p == ' ' || *p == '\t') ++p;
    if (!strncmp(p, member, mlen) && !sdk_ident_char((unsigned char)p[mlen])) found = true;
  }
  fclose(f);
  return found;
}

static bool sdk_directory_declares_pub(const char *directory, const char *member) {
  DIR *d = opendir(directory);
  if (!d) return false;
  size_t mlen = strlen(member);
  bool found = false;
  for (struct dirent *e; !found && (e = readdir(d));) {
    size_t n = strlen(e->d_name);
    if (n <= 4 || strcmp(e->d_name + n - 4, ".dyn") != 0) continue;
    if (n > 9 && !strcmp(e->d_name + n - 9, "_test.dyn")) continue;
    if (n > 12 && !strcmp(e->d_name + n - 12, "_checker.dyn")) continue;
    char stack_full[4096];
    bool full_heap = false;
    char *full = source_path_join_buf(directory, e->d_name, stack_full, sizeof(stack_full), &full_heap);
    if (full) {
      found = sdk_file_declares_pub(full, member, mlen);
      if (full_heap) free(full);
    }
  }
  closedir(d);
  return found;
}

unsigned dyn_edit_distance(const char *a, const char *b) {
  size_t m = strlen(a), n = strlen(b);
  if (m > 63 || n > 63) return 99;
  unsigned prev2[65], prev[65], curr[65];
  for (size_t j = 0; j <= n; ++j) prev[j] = (unsigned)j;
  for (size_t i = 1; i <= m; ++i) {
    curr[0] = (unsigned)i;
    for (size_t j = 1; j <= n; ++j) {
      unsigned cost = a[i - 1] == b[j - 1] ? 0 : 1;
      unsigned del = prev[j] + 1, ins = curr[j - 1] + 1, sub = prev[j - 1] + cost;
      unsigned best = del < ins ? del : ins;
      if (sub < best) best = sub;
      if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1] && prev2[j - 2] + 1 < best)
        best = prev2[j - 2] + 1;
      curr[j] = best;
    }
    memcpy(prev2, prev, (n + 1) * sizeof(unsigned));
    memcpy(prev, curr, (n + 1) * sizeof(unsigned));
  }
  return prev[n];
}

typedef struct {
  const char *tail;
  size_t tail_len;
  const char *member;
  bool allow_fuzzy;
  unsigned best_tier; /* 1 = exact wrong-tier, 2 = trailing path/basename, 3 = fuzzy */
  unsigned best_dist;
  DynModuleSuggestions *out;
} SdkSuggestWalk;

static void sdk_suggest_add(SdkSuggestWalk *w, unsigned tier, unsigned dist, const char *mod_path) {
  if (strlen(mod_path) >= sizeof(w->out->paths[0])) return;
  if (tier > w->best_tier || (tier == w->best_tier && dist > w->best_dist)) return;
  if (tier < w->best_tier || dist < w->best_dist) {
    w->best_tier = tier;
    w->best_dist = dist;
    w->out->count = 0;
  }
  for (size_t i = 0; i < w->out->count; ++i)
    if (!strcmp(w->out->paths[i], mod_path)) return;
  if (w->out->count >= 8) return;
  size_t at = 0;
  while (at < w->out->count && strcmp(w->out->paths[at], mod_path) < 0) ++at;
  for (size_t i = w->out->count; i > at; --i)
    memcpy(w->out->paths[i], w->out->paths[i - 1], sizeof(w->out->paths[i]));
  strcpy(w->out->paths[at], mod_path);
  ++w->out->count;
}

static void sdk_suggest_walk(SdkSuggestWalk *w, const char *dir, const char *mod_path, unsigned depth) {
  if (depth > 8) return;
  if (depth > 0 && sdk_directory_has_sources(dir)) {
    const char *after_root = strchr(mod_path, '/');
    after_root = after_root ? after_root + 1 : mod_path;
    const char *base = strrchr(mod_path, '/');
    base = base ? base + 1 : mod_path;
    size_t plen = strlen(mod_path);
    unsigned tier = 99, dist = 0;
    if (!strcmp(after_root, w->tail)) {
      tier = 1;
    } else if (plen > w->tail_len && mod_path[plen - w->tail_len - 1] == '/' &&
               !strcmp(mod_path + plen - w->tail_len, w->tail)) {
      tier = 2;
    } else if (w->allow_fuzzy && w->best_tier >= 3 && w->tail_len >= 3) {
      unsigned max_d = w->tail_len >= 6 ? 2 : 1;
      unsigned d1 = dyn_edit_distance(w->tail, after_root);
      unsigned d2 = dyn_edit_distance(w->tail, base);
      unsigned d = d1 < d2 ? d1 : d2;
      if (d <= max_d) {
        tier = 3;
        dist = d;
      }
    }
    if (tier < 99 && tier <= w->best_tier && (tier < w->best_tier || dist <= w->best_dist)) {
      if (!w->member || sdk_directory_declares_pub(dir, w->member))
        sdk_suggest_add(w, tier, dist, mod_path);
    }
  }
  DIR *d = opendir(dir);
  if (!d) return;
  for (struct dirent *e; (e = readdir(d));) {
    if (e->d_name[0] == '.') continue;
    char stack_child[4096];
    bool child_heap = false;
    char *child_dir = source_path_join_buf(dir, e->d_name, stack_child, sizeof(stack_child), &child_heap);
    if (!child_dir) continue;
    if (dyn_path_is_directory(child_dir)) {
      char child_mod[256];
      int n = snprintf(child_mod, sizeof(child_mod), "%s/%s", mod_path, e->d_name);
      if (n > 0 && (size_t)n < sizeof(child_mod))
        sdk_suggest_walk(w, child_dir, child_mod, depth + 1);
    }
    if (child_heap) free(child_dir);
  }
  closedir(d);
}

size_t dyn_sdk_suggest_modules(const char *query, const char *member, DynModuleSuggestions *out) {
  *out = (DynModuleSuggestions){0};
  if (!query || !query[0] || query[0] == '.' || query[0] == '/' || strstr(query, ".."))
    return 0;
  static const char *const roots[] = {"core", "std", "vendor"};
  const char *tail = query;
  bool had_sdk_root = false;
  for (size_t i = 0; i < 3; ++i) {
    size_t rlen = strlen(roots[i]);
    if (!strncmp(query, roots[i], rlen) && query[rlen] == '/') {
      tail = query + rlen + 1;
      had_sdk_root = true;
      break;
    }
  }
  if (!tail[0]) return 0;
  size_t tail_len = strlen(tail);
  while (tail_len > 0 && tail[tail_len - 1] == '/') --tail_len;
  if (!tail_len || tail_len >= 200) return 0;
  char clean_tail[200];
  memcpy(clean_tail, tail, tail_len);
  clean_tail[tail_len] = 0;
  SdkSuggestWalk walk = {.tail = clean_tail, .tail_len = tail_len, .member = member,
                         .allow_fuzzy = (member == NULL && had_sdk_root),
                         .best_tier = 99, .best_dist = 99, .out = out};
  for (size_t i = 0; i < 3; ++i) {
    char root_query[16];
    snprintf(root_query, sizeof(root_query), "%s/", roots[i]);
    char *root_dir = dyn_module_resolve_sdk(root_query);
    if (root_dir) {
      sdk_suggest_walk(&walk, root_dir, roots[i], 0);
      free(root_dir);
    }
  }
  out->exact = walk.best_tier <= 2;
  return out->count;
}
