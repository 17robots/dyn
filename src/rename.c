#define _POSIX_C_SOURCE 200809L
#include "dyn.h"
#include "dyn_location.h"
#include "frontend.h"
#include "syntax_tree.h"
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef _WIN32
extern char *realpath(const char *, char *);
#endif

static bool is_ident_char(unsigned char c) {
  return isalnum(c) || c == '_';
}

static bool is_valid_dyn_identifier(const char *s) {
  if (!s || !*s) return false;
  if (!(isalpha((unsigned char)s[0]) || s[0] == '_')) return false;
  for (size_t i = 1; s[i]; ++i)
    if (!is_ident_char((unsigned char)s[i])) return false;
  static const char *const keywords[] = {
    "fn", "pub", "struct", "enum", "union", "type", "const", "use", "if", "else",
    "case", "for", "in", "return", "fail", "break", "continue", "defer", "errdefer",
    "try", "catch", "region", "true", "false", "nil", "extern", "export", "nocopy",
    "packed", "inline", "thread_local", "yield", "and", "or", "not", "as", "is"
  };
  for (size_t i = 0; i < sizeof(keywords) / sizeof(*keywords); ++i)
    if (!strcmp(s, keywords[i])) return false;
  return true;
}

typedef struct {
  char *path;
  unsigned line;   /* 1-based */
  unsigned column; /* 1-based start column in file */
  size_t length;
} RenameSite;

typedef struct {
  RenameSite *items;
  size_t count, cap;
} RenameSites;

static void rename_sites_free(RenameSites *rs) {
  for (size_t i = 0; i < rs->count; ++i) free(rs->items[i].path);
  free(rs->items);
  memset(rs, 0, sizeof(*rs));
}

static bool rename_sites_add(RenameSites *rs, const char *path, unsigned line,
                             unsigned column, size_t length) {
  if (!path || !line || !column || !length) return true;
  for (size_t i = 0; i < rs->count; ++i) {
    if (rs->items[i].line == line && rs->items[i].column == column &&
        !strcmp(rs->items[i].path, path))
      return true;
  }
  if (rs->count == rs->cap) {
    size_t ncap = rs->cap ? rs->cap * 2 : 32;
    RenameSite *g = realloc(rs->items, ncap * sizeof(*g));
    if (!g) return false;
    rs->items = g;
    rs->cap = ncap;
  }
  char *copy = strdup(path);
  if (!copy) return false;
  rs->items[rs->count++] = (RenameSite){copy, line, column, length};
  return true;
}

static char *read_disk_file(const char *path, size_t *out_len) {
  *out_len = 0;
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
  long sz = ftell(f);
  if (sz < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
  char *buf = malloc((size_t)sz + 1);
  if (!buf) { fclose(f); return NULL; }
  size_t got = sz > 0 ? fread(buf, 1, (size_t)sz, f) : 0;
  bool err = ferror(f) != 0;
  fclose(f);
  if (err || got != (size_t)sz) { free(buf); return NULL; }
  buf[got] = '\0';
  *out_len = got;
  return buf;
}

static bool write_disk_atomic(const char *path, const char *data, size_t len) {
  struct stat st;
  bool have_stat = stat(path, &st) == 0;
  size_t plen = strlen(path);
  char *tmp = malloc(plen + 16);
  if (!tmp) return false;
  snprintf(tmp, plen + 16, "%s.tmp.XXXXXX", path);
  int fd = mkstemp(tmp);
  if (fd < 0) { free(tmp); return false; }
  size_t done = 0;
  while (done < len) {
    ssize_t w = write(fd, data + done, len - done);
    if (w < 0) {
      if (errno == EINTR) continue;
      close(fd); unlink(tmp); free(tmp); return false;
    }
    if (w == 0) { close(fd); unlink(tmp); free(tmp); return false; }
    done += (size_t)w;
  }
  int fail = 0;
  if (have_stat) fail |= fchmod(fd, st.st_mode & 07777);
  fail |= close(fd);
  if (!fail) fail |= rename(tmp, path);
  if (fail) unlink(tmp);
  free(tmp);
  return !fail;
}

/* Check whether `path` lies inside `project_root` (never mutate SDK/std files!). */
static bool path_under_root(const char *path, const char *abs_root) {
  if (!path || !abs_root) return false;
  char *rp = realpath(path, NULL);
  if (!rp) return false;
  size_t rlen = strlen(abs_root);
  bool under = strncmp(rp, abs_root, rlen) == 0 && (rp[rlen] == '/' || rp[rlen] == '\0');
  free(rp);
  return under;
}

/* Extract the short identifier from a declaration/reference span in merged text. */
static size_t span_ident_name(const DynSource *s, DynSpan span, const char **out_ptr) {
  const char *path = NULL, *text = NULL;
  size_t length = 0, offset = 0;
  dyn_source_position(s, span.start_byte, &path, &text, &length, &offset);
  if (!text || offset > length) {
    *out_ptr = "";
    return 0;
  }
  size_t end = offset;
  while (end < length && is_ident_char((unsigned char)text[end])) ++end;
  *out_ptr = text + offset;
  return end - offset;
}

static bool span_name_matches(const DynSource *s, DynSpan span, const char *needle) {
  size_t nlen = strlen(needle);
  const char *p = NULL;
  size_t len = span_ident_name(s, span, &p);
  return len == nlen && !memcmp(p, needle, nlen);
}

/* Map a merged span to a verified (path, 1-based line, 1-based start col, len) matching `old_name`. */
static bool record_span_site(const DynLocationIndex *loc, const DynSource *s, DynSpan span,
                             const char *old_name, const char *abs_root, RenameSites *sites) {
  size_t olen = strlen(old_name);
  const char *path = NULL;
  unsigned line = 0, col = 0;
  /* Try span.start_byte first (works for declarations, names, calls starting at ident or mod.ident). */
  dyn_location_get(loc, s, span.start_byte, &path, &line, &col);
  if (!path || !line || !col || !path_under_root(path, abs_root)) return true;

  /* Inspect the line in the merged slice to locate the exact identifier matching `old_name`. */
  const char *fpath = NULL, *ftext = NULL;
  size_t flen = 0, foff = 0;
  dyn_source_position(s, span.start_byte, &fpath, &ftext, &flen, &foff);
  if (!ftext || foff >= flen) return true;

  /* Find the line bounds in ftext. */
  size_t ls = foff;
  while (ls > 0 && ftext[ls - 1] != '\n') --ls;
  size_t le = foff;
  while (le < flen && ftext[le] != '\n') ++le;

  /* Direct match at span.start_byte (e.g. `foo` or `foo(...)`). */
  if (foff + olen <= le && !memcmp(ftext + foff, old_name, olen) &&
      (foff == ls || !is_ident_char((unsigned char)ftext[foff - 1])) &&
      (foff + olen == le || !is_ident_char((unsigned char)ftext[foff + olen]))) {
    return rename_sites_add(sites, path, line, (unsigned)(foff - ls) + 1, olen);
  }

  /* Qualified match like `mod.foo(...)` or `mod.foo`: scan forward within span on same line. */
  size_t scan_end = foff + (span.end_byte > span.start_byte ? (span.end_byte - span.start_byte) : 0);
  if (scan_end > le) scan_end = le;
  for (size_t p = foff; p + olen <= scan_end; ++p) {
    if (ftext[p] == '(') break;
    if (!memcmp(ftext + p, old_name, olen) &&
        (p == ls || !is_ident_char((unsigned char)ftext[p - 1])) &&
        (p + olen == le || !is_ident_char((unsigned char)ftext[p + olen]))) {
      return rename_sites_add(sites, path, line, (unsigned)(p - ls) + 1, olen);
    }
  }

  /* Fallback: check ending at span.end_byte (e.g. qualified field/type span). */
  const char *epath = NULL;
  unsigned eline = 0, ecol = 0;
  dyn_location_get(loc, s, span.end_byte, &epath, &eline, &ecol);
  if (epath && eline && ecol > olen && !strcmp(epath, path)) {
    const char *efp = NULL, *eft = NULL;
    size_t efl = 0, efo = 0;
    dyn_source_position(s, span.end_byte, &efp, &eft, &efl, &efo);
    if (eft && efo >= olen && efo <= efl &&
        !memcmp(eft + efo - olen, old_name, olen) &&
        (efo - olen == 0 || !is_ident_char((unsigned char)eft[efo - olen - 1])) &&
        (efo == efl || !is_ident_char((unsigned char)eft[efo]))) {
      return rename_sites_add(sites, epath, eline, ecol - (unsigned)olen, olen);
    }
  }
  return true;
}

/* Scan a file's CST for type/struct-literal identifier references matching `old_name`. */
static bool collect_type_cst_sites(const char *path, const char *old_name,
                                   const char *abs_root, RenameSites *sites) {
  if (!path_under_root(path, abs_root)) return true;
  size_t len = 0;
  char *text = read_disk_file(path, &len);
  if (!text) return true;
  ExpSnapshotError err = {0};
  ExpSnapshot *snap = exp_snapshot_create(text, len, NULL, &err);
  if (!snap) { free(text); return true; }
  const ExpSnapshotTree *tree = exp_snapshot_tree(snap);
  size_t olen = strlen(old_name);
  for (uint32_t i = 0; i < tree->count; ++i) {
    const ExpNode *n = &tree->nodes[i];
    if (n->kind != EXP_NAME && n->kind != EXP_TYPE && n->kind != EXP_GENERIC_TYPE) continue;
    /* Only match identifier leaf tokens in type/constructor/enum-qualifier contexts. */
    if (n->kind != EXP_NAME) continue;
    if (n->end <= n->start || (size_t)(n->end - n->start) != olen) continue;
    if (n->end > len || memcmp(text + n->start, old_name, olen) != 0) continue;
    uint32_t pid = n->parent;
    if (pid >= tree->count) continue;
    unsigned pkind = tree->nodes[pid].kind;
    bool is_type_ctx = (pkind == EXP_TYPE || pkind == EXP_GENERIC_TYPE || pkind == EXP_STRUCT ||
                        pkind == SRC_STRUCT || pkind == SRC_ENUM || pkind == SRC_ALIAS ||
                        pkind == EXP_TYPE_ARGUMENT || pkind == EXP_FIELD_TYPE ||
                        pkind == EXP_CAST || pkind == EXP_POINTER_TYPE ||
                        pkind == EXP_ARRAY_TYPE || pkind == EXP_UNION_TYPE ||
                        pkind == EXP_FALLIBLE_TYPE || pkind == SRC_TYPE_PATTERN ||
                        pkind == EXP_FIELD);
    /* For EXP_FIELD (`Enum.Variant` or `mod.Type`), accept when it's the base or member matching a type name. */
    if (!is_type_ctx) continue;
    DynPoint pt = dyn_text_point(text, n->start);
    if (!rename_sites_add(sites, path, pt.row + 1, pt.column + 1, olen)) {
      exp_snapshot_release(snap);
      free(text);
      return false;
    }
  }
  exp_snapshot_release(snap);
  free(text);
  return true;
}

typedef enum {
  RSYM_FUNCTION,
  RSYM_GLOBAL,
  RSYM_STRUCT,
  RSYM_ENUM,
  RSYM_ALIAS
} RenameSymKind;

typedef struct {
  RenameSymKind kind;
  size_t index;
  uint32_t module_id;
  DynSpan name_span;
  const char *path;
  unsigned line;
} RenameMatch;

typedef struct {
  size_t offset;
  size_t length;
} ByteEdit;

static int cmp_byte_edit_desc(const void *a, const void *b) {
  const ByteEdit *ea = (const ByteEdit *)a;
  const ByteEdit *eb = (const ByteEdit *)b;
  if (ea->offset < eb->offset) return 1;
  if (ea->offset > eb->offset) return -1;
  return 0;
}

static bool line_col_to_offset(const char *text, size_t len, unsigned line, unsigned col, size_t *out_off) {
  unsigned cur_line = 1;
  size_t i = 0;
  while (cur_line < line && i < len) {
    if (text[i] == '\n') ++cur_line;
    ++i;
  }
  if (cur_line != line) return false;
  size_t off = i + (size_t)(col - 1);
  if (off > len) return false;
  *out_off = off;
  return true;
}

static void rename_usage(void) {
  puts("Usage: dyn rename <old-name> <new-name> [directory|file.dyn] [options]\n\n"
       "Semantically rename a top-level function, struct, union, enum, type alias, or global\n"
       "across all files in a Dyn project (including *_test.dyn), then format touched files.\n\n"
       "Options:\n"
       "  --file <substr>   Disambiguate when multiple symbols share <old-name>\n"
       "  --dry-run         Print planned edits without modifying files\n"
       "  --quiet           Suppress summary output");
}

int dyn_rename_command(int argc, char **argv) {
  const char *old_name = NULL, *new_name = NULL, *input = NULL, *file_filter = NULL;
  bool dry_run = false, quiet = false;

  for (int i = 2; i < argc; ++i) {
    const char *a = argv[i];
    if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
      rename_usage();
      return 0;
    } else if (!strcmp(a, "--file")) {
      if (++i >= argc) { fprintf(stderr, "error: --file requires a value\n"); return 2; }
      file_filter = argv[i];
    } else if (!strcmp(a, "--dry-run")) {
      dry_run = true;
    } else if (!strcmp(a, "--quiet")) {
      quiet = true;
    } else if (a[0] == '-') {
      fprintf(stderr, "error: unknown option '%s' for rename\n", a);
      return 2;
    } else if (!old_name) {
      old_name = a;
    } else if (!new_name) {
      new_name = a;
    } else if (!input) {
      input = a;
    } else {
      fprintf(stderr, "error: unexpected argument '%s'\n", a);
      return 2;
    }
  }

  if (!old_name || !new_name) {
    fprintf(stderr, "error: rename requires <old-name> and <new-name>\n");
    return 2;
  }
  if (!is_valid_dyn_identifier(new_name)) {
    fprintf(stderr, "error: '%s' is not a valid Dyn identifier\n", new_name);
    return 2;
  }
  if (!strcmp(old_name, new_name)) {
    if (!quiet) printf("nothing to rename ('%s' is unchanged)\n", old_name);
    return 0;
  }
  if (!input) input = ".";

  /* Handle single-file input by loading its parent directory when appropriate. */
  char dir_buf[4096] = "";
  const char *project_dir = input;
  const char *single_file = NULL;
  struct stat st;
  if (stat(input, &st) != 0) {
    fprintf(stderr, "error: cannot access '%s': %s\n", input, strerror(errno));
    return 2;
  }
  if (!S_ISDIR(st.st_mode)) {
    const char *slash = strrchr(input, '/');
    if (slash && (size_t)(slash - input) < sizeof(dir_buf)) {
      snprintf(dir_buf, sizeof(dir_buf), "%.*s", (int)(slash - input), input);
      if (!dir_buf[0]) snprintf(dir_buf, sizeof(dir_buf), "/");
      project_dir = dir_buf;
      single_file = slash + 1;
    } else {
      project_dir = ".";
      single_file = input;
    }
    if (!file_filter) file_filter = input;
  }

  char *abs_root = realpath(project_dir, NULL);
  if (!abs_root) {
    fprintf(stderr, "error: cannot resolve '%s': %s\n", project_dir, strerror(errno));
    return 2;
  }

  DynContext context = {0};
  context.target = dyn_target_find(DYN_HOST_TARGET);
  context.include_tests = true;
  context.strict_syntax = true;

  DynSources root_sources = {0};
  int rc = dyn_sources_load(&context, input, &root_sources);
  if (rc) { free(abs_root); return rc; }

  DynSources project_sources = {0};
  rc = dyn_module_load_project(project_dir, &root_sources, &project_sources);
  dyn_sources_free(&root_sources);
  if (rc) { free(abs_root); return rc; }

  char *main_path = dyn_path_join(project_dir, single_file ? single_file : "main.dyn");
  DynSource merged = {0};
  DynAstProgram a = {0};
  if (!main_path || dyn_sources_merge(&project_sources, main_path, &merged)) {
    free(main_path);
    dyn_sources_free(&project_sources);
    free(abs_root);
    return 2;
  }
  DynAnalysisResult analyzed = dyn_analyze(&merged, &a, (DynAnalysisOptions){.main_path = main_path});
  if (analyzed.errors) {
    dyn_ast_program_free(&a);
    dyn_source_free(&merged);
    free(main_path);
    dyn_sources_free(&project_sources);
    free(abs_root);
    return 1;
  }

  DynLocationIndex locations = {0};
  (void)dyn_location_build(&locations, &merged);

  /* Find candidate top-level declarations matching `old_name` under `abs_root`. */
  RenameMatch matches[64];
  size_t match_count = 0;

#define CHECK_MATCH(k, idx, nspan) do { \
    if (span_name_matches(&merged, (nspan), old_name)) { \
      const char *mp = NULL; unsigned ml = 0, mc = 0; \
      dyn_location_get(&locations, &merged, (nspan).start_byte, &mp, &ml, &mc); \
      (void)mc; \
      if (mp && path_under_root(mp, abs_root) && \
          (!file_filter || strstr(mp, file_filter) != NULL)) { \
        if (match_count < 64) { \
          uint32_t mid = merged.modules.count ? dyn_source_module_at(&merged, (nspan).start_byte) : 0; \
          matches[match_count++] = (RenameMatch){(k), (idx), mid, (nspan), mp, ml}; \
        } \
      } \
    } \
  } while (0)

  for (size_t i = 0; i < a.function_count; ++i) CHECK_MATCH(RSYM_FUNCTION, i, a.functions[i].name);
  for (size_t i = 0; i < a.global_count; ++i) CHECK_MATCH(RSYM_GLOBAL, i, a.globals[i].name);
  for (size_t i = 0; i < a.struct_count; ++i)
    if (!a.structs[i].template_of) CHECK_MATCH(RSYM_STRUCT, i, a.structs[i].name);
  for (size_t i = 0; i < a.enum_count; ++i)
    if (!a.enums[i].template_of && !a.enums[i].is_fallible && !a.enums[i].is_error_union)
      CHECK_MATCH(RSYM_ENUM, i, a.enums[i].name);
  for (size_t i = 0; i < a.alias_count; ++i) CHECK_MATCH(RSYM_ALIAS, i, a.aliases[i].name);
#undef CHECK_MATCH

  if (match_count == 0) {
    fprintf(stderr, "error: symbol '%s' not found in '%s'\n", old_name, project_dir);
    dyn_location_free(&locations); dyn_ast_program_free(&a); dyn_source_free(&merged);
    free(main_path); dyn_sources_free(&project_sources); free(abs_root);
    return 1;
  }
  if (match_count > 1) {
    fprintf(stderr, "error: symbol '%s' is ambiguous (%zu matches); pass --file <path> to select one:\n",
            old_name, match_count);
    for (size_t i = 0; i < match_count; ++i)
      fprintf(stderr, "  %s:%u\n", matches[i].path, matches[i].line);
    dyn_location_free(&locations); dyn_ast_program_free(&a); dyn_source_free(&merged);
    free(main_path); dyn_sources_free(&project_sources); free(abs_root);
    return 1;
  }

  RenameMatch target = matches[0];

  /* Check for name collision in the same module. */
  bool collision = false;
  for (size_t i = 0; i < a.function_count && !collision; ++i)
    if (span_name_matches(&merged, a.functions[i].name, new_name) &&
        (merged.modules.count ? dyn_source_module_at(&merged, a.functions[i].name.start_byte) : 0) == target.module_id)
      collision = true;
  for (size_t i = 0; i < a.global_count && !collision; ++i)
    if (span_name_matches(&merged, a.globals[i].name, new_name) &&
        (merged.modules.count ? dyn_source_module_at(&merged, a.globals[i].name.start_byte) : 0) == target.module_id)
      collision = true;
  for (size_t i = 0; i < a.struct_count && !collision; ++i)
    if (!a.structs[i].template_of && span_name_matches(&merged, a.structs[i].name, new_name) &&
        (merged.modules.count ? dyn_source_module_at(&merged, a.structs[i].name.start_byte) : 0) == target.module_id)
      collision = true;
  for (size_t i = 0; i < a.enum_count && !collision; ++i)
    if (!a.enums[i].template_of && !a.enums[i].is_fallible && !a.enums[i].is_error_union &&
        span_name_matches(&merged, a.enums[i].name, new_name) &&
        (merged.modules.count ? dyn_source_module_at(&merged, a.enums[i].name.start_byte) : 0) == target.module_id)
      collision = true;
  for (size_t i = 0; i < a.alias_count && !collision; ++i)
    if (span_name_matches(&merged, a.aliases[i].name, new_name) &&
        (merged.modules.count ? dyn_source_module_at(&merged, a.aliases[i].name.start_byte) : 0) == target.module_id)
      collision = true;

  if (collision) {
    fprintf(stderr, "error: cannot rename '%s' to '%s': symbol '%s' already exists in the same module\n",
            old_name, new_name, new_name);
    dyn_location_free(&locations); dyn_ast_program_free(&a); dyn_source_free(&merged);
    free(main_path); dyn_sources_free(&project_sources); free(abs_root);
    return 1;
  }

  RenameSites sites = {0};
  bool ok = record_span_site(&locations, &merged, target.name_span, old_name, abs_root, &sites);

  if (ok && target.kind == RSYM_FUNCTION) {
    for (size_t i = 0; i < a.expression_count && ok; ++i) {
      const DynAstExpr *e = &a.expressions[i];
      if ((e->kind == DYN_EXPR_CALL || e->kind == DYN_EXPR_FUNCTION) &&
          e->integer == target.index) {
        ok = record_span_site(&locations, &merged, e->span, old_name, abs_root, &sites);
      }
    }
  } else if (ok && target.kind == RSYM_GLOBAL) {
    for (size_t i = 0; i < a.expression_count && ok; ++i) {
      const DynAstExpr *e = &a.expressions[i];
      if (e->kind == DYN_EXPR_GLOBAL && e->integer == target.index) {
        ok = record_span_site(&locations, &merged, e->span, old_name, abs_root, &sites);
      }
    }
  } else if (ok) {
    /* For struct/union/enum/alias: collect type/constructor occurrences across project files. */
    for (size_t i = 0; i < project_sources.count && ok; ++i) {
      if (project_sources.items[i].path)
        ok = collect_type_cst_sites(project_sources.items[i].path, old_name, abs_root, &sites);
    }
  }

  /* Group sites by file and apply edits in descending byte offset order. */
  size_t files_changed = 0;
  size_t edits_applied = 0;
  size_t new_len = strlen(new_name);
  size_t old_len = strlen(old_name);
  bool *visited = calloc(sites.count ? sites.count : 1, sizeof(bool));
  if (!visited) ok = false;

  for (size_t i = 0; ok && i < sites.count; ++i) {
    if (visited[i]) continue;
    const char *fpath = sites.items[i].path;
    size_t flen = 0;
    char *ftext = read_disk_file(fpath, &flen);
    if (!ftext) { ok = false; break; }

    ByteEdit *edits = NULL;
    size_t edit_count = 0, edit_cap = 0;
    for (size_t j = i; j < sites.count; ++j) {
      if (strcmp(sites.items[j].path, fpath) != 0) continue;
      visited[j] = true;
      size_t off = 0;
      if (!line_col_to_offset(ftext, flen, sites.items[j].line, sites.items[j].column, &off)) continue;
      if (off + old_len > flen || memcmp(ftext + off, old_name, old_len) != 0) continue;
      if (dry_run) {
        printf("%s:%u:%u: %s -> %s\n", fpath, sites.items[j].line, sites.items[j].column, old_name, new_name);
      }
      if (edit_count == edit_cap) {
        size_t ncap = edit_cap ? edit_cap * 2 : 16;
        ByteEdit *g = realloc(edits, ncap * sizeof(*g));
        if (!g) { ok = false; break; }
        edits = g; edit_cap = ncap;
      }
      edits[edit_count++] = (ByteEdit){off, old_len};
    }

    if (ok && edit_count > 0) {
      qsort(edits, edit_count, sizeof(*edits), cmp_byte_edit_desc);
      /* Deduplicate identical offsets and guard against overlap. */
      size_t out_len = flen + edit_count * (new_len > old_len ? (new_len - old_len) : 0);
      char *buf = malloc(out_len + 1);
      if (!buf) { ok = false; }
      else {
        memcpy(buf, ftext, flen);
        size_t cur_len = flen;
        size_t last_off = SIZE_MAX;
        for (size_t k = 0; k < edit_count; ++k) {
          if (edits[k].offset >= last_off) continue;
          size_t off = edits[k].offset;
          memmove(buf + off + new_len, buf + off + old_len, cur_len - (off + old_len));
          memcpy(buf + off, new_name, new_len);
          cur_len = cur_len - old_len + new_len;
          last_off = off;
          ++edits_applied;
        }
        buf[cur_len] = '\0';
        if (!dry_run) {
          const char *to_write = buf;
          size_t to_write_len = cur_len;
          char *formatted = NULL;
          size_t fmt_len = 0;
          DynSource ds = {0};
          ds.path = (char *)fpath;
          ds.text = buf;
          ds.length = cur_len;
          if (dyn_format_syntax_ok(&ds, false) && dyn_format_source(&ds, &formatted, &fmt_len)) {
            to_write = formatted;
            to_write_len = fmt_len;
          }
          if (!write_disk_atomic(fpath, to_write, to_write_len)) ok = false;
          free(formatted);
        }
        free(buf);
        ++files_changed;
      }
    }
    free(edits);
    free(ftext);
  }

  free(visited);
  rename_sites_free(&sites);
  dyn_location_free(&locations);
  dyn_ast_program_free(&a);
  dyn_source_free(&merged);
  free(main_path);
  dyn_sources_free(&project_sources);
  free(abs_root);

  if (!ok) {
    fprintf(stderr, "error: failed applying rename edits\n");
    return 2;
  }
  if (!quiet) {
    printf("%s '%s' -> '%s' (%zu occurrence%s across %zu file%s)\n",
           dry_run ? "would rename" : "renamed",
           old_name, new_name,
           edits_applied, edits_applied == 1 ? "" : "s",
           files_changed, files_changed == 1 ? "" : "s");
  }
  return 0;
}
