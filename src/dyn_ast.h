#ifndef DYN_AST_H
#define DYN_AST_H

#include "dyn.h"
#include "dyn_int128.h"

/* Borrowed from the AST's retained compact declaration/body tables. */
typedef struct {
  struct ExpSnapshot *snapshot;
  uint32_t node, offset;
} DynAstCompactRef;

typedef uint32_t DynExprId;
#define DYN_NO_EXPR UINT32_MAX
typedef struct {
  uint32_t start_byte, end_byte;
} DynSpan;

/* Append-only declaration index (open-addressed, inline 32-bit hash).
   Spans borrow the AST's source revision. */
typedef struct {
  uint32_t hash, id, mod;
} DynNameSlot;
typedef struct {
  DynNameSlot *slots;
  size_t count, capacity;
  bool has_prelude;
} DynNameIndex;
uint32_t dyn_name_index_find(DynNameIndex *, const void *, size_t, size_t, DynSpan, const DynSource *, bool, bool *);

typedef uint32_t DynType;
enum {
  DYN_TYPE_INFER,
  DYN_TYPE_ERROR,
  DYN_TYPE_VOID,
  DYN_TYPE_BOOL,
  DYN_TYPE_I8,
  DYN_TYPE_I16,
  DYN_TYPE_I32,
  DYN_TYPE_I64,
  DYN_TYPE_U8,
  DYN_TYPE_U16,
  DYN_TYPE_U32,
  DYN_TYPE_U64,
  DYN_TYPE_ISIZE,
  DYN_TYPE_USIZE,
  DYN_TYPE_F32,
  DYN_TYPE_F64,
  DYN_TYPE_STRING,
  DYN_TYPE_RAWPTR,
  DYN_TYPE_ANY,
  DYN_TYPE_I128,
  DYN_TYPE_U128,
  DYN_TYPE_U8X16,
  DYN_TYPE_I8X16,
  DYN_TYPE_U16X8,
  DYN_TYPE_I16X8,
  DYN_TYPE_U32X4,
  DYN_TYPE_I32X4,
  DYN_TYPE_U64X2,
  DYN_TYPE_I64X2,
  DYN_TYPE_F32X4,
  DYN_TYPE_F64X2,
  DYN_TYPE_CSTR,
  DYN_TYPE_REGION,
  /* 27-bit index per composite kind (134,217,728 types per kind, all <= INT_MAX). */
  DYN_TYPE_STRUCT_BASE = 0x08000000,
  DYN_TYPE_ENUM_BASE = 0x10000000,
  DYN_TYPE_POINTER_BASE = 0x18000000,
  DYN_TYPE_ARRAY_BASE = 0x20000000,
  DYN_TYPE_SLICE_BASE = 0x28000000,
  DYN_TYPE_FN_BASE = 0x30000000,
  /* Type parameter k of the generic being declared; only in signatures. */
  DYN_TYPE_PARAM_BASE = 0x40000000,
};
#define DYN_MAX_TYPE_PARAMS 8
#define DYN_MAX_INSTANCE_DEPTH 32

typedef enum {
  DYN_EXPR_INT,
  DYN_EXPR_INT128,
  DYN_EXPR_FLOAT,
  DYN_EXPR_BOOL,
  DYN_EXPR_CHAR,
  DYN_EXPR_STRING,
  DYN_EXPR_NAME,
  DYN_EXPR_UNARY,
  DYN_EXPR_BINARY,
  DYN_EXPR_CONVERT,
  DYN_EXPR_STRUCT,
  DYN_EXPR_FIELD,
  DYN_EXPR_CALL,
  DYN_EXPR_NIL,
  DYN_EXPR_ARRAY,
  DYN_EXPR_INDEX,
  DYN_EXPR_SLICE,
  DYN_EXPR_LEN,
  DYN_EXPR_ENUM,
  DYN_EXPR_GLOBAL,
  DYN_EXPR_FUNCTION,
  DYN_EXPR_INDIRECT_CALL,
  /* #typeof(T): sema replaces with constant TypeInfo data (or runtime lookup for any). */
  DYN_EXPR_TYPEOF,
  DYN_EXPR_CAST,
  DYN_EXPR_BITCAST,
  /* A type passed as a call argument; type holds the type. */
  DYN_EXPR_TYPE,
  /* Phase 3 error handling: lowered to payload enum checks before IR. */
  DYN_EXPR_TRY,
  DYN_EXPR_CATCH,
  /* Phase 4 #take(&x): moves value out and resets source in place before IR. */
  DYN_EXPR_TAKE,
  /* #asm: integer the template string (lines joined by newlines), items the
     operands in {} order, type void. Sema checks it against the target's
     instruction table (src/asm.h). Every #asm is an effect: it is never
     removed, duplicated or reordered against another #asm, a volatile
     access or a call. */
  DYN_EXPR_ASM,
  /* Operand integer's value after the #asm just before it: the right side of
     the assignment that writes each output operand. */
  DYN_EXPR_ASM_RESULT,
  /* Built-in regions: lowered in sema_errors.inc before IR. */
  DYN_EXPR_REGION_CONFIG,
  DYN_EXPR_ALLOC,
  DYN_EXPR_ALLOC_MANY,
  DYN_EXPR_CLEAR,
  DYN_EXPR_PUSH,
  DYN_EXPR_POP,
  DYN_EXPR_DELETE,
  DYN_EXPR_REMOVE,
  DYN_EXPR_RESERVE,
  DYN_EXPR_GET,
  DYN_EXPR_SET,
  /* #metaof(T, M): sema replaces with the const metadata literal on T. */
  DYN_EXPR_METAOF,
  /* #has_meta(subject, MetaType): compile-time bool querying metadata presence. */
  DYN_EXPR_HAS_META,
  /* #field(x, f) / #variant(E, v) / #variant(v): compile-time member lookup. */
  DYN_EXPR_COMPTIME_MEMBER,
  /* Value-producing `if` and `case` expressions; integer holds the underlying
     DYN_STMT_IF / DYN_STMT_CASE statement id, lowered before IR in sema_errors.c. */
  DYN_EXPR_IF,
  DYN_EXPR_CASE
} DynExprKind;
static inline bool dyn_type_is_param(DynType t) {
  return t >= DYN_TYPE_PARAM_BASE && t < DYN_TYPE_PARAM_BASE + DYN_MAX_TYPE_PARAMS;
}
static inline bool dyn_type_is_simd(DynType t) {
  return t >= DYN_TYPE_U8X16 && t <= DYN_TYPE_F64X2;
}
static inline DynType dyn_simd_elem(DynType t) {
  switch (t) {
  case DYN_TYPE_U8X16: return DYN_TYPE_U8;
  case DYN_TYPE_I8X16: return DYN_TYPE_I8;
  case DYN_TYPE_U16X8: return DYN_TYPE_U16;
  case DYN_TYPE_I16X8: return DYN_TYPE_I16;
  case DYN_TYPE_U32X4: return DYN_TYPE_U32;
  case DYN_TYPE_I32X4: return DYN_TYPE_I32;
  case DYN_TYPE_U64X2: return DYN_TYPE_U64;
  case DYN_TYPE_I64X2: return DYN_TYPE_I64;
  case DYN_TYPE_F32X4: return DYN_TYPE_F32;
  case DYN_TYPE_F64X2: return DYN_TYPE_F64;
  default: return DYN_TYPE_ERROR;
  }
}
static inline unsigned dyn_simd_lanes(DynType t) {
  switch (t) {
  case DYN_TYPE_U8X16: case DYN_TYPE_I8X16: return 16;
  case DYN_TYPE_U16X8: case DYN_TYPE_I16X8: return 8;
  case DYN_TYPE_U32X4: case DYN_TYPE_I32X4: case DYN_TYPE_F32X4: return 4;
  case DYN_TYPE_U64X2: case DYN_TYPE_I64X2: case DYN_TYPE_F64X2: return 2;
  default: return 0;
  }
}
static inline unsigned dyn_simd_bytes(DynType t) {
  return dyn_type_is_simd(t) ? 16 : 0;
}
static inline unsigned dyn_simd_align(DynType t) {
  return dyn_type_is_simd(t) ? 16 : 0;
}
static inline bool dyn_simd_is_float(DynType t) {
  return t == DYN_TYPE_F32X4 || t == DYN_TYPE_F64X2;
}
static inline bool dyn_simd_is_signed(DynType t) {
  return t == DYN_TYPE_I8X16 || t == DYN_TYPE_I16X8 ||
         t == DYN_TYPE_I32X4 || t == DYN_TYPE_I64X2;
}

typedef enum {
  DYN_OP_NONE,
  DYN_OP_NEG,
  DYN_OP_NOT,
  DYN_OP_BIT_NOT,
  DYN_OP_ADDRESS,
  DYN_OP_DEREF,
  DYN_OP_ADD,
  DYN_OP_SUB,
  DYN_OP_MUL,
  DYN_OP_DIV,
  DYN_OP_REM,
  DYN_OP_EQ,
  DYN_OP_NE,
  DYN_OP_LT,
  DYN_OP_LE,
  DYN_OP_GT,
  DYN_OP_GE,
  DYN_OP_LOGICAL_AND,
  DYN_OP_LOGICAL_OR,
  DYN_OP_BIT_AND,
  DYN_OP_BIT_OR,
  DYN_OP_BIT_XOR,
  DYN_OP_SHL,
  DYN_OP_SHR,
  DYN_OP_IN
} DynOperator;

typedef struct {
  uint8_t kind;
  uint8_t op;
  bool boolean : 1;
  bool boolean_reflection : 1; /* a #typeof(T) result: its fields are compile-time values */
  bool instance : 1; /* f<T>: names a generic instance as a function value */
  bool wrap : 1; /* Set during lowering for integer +, -, *, unary - and <<. */
  bool enum_match : 1; /* x == .Variant / x == .Variant(v) on a payload enum */
  bool pointer_binding : 1; /* x == .Variant(*v) */
  bool catch_break : 1; /* a catch block that some `break value` leaves */
  bool fallible : 1; /* #try_alloc / #try_alloc_many / #try_reserve */
  DynType type;
  DynSpan span;
  DynExprId left, right;
  uint32_t item_start, item_count;
  union {
    uint64_t integer;
    double floating;
    DynSpan catch_name;
  };
  /* type_arg_count for calls/structs/functions; catch_local for DYN_EXPR_CATCH block form. */
  union {
    uint32_t type_arg_count;
    uint32_t catch_local;
  };
} DynAstExpr;
_Static_assert(sizeof(DynAstExpr) <= 48, "DynAstExpr grew past 48 bytes");
_Static_assert(DYN_EXPR_CASE <= UINT8_MAX, "DynExprKind no longer fits uint8_t");
static inline bool dyn_expr_has_block(const DynAstExpr *e) {
  return (e->kind == DYN_EXPR_CATCH && e->boolean) ||
         e->kind == DYN_EXPR_IF || e->kind == DYN_EXPR_CASE;
}
_Static_assert(DYN_OP_IN <= UINT8_MAX, "DynOperator no longer fits uint8_t");
typedef struct {
  DynSpan name;
  DynExprId expression;
  uint32_t field_index;
} DynAstItem;
typedef enum {
  DYN_CONSTRAINT_ANY    = 0,
  DYN_CONSTRAINT_STRUCT = 1 << 0,
  DYN_CONSTRAINT_ENUM   = 1 << 1
} DynConstraintKindMask;
typedef struct {
  DynSpan span;
  uint16_t kind_mask;
  uint32_t type_start, type_count;
  uint32_t meta_start, meta_count;
  uint32_t attach_meta_start, attach_meta_count;
} DynAstTypeConstraint;
typedef struct {
  DynSpan span;
  DynType type;
  DynExprId value;
  bool bare_tag;
} DynAstMeta;
typedef struct {
  DynSpan name;
  DynType type;
  bool has_default;
  DynExprId default_value;
  uint64_t offset;
  uint32_t meta_start, meta_count;
  uint32_t source_alias; /* 0 unless declared via a transparent alias with #meta (1-based: alias_id + 1) */
} DynAstField;
typedef struct {
  DynSpan span, name;
  bool packed;
  bool is_union;
  bool nocopy;
  bool has_region_drop;
  bool is_public;
  uint64_t module_owner;
  uint32_t field_start, field_count;
  DynNameIndex field_names;
  uint64_t size, alignment, explicit_align;
  /* A template is never laid out or emitted; each instance is an ordinary
     struct. template_of is the template's id plus one. An instance whose
     arguments still name type parameters only appears in generic signatures. */
  bool is_template, open_instance;
  bool is_dyn_array;
  bool is_map, is_map_entry;
  DynType elem_type;
  DynType key_type, val_type, entry_type;
  DynSpan map_hash_span, map_eq_span;
  uint32_t map_hash_fn, map_eq_fn;
  bool map_checked;
  bool defaults_resolved, defaults_resolving;
  DynAstCompactRef template_node;
  uint32_t template_of, type_param_count;
  DynType type_args[DYN_MAX_TYPE_PARAMS];
  DynType type_defaults[DYN_MAX_TYPE_PARAMS];
  DynAstTypeConstraint type_constraints[DYN_MAX_TYPE_PARAMS];
  uint32_t meta_start, meta_count;
  bool metas_checked;
} DynAstStruct;
typedef struct {
  DynSpan name;
  DynType payload_type;
  /* Two's complement for signed tag types. */
  uint64_t tag;
} DynAstVariant;
typedef struct {
  DynSpan span, name;
  DynType tag_type;
  uint32_t variant_start, variant_count;
  DynNameIndex variant_names;
  uint64_t size, alignment, payload_size, payload_alignment;
  bool has_payload;
  /* Some variant sets its tag: Ok = 0, NoEnt = 2. Tags still increase. */
  bool explicit_tags;
  /* nocopy enum: values move with #take, never copy. */
  bool nocopy;
  bool has_region_drop;
  bool is_public;
  uint64_t module_owner;
  /* Generic enums follow generic structs: see DynAstStruct. */
  bool is_template, open_instance;
  bool defaults_resolved, defaults_resolving;
  DynAstCompactRef template_node;
  uint32_t template_of, type_param_count;
  DynType type_args[DYN_MAX_TYPE_PARAMS];
  DynType type_defaults[DYN_MAX_TYPE_PARAMS];
  /* Synthetic closed enum union `A | B` (variants are sorted constituent enums). */
  bool is_error_union;
  /* Synthetic return-only `T!E` (variant 0 = Ok(T), variant 1 = Err(E)). */
  bool is_fallible;
  DynType ok_type, err_type;
  DynAstTypeConstraint type_constraints[DYN_MAX_TYPE_PARAMS];
  uint32_t meta_start, meta_count;
  bool metas_checked;
} DynAstEnum;
typedef struct {
  DynSpan name;
  DynType type;
  uint32_t local_id;
  uint32_t meta_start, meta_count;
  uint32_t source_alias; /* 0 unless declared via a transparent alias with #meta (1-based: alias_id + 1) */
  bool metas_checked;
} DynAstParam;
typedef struct {
  DynSpan name, link_name;
  DynType type;
  DynExprId initializer;
  bool is_const, foreign, is_public, is_thread_local;
  /* An inferred constant built from literals adapts at each use like a
     literal; untyped holds an unchecked copy of its initializer. */
  bool has_untyped;
  DynExprId untyped;
  uint64_t module_owner;
  uint32_t explicit_align;
} DynAstGlobal;
/* Top-level #assert: condition must be a compile-time bool. */
typedef struct {
  DynSpan span, message;
  DynExprId condition;
} DynAstAssert;
typedef struct {
  DynType pointee;
  bool is_const;
} DynAstPointer;
typedef struct {
  DynType element;
  uint64_t length;
} DynAstArray;
typedef struct {
  DynType element;
  bool is_const;
} DynAstSlice;
typedef struct {
  DynType return_type;
  uint32_t param_start, param_count;
  bool variadic;
  bool in_region;
} DynAstFnType;
typedef struct {
  DynSpan name;
  DynType target;
  DynAstCompactRef compact_type;
  bool is_public;
  bool is_type_set;
  uint32_t set_start, set_count;
  uint32_t meta_start, meta_count;
  bool metas_checked;
  uint64_t module_owner;
  unsigned char state;
} DynAstAlias;
typedef struct {
  unsigned char *data;
  size_t length;
} DynAstString;
typedef struct {
  DynSpan span, name, link_name, variadic_name, region_name;
  DynType return_type;
  uint32_t param_start, param_count, body_start, body_count, local_start,
      local_count;
  uint32_t generic;
  union {
    uint32_t instance;
    uint32_t enclosing_fn_plus1; /* when is_anon: enclosing DynAstFn id + 1 */
  };
  uint64_t module_owner;
  DynType variadic_type;
  uint32_t variadic_local_id;
  uint32_t region_local_id;
  uint32_t explicit_align;
  uint32_t meta_start, meta_count;
  uint32_t return_alias; /* 0 unless return type is a transparent alias with #meta (1-based: alias_id + 1) */
  bool is_main : 1, foreign : 1, variadic : 1, is_public : 1, interface_only : 1, in_region : 1, has_region_activity : 1;
  /* export fn: emitted under link_name, always kept, C-boundary types only. */
  bool exported : 1;
  /* The body is only #asm statements: no prologue, frame or stack check;
     asm_ends when its last instruction ends control flow, asm_kept when
     it is never inlined: it ends control flow, has a result, moves the
     stack pointer or names registers in its text, which then may be its
     arguments' (sema). */
  bool asm_only : 1, asm_ends : 1, asm_kept : 1;
  /* A generic is a template: never checked or emitted. An instance is an ordinary function whose body is lowered on first use. */
  bool is_generic : 1, is_instance : 1, body_pending : 1, is_anon : 1, sema_checked : 1;
  bool metas_checked : 1;
} DynAstFn;
typedef struct {
  DynSpan name;
  DynType pattern;
  bool is_type;
  uint32_t meta_start, meta_count;
  uint32_t source_alias;
} DynAstGenericParam;
typedef struct {
  DynAstCompactRef compact_node;
  uint32_t function, param_start, param_count, type_param_count;
  DynType return_pattern;
  uint32_t return_alias;
  uint32_t meta_start, meta_count;
  DynSpan type_names[DYN_MAX_TYPE_PARAMS];
  DynType type_defaults[DYN_MAX_TYPE_PARAMS];
  DynAstTypeConstraint type_constraints[DYN_MAX_TYPE_PARAMS];
  bool variadic;
  DynSpan variadic_name;
  DynType variadic_pattern;
} DynAstGeneric;
typedef struct {
  uint32_t generic, function, depth;
  /* The instance whose body made the call that required this one, or
     UINT32_MAX. Instances of one generic share their source span, so only
     this tells which of them it was. */
  uint32_t caller;
  DynType args[DYN_MAX_TYPE_PARAMS];
  DynSpan call;
  uint64_t hash;
} DynAstInstance;
typedef enum {
  DYN_STMT_INVALID,
  DYN_STMT_LOCAL,
  DYN_STMT_ASSIGN,
  DYN_STMT_RETURN,
  DYN_STMT_EXPR,
  DYN_STMT_IF,
  DYN_STMT_FOR,
  DYN_STMT_BREAK,
  DYN_STMT_CONTINUE,
  DYN_STMT_CASE,
  DYN_STMT_DEFER,
  DYN_STMT_PANIC,
  DYN_STMT_ASSERT, /* #assert in a body; sema checks it per instance and leaves a no-op */
  DYN_STMT_FAIL,
  DYN_STMT_ERRDEFER,
  DYN_STMT_REGION,
  DYN_STMT_IN,
  DYN_STMT_TYPE_ALIAS, /* local `type Name = T`; sema checks shadowing, forwards to comptime blocks, leaves no-op */
  DYN_STMT_YIELD /* `yield expr`: produces value for enclosing catch / if / case expression */
} DynStmtKind;
typedef struct {
  uint8_t kind;
  uint8_t assignment_op;
  /* Range for-in stores the first bound in target and the last in expression. */
  bool defer_block : 1, for_pointer : 1, is_const : 1, for_range : 1, for_inclusive : 1;
  /* for x, i in xs: the index local is local_id + 1. */
  bool for_index : 1;
  /* `{ ... }` as a statement: an if on literal true that ends when its body does. */
  bool bare_block : 1;
  /* A for loop that some break leaves; sema sets it. */
  bool for_broken : 1;
  /* #if / #for / #case before sema expands it (fits in existing padding byte). */
  bool is_comptime : 1;
  /* Lowered from a #for or #case unroll: caps inlining in native_opt.c. */
  bool from_unroll : 1;
  DynType declared_type;
  DynSpan span, name;
  /* `label` is used on FOR / ASSERT; `control_label` is used on BREAK / CONTINUE. */
  union {
    DynSpan label;
    DynSpan control_label;
  };
  DynSpan index_name;
  DynExprId expression, target;
  uint32_t local_id;
  uint32_t body_start, body_count, else_start, else_count, loop_depth, loop_id,
      target_loop_id, case_arm_start, case_arm_count;
} DynAstStmt;
_Static_assert(DYN_STMT_YIELD <= UINT8_MAX, "DynStmtKind no longer fits uint8_t");
/* A text case with more string patterns than this dispatches through integer
   cases on its length and chosen bytes instead of testing each pattern in
   turn. Sema then gives it a second hidden u32 local, local_id + 1, that holds
   the matching arm's number. */
enum { DYN_TEXT_CASE_CHAIN_PATTERNS = 4 };
typedef struct {
  DynSpan name;
  DynType type;
  DynExprId const_init;
  DynType const_typeof_type;
  uint32_t no_payload_variant;
  DynExprId untyped;
  /* x := 0: the integer literal that gave this local its default type, so an
     assignment of a wider value can suggest declaring x wider instead. */
  DynExprId literal;
  /* Region owning struct local_id + 1 when scoped to `in x.mem`. */
  uint32_t region_owner;
  uint32_t owner_function;
  uint32_t source_alias; /* 0 unless declared via a transparent alias with #meta (1-based: alias_id + 1) */
  /* Block nesting where the name lives; region escape depth (0 = global/static, 1 = stack, 2+ = nested region). */
  uint16_t depth;
  uint16_t region_depth;
  bool active : 1, is_const : 1, used : 1, has_untyped : 1, loop_variable : 1, from_literal : 1;
  bool has_const_init : 1, has_const_typeof : 1, from_static_typeof : 1;
  /* Declared from a call's pointer or slice, such as #alloc(T):
     memory that outlives this function's frame (vet). */
  bool from_call : 1;
  bool no_payload_binding : 1;
} DynAstLocal;
typedef struct {
  DynSpan span;
  DynExprId first, last;
  DynType type;
  uint64_t first_value, last_value;
  uint32_t variant;
  bool range, inclusive, is_enum, is_signed, is_type;
} DynAstPattern;
typedef struct {
  DynSpan span, binding, variant_binding;
  uint32_t pattern_start, pattern_count, body_start, body_count, local_id;
  uint32_t comptime_variant;
  bool wildcard, pointer_binding, comptime_expand, deferred_body;
} DynAstCaseArm;
typedef enum {
  DYN_COMPTIME_VET_EXPANSION = 0,
  DYN_COMPTIME_VET_IF_CONSTANT = 1,
  DYN_COMPTIME_VET_CASE_CONSTANT = 2,
  DYN_COMPTIME_VET_CASE_NO_EXPAND = 3,
  DYN_COMPTIME_VET_CASE_REFLECT = 4
} DynComptimeVetKind;
typedef struct {
  DynSpan span;
  uint32_t fn_id;
  uint32_t expanded_stmts;
  uint8_t kind;
  bool taken_branch;
} DynAstComptimeVet;

typedef struct DynAstStringChunk {
  struct DynAstStringChunk *next;
  size_t used, capacity;
  unsigned char data[];
} DynAstStringChunk;

typedef struct {
  DynSpan span, name;
  uint32_t parameter_count;
  bool has_return_type;
  bool allocation_failed;
  bool type_capacity_exceeded;
  bool skip_lowering;
  DynSpan invalid_array_extent;
  uint32_t body_start, body_count;
  /* Retained concrete body references also cover lazy generic instances. */
  struct DynCompactBody *compact_bodies;
  size_t compact_body_count;
  struct DynCompactDeclaration *compact_declarations;
  size_t compact_declaration_count;
  struct DynCompactConstEntry *compact_const_entries;
  uint32_t *compact_const_buckets;
  size_t compact_const_count, compact_const_mask;
  bool compact_const_indexed;
  bool compact_complete;
  DynAstExpr *expressions;
  size_t expression_count, expression_capacity;
  DynAstItem *items;
  size_t item_count, item_capacity;
  DynAstField *fields;
  size_t field_count, field_capacity;
  DynAstStruct *structs;
  size_t struct_count, struct_capacity;
  DynAstEnum *enums;
  size_t enum_count, enum_capacity;
  DynAstVariant *variants;
  size_t variant_count, variant_capacity;
  DynAstParam *params;
  size_t param_count, param_capacity;
  DynAstFn *functions;
  size_t function_count, function_capacity;
  DynAstGlobal *globals;
  size_t global_count, global_capacity;
  DynAstAssert *asserts;
  size_t assert_count, assert_capacity;
  uint32_t *global_init_order;
  size_t global_init_count;
  DynAstPointer *pointers;
  size_t pointer_count, pointer_capacity;
  DynAstArray *arrays;
  size_t array_count, array_capacity;
  DynAstSlice *slices;
  size_t slice_count, slice_capacity;
  DynAstFnType *fn_types;
  size_t fn_type_count, fn_type_capacity;
  DynType *fn_type_params;
  size_t fn_type_param_count, fn_type_param_capacity;
  DynAstAlias *aliases;
  size_t alias_count, alias_capacity;
  DynAstString *strings;
  size_t string_count, string_capacity;
  DynAstStringChunk *string_chunks;
  DynU128 *int128s;
  size_t int128_count, int128_capacity;
  DynAstStmt *statements;
  size_t statement_count, statement_capacity;
  DynAstPattern *patterns;
  size_t pattern_count, pattern_capacity;
  DynAstCaseArm *case_arms;
  size_t case_arm_count, case_arm_capacity;
  uint32_t *children;
  size_t child_count, child_capacity;
  DynAstLocal *locals;
  size_t local_count, local_capacity;
  /* Uses of literal constants that sema expanded in place, kept so tools
     still see which constant each use names. */
  struct DynAstExpansion { DynExprId expression; uint32_t target; bool global; } *expansions;
  size_t expansion_count, expansion_capacity;
  uint32_t loop_count;
  uint32_t current_loop_depth;
  DynNameIndex struct_names, enum_names, alias_names;
  /* Generic nodes borrow the syntax trees, which outlive semantic analysis. */
  DynAstGeneric *generics;
  size_t generic_count, generic_capacity;
  DynAstGenericParam *generic_params;
  size_t generic_param_count, generic_param_capacity;
  DynAstInstance *instances;
  size_t instance_count, instance_capacity;
  /* Lowering scope: names introduced while declaring a generic signature, or bound to concrete types while lowering an instance. */
  DynSpan scope_names[DYN_MAX_TYPE_PARAMS];
  DynType scope_types[DYN_MAX_TYPE_PARAMS];
  DynAstTypeConstraint scope_constraints[DYN_MAX_TYPE_PARAMS];
  uint32_t scope_count;
  /* Flat side-tables for generic constraints, type-set aliases, and #meta(...) (0 bytes when unused). */
  DynType *constraint_types;
  size_t constraint_type_count, constraint_type_capacity;
  DynType *constraint_metas;
  size_t constraint_meta_count, constraint_meta_capacity;
  DynType *type_set_members;
  size_t type_set_member_count, type_set_member_capacity;
  DynAstMeta *metas;
  size_t meta_count, meta_capacity;
  /* File-level `#meta(...)` blocks recorded per source map index (0 bytes when unused). */
  struct DynAstFileMeta { size_t map_idx; uint32_t start, count; } *file_metas;
  size_t file_meta_count, file_meta_capacity;
  /* Flat side-table mapping DYN_STMT_LOCAL stmt_id -> alias_id + 1 when a local
     is explicitly typed with a #meta-bearing transparent alias (0 bytes when unused). */
  struct DynAstStmtAlias { uint32_t stmt_id, alias_id; } *stmt_aliases;
  size_t stmt_alias_count, stmt_alias_capacity;
  /* Flat side-table recording #meta-bearing transparent aliases inside generic
     type args / slice / array / pointer element types on params, fields, returns,
     and locals without breaking monomorphization deduplication (0 bytes when unused).
     target_kind: 0=param (id=param_idx), 1=field (id=field_idx),
                  2=fn_return (id=fn_id), 3=local (id=local_id),
                  4=stmt_local (id=stmt_id, migrated to local_id in sema). */
  struct DynAstTypeArgAlias {
    uint8_t target_kind;
    uint8_t arg_idx;
    uint32_t target_id;
    uint32_t alias_id; /* 1-based: alias_id + 1 */
  } *type_arg_aliases;
  size_t type_arg_alias_count, type_arg_alias_capacity;
  /* Deferred source nodes for #if / #for / #case bodies (0 bytes when unused). */
  DynAstCompactRef *comptime_nodes;
  size_t comptime_node_count, comptime_node_capacity;
  /* Active sema callback for resolving #type(comptime_id) inside deferred comptime blocks. */
  DynType (*eval_type_id)(void *ctx, void *prog, DynExprId expr, const DynSource *s, unsigned *errors);
  void *eval_type_id_ctx;
  /* Block-scoped `const info := #typeof(T)` bindings visible during initial compaction. */
  DynSpan local_typeof_names[16];
  DynType local_typeof_types[16];
  uint32_t local_typeof_count;
  /* Block-scoped local `type Name = T` aliases visible during compaction. */
  DynSpan local_alias_names[32];
  DynType local_alias_types[32];
  uint32_t local_alias_count;
  /* Vet records for #if rot checks and #for/#case expansion counts (0 bytes when unused). */
  DynAstComptimeVet *comptime_vets;
  size_t comptime_vet_count, comptime_vet_capacity;
  bool uses_type_meta;
  bool declaring_generic;
  /* While reading a generic function's parameter types: `$T` binds or matches T. */
  bool binding_params;
  bool scope_explicit[DYN_MAX_TYPE_PARAMS]; /* declared `T: type`, not inferred */
  const char *type_param_error;
  /* Until layouts run, instances only queue; later each is finished at once. */
  bool structs_open, filling_instances;
  uint32_t instances_filled, enums_filled;
  uint32_t structs_laid_out, enums_laid_out;
  struct DynAstDynArrayEntry { DynType elem; uint32_t id; } *dyn_array_cache;
  size_t dyn_array_cache_count, dyn_array_cache_capacity;
  struct DynAstFallibleEntry { DynType ok, err; uint32_t id; } *fallible_cache;
  size_t fallible_cache_count, fallible_cache_capacity;
  DynType bind_conflict; /* the actual type a failed generic binding met */
  const DynSource *instance_source;
  unsigned instance_errors;
  /* Top-level declarations of every root, valid only while lowering. */
  uint32_t decl_count;
  /* Pre-registered inline function literal ids (for parallel body lowering). */
  uint32_t *anon_fn_ids;
  size_t anon_fn_count, anon_fn_capacity;
  uint32_t current_lowering_fn_plus1;
  bool has_custom_maps;
  bool has_meta_alias;
  bool has_local_type_arg_alias;
  bool has_os_thread_fn;
  bool has_user_take;
  bool has_user_nocopy_local;
  bool has_regions_or_ties;
} DynAstProgram;

bool dyn_ast_lower_compact(const DynSource *, DynAstProgram *, unsigned *, const char *owner_key);
/* lazy: library function bodies the program cannot reach stay unchecked. */
bool dyn_ast_lower_compact_lazy(const DynSource *, DynAstProgram *, unsigned *, const char *owner_key, bool lazy);
/* Whether span lies in the reflection prelude the compiler adds before a
   merged module's files. */
bool dyn_reflection_prelude_span(DynSpan span, const DynSource *s);
void dyn_ast_program_free(DynAstProgram *ast);
bool ast_reserve_meta(DynAstProgram *a);
bool ast_reserve_global(DynAstProgram *a);
unsigned char *dyn_ast_string_alloc(DynAstProgram *a, size_t size);
void dyn_ast_string_chunks_free(DynAstStringChunk *chunks);
/* The struct type for a template and arguments, created on first use. */
DynType dyn_ast_struct_instance(DynAstProgram *, uint32_t template_id, const DynType *args);
DynType dyn_ast_enum_instance(DynAstProgram *, uint32_t template_id, const DynType *args);
DynType dyn_ast_intern_error_union(DynAstProgram *, const DynType *members, uint32_t count);
DynType dyn_ast_intern_fallible(DynAstProgram *, DynType ok_type, DynType err_type);
DynType dyn_ast_intern_dyn_array(DynAstProgram *, DynType elem_type);
DynType dyn_ast_intern_map(DynAstProgram *, DynType key_type, DynType val_type,
                           DynSpan hash_span, DynSpan eq_span, const DynSource *s);
/* Whether a type still names a type parameter. */
bool dyn_ast_type_is_open(DynAstProgram *, DynType);
/* Add an instance of a generic with concrete type arguments. The body is lowered later by dyn_ast_lower_instance. Returns the function id. */
uint32_t dyn_ast_instantiate(DynAstProgram *, const DynSource *, uint32_t generic, const DynType *args, uint32_t depth, DynSpan call, uint64_t hash);
bool dyn_ast_lower_instance(DynAstProgram *, const DynSource *, uint32_t function, unsigned *errors);
bool ast_lower_comptime_block(DynAstProgram *a, const DynSource *s, uint32_t fn_id,
                              uint32_t ref_idx, uint32_t loop_depth, bool from_unroll,
                              unsigned *errors, uint32_t *out_start, uint32_t *out_count);
uint32_t ast_lower_comptime_if_branch(DynAstProgram *a, const DynSource *s, uint32_t fn_id,
                                      uint32_t ref_idx, bool take_then, uint32_t loop_depth,
                                      bool from_unroll, unsigned *errors,
                                      uint32_t *out_start, uint32_t *out_count);
void ast_record_comptime_vet(DynAstProgram *a, DynAstComptimeVet entry);
DynType dyn_ast_substitute(DynAstProgram *, DynType pattern, const DynType *args);
/* The struct, enum or alias with this name, or DYN_TYPE_ERROR. */
DynType dyn_ast_named_type(DynAstProgram *, DynSpan name, const DynSource *);
bool dyn_module_name_equal(DynSpan, DynSpan, const DynSource *);
bool dyn_span_text_equal(DynSpan a, DynSpan b, const DynSource *source);
const char *dyn_type_name(DynType type);
static inline bool dyn_type_is_struct(DynType t) {
  return t >= DYN_TYPE_STRUCT_BASE && t < DYN_TYPE_ENUM_BASE;
}
static inline bool dyn_type_is_enum(DynType t) {
  return t >= DYN_TYPE_ENUM_BASE && t < DYN_TYPE_POINTER_BASE;
}
static inline bool dyn_type_is_pointer(DynType t) {
  return t >= DYN_TYPE_POINTER_BASE && t < DYN_TYPE_ARRAY_BASE;
}
static inline bool dyn_type_is_array(DynType t) {
  return t >= DYN_TYPE_ARRAY_BASE && t < DYN_TYPE_SLICE_BASE;
}
static inline bool dyn_type_is_slice(DynType t) {
  return t >= DYN_TYPE_SLICE_BASE && t < DYN_TYPE_FN_BASE;
}
static inline bool dyn_type_is_function(DynType t) {
  return t >= DYN_TYPE_FN_BASE && t < DYN_TYPE_PARAM_BASE;
}
void dyn_type_format(DynAstProgram *, DynType, const DynSource *, char *, size_t);
/* The same, with module types keeping their dyn_m<hex>_ names (symbols). */
void dyn_type_format_qualified(DynAstProgram *, DynType, const DynSource *, char *, size_t);
void dyn_ast_take_gap_module(char *out, size_t capacity);


/* The constant an expanded literal use names: a global or a local index. */
static inline bool dyn_ast_expansion(const DynAstProgram *a, size_t expression, bool *global,
                                     uint32_t *target) {
  for (size_t i = 0; i < a->expansion_count; ++i)
    if (a->expansions[i].expression == expression) {
      *global = a->expansions[i].global;
      *target = a->expansions[i].target;
      return true;
    }
  return false;
}
#endif
