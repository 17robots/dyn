#ifndef DYN_H
#define DYN_H

#define DYN_FRONTEND_VERSION "12"
#define DYN_FRONTEND_STAMP "dyn-c-frontend-" DYN_FRONTEND_VERSION
/* The main file dyn test, bench and fuzz generate in the module directory.
   Its functions are left out of debug stack traces. */
#define DYN_HARNESS_FILE "__dyn_harness.dyn"
/* The environment variable that numbers the function a harness runs. */
#define DYN_HARNESS_INDEX "DYN_HARNESS_INDEX"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "host.h"
#include "dyn_symbols.h"

/* Single honest target seam. Keep target-specific policy out of CLI/backend. */
typedef struct {
  const char *name, *triple, *dynamic_linker, *arch, *kernel, *abi, *libc, *endian, *pointer_bits;
  bool executable_link;
  /* --no-float builds use a copy with this set: #target(float: none). */
  bool no_float;
  /* A board with privilege = "supervisor" uses a copy with this set:
     #target(privilege: supervisor). */
  bool supervisor;
  /* --race builds use a copy with this set: #target(race: yes). */
  bool race;
} DynTarget;
/* The Android API level Dyn's Android output declares in its
   .note.android.ident: 21 (Android 5.0), the first with 64-bit ABIs. */
#define DYN_ANDROID_API 21

unsigned dyn_target_pointer_bytes(const DynTarget *target);
const DynTarget *dyn_target_find(const char *name);
/* The supported targets in table order; NULL past the end. */
const DynTarget *dyn_target_at(size_t index);
const char *dyn_target_property(const DynTarget *target, const char *key);
typedef struct DynSyntaxCacheEntry DynSyntaxCacheEntry;
/* Zero limits select the defaults, sized so a whole project's sources stay
   cached between edits: least-recently-used eviction of a project larger
   than the cache would miss on every file. */
enum { DYN_SYNTAX_CACHE_ENTRIES = 4096, DYN_SYNTAX_CACHE_BYTES = 128 * 1024 * 1024 };
typedef struct {
  DynSyntaxCacheEntry *entries, *tail;
  DynSyntaxCacheEntry **buckets;
  size_t bucket_capacity;
  size_t count, bytes; /* bytes includes an estimated syntax-tree charge. */
  uint64_t hits, misses;
  size_t entry_limit, byte_limit;
} DynSyntaxCache;
void dyn_syntax_cache_clear(DynSyntaxCache *);

typedef void (*DynDiagnosticSink)(const char *, const char *, unsigned, unsigned, unsigned, unsigned, const char *, void *);
/* Borrowed cooperative frontend budget. A stopped analysis must not enter a
   semantic cache. Units cover input bytes and traversal checkpoints, not wall
   time. Deadlines use process CPU time; blocking filesystem I/O is not preempted. */
typedef enum { DYN_WORK_RUNNING, DYN_WORK_LIMIT, DYN_WORK_CANCELLED } DynWorkStatus;
typedef struct {
  uint64_t remaining, until_poll;
  clock_t deadline;
  bool (*cancelled)(void *);
  void *data;
  DynWorkStatus status;
  bool reported;
} DynWork;
typedef struct {
  bool native_cpu, remarks, fp_contract;
  /* Debug builds with --check-overflow: + - * << and negation in the
     program's own modules panic on overflow instead of wrapping. */
  bool check_overflow;
  /* --check-memory: enables hardened arena diagnostics (PROT_NONE, poison, thread affinity). */
  bool check_memory;
  bool region_stats;
  /* --race: instruments shared memory reads/writes for dynamic data-race detection. */
  bool race;
  /* dyn fuzz: instrument user branches with AFL-style edge coverage hits. */
  bool fuzz_cov;
  /* --no-float: the program and the library code it reaches use no float
     type, and generated code uses no FP or SIMD registers. */
  bool no_float;
  unsigned level; /* Zero preserves the default O2 release policy. */
  /* Bare metal: the --board file or the target's built-in board (board.h),
     with --runtime applied. NULL on hosted targets. */
  const struct DynBoardTag *board;
  const char *linker_script; /* --linker-script: link with ld.lld -T instead. */
  const char *sample_profile;
  uint64_t profile_hash; /* Computed once per command, shared by module workers. */
  /* --profile-generate: the program counts how often each branch arm, loop
     body, case arm and function runs, and writes the counts to this file
     when main returns (src/native_opt.c, runtime/support/profile.dyn). */
  const char *profile_generate;
  /* --profile-use: counts an instrumented build of the same program wrote;
     they steer inlining and block layout. */
  const char *profile_use;
  uint64_t profile_use_hash;
  char *cpu, *features; /* Command-owned LLVM strings; contexts borrow these. */
  /* Symbols the explicit --link objects reference: Dyn functions with one
     of these symbols are kept and global. Command-owned. */
  char **linked_symbols;
  size_t linked_symbol_count;
} DynOptimization;
/* `dyn vet` reports a cast as implicit only when every target agrees: a
   type alias such as c.long can make a cast redundant on one target only.
   The first pass collects candidates; confirm passes on the other targets
   mark the ones a target still needs. Keys are file paths and file offsets. */
typedef struct {
  char *path;
  size_t at, start, end;
  size_t inner_start, inner_end;
  bool needed;
} DynVetCast;
typedef struct {
  DynVetCast *items;
  size_t count, capacity;
  bool confirm, failed;
} DynVetCasts;
/* Copyable compilation policy. Target is immutable; diagnostic storage is
   borrowed for the duration of analysis. No process-global compiler state. */
typedef struct {
  const DynTarget *target;
  const DynOptimization *optimization;
  bool runtime_support; /* Internal freestanding support-object compilation. */
  DynDiagnosticSink diagnostic;
  void *diagnostic_data;
  bool json_diagnostics, vet, vet_raw;
  /* `dyn vet`: run the vet checks, counting findings when vet_findings is set. */
  unsigned *vet_findings;
  DynVetCasts *vet_casts; /* Borrowed; NULL reports casts directly. */
  bool timings;
  DynWork *work; /* Borrowed, never owned by a source or cached snapshot. */
  DynSyntaxCache *syntax_cache; /* Optional owner-scoped immutable source trees. */
  /* When true, syntax_cache serves hits without evicting or overwriting entries
     (used by speculative completion probes with patched source text). */
  bool syntax_cache_readonly;
  /* Batch commands: a handwritten-parser syntax error ends source loading.
     Editors keep partial trees for recovery. */
  bool strict_syntax;
  /* When true (e.g. `dyn test`, `dyn bench`, `dyn fuzz`), include `*_test.dyn` files. */
  bool include_tests;
  /* `dyn fix`: also report the rewrites that keep one spelling, such as
     Enum.Variant where .Variant is enough. check never reports them. */
  bool fix_pass;
  /* Disk cache controls (propagated from DynOptions for per-module / per-fn caches). */
  bool no_cache;
  bool strip; /* Strip symbol tables and debug info from linked output. */
  bool lazy_library; /* True only for full executable builds that prune unreachable library fns. */
  bool skip_checkers; /* True when compiling a *_checker.dyn itself to avoid recursion. */
  bool include_checkers; /* True for `dyn fmt` directory formatting. */
  bool is_lsp; /* True when running inside `dyn lsp` (gates untrusted local checker execution). */
  uint64_t compiler_hash;
} DynContext;
static inline bool dyn_work_step(const DynContext *context, uint64_t units) {
  DynWork *w = context ? context->work : NULL;
  if (!w) return true;
  if (w->status) return false;
  if (units > w->remaining) { w->status = DYN_WORK_LIMIT; return false; }
  w->remaining -= units;
  if (units < w->until_poll) { w->until_poll -= units; return true; }
  w->until_poll = 1024;
  if (w->cancelled && w->cancelled(w->data)) w->status = DYN_WORK_CANCELLED;
  else if (w->deadline && clock() >= w->deadline) w->status = DYN_WORK_LIMIT;
  return !w->status;
}
static inline const DynTarget *dyn_context_target(const DynContext *context) {
  return context && context->target ? context->target : dyn_target_find(DYN_HOST_TARGET);
}
typedef struct {
  const char *command, *input, *output, *target, *filter, *budget_path;
  uint64_t iterations, seed;
  bool has_seed;
  DynOptimization optimization;
  bool vet_raw, vet_caps, strict, release, debug_info, debug_info_set, no_check_overflow, quiet, verbose, runtime_support, emit_object, emit_asm, emit_ir, emit_c, emit_header, no_link, shared, no_pie, strip, timings, no_cache;
  bool native_backend; /* Resolved for this command; part of the build cache key. */
  bool format_check, format_diff, fix_dry_run, fix_vet, docs_json, json_diagnostics;
  bool watch, update_snapshots, recursive, nocapture, test_cached;
  const char *docs_search, *query_symbol, *query_callers, *query_file;
  bool query_body;
  /* `dyn fix`: a pass that reports nothing and hands fixes to the sink. */
  bool fix_pass;
  bool guide_brief;
  unsigned jobs;
  uint64_t max_work;
  uint64_t compiler_hash; /* Command-scoped cache identity, inherited by workers. */
  uint64_t build_cache_key, codegen_cache_key; /* Reused across hit/restore/store in one command. */
  /* dyn run X -- a b: arguments after -- go to the program. */
  char **run_arguments;
  size_t run_argument_count;
  const char *link_inputs[64];
  size_t link_input_count;
  /* --overlay <target>=<file> (repeatable) and --overlay-dir <dir>: zero-checkout overlays. */
  const char *overlays[64];
  size_t overlay_count;
  const char *overlay_dir;
  bool target_set; /* --target was given. */
  /* check and fix: --targets a,b,... runs once per named target, and
     --all-targets once per supported target. */
  const char *targets;
  bool all_targets;
  /* --board FILE.dcf, --runtime dyn|none, --linker-script FILE. */
  const char *board_path, *runtime_mode, *linker_script;
  size_t explicit_link_input_count; /* --link inputs; #link discoveries follow them. */
} DynOptions;
typedef struct {
  char *name;
  size_t name_len;
  uint32_t module_id;
} DynModuleAlias;
typedef struct {
  char *dir;
  char *symbol_path;
  uint64_t owner_hash;
  bool is_root;
  DynModuleAlias *aliases;
  size_t alias_count;
} DynModuleInfo;
typedef struct {
  DynModuleInfo *modules;
  size_t count;
} DynModuleTable;
#define DYN_MODULE_PRELUDE (UINT32_MAX - 1u)
typedef struct {
  char *path;
  size_t start, end;
  uint32_t module_id;
  bool no_race_check;
  bool raw;
} DynSourceMap;
typedef struct {
  char *path, *text;
  size_t length;
  uint32_t module_id;
  DynContext context;
  /* Owned immutable source revision and its tree. Editor revisions may hold recovered syntax errors; batch commands never keep one with errors. */
  struct ExpSnapshot *compact;
  /* Merged sources own one snapshot per input instead, each covering its partition of text; syntax_part_count counts them. */
  struct ExpSnapshot **compact_parts;
  bool compact_reflection;
  /* Batch-only certificate for this validated, immutable text revision. */
  bool compact_only;
  bool compact_validated; /* Compact-first syntax/depth certificate, exact revision. */
  uint32_t compact_root_start, compact_root_end;
  size_t syntax_part_count;
  bool syntax_too_deep;
  /* Set when the handwritten parser rejects this revision; static strings. */
  const char *syntax_error, *syntax_expected;
  uint32_t syntax_error_offset;
  bool needs_reflection; /* Synthetic interface dependency on the compiler ABI.*/
  bool no_race_check; /* File-level #no_race_check directive. */
  bool raw; /* File-level #raw directive (enables raw pointers/casts/FFI/#asm). */
  DynSourceMap *maps;
  size_t map_count;
  DynModuleTable modules;
  /* First source of each module owns its transitive dependencies, captured from resolved imports. Indices refer to the containing project. */
  size_t *dependency_sources;
  size_t dependency_count;
  uint64_t dependency_hash;
  /* dyn_source_target_enabled's answer, recorded by dyn_source_prepare for
     exactly this text buffer, length and target; any other text rescans. */
  const char *target_text;
  size_t target_length;
  const void *target_for;
  int target_state;
} DynSource;

typedef struct {
  DynSource *items;
  size_t count;
  DynModuleTable modules;
} DynSources;
void dyn_module_table_free(DynModuleTable *);
bool dyn_module_table_copy(const DynModuleTable *src, DynModuleTable *dst);
size_t dyn_source_map_index(const DynSource *s, size_t byte);
static inline void dyn_source_scan_file_directives(const char *text, bool *no_race_check, bool *raw) {
  if (!text) return;
  const char *p = text;
  while (*p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    if (p[0] == '/' && p[1] == '/') { while (*p && *p != '\n') ++p; continue; }
    if (p[0] == '/' && p[1] == '*') {
      p += 2;
      while (*p && !(p[0] == '*' && p[1] == '/')) ++p;
      if (*p) p += 2;
      continue;
    }
    if (p[0] == '#' && p[1] == '!') { while (*p && *p != '\n') ++p; continue; }
    if (p[0] == '#' && !strncmp(p, "#file", 5) &&
        !(p[5] == '_' || (p[5] >= 'a' && p[5] <= 'z') || (p[5] >= 'A' && p[5] <= 'Z') || (p[5] >= '0' && p[5] <= '9'))) {
      p += 5;
      while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
      if (*p != '(') break;
      ++p;
      int depth = 1;
      while (*p && depth > 0) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
        if (p[0] == '/' && p[1] == '/') { while (*p && *p != '\n') ++p; continue; }
        if (p[0] == '/' && p[1] == '*') {
          p += 2;
          while (*p && !(p[0] == '*' && p[1] == '/')) ++p;
          if (*p) p += 2;
          continue;
        }
        if (*p == '"' || *p == '\'') {
          char q = *p++;
          while (*p && *p != q) { if (*p == '\\' && p[1]) ++p; ++p; }
          if (*p) ++p;
          continue;
        }
        if (*p == '(') { ++depth; ++p; continue; }
        if (*p == ')') { --depth; ++p; continue; }
        if (depth == 1 && ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || *p == '_')) {
          const char *ws = p;
          while ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_') ++p;
          size_t wl = (size_t)(p - ws);
          if (wl == 3 && !memcmp(ws, "raw", 3)) {
            if (raw) *raw = true;
          } else if (wl == 13 && !memcmp(ws, "no_race_check", 13)) {
            if (no_race_check) *no_race_check = true;
          }
          continue;
        }
        ++p;
      }
      continue;
    }
    break;
  }
}
bool dyn_source_span_is_raw(const DynSource *s, size_t start_byte, size_t end_byte);
uint32_t dyn_source_module_at(const DynSource *s, size_t byte);
uint32_t dyn_source_module_alias(const DynSource *s, uint32_t mod_id, const char *name, size_t len);
bool dyn_source_resolve_name(const DynSource *s, size_t start, size_t end,
                             uint32_t *out_mod, const char **out_name, size_t *out_len);
const char *dyn_source_module_symbol_path(const DynSource *s, uint32_t mod_id);

/* Versioned, canonical public module interface. The payload is owned by the value and contains newline-separated declarations; no function bodies. */
typedef struct {
  char *data;
  size_t length;
  uint64_t source_hash, interface_hash;
} DynInterface;
typedef enum {
  DYN_INTERFACE_HIT,
  DYN_INTERFACE_MISS,
  DYN_INTERFACE_ERROR
} DynInterfaceStatus;
uint64_t dyn_interface_source_hash(const DynSources *);
int dyn_interface_build(const DynSources *, DynInterface *);
int dyn_interface_store(const char *, const char *target, const char *compiler_schema, const DynInterface *);
DynInterfaceStatus dyn_interface_load(const char *, const char *target, const char *compiler_schema, uint64_t source_hash, DynInterface *);
void dyn_interface_free(DynInterface *);
int dyn_interface_compose(const DynSources *, size_t owner_first, size_t owner_count, const DynInterface *, size_t interface_count, const char *path, DynSource *);

/* Jobs receive one canonical, contiguous module slice. Large modules are split into chunks (chunk of chunks); the count depends only on the module's source size. Context must be safe for concurrent calls. Values are returned in source order, never completion order. */
typedef int (*DynModuleBuildFn)(const DynSources *, size_t first, size_t count, unsigned chunk, unsigned chunks, void *, uint64_t *);
int dyn_build_plan_run(const DynSources *, unsigned, DynModuleBuildFn, void *, uint64_t **, size_t *);

typedef struct {
  bool has_main, main_valid;
  unsigned errors;
} DynCheckResult;

int dyn_cli_parse(int argc, char **argv, DynOptions *options);
void dyn_cli_help(const char *command);
void dyn_cli_usage_short(void);
void dyn_cli_unknown_option(const char *command, const char *option, const char *const *known, size_t count);
int dyn_completions_command(int argc, char **argv);
int dyn_doctor_command(int argc, char **argv);
int dyn_sources_load(const DynContext *context, const char *directory,
                     DynSources *sources);
/* Same, without reporting errors: callers retry with dyn_sources_load. */
int dyn_sources_load_quiet(const DynContext *context, const char *dir, DynSources *out);
void dyn_sources_free(DynSources *sources);
int dyn_source_target_enabled(const DynSource *source);
void dyn_source_target_record(DynSource *source);
void dyn_sources_single_file(const char *directory, const char *name);
int dyn_sources_merge(const DynSources *sources, const char *module_name, DynSource *merged);
int dyn_sources_merge_owned(DynSources *sources, const char *module_name, DynSource *merged);
bool dyn_source_target_gap(const DynSource *source, size_t byte, char *message, size_t capacity);
/* Whether the module in directory has platform files but none for the target. */
bool dyn_module_target_gap(const DynContext *context, const char *directory, char *name, size_t capacity);
/* The error for such a module: "core/arch/x86_64 is for x86_64 targets
   (x86_64-linux, ...); this build targets riscv64-none". */
bool dyn_module_target_message(const DynContext *context, const char *directory, char *message, size_t capacity);
bool dyn_source_target_message(const DynSource *source, size_t byte, char *message, size_t capacity);
/* The targets a module's platform files serve ("for x86_64 targets (...)"),
   or empty when it has none; returns the length. */
size_t dyn_module_targets(const DynSources *sources, char *out, size_t capacity);
/* A pub member only the module's files for other targets declare:
   "'process.spawn' is for x86_64-linux, ...; this build targets
   aarch64-ios". False when no such file declares it. */
bool dyn_module_member_gap(const DynContext *context, const char *directory, const char *qualifier, const char *member,
                           char *message, size_t capacity);
/* Prepare caches a tree; tree returns an independently owned tree reference.
   Discard syntax before mutating source text. */
bool dyn_source_prepare(DynSource *);
/* Reports syntax errors recorded by dyn_source_prepare, at most
   DYN_SYNTAX_ERROR_LIMIT; false if none. */
#define DYN_SYNTAX_ERROR_LIMIT 20
bool dyn_source_report_syntax(const DynSource *);
/* Message naming the offending token at offset, and that token's end. */
void dyn_syntax_error_message(const char *text, size_t length, uint32_t offset, const char *error, const char *expected, char *message, size_t capacity, uint32_t *token_end);
/* One parser diagnostic at offset in source text, naming the offending token. */
void dyn_report_syntax_error(const DynSource *, uint32_t offset, const char *message, const char *expected);
bool dyn_source_reflection(const DynSource *, bool *);
void dyn_source_discard_syntax(DynSource *);
void dyn_source_free(DynSource *source);
void dyn_source_position(const DynSource *, size_t, const char **, const char **, size_t *, size_t *);
const char *dyn_source_written(const DynSource *, size_t start, size_t end, size_t *length);
void dyn_source_location(const DynSource *source, size_t byte, const char **path, unsigned *line, unsigned *column);
DynCheckResult dyn_check_sources(const DynSources *sources, const char *main_path, bool require_main);
DynCheckResult dyn_check_sources_owned(DynSources *sources, const char *main_path, bool require_main);
/* dyn vet: dyn_check_sources plus the cross-target cast confirmation
   (DynVetCasts); input is the module directory to reload per target. */
DynCheckResult dyn_vet_sources(const DynSources *sources, const char *main_path, const char *input);
int dyn_codegen_main(const DynSource *source, const char *object_path, const char *asm_path, bool release, bool debug_info, bool shared);
/* owner_key is "root" or a rewritten dyn_m<hash> prefix. NULL emits one
   monolithic object. Every object sees the full typed program, but defines
   only symbols owned by owner_key. */
int dyn_codegen_module(const DynSource *source, const char *object_path, const char *asm_path, bool release, bool debug_info, bool shared, const char *owner_key);
/* dyn_codegen_module in two steps: analyze and lower once (owner_key NULL
   keeps every body), then emit any number of owners from the shared result. */
struct DynIrProgram;
/* Which chunk of a split module compiles the functions of one source file. */
static inline unsigned dyn_chunk_of_path(const char *path, unsigned chunks) {
  uint64_t h = UINT64_C(1469598103934665603);
  for (; *path; ++path) h = (h ^ (unsigned char)*path) * UINT64_C(1099511628211);
  return chunks > 1 ? (unsigned)(h % chunks) : 0;
}
/* Native and Wasm emission of the whole program. Returns 0 on success.
   With report false, unsupported programs fail without a diagnostic. */
int dyn_wasm_object(const DynSource *, const struct DynIrProgram *, const char *, bool, bool);
int dyn_wasm_assembly(const DynSource *, const struct DynIrProgram *, const char *, bool, bool);
int dyn_native_object(const DynSource *, const struct DynIrProgram *, const char *path, bool runtime_trace, bool debug_info, bool shared, bool report);
int dyn_codegen_prepare(const DynSource *source, bool shared, const char *owner_key, struct DynIrProgram *ir);
/* Consumes syntax ownership after complete strict compact analysis. */
int dyn_codegen_prepare_owned(DynSource *source, bool shared, const char *owner_key, struct DynIrProgram *ir);
int dyn_codegen_emit(const DynSource *source, const struct DynIrProgram *ir, const char *object_path, const char *asm_path, bool release, bool debug_info, bool shared, const char *owner_key, unsigned chunk, unsigned chunks);
void dyn_codegen_release(struct DynIrProgram *ir);
/* Hash of the generic instances a chunk defines. Instances are emitted with
   their generic, so a new instance rebuilds only that chunk. */
uint64_t dyn_codegen_chunk_instances(const DynSource *source, const struct DynIrProgram *ir, const char *owner_key, unsigned chunk, unsigned chunks);
int dyn_link_executable(const DynContext *context, const char *object_path, const char *output_path, const char *const *link_inputs, size_t link_input_count, bool release, bool no_pie, bool verbose);
int dyn_link_executable_objects(const DynContext *context, const char *const *object_paths, size_t object_count, const char *output_path, const char *const *link_inputs, size_t link_input_count, bool release, bool no_pie, bool verbose);
int dyn_link_shared(const DynContext *context, const char *object_path, const char *output_path, const char *const *link_inputs, size_t link_input_count, bool verbose);
/* Edits (insert, delete, change, swap two neighbors) from a to b; 99 past 63 bytes. */
unsigned dyn_edit_distance(const char *a, const char *b);
char *dyn_path_join(const char *left, const char *right);
char *dyn_path_basename(const char *path);
bool dyn_path_is_directory(const char *path);
typedef struct DynModuleDepCache DynModuleDepCache;
DynModuleDepCache *dyn_module_dep_cache_create(void);
void dyn_module_dep_cache_free(DynModuleDepCache *);
int dyn_module_validate_imports(const char *project_root, const DynSources *root_sources);
int dyn_module_load_project(const char *project_root, const DynSources *root_sources, DynSources *project_sources);
int dyn_module_load_project_overlay(const char *project_root, const DynSources *root_sources, const DynSources *overrides, DynSources *project_sources);
int dyn_module_load_project_overlay_cached(const char *project_root, const DynSources *root_sources, const DynSources *overrides, DynModuleDepCache *dep_cache, DynSources *project_sources);
struct DynScopeIndex;
int dyn_module_rewrite_project(const char *project_root, DynSources *sources);
int dyn_module_rewrite_project_scopes(const char *project_root, DynSources *sources,
                                      struct DynScopeIndex *scopes, const bool *scope_ready,
                                      size_t scope_first, size_t scope_count);
typedef struct {
  const char *dir;
  const char *const *decls;
  size_t decl_count;
  const char *const *aliases;
  const char *const *targets;
  const char *const *import_paths;
  size_t alias_count;
  bool cached_ok; /* All sources in this module are already rewritten. */
  uint64_t abi;
  bool has_abi;
} DynCachedModuleInfo;
int dyn_module_rewrite_project_cached(const char *project_root, DynSources *sources,
                                      struct DynScopeIndex *scopes, const bool *scope_ready,
                                      size_t scope_first, size_t scope_count,
                                      const DynCachedModuleInfo *cached, size_t cached_count);
char *dyn_module_resolve_import(const DynContext *, const char *project_root, const char *current, const char *path);
typedef struct DynImportResolver DynImportResolver;
DynImportResolver *dyn_module_resolver_open(const DynContext *, const char *project_root);
char *dyn_module_resolver_resolve(DynImportResolver *, const char *current, const char *path);
void dyn_module_resolver_close(DynImportResolver *);
/* Owned canonical SDK path, or NULL. Does not read a project manifest. */
char *dyn_module_resolve_sdk(const char *path);
/* When the SDK path (heap/unicode/text) is a module that moved or was
   removed, writes "moved to 'heap/unicode'" or "was removed: use heap/io" and
   returns true. */
bool dyn_module_gone(const char *path, char *message, size_t capacity);
typedef struct DynModuleSuggestions {
  char paths[8][256];
  size_t count;
  bool exact;
} DynModuleSuggestions;
/* Suggest SDK module paths (core/, heap/, std/, vendor/) for an unresolved
   import path or bare module name (such as "std/json", "core/mem", "json",
   or "console"). When member is non-NULL, requires an exact module-name match
   and verifies that the module declares a public symbol named member. */
size_t dyn_sdk_suggest_modules(const char *query, const char *member,
                               DynModuleSuggestions *out);
/* An SDK path, such as "heap/fmt", resolved; sets *oom when allocation fails. */
char *dyn_sdk_resolve(const char *path, bool *oom);
/* A wasm32-browser app's APP.js glue and index.html beside wasm_path (src/browser_glue.c). */
int dyn_browser_glue(const char *module_directory, const char *wasm_path, bool verbose);
/* Whether path starts with an SDK root: core/, heap/, std/ or vendor/. */
bool dyn_sdk_path(const char *path);
/* Whether path is a file of the SDK's core, heap, std or vendor trees. */
bool dyn_path_in_library(const char *path);
/* The import path (core/bytes) of a canonical path inside the SDK's
   core, heap, std or vendor trees, pointing into path, or NULL. */
const char *dyn_library_import_path(const char *path);
/* Module-owned names are "dyn_m" + hex(import path) + "_" + name in the
   rewritten source (see module_rewrite.c). The import path of the module in
   dir: "heap/io", or "./lib" for a project module. */
bool dyn_module_symbol_path(const char *dir, const char *project_root, char *out, size_t capacity);
bool dyn_cache_hit(const DynSources *sources, const DynOptions *options, const char *compiler_path, const char *output);
uint64_t dyn_cache_file_hash(const char *compiler_path);
uint64_t dyn_cache_build_key(const DynSources *sources, const DynOptions *options, const char *compiler_path);
uint64_t dyn_cache_codegen_key(const DynSources *sources, const DynOptions *options, const char *compiler_path);
bool dyn_cache_directory(char *path, size_t capacity);
int dyn_cache_command(const char *action);
void dyn_cache_store(const DynSources *sources, const DynOptions *options, const char *compiler_path, const char *output);
bool dyn_object_cache_restore(const DynSources *sources, const DynOptions *options, const char *compiler_path, const char *output, const char *object);
void dyn_object_cache_store(const DynSources *sources, const DynOptions *options, const char *compiler_path, const char *output, const char *object);
/* dyn run's program cache: the directory for this input and these options,
   a stamp of every file the build read, and whether none changed since. */
bool dyn_run_cache_directory(const DynOptions *options, const char *compiler_path, const char *input,
                             char *directory, size_t capacity);
bool dyn_run_stamp_write(const char *directory, const DynSources *sources, const DynOptions *options,
                         const char *compiler_path, const char *single_file);
bool dyn_run_stamp_valid(const char *directory);
/* dyn get: fetches dyn.dcf's dependencies, pins them in dyn.lock and places
   them in deps/ (package.c). argv[1] is "get". */
int dyn_get_command(int argc, char **argv);
/* dyn add: adds or updates a git dependency block in dyn.dcf (package.c). */
int dyn_add_command(int argc, char **argv);
/* dyn remove: removes a dependency block from dyn.dcf (package.c). */
int dyn_remove_command(int argc, char **argv);
/* dyn init: scaffolds a starter Dyn project (or --lib) with dyn.dcf, source,
   and test files (package.c). argv[1] is "init". */
int dyn_init_command(int argc, char **argv);
/* dyn bind: generate Dyn FFI bindings from a C11 header (bind.c). argv[1] is "bind". */
int dyn_bind_command(int argc, char **argv);
/* dyn sandbox: isolated Linux Bubblewrap + libseccomp preview runner (sandbox.c). */
int dyn_sandbox_command(int argc, char **argv);
/* dyn merge-driver: AST-aware 3-way merge driver for Git/jj (merge_driver.c). */
int dyn_merge_driver_command(int argc, char **argv);
/* dyn rename: semantic cross-file symbol rename (rename.c). */
int dyn_rename_command(int argc, char **argv);
bool dyn_module_cache_restore(const DynSources *, size_t first, size_t count, unsigned chunk, unsigned chunks, uint64_t interface_hash, const DynOptions *, const char *compiler_path, const char *cache_root, const char *object);
void dyn_module_cache_store(const DynSources *, size_t first, size_t count, unsigned chunk, unsigned chunks, uint64_t interface_hash, const DynOptions *, const char *compiler_path, const char *cache_root, const char *object);
bool dyn_use_color(FILE *stream);
void dyn_diagnostic(const DynContext *, const char *, const char *, unsigned, unsigned, unsigned, unsigned, const char *);
void dyn_diagnostic_source(const char *severity, const DynSource *source, size_t start, size_t end, const char *message);
/* A fix for the next diagnostic reported for source at byte at: replace bytes
   start..end with replacement. Text output shows it under the snippet, JSON
   output carries it as "fix", and `dyn fix` applies it when certain: the
   replacement keeps the program's meaning, as a renamed std function does.
   A guess, such as the closest name to a misspelled one, is not certain.
   A diagnostic reported anywhere else drops the fix, so a producer that ends
   up reporting nothing leaves no stale fix behind. */
void dyn_diagnostic_fix(const DynSource *source, size_t at, size_t start, size_t end, const char *replacement,
                        bool certain);
/* A fix that inserts `use "<module>"\n` at the top of the file containing byte
   at of source (after any leading #!, #target, and existing use lines). Safe
   to call from ast/sema on merged multi-file sources. */
void dyn_diagnostic_fix_insert_use(const DynSource *source, size_t at, const char *module, bool certain);
/* A second edit for the pending fix, in the same file: replace bytes
   start..end of source with replacement as well. A member that moved to
   another module uses it to add the `use` line its rewritten call needs.
   Output, `dyn fix` and the language server carry the two edits together.
   Call it after dyn_diagnostic_fix; the next dyn_diagnostic_fix clears it. */
void dyn_diagnostic_fix_also(const DynSource *source, size_t start, size_t end, const char *replacement);
/* While set on a thread, every fix reported there also goes to sink, just
   before its diagnostic: its file, byte offset and length in that file, the
   same span as one-based lines and byte columns, and replacement. `dyn fix`
   and the language server collect them this way. */
typedef struct DynFixReport {
  const char *path, *replacement;
  size_t offset, length;
  unsigned line, column, end_line, end_column;
  bool certain;
  /* The second edit, located the same way, when also is set. */
  const char *also;
  size_t also_offset, also_length;
  unsigned also_line, also_column, also_end_line, also_end_column;
} DynFixReport;
typedef void (*DynFixSink)(const DynFixReport *fix, void *data);
void dyn_diagnostic_fix_sink(DynFixSink sink, void *data);
void dyn_diagnostic_fix_sink_get(DynFixSink *sink, void **data);
/* A syntax error's hint: dyn_syntax_hint rewrites the message for syntax
   from other languages and sets the fix when it is mechanical. Every fix it
   gives is certain. */
typedef struct DynSyntaxFix {
  size_t start, end;
  char replacement[96];
  bool set;
} DynSyntaxFix;
/* A diagnostic about a whole module or file, with no source line: plain
   "error: message" text, or the file's first line for editors and JSON. */
void dyn_diagnostic_module(const DynContext *context, const char *severity, const char *path, const char *message);
/* Whether byte lies in the compiler's prelude ahead of a merged module's files. */
bool dyn_source_in_prelude(const DynSource *s, size_t byte);
void dyn_syntax_hint(const char *text, size_t length, size_t start, const char *error, char *message,
                     size_t capacity, DynSyntaxFix *fix);
/* A module-level declaration at start, or the end of file where '}' was
   expected, while a block is still open: open_at is the '{' that never
   closed, judged by indentation where the braces alone cannot tell. */
bool dyn_syntax_unclosed(const char *text, size_t length, size_t start, const char *expected, size_t *open_at);
/* While a thread's capture is set, dyn_diagnostic_source keeps its
   diagnostics instead of reporting them; dyn_diagnostic_replay reports them
   later, in order, and empties the capture. Work done on worker threads
   reports this way in the order a serial run would. */
typedef struct DynDiagnosticRecord {
  const DynSource *source;
  size_t start, end;
  char *severity, *message;
  /* The fix, when replacement is set, and its second edit, when also is. */
  size_t fix_start, fix_end;
  char *replacement;
  bool certain;
  bool insert_use;
  size_t also_start, also_end;
  char *also;
} DynDiagnosticRecord;
typedef struct DynDiagnosticCapture {
  DynDiagnosticRecord *items;
  size_t count, capacity;
} DynDiagnosticCapture;
extern DYN_THREAD_LOCAL DynDiagnosticCapture *dyn_diagnostic_capture;
void dyn_diagnostic_replay(DynDiagnosticCapture *capture, size_t first, size_t count);
void dyn_diagnostic_capture_free(DynDiagnosticCapture *capture);
bool dyn_format_source(const DynSource *, char **, size_t *);
bool dyn_format_syntax_ok(const DynSource *, bool);
int dyn_format_directory(const char *, bool);
int dyn_format_directory_ex(const char *, bool check, bool diff);
int dyn_format_tree(const char *, bool check, bool diff);
int dyn_format_stdin(bool check, bool diff);
enum {
  DYN_CAP_FS      = 1u << 0,
  DYN_CAP_NET     = 1u << 1,
  DYN_CAP_PROCESS = 1u << 2,
  DYN_CAP_ENV     = 1u << 3,
  DYN_CAP_FFI     = 1u << 4,
  DYN_CAP_RAW     = 1u << 5,
  DYN_CAP_CHECK   = 1u << 6,
};
typedef struct {
  char *name;
  uint32_t allow_mask;
  bool has_allow;
  char **custom_allows;
  size_t custom_allow_count;
} DynDepAllow;
typedef struct {
  DynDepAllow *deps;
  size_t dep_count;
  DynDepAllow *modules;
  size_t module_count;
  char **checkers;
  size_t checker_count;
} DynManifestPolicy;
bool dyn_package_read_allows(const char *project_dir, DynDepAllow **out, size_t *out_count);
void dyn_package_free_allows(DynDepAllow *items, size_t count);
bool dyn_package_read_policy(const char *project_dir, DynManifestPolicy *out);
void dyn_package_free_policy(DynManifestPolicy *policy);
bool dyn_package_find_binary_blob(const char *dir, char *found_rel, size_t cap);
int dyn_docs_directory(const char *, bool);
int dyn_docs_list(const char *search);
/* `dyn guide [--brief | TOPIC]`. */
int dyn_guide(const char *topic, bool brief);
int dyn_query_sources(const DynSources *, const char *, const DynOptions *);
/* Per-test closure-hash pass cache (test_cache.c). */
bool dyn_test_cache_prepare(const DynSources *sources, const char *main_path,
                            const DynOptions *options, const char *compiler_path,
                            const char *const *test_names, size_t test_count,
                            uint64_t *out_hashes, bool *out_hits);
void dyn_test_cache_record_pass(uint64_t closure_hash);
int dyn_lsp(const DynTarget *target);

#endif
