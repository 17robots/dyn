#include "dyn.h"
#include "frontend.h"
#include <stdlib.h>
#include <string.h>

DynCheckResult dyn_check_sources(const DynSources *sources,
                                 const char *main_path, bool require_main) {
  DynSource merged = {0};
  if (dyn_sources_merge(sources, main_path, &merged))
    return (DynCheckResult){.errors = 1};
  DynAstProgram ast = {0};
  DynAnalysisResult result =
      dyn_analyze(&merged, &ast,
                  (DynAnalysisOptions){.main_path = main_path,
                                       .require_main = require_main,
                                       .lazy_library = true,
                                       .skip_lowering = true});
  dyn_ast_program_free(&ast);
  dyn_source_free(&merged);
  return (DynCheckResult){result.has_main, result.main_valid, result.errors};
}

#if defined(__SANITIZE_ADDRESS__)
#define DYN_CHECK_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define DYN_CHECK_SANITIZED 1
#endif
#endif
#ifndef DYN_CHECK_SANITIZED
#define DYN_CHECK_SANITIZED 0
#endif

DynCheckResult dyn_check_sources_owned(DynSources *sources,
                                       const char *main_path, bool require_main) {
  DynSource merged = {0};
  if (dyn_sources_merge_owned(sources, main_path, &merged))
    return (DynCheckResult){.errors = 1};
  dyn_sources_free(sources);
  DynAstProgram ast = {0};
  DynAnalysisResult result =
      dyn_analyze(&merged, &ast,
                  (DynAnalysisOptions){.main_path = main_path,
                                       .require_main = require_main,
                                       .lazy_library = true,
                                       .skip_lowering = true,
                                       .owned_syntax = &merged});
#if DYN_CHECK_SANITIZED
  dyn_ast_program_free(&ast);
  dyn_source_free(&merged);
#else
  if (result.errors || merged.context.fix_pass) {
    dyn_ast_program_free(&ast);
    dyn_source_free(&merged);
  }
#endif
  return (DynCheckResult){result.has_main, result.main_valid, result.errors};
}

static void vet_ignore(const char *severity, const char *path, unsigned line, unsigned column,
                       unsigned end_line, unsigned end_column, const char *message, void *data) {
  (void)severity, (void)path, (void)line, (void)column, (void)end_line, (void)end_column,
      (void)message, (void)data;
}
/* Checks the module on one more target with every diagnostic silenced, so
   that target can mark the collected casts it still needs. A target the
   module does not load on cannot build it, so it has no say. */
static void vet_confirm(const DynContext *base, const DynTarget *target, const char *input,
                        const char *main_path) {
  DynContext context = *base;
  context.target = target;
  context.diagnostic = vet_ignore;
  context.diagnostic_data = NULL;
  context.json_diagnostics = false;
  context.vet_findings = NULL;
  context.timings = false;
  context.fix_pass = false;
  DynSources loaded, project = {0};
  if (dyn_sources_load_quiet(&context, input, &loaded)) return;
  int failed = dyn_module_load_project(input, &loaded, &project);
  dyn_sources_free(&loaded);
  if (failed) {
    dyn_sources_free(&project);
    return;
  }
  DynSource merged = {0};
  if (!dyn_sources_merge(&project, main_path, &merged)) {
    DynAstProgram ast = {0};
    dyn_analyze(&merged, &ast, (DynAnalysisOptions){.main_path = main_path, .lazy_library = true, .skip_lowering = true});
    dyn_ast_program_free(&ast);
  }
  dyn_source_free(&merged);
  dyn_sources_free(&project);
}
/* Targets that #target cannot tell apart (a board layout such as the
   NUCLEO-H753ZI) check identically, so one of them is enough. */
static bool vet_same_target(const DynTarget *a, const DynTarget *b) {
  static const char *const keys[] = {"arch", "kernel", "os", "abi", "libc", "endian", "pointer_bits"};
  for (size_t i = 0; i < sizeof(keys) / sizeof(*keys); ++i)
    if (strcmp(dyn_target_property(a, keys[i]), dyn_target_property(b, keys[i]))) return false;
  return true;
}
static bool vet_target_seen(const DynTarget *target, const DynTarget *own, size_t index) {
  if (vet_same_target(target, own)) return true;
  for (size_t i = 0; i < index; ++i)
    if (vet_same_target(target, dyn_target_at(i))) return true;
  return false;
}
DynCheckResult dyn_vet_sources(const DynSources *sources, const char *main_path,
                               const char *input) {
  DynSource merged = {0};
  if (!sources->count || dyn_sources_merge(sources, main_path, &merged))
    return (DynCheckResult){.errors = 1};
  DynVetCasts *casts = merged.context.vet_casts;
  DynAstProgram ast = {0};
  DynAnalysisResult result =
      dyn_analyze(&merged, &ast, (DynAnalysisOptions){.main_path = main_path, .lazy_library = true, .skip_lowering = true});
  dyn_ast_program_free(&ast);
  if (casts && !result.errors) {
    casts->confirm = true;
    DynFixSink saved_sink = NULL;
    void *saved_data = NULL;
    dyn_diagnostic_fix_sink_get(&saved_sink, &saved_data);
    dyn_diagnostic_fix_sink(NULL, NULL);
    const DynTarget *own = dyn_context_target(&merged.context), *target;
    for (size_t i = 0; casts->count && (target = dyn_target_at(i)); ++i) {
      if (vet_target_seen(target, own, i)) continue;
      vet_confirm(&sources->items[0].context, target, input, main_path);
      size_t kept = 0;
      for (size_t j = 0; j < casts->count; ++j) {
        if (!casts->items[j].needed) { casts->items[kept++] = casts->items[j]; continue; }
        /* Diagnostics come from the first pass's merged source. */
        free(casts->items[j].path);
      }
      casts->count = kept;
    }
    dyn_diagnostic_fix_sink(saved_sink, saved_data);
    casts->confirm = false;
    for (size_t i = 0; i < casts->count; ++i) {
      if (casts->items[i].inner_end > casts->items[i].inner_start &&
          casts->items[i].inner_end <= merged.length) {
        size_t ilen;
        const char *written = dyn_source_written(&merged, casts->items[i].inner_start,
                                                 casts->items[i].inner_end, &ilen);
        if (ilen < 128) {
          char inner[128];
          memcpy(inner, written, ilen);
          inner[ilen] = '\0';
          dyn_diagnostic_fix(&merged, casts->items[i].start, casts->items[i].start,
                             casts->items[i].end, inner, true);
        }
      }
      dyn_diagnostic_source("warning", &merged, casts->items[i].start, casts->items[i].end,
                            "cast is implicit here");
      if (merged.context.vet_findings) ++*merged.context.vet_findings;
    }
  }
  if (casts) {
    if (casts->failed) ++result.errors;
    for (size_t i = 0; i < casts->count; ++i) free(casts->items[i].path);
    free(casts->items);
    *casts = (DynVetCasts){0};
  }
  dyn_source_free(&merged);
  return (DynCheckResult){result.has_main, result.main_valid, result.errors};
}
