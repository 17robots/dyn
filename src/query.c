#define _POSIX_C_SOURCE 200809L
#include "dyn.h"
#include "decl_hash.h"
#include "dyn_cache_dir.h"
#include "dyn_hash.h"
#include "dyn_location.h"
#include "frontend.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void query_string(FILE *out, const char *s, size_t n) {
  fputc('"', out);
  size_t span_start = 0;
  for (size_t i = 0; i < n; ++i) {
    unsigned char c = (unsigned char)s[i];
    if (c == '"' || c == '\\' || c < 32) {
      if (i > span_start) fwrite(s + span_start, 1, i - span_start, out);
      if (c == '"' || c == '\\') {
        char esc[2] = {'\\', (char)c};
        fwrite(esc, 1, 2, out);
      } else {
        fprintf(out, "\\u%04x", c);
      }
      span_start = i + 1;
    }
  }
  if (n > span_start) fwrite(s + span_start, 1, n - span_start, out);
  fputc('"', out);
}
static void query_text(FILE *out, const char *s) { query_string(out, s ? s : "", s ? strlen(s) : 0); }
static void query_location(FILE *out, const DynLocationIndex *loc, const DynSource *s, DynSpan span) {
  const char *path; unsigned line, column;
  dyn_location_get(loc, s, span.start_byte, &path, &line, &column);
  fputs("\"path\":", out); query_text(out, path);
  fprintf(out, ",\"line\":%u,\"column\":%u", line, column);
}
static size_t query_name_slice(const DynSource *s, DynSpan span, const char **out_text) {
  const char *path = NULL, *text = NULL; size_t length = 0, offset = 0;
  dyn_source_position(s, span.start_byte, &path, &text, &length, &offset);
  if (!text || offset > length) {
    *out_text = "";
    return 0;
  }
  size_t end = offset;
  while (end < length && ((text[end] >= 'a' && text[end] <= 'z') ||
        (text[end] >= 'A' && text[end] <= 'Z') || (text[end] >= '0' && text[end] <= '9') || text[end] == '_')) ++end;
  *out_text = text + offset;
  return end - offset;
}
static void query_name(FILE *out, const DynSource *s, DynSpan span) {
  const char *text = NULL;
  size_t len = query_name_slice(s, span, &text);
  query_string(out, text, len);
}
static bool query_name_equals(const DynSource *s, DynSpan span, const char *needle) {
  if (!needle || !*needle) return true;
  size_t nlen = strlen(needle);
  const char *short_text = NULL;
  size_t short_len = query_name_slice(s, span, &short_text);
  if (short_len == nlen && !memcmp(short_text, needle, nlen)) return true;
  if (s->text && span.start_byte <= span.end_byte && span.end_byte <= s->length) {
    size_t rlen = span.end_byte - span.start_byte;
    if (rlen == nlen && !memcmp(s->text + span.start_byte, needle, nlen)) return true;
  }
  return false;
}
static bool query_path_matches(const char *path, const char *filter) {
  if (!filter || !*filter) return true;
  return path && strstr(path, filter) != NULL;
}
static bool query_span_file_matches(const DynSource *s, DynSpan span, const char *filter) {
  if (!filter || !*filter) return true;
  const char *path = NULL, *text = NULL; size_t length = 0, offset = 0;
  dyn_source_position(s, span.start_byte, &path, &text, &length, &offset);
  return query_path_matches(path, filter);
}
static size_t query_comment_range(const DynSource *s, DynSpan span, const char **out_text, size_t *out_end) {
  const char *path, *text; size_t length, offset;
  dyn_source_position(s, span.start_byte, &path, &text, &length, &offset);
  (void)path;
  if (!text) {
    *out_text = "";
    *out_end = 0;
    return 0;
  }
  if (offset > length) offset = length;
  while (offset && text[offset - 1] != '\n') --offset;
  size_t end = offset, start = offset;
  while (start) {
    size_t previous = start - 1;
    while (previous && text[previous - 1] != '\n') --previous;
    size_t first = previous;
    while (first < start && (text[first] == ' ' || text[first] == '\t')) ++first;
    if (first + 2 > start || text[first] != '/' || text[first + 1] != '/') break;
    start = previous;
  }
  *out_text = text;
  *out_end = end;
  return start;
}
static void query_comments(FILE *out, const DynSource *s, DynSpan span) {
  const char *text = NULL;
  size_t end = 0;
  size_t start = query_comment_range(s, span, &text, &end);
  query_string(out, text + start, end - start);
}
static bool query_decl_slice(const DynSource *s, DynSpan span, bool include_comments,
                             const char **out_ptr, size_t *out_len) {
  const char *path1 = NULL, *text1 = NULL, *path2 = NULL, *text2 = NULL;
  size_t len1 = 0, off1 = 0, len2 = 0, off2 = 0;
  dyn_source_position(s, span.start_byte, &path1, &text1, &len1, &off1);
  size_t end_probe = span.end_byte > span.start_byte ? span.end_byte - 1 : span.start_byte;
  dyn_source_position(s, end_probe, &path2, &text2, &len2, &off2);
  if (span.end_byte > span.start_byte) ++off2;
  if (!text1 || text1 != text2 || off1 > len1) {
    *out_ptr = "";
    *out_len = 0;
    return false;
  }
  if (off2 > len1) off2 = len1;
  /* For single-name spans (global/alias/local), extend to the containing line. */
  if (off2 <= off1 || off2 - off1 < 4) {
    while (off1 && text1[off1 - 1] != '\n') --off1;
    while (off2 < len1 && text1[off2] != '\n') ++off2;
  } else {
    while (off1 && text1[off1 - 1] != '\n') --off1;
  }
  if (include_comments) {
    const char *ctext = NULL;
    size_t cend = 0;
    size_t cstart = query_comment_range(s, span, &ctext, &cend);
    if (ctext == text1 && cstart < off1) off1 = cstart;
  }
  *out_ptr = text1 + off1;
  *out_len = off2 > off1 ? off2 - off1 : 0;
  return true;
}
static void query_symbol(FILE *out, const DynLocationIndex *loc, const DynSource *s, DynAstProgram *a, const char *kind,
                         size_t id, DynSpan name, DynSpan span, DynType type, bool public, bool include_body) {
  char formatted[1024]; dyn_type_format(a, type, s, formatted, sizeof(formatted));
  fprintf(out, "{\"id\":\"%s:%zu\",\"kind\":", kind, id); query_text(out, kind);
  fputs(",\"name\":", out); query_name(out, s, name);
  fputs(",\"resolved_name\":", out);
  if (s->text && name.start_byte <= name.end_byte && name.end_byte <= s->length) {
    const char *mpath = s->modules.count ? dyn_source_module_symbol_path(s, dyn_source_module_at(s, name.start_byte)) : NULL;
    char readable[4096];
    size_t used = 0;
    if (mpath && dyn_symbol_readable_path(mpath, readable, sizeof(readable), &used) &&
        dyn_symbol_append(readable, sizeof(readable), &used, ".", 1) &&
        dyn_symbol_append(readable, sizeof(readable), &used, s->text + name.start_byte, name.end_byte - name.start_byte))
      query_string(out, readable, used);
    else
      query_string(out, s->text + name.start_byte, name.end_byte - name.start_byte);
  } else
    query_string(out, "", 0);
  fprintf(out, ",\"type_id\":%u,\"type\":", type); query_text(out, formatted);
  fprintf(out, ",\"public\":%s,", public ? "true" : "false"); query_location(out, loc, s, name);

  /* Per-declaration canonical signature & body hashes (comment/whitespace invariant). */
  const char *decl_ptr = NULL;
  size_t decl_len = 0;
  uint64_t sig_hash = 0, body_hash = 0;
  if (strcmp(kind, "local") != 0 && query_decl_slice(s, span, false, &decl_ptr, &decl_len)) {
    dyn_decl_compute_hashes(decl_ptr, decl_len, strcmp(kind, "function") == 0, &sig_hash, &body_hash);
    fprintf(out, ",\"sig_hash\":\"%016llx\",\"body_hash\":\"%016llx\"",
            (unsigned long long)sig_hash, (unsigned long long)body_hash);
  }

  if (include_body) {
    const char *end_path = NULL;
    unsigned end_line = 0, end_col = 0;
    dyn_location_get(loc, s, span.end_byte, &end_path, &end_line, &end_col);
    (void)end_path;
    const char *src_ptr = NULL;
    size_t src_len = 0;
    query_decl_slice(s, span, true, &src_ptr, &src_len);
    fprintf(out, ",\"end_line\":%u,\"end_column\":%u,\"source\":", end_line, end_col);
    query_string(out, src_ptr, src_len);
  }

  fputs(",\"source_comments\":", out); query_comments(out, s, span); fputc('}', out);
}
static int query_owner(DynAstProgram *a, DynSpan span) {
  size_t lo = 0, hi = a->function_count;
  while (lo < hi) { size_t mid = lo + (hi - lo) / 2;
    if (a->functions[mid].span.start_byte <= span.start_byte) lo = mid + 1; else hi = mid;
  }
  if (lo && span.end_byte <= a->functions[lo - 1].span.end_byte) return (int)(lo - 1);
  return -1;
}

static bool query_type_symbol_matches(const DynSource *s, const DynAstProgram *a,
                                      const char *kind, uint32_t id, const char *symbol_filter) {
  if (!symbol_filter || !*symbol_filter) return true;
  if (!strcmp(kind, "struct") || !strcmp(kind, "union"))
    return id < a->struct_count && query_name_equals(s, a->structs[id].name, symbol_filter);
  if (!strcmp(kind, "enum"))
    return id < a->enum_count && query_name_equals(s, a->enums[id].name, symbol_filter);
  if (!strcmp(kind, "alias"))
    return id < a->alias_count && query_name_equals(s, a->aliases[id].name, symbol_filter);
  return false;
}

static void query_emit_type_refs(FILE *out, const DynLocationIndex *loc, const DynSource *s, const DynAstProgram *a, DynType t,
                                 const char *context, DynSpan at, const char *symbol_filter,
                                 const char *file_filter, bool *comma, unsigned depth) {
  if (depth > 16 || t == DYN_TYPE_INFER || t == DYN_TYPE_ERROR) return;
  if (!query_span_file_matches(s, at, file_filter)) return;
  if (t >= DYN_TYPE_POINTER_BASE && t < DYN_TYPE_ARRAY_BASE) {
    uint32_t idx = t - DYN_TYPE_POINTER_BASE;
    if (idx < a->pointer_count)
      query_emit_type_refs(out, loc, s, a, a->pointers[idx].pointee, context, at, symbol_filter, file_filter, comma, depth + 1);
    return;
  }
  if (t >= DYN_TYPE_ARRAY_BASE && t < DYN_TYPE_SLICE_BASE) {
    uint32_t idx = t - DYN_TYPE_ARRAY_BASE;
    if (idx < a->array_count)
      query_emit_type_refs(out, loc, s, a, a->arrays[idx].element, context, at, symbol_filter, file_filter, comma, depth + 1);
    return;
  }
  if (t >= DYN_TYPE_SLICE_BASE && t < DYN_TYPE_FN_BASE) {
    uint32_t idx = t - DYN_TYPE_SLICE_BASE;
    if (idx < a->slice_count)
      query_emit_type_refs(out, loc, s, a, a->slices[idx].element, context, at, symbol_filter, file_filter, comma, depth + 1);
    return;
  }
  if (t >= DYN_TYPE_FN_BASE && t < DYN_TYPE_PARAM_BASE) {
    uint32_t idx = t - DYN_TYPE_FN_BASE;
    if (idx < a->fn_type_count) {
      const DynAstFnType *ft = &a->fn_types[idx];
      query_emit_type_refs(out, loc, s, a, ft->return_type, context, at, symbol_filter, file_filter, comma, depth + 1);
      for (uint32_t i = 0; i < ft->param_count; ++i)
        query_emit_type_refs(out, loc, s, a, a->fn_type_params[ft->param_start + i], context, at, symbol_filter, file_filter, comma, depth + 1);
    }
    return;
  }
  if (t >= DYN_TYPE_STRUCT_BASE && t < DYN_TYPE_ENUM_BASE) {
    uint32_t idx = t - DYN_TYPE_STRUCT_BASE;
    if (idx >= a->struct_count) return;
    const DynAstStruct *st = &a->structs[idx];
    uint32_t sym_id = st->template_of ? st->template_of - 1 : idx;
    const char *kind = a->structs[sym_id].is_union ? "union" : "struct";
    if (query_type_symbol_matches(s, a, kind, sym_id, symbol_filter)) {
      if (*comma) fputc(',', out);
      *comma = true;
      fprintf(out, "{\"symbol_id\":\"%s:%u\",\"type_id\":%u,\"context\":\"%s\",", kind, sym_id, t, context);
      query_location(out, loc, s, at);
      fputc('}', out);
    }
    if (st->template_of) {
      for (uint32_t i = 0; i < st->type_param_count && i < DYN_MAX_TYPE_PARAMS; ++i)
        query_emit_type_refs(out, loc, s, a, st->type_args[i], context, at, symbol_filter, file_filter, comma, depth + 1);
    }
    return;
  }
  if (t >= DYN_TYPE_ENUM_BASE && t < DYN_TYPE_POINTER_BASE) {
    uint32_t idx = t - DYN_TYPE_ENUM_BASE;
    if (idx >= a->enum_count) return;
    const DynAstEnum *en = &a->enums[idx];
    if (en->is_fallible) {
      query_emit_type_refs(out, loc, s, a, en->ok_type, context, at, symbol_filter, file_filter, comma, depth + 1);
      query_emit_type_refs(out, loc, s, a, en->err_type, context, at, symbol_filter, file_filter, comma, depth + 1);
      return;
    }
    if (en->is_error_union) {
      for (uint32_t i = 0; i < en->variant_count; ++i)
        query_emit_type_refs(out, loc, s, a, a->variants[en->variant_start + i].payload_type, context, at, symbol_filter, file_filter, comma, depth + 1);
      return;
    }
    uint32_t sym_id = en->template_of ? en->template_of - 1 : idx;
    if (query_type_symbol_matches(s, a, "enum", sym_id, symbol_filter)) {
      if (*comma) fputc(',', out);
      *comma = true;
      fprintf(out, "{\"symbol_id\":\"enum:%u\",\"type_id\":%u,\"context\":\"%s\",", sym_id, t, context);
      query_location(out, loc, s, at);
      fputc('}', out);
    }
    if (en->template_of) {
      for (uint32_t i = 0; i < en->type_param_count && i < DYN_MAX_TYPE_PARAMS; ++i)
        query_emit_type_refs(out, loc, s, a, en->type_args[i], context, at, symbol_filter, file_filter, comma, depth + 1);
    }
    return;
  }
}

static uint64_t query_cache_key(const DynSources *sources, const char *main_path,
                                const DynOptions *options, uint64_t src_fp) {
  uint64_t h = UINT64_C(0x5155455259303101); /* "QUERY01" */
  h = dyn_hash_u64(h, src_fp);
  h = dyn_hash_u64(h, options ? options->compiler_hash : 0);
  if (main_path) h = dyn_hash_bytes(h, main_path, strlen(main_path));
  const char *target = (options && options->target) ? options->target : DYN_HOST_TARGET;
  h = dyn_hash_bytes(h, target, strlen(target));
  for (size_t i = 0; i < sources->count; ++i) {
    if (sources->items[i].path)
      h = dyn_hash_bytes(h, sources->items[i].path, strlen(sources->items[i].path));
    h = dyn_hash_u64(h, (uint64_t)sources->items[i].length);
  }
  const char *sf = (options && options->query_symbol) ? options->query_symbol : "";
  const char *cf = (options && options->query_callers) ? options->query_callers : "";
  const char *ff = (options && options->query_file) ? options->query_file : "";
  h = dyn_hash_bytes(h, sf, strlen(sf) + 1);
  h = dyn_hash_bytes(h, cf, strlen(cf) + 1);
  h = dyn_hash_bytes(h, ff, strlen(ff) + 1);
  h = dyn_hash_u64(h, (options && options->query_body) ? 1u : 0u);
  return h ? h : 1;
}

static bool query_cache_path(uint64_t key, char *out_path, size_t cap) {
  char root[4096];
  if (!dyn_cache_dir_resolve(root, sizeof(root))) return false;
  char dir[4200];
  int n = snprintf(dir, sizeof(dir), "%s/index", root);
  if (n <= 0 || (size_t)n >= sizeof(dir) || !dyn_cache_dir_mkdirs(dir)) return false;
  n = snprintf(out_path, cap, "%s/%016llx.json", dir, (unsigned long long)key);
  return n > 0 && (size_t)n < cap;
}

static bool query_stream_file(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) return false;
  char buf[16384];
  size_t n;
  bool ok = true;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
    if (fwrite(buf, 1, n, stdout) != n) { ok = false; break; }
  }
  if (ferror(f)) ok = false;
  fclose(f);
  if (ok && (fflush(stdout) || ferror(stdout))) ok = false;
  return ok;
}

int dyn_query_sources(const DynSources *sources, const char *main_path, const DynOptions *options) {
  const char *sym_filter = options ? options->query_symbol : NULL;
  const char *callers_filter = options ? options->query_callers : NULL;
  const char *file_filter = options ? options->query_file : NULL;
  bool include_body = options ? options->query_body : false;
  bool use_cache = !options || !options->no_cache;

  uint64_t src_fp = dyn_interface_source_hash(sources);
  char cache_file[4400] = "";
  bool have_cache_path = false;
  if (use_cache) {
    uint64_t ckey = query_cache_key(sources, main_path, options, src_fp);
    have_cache_path = query_cache_path(ckey, cache_file, sizeof(cache_file));
    if (have_cache_path && access(cache_file, R_OK) == 0 && query_stream_file(cache_file))
      return 0;
  }

  DynSource merged = {0}; DynAstProgram a = {0};
  if (dyn_sources_merge(sources, main_path, &merged)) return 2;
  DynAnalysisResult analyzed = dyn_analyze(&merged, &a, (DynAnalysisOptions){.main_path = main_path});
  if (analyzed.errors) { dyn_ast_program_free(&a); dyn_source_free(&merged); return 1; }

  /* When --callers <fn> is given, collect matching callee function IDs and their caller IDs. */
  bool *caller_keep_fn = NULL;
  if (callers_filter && *callers_filter && a.function_count) {
    caller_keep_fn = calloc(a.function_count, sizeof(bool));
    if (!caller_keep_fn) {
      dyn_ast_program_free(&a);
      dyn_source_free(&merged);
      return 2;
    }
    for (size_t i = 0; i < a.function_count; ++i)
      if (query_name_equals(&merged, a.functions[i].name, callers_filter)) caller_keep_fn[i] = true;
    for (size_t i = 0; i < a.expression_count; ++i) {
      DynAstExpr *e = &a.expressions[i];
      if (e->kind == DYN_EXPR_CALL && e->integer < a.function_count &&
          query_name_equals(&merged, a.functions[e->integer].name, callers_filter)) {
        int owner = query_owner(&a, e->span);
        if (owner >= 0 && (size_t)owner < a.function_count) caller_keep_fn[owner] = true;
      }
    }
  }

  DynLocationIndex locations = {0};
  (void)dyn_location_build(&locations, &merged);

  /* Render into cache temp file when caching is enabled, else directly to stdout. */
  FILE *out = stdout;
  char tmp_cache[4432] = "";
  bool writing_cache = false;
  if (have_cache_path) {
    int n = snprintf(tmp_cache, sizeof(tmp_cache), "%s.tmp.XXXXXX", cache_file);
    if (n > 0 && (size_t)n < sizeof(tmp_cache)) {
      int fd = mkstemp(tmp_cache);
      if (fd >= 0) {
        FILE *cf = fdopen(fd, "wb");
        if (cf) {
          out = cf;
          writing_cache = true;
        } else {
          close(fd);
          unlink(tmp_cache);
        }
      }
    }
  }

  fputs("{\"schema_version\":1,\"analysis\":\"semantic\",\"frontend\":\"" DYN_FRONTEND_STAMP "\",\"target\":", out);
  query_text(out, dyn_context_target(&merged.context)->name);
  fprintf(out, ",\"source_fingerprint\":\"%016llx\",\"limitations\":["
    "\"indirect calls and foreign effects remain unknown\","
    "\"source comments are documented contracts, not proofs\","
    "\"symbol and type IDs belong to this snapshot\"],\"sources\":[",
    (unsigned long long)src_fp);
  bool comma = false;
  for (size_t i = 0; i < sources->count; ++i) {
    if (!query_path_matches(sources->items[i].path, file_filter)) continue;
    if (comma) fputc(',', out);
    comma = true;
    query_text(out, sources->items[i].path);
  }
  fputs("],\"dependencies\":[", out); comma = false;
  for (size_t i = 0; i < sources->count; ++i) {
    if (!query_path_matches(sources->items[i].path, file_filter)) continue;
    for (size_t j = 0; j < sources->items[i].dependency_count; ++j) {
      size_t target = sources->items[i].dependency_sources[j];
      if (target >= sources->count) continue;
      if (comma) { fputc(',', out); } comma = true;
      fputs("{\"source\":", out); query_text(out, sources->items[i].path);
      fputs(",\"dependency\":", out); query_text(out, sources->items[target].path); fputc('}', out);
    }
  }
  fputs("],\"symbols\":[", out); comma = false;
#define QUERY_SYMBOL(kind, id, name_span, full_span, typ, pub) do { \
    if (query_span_file_matches(&merged, (name_span), file_filter) && \
        query_name_equals(&merged, (name_span), sym_filter)) { \
      if (comma) { fputc(',', out); } comma = true; \
      query_symbol(out, &locations, &merged, &a, (kind), (id), (name_span), (full_span), (typ), (pub), include_body); \
    } \
  } while (0)
  for (size_t i = 0; i < a.function_count; ++i) {
    if (caller_keep_fn && !caller_keep_fn[i]) continue;
    QUERY_SYMBOL("function", i, a.functions[i].name, a.functions[i].span, a.functions[i].return_type, a.functions[i].is_public);
  }
  if (!callers_filter) {
    for (size_t i = 0; i < a.global_count; ++i)
      QUERY_SYMBOL("global", i, a.globals[i].name, a.globals[i].name, a.globals[i].type, a.globals[i].is_public);
    for (size_t i = 0; i < a.local_count; ++i)
      QUERY_SYMBOL("local", i, a.locals[i].name, a.locals[i].name, a.locals[i].type, false);
    for (size_t i = 0; i < a.struct_count; ++i)
      if (!a.structs[i].template_of)
        QUERY_SYMBOL(a.structs[i].is_union ? "union" : "struct", i, a.structs[i].name, a.structs[i].span, DYN_TYPE_STRUCT_BASE + (DynType)i, a.structs[i].is_public);
    for (size_t i = 0; i < a.enum_count; ++i)
      if (!a.enums[i].template_of && !a.enums[i].is_fallible && !a.enums[i].is_error_union)
        QUERY_SYMBOL("enum", i, a.enums[i].name, a.enums[i].span, DYN_TYPE_ENUM_BASE + (DynType)i, a.enums[i].is_public);
    for (size_t i = 0; i < a.alias_count; ++i)
      QUERY_SYMBOL("alias", i, a.aliases[i].name, a.aliases[i].name, a.aliases[i].target, a.aliases[i].is_public);
  }
#undef QUERY_SYMBOL

  fputs("],\"parameters\":[", out); comma = false;
  for (size_t i = 0; i < a.function_count; ++i) {
    if (caller_keep_fn && !caller_keep_fn[i]) continue;
    if (!query_span_file_matches(&merged, a.functions[i].name, file_filter)) continue;
    if (sym_filter && !query_name_equals(&merged, a.functions[i].name, sym_filter)) continue;
    for (uint32_t j = 0; j < a.functions[i].param_count; ++j) {
      DynAstParam *p = &a.params[a.functions[i].param_start + j];
      if (comma) { fputc(',', out); } comma = true;
      fprintf(out, "{\"function_id\":\"function:%zu\",\"position\":%u,\"type_id\":%u,\"name\":", i, j, p->type);
      query_name(out, &merged, p->name); fputc('}', out);
    }
  }
  fputs("],\"fields\":[", out); comma = false;
  if (!callers_filter) {
    for (size_t i = 0; i < a.struct_count; ++i) {
      if (!query_span_file_matches(&merged, a.structs[i].name, file_filter)) continue;
      if (sym_filter && !query_name_equals(&merged, a.structs[i].name, sym_filter)) continue;
      for (uint32_t j = 0; j < a.structs[i].field_count; ++j) {
        DynAstField *f = &a.fields[a.structs[i].field_start + j];
        if (comma) { fputc(',', out); } comma = true;
        fprintf(out, "{\"owner_type\":%zu,\"position\":%u,\"type_id\":%u,\"name\":", DYN_TYPE_STRUCT_BASE + i, j, f->type);
        query_name(out, &merged, f->name); fputc('}', out);
      }
    }
  }
  fputs("],\"references\":[", out); comma = false;
  if (!callers_filter) {
    for (size_t i = 0; i < a.expression_count; ++i) {
      DynAstExpr *e = &a.expressions[i]; const char *kind = NULL;
      DynSpan target_name = {0};
      if (e->kind == DYN_EXPR_NAME && e->integer < a.local_count) {
        kind = "local"; target_name = a.locals[e->integer].name;
      } else if (e->kind == DYN_EXPR_GLOBAL && e->integer < a.global_count) {
        kind = "global"; target_name = a.globals[e->integer].name;
      } else if ((e->kind == DYN_EXPR_FUNCTION || e->kind == DYN_EXPR_CALL) && e->integer < a.function_count) {
        kind = "function"; target_name = a.functions[e->integer].name;
      }
      if (!kind || e->type == DYN_TYPE_INFER || e->type == DYN_TYPE_ERROR) continue;
      if (!query_span_file_matches(&merged, e->span, file_filter)) continue;
      if (sym_filter && !query_name_equals(&merged, target_name, sym_filter)) continue;
      if (comma) { fputc(',', out); } comma = true;
      fprintf(out, "{\"symbol_id\":\"%s:%llu\",\"type_id\":%u,", kind, (unsigned long long)e->integer, e->type);
      query_location(out, &locations, &merged, e->span); fputc('}', out);
    }
  }
  fputs("],\"type_references\":[", out); comma = false;
  if (!callers_filter) {
    for (size_t i = 0; i < a.function_count; ++i) {
      query_emit_type_refs(out, &locations, &merged, &a, a.functions[i].return_type, "return", a.functions[i].name, sym_filter, file_filter, &comma, 0);
      for (uint32_t j = 0; j < a.functions[i].param_count; ++j) {
        DynAstParam *p = &a.params[a.functions[i].param_start + j];
        query_emit_type_refs(out, &locations, &merged, &a, p->type, "param", p->name, sym_filter, file_filter, &comma, 0);
      }
    }
    for (size_t i = 0; i < a.struct_count; ++i) {
      if (a.structs[i].template_of) continue;
      for (uint32_t j = 0; j < a.structs[i].field_count; ++j) {
        DynAstField *f = &a.fields[a.structs[i].field_start + j];
        query_emit_type_refs(out, &locations, &merged, &a, f->type, "field", f->name, sym_filter, file_filter, &comma, 0);
      }
    }
    for (size_t i = 0; i < a.global_count; ++i)
      query_emit_type_refs(out, &locations, &merged, &a, a.globals[i].type, "global", a.globals[i].name, sym_filter, file_filter, &comma, 0);
  }
  fputs("],\"calls\":[", out); comma = false;
  for (size_t i = 0; i < a.expression_count; ++i) {
    DynAstExpr *e = &a.expressions[i];
    if (e->kind != DYN_EXPR_CALL && e->kind != DYN_EXPR_INDIRECT_CALL) continue;
    if (!query_span_file_matches(&merged, e->span, file_filter)) continue;
    int owner = query_owner(&a, e->span);
    if (callers_filter) {
      if (e->kind != DYN_EXPR_CALL || e->integer >= a.function_count ||
          !query_name_equals(&merged, a.functions[e->integer].name, callers_filter))
        continue;
    } else if (sym_filter) {
      bool callee_ok = e->kind == DYN_EXPR_CALL && e->integer < a.function_count &&
                       query_name_equals(&merged, a.functions[e->integer].name, sym_filter);
      bool caller_ok = owner >= 0 && (size_t)owner < a.function_count &&
                       query_name_equals(&merged, a.functions[owner].name, sym_filter);
      if (!callee_ok && !caller_ok) continue;
    }
    if (comma) { fputc(',', out); } comma = true;
    fputs("{\"caller_id\":", out); if (owner < 0) fputs("null", out); else fprintf(out, "\"function:%d\"", owner);
    fputs(",\"callee_id\":", out);
    if (e->kind == DYN_EXPR_CALL) fprintf(out, "\"function:%llu\"", (unsigned long long)e->integer); else fputs("null", out);
    fprintf(out, ",\"kind\":\"%s\",\"effects\":\"%s\",",
      e->kind == DYN_EXPR_CALL ? "direct" : "indirect",
      e->kind == DYN_EXPR_CALL && e->integer < a.function_count && !a.functions[e->integer].foreign ? "inspect-callee" : "unknown");
    query_location(out, &locations, &merged, e->span); fputc('}', out);
  }
  fputs("],\"types\":[", out); comma = false;
  const size_t counts[] = {DYN_TYPE_REGION + 1, a.struct_count, a.enum_count, a.pointer_count, a.array_count, a.slice_count, a.fn_type_count};
  const DynType bases[] = {0, DYN_TYPE_STRUCT_BASE, DYN_TYPE_ENUM_BASE, DYN_TYPE_POINTER_BASE, DYN_TYPE_ARRAY_BASE, DYN_TYPE_SLICE_BASE, DYN_TYPE_FN_BASE};
  for (size_t group = 0; group < 7; ++group) for (size_t i = 0; i < counts[group]; ++i) {
    DynType type = bases[group] + (DynType)i; char name[1024];
    dyn_type_format(&a, type, &merged, name, sizeof(name));
    if (sym_filter && !strstr(name, sym_filter)) continue;
    if (comma) { fputc(',', out); } comma = true;
    fprintf(out, "{\"id\":%u,\"name\":", type); query_text(out, name); fputc('}', out);
  }
  fputs("]}\n", out);

  int rc = 0;
  if (writing_cache) {
    bool write_ok = fflush(out) == 0 && !ferror(out);
    if (fclose(out) != 0) write_ok = false;
    if (write_ok && rename(tmp_cache, cache_file) == 0) {
      if (!query_stream_file(cache_file)) rc = 2;
    } else {
      unlink(tmp_cache);
      rc = 2;
    }
  } else {
    rc = fflush(stdout) || ferror(stdout) ? 2 : 0;
  }

  free(caller_keep_fn);
  dyn_location_free(&locations);
  dyn_ast_program_free(&a); dyn_source_free(&merged);
  return rc;
}
