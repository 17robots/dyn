#define _POSIX_C_SOURCE 200809L
#include "dyn.h"
#include "decl_hash.h"
#include "dyn_cache_dir.h"
#include "dyn_hash.h"
#include "dyn_load.h"
#include "frontend.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static bool test_cache_file_path(uint64_t hash, char *out, size_t cap) {
  if (!hash) return false;
  char root[4096];
  if (!dyn_cache_dir_resolve(root, sizeof(root))) return false;
  char dir[4200];
  int n = snprintf(dir, sizeof(dir), "%s/test", root);
  if (n <= 0 || (size_t)n >= sizeof(dir) || !dyn_cache_dir_mkdirs(dir)) return false;
  n = snprintf(out, cap, "%s/%016llx.pass", dir, (unsigned long long)hash);
  return n > 0 && (size_t)n < cap;
}

void dyn_test_cache_record_pass(uint64_t closure_hash) {
  char path[4400];
  if (!test_cache_file_path(closure_hash, path, sizeof(path))) return;
  char tmp[4432];
  int n = snprintf(tmp, sizeof(tmp), "%s.tmp.XXXXXX", path);
  if (n <= 0 || (size_t)n >= sizeof(tmp)) return;
  int fd = mkstemp(tmp);
  if (fd < 0) return;
  const char stamp[] = "dyn-test-pass-1\n";
  ssize_t w = write(fd, stamp, sizeof(stamp) - 1);
  bool ok = w == (ssize_t)(sizeof(stamp) - 1) && close(fd) == 0;
  if (ok) {
    if (rename(tmp, path) != 0) unlink(tmp);
  } else {
    close(fd);
    unlink(tmp);
  }
}

static bool test_cache_is_hit(uint64_t closure_hash) {
  char path[4400];
  return test_cache_file_path(closure_hash, path, sizeof(path)) && access(path, R_OK) == 0;
}

static int find_owner_fn(const DynAstProgram *a, DynSpan span) {
  size_t lo = 0, hi = a->function_count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (a->functions[mid].span.start_byte <= span.start_byte) lo = mid + 1;
    else hi = mid;
  }
  if (lo && a->functions[lo - 1].span.start_byte <= span.start_byte &&
      span.end_byte <= a->functions[lo - 1].span.end_byte)
    return (int)(lo - 1);
  for (size_t i = 0; i < a->function_count; ++i) {
    if (a->functions[i].span.start_byte <= span.start_byte &&
        span.end_byte <= a->functions[i].span.end_byte)
      return (int)i;
  }
  return -1;
}

static size_t fn_short_name(const DynSource *s, DynSpan name, const char **out) {
  const char *path = NULL, *text = NULL;
  size_t len = 0, off = 0;
  dyn_source_position(s, name.start_byte, &path, &text, &len, &off);
  (void)path;
  if (!text || off > len) { *out = ""; return 0; }
  size_t end = off;
  while (end < len && (isalnum((unsigned char)text[end]) || text[end] == '_')) ++end;
  *out = text + off;
  return end - off;
}

static uint64_t span_canonical_hash(const DynSource *s, DynSpan span, bool is_fn) {
  const char *p1 = NULL, *t1 = NULL, *p2 = NULL, *t2 = NULL;
  size_t l1 = 0, o1 = 0, l2 = 0, o2 = 0;
  dyn_source_position(s, span.start_byte, &p1, &t1, &l1, &o1);
  size_t end_probe = span.end_byte > span.start_byte ? span.end_byte - 1 : span.start_byte;
  dyn_source_position(s, end_probe, &p2, &t2, &l2, &o2);
  if (span.end_byte > span.start_byte) ++o2;
  if (!t1 || t1 != t2 || o1 > l1) return 1;
  if (o2 > l1) o2 = l1;
  if (o2 <= o1) {
    while (o1 && t1[o1 - 1] != '\n') --o1;
    while (o2 < l1 && t1[o2] != '\n') ++o2;
  } else {
    while (o1 && t1[o1 - 1] != '\n') --o1;
  }
  uint64_t sh = 0, bh = 0;
  dyn_decl_compute_hashes(t1 + o1, o2 > o1 ? o2 - o1 : 0, is_fn, &sh, &bh);
  uint64_t h = dyn_hash_u64(sh, bh);
  if (p1 && o2 > o1) h = dyn_load_hash(h, p1, t1 + o1, o2 - o1);
  return h ? h : 1;
}

typedef struct {
  size_t *callees;
  size_t count, cap;
  bool has_indirect;
} FnEdges;

static bool fn_edges_add(FnEdges *fe, size_t callee) {
  for (size_t i = 0; i < fe->count; ++i)
    if (fe->callees[i] == callee) return true;
  if (fe->count == fe->cap) {
    size_t ncap = fe->cap ? fe->cap * 2 : 8;
    size_t *g = realloc(fe->callees, ncap * sizeof(*g));
    if (!g) return false;
    fe->callees = g;
    fe->cap = ncap;
  }
  fe->callees[fe->count++] = callee;
  return true;
}

bool dyn_test_cache_prepare(const DynSources *sources, const char *main_path,
                            const DynOptions *options, const char *compiler_path,
                            const char *const *test_names, size_t test_count,
                            uint64_t *out_hashes, bool *out_hits) {
  for (size_t i = 0; i < test_count; ++i) {
    out_hashes[i] = 0;
    out_hits[i] = false;
  }
  if (!sources || !test_count || !options) return false;

  DynSource merged = {0};
  DynAstProgram a = {0};
  if (dyn_sources_merge(sources, main_path, &merged)) return false;
  DynAnalysisResult res = dyn_analyze(&merged, &a, (DynAnalysisOptions){.main_path = main_path});
  if (res.errors || !a.function_count) {
    dyn_ast_program_free(&a);
    dyn_source_free(&merged);
    return false;
  }

  /* Environment / compiler / flags base key (workspace-path independent!). */
  uint64_t env_key = UINT64_C(0x5445535443414348); /* "TESTCACH" */
  uint64_t chash = options->compiler_hash ? options->compiler_hash : dyn_cache_file_hash(compiler_path);
  env_key = dyn_hash_u64(env_key, chash);
  const char *target = options->target ? options->target : DYN_HOST_TARGET;
  env_key = dyn_hash_bytes(env_key, target, strlen(target) + 1);
  uint64_t opt_bits = ((uint64_t)options->release) |
                      ((uint64_t)options->optimization.check_overflow << 1) |
                      ((uint64_t)options->optimization.check_memory << 2) |
                      ((uint64_t)options->optimization.race << 3) |
                      ((uint64_t)options->optimization.no_float << 4) |
                      ((uint64_t)options->optimization.level << 8) |
                      ((uint64_t)options->has_seed << 16);
  env_key = dyn_hash_u64(env_key, opt_bits);
  if (options->has_seed) env_key = dyn_hash_u64(env_key, options->seed);

  /* Hash all non-function declarations (structs, enums, aliases, globals) canonically.
     This guarantees layout, default-field, enum-tag, and constant edits invalidate tests
     while staying invariant to comments, whitespace, and workspace directory paths. */
  uint64_t decls_hash = UINT64_C(0x4445434c53000001);
  for (size_t i = 0; i < a.struct_count; ++i)
    if (!a.structs[i].template_of)
      decls_hash = dyn_hash_u64(decls_hash, span_canonical_hash(&merged, a.structs[i].span, false));
  for (size_t i = 0; i < a.enum_count; ++i)
    if (!a.enums[i].template_of && !a.enums[i].is_fallible && !a.enums[i].is_error_union)
      decls_hash = dyn_hash_u64(decls_hash, span_canonical_hash(&merged, a.enums[i].span, false));
  for (size_t i = 0; i < a.alias_count; ++i)
    decls_hash = dyn_hash_u64(decls_hash, span_canonical_hash(&merged, a.aliases[i].name, false));
  for (size_t i = 0; i < a.global_count; ++i)
    decls_hash = dyn_hash_u64(decls_hash, span_canonical_hash(&merged, a.globals[i].name, false));

  /* Per-function canonical hash and call graph edges. */
  uint64_t *fn_hashes = calloc(a.function_count, sizeof(uint64_t));
  FnEdges *edges = calloc(a.function_count, sizeof(FnEdges));
  uint8_t *visited = calloc(a.function_count, 1);
  size_t *queue = malloc(a.function_count * sizeof(size_t));
  bool ok = fn_hashes && edges && visited && queue;

  uint64_t all_fns_hash = UINT64_C(0x414c4c464e530001);
  if (ok) {
    for (size_t i = 0; i < a.function_count; ++i) {
      fn_hashes[i] = span_canonical_hash(&merged, a.functions[i].span, true);
      all_fns_hash = dyn_hash_u64(all_fns_hash, fn_hashes[i]);
    }
    for (size_t i = 0; i < a.expression_count && ok; ++i) {
      const DynAstExpr *e = &a.expressions[i];
      if (e->kind != DYN_EXPR_CALL && e->kind != DYN_EXPR_FUNCTION &&
          e->kind != DYN_EXPR_INDIRECT_CALL)
        continue;
      int owner = find_owner_fn(&a, e->span);
      if (owner < 0 || (size_t)owner >= a.function_count) continue;
      if (e->kind == DYN_EXPR_INDIRECT_CALL) {
        edges[owner].has_indirect = true;
      } else if (e->integer < a.function_count) {
        ok = fn_edges_add(&edges[owner], (size_t)e->integer);
      }
    }
  }

  /* Compute transitive closure_hash for each discovered test_* target. */
  for (size_t t = 0; ok && t < test_count; ++t) {
    const char *tname = test_names[t];
    size_t tlen = strlen(tname);
    size_t root_fn = SIZE_MAX;
    /* Find the matching test function in the root module (skipping __dyn_harness.dyn). */
    for (size_t i = 0; i < a.function_count; ++i) {
      const char *sname = NULL;
      size_t slen = fn_short_name(&merged, a.functions[i].name, &sname);
      if (slen != tlen || memcmp(sname, tname, tlen) != 0) continue;
      const char *fpath = NULL, *ftext = NULL;
      size_t flen = 0, foff = 0;
      dyn_source_position(&merged, a.functions[i].name.start_byte, &fpath, &ftext, &flen, &foff);
      (void)ftext; (void)flen; (void)foff;
      if (fpath && strstr(fpath, DYN_HARNESS_FILE)) continue;
      root_fn = i;
      break;
    }
    if (root_fn == SIZE_MAX) continue;

    memset(visited, 0, a.function_count);
    size_t qh = 0, qt = 0;
    visited[root_fn] = 1;
    queue[qt++] = root_fn;
    bool indirect = false;
    while (qh < qt) {
      size_t cur = queue[qh++];
      if (edges[cur].has_indirect) indirect = true;
      for (size_t j = 0; j < edges[cur].count; ++j) {
        size_t nxt = edges[cur].callees[j];
        if (nxt < a.function_count && !visited[nxt]) {
          visited[nxt] = 1;
          queue[qt++] = nxt;
        }
      }
    }

    /* Fold visited function hashes in deterministic index order. */
    uint64_t ch = dyn_hash_u64(env_key, decls_hash);
    ch = dyn_hash_bytes(ch, tname, tlen + 1);
    if (indirect) {
      ch = dyn_hash_u64(ch, all_fns_hash);
    } else {
      for (size_t i = 0; i < a.function_count; ++i) {
        if (visited[i]) {
          ch = dyn_hash_u64(ch, fn_hashes[i]);
        }
      }
    }
    out_hashes[t] = ch ? ch : 1;
    out_hits[t] = test_cache_is_hit(out_hashes[t]);
  }

  for (size_t i = 0; edges && i < a.function_count; ++i) free(edges[i].callees);
  free(edges);
  free(fn_hashes);
  free(visited);
  free(queue);
  dyn_ast_program_free(&a);
  dyn_source_free(&merged);
  return ok;
}
