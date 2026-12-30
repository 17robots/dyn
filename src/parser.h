#ifndef DYN_PARSER_H
#define DYN_PARSER_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Expression and source parser. Source bytes are borrowed; the caller
   owns the flat tree and releases it with exp_free, including on failure. */
typedef enum {
  EXP_NAME, EXP_NUMBER, EXP_BOOL, EXP_NIL, EXP_STRING, EXP_CHAR,
  EXP_GROUP, EXP_PREFIX, EXP_BINARY, EXP_DEREF, EXP_FIELD, EXP_CALL,
  EXP_INDEX, EXP_SLICE, EXP_POINTER_OP, EXP_LEN,
  EXP_TYPE, EXP_TYPE_ARGUMENT, EXP_PRIMITIVE, EXP_TYPE_PARAMETER, EXP_TYPE_DEFAULT,
  EXP_FIELD_TYPE, EXP_POINTER_TYPE, EXP_ARRAY_TYPE, EXP_FN_TYPE,
  EXP_CAST, EXP_TYPEOF, EXP_LOAD,
  EXP_STRUCT, EXP_MEMBER, EXP_ARRAY, EXP_GENERIC_TYPE,
  EXP_DOT_NAME, EXP_UNION_TYPE, EXP_FALLIBLE_TYPE, EXP_TRY, EXP_CATCH, EXP_TAKE,
  /* #asm(template, operands...): the template is a string, or an EXP_ARRAY of
     the strings of #asm({ "line" "line" }, ...). */
  EXP_ASM,
  EXP_REGION_CONFIG,
  EXP_ALLOC,
  EXP_ALLOC_MANY,
  EXP_TRY_ALLOC,
  EXP_TRY_ALLOC_MANY,
  EXP_CLEAR,
  EXP_PUSH,
  EXP_POP,
  EXP_DELETE,
  EXP_REMOVE,
  EXP_RESERVE,
  EXP_TRY_RESERVE,
  EXP_MAP_TYPE,
  EXP_GET,
  EXP_SET,
  EXP_TIE,
  EXP_RACE_SYNC,
  EXP_TYPE_CONSTRAINT,
  EXP_CONSTRAINT_AND,
  EXP_META,
  EXP_HAS_META,
  EXP_METAOF,
  EXP_FN_LITERAL,
  EXP_TYPE_FROM_ID,
  EXP_IF,
  EXP_CASE,
  /* Keep sentinel entries last so module_cache.c accepts all node kinds. */
  EXP_KIND_END,
  EXP_KIND_LAST = EXP_KIND_END - 1
} ExpKind;
typedef enum {
  SRC_FILE = 1000, SRC_DECLARATION, SRC_TARGET, SRC_TARGET_CONDITION, SRC_LINK, SRC_NO_RACE_CHECK,
  SRC_USE, SRC_IMPORT, SRC_VARIABLE, SRC_CONST, SRC_ALIAS, SRC_STRUCT,
  SRC_STRUCT_MEMBER, SRC_ENUM, SRC_ENUM_MEMBER, SRC_FN, SRC_EXTERN_FN,
  SRC_EXTERN_VARIABLE, SRC_FN_PARAM, SRC_VARIADIC_PARAM, SRC_VARIADIC,
  SRC_BLOCK, SRC_RETURN, SRC_CONTINUE, SRC_BREAK, SRC_IF, SRC_ELSE,
  SRC_CASE, SRC_CASE_ARM, SRC_CASE_PATTERN, SRC_TYPE_PATTERN, SRC_FOR,
  SRC_FOR_CONDITION, SRC_DEFER, SRC_ASSIGNMENT, SRC_ASSERT, SRC_PANIC,
  SRC_RANGE, SRC_QUALIFIER,
  /* Recovering parses replace a failed statement or declaration with this leaf. */
  SRC_ERROR,
  SRC_FAIL,
  SRC_ERRDEFER,
  SRC_ALIGN,
  SRC_REGION,
  SRC_IN,
  SRC_REGION_CLAUSE,
  SRC_RAW,
  SRC_YIELD,
  /* Keep sentinel entries last so module_cache.c accepts all node kinds. */
  SRC_KIND_END,
  SRC_KIND_LAST = SRC_KIND_END - 1
} ExpSourceKind;

typedef enum {
  EXP_CONST = 1, EXP_PUBLIC = 2, EXP_DYN_ARRAY = 2 /* EXP_ARRAY_TYPE only; EXP_PUBLIC is top-level only */, EXP_PACKED = 4,
  EXP_COMPTIME = 4, /* #if / #for / #case / #field / #variant (EXP_PACKED is SRC_STRUCT only) */
  EXP_UNION = 8, /* union declaration (SRC_STRUCT only) */
  EXP_POINTER_BINDING = 16, EXP_INCLUSIVE = 32, EXP_ITERATION = 64,
  EXP_PRIMARY = 128, EXP_BITCAST = 256, EXP_WILDCARD = 512,
  EXP_FALLIBLE_VOID = 1024, /* !E or ! return type: void ok payload */
  EXP_INSTANCE = 2048, /* f<T>: names a generic instance */
  EXP_WRAPPING = 8192, /* #wrapping(expr): a group whose arithmetic wraps */
  EXP_INDEXED = 4096, /* for x, i in xs: the condition holds an index name */
  EXP_NOCOPY = 16384, /* nocopy struct: values cannot be implicitly copied */
  EXP_IN_REGION = 16384, /* fn(...) T in region (EXP_FN_TYPE only; EXP_NOCOPY is struct/enum/alias only) */
  EXP_EXPORT = 32768, /* export fn: the body is emitted under its link-name string */
  EXP_THREAD_LOCAL = 32768 /* thread_local global (SRC_VARIABLE only; EXP_EXPORT is SRC_FN only) */
} ExpFlag;
typedef enum {
  EXP_ROLE_NONE, EXP_ROLE_NAME, EXP_ROLE_LINK_NAME, EXP_ROLE_PATH,
  EXP_ROLE_ALIAS, EXP_ROLE_LIBRARY, EXP_ROLE_LENGTH, EXP_ROLE_CALL_ARGS,
  EXP_ROLE_TYPE, EXP_ROLE_RETURN, EXP_ROLE_VARIANT
} ExpField;
typedef struct {
  uint32_t start, end, first, next, operator_start, parent;
  uint16_t kind, operator_length, flags, field;
} ExpNode;
typedef enum {
  EXP_OK, EXP_SYNTAX_ERROR, EXP_ALLOCATION_ERROR, EXP_LIMIT_ERROR, EXP_CANCELLED
} ExpError;
typedef struct {
  /* Zero selects the default limits. max_depth can lower the hard cap of 1024.
     The callback is
     borrowed only for this invocation; false stops parsing immediately. */
  uint64_t max_work;
  uint32_t max_depth;
  bool (*work)(void *data, uint64_t units);
  void *data;
  /* Record syntax errors, replace each failed statement or top-level
     declaration with an SRC_ERROR node and publish the partial tree. */
  bool recover;
} ExpOptions;
typedef struct {
  uint32_t offset;
  const char *message, *expected; /* Static strings; expected may be NULL. */
} ExpSyntaxError;
typedef struct {
  ExpNode *nodes;
  uint32_t count, capacity, root, error_offset;
  const char *error;
  /* Static spelling a failed expect() wanted at error_offset, otherwise NULL. */
  const char *error_expected;
  ExpError error_kind;
  /* Errors recovered from by a recovering parse, in source order. */
  ExpSyntaxError *errors;
  uint32_t error_count, error_capacity;
  /* Computed during finish_tree: max certified depth (UINT32_MAX if unknown) and
     whether any reachable node uses #typeof or a #-prefixed builtin name. */
  uint32_t max_depth;
  bool has_reflection;
  bool has_fn_literal;
  bool has_compound_types;
} ExpTree;
/* No recovery or partial success. Syntax errors are reported at the first
   failure; error_offset is the start of the offending token. Error offsets are byte offsets in source.
   Trees must be zero-initialized. Repeated parses reuse storage. */
bool exp_parse(const char *source, size_t length, ExpTree *tree);
bool exp_parse_source(const char *source, size_t length, ExpTree *tree);
bool exp_parse_with_options(const char *source, size_t length, ExpTree *tree,
                            const ExpOptions *options);
bool exp_parse_source_with_options(const char *source, size_t length, ExpTree *tree,
                                   const ExpOptions *options);
const char *exp_source_kind(unsigned kind);
void exp_free(ExpTree *tree);
#endif
