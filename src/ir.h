#ifndef DYN_IR_H
#define DYN_IR_H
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
} DynIrField;
typedef struct {
  char *name;
  DynSpan span;
  bool packed;
  bool is_public;
  uint64_t module_owner;
  uint32_t field_start, field_count;
  uint64_t size, alignment;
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
  bool is_const, foreign, is_public;
  uint64_t module_owner;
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
} DynIrFnType;
typedef struct {
  unsigned char *data;
  size_t length;
} DynIrString;
/* Private derived optimization metadata; precision is the function return_type. */
/* DYN_SKIP=hoist,inline names optional optimization passes to leave out,
   to find the one behind a release build that differs from debug
   (tools/bisect-passes.py). */
static inline bool dyn_optimization_pass_on(const char *name) {
  const char *skip = getenv("DYN_SKIP");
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
  DYN_MATH_INTRINSIC_VOLATILE_STORE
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
  bool defer_block : 1, for_pointer : 1, for_range : 1, for_inclusive : 1, for_reverse : 1, for_index : 1;
} DynIrStmt;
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
} DynIrCaseArm;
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
} DynIrProgram;
/* core/sync/atomic's operations are the runtime's dyn_atomic_<op>_u32/_u64
   functions, whose last parameter is the Ordering. Every code generator emits
   them in place instead of calling: the ordering must then be a constant
   where the operation is emitted, and any other value gets the strongest
   form (SeqCst). Taking their address is a compile error (sema). */
typedef enum {
  DYN_ATOMIC_NONE, DYN_ATOMIC_LOAD, DYN_ATOMIC_STORE, DYN_ATOMIC_EXCHANGE, DYN_ATOMIC_FETCH_ADD,
  DYN_ATOMIC_COMPARE_EXCHANGE
} DynAtomicOp;
/* core/sync/atomic's Ordering, in declaration order. */
enum { DYN_ORDER_RELAXED, DYN_ORDER_ACQUIRE, DYN_ORDER_RELEASE, DYN_ORDER_ACQ_REL, DYN_ORDER_SEQ_CST };
typedef struct { DynAtomicOp op; unsigned bits; } DynAtomicCall;
/* The operation callee is, when its link name and signature are one of them. */
DynAtomicCall dyn_atomic_call(const DynIrProgram *ir, const DynIrFunction *callee);
/* The ordering an operation gets (see the definition). */
unsigned dyn_atomic_order(DynAtomicOp op, bool known, uint64_t value);
/* core/arch's CPU instructions are extern fns named dyn_insn_<arch>_<name>,
   which every native code generator emits in place, with the arguments in
   their C ABI registers and the result where a call would leave it: no
   runtime symbol exists. Taking their address is a compile error (sema). */
typedef enum {
  DYN_INSN_NONE,
  DYN_INSN_RV_CSR_READ, DYN_INSN_RV_CSR_WRITE, DYN_INSN_RV_CSR_SET, DYN_INSN_RV_CSR_CLEAR, DYN_INSN_RV_CSR_SWAP,
  DYN_INSN_RV_SFENCE_VMA, DYN_INSN_RV_SFENCE_VMA_ADDRESS, DYN_INSN_RV_SFENCE_VMA_ASID, DYN_INSN_RV_SFENCE_VMA_BOTH,
  DYN_INSN_RV_FENCE, DYN_INSN_RV_FENCE_I, DYN_INSN_RV_WFI, DYN_INSN_RV_ECALL, DYN_INSN_RV_EBREAK, DYN_INSN_RV_SWITCH_STACK,
  DYN_INSN_X86_IN8, DYN_INSN_X86_IN16, DYN_INSN_X86_IN32, DYN_INSN_X86_OUT8, DYN_INSN_X86_OUT16, DYN_INSN_X86_OUT32,
  DYN_INSN_X86_READ_CR, DYN_INSN_X86_WRITE_CR, DYN_INSN_X86_RDMSR, DYN_INSN_X86_WRMSR, DYN_INSN_X86_LGDT,
  DYN_INSN_X86_LIDT, DYN_INSN_X86_LTR, DYN_INSN_X86_CLI, DYN_INSN_X86_STI, DYN_INSN_X86_HLT, DYN_INSN_X86_STI_HLT,
  DYN_INSN_X86_INVLPG, DYN_INSN_X86_RDTSC, DYN_INSN_X86_CPUID, DYN_INSN_X86_PAUSE, DYN_INSN_X86_SWAPGS,
  DYN_INSN_X86_FLAGS, DYN_INSN_X86_READ_CS, DYN_INSN_X86_INT3, DYN_INSN_X86_SWITCH_STACK
} DynInsnKind;
/* kind, the CSR or control register number, and the C signature's shape. */
typedef struct {
  DynInsnKind kind;
  unsigned number, arguments;
  bool result;
} DynInsn;
/* The instruction an extern fn's link name names on arch ("riscv64",
   "x86_64"), or DYN_INSN_NONE. */
DynInsn dyn_insn_named(const char *link_name, const char *arch);
/* The same for a callee, when its declaration also has that shape. */
DynInsn dyn_insn_call(const DynIrProgram *ir, const DynIrFunction *callee, const char *arch);
bool dyn_ir_lower(const DynAstProgram *ast, const DynSource *source, DynIrProgram *ir);
/* Checked structural lowering before optional range-proof optimization. */
bool dyn_ir_lower_structural(const DynAstProgram *ast, const DynSource *source, DynIrProgram *ir);
/* Only for complete executables without externally required public symbols.
   Retains stable indices, callbacks and all global initialization effects. */
bool dyn_ir_prune_functions(DynIrProgram *ir);
void dyn_ir_free(DynIrProgram *ir);

#endif
