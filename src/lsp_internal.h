#ifndef DYN_LSP_INTERNAL_H
#define DYN_LSP_INTERNAL_H
/* Internal editor interfaces. Documents own text/trees; semantic views are
   released through lsp_semantic_free, including cached and partial results. */
#include "analysis_cache.h"
#include "dyn.h"
#include "dyn_ast.h"
#include "syntax_tree.h"
#include "frontend.h"
#include "lsp_json.h"
#include "sema.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef DYN_MAX_SOURCE_BYTES
#define DYN_MAX_SOURCE_BYTES (64u * 1024u * 1024u)
#endif
#define LSP_MAX_IMPORTS 128

typedef struct {
  char *uri;
  char *text;
  size_t text_length;
  DynAnalysisCache *analysis_cache;
  uint64_t revision, content_hash;
  /* Recovering parse of text; NULL before the first parse or when too deep.
     line_starts index lines_revision (kept current across incremental edits). */
  ExpSnapshot *syntax;
  uint32_t *line_starts;
  uint32_t line_count;
  uint64_t lines_revision;
  uint64_t parsed_revision; /* revision of text that syntax describes */
  uint64_t published_syntax_revision;
  int64_t version;
  bool has_version, dirty, syntax_too_deep;
} LspDocument;
static inline size_t lsp_document_length(const LspDocument *document) {
  if (!document || !document->text) return 0;
  return document->text_length || !document->text[0] ? document->text_length
                                                     : strlen(document->text);
}
typedef struct {
  DynSource source;
  DynAstProgram ast;
  bool ok, checked;
  DynAnalysisSnapshot *snapshot;
  DynAnalysisDiagnostics diagnostics;
} LspSemantic;
typedef DynAnalysisDiagnostic LspDiagnostic;
typedef DynAnalysisDiagnostics LspDiagnostics;
typedef struct {
  char path[512], alias[512];
  /* The import's span (a lone import owns its whole use), the span removing
     it also removes a joining comma, and the alias. */
  uint32_t start, end, remove_start, remove_end, alias_start, alias_end;
  bool has_alias;
} LspImport;
typedef bool (*LspPublicVisitor)(const char *, size_t, DynDeclarationKind,
                                 void *);

typedef struct {
  char uri[1024];
  size_t line, column, length;
} LspOrigin;

const DynTarget *lsp_target_current(void);
DynWork *lsp_work_current(void);
static inline bool lsp_work_step(uint64_t units) {
  DynContext context = {.target = lsp_target_current(), .work = lsp_work_current()};
  return dyn_work_step(&context, units);
}
/* Recovering parse of a whole text; NULL on resource failure or excess depth. */
ExpSnapshot *lsp_parse(const char *, size_t);
static inline const ExpSnapshotTree *lsp_tree(const LspDocument *document) {
  return exp_snapshot_tree(document->syntax);
}
/* Zero-based row and byte column of an offset in the document's parsed text. */
DynPoint lsp_point(const LspDocument *, uint32_t offset);
/* Offset of a zero-based row and byte column, clamped to the line's end. */
uint32_t lsp_offset(const LspDocument *, size_t row, size_t column);

/* actions */
void lsp_code_actions(long id, LspDocument *documents, size_t count,
                      LspDocument *document, const char *body_text);
void lsp_format(long id, const LspDocument *document);

/* analysis */
void lsp_publish_semantic(LspDocument *documents, size_t count);
void lsp_publish_semantic_root(LspDocument *documents, size_t count,
                               const char *only_root);
void lsp_publish_semantic_dirty(LspDocument *documents, size_t count,
                                const bool *dirty_docs);
void lsp_ignore_diagnostic(const char *a, const char *b, unsigned c, unsigned d,
                           unsigned e, unsigned f, const char *g, void *h);
LspSemantic lsp_semantic_build(LspDocument *documents, size_t count);
LspSemantic lsp_semantic_build_related(LspDocument *documents, size_t count,
                                       LspDocument *requested);
LspSemantic lsp_semantic_project(LspDocument *documents, size_t count,
                                 LspDocument *requested,
                                 const char *replacement);
LspSemantic lsp_semantic_module(LspDocument *documents, size_t count,
                                LspDocument *requested);
LspSemantic lsp_semantic_module_cached(LspDocument *documents, size_t count,
                                       LspDocument *requested);
bool lsp_same_module_path(const char *a, const char *b);
void lsp_semantic_free(LspSemantic *semantic);
/* A type as Dyn source spells it: module prefixes dropped, []const u8 as str. */
void lsp_type_format(LspSemantic *semantic, DynType type, char *out,
                     size_t capacity);
bool lsp_semantic_offset(LspSemantic *semantic, LspDocument *document,
                         size_t line, size_t character, uint32_t *offset);

/* completion */
void lsp_completion_signature(const char *start, char *out, size_t capacity);
void lsp_completion_cache_clear(void);
void lsp_completion(long id, LspDocument *documents, size_t count,
                    LspDocument *requested, size_t line, size_t character);
DynNode lsp_type_node(DynNode node);

/* document */
LspDocument *lsp_document(LspDocument *documents, size_t count,
                          const char *uri);
void lsp_uri_paths_clear(void);
void lsp_declarations_clear(void);
void lsp_declaration_documents(LspDocument *documents, size_t count);
const char *lsp_file_path(const char *uri);
static inline const char *lsp_source_path(const char *path) {
  if (!path) return "";
  return !strncmp(path, "file://", 7) ? lsp_file_path(path) : path;
}
FILE *lsp_open_regular(const char *path);
char *lsp_directory(const char *path);
char *lsp_project_root(const char *uri);
char *lsp_workspace_root(const char *uri);
char *lsp_root_directory(const char *root);
size_t lsp_imports(const LspDocument *document, LspImport *imports,
                   size_t capacity);
char *lsp_resolve_import(const LspDocument *document, const char *path);
/* The SDK roots an import path can start with, in order: core, heap, std,
   vendor. lsp_library_root returns the owned directory of one, or NULL. */
#define LSP_LIBRARY_COUNT 3
extern const char *const lsp_library_names[LSP_LIBRARY_COUNT];
char *lsp_library_root(size_t index);
char *lsp_first_dyn_file(const char *directory);
char *lsp_path_uri(const char *path);
bool lsp_directory_has_dyn(const char *directory);
bool lsp_directory_contains_dyn(const char *directory, unsigned depth);
bool lsp_has_import(const LspDocument *document, const char *path);
char *lsp_read_source(const char *path);
bool lsp_public_declarations(const char *path, LspPublicVisitor visit,
                             void *context);
char *lsp_apply_changes(LspDocument *document, char *body,
                        size_t *out_length, uint32_t **out_line_starts,
                        uint32_t *out_line_count);
bool identifier_at(const char *text, size_t line, size_t character,
                   const char **start, size_t *length);
bool find_declaration(const char *text, const char *word, size_t word_length,
                      size_t *line, size_t *column, const char **display,
                      size_t *display_length);
bool lsp_document_find_declaration(LspDocument *document, const char *word,
                                   size_t word_length, size_t *line,
                                   size_t *column, const char **display,
                                   size_t *display_length);
DynPoint lsp_text_end(const char *text);
/* Parses text unless syntax already describes this revision. False only when
   the work budget was exhausted. */
bool lsp_document_parse(LspDocument *document);
/* Rebuilds line_starts for the current text. */
void lsp_document_lines(LspDocument *document);
bool lsp_publish_syntax(LspDocument *document);
/* Keeps the fix reported just before a diagnostic for lsp_collect_diagnostic
   to attach; dyn_lsp installs it as the fix sink. */
void lsp_note_fix(const DynFixReport *fix, void *data);
/* A fix's second edit (see dyn_diagnostic_fix_also), one-based like the fix. */
typedef struct LspFixAlso {
  unsigned line, column, end_line, end_column;
  const char *text;
} LspFixAlso;
/* A published diagnostic's "data" member carrying fix, or nothing. also,
   when given, goes in the fix as "also": {range, newText}. */
size_t lsp_fix_data(char *out, size_t capacity, bool has_fix, bool certain, unsigned line, unsigned column,
                    unsigned end_line, unsigned end_column, const char *replacement, const LspFixAlso *also);

/* navigation */
const char *lsp_builtin_hover(const char *text, size_t line, size_t character);
size_t lsp_active_parameter(const char *text, size_t line, size_t character);
bool lsp_call_identifier(const char *text, size_t line, size_t character,
                         const char **start, size_t *length);
void lsp_references(long id, LspDocument *documents, size_t count,
                    const char *word, size_t word_length,
                    const char *replacement, const char *project_root);
void lsp_rename(long id, LspDocument *documents, size_t count, const char *word,
                size_t word_length, const char *replacement,
                const char *project_root);
void lsp_document_symbols(long id, const LspDocument *document);
void lsp_folding_ranges(long id, const LspDocument *document);
void lsp_selection_range(long id, const LspDocument *document,
                         const char *request);
void lsp_semantic_tokens(long id, LspDocument *documents, size_t count,
                         LspDocument *document);
void lsp_workspace_symbols(long id, LspDocument *documents, size_t count,
                           const char *workspace_root, const char *query);
void lsp_workspace_symbols_clear(void);
void lsp_inlay_hints(long id, LspDocument *documents, size_t count,
                     LspDocument *requested, size_t range_start,
                     size_t range_end);
bool lsp_valid_identifier(const char *name);
bool lsp_origin_identifier(const DynSource *source, DynSpan span,
                           LspOrigin *origin);
void lsp_document_highlight(long id, LspDocument *documents, size_t count,
                            LspDocument *document, size_t line,
                            size_t character);
void lsp_semantic_references(long id, LspSemantic *semantic,
                             LspDocument *documents, size_t count,
                             DynSpan target);
void lsp_semantic_rename(long id, LspSemantic *semantic, LspDocument *documents,
                         size_t count, DynSpan target, const char *replacement);
void lsp_prepare_call_hierarchy(long id, LspDocument *documents, size_t count,
                                LspDocument *requested, size_t line,
                                size_t character);
void lsp_call_hierarchy(long id, LspDocument *documents, size_t count,
                        const char *request, bool incoming);
bool lsp_typed_symbol(LspSemantic *semantic, uint32_t offset, char *hover,
                      size_t capacity, DynSpan *definition);
bool lsp_type_definition_span(LspSemantic *semantic, uint32_t offset,
                              DynSpan *definition);
bool lsp_import_definition(LspDocument *documents, size_t document_count,
                           LspDocument *document, size_t line, size_t character,
                           bool for_signature_help, char **uri,
                           size_t *out_line, size_t *out_column,
                           size_t *out_length);
void lsp_import_hover_text(LspDocument *documents, size_t document_count,
                           const char *path, size_t line, char *out,
                           size_t capacity);

/* server */
char *json_string_value(const char *p, size_t maximum);
char *json_member_string(const char *object, const char *key, size_t maximum);
char *json_string_after(const char *body, const char *key, size_t maximum);
bool json_point(const char *point, size_t *line, size_t *character);
bool json_member_range(const char *object, size_t *sl, size_t *sc, size_t *el,
                       size_t *ec);
bool json_range_positions(const char *body, size_t *sl, size_t *sc, size_t *el,
                          size_t *ec);
char *json_escape(const char *text, size_t length);

void lsp_send(const char *body);
void lsp_send_oom(long id);
int lsp_bounded_printf(char *, size_t, const char *, ...);
size_t lsp_wire_column(const char *, size_t, size_t, bool);
bool lsp_wire_is_utf8(void);
bool lsp_import_path_representable(const char *path);
bool lsp_is_manifest_uri(const char *uri, bool *is_lock);
void dyn_validate_manifest_text(const char *path, const char *text,
                                size_t length, bool is_lock,
                                DynDiagnosticSink sink, void *data);
#endif
