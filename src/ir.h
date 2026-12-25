#ifndef DYN_IR_H
#define DYN_IR_H
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "dyn_ast.h"
#include "dyn_location.h"

static inline bool dyn_op_wraps(DynOperator op) {
  return op == DYN_OP_ADD || op == DYN_OP_SUB || op == DYN_OP_MUL || op == DYN_OP_SHL;
}
typedef struct {
  bool *functions;
  unsigned char *expressions, *statements;
  bool prune_executable;
} DynIrLiveness;

/* Fields ordered by size, so the record packs into 48 bytes. */
typedef struct {
  uint8_t kind;
  uint8_t op;
  bool boolean : 1; /* A literal's value; on a dereference, its checks already ran. */
  bool wrap : 1;
  DynType type;
  DynExprId left, right;
  uint32_t item_start, item_count;
  /* Zero inherits the enclosing expression or emitted function; otherwise
     the original function index plus one identifies runtime check failures. */
  uint32_t check_origin;
  DynSpan span;
  union {
    uint64_t integer;
    double floating;
  };
} DynIrExpr;
_Static_assert(sizeof(DynIrExpr) <= 48, "DynIrExpr grew past 48 bytes");
typedef struct {
  DynExprId expression;
  uint32_t field_index;
} DynIrItem;
typedef struct {
  char *name;
  DynType type;
  uint32_t offset;
} DynIrField;
typedef struct {
  char *name;
  DynSpan span;
  bool packed;
  bool is_union;
  bool is_public;
  uint64_t module_owner;
  uint32_t field_start, field_count;
  uint64_t size, alignment;
  uint64_t nonnull_fields; /* bit f: pointer field f (*T) proven non-null & aligned in all instances */
} DynIrStruct;
typedef struct {
  char *name;
  DynType payload_type;
  /* Two's complement for signed tag types. */
  uint64_t tag;
} DynIrVariant;
typedef struct {
  char *name;
  DynSpan span;
  DynType tag_type;
  uint32_t variant_start, variant_count;
  uint64_t size, alignment, payload_size, payload_alignment;
  bool has_payload;
  bool is_public;
  /* Private derived: a `T!E` result, variant 0 the value and 1 the error. */
  bool fallible;
  uint64_t module_owner;
} DynIrEnum;
typedef struct {
  char *name;
  DynType type;
  uint32_t local_id;
} DynIrParam;
typedef struct {
  /* symbol: the object-file name, as for functions. */
  char *name, *link_name, *symbol;
  DynSpan span;
  DynType type;
  DynExprId initializer;
  bool is_const, foreign, is_public, is_thread_local;
  uint64_t module_owner;
  uint32_t alignment;
} DynIrGlobal;
typedef struct {
  DynType pointee;
  bool is_const;
} DynIrPointer;
typedef struct {
  DynType element;
  uint64_t length;
} DynIrArray;
typedef struct {
  DynType element;
  bool is_const;
} DynIrSlice;
typedef struct {
  DynType return_type;
  uint32_t param_start, param_count;
  bool variadic;
  bool in_region;
} DynIrFnType;
typedef struct {
  unsigned char *data;
  size_t length;
} DynIrString;
/* Private derived optimization metadata; precision is the function return_type. */
/* DYN_SKIP=hoist,inline names optional optimization passes to leave out,
   to find the one behind a release build that differs from debug
   (tools/bisect-passes.py). */
/* A debugging variable read once per process: the backend asks per pass and
   per function, and getenv walks the whole environment every time. The
   compiler sets only PATH, for programs it runs, never these. */
static const char dyn_env_unread[1];
static inline const char *dyn_env_once(_Atomic(const char *) *slot, const char *name) {
  const char *value = atomic_load_explicit(slot, memory_order_acquire);
  if (value != dyn_env_unread) return value;
  value = getenv(name);
  atomic_store_explicit(slot, value, memory_order_release);
  return value;
}
static inline bool dyn_optimization_pass_on(const char *name) {
  static _Atomic(const char *) env_slot = dyn_env_unread;
  const char *skip = dyn_env_once(&env_slot, "DYN_SKIP");
  if (!skip || !*skip) return true;
  size_t n = strlen(name);
  for (const char *p = skip; *p;) {
    const char *end = strchr(p, ',');
    size_t length = end ? (size_t)(end - p) : strlen(p);
    if (length == n && !memcmp(p, name, n)) return false;
    if (!end) break;
    p = end + 1;
  }
  return true;
}
typedef enum {
  DYN_MATH_INTRINSIC_NONE,
  DYN_MATH_INTRINSIC_SQRT,
  DYN_MATH_INTRINSIC_FLOOR,
  DYN_MATH_INTRINSIC_CEIL,
  DYN_MATH_INTRINSIC_TRUNC,
  DYN_MATH_INTRINSIC_ROUND,
  DYN_MATH_INTRINSIC_COPYSIGN,
  DYN_MATH_INTRINSIC_FMA,
  /* #volatile_load / #volatile_store: one access of the integer width, never
     removed, merged, duplicated or moved across other volatile accesses and calls. */
  DYN_MATH_INTRINSIC_VOLATILE_LOAD,
  DYN_MATH_INTRINSIC_VOLATILE_STORE,
  /* Hardware 128-bit SIMD builtins (#simd_min, #simd_max, #simd_abs, #sqrt on f32x4/f64x2,
     and lane comparisons #simd_eq/lt/le/gt/ge). */
  DYN_MATH_INTRINSIC_SIMD_MIN,
  DYN_MATH_INTRINSIC_SIMD_MAX,
  DYN_MATH_INTRINSIC_SIMD_ABS,
  DYN_MATH_INTRINSIC_SIMD_SQRT,
  DYN_MATH_INTRINSIC_SIMD_EQ,
  DYN_MATH_INTRINSIC_SIMD_LT,
  DYN_MATH_INTRINSIC_SIMD_LE,
  DYN_MATH_INTRINSIC_SIMD_GT,
  DYN_MATH_INTRINSIC_SIMD_GE,
  DYN_MATH_INTRINSIC_SIMD_FMA,
  DYN_MATH_INTRINSIC_SIMD_SELECT,
  DYN_MATH_INTRINSIC_SIMD_MOVEMASK,
  DYN_MATH_INTRINSIC_SIMD_SHUFFLE_BYTES,
  DYN_MATH_INTRINSIC_SIMD_SHUFFLE,
  DYN_MATH_INTRINSIC_SIMD_HADD,
  DYN_MATH_INTRINSIC_SIMD_HMIN,
  DYN_MATH_INTRINSIC_SIMD_HMAX,
  DYN_MATH_INTRINSIC_SIMD_DOT,
  /* Hardware integer bit-scan / bit-count builtins (#clz, #ctz, #popcnt). */
  DYN_MATH_INTRINSIC_CLZ,
  DYN_MATH_INTRINSIC_CTZ,
  DYN_MATH_INTRINSIC_POPCNT
} DynMathIntrinsic;
/* Private derived identity; never serialized in the public IR dump. */
typedef struct {
  /* symbol is the object-file name: link_name for an extern or export fn,
     else the module path form, heap.io.println, with an instance's type
     arguments appended, math.min.u32 (dyn_symbol_readable). */
  char *name, *link_name, *symbol;
  DynType return_type;
  uint32_t param_start, param_count, body_start, body_count, local_start, local_count, variadic_local_id, source_line, source_offset;
  bool is_main, foreign, variadic, is_public, generic, instance;
  /* export fn: defined under link_name with global binding; a reachability root. */
  bool exported;
  /* A --link object references its symbol: kept, global binding. */
  bool linked;
  /* The body is only #asm (see DynAstFn): emitted with no prologue, frame
     or stack check; never inlined when asm_kept. */
  bool asm_only, asm_ends, asm_kept;
  uint64_t module_owner;
  DynType variadic_type;
  DynMathIntrinsic math_intrinsic;
  uint32_t alignment;
  uint64_t profile_weight; /* --profile-use: peak/entry count for hot-function layout */
  bool readonly_fn;        /* proven not to write memory outside own non-escaping locals */
  uint64_t nonnull_params; /* bit p: internal fn param p (*T) proven non-null & aligned at all calls */
} DynIrFunction;
typedef struct {
  DynStmtKind kind;
  DynExprId expression, target;
  uint32_t local_id, body_start, body_count, else_start, else_count, loop_id, target_loop_id, case_arm_start, case_arm_count;
  uint32_t check_origin;
  DynSpan span;
  /* A DynOperator in one byte, and one bit per flag, keep a statement at 64 bytes. No switch reads assignment_op. */
  uint8_t assignment_op;
  /* for_index: the loop also sets local_id + 1 to the element index. */
  bool defer_block : 1, for_pointer : 1, for_range : 1, for_inclusive : 1, for_index : 1, assignment_wrap : 1, from_unroll : 1;
  /* --profile-use (src/native_opt.c profile_hints): DYN_PROFILE_BODY_COLD
     when an if's body or a for's body never ran in training while the
     statement did, DYN_PROFILE_ELSE_COLD when an if's else never did. */
  uint8_t profile_hint;
} DynIrStmt;
enum { DYN_PROFILE_BODY_COLD = 1, DYN_PROFILE_ELSE_COLD = 2 };
_Static_assert(sizeof(DynIrStmt) <= 64, "DynIrStmt grew past one cache line");
_Static_assert(DYN_OP_SHR <= UINT8_MAX, "DynOperator no longer fits DynIrStmt.assignment_op");
typedef struct {
  char *name;
  DynType type;
} DynIrLocal;
typedef struct {
  uint64_t first, last;
  DynType type;
  uint32_t variant;
  bool is_enum, is_signed, is_type;
} DynIrPattern;
typedef struct {
  uint32_t pattern_start, pattern_count, body_start, body_count, local_id;
  bool wildcard, pointer_binding;
  /* --profile-use: the arm never ran in training while the case did. */
  bool profile_cold;
} DynIrCaseArm;
typedef struct DynIrChunk {
  struct DynIrChunk *next;
  size_t used, capacity;
  unsigned char data[];
} DynIrChunk;
typedef struct DynIrProgram {
  DynIrExpr *expressions;
  size_t expression_count, expression_capacity;
  DynIrItem *items;
  size_t item_count;
  DynIrField *fields;
  size_t field_count;
  DynIrStruct *structs;
  size_t struct_count;
  DynIrEnum *enums;
  size_t enum_count;
  DynIrVariant *variants;
  size_t variant_count;
  DynIrParam *params;
  size_t param_count;
  DynIrFunction *functions;
  size_t function_count;
  /* Optional executable liveness. Owned by the prepared IR; optimizers borrow it. */
  DynIrLiveness live;
  DynIrGlobal *globals;
  size_t global_count;
  uint32_t *global_init_order;
  size_t global_init_count;
  DynIrPointer *pointers;
  size_t pointer_count;
  DynIrArray *arrays;
  size_t array_count;
  DynIrSlice *slices;
  size_t slice_count;
  DynIrFnType *fn_types;
  size_t fn_type_count;
  DynType *fn_type_params;
  size_t fn_type_param_count;
  DynIrString *strings;
  size_t string_count;
  DynU128 *int128s;
  size_t int128_count;
  DynIrStmt *statements;
  size_t statement_count;
  DynIrPattern *patterns;
  size_t pattern_count;
  DynIrCaseArm *case_arms;
  size_t case_arm_count;
  uint32_t *children;
  size_t child_count;
  DynIrLocal *locals;
  size_t local_count;
  /* Line tables of the lowered source, shared by every code generator. */
  DynLocationIndex locations;
  /* Whole-program facts every code generator needs, computed once by dyn_codegen_prepare instead of once per module. Per local: whether it is assigned or address-taken, and the 1-based statement declaring it. */
  bool *unstable_locals;
  uint32_t *local_statements;
  /* When set, holds the names of fields, structs, enums, variants, params and
     locals, which then are not separate allocations. */
  char *names;
  /* Chunked arena for function/global names, link names, symbols, and string literals. */
  DynIrChunk *chunks;
} DynIrProgram;
bool dyn_ir_lower(const DynAstProgram *ast, const DynSource *source, DynIrProgram *ir);
/* Checked structural lowering before optional range-proof optimization. */
bool dyn_ir_lower_structural(const DynAstProgram *ast, const DynSource *source, DynIrProgram *ir);
/* Only for complete executables without externally required public symbols.
   Retains stable indices, callbacks and all global initialization effects. */
/* Empties if branches that --check-memory rules out; see ir.c. */
bool dyn_ir_fold_build_flags(DynIrProgram *ir, bool memory_checks);
bool dyn_ir_prune_functions(DynIrProgram *ir);
/* With called_foreign, an extern fn is live only when live code calls it:
   a Wasm module then imports only what it uses. */
bool dyn_ir_prune_functions_imports(DynIrProgram *ir, bool called_foreign);
void dyn_ir_free(DynIrProgram *ir);

#endif
